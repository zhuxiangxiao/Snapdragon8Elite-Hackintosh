// SPDX-License-Identifier: BSD-2-Clause-Patent
// Origin: https://github.com/lenzhang/UniXNU-xiaomipad8pro commit 3365412ecd7bfe63fd7a7c83e309a25c8bec6119
// Copyright (c) 2026 Leo Zhang.
// Native V6 endpoint of the approved UniXNU VT frontend (vt/UPSTREAM).
// Exclusive stream supporting H.264, HEVC, VP9, and AV1 up to SM8750 Iris hardware limits.
// validates and enqueues. The worker pumps HFI during asynchronous guest waits;
// output lookups/maps are scoped to a copy. Synchronous completion stays on the worker.
#ifndef PIANO_VIDEO_VT_HOST_TEST
#include <IOKit/IOLib.h>
#include <pexpert/pexpert.h>
#include <sys/proc.h>
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <kern/thread.h>
#include <kern/clock.h>
#endif
#include "PianoVideoVTWire.h"
#include "PianoVideoVTContract.h"
#include "PianoVideoHevcRandomAccess.h"
#include "PianoVideoVTEncHost.h"
#include "PianoVideoVTSurface.h"
#include "../VideoOps.h"
#include "../VideoSmmu.h"
#include "../VideoStreamState.h"
#include "../VideoZeroCopy.h"
using namespace vtwire;
using pianovideo::native::Frame;
namespace contract = pianovideo::vtcontract;
extern "C" {
volatile uint32_t droidvm_vthost_sessions, droidvm_vthost_frames_in, droidvm_vthost_frames_out, droidvm_vthost_errors;
volatile uint32_t droidvm_vthost_error_stage, droidvm_vthost_replies, droidvm_vthost_unknown, droidvm_vthost_last_unknown;
volatile int32_t droidvm_vthost_error_value;
#ifndef PIANO_VIDEO_VT_HOST_TEST
boolean_t pmap_valid_address(uint64_t pa);
boolean_t pmap_valid_page(uint32_t pn);
vm_offset_t phystokv_range(uint64_t pa, vm_size_t *length);
#else
inline boolean_t pmap_valid_address(uint64_t) { return 0; }
inline boolean_t pmap_valid_page(uint32_t) { return 0; }
inline uintptr_t phystokv_range(uint64_t, size_t *length) { if (length) *length = 0; return 0; }
#endif
}
namespace {
constexpr int kBadData = -12909, kUnsupported = -12910, kBadState = -12903, kDecodeError = -12911, kNoMemory = -12904, kCouldNotFindDecoder = -12906;
struct Client;
struct Session {
  Client *client = nullptr;
  uint8_t uuid[16] = {};
  uint32_t native = 0, selectedCodec = 0;
  IOLock *lock = nullptr;
  bool started=false, stopping=false, invalidating=false, workerRunning=false;
  pianovideo::codec::Config config;
  pianovideo::hevcra::State hevcAccess{true};
  pianovideo::hevc::PocTracker hevcPoc;
  uint64_t hevcDecodeOrder = 0;
  bool nativeInputSubmitted = false;
  pianovideo::stream::Ledger frames;
  struct Input { uint8_t *bytes=nullptr; uint32_t size=0, allocBytes=0; uint64_t reply=0, deadline=0; bool dropNoOutput=false; } inputs[pianovideo::stream::Credits];
  contract::RejectedFrames rejected;
  bool finishWanted=false;
  uint64_t finishRequest=0;
  int firstError=0, closeError=0;
  uint64_t nextRequest=100;
  pianovideo::stream::Guest guest;
  uint32_t replySurfaceID=0;
  bool replyHasSurface=false;
  int replyError=0;
  uint8_t replyUuid[16]={};
  IOUserClient *surfaces=nullptr;
  OSObject *kernelSurface=nullptr;   // direct IOSurface object fallback when by-ID lookup is refused (no user-client lease)
  unsigned surfaceOpens=0,surfaceCloses=0,maps=0;
  pianovideo::vtsurface::Lease surfaceLease;
  uint32_t writeSurfaceID=0;
  unsigned surfaceLookups=0,surfaceInvalidates=0,surfaceReleases=0;
  uint64_t copyFrames=0,copyTotalUs=0,copyMaxUs=0,workerWakeups=0,irqMissed=0;
  Frame frame;
  bool zcReady = false, zcLoggedBound = false, zcDbufPending = false;
  uint32_t dpbaExtRight = 0, dpbaExtBottom = 0;
  uint64_t zcDbufToken = 0, zcFrames = 0, zcRefused = 0;
  const char *zcLastRefusal = "none";
  int zcDbufFrameIdx = -1;
  struct ZcRaw {
    bool active = false, direct = false;
    uint32_t iova = 0;
    int slot = -1;
    uint32_t surfaceID = 0;
    uint8_t uuid[16] = {};
    contract::Surface surface;
    pianovideo::vtsurface::Lease lease;
    uint32_t writeSurfaceID = 0;
    OSObject *kernelSurface = nullptr;
  } zcRaw[pianovideo::stream::Raws];
  bool frameDbufSent[pianovideo::stream::Credits] = {};
  uint64_t currentToken=0;
  bool current=false, currentAccepted=false, currentEmitted=false, currentImage=false;
  int currentError=0;
  unsigned guestHighWater=0;
};
struct Client {
  static constexpr unsigned kMaxClientSessions = 32;
  void *transport = nullptr;
  bool (*send)(void *, const uint8_t *, uint32_t) = nullptr;
  task_t task = nullptr;
  int pid = 0;
  IOLock *lock = nullptr;
  Session *sessions[kMaxClientSessions] = {};
  void *encSession = nullptr;

  Session *findSession(const uint8_t uuid[16]) const {
    for (unsigned i = 0; i < kMaxClientSessions; ++i)
      if (sessions[i] && !memcmp(sessions[i]->uuid, uuid, 16)) return sessions[i];
    return nullptr;
  }
  bool addSession(Session *s) {
    if (!s) return false;
    for (unsigned i = 0; i < kMaxClientSessions; ++i)
      if (!sessions[i]) { sessions[i] = s; return true; }
    return false;
  }
  bool removeSession(Session *s) {
    if (!s) return false;
    for (unsigned i = 0; i < kMaxClientSessions; ++i)
      if (sessions[i] == s) { sessions[i] = nullptr; return true; }
    return false;
  }
};
void failure(Session *s, uint32_t stage, int error) {
  droidvm_vthost_errors = droidvm_vthost_errors + 1;
  droidvm_vthost_error_stage = stage;
  droidvm_vthost_error_value = error;
  if (s) { IOLockLock(s->lock); if (!s->firstError) s->firstError = error; IOLockUnlock(s->lock); piano_video_native_wake(); }
  IOLog("PianoVideoVT V5a: first-error stage %u status %d session %u\n", stage, error, s ? s->native : 0);
}
bool send(Client *c, const Writer &w, const uint8_t *b) {
  const bool ok = w.ok() && c->send(c->transport,b,w.size());
  if (ok) droidvm_vthost_replies = droidvm_vthost_replies + 1;
  else failure(nullptr,20,kDecodeError);
  return ok;
}
bool status(Client *c, const Header &h, int error) {
  uint8_t b[128]; Writer w(b,sizeof b);w.header(h.type,FlagReply,h.uuid,h.request);w.s32(cc(",err"),error);
  if (error || h.type == cc("dsta") || h.type == cc("dinv"))
    IOLog("PianoVideoVT V5a: reply %c%c%c%c request %llu status %d\n",int(h.type>>24),int((h.type>>16)&255),int((h.type>>8)&255),int(h.type&255),h.request,error);
  return send(c,w,b);
}
IOService *surfaceRoot() {
  OSDictionary *matching=IOService::nameMatching("IOSurfaceRoot");
  IOService *root=matching?IOService::waitForMatchingService(matching,1000000000ULL):nullptr;
  OSSafeReleaseNULL(matching);return root;
}
IOReturn surfaceMethod(Session *s,uint32_t selector,uint32_t id,void *output=nullptr,uint32_t *bytes=nullptr) {
  uint64_t scalar=id;
  IOExternalMethodArguments a={};a.version=kIOExternalMethodArgumentsCurrentVersion;a.selector=selector;
  a.scalarInput=&scalar;a.scalarInputCount=1;a.structureOutput=output;a.structureOutputSize=bytes?*bytes:0;
  IOUserClient2022 *client=OSDynamicCast(IOUserClient2022,s->surfaces);
  const IOReturn rc=client?client->externalMethod(selector,reinterpret_cast<IOExternalMethodArgumentsOpaque *>(&a)):
    s->surfaces->callExternalMethod(selector,&a);
  if(bytes)*bytes=uint32_t(a.structureOutputSize);return rc;
}
IOReturn surfaceWriteMethod(Session *s,uint32_t selector,uint32_t id,void *output,uint32_t &bytes){
  const pianovideo::vtsurface::WriteRequest input={id,0,0}; // ordinary writable access
  IOExternalMethodArguments a={};a.version=kIOExternalMethodArgumentsCurrentVersion;a.selector=selector;
  a.structureInput=&input;a.structureInputSize=sizeof input;a.structureOutput=output;a.structureOutputSize=bytes;
  IOUserClient2022 *client=OSDynamicCast(IOUserClient2022,s->surfaces);
  const IOReturn rc=client?client->externalMethod(selector,reinterpret_cast<IOExternalMethodArgumentsOpaque *>(&a)):
    s->surfaces->callExternalMethod(selector,&a);
  bytes=uint32_t(a.structureOutputSize);return rc;
}
bool unlockSurfaceWriteId(Session *s,uint32_t &writeSurfaceID){
  if(!writeSurfaceID)return true;
  const uint32_t id=writeSurfaceID;uint32_t seed=0,bytes=sizeof seed;
  const IOReturn rc=surfaceWriteMethod(s,pianovideo::vtsurface::WriteUnlock,id,&seed,bytes);
  // A successful operation released the lock even if its output is malformed.
  if(!rc)writeSurfaceID=0;
  if(rc||bytes!=sizeof seed){failure(s,82,rc?int(rc):kBadData);return false;}
  return true;
}
static bool sm8750VtKernelSurface(){
  static int enabled=-1;
  if(enabled<0){uint32_t v=3;PE_parse_boot_argn("piano-video-vt-borrow",&v,sizeof v);enabled=v!=0;}
  return enabled!=0;
}
// When a sandboxed client's non-global IOSurface refuses by-ID lookup through a
// separate IOSurfaceRoot client (kIOReturnNotPermitted), take the IOSurface
// object directly from IOSurfaceRoot's table and validate its fields before
// writing through its prepared IOMemoryDescriptor's physical segments.
// Field offsets of the pinned 27.3 IOSurface.kext (kc273-mac17j):
//   IOSurfaceRoot: +0xd0 IOSurface ** table, +0xd8 uint32 count, +0x140 IOLock *
//   IOSurface: +0x10 id, +0x30 IOMemoryDescriptor *, +0x80 pixel format, +0x88 alloc offset, +0x90 alloc size, +0x98 plane count,
//              +0x180 plane records (56 bytes: +0 width, +8 height, +0x18 offset, +0x20 bytes per row)
static OSObject *kernelSurfaceFor(uint32_t id,contract::Surface &v){
  IOService *root=surfaceRoot();if(!root)return nullptr;
  const uint8_t *r=reinterpret_cast<const uint8_t *>(root);OSObject *found=nullptr;
  IOLock *lock=*reinterpret_cast<IOLock *const *>(r+0x140);
  if(lock){IOLockLock(lock);
    OSObject *const *table=*reinterpret_cast<OSObject *const *const *>(r+0xd0);const uint32_t count=*reinterpret_cast<const uint32_t *>(r+0xd8);
    if(table&&id<count){OSObject *o=table[id];const uint8_t *b=reinterpret_cast<const uint8_t *>(o);
      if(o&&*reinterpret_cast<const uint32_t *>(b+0x10)==id){o->retain();found=o;}}
    IOLockUnlock(lock);}
  OSSafeReleaseNULL(root);
  if(!found)return nullptr;
  const uint8_t *b=reinterpret_cast<const uint8_t *>(found);
  v=contract::Surface();v.id=id;v.base=1;v.format=*reinterpret_cast<const uint32_t *>(b+0x80);v.size=*reinterpret_cast<const uint64_t *>(b+0x90);
  v.planes=*reinterpret_cast<const uint32_t *>(b+0x98);
  const uint8_t *pl=*reinterpret_cast<const uint8_t *const *>(b+0x180);
  if(pl&&v.planes==2)for(unsigned i=0;i<2;++i){const uint8_t *q=pl+56*i;
    v.plane[i]={*reinterpret_cast<const uint64_t *>(q),*reinterpret_cast<const uint64_t *>(q+8),*reinterpret_cast<const uint64_t *>(q+0x18),
                *reinterpret_cast<const uint64_t *>(q+0x20),0};}
  return found;
}
bool lookupSurfaceInto(Session *s,uint32_t id,contract::Surface &v,pianovideo::vtsurface::Lease &lease,OSObject *&kernelSurface) {
  constexpr uint32_t bytes=0xc68;
  if(!id || lease.held() || kernelSurface){failure(s,45,kBadState);return false;}
  if (!s->surfaces) {
    IOService *root=surfaceRoot();
    const IOReturn rc=root?root->newUserClient(s->client->task,s->client->task,0,nullptr,&s->surfaces):kIOReturnNotFound;
    OSSafeReleaseNULL(root);
    if(s->surfaces)++s->surfaceOpens;
    IOLog("PianoVideoVT V5a: IOSurfaceRoot type0 pid %d status %08x client %u\n",s->client->pid,rc,unsigned(s->surfaces!=nullptr));
    if(rc || !s->surfaces){failure(s,40,int(rc));return false;}
  }
  uint8_t *result=static_cast<uint8_t *>(IOMallocZero(bytes));if(!result){failure(s,41,kNoMemory);return false;}
  uint32_t resultBytes=bytes;
  IOReturn rc=surfaceMethod(s,4,id,result,&resultBytes);
  if(rc==kIOReturnNotPermitted&&sm8750VtKernelSurface()){
    contract::Surface k;OSObject *ks=kernelSurfaceFor(id,k);
    const bool kok=ks&&contract::surface(k,s->config.s.width,s->config.s.height,s->config.pixelFormat());
    if(!kok){OSSafeReleaseNULL(ks);}
    if(kok){kernelSurface=ks;v=k;IOFree(result,bytes);return true;}
  }
  // A successful method owns both references, even if layout validation fails.
  if(!rc){lease.acquire(id);++s->surfaceLookups;}
  bool ok=!rc && resultBytes==bytes;
  if(ok)ok=contract::surfaceResult(result,bytes,id,v,s->config.s.width,s->config.s.height,s->config.pixelFormat());
  IOFree(result,bytes);if(!ok)failure(s,42,rc?int(rc):kBadData);return ok;
}
bool lookupSurface(Session *s,uint32_t id,contract::Surface &v) {
  OSSafeReleaseNULL(s->kernelSurface);
  return lookupSurfaceInto(s,id,v,s->surfaceLease,s->kernelSurface);
}
// Copy decoded active samples into a prepared destination descriptor via XNU's
// cacheable physical aperture (no per-frame kernel VM mapping or page faults),
// then clean and invalidate every written span to PoC for non-coherent readers.
bool copyToDescriptor(const Frame &f,const contract::Surface &v,IOMemoryDescriptor *md,uint64_t baseOff){
  if(!f.cpu||!md||baseOff>md->getLength()||v.size>md->getLength()-baseOff)return false;
  struct PhysicalWindow {
    IOMemoryDescriptor *md;
    uint64_t baseOff,limit;
    bool operator()(uint64_t offset,uint8_t *&va,uint64_t &len) const {
      if(offset>=limit)return false;
      IOByteCount segLen=0;
      const addr64_t pa=md->getPhysicalSegment(IOByteCount(baseOff+offset),&segLen,kIOMemoryMapperNone);
      if(!pa||!segLen)return false;
      const uint64_t maxWant=limit-offset;
      vm_size_t run=segLen<maxWant?vm_size_t(segLen):vm_size_t(maxWant);
      if(!pmap_valid_address(pa)||!pmap_valid_page(uint32_t(pa>>12)))return false;
      const vm_offset_t addr=phystokv_range(pa,&run);
      if(!addr||!run||run>maxWant||run>UINTPTR_MAX-addr)return false;
      va=reinterpret_cast<uint8_t *>(addr);
      len=uint64_t(run);
      return true;
    }
  } window{md,baseOff,v.size};
  struct Publisher {
    uintptr_t line;
    Publisher(){uint64_t ctr;__asm__ volatile("mrs %0, ctr_el0":"=r"(ctr));line=uintptr_t(4)<<((ctr>>16)&15);}
    void clean(const uint8_t *start,uint64_t length) const {
      if(!length)return;
      const uintptr_t step=line;
      const uintptr_t end=uintptr_t(start)+uintptr_t(length);
      for(uintptr_t a=uintptr_t(start)&~(step-1);;a+=step){
        __asm__ volatile("dc civac, %0"::"r"(a):"memory");
        if(end-a<=step)break;
      }
    }
    void finish() const {__asm__ volatile("dsb sy":::"memory");}
  } publisher;
  return pianovideo::vtsurface::copyAndPublishSegments(f.layout,f.length,const_cast<const uint8_t *>(f.cpu),v,window,publisher);
}
// Reuse the pinned 27.3 IOSurface layout documented above kernelSurfaceFor() with
// runtime MetaClass check (OSDynamicCast) and explicit ID + range bounds validation.
bool extractKernelSurfaceMemory(OSObject *surf,const contract::Surface &v,IOMemoryDescriptor **outMd,uint64_t *outOff){
  if(!surf||!outMd||!outOff)return false;
  *outMd=nullptr;*outOff=0;
  const uint8_t *b=reinterpret_cast<const uint8_t *>(surf);
  if(*reinterpret_cast<const uint32_t *>(b+0x10)!=v.id)return false;
  OSObject *rawMd=*reinterpret_cast<OSObject *const *>(b+0x30);
  IOMemoryDescriptor *md=OSDynamicCast(IOMemoryDescriptor,rawMd);
  const uint64_t off=*reinterpret_cast<const uint64_t *>(b+0x88);
  if(!md||off>md->getLength()||v.size>md->getLength()-off)return false;
  *outMd=md;*outOff=off;
  return true;
}
bool lockSurfaceWrite(Session *s,uint32_t id,uint32_t &writeSurfaceID,contract::Surface &outV,uint32_t width,uint32_t height,uint32_t format,bool fatalOnError=true){
  if(writeSurfaceID)return false;
  constexpr uint32_t resultSize=0xc68;
  uint8_t *result=static_cast<uint8_t *>(IOMallocZero(resultSize));
  if(!result){if(fatalOnError)failure(s,80,kNoMemory);return false;}
  uint32_t bytes=resultSize;
  const IOReturn locked=surfaceWriteMethod(s,pianovideo::vtsurface::WriteLock,id,result,bytes);
  if(!locked)writeSurfaceID=id;
  const bool valid=!locked && bytes==resultSize && contract::surfaceResult(result,bytes,id,outV,width,height,format);
  IOFree(result,resultSize);
  if(!valid){if(fatalOnError)failure(s,81,locked?int(locked):kBadData);(void)unlockSurfaceWriteId(s,writeSurfaceID);return false;}
  return true;
}
bool copyFrameWithSurface(Session *s,const Frame &f,const contract::Surface &lookup,uint32_t &writeSurfaceID,OSObject *&kernelSurface) {
  if(kernelSurface){
    OSObject *surf=kernelSurface;kernelSurface=nullptr;
    const uint8_t *b=reinterpret_cast<const uint8_t *>(surf);
    IOMemoryDescriptor *md=*reinterpret_cast<IOMemoryDescriptor *const *>(b+0x30);const uint64_t off=*reinterpret_cast<const uint64_t *>(b+0x88);
    bool ok=false;
    if(md&&off<=md->getLength()&&lookup.size<=md->getLength()-off&&!md->prepare()){
      ok=copyToDescriptor(f,lookup,md,off);
      if(md->complete())ok=false;
    }
    surf->release();
    if(!ok)failure(s,91,kNoMemory);
    return ok;
  }
  if(writeSurfaceID || !f.memory || f.memory->getLength()<f.length || !f.cpu || !contract::layout(f.layout,f.length) || !contract::surface(lookup,f.layout.width,f.layout.height,f.layout.format)){failure(s,60,kBadData);return false;}
  contract::Surface v;
  if(!lockSurfaceWrite(s,lookup.id,writeSurfaceID,v,f.layout.width,f.layout.height,f.layout.format))return false;
  IOMemoryDescriptor *mem=IOMemoryDescriptor::withAddressRange(v.base,v.size,kIODirectionInOut,s->client->task);
  const IOReturn prepared=mem?mem->prepare():kIOReturnNoMemory;
  if(prepared){OSSafeReleaseNULL(mem);failure(s,61,int(prepared));unlockSurfaceWriteId(s,writeSurfaceID);return false;}
  ++s->maps;
  bool ok=copyToDescriptor(f,v,mem,0);
  const IOReturn completed=mem->complete();mem->release();--s->maps;
  if(completed){failure(s,83,int(completed));ok=false;}
  const bool unlocked=unlockSurfaceWriteId(s,writeSurfaceID);ok=ok&&unlocked;
  if(!ok)failure(s,62,kNoMemory);
  return ok;
}
bool copyFrame(Session *s,const Frame &f,const contract::Surface &lookup) {
  return copyFrameWithSurface(s,f,lookup,s->writeSurfaceID,s->kernelSurface);
}
uint64_t nowUs(){uint64_t t;clock_get_uptime(&t);uint64_t ns;absolutetime_to_nanoseconds(t,&ns);return ns/1000;}
uint64_t nowMs(){uint64_t t;clock_get_uptime(&t);uint64_t ns;absolutetime_to_nanoseconds(t,&ns);return ns/1000000;}
bool releaseSurfaceLease(Session *s,pianovideo::vtsurface::Lease &lease,uint32_t writeSurfaceID){
  // An unsuccessful unlock remains owned until session client close. Never
  // invalidate a handle or advertise another picture while its write is live.
  if(writeSurfaceID)return false;
  struct Methods {
    Session *s;
    int call(uint32_t selector,uint32_t id){
      const IOReturn rc=surfaceMethod(s,selector,id);
      if(!rc){if(selector==pianovideo::vtsurface::Invalidate)++s->surfaceInvalidates;else ++s->surfaceReleases;}
      if(rc)failure(s,selector==pianovideo::vtsurface::Invalidate?43:44,int(rc));
      return int(rc);
    }
  } methods{s};
  return lease.dispose(methods);
}
bool releaseSurface(Session *s){return releaseSurfaceLease(s,s->surfaceLease,s->writeSurfaceID);}
bool releaseZcRawSurface(Session *s,Session::ZcRaw &zr){
  bool ok=true;
  if(zr.writeSurfaceID)ok=unlockSurfaceWriteId(s,zr.writeSurfaceID);
  if(zr.lease.held())ok=releaseSurfaceLease(s,zr.lease,zr.writeSurfaceID)&&ok;
  OSSafeReleaseNULL(zr.kernelSurface);
  return ok;
}
void closeSurface(Session *s){
  for(auto &zr:s->zcRaw){OSSafeReleaseNULL(zr.kernelSurface);zr.lease.closed();zr.writeSurfaceID=0;}
  OSSafeReleaseNULL(s->kernelSurface);
  if(s->surfaces){s->surfaces->clientClose();OSSafeReleaseNULL(s->surfaces);
    ++s->surfaceCloses;s->surfaceLease.closed();s->writeSurfaceID=0;}
}
bool request(Session *s,Writer &w,const uint8_t *b,uint64_t id,uint32_t type){
  // Queue transport while holding the cancellation fence. The send callback
  // only appends to the receive queue; selector3/guest ACK runs independently.
  IOLockLock(s->lock);const bool admitted=!s->stopping&&!s->invalidating&&!s->firstError&&s->guest.begin(id,type,nowMs());
  s->replyHasSurface=false;s->replyError=kDecodeError;
  const bool ok=admitted&&send(s->client,w,b);IOLockUnlock(s->lock);
  if(!ok)failure(s,30,kDecodeError);return ok;
}
// Caller holds the session lock; exactly one original reply may be claimed.
bool syncReply(Session *s,pianovideo::stream::Record &f,int error){
  const bool success=!error&&!s->stopping&&!s->invalidating&&!s->firstError;
  const uint64_t id=f.completion.claimReply(success,nowMs());
  if(!id)return false;
  uint8_t b[128];Writer w(b,sizeof b);w.header(cc("dfrm"),FlagReply,s->uuid,id);
  w.s32(cc(",err"),success?0:(error?error:kDecodeError));w.u32(cc(",inf"),0);
  return send(s->client,w,b);
}
void emitFrame(Session *s,int error,const uint8_t *uuid=nullptr){
  IOLockLock(s->lock);auto *record=s->currentAccepted?s->frames.find(s->currentToken):nullptr;
  const bool allowed=!s->stopping&&!s->invalidating&&!s->firstError&&(!record||(!record->completion.expired(nowMs())&&record->completion.claimEmit()));
  const uint32_t async=record?(record->flags&1):1;IOLockUnlock(s->lock);
  if(!allowed)return;
  uint8_t b[192];const uint64_t id=s->nextRequest++;Writer w(b,sizeof b);
  w.header(cc("Demt"),FlagHostRequest,s->uuid,id);w.s64(cc(",frm"),int64_t(s->currentToken));w.s32(cc(",err"),error);
  // Asynchronous=1, FrameDropped=2. A NULL no-output completion has no Dbuf UUID.
  w.u32(cc(",inf"),contract::completionInfo(async,uuid!=nullptr,error));if(uuid)w.uuid(cc(",uui"),uuid);
  s->currentError=error;s->currentImage=uuid&&!error;
  const bool sent=request(s,w,b,id,cc("Demt"));
  IOLockLock(s->lock);s->currentEmitted=sent;if(s->currentAccepted){auto *f=s->frames.find(s->currentToken);if(f){f->completion.sent(sent);if(sent||f->completion.synchronous)f->phase=pianovideo::stream::Phase::Emitted;}}IOLockUnlock(s->lock);
}
void settleCurrent(Session *s){
  IOLockLock(s->lock);
  if(s->currentAccepted && !s->frames.retire(s->currentToken) && !s->stopping){
    IOLockUnlock(s->lock);failure(s,73,kBadState);return;
  }
  s->guest.clear();s->current=false;s->currentAccepted=false;s->currentEmitted=false;
  IOLockUnlock(s->lock);
}
bool sendDbuf(Session *s,uint64_t token){
  uint8_t b[128];const uint64_t id=s->nextRequest++;Writer w(b,sizeof b);
  w.header(cc("Dbuf"),FlagHostRequest,s->uuid,id);w.s64(cc(",frm"),int64_t(token));
  return request(s,w,b,id,cc("Dbuf"));
}
bool deliverStageA(Session *s,uint32_t surfaceID,const uint8_t uuid[16],bool hasSurface,int replyError){
  contract::Surface v;bool ok=!replyError&&hasSurface&&lookupSurface(s,surfaceID,v);
  IOLockLock(s->lock);const bool cancelled=s->stopping;IOLockUnlock(s->lock);
  if(ok&&!cancelled){
    const uint64_t copyStart=nowUs();
    ok=copyFrame(s,s->frame,v);
    if(ok){
      const uint64_t copyUs=nowUs()-copyStart;
      ++s->copyFrames;
      s->copyTotalUs+=copyUs;
      if(copyUs>s->copyMaxUs)s->copyMaxUs=copyUs;
    }
  }else ok=false;
  OSSafeReleaseNULL(s->kernelSurface);
  const bool disposed=releaseSurface(s);ok=ok&&disposed;
  const int released=piano_video_native_frame_release_ext(s->native,&s->frame,0,-1,false);
  if(released){failure(s,74,released);return false;}
  if(cancelled)return false;
  emitFrame(s,ok?0:kDecodeError,hasSurface?uuid:nullptr);
  return true;
}
// Caller holds the session lock. A deferred success becomes DMA-eligible only
// after its actual reply is in the receive queue. Never wait inside selector3:
// its caller holds the guest send mutex needed by Dbuf/Demt acknowledgement.
bool answerAdmission(Session *s,pianovideo::stream::Record &f,uint64_t id,bool deferred=false){
  // Cancellation may have happened between the worker's loop check and this
  // lock acquisition. Test it atomically with success enqueue/publication.
  if(s->stopping||s->invalidating||s->firstError||f.phase!=pianovideo::stream::Phase::Admitting)return false;
  uint8_t b[128];Writer w(b,sizeof b);w.header(cc("dfrm"),FlagReply,s->uuid,id);
  w.s32(cc(",err"),0);w.u32(cc(",inf"),1);
  const bool sent=send(s->client,w,b);
  if(sent)s->frames.publish(f.token);
  else {
    // Only an immediate selector return can transfer completion ownership to
    // Apple's transport-error path. A deferred request still needs its reply.
    if(!deferred)f.phase=pianovideo::stream::Phase::Emitted;
    s->stopping=true;
  }
  return sent;
}
void attributes(Session *s,uint32_t codedW,uint32_t codedH);
void worker(void *arg,wait_result_t){
  Session *s=static_cast<Session *>(arg);thread_set_thread_name(current_thread(),"piano-video-v6");
  const uint64_t irqStart=piano_video_native_irq_count();
  for(;;){
    // Capture event generation before checking session state and HFI queues so
    // any decoder IRQ or client message arriving mid-pass skips blocking.
    const uint32_t seen=piano_video_native_event_seq();
    bool progress=false;
    IOLockLock(s->lock);const bool stopping=s->stopping||s->firstError;IOLockUnlock(s->lock);if(stopping)break;
    IOLockLock(s->lock);
    auto *admission=s->frames.nextAdmission();
    bool expired=false;
    for(const auto &f:s->frames.frames)if(f.phase!=pianovideo::stream::Phase::Free&&f.completion.expired(nowMs()))expired=true;
    if(admission&&!s->stopping&&!s->invalidating&&!s->firstError){
      auto &in=s->inputs[unsigned(admission-s->frames.frames)];
      expired=expired||(in.reply&&nowMs()>=in.deadline);
      if(!expired&&in.reply&&s->frames.replyReady()){
        const uint64_t reply=in.reply;
        if(answerAdmission(s,*admission,reply,true)){in.reply=in.deadline=0;progress=true;}
      }
    }
    const bool admissionStopped=s->stopping||s->invalidating||s->firstError;
    IOLockUnlock(s->lock);
    // QT's asynchronous PV request has a 1.1 s reply deadline. A held reply
    // must fail explicitly while there is still time to wake that caller.
    if(expired){failure(s,77,kDecodeError);break;}
    if(admissionStopped)break;
    // StartSession already prepared input. Observe idle HFI errors too, before
    // the first AU and while waiting for a guest surface or Demt ACK.
    {const int rc=piano_video_native_poll(s->native,&s->frame);if(rc<0){failure(s,70,rc);break;}if(!rc)progress=true;}
    IOLockLock(s->lock);const uint32_t stage=s->guest.type;const bool replied=s->guest.replied;
    const int replyError=s->replyError;const bool hasSurface=s->replyHasSurface;
    const uint32_t surfaceID=s->replySurfaceID;uint8_t uuid[16];memcpy(uuid,s->replyUuid,16);
    const bool timedOut=s->guest.expired(nowMs());
    IOLockUnlock(s->lock);
    if(timedOut){failure(s,30,kDecodeError);break;}
    if(stage&&replied){
      progress=true;
      if(stage==cc("Dbuf")){
        if(s->zcDbufPending){
          IOLockLock(s->lock);s->guest.clear();const bool cancelled=s->stopping;IOLockUnlock(s->lock);
          s->zcDbufPending=false;s->zcDbufToken=0;s->zcDbufFrameIdx=-1;
          if(cancelled)break;
          if(replyError||!hasSurface){
            const int freeIdx=piano_video_native_raw_free_index(s->native);
            if(freeIdx<0){failure(s,31,replyError?replyError:kDecodeError);break;}
            const int rrc=piano_video_native_raw_requeue(s->native,uint32_t(freeIdx),0,-1);
            if(rrc){failure(s,74,rrc);break;}
            ++s->zcRefused;
            if(s->zcRefused==1||strcmp(s->zcLastRefusal,"dbuf-unavailable"))
              IOLog("PianoVideoVT: zerocopy copy-fallback dbuf-unavailable session %u err %d surf %u\n",
                    s->native,replyError,unsigned(hasSurface));
            s->zcLastRefusal="dbuf-unavailable";
          }else{
            bool dupActive=false;
            for(unsigned j=0;j<pianovideo::stream::Raws;++j)
              if(s->zcRaw[j].active&&s->zcRaw[j].surfaceID==surfaceID){dupActive=true;break;}
            if(dupActive){failure(s,86,kBadState);break;}
            contract::Surface v;pianovideo::native::Layout l;
            pianovideo::vtsurface::Lease tmpLease;OSObject *tmpKs=nullptr;uint32_t tmpWriteId=0;
            const bool gotLayout=piano_video_native_layout(s->native,&l);
            const bool gotSurf=gotLayout&&lookupSurfaceInto(s,surfaceID,v,tmpLease,tmpKs);
            if(!gotSurf){
              OSSafeReleaseNULL(tmpKs);
              if(tmpLease.held())(void)releaseSurfaceLease(s,tmpLease,0);
              failure(s,42,kBadData);break;
            }
            const int freeIdx=piano_video_native_raw_free_index(s->native);
            if(freeIdx<0||freeIdx>=int(pianovideo::stream::Raws)||s->zcRaw[freeIdx].active){
              OSSafeReleaseNULL(tmpKs);
              if(tmpLease.held())(void)releaseSurfaceLease(s,tmpLease,0);
              failure(s,75,kBadState);break;
            }
            uint64_t allocOff=0,bindOffset=0;IOMemoryDescriptor *md=nullptr;OSObject *ks=nullptr;bool ownMd=false;
            if(tmpKs){
              if(extractKernelSurfaceMemory(tmpKs,v,&md,&allocOff))bindOffset=allocOff+v.plane[0].offset;
            }else if(sm8750VtKernelSurface()){
              contract::Surface kv;
              ks=kernelSurfaceFor(surfaceID,kv);
              if(ks&&kv.size==v.size&&kv.plane[0].offset==v.plane[0].offset&&kv.plane[0].stride==v.plane[0].stride&&
                 kv.plane[1].offset==v.plane[1].offset&&kv.plane[1].stride==v.plane[1].stride&&
                 contract::surface(kv,s->config.s.width,s->config.s.height,s->config.pixelFormat())){
                if(extractKernelSurfaceMemory(ks,kv,&md,&allocOff))bindOffset=allocOff+v.plane[0].offset;
              }
            }
            const auto plan=contract::zeroCopyPlan(l,v,allocOff,pianovideo::vsmmu::kZeroCopyBytes);
            const bool forceCopy10Bit=l.bitdepth>8;
            if(!md&&!forceCopy10Bit&&plan.ok()&&!tmpKs&&v.base){
              md=IOMemoryDescriptor::withAddressRange(v.base+v.plane[0].offset,l.bytes,kIODirectionInOut,s->client->task);
              ownMd=md!=nullptr;
              bindOffset=0;
            }
            const char *refusal=forceCopy10Bit?"bitdepth10":(plan.refused?plan.refused:(!md?"memory":nullptr));
            if(!refusal&&tmpLease.held()){
              contract::Surface lockedV;
              if(!lockSurfaceWrite(s,surfaceID,tmpWriteId,lockedV,s->config.s.width,s->config.s.height,s->config.pixelFormat(),false)||
                 lockedV.base!=v.base||lockedV.size!=v.size||lockedV.plane[0].offset!=v.plane[0].offset||
                 lockedV.plane[0].stride!=v.plane[0].stride||lockedV.plane[1].offset!=v.plane[1].offset||
                 lockedV.plane[1].stride!=v.plane[1].stride){
                if(tmpWriteId)(void)unlockSurfaceWriteId(s,tmpWriteId);
                refusal="lock";
              }
            }
            uint32_t zcIova=0;int zcSlot=-1;int bindRc=0;
            if(!refusal){
              bindRc=piano_video_native_zerocopy_bind(s->native,md,bindOffset,l.bytes,&zcIova,&zcSlot);
              if(bindRc==pianovideo::kErrSmmu){
                if(ownMd)md->release();
                OSSafeReleaseNULL(ks);
                if(tmpWriteId)(void)unlockSurfaceWriteId(s,tmpWriteId);
                if(tmpLease.held())(void)releaseSurfaceLease(s,tmpLease,tmpWriteId);
                OSSafeReleaseNULL(tmpKs);
                failure(s,70,bindRc);break;
              }
              if(bindRc==1)refusal="slot-busy";
              else if(bindRc==pianovideo::kErrNoMemory)refusal="slots-full";
              else if(bindRc!=0)refusal="memory";
              if(refusal&&tmpWriteId)(void)unlockSurfaceWriteId(s,tmpWriteId);
            }
            if(ownMd)md->release();
            OSSafeReleaseNULL(ks);
            if(!refusal){
              const int rrc=piano_video_native_raw_requeue(s->native,uint32_t(freeIdx),zcIova,zcSlot);
              if(rrc){
                piano_video_native_zerocopy_release_inflight(s->native,zcSlot);
                if(tmpWriteId)(void)unlockSurfaceWriteId(s,tmpWriteId);
                if(tmpLease.held())(void)releaseSurfaceLease(s,tmpLease,tmpWriteId);
                OSSafeReleaseNULL(tmpKs);
                failure(s,74,rrc);break;
              }
              auto &zr=s->zcRaw[freeIdx];
              zr.active=true;zr.direct=true;zr.iova=zcIova;zr.slot=zcSlot;zr.surfaceID=surfaceID;
              memcpy(zr.uuid,uuid,16);zr.surface=v;zr.lease=tmpLease;zr.writeSurfaceID=tmpWriteId;zr.kernelSurface=tmpKs;
              if(!s->zcLoggedBound){
                s->zcLoggedBound=true;
                IOLog("PianoVideoVT: zerocopy bound session %u slot %d iova %08x bytes %u\n",s->native,zcSlot,zcIova,l.bytes);
              }
            }else{
              ++s->zcRefused;
              if(s->zcRefused==1||strcmp(s->zcLastRefusal,refusal))
                IOLog("PianoVideoVT: zerocopy copy-fallback %s session %u sid %u fmt %08x/%08x p0 %llu/%llu p1 %llu/%llu want %u/%u crop %u/%u bindRc %d\n",
                      refusal,s->native,surfaceID,v.format,l.format,v.plane[0].offset,v.plane[0].stride,
                      v.plane[1].offset,v.plane[1].stride,l.stride,l.uvOffset,l.cropLeft,l.cropTop,bindRc);
              s->zcLastRefusal=refusal;
              const int rrc=piano_video_native_raw_requeue(s->native,uint32_t(freeIdx),0,-1);
              if(rrc){
                if(tmpLease.held())(void)releaseSurfaceLease(s,tmpLease,tmpWriteId);
                OSSafeReleaseNULL(tmpKs);
                failure(s,74,rrc);break;
              }
              auto &zr=s->zcRaw[freeIdx];
              zr.active=true;zr.direct=false;zr.iova=0;zr.slot=-1;zr.surfaceID=surfaceID;
              memcpy(zr.uuid,uuid,16);zr.surface=v;zr.lease=tmpLease;zr.writeSurfaceID=tmpWriteId;zr.kernelSurface=tmpKs;
            }
          }
        }else{
          if(!deliverStageA(s,surfaceID,uuid,hasSurface,replyError))break;
        }
      }else{
        if(replyError){failure(s,31,replyError);break;}
        if(s->currentAccepted&&s->currentImage)droidvm_vthost_frames_out=droidvm_vthost_frames_out+1;
        IOLockLock(s->lock);auto *completed=s->currentAccepted?s->frames.find(s->currentToken):nullptr;
        bool syncFailed=false;
        if(completed){
          if(!completed->completion.ack())syncFailed=true;
          else if(completed->completion.synchronous&&!syncReply(s,*completed,s->currentError))syncFailed=true;
        }
        IOLockUnlock(s->lock);
        if(syncFailed){failure(s,78,kDecodeError);break;}
        settleCurrent(s);
      }
    }
    if(!s->current&&!s->zcDbufPending){
      contract::RejectedFrame rejected;
      IOLockLock(s->lock);const bool reject=s->rejected.pop(rejected);IOLockUnlock(s->lock);
      if(reject){progress=true;s->current=true;s->currentToken=uint64_t(rejected.token);s->currentAccepted=false;emitFrame(s,rejected.error);}
      else if(s->frame.memory||s->frame.noOutput){
        progress=true;
        IOLockLock(s->lock);auto *f=s->frames.find(s->frame.token);
        const bool valid=f&&f->phase==pianovideo::stream::Phase::Submitted;
        const uint32_t flags=valid?f->flags:0;
        const int fIdx=valid?int(f-s->frames.frames):-1;
        if(valid)f->phase=pianovideo::stream::Phase::Delivering;
        IOLockUnlock(s->lock);
        if(!valid){failure(s,75,kBadData);break;}
        s->current=true;s->currentAccepted=true;s->currentToken=s->frame.token;
        if((flags&2)||s->frame.noOutput){
          uint32_t nextIova=0;int nextSlot=-1;bool requeue=false;
          if(s->frame.index!=~0u&&s->frame.index<pianovideo::stream::Raws&&s->zcRaw[s->frame.index].active){
            auto &zr=s->zcRaw[s->frame.index];
            if((zr.direct&&zr.slot!=s->frame.zeroCopySlot)||(!zr.direct&&s->frame.zeroCopySlot>=0)){failure(s,75,kBadData);break;}
            nextIova=zr.direct?zr.iova:0;nextSlot=zr.direct?zr.slot:-1;requeue=true;
          }else if(s->frame.zeroCopySlot>=0){failure(s,75,kBadData);break;}
          const int released=piano_video_native_frame_release_ext(s->native,&s->frame,nextIova,nextSlot,requeue);
          if(released){failure(s,74,released);break;}emitFrame(s,0);
        }else if(s->frame.index<pianovideo::stream::Raws&&s->zcRaw[s->frame.index].active){
          auto &zr=s->zcRaw[s->frame.index];
          if((zr.direct&&zr.slot!=s->frame.zeroCopySlot)||(!zr.direct&&s->frame.zeroCopySlot>=0)){failure(s,75,kBadData);break;}
          uint8_t zcUuid[16];memcpy(zcUuid,zr.uuid,16);
          if(zr.direct){
            const int released=piano_video_native_frame_release_ext(s->native,&s->frame,0,-1,false);
            if(released){(void)releaseZcRawSurface(s,zr);zr={};failure(s,74,released);break;}
            const bool ok=releaseZcRawSurface(s,zr);
            zr={};
            if(ok)++s->zcFrames;
            emitFrame(s,ok?0:kDecodeError,zcUuid);
          }else{
            const uint64_t copyStart=nowUs();
            bool ok=copyFrameWithSurface(s,s->frame,zr.surface,zr.writeSurfaceID,zr.kernelSurface);
            if(ok){
              const uint64_t copyUs=nowUs()-copyStart;
              ++s->copyFrames;s->copyTotalUs+=copyUs;if(copyUs>s->copyMaxUs)s->copyMaxUs=copyUs;
            }
            const bool disposed=releaseZcRawSurface(s,zr);ok=ok&&disposed;
            zr={};
            const int released=piano_video_native_frame_release_ext(s->native,&s->frame,0,-1,false);
            if(released){failure(s,74,released);break;}
            emitFrame(s,ok?0:kDecodeError,zcUuid);
          }
        }else{
          if(s->frame.zeroCopySlot>=0){failure(s,75,kBadData);break;}
          uint64_t dbufTok=s->currentToken;
          IOLockLock(s->lock);
          if(fIdx>=0&&!s->frameDbufSent[fIdx]){
            s->frameDbufSent[fIdx]=true;
          }else{
            dbufTok=0;
            int bestIdx=-1;uint64_t bestSerial=UINT64_MAX;
            for(unsigned i=0;i<pianovideo::stream::Credits;++i){
              const auto &lf=s->frames.frames[i];
              if((lf.phase==pianovideo::stream::Phase::Queued||lf.phase==pianovideo::stream::Phase::SyncQueued||
                  lf.phase==pianovideo::stream::Phase::Submitted)&&
                 !(lf.flags&2)&&!s->frameDbufSent[i]&&!s->inputs[i].dropNoOutput&&lf.serial<bestSerial){
                bestSerial=lf.serial;bestIdx=int(i);
              }
            }
            if(bestIdx>=0){s->frameDbufSent[bestIdx]=true;dbufTok=s->frames.frames[bestIdx].token;}
          }
          IOLockUnlock(s->lock);
          if(dbufTok){
            sendDbuf(s,dbufTok);
          }else{
            failure(s,75,kBadState);break;
          }
        }
      }
    }
    if(s->zcReady&&!s->current&&!s->zcDbufPending&&!s->frame.memory&&!s->frame.noOutput){
      const int freeIdx=piano_video_native_raw_free_index(s->native);
      if(freeIdx>=0){
        IOLockLock(s->lock);
        int pickIdx=-1;uint64_t pickSerial=UINT64_MAX,pickTok=0;bool pickNoOut=false;
        for(unsigned i=0;i<pianovideo::stream::Credits;++i){
          const auto &f=s->frames.frames[i];
          if((f.phase==pianovideo::stream::Phase::Queued||f.phase==pianovideo::stream::Phase::SyncQueued||
              f.phase==pianovideo::stream::Phase::Submitted)&&!s->frameDbufSent[i]&&!s->inputs[i].dropNoOutput&&f.serial<pickSerial){
            pickSerial=f.serial;pickIdx=int(i);pickTok=f.token;pickNoOut=(f.flags&2)!=0;
          }
        }
        if(pickIdx>=0){
          s->frameDbufSent[pickIdx]=true;
          if(!pickNoOut){s->zcDbufPending=true;s->zcDbufToken=pickTok;s->zcDbufFrameIdx=pickIdx;}
        }
        IOLockUnlock(s->lock);
        if(pickIdx>=0){
          progress=true;
          if(pickNoOut){
            const int rrc=piano_video_native_raw_requeue(s->native,uint32_t(freeIdx),0,-1);
            if(rrc){failure(s,74,rrc);break;}
          }else if(!sendDbuf(s,pickTok)){s->zcDbufPending=false;s->zcDbufToken=0;s->zcDbufFrameIdx=-1;break;}
        }
      }
    }
    // Submit the oldest accepted AU, or complete a dropped initial RASL frame
    // directly with a null image without touching HFI or Dbuf. EBD releases
    // DMA input, never frame credit.
    IOLockLock(s->lock);
    auto *queued=s->frames.nextQueued();int chosen=queued?int(queued-s->frames.frames):-1;
    const bool dropChosen=chosen>=0&&s->inputs[chosen].dropNoOutput;
    if(dropChosen){
      bool earlierInFlight=false;
      for(unsigned i=0;i<pianovideo::stream::Credits;++i){
        const auto &f=s->frames.frames[i];
        if(f.phase!=pianovideo::stream::Phase::Free&&f.serial<queued->serial){earlierInFlight=true;break;}
      }
      if(earlierInFlight||s->current||s->zcDbufPending||s->frame.memory||s->frame.noOutput){
        chosen=-1;
      }else{
        s->inputs[chosen].dropNoOutput=false;
        queued->phase=pianovideo::stream::Phase::Delivering;
        s->current=true;s->currentAccepted=true;s->currentToken=queued->token;
      }
    }else if(chosen>=0&&s->zcReady&&!(queued->flags&2)&&!s->frameDbufSent[chosen]){
      chosen=-1;
    }
    IOLockUnlock(s->lock);
    if(dropChosen&&chosen>=0){
      progress=true;
      emitFrame(s,0);
    }else if(chosen>=0){
      auto &in=s->inputs[chosen];auto &record=s->frames.frames[chosen];
      const int rc=piano_video_native_submit(s->native,in.bytes,in.size,record.token,&s->config);
      if(rc<0){failure(s,70,rc);break;}
      if(!rc){
        progress=true;
        IOFree(in.bytes,in.allocBytes);in={};
        IOLockLock(s->lock);if(!s->stopping)record.phase=pianovideo::stream::Phase::Submitted;IOLockUnlock(s->lock);
        if(!s->zcReady){
          if(!piano_video_native_zerocopy_init(s->native)){failure(s,70,kNoMemory);break;}
          pianovideo::native::Layout l;
          if(!piano_video_native_layout(s->native,&l)){failure(s,70,kBadState);break;}
          const auto wantA=pianovideo::zerocopy::directAttributes(l.width,l.height,l.codedWidth,l.codedHeight,l.bitdepth);
          if(wantA.extendedPixelsRight!=s->dpbaExtRight||wantA.extendedPixelsBottom!=s->dpbaExtBottom)
            attributes(s,l.codedWidth,l.codedHeight);
          s->zcReady=true;
        }
      }
    }
    IOLockLock(s->lock);const bool finish=s->finishWanted;const bool rejectedPending=s->rejected.count!=0;IOLockUnlock(s->lock);
    if(finish&&chosen<0&&!s->current&&!s->zcDbufPending&&!s->frame.memory&&!s->frame.noOutput&&!rejectedPending){
      // This endpoint requires decode-order output and one complete picture per
      // AU. Keep pumping those pictures and their guest ACKs; Finish is a join,
      // not EOS. Even preroll calls it with its ready first picture in flight.
      // A stuck native picture still reaches the existing progress timeout.
      IOLockLock(s->lock);const bool done=s->frames.pending==0;
      Header h;h.type=cc("dfin");h.request=s->finishRequest;memcpy(h.uuid,s->uuid,16);
      const bool answered=done&&!s->stopping&&!s->invalidating&&!s->firstError;
      if(answered){s->finishWanted=false;status(s->client,h,0);progress=true;}
      IOLockUnlock(s->lock);
    }
    if(progress)continue;
    // Block until decoder IRQ, client input/reply/finish, stop/invalidate, or
    // the nearest active progress/guest/admission deadline (no periodic polling).
    const uint64_t nativeDeadlineUs=piano_video_native_deadline_us(s->native);
    uint64_t deadlineUs=nativeDeadlineUs;
    IOLockLock(s->lock);
    const bool stoppingNow=s->stopping||s->invalidating||s->firstError;
    const bool guestWaiting=s->guest.type&&!s->guest.replied;
    if(guestWaiting){
      const uint64_t d=s->guest.deadline*1000ull;
      if(d<deadlineUs)deadlineUs=d;
    }
    for(const auto &f:s->frames.frames){
      if(f.phase!=pianovideo::stream::Phase::Free&&f.completion.synchronous&&!f.completion.replied){
        const uint64_t d=f.completion.deadline*1000ull;
        if(d<deadlineUs)deadlineUs=d;
      }
    }
    for(unsigned i=0;i<pianovideo::stream::Credits;++i){
      if(s->inputs[i].reply){
        const uint64_t d=s->inputs[i].deadline*1000ull;
        if(d<deadlineUs)deadlineUs=d;
      }
    }
    IOLockUnlock(s->lock);
    if(stoppingNow)continue;
    const uint64_t irqBefore=piano_video_native_irq_count();
    const int waited=piano_video_native_wait(seen,deadlineUs);
    if(waited==1||waited==2)++s->workerWakeups;
    if((waited==2||waited==3)&&nativeDeadlineUs!=UINT64_MAX&&!guestWaiting&&piano_video_native_irq_count()==irqBefore){
      ++s->irqMissed;
      IOLog("PianoVideoVT: progress timeout without decoder IRQ, polling HFI queue (session %u missed %llu irqs %llu)\n",
            s->native,(unsigned long long)s->irqMissed,(unsigned long long)irqBefore);
      if(deadlineUs<nativeDeadlineUs){
        // Admission/sync timeout fired before nativeDeadlineUs: still poll HFI once.
        const int rc=piano_video_native_poll(s->native,&s->frame);
        if(rc<0){failure(s,70,rc);break;}
      }
    }
  }
  // Cancellation suppresses success before STOP/CLOSE. Old epoch replies cannot
  // enter a new session: teardown joins this worker before releasing the client.
  IOLockLock(s->lock);const bool invalidated=s->invalidating;s->stopping=true;s->guest.cancel();
  const bool finish=s->finishWanted;const uint64_t finishID=s->finishRequest;s->finishWanted=false;
  // Error dispositions are sent exactly once. Invalidation instead aborts the
  // old epoch and joins; it never sends a successful late frame.
  if(!invalidated && s->current && !s->currentAccepted && !s->currentEmitted){
    uint8_t b[160];Writer w(b,sizeof b);w.header(cc("Demt"),FlagHostRequest,s->uuid,s->nextRequest++);
    w.s64(cc(",frm"),int64_t(s->currentToken));w.s32(cc(",err"),kDecodeError);w.u32(cc(",inf"),3);
    IOLockUnlock(s->lock);send(s->client,w,b);IOLockLock(s->lock);
  }
  // A synchronous original always has one reply owner, including cancel,
  // native timeout, failed Dbuf/Demt send and failed guest ACK. Never emit a
  // second frame after a Demt attempt or authorize a late successful reply.
  for(auto &f:s->frames.frames)if(f.phase!=pianovideo::stream::Phase::Free&&f.completion.synchronous){
    syncReply(s,f,kDecodeError);f.phase=pianovideo::stream::Phase::Emitted;
  }
  // A held dfrm never became eligible. Its nonzero reply lets the Apple PV
  // decoder complete that token itself; do not also send a Demt for it.
  for(unsigned i=0;i<pianovideo::stream::Credits;++i)if(s->inputs[i].reply){
    Header h;h.type=cc("dfrm");h.request=s->inputs[i].reply;memcpy(h.uuid,s->uuid,16);
    s->inputs[i].reply=s->inputs[i].deadline=0;s->frames.frames[i].phase=pianovideo::stream::Phase::Emitted;
    IOLockUnlock(s->lock);status(s->client,h,kDecodeError);IOLockLock(s->lock);
  }
  contract::RejectedFrame rejection;
  while(s->rejected.pop(rejection))if(!invalidated){
    uint8_t b[160];Writer w(b,sizeof b);w.header(cc("Demt"),FlagHostRequest,s->uuid,s->nextRequest++);
    w.s64(cc(",frm"),rejection.token);w.s32(cc(",err"),kDecodeError);w.u32(cc(",inf"),3);
    IOLockUnlock(s->lock);send(s->client,w,b);IOLockLock(s->lock);
  }
  if(!invalidated)for(auto &f:s->frames.frames)if(f.phase!=pianovideo::stream::Phase::Free && f.phase!=pianovideo::stream::Phase::Emitted&&f.completion.needsErrorEmit()){
    uint8_t b[160];Writer w(b,sizeof b);w.header(cc("Demt"),FlagHostRequest,s->uuid,s->nextRequest++);
    w.s64(cc(",frm"),int64_t(f.token));w.s32(cc(",err"),kDecodeError);w.u32(cc(",inf"),3);
    IOLockUnlock(s->lock);send(s->client,w,b);IOLockLock(s->lock);f.phase=pianovideo::stream::Phase::Emitted;
  }
  s->frames.cancel();IOLockUnlock(s->lock);
  piano_video_native_cancel(s->native);
  if(s->frame.memory||s->frame.noOutput)piano_video_native_frame_release(s->native,&s->frame);
  s->closeError=piano_video_native_close(s->native);
  for(auto &zr:s->zcRaw){(void)releaseZcRawSurface(s,zr);zr={};}
  closeSurface(s);
  IOLog("PianoVideoVT V6p: surface final lookup %u invalidate %u release %u held %u maps %u open %u close %u\n",
    s->surfaceLookups,s->surfaceInvalidates,s->surfaceReleases,unsigned(s->surfaceLease.held()),s->maps,s->surfaceOpens,s->surfaceCloses);
  s->zcReady=false;s->zcDbufPending=false;s->zcDbufToken=0;s->zcDbufFrameIdx=-1;
  for(unsigned i=0;i<pianovideo::stream::Credits;++i)s->frameDbufSent[i]=false;
  for(auto &in:s->inputs)if(in.bytes){IOFree(in.bytes,in.allocBytes);in={};}
  if(finish){Header h;h.type=cc("dfin");h.request=finishID;memcpy(h.uuid,s->uuid,16);status(s->client,h,kDecodeError);}
  IOLog("PianoVideoVT V6: worker close session %u status %d pending0 cancelled %u surface-open %u surface-close %u maps %u high-water %u worker-joined-next 1\n",
        s->native,s->closeError,s->frames.cancelled,s->surfaceOpens,s->surfaceCloses,s->maps,s->frames.highWater);
  const uint64_t sessionIrqs=piano_video_native_irq_count()-irqStart;
  IOLog("PianoVideoVT: copy stats session %u frames %llu total-us %llu max-us %llu irqs %llu wakeups %llu zc-frames %llu zc-refused %llu last-refusal %s\n",
        s->native,(unsigned long long)s->copyFrames,(unsigned long long)s->copyTotalUs,(unsigned long long)s->copyMaxUs,
        (unsigned long long)sessionIrqs,(unsigned long long)s->workerWakeups,(unsigned long long)s->zcFrames,
        (unsigned long long)s->zcRefused,s->zcLastRefusal);
  IOLockLock(s->lock);s->native=0;s->workerRunning=false;IOLockWakeup(s->lock,&s->workerRunning,false);IOLockUnlock(s->lock);
  thread_terminate(current_thread());
}
void teardown(Session *s) {
  IOLockLock(s->lock);s->invalidating=true;s->stopping=true;
  piano_video_native_wake();
  while(s->workerRunning)IOLockSleep(s->lock,&s->workerRunning,THREAD_UNINT);
  IOLockUnlock(s->lock);
  if(s->native){s->closeError=piano_video_native_close(s->native);s->native=0;}
  closeSurface(s);
  IOLog("PianoVideoVT V5a: invalidate safe worker-joined 1 surfaces-released 1 close-status %d\n",s->closeError);
}
void destroy(Session *s){if(!s)return;teardown(s);IOLockFree(s->lock);delete s;}
bool descriptor(Client *c,const Header &h,const uint8_t *m,uint32_t n,contract::FormatReport &r,pianovideo::codec::Config *config) {
  const bool valid=contract::formatRequest(m,n,r,config);
  IOLog("PianoVideoVT V5b: format %c%c%c%c request %llu pid %d fds-type %08x bytes %u declared %u codec %08x size %ux%u extensions %u atoms %u terminal-zero4 %u avcC %u decision %s\n",
    int(h.type>>24),int((h.type>>16)&255),int((h.type>>8)&255),int(h.type&255),h.request,c->pid,
    r.parameterType,r.bytes,r.declared,r.codec,r.width,r.height,r.extensionBytes,r.atomBytes,unsigned(r.terminalZero),r.avcBytes,r.decision);
  if(!valid&&!strcmp(r.decision,"hevc-native-envelope"))
    IOLog("PianoVideoVT V9d: HEVC decline pid %d request %llu size %ux%u native-reserve 0 before-PAS-HFI 1 status %d\n",c->pid,h.request,r.width,r.height,kUnsupported);
  return valid;
}
__attribute__((noinline)) void attributes(Session *s,uint32_t codedW,uint32_t codedH) {
  Plist *p=new Plist();if(!p){failure(s,10,kNoMemory);return;}
  uint8_t b[768];
  const int attrs=contract::pixelBufferAttributes(*p,s->config.s.width,s->config.s.height,codedW,codedH,s->config.pixelFormat(),s->config.depth);
  Writer w(b,sizeof b);w.header(cc("Dpba"),0,s->uuid,0);w.plist(cc(",pba"),*p,attrs);send(s->client,w,b);delete p;
  const auto a=pianovideo::zerocopy::directAttributes(s->config.s.width,s->config.s.height,codedW,codedH,s->config.depth);
  s->dpbaExtRight=a.extendedPixelsRight;
  s->dpbaExtBottom=a.extendedPixelsBottom;
  IOLog("PianoVideoVT V12: Dpba active %ux%u coded %ux%u codec %08x format %08x depth %u bprAlign %u planeAlign %u extBottom %u extRight %u\n",
        s->config.s.width,s->config.s.height,codedW,codedH,s->config.format(),s->config.pixelFormat(),s->config.depth,
        a.bytesPerRowAlignment,a.planeAlignment,a.extendedPixelsBottom,a.extendedPixelsRight);
}
int start(Session *s,const Header &h,const uint8_t *m,uint32_t n) {
  IOLockLock(s->lock);const bool started=s->started||s->stopping;IOLockUnlock(s->lock);if(started)return kBadState;
  contract::FormatReport r;if(!descriptor(s->client,h,m,n,r,&s->config)||s->config.format()!=s->selectedCodec)return kUnsupported;
  const int rc=piano_video_native_open(&s->native);
  if(rc)return (rc==-16||rc==-12||rc==-15)?kCouldNotFindDecoder:kDecodeError;
  const int prepRc=piano_video_native_prepare(s->native,&s->config);
  if(prepRc){
    s->closeError=piano_video_native_close(s->native);s->native=0;
    return (prepRc==-16||prepRc==-12||prepRc==-15)?kCouldNotFindDecoder:kDecodeError;
  }
  const auto initAttr=pianovideo::zerocopy::directAttributes(s->config.s.width,s->config.s.height,
                                                             s->config.s.codedWidth,s->config.s.codedHeight,s->config.depth);
  s->dpbaExtRight=initAttr.extendedPixelsRight;
  s->dpbaExtBottom=initAttr.extendedPixelsBottom;
  s->started=true;s->workerRunning=true;thread_t t=nullptr;
  if(kernel_thread_start(worker,s,&t)!=KERN_SUCCESS){s->workerRunning=false;s->stopping=true;s->closeError=piano_video_native_close(s->native);s->native=0;return kNoMemory;}
  thread_deallocate(t);attributes(s,s->config.s.codedWidth,s->config.s.codedHeight);
  IOLog("PianoVideoVT V11: dsta native session %u %ux%u codec %08x profile %u level %u depth %u\n",
        s->native,s->config.s.width,s->config.s.height,s->config.format(),s->config.s.profile,s->config.s.level,s->config.depth);
  return 0;
}
int queue(Session *s,const uint8_t *m,uint32_t n,uint64_t request,contract::InputReport &r){
  if(!contract::inputRequest(m,n,r,&s->config))return kBadData;
  IOLockLock(s->lock);
  if(!s->started||s->stopping||s->firstError||s->finishWanted||s->frames.pending==pianovideo::stream::Credits||s->frames.find(uint64_t(r.token))){
    IOLockUnlock(s->lock);r.decision="state-or-credit-or-duplicate";return kBadState;
  }
  bool dropNoOutput=false;
  uint32_t hevcType=0;
  int32_t hevcPoc=0;
  auto nextHevcPoc=s->hevcPoc;
  uint64_t nextDecodeOrder=s->hevcDecodeOrder;
  if(s->config.isHevc()){
    if(!r.picture.hasPoc){IOLockUnlock(s->lock);r.decision="hevc-poc-invalid";return kBadData;}
    hevcType=r.picture.nalType;
    const bool irap=hevcType>=16&&hevcType<=21;
    const bool firstIrap=s->hevcAccess.phase()==pianovideo::hevcra::Phase::WaitingFirstIrap;
    const bool resetMsb=irap&&(firstIrap||hevcType!=21);
    bool pocOk=false;
    hevcPoc=nextHevcPoc.compute(r.picture.pocLsb,s->config.s.pocBits,resetMsb,&pocOk);
    if(!pocOk){IOLockUnlock(s->lock);r.decision="hevc-poc-overflow";return kBadData;}
    const uint64_t decodeOrder=nextDecodeOrder+1;
    auto previewAccess=s->hevcAccess;
    const auto decision=previewAccess.admit({hevcType,hevcPoc,decodeOrder});
    if(decision==pianovideo::hevcra::Decision::Reject){
      IOLockUnlock(s->lock);r.decision="hevc-random-access";return kBadData;
    }
    nextHevcPoc.commit(hevcType,r.picture.temporalId,r.picture.pocLsb,hevcPoc);
    nextDecodeOrder=decodeOrder;
    dropNoOutput=(decision==pianovideo::hevcra::Decision::DropNoOutput);
  }
  const bool first=!dropNoOutput&&!s->nativeInputSubmitted;
  const uint32_t extra = first ? s->config.parameterBytes() : 0u;
  if (r.bytes > contract::kMaxAuBytes || extra > contract::kMaxAuBytes - r.bytes) {
    IOLockUnlock(s->lock);r.decision="sample-too-large";return kBadData;
  }
  uint8_t *input=nullptr; uint32_t allocSize=0, normalized=0;
  if(!dropNoOutput){
    allocSize = r.bytes + extra;
    input=static_cast<uint8_t *>(IOMalloc(allocSize));
    if(!input){IOLockUnlock(s->lock);r.decision="no-memory";return kNoMemory;}
    normalized = contract::normalize(r.data, r.bytes, input, allocSize, s->config, first);
    if(!normalized){IOLockUnlock(s->lock);IOFree(input,allocSize);r.decision="normalize-failed";return kBadData;}
  }
  auto *record=s->frames.accept(uint64_t(r.token),r.flags,false);
  if(!record){IOLockUnlock(s->lock);if(input)IOFree(input,allocSize);r.decision="credit-or-duplicate";return kBadState;}
  if(s->config.isHevc()){
    (void)s->hevcAccess.admit({hevcType,hevcPoc,nextDecodeOrder});
    s->hevcPoc=nextHevcPoc;
    s->hevcDecodeOrder=nextDecodeOrder;
  }
  if(!dropNoOutput)s->nativeInputSubmitted=true;
  record->completion.begin(r.flags,request,nowMs());
  const unsigned index=unsigned(record-s->frames.frames);s->inputs[index]={input,normalized,allocSize,0,0,dropNoOutput};
  s->frameDbufSent[index]=false;
  // Successful admission returns with the session lock held through reply
  // enqueue/publication. Error paths unlock themselves. This also prevents an
  // unrelated worker failure from settling an unpublished frame too early.
  droidvm_vthost_frames_in=droidvm_vthost_frames_in+1;return 0;
}
void inventory(Client *c,const Header &h) {
  Plist *p=new Plist();uint8_t *b=static_cast<uint8_t *>(IOMalloc(4096));if(!p||!b){delete p;if(b)IOFree(b,4096);status(c,h,kNoMemory);return;}int entries[pianovideo::caps::kCodecCount]={};
  const bool ready=piano_video_native_ready();
  unsigned n=0;
  if(h.type==cc("decs")&&ready){
    for(unsigned i=0;i<pianovideo::caps::kCodecCount;++i)
      entries[n++]=contract::inventoryEntry(*p,pianovideo::caps::kCodecs[i]);
  } else if(h.type==cc("encs")&&ready){
    n=piano_video_vtenc_inventory(p,entries,sizeof(entries)/sizeof(entries[0]));
  }
  const int list=p->array(entries,n);
  Writer w(b,4096);w.header(h.type,FlagReply,h.uuid,h.request);w.plist(h.type==cc("decs")?cc(",dec"):cc(",enc"),*p,list);w.u32(cc(",ver"),6);send(c,w,b);IOFree(b,4096);delete p;
  IOLog("PianoVideoVT V11: inventory version6 avc1 hvc1 vp09 av01 ready %u count %u rating400 (pid %d)\n",unsigned(ready),n,c->pid);
}
void capabilities(Client *c,const Header &h,const uint8_t *m,uint32_t n){
  int32_t codec=0,version=0;
  const pianovideo::caps::CodecCaps *ccaps = paramS32(m,n,cc(",cod"),codec) ? pianovideo::caps::findByFourcc(uint32_t(codec)) : nullptr;
  const bool supported=ccaps&&paramS32(m,n,cc(",ver"),version)&&version==6&&piano_video_native_ready();
  if(!supported){status(c,h,kUnsupported);return;}
  Plist *p=new Plist();uint8_t *b=static_cast<uint8_t *>(IOMalloc(2048));if(!p||!b){delete p;if(b)IOFree(b,2048);status(c,h,kNoMemory);return;}
  const int root=contract::capabilities(*p,*ccaps);Writer w(b,2048);
  w.header(h.type,FlagReply,h.uuid,h.request);w.s32(cc(",err"),0);w.u32(cc(",ver"),6);w.plist(cc(",dca"),*p,root);send(c,w,b);IOFree(b,2048);delete p;
  IOLog("PianoVideoVT V11: dcap codec %08x version6 maxLevel %u maxBits %u (pid %d)\n",
        uint32_t(codec),ccaps->maxLevel,ccaps->maxBitDepth,c->pid);
}
__attribute__((noinline)) void properties(Client *c,Session *s,const Header &h,bool value) {
  Plist *p=new Plist();if(!p){status(c,h,kNoMemory);return;}uint8_t b[512];int root;
  if(value){
    bool hardware=false;
    if(s){IOLockLock(s->lock);hardware=s->started&&!s->stopping;IOLockUnlock(s->lock);}
    root=p->boolean(hardware);
  }
  else{
    const int keys[]={p->string("PropertyType"),p->string("ReadWriteStatus")};const int values[]={p->string("Boolean"),p->string("ReadOnly")};
    const int name=p->string("UsingHardwareAcceleratedVideoDecoder"),type=p->dict(keys,values,2);root=p->dict(&name,&type,1);
  }
  Writer w(b,sizeof b);w.header(h.type,FlagReply,h.uuid,h.request);w.s32(cc(",err"),0);w.plist(value?cc(",val"):cc(",sup"),*p,root);send(c,w,b);delete p;
}
}
extern "C" {
bool droidvm_vthost_available(void){return piano_video_native_ready();}
void *droidvm_vthost_client_open(void *transport,bool (*sendFn)(void *,const uint8_t *,uint32_t),task_t task,int pid) {
  Client *c=new Client();if(!c)return nullptr;c->lock=IOLockAlloc();if(!c->lock){delete c;return nullptr;}
  c->transport=transport;c->send=sendFn;c->task=task;c->pid=pid;return c;
}
void droidvm_vthost_client_close(void *host){Client *c=static_cast<Client *>(host);if(!c)return;piano_video_vtenc_destroy(&c->encSession);for(unsigned i=0;i<Client::kMaxClientSessions;++i){if(c->sessions[i]){destroy(c->sessions[i]);c->sessions[i]=nullptr;}}IOLockFree(c->lock);delete c;}
int droidvm_vthost_message(void *host,const uint8_t *m,uint32_t n,const uint32_t *ids,unsigned surfaces) {
  Client *c=static_cast<Client *>(host);Header h;if(!c||!m||n>contract::kMaxMessageBytes||!header(m,n,h))return -1;
  if(h.type==cc("dcan")){
    IOLog("PianoVideoVT V5b: dcan received request %llu pid %d bytes %u flags %u\n",h.request,c->pid,n,h.flags);
    if(h.flags!=FlagRequest&&h.flags!=0){
      IOLog("PianoVideoVT V5b: dcan request %llu pid %d decision message-flags status -1 transport-rejected 1 no-answer 1\n",h.request,c->pid);
      return -1;
    }
  }
  if(!contract::message(m,n)){
    if(h.type==cc("dcan"))IOLog("PianoVideoVT V5b: dcan request %llu pid %d decision message-layout status -1 transport-rejected 1 no-answer 1\n",h.request,c->pid);
    return -1;
  }
  if(pianovideo::vtenc::isEncoderMessage(h.type)){
    const pianovideo::vtenc::HostCallbacks cb{c->transport,c->send,c->task,c->pid};
    IOLockLock(c->lock);
    const int rc=piano_video_vtenc_message(&c->encSession,&cb,m,n,ids,surfaces);
    IOLockUnlock(c->lock);
    return rc;
  }
  Session *s=nullptr;
  if(h.flags==FlagGuestReply){
    IOLockLock(c->lock);
    s=c->findSession(h.uuid);
    if(!s){IOLockUnlock(c->lock);return -1;}
    IOLockLock(s->lock);const bool expected=s->guest.matches(h.request,h.type)&&!s->guest.expired(nowMs())&&!s->stopping;
    if(!expected){IOLockUnlock(s->lock);IOLockUnlock(c->lock);return -1;}
    int32_t error=0;paramS32(m,n,cc(",err"),error);Param uuid;bool hasSurface=false;
    if(h.type==cc("Dbuf")&&!error){
      hasSurface=surfaces==1&&param(m,n,cc(",uui"),uuid)&&uuid.type==cc("=uui")&&uuid.size==16;
      if(!hasSurface)error=kDecodeError;
    }
    s->replyError=error;s->replyHasSurface=hasSurface;if(hasSurface){s->replySurfaceID=ids[0];memcpy(s->replyUuid,uuid.value,16);}s->guest.reply(h.request,h.type);
    IOLockUnlock(s->lock);
    IOLockUnlock(c->lock);
    piano_video_native_wake();
    return 0;
  }
  if(h.flags!=FlagRequest&&h.flags!=0){
    if(h.type==cc("dfrm"))
      IOLog("PianoVideoVT: dfrm rejected pid %d request %llu flags %u decision message-flags status %d\n",c->pid,h.request,h.flags,kBadData);
    return kBadData;
  }
  IOLockLock(c->lock);
  s=c->findSession(h.uuid);const bool owned=s!=nullptr;
  if(h.type==cc("decs")||h.type==cc("encs"))inventory(c,h);
  else if(h.type==cc("dcap"))capabilities(c,h,m,n);
  else if(h.type==cc("+dec")){
    int32_t codec=0;
    const pianovideo::caps::CodecCaps *ccaps = paramS32(m,n,cc(",cod"),codec) ? pianovideo::caps::findByFourcc(uint32_t(codec)) : nullptr;
    if(owned||!ccaps)status(c,h,kUnsupported);
    else{
      s=new Session();if(s)s->lock=IOLockAlloc();
      if(!s||!s->lock||!c->addSession(s)){if(s&&s->lock)IOLockFree(s->lock);delete s;status(c,h,kNoMemory);}
      else{
        s->selectedCodec=uint32_t(codec);s->client=c;memcpy(s->uuid,h.uuid,16);droidvm_vthost_sessions=droidvm_vthost_sessions+1;
        Plist *p=new Plist();if(!p)status(c,h,kNoMemory);else{
          uint8_t b[320];const int key=p->string("VTHostBuildVersion"),value=p->string("PianoVideo native V11 AVC HEVC VP9 AV1");const int info=p->dict(&key,&value,1);
          Writer w(b,sizeof b);w.header(h.type,FlagReply,h.uuid,h.request);w.s32(cc(",err"),0);w.u32(cc(",ver"),6);w.plist(cc(",hin"),*p,info);send(c,w,b);delete p;
        }
        IOLog("PianoVideoVT V11: +dec selected %s codec %08x pid %d\n",ccaps->vtId,uint32_t(codec),c->pid);
        IOLog("PianoVideoVT V6p: session-client per-copy invalidate56 release1 no-address-cache\n");
        IOLog("PianoVideoVT V7e: reply-window4 credits8 software-finish no-EOS\n");
      }
    }
  }else if(!owned){
    if(h.type==cc("dfrm")){
      IOLog("PianoVideoVT: dfrm rejected pid %d request %llu decision unowned-session status %d\n",c->pid,h.request,kBadState);
      IOLockUnlock(c->lock);return kBadState;
    } // guest transport-error path retires its frame
    const bool sent=(h.flags&FlagRequest)?status(c,h,kBadState):false;
    if(h.type==cc("dcan"))IOLog("PianoVideoVT V5b: dcan request %llu pid %d decision uuid-session status %d can-absent 1 transport %u\n",h.request,c->pid,kBadState,unsigned(sent));
  }
  else switch(h.type){
    case cc("dsta"):status(c,h,start(s,h,m,n));break;
    case cc("dcan"):{
      pianovideo::codec::Config *candidate=new pianovideo::codec::Config();
      contract::FormatReport r;const bool valid=candidate&&descriptor(c,h,m,n,r,candidate);
      IOLockLock(s->lock);const bool active=s->started&&!s->stopping;IOLockUnlock(s->lock);
      const bool can=active&&valid&&s->config.same(*candidate);delete candidate;uint8_t b[128];Writer w(b,sizeof b);w.header(h.type,FlagReply,h.uuid,h.request);w.s32(cc(",err"),0);w.s32(cc(",can"),can?1:0);
      const bool sent=send(c,w,b);
      IOLog("PianoVideoVT V5b: dcan request %llu pid %d active %u decision %s status 0 ,can %u transport %u side-effect-free 1\n",h.request,c->pid,unsigned(active),active?r.decision:"inactive-session",unsigned(can),unsigned(sent));
      IOLog("PianoVideoVT V5a: dcan ,can %u side-effect-free 1\n",unsigned(can));break;
    }
    case cc("dsts"):case cc("dtil"):status(c,h,kUnsupported);IOLog("PianoVideoVT V5a: tiles rejected before-DMA 1\n");break;
    case cc("dfrm"):{
      contract::InputReport r;const int error=queue(s,m,n,h.request,r);
      // A rejected request belongs to Apple's immediate error completion path.
      // Returning an error and later sending Demt would complete it twice.
      if(error){
        IOLog("PianoVideoVT: dfrm rejected pid %d request %llu token %lld flags %u bytes %u decision %s status %d\n",
          c->pid,h.request,(long long)r.token,r.flags,r.bytes,r.decision,error);
        IOLockUnlock(c->lock);return error;
      }
      auto *f=s->frames.find(uint64_t(r.token));
      const bool synchronous=!(r.flags&1);
      const bool deferred=synchronous||!s->frames.replyReady()||s->frames.nextAdmission()!=f;
      bool sent=false;
      if(!synchronous){
        if(deferred){
          auto &in=s->inputs[unsigned(f-s->frames.frames)];in.reply=h.request;in.deadline=nowMs()+900;
        }else sent=answerAdmission(s,*f,h.request);
      }
      IOLockUnlock(s->lock);
      piano_video_native_wake();
      if(!deferred&&!sent){IOLockUnlock(c->lock);return kDecodeError;}
      break;
    }
    case cc("dfin"):{
      IOLockLock(s->lock);
      const auto decision=pianovideo::stream::finishDecision(s->started,s->invalidating,s->firstError!=0,
        s->workerRunning,s->stopping,s->finishWanted);
      const bool schedule=decision==pianovideo::stream::FinishDecision::Schedule;
      if(schedule){s->finishWanted=true;s->finishRequest=h.request;}
      IOLockUnlock(s->lock);
      if(schedule)piano_video_native_wake();
      if(!schedule)status(c,h,decision==pianovideo::stream::FinishDecision::Failed?kDecodeError:kBadState);break;
    }
    case cc("dinv"):teardown(s);status(c,h,s->closeError?kDecodeError:0);break;
    case cc("-dec"):c->removeSession(s);IOLockUnlock(c->lock);destroy(s);return 0;
    case cc("dsup"):properties(c,s,h,false);break;
    case cc("dcop"):{Param p;char key[96]="";if(param(m,n,cc(",key"),p)&&plistString(p.value,p.size,key,sizeof key)&&!strcmp(key,"UsingHardwareAcceleratedVideoDecoder"))properties(c,s,h,true);else status(c,h,-12900);break;}
    case cc("dset"):case cc("dmul"):status(c,h,-12900);break;
    default:droidvm_vthost_unknown=droidvm_vthost_unknown+1;droidvm_vthost_last_unknown=h.type;if(h.flags&FlagRequest)status(c,h,-12900);break;
  }
  IOLockUnlock(c->lock);return 0;
}
}
