/* SPDX-License-Identifier: MIT */
/* host-test: A830PowerState.cpp A830Recovery.cpp A830Dcvs.cpp platform/sm8750/Sm8750Tsens.c
 * The slumber guards of NativeAdrenoPublish.cpp, modelled the way test_replay models the recovery
 * shell: the real A830PowerState over A830PowerFakes' register model and operation log drives
 * every phase decision (accessBegin/accessEnd, acquire/release, beginRecovery, markLost, op
 * failures), and mock peers count the SMMU-touching calls each guard decides about and latch
 * poison exactly like the real VM does when a TLB sync times out while the GPU's CX and context
 * banks are off (the real-machine failure: poisoned_ latched, then every later submit and BoMap
 * answers kIOReturnNotReady). Checked: the client tick's trimTables guard (runs while Active,
 * skipped in slumber, never wakes the GPU); the orphan reap guard (same, nesting-safe under the
 * tick's own gate); runCore's BoMap/BoFree guard (acquire wakes from slumber BEFORE the VM is
 * touched and the touch then succeeds; the inner access gate refuses a touch when a recovery or
 * loss began while the call waited for the connection lock — no dispatch, no poison — and the
 * outer 2 s bound retries; a lost device answers NotResponding, a closing connection Aborted, a
 * stuck wake Busy); the client-close guard (slumber parks the core as an orphan with Busy and
 * touches no SMMU; Active tears it down as before; a lost device parks); the mount path's
 * wake-aware reap (a close-in-slumber parks slot 0 without waking the GPU; the next mount wakes
 * the GPU, reaps the orphan and succeeds instead of wedging on Busy — and when recovery began
 * inside the wake window the orphan stays parked and the mount's loop re-evaluates); the drain
 * semantics the guards rely on (a transition waits for accessBegin readers); and the static
 * source patterns the models mirror, so a guard cannot silently disappear from the file. */
#include "A830PowerFakes.h"
#include "NativeAdrenoStatus.h"   /* NativeAdrenoReturnNotResponding / NativeAdrenoReturnAborted */

#include <fstream>
#include <functional>
#include <sstream>
#include <string>

/* The test's instance; init() stores it into the accessor's global (A830PowerState.cpp), so
 * adreno830_power_state() — the one the publish shell's guards call — serves this instance,
 * the same wiring the power tests use. */
static A830PowerState gPower;

static uint32_t gSinkCause,gSinkCalls;
static uint64_t gSinkDetail;
static void sink(void *,uint8_t cause,uint64_t detail) {gSinkCause=cause;gSinkDetail=detail;++gSinkCalls;}

static void boot(const A830PowerConfig &config)
{
    resetAll();
    gSinkCause=gSinkCalls=0;gSinkDetail=0;
    CHECK(gPower.init(config,gIo,gPowerEnv,gPowerOps)==kIOReturnSuccess);
    gPower.setFaultSink(sink,nullptr);
    gPower.start(2,2);
    CHECK(gPower.phase()==A830PowerActive && adreno830_power_state()==&gPower);
}

static A830PowerConfig full() {A830PowerConfig c;c.slumber=A830SlumberFull;return c;}

/* Run the service tick until `ms` of virtual time passed (the power tests' driver). */
static void runFor(unsigned ms)
{
    const uint64_t end=gEnv.now+uint64_t(ms)*1000000;
    while(gEnv.now<end) {
        const uint64_t next=gPower.tick(gEnv.now);
        gEnv.now=next>gEnv.now && next<end?next:gEnv.now+1000000;
    }
}

/* Boot, then let the quiet window pass: the GPU enters full slumber (CX off, SMMU context banks
 * down — the state whose TLB syncs time out). */
static void toSlumber()
{
    boot(full());
    gOps.lastSubmitted=gOps.retired=41;
    runFor(300);
    CHECK(gPower.phase()==A830PowerSlumber && !gPower.accessBegin(false));
}

/* The mock VM peer: counts the calls the guards decide about and latches poison the way the real
 * VM does when a TLB sync runs with the GPU off. */
struct VmPeer {
    unsigned trims=0,maps=0,unmaps=0;
    bool poisoned=false;
    IOReturn trimTables(){++trims;if(gPower.phase()!=A830PowerActive){poisoned=true;return kIOReturnTimeout;}return kIOReturnSuccess;}
    IOReturn mapClient(){++maps;if(gPower.phase()!=A830PowerActive){poisoned=true;return kIOReturnTimeout;}return kIOReturnSuccess;}
    IOReturn unmap(){++unmaps;if(gPower.phase()!=A830PowerActive){poisoned=true;return kIOReturnTimeout;}return kIOReturnSuccess;}
};

/* Mirrors native_adreno_client_tick's trimTables guard, line for line: the lock-free accessBegin
 * gate, never waking the GPU from a tick. */
static IOReturn tickTrim(VmPeer &vm)
{
    A830PowerState *power=adreno830_power_state();
    if(!power || power->accessBegin(false)) {
        const IOReturn status=vm.trimTables();
        if(power)power->accessEnd(false);
        return status;
    }
    return kIOReturnSuccess;   /* skipped: no touch, no wake */
}

static bool recoveringModel(){return gPower.phase()==A830PowerRecovering;}
static bool lostModel(){return gPower.phase()==A830PowerLost;}

/* The parked slot-0 core: the orphan the close-in-slumber leaves behind, which the mount path's
 * reap (or the tick, a second later) retires. */
struct MountPeer {bool orphan=false,blocked=false,refused=false;};

/* Mirrors reapOrphans' guard (every caller holds g.lock; the gate is the lock-free atomic
 * counter, so it is safe under g.lock and safe to nest): the parked orphan is unmaped through
 * the VM only while the gate allows it. */
static unsigned reapOrphansModel(MountPeer &mount,VmPeer &vm)
{
    A830PowerState *power=adreno830_power_state();
    if(power && !power->accessBegin(false))return 0;
    unsigned reaped=0;
    if(mount.orphan && vm.unmap()==kIOReturnSuccess) {mount.orphan=false;++reaped;}   /* the first refusal keeps the orphan parked */
    if(power)power->accessEnd(false);
    return reaped;
}

struct ConnPeer {bool closing=false,live=true;};

/* Mirrors lockMapOrFree's inner gate: the connection lock is owned for the microseconds of the
 * touch, and the gate (recovering/lost/closing/accessBegin) decides the dispatch — a refusal is
 * flagged for the caller's bound, never a dispatch and never a poison. */
static IOReturn lockMapOrFreeModel(VmPeer &vm,ConnPeer &conn,bool &gateRefused)
{
    gateRefused=false;
    if(!conn.live)return kIOReturnNotReady;
    A830PowerState *power=adreno830_power_state();
    const bool gated=!recoveringModel() && !lostModel() && !conn.closing && (!power || power->accessBegin(false));
    if(gated) {
        const IOReturn status=vm.mapClient();   /* BoMap's mapClient; BoFree's unmap is the same shape */
        if(power)power->accessEnd(false);
        return status;
    }
    gateRefused=true;
    return kIOReturnNotReady;
}

/* Mirrors runCore's BoMap/BoFree guard: acquire() before the connection lock (Submit's lock
 * order), the inner gate's refusal retried on the same 2 s bound, and the lost/closing
 * short-circuits — none of which touches the VM. */
static IOReturn runCoreMapModel(VmPeer &vm,ConnPeer &conn)
{
    A830PowerState *power=adreno830_power_state();
    const uint64_t deadline=gEnv.now+2000000000ull;   /* 2 s of virtual time */
    IOReturn status=kIOReturnSuccess;
    for(;;) {
        if(power && power->acquire()!=kIOReturnSuccess) {
            if(lostModel()) {status=NativeAdrenoReturnNotResponding;break;}
            if(conn.closing) {status=NativeAdrenoReturnAborted;break;}
            if(gEnv.now>=deadline) {status=kIOReturnBusy;break;}
            gEnv.now+=1000000ull;   /* the 1 ms sleep, on the virtual clock */
            continue;
        }
        bool gateRefused=false;
        status=lockMapOrFreeModel(vm,conn,gateRefused);
        if(power)power->release();
        if(!gateRefused)break;
        if(lostModel()) {status=NativeAdrenoReturnNotResponding;break;}
        if(conn.closing) {status=NativeAdrenoReturnAborted;break;}
        if(gEnv.now>=deadline) {status=kIOReturnBusy;break;}
        gEnv.now+=1000000ull;
    }
    return status;
}

/* Mirrors clientClose's guard: the recovering()/lost() pre-checks plus accessBegin(false) (a
 * close never wakes the GPU); Busy parks the core as an orphan, Active tears it down as before. */
static IOReturn clientCloseModel(VmPeer &vm,bool &parked)
{
    A830PowerState *power=adreno830_power_state();
    IOReturn status;
    if(!recoveringModel() && !lostModel() && (!power || power->accessBegin(false))) {
        status=vm.unmap();   /* releaseAll's per-BO unmap, modelled */
        if(power)power->accessEnd(false);
    } else {
        status=kIOReturnBusy;
    }
    parked=(status!=kIOReturnSuccess);
    return status;
}

/* Mirrors wakeAwareReap() (the mount path): the plain reap first; when slumber holds the gate,
 * drop g.lock (single-threaded model: the drop/retake is the virtual clock's no-op the admission
 * re-check covers), wake the GPU, re-confirm admission under the re-taken lock, then reap. The
 * admitted() callable is the mount's blocked()/refusal() re-check — a test may fold a fault into
 * the wake window through it. Returns whether g.lock was dropped and re-taken (the caller then
 * re-confirms admission, since a non-render-server client sees no slot-0 orphan). */
static bool wakeAwareReapModel(MountPeer &mount,VmPeer &vm,const std::function<bool()> &admitted)
{
    if(!mount.orphan)return false;
    reapOrphansModel(mount,vm);
    if(!mount.orphan || recoveringModel() || lostModel())return false;
    A830PowerState *power=adreno830_power_state();
    if(!power)return false;
    if(power->accessBegin(false)) {   /* Active: the plain gate already lets the reap through */
        power->accessEnd(false);
        reapOrphansModel(mount,vm);
        return false;
    }
    const IOReturn woke=power->acquire();
    if(woke==kIOReturnSuccess) {
        if(admitted() && !recoveringModel() && !lostModel())reapOrphansModel(mount,vm);
        power->release();   /* lock-free; safe under g.lock */
    }
    return true;   /* the window happened: the caller re-confirms admission */
}

/* The mount flow model with the re-evaluation loop: PrepareMount's decision (entry blocked()/
 * refusal(), the wake-aware reap under g.lock, then the slot-0 orphan check — visible only to
 * the render server's client), re-run while a dropped window flipped admission. The window's
 * admission re-check mirrors the mount's predicate (blocked()/refusal() live, plus the phase);
 * a test may pass its own to fold a fault into the window. */
static IOReturn mountModel(MountPeer &mount,VmPeer &vm,bool renderServer,
                           const std::function<bool()> &windowAdmitted=nullptr)
{
    bool dropped=false;
    IOReturn status=kIOReturnSuccess;
    do {
        dropped=false;
        if(mount.blocked || mount.refused) {status=kIOReturnBusy;continue;}
        const std::function<bool()> admitted=windowAdmitted?windowAdmitted:
            std::function<bool()> {[&] {return !mount.blocked && !mount.refused && !recoveringModel() && !lostModel();}};
        if(wakeAwareReapModel(mount,vm,admitted))dropped=true;
        status=(renderServer && mount.orphan)?kIOReturnBusy:kIOReturnSuccess;   /* renderOrphan() */
    } while(!status && dropped && (mount.blocked || mount.refused));
    return status;
}

/* The publish source, read the way test_pciidentity reads it, so the static patterns below are
 * checked against the real file and not a copy. */
static std::string publishSource()
{
    std::string text;
    const char *env=getenv("ADRENO830_ROOT");
    std::string here(__FILE__);
    here=here.substr(0,here.rfind('/')==std::string::npos?0:here.rfind('/'));
    std::string first=env?std::string(env)+"/NativeAdrenoPublish.cpp":here+"/../NativeAdrenoPublish.cpp";
    const char *roots[]={"NativeAdrenoPublish.cpp","../NativeAdrenoPublish.cpp","../../NativeAdrenoPublish.cpp"};
    for(int i=-1;i<3 && text.empty();++i) {
        std::ifstream f(i<0?first:std::string(roots[i]));
        if(f) {std::stringstream s;s<<f.rdbuf();text=s.str();}
    }
    return text;
}

int main()
{
    VmPeer vm;
    ConnPeer conn;

    /* 1. The tick's trimTables guard: runs while Active, skipped in slumber (and never wakes
     * the GPU), while an unguarded touch in slumber is exactly the poison the guard prevents. */
    boot(full());
    CHECK(tickTrim(vm)==kIOReturnSuccess && vm.trims==1 && !vm.poisoned);
    CHECK(gPower.holders()==0);   /* a tick never holds the GPU awake */
    toSlumber();
    CHECK(tickTrim(vm)==kIOReturnSuccess && vm.trims==1 && !vm.poisoned);
    CHECK(gPower.phase()==A830PowerSlumber);   /* skipped, not woken */
    {
        VmPeer raw;
        CHECK(raw.trimTables()==kIOReturnTimeout && raw.poisoned);
    }

    /* 2. The drain semantics the guards rely on: a transition waits for accessBegin readers. */
    boot(full());
    CHECK(gPower.accessBegin(false));
    runFor(400);   /* past the quiet point */
    CHECK(gPower.phase()==A830PowerActive);   /* held: slumber deferred while a reader is in */
    gPower.accessEnd(false);
    runFor(50);
    CHECK(gPower.phase()==A830PowerSlumber);

    /* 3. The orphan reap guard: retires the parked orphan while Active, skipped in slumber (it
     * stays parked), and nesting-safe under the tick's own gate. */
    boot(full());
    {
        MountPeer mount;
        mount.orphan=true;
        VmPeer vmReap;
        CHECK(reapOrphansModel(mount,vmReap)==1 && !mount.orphan && !vmReap.poisoned);
    }
    toSlumber();
    {
        MountPeer mount;
        mount.orphan=true;
        VmPeer vmReap;
        CHECK(reapOrphansModel(mount,vmReap)==0 && mount.orphan && vmReap.unmaps==0 && !vmReap.poisoned);
    }
    boot(full());
    {
        MountPeer mount;
        mount.orphan=true;
        VmPeer vmReap;
        A830PowerState *power=adreno830_power_state();
        CHECK(power->accessBegin(false));            /* the tick's gate ... */
        CHECK(reapOrphansModel(mount,vmReap)==1);   /* ... nesting the reap's own gate */
        power->accessEnd(false);
    }

    /* 4. runCore's BoMap/BoFree guard: in slumber the acquire wakes the GPU BEFORE the VM is
     * touched and the touch then succeeds; a lost device answers NotResponding without touching;
     * a stuck wake answers Aborted (closing) or Busy (exhausted) without touching. */
    toSlumber();
    CHECK(runCoreMapModel(vm,conn)==kIOReturnSuccess);
    CHECK(vm.maps==1 && !vm.poisoned && gPower.phase()==A830PowerActive && gPower.holders()==0);   /* the model released after the touch, as the publish path does */
    gPower.markLost();
    CHECK(lostModel() && !gPower.accessBegin(false));
    CHECK(runCoreMapModel(vm,conn)==NativeAdrenoReturnNotResponding && vm.maps==1);
    boot(full());
    toSlumber();
    gOps.sticky["cxPowerOn"]=true;                   /* the wake's first op is stuck */
    gOps.fail["cxPowerOn"]=kIOReturnTimeout;
    conn.closing=true;
    {
        VmPeer vmClosing;
        CHECK(runCoreMapModel(vmClosing,conn)==NativeAdrenoReturnAborted && vmClosing.maps==0 && !vmClosing.poisoned);
    }
    conn.closing=false;
    boot(full());
    toSlumber();
    gOps.sticky["cxPowerOn"]=true;
    gOps.fail["cxPowerOn"]=kIOReturnTimeout;
    {
        VmPeer vmStuck;
        CHECK(runCoreMapModel(vmStuck,conn)==kIOReturnBusy);   /* the bounded retry exhausted */
        CHECK(vmStuck.maps==0 && !vmStuck.poisoned);
    }

    /* 5. clientClose's guard: slumber parks the core as an orphan with Busy and touches no SMMU;
     * Active tears it down as before; a lost device parks. */
    toSlumber();
    bool parked=false;
    {
        VmPeer vmClose;
        CHECK(clientCloseModel(vmClose,parked)==kIOReturnBusy && parked && vmClose.unmaps==0 && !vmClose.poisoned);
    }
    boot(full());
    {
        VmPeer vmTearDown;
        CHECK(clientCloseModel(vmTearDown,parked)==kIOReturnSuccess && !parked && vmTearDown.unmaps==1 && !vmTearDown.poisoned);
        gPower.markLost();
        CHECK(clientCloseModel(vmTearDown,parked)==kIOReturnBusy && parked && vmTearDown.unmaps==1);   /* lost: parks, no further touch */
    }

    /* 6. The recovery window (the inner gate's contract): the acquire succeeds, then a recovery
     * begins while the call is at the connection lock — the gate refuses the touch (no dispatch,
     * no poison) and the outer bound retries until exhaustion without reaching the VM again. */
    boot(full());
    {
        VmPeer vmRecovery;
        ConnPeer connWindow;
        A830PowerState *power=adreno830_power_state();
        CHECK(power->acquire()==kIOReturnSuccess);            /* the GPU awake, the holder taken */
        CHECK(gPower.beginRecovery()==kIOReturnTimeout);      /* the holder is the caller's own: drain times out, the phase is what matters */
        CHECK(recoveringModel() && !power->accessBegin(false));
        bool gateRefused=false;
        CHECK(lockMapOrFreeModel(vmRecovery,connWindow,gateRefused)  ==kIOReturnNotReady);
        CHECK(gateRefused && vmRecovery.maps==0 && !vmRecovery.poisoned);   /* refused: no dispatch */
        power->release();
        CHECK(runCoreMapModel(vmRecovery,connWindow)==kIOReturnBusy);       /* the outer bound: recovering is retried, then Busy */
        CHECK(vmRecovery.maps==0 && !vmRecovery.poisoned && gPower.holders()==0);
    }

    /* 7. The mount path (the wake-aware reap): a close in slumber parks slot 0 as an orphan
     * without waking the GPU; the render server's next mount wakes the GPU, retires the orphan
     * and succeeds — the plain reap used to skip the slumber and wedge the mount on Busy until
     * its deadline. */
    toSlumber();
    {
        MountPeer mount;
        VmPeer vmMount;
        bool parked=false;
        CHECK(clientCloseModel(vmMount,parked)==kIOReturnBusy && parked);   /* the close parks, no wake */
        CHECK(gPower.phase()==A830PowerSlumber && gPower.holders()==0);     /* the GPU stayed down */
        mount.orphan=true;                                                  /* slot 0 holds the parked core */
        CHECK(mountModel(mount,vmMount,true)==kIOReturnSuccess);            /* woke, reaped, mounted */
        CHECK(!mount.orphan && gPower.phase()==A830PowerActive && gPower.holders()==0);
        CHECK(vmMount.unmaps==1 && !vmMount.poisoned);                      /* the reap ran on the awake GPU */
    }

    /* 8. The mount path's admission re-check: a non-render-server client sees no slot-0 orphan,
     * so when the wake drops g.lock and the device flips inside the window the mount must
     * re-evaluate and refuse — not mount onto the recovering or lost GPU. */
    toSlumber();
    {
        MountPeer mount;
        VmPeer vmWindow;
        mount.orphan=true;
        const std::function<bool()> admitted=[&] {
            CHECK(gPower.beginRecovery()==kIOReturnTimeout);   /* the fault lands inside the window */
            mount.refused=true;                                 /* and the client's admission flips with it */
            return false;
        };
        CHECK(mountModel(mount,vmWindow,false,admitted)==kIOReturnBusy);   /* refused, not mounted */
        CHECK(mount.orphan && vmWindow.unmaps==0 && !vmWindow.poisoned);
        CHECK(recoveringModel() && gPower.holders()==0);       /* the wake's holder was released */
    }
    toSlumber();
    {
        MountPeer mount;
        VmPeer vmLostWindow;
        mount.orphan=true;
        const std::function<bool()> admitted=[&] {
            gPower.markLost();                                   /* the window ends in a device loss */
            mount.refused=true;
            return false;
        };
        CHECK(mountModel(mount,vmLostWindow,false,admitted)==kIOReturnBusy);
        CHECK(mount.orphan && vmLostWindow.unmaps==0 && !vmLostWindow.poisoned && lostModel());
    }

    /* 9. The static patterns the models mirror, checked against the real publish source. */
    const std::string text=publishSource();
    CHECK(!text.empty());
    CHECK(text.find("if(!power || power->accessBegin(false)) {\n                (void)g.vm->trimTables();")
          !=std::string::npos);                                   /* the tick's trim guard */
    CHECK(text.find("if(power && !power->accessBegin(false))return 0;")!=std::string::npos);   /* the reap guard */
    CHECK(text.find("!recovering() && !lost() && (!power || power->accessBegin(false))")
          !=std::string::npos);                                   /* the client-close guard */
    CHECK(text.find("gated=!recovering() && !lost() && !closing() && (!power || power->accessBegin(false));")
          !=std::string::npos);                                   /* the inner dispatch gate */
    CHECK(text.find("connection->lockMapOrFree(method,input,input_size,output,output_size,snapshot,gateRefused)")
          !=std::string::npos);                                   /* runCore goes through the gated helper */
    CHECK(text.find("static bool wakeAwareReap(Admitted admitted)")!=std::string::npos);        /* the wake-aware reap */
    CHECK(text.find("} while(!status && dropped && (openWaitingLocked(render_server) || refusal()));")
          !=std::string::npos);                                   /* the mount re-runs when the window flipped admission */
    unsigned wakeSites=0;
    const std::string wakePredicate="wakeAwareReap([&] {return !openWaitingLocked(render_server) && !refusal();})";
    for(size_t at=text.find(wakePredicate);at!=std::string::npos;at=text.find(wakePredicate,at+1))++wakeSites;
    CHECK(wakeSites>=2);   /* both mount sites pass the admission predicate */
    const size_t branch=text.find("else if(method==NativeAdrenoMethodBoMap || method==NativeAdrenoMethodBoFree)");
    CHECK(branch!=std::string::npos);
    if(branch!=std::string::npos) {
        const size_t branchEnd=text.find("\n    else {",branch);
        const size_t acquireAt=text.find("power->acquire()!=kIOReturnSuccess",branch);
        const size_t gatedAt=text.find("connection->lockMapOrFree(",branch);
        CHECK(branchEnd!=std::string::npos && acquireAt!=std::string::npos && gatedAt!=std::string::npos);
        CHECK(acquireAt<branchEnd && acquireAt<gatedAt);   /* acquire precedes the gated touch */
    }
    unsigned gates=0;
    for(size_t at=text.find("accessBegin(false)");at!=std::string::npos;at=text.find("accessBegin(false)",at+1))++gates;
    CHECK(gates>=4);   /* the tick, the reap, the close and the inner gate each carry one */

    /* 10. Close-race abort & fence-wake ordering contract (closing_ atomic latch before lock acquisition). */
    {
        volatile uint32_t closingLatch=0;
        unsigned fenceWakes=0;
        auto closeBegin=[&]()->bool {
            if(__atomic_exchange_n(&closingLatch,1u,__ATOMIC_ACQ_REL))return false;
            ++fenceWakes;
            return true;
        };
        auto mapView=[&](bool live)->IOReturn {
            if(__atomic_load_n(&closingLatch,__ATOMIC_ACQUIRE)!=0 || !live)return kIOReturnAborted;
            return kIOReturnSuccess;
        };
        CHECK(mapView(true)==kIOReturnSuccess);
        CHECK(closeBegin() && fenceWakes==1);
        CHECK(!closeBegin() && fenceWakes==1);   /* idempotent second close */
        CHECK(mapView(true)==kIOReturnAborted);

        const size_t closeFn=text.find("IOReturn AGXDeviceUserClient::clientClose()");
        CHECK(closeFn!=std::string::npos);
        if(closeFn!=std::string::npos) {
            const size_t exchAt=text.find("__atomic_exchange_n(&closing_,1u,__ATOMIC_ACQ_REL)",closeFn);
            const size_t wakeAt=text.find("fence->wakeAll()",closeFn);
            const size_t lockAt=text.find("IOLockLock(g.lock)",closeFn);
            CHECK(exchAt!=std::string::npos && wakeAt!=std::string::npos && lockAt!=std::string::npos);
            CHECK(exchAt<wakeAt && wakeAt<lockAt);   /* closing_ latched and fence waiters woken BEFORE taking g.lock */
        }
        CHECK(text.find("box->core.setAllocationCancel(&closing_);")!=std::string::npos);
        CHECK(text.find("if(closing())return kIOReturnAborted;")!=std::string::npos);
        CHECK(text.find("if(closing() || !live_) {IOLockUnlock(lock_);return kIOReturnAborted;}")!=std::string::npos);
        CHECK(text.find("(render_server && owner && owner->closing())")!=std::string::npos);
    }

    std::printf("PASS: %u slumber-guard checks (tick trim / orphan reap / BoMap-BoFree acquire + "
                "inner gate / client-close park + close-race abort / mount wake-aware reap + admission re-check, drain "
                "semantics, lost and stuck-power paths, static source patterns)\n",gChecks);
    return 0;
}