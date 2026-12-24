/* SPDX-License-Identifier: MIT */
/* host-test: NativeAdrenoMemory.cpp NativeAdrenoSmmuMemory.cpp NativeAdrenoVm.cpp NativeAdrenoSmmuContext.cpp
 * The L2 2 MiB block regression for the poison-1 root cause: unmapPagedTables used to refuse
 * plan.walk==1 — which ArmSmmu4KPagedUnmap legitimately sets whenever it clears or splits an L2
 * 2 MiB block (kind Asid, so walk/block TLBs are invalidated) — and poisoned the VM on the first
 * unmap of a 2 MiB BO. Under native_adreno_pt_2m=1 the whole mapClient -> unmap -> trimTables ->
 * auditTables path is covered over the model's io and an injected programmer, for a single 2 MiB
 * block BO (2 MiB, 2 MiB-aligned PA & IOVA) and a mixed 7 MiB BO (3 L2 blocks plus a 1 MiB L3
 * tail the tick retires), with the poison counters (l2_blocks, l2_blocks_peak, unmap_asid, mapped,
 * records) checked at every step and the audit clean at the end. */
#include "XnuMemoryFixture.h"
#include "A830SmmuModel.h"
#include "NativeAdrenoFenceSeq.h"
#include "NativeAdrenoVm.h"
#include "NativeAdrenoSmmuContext.h"
#include "NativeAdrenoMeter.h"

#include <cstdio>
#include <cstdlib>

#define CHECK(x) do {if(!(x)) {std::fprintf(stderr,"line %d: %s\n",__LINE__,#x);std::exit(1);}}while(0)

enum : unsigned {R=ArmSmmu4KRead,W=ArmSmmu4KWrite};
static constexpr uint64_t MiB=1024*1024;
static constexpr uint64_t Aperture=uint64_t(1)<<30;   /* the 1 GiB paged space under test */
static constexpr uint64_t Iova=0x800000;              /* 2 MiB-aligned, inside the aperture */

/* Host doubles the driver sources call into (the set the VM tests provide). */
IOReturn NativeAdrenoQueryCpu4K(NativeAdrenoCpuState *out)
{CHECK(out);*out={};return kIOReturnSuccess;}
IOReturn NativeAdrenoMaintainOwnedPages(void *mapping,size_t bytes,NativeAdrenoCacheOperation op)
{
    CHECK(mapping && bytes && !(((uintptr_t)mapping|bytes)&4095));
    CHECK(op==NativeAdrenoClean || op==NativeAdrenoCleanInvalidate || op==NativeAdrenoInvalidate);
    return kIOReturnSuccess;
}
IOReturn NativeAdrenoSetPagesCacheMode(const NativeAdrenoPhysicalSpan *spans,size_t count,bool)
{return spans && count?kIOReturnSuccess:kIOReturnBadArgument;}
IOReturn NativeAdrenoReassertWriteCombined(const NativeAdrenoPhysicalSpan *spans,size_t count,uint32_t *reset)
{return spans && count && reset?kIOReturnSuccess:kIOReturnBadArgument;}
IOReturn NativeAdrenoMaintainPhysicalPages(uint64_t physical,size_t bytes,NativeAdrenoCacheOperation op)
{if(!physical || !bytes || ((physical|bytes)&4095) || op>NativeAdrenoInvalidate)std::abort();return kIOReturnSuccess;}

/* The injected programmer: the report carries the bank's context offset, as the board's does. */
static A830SmmuModel model;
static uint64_t gOffset=0x20000;
static IOReturn claim(void *,unsigned,const ArmSmmu4KStream *) {return kIOReturnSuccess;}
static IOReturn program(void *,unsigned,const ArmSmmu4KContextImage *image,uint64_t ttbr1,NativeAdrenoSmmuProgramReport *r)
{CHECK(image && r);*r={};r->want=*image;r->want.ttbr1=ttbr1;r->got=r->want;r->context_offset=gOffset;r->step=14;return kIOReturnSuccess;}
static IOReturn route(void *,unsigned,const ArmSmmu4KStream *) {return kIOReturnSuccess;}
static IOReturn verify(void *,unsigned,const ArmSmmu4KStream *,size_t) {return kIOReturnSuccess;}
static IOReturn faultStreams(void *,unsigned,const ArmSmmu4KStream *,size_t) {return kIOReturnSuccess;}
static IOReturn disable(void *,unsigned) {return kIOReturnSuccess;}
static NativeAdrenoSmmuProgrammer programmer()
{return {&gOffset,&model.io,0x4C017E18,0x40000015,0x5511,claim,program,route,verify,faultStreams,disable,false};}

/* A paged VM over the model's io, attached the way the GPU context attaches one: prepare the space,
 * prepare the context on its root, program and attach the context, then bind it to the VM. */
struct Paged {NativeAdrenoSmmuContext ctx;NativeAdrenoVm vm;};
static IOReturn attachPaged(Paged &p)
{
    model.boot(77);
    NativeAdrenoVmPagedConfig pc;
    pc.input_bits=36;pc.output_bits=36;pc.aperture=Aperture;
    uint64_t root=0;
    IOReturn status=p.vm.preparePaged(pc,&root);
    if(status)return status;
    status=p.ctx.preparePaged(root,Aperture,size_t(Aperture/4096),0,1,4000,36,36);
    if(status)return status;
    const ArmSmmu4KStream stream{0,0};
    const NativeAdrenoSmmuProgrammer prog=programmer();
    status=p.ctx.program(&prog,&stream,1);
    if(status)return status;
    status=p.ctx.attach();
    if(status)return status;
    return p.vm.attachPaged(p.ctx.binding(),262144);
}

/* A 2 MiB-backed BO on a fresh bump: the first contiguous allocation lands 2 MiB-aligned. */
static IOReturn bo2m(NativeAdrenoMemory *bo,uint64_t bytes)
{
    fixture.next_physical=0x30000000;
    IOReturn status=bo->allocate(bytes,36,true,size_t(bytes));
    if(status)return status;
    CHECK(bo->spans()[0].physical%(2*MiB)==0);   /* the block descriptor needs a 2 MiB-aligned PA */
    return kIOReturnSuccess;
}

int main()
{
    native_adreno_pt_2m=1;   /* preparePaged admits the L2 blocks from here on */

    /* 1. A single 2 MiB block BO: one L2 block at map, the unmap answered by one TLBIASID, no
     * poison, the counters back to zero with the peak kept — the walk guard used to poison this
     * exact unmap. */
    {
        NativeAdrenoMemory bo;
        CHECK(bo2m(&bo,2*MiB)==kIOReturnSuccess);
        Paged p;
        CHECK(attachPaged(p)==kIOReturnSuccess && p.vm.attached() && !p.vm.poisoned());
        uint64_t handle=0;
        NativeAdrenoVmPagedStats st;
        p.vm.pagedStats(&st);
        CHECK(st.l2_blocks==0 && st.l2_blocks_peak==0);
        CHECK(p.vm.mapClient(&bo,Iova,R|W,0,2,&handle,0,0)==kIOReturnSuccess && handle);
        p.vm.pagedStats(&st);
        CHECK(st.l2_blocks==1 && st.l2_blocks_peak==1 && !p.vm.poisoned());
        CHECK(p.vm.unmap(handle)==kIOReturnSuccess);
        p.vm.pagedStats(&st);
        CHECK(!p.vm.poisoned() && st.l2_blocks==0 && st.l2_blocks_peak==1 &&
              st.unmap_asid==1 && st.mapped==0 && st.records==0);
        CHECK(p.vm.detach()==kIOReturnSuccess);
        CHECK(p.vm.releasePaged()==kIOReturnSuccess);   /* the table chunks go back */
        CHECK(bo.release()==kIOReturnSuccess);
    }

    /* 2. A mixed 7 MiB BO (3 L2 blocks + a 1 MiB L3 tail): the same path — three L2 blocks at
     * map, one TLBIASID on the unmap covering both blocks and tail, no poison, the emptied tail
     * table retired by trimTables and the audit clean afterwards. */
    {
        NativeAdrenoMemory bo;
        CHECK(bo2m(&bo,7*MiB)==kIOReturnSuccess);
        Paged p;
        CHECK(attachPaged(p)==kIOReturnSuccess);
        uint64_t handle=0;
        NativeAdrenoVmPagedStats st;
        CHECK(p.vm.mapClient(&bo,Iova,R|W,0,2,&handle,0,0)==kIOReturnSuccess && handle);
        p.vm.pagedStats(&st);
        CHECK(st.l2_blocks==3 && st.l2_blocks_peak==3 && !p.vm.poisoned());
        CHECK(p.vm.unmap(handle)==kIOReturnSuccess);
        p.vm.pagedStats(&st);
        CHECK(!p.vm.poisoned() && st.l2_blocks==0 && st.l2_blocks_peak==3 &&
              st.unmap_asid==1 && st.unmap_val==0 && st.mapped==0 && st.records==0);
        size_t retired=0;
        CHECK(p.vm.trimTables(&retired)==kIOReturnSuccess && retired>=1);   /* the emptied L3 tail table */
        p.vm.pagedStats(&st);
        CHECK(!p.vm.poisoned() && st.trim_retired>=1);
        ArmSmmu4KPagedAuditResult audit;
        CHECK(p.vm.auditTables(&audit)==kIOReturnSuccess);
        CHECK(p.vm.detach()==kIOReturnSuccess);
        CHECK(p.vm.releasePaged()==kIOReturnSuccess);
        CHECK(bo.release()==kIOReturnSuccess);
    }

    /* 3. kept-empty L3 -> L2 2 MiB block promotion: a 4 KiB BO at the 2 MiB-aligned IOVA leaves an
     * emptied L3 table linked (no trim), then a 2 MiB BO on the same IOVA promotes it through
     * Break-Before-Make — break, publish, sync, the empty L3 page handed back (the table count drops
     * by exactly one), the block installed — and the whole thing survives unmap, trim and audit
     * without poisoning. */
    {
        NativeAdrenoMemory small;
        CHECK(small.allocate(4096,36,true,size_t(4096))==kIOReturnSuccess);
        Paged p;
        CHECK(attachPaged(p)==kIOReturnSuccess);
        uint64_t handle=0;
        NativeAdrenoVmPagedStats st;
        CHECK(p.vm.mapClient(&small,Iova,R|W,0,2,&handle,0,0)==kIOReturnSuccess && handle);
        CHECK(p.vm.unmap(handle)==kIOReturnSuccess);
        p.vm.pagedStats(&st);
        const uint64_t tables_with_empty_l3=st.table_pages;
        NativeAdrenoMemory bo;
        CHECK(bo2m(&bo,2*MiB)==kIOReturnSuccess);
        uint64_t block=0;
        CHECK(p.vm.mapClient(&bo,Iova,R|W,0,2,&block,0,0)==kIOReturnSuccess && block);
        p.vm.pagedStats(&st);
        CHECK(st.l2_blocks==1 && st.l2_promotions==1 && !p.vm.poisoned());
        CHECK(st.table_pages==tables_with_empty_l3-1);   /* the emptied L3 page went back through BBM */
        ArmSmmu4KPagedAuditResult audit;
        CHECK(p.vm.auditTables(&audit)==kIOReturnSuccess);
        CHECK(p.vm.unmap(block)==kIOReturnSuccess);
        size_t retired=0;
        CHECK(p.vm.trimTables(&retired)==kIOReturnSuccess);
        p.vm.pagedStats(&st);
        CHECK(!p.vm.poisoned() && st.l2_blocks==0);
        CHECK(p.vm.auditTables(&audit)==kIOReturnSuccess);
        CHECK(p.vm.detach()==kIOReturnSuccess);
        CHECK(p.vm.releasePaged()==kIOReturnSuccess);
        CHECK(bo.release()==kIOReturnSuccess);
        CHECK(small.release()==kIOReturnSuccess);
    }

    native_adreno_pt_2m=0;
    std::printf("PASS: pt_2m L2 block poison regression: a single 2 MiB BO and a mixed 7 MiB BO "
                "(3 L2 blocks + retired L3 tail) survive mapClient -> unmap -> trimTables -> "
                "auditTables without poisoning, counters and peaks exact\n");
    return 0;
}