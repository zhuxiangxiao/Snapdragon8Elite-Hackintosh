/* SPDX-License-Identifier: MIT */
#ifndef NATIVE_ADRENO_MEMORY_H
#define NATIVE_ADRENO_MEMORY_H
#include <IOKit/IOTypes.h>
#include <stddef.h>
#include <stdint.h>
class IOBufferMemoryDescriptor;
class IOMemoryDescriptor;
class IOMultiMemoryDescriptor;
namespace a830tier { enum class Parse; }
enum NativeAdrenoTierRequest : unsigned {
    NativeAdrenoTierLegacySmall, NativeAdrenoTierLegacyLarge, NativeAdrenoTierContiguous, NativeAdrenoTierPrivate,
    NativeAdrenoTierHostImport, NativeAdrenoTierScanoutImport, NativeAdrenoTierCpuMap,
    NativeAdrenoTierImportDenied, NativeAdrenoTierCpuMapDenied, NativeAdrenoTierRequestCount
};
struct NativeAdrenoTierStats {
    const char *state;
    unsigned mode, runs, tested, passed, pass_mask;
    uint64_t free_bytes, used_bytes, refusals, allocations;
    uint64_t requests[NativeAdrenoTierRequestCount];
};
/* UniXNU-piano (2026-11-23, GPU-PAGED P1b, private P1-GATE.md section 7): a user BO (the pageable named entry) of at least
 * NativeAdrenoWireSplitBytes is made of up to NativeAdrenoWireMaxParts named entries wired at the same time by
 * native_adreno_wire_workers kernel threads and the calling thread (XNU wires each fresh page in the BoAlloc thread: 0.5-3 us per 4 KiB
 * page, 96 % of a cold launch's BoAlloc time). Part boundaries lie on 64 KiB; the GPU spans are the parts' pages in order; the CPU view
 * is an IOMultiMemoryDescriptor of the parts. 0 workers (the default) = one named entry wired by the caller, as before. */
enum : size_t {NativeAdrenoWireSplitBytes=size_t(1)<<20,NativeAdrenoWirePartMin=size_t(256)<<10,NativeAdrenoWireMaxParts=8,
               NativeAdrenoWireMaxWorkers=7,NativeAdrenoWirePartAlign=size_t(64)<<10};
/* Stage B.4 (r9.15): 2 MiB physically-contiguous chunked user BO backing for SMMU L2 hugepages
 * (piano-gpu-pt-2m=1, cacheable !wc mode). Bounded at 64 MiB per BO and 1024 MiB global wired cap;
 * any chunk refusal or cap hit falls back transparently to pageable 4 KiB pages. */
enum : size_t {NativeAdrenoHuge2mBytes=size_t(2)<<20,NativeAdrenoHuge2mMaxChunks=32,
               NativeAdrenoHuge2mMaxBoBytes=NativeAdrenoHuge2mMaxChunks*NativeAdrenoHuge2mBytes,
               NativeAdrenoHuge2mBudgetBytes=size_t(1024)<<20};
extern "C" volatile uint32_t native_adreno_wire_workers;
/* UniXNU-piano (GPU-PAGED P1d, P1-GATE.md section 9): the scheduling priority the workers wire at (0: kernel_thread_start's
 * BASEPRI_KERNEL 81, above WindowServer's compositing threads, gpu-p1b/p1c's; else that absolute priority, NativeAdrenoWirePriorityDefault
 * 47 = the user-interactive band below the compositor); a worker applies a change before its next part. */
enum : uint32_t {NativeAdrenoWirePriorityDefault=47,NativeAdrenoWirePriorityKernel=81};
extern "C" volatile uint32_t native_adreno_wire_priority;
/* [0] BOs split, [1] their parts, [2] BOs over the split size wired whole (no workers), [3] split BOs a part's prepare failed,
 * [4] worker threads started, [5] parts a worker (not the caller) wired. */
extern "C" volatile uint64_t native_adreno_wire_stats[6];
/* A factory returning null does not export its inner kern_return_t. Never invent one. */
struct NativeAdrenoMemoryFailure {const char *stage="none";IOReturn status=0;};
struct NativeAdrenoBackingTotals {uint64_t mapped,unmapped,imports,mapped_peak,allocs,frees;};
struct NativeAdrenoPhysicalSpan {uint64_t offset,physical,bytes;};
/* UniXNU-piano (2026-11-22, gpu/daily3c, GPU-DAILY.md "gpu-daily3b result"): the GPU's metadata arrays (every BO's span list, the VM's
 * range table and mapping records) come from kmem's shared data range (KHEAP_DATA_SHARED, IONewDataShareable), where the GPU's other
 * kernel buffers and the BO pool are, not from the private one (IONewData: KHEAP_DATA_PRIVATE -> kalloc_large KMA_DATA ->
 * KMEM_RANGE_ID_DATA_PRIVATE). On RAM boots the private range also carries the volatile Data disk (NativeRamBlock's IOMallocData
 * chunks, up to 2 GiB) and decmpfs's page-in buffers; gpu-daily3b ran it out (span metadata NoMemory, decmpfs error 12, WindowServer
 * died). Allocation and free must use the same heap: always through these two. */
#if defined(ADRENO830_MACOS) && !defined(ADRENO830_HOST_TEST)
#define NativeAdrenoNewMeta(type,count) IONewDataShareable(type,count)
#define NativeAdrenoDeleteMeta(ptr,type,count) IODeleteDataShareable(ptr,type,count)
#else
#define NativeAdrenoNewMeta(type,count) IONewData(type,count)
#define NativeAdrenoDeleteMeta(ptr,type,count) IODeleteData(ptr,type,count)
#endif
struct NativeAdrenoCpuState {
    uint64_t tcr,ttbr0,ttbr1,sctlr;
    uint64_t kernel_page_bytes,kernel_map_page_bytes;
};
IOReturn NativeAdrenoQueryCpu4K(NativeAdrenoCpuState *);
enum NativeAdrenoCacheOperation {NativeAdrenoClean,NativeAdrenoCleanInvalidate,NativeAdrenoInvalidate};
IOReturn NativeAdrenoMaintainOwnedPages(void *,size_t,NativeAdrenoCacheOperation);
/* dsb ishst: orders stores to cacheable page-table memory before a coherent table walker reads them (ARCHITECTURE 4.6.1, M10:
 * once V4 proved the walk coherent, a changed table page takes this instead of a clean to PoC). */
static inline void NativeAdrenoStoreBarrier(void)
{
#if defined(__aarch64__)
    __asm__ volatile("dsb ishst" ::: "memory");
#else
    __atomic_thread_fence(__ATOMIC_RELEASE);
#endif
}
/* The same over whole physical pages of DRAM, through the kernel's physical aperture: data cache lines are physically tagged, so this
 * reaches lines another task's mapping left (an imported IOSurface). Apple's sys_dcache_flush is only a DSB, so user space cannot. */
IOReturn NativeAdrenoMaintainPhysicalPages(uint64_t physical,size_t bytes,NativeAdrenoCacheOperation);
/* NativeAdrenoMaintainOwnedPages' loop (pagani-gpu-kopt bit 3; upstream Adreno740 2c3df1e): whole pages in runs of at most run_bytes (a
 * multiple of 4096), each with the CPU pinned, its own line size and a barrier on either side, the closing one on the core that
 * issued the run completing it. Between two runs the thread may be preempted or migrate: the next run is whole on its own core.
 * Ops: pin(), unpin(), lineBytes(), barrier(), maintain(address). A line size above a page is refused with the CPU unpinned. */
enum : size_t {NativeAdrenoMaintainRunBytes=size_t(64)*4096};
template<class Ops>
static inline IOReturn NativeAdrenoMaintainRuns(uintptr_t address,size_t bytes,size_t run_bytes,Ops &ops)
{
    const uintptr_t end=address+bytes;
    while(address<end) {
        ops.pin();
        const size_t line=ops.lineBytes();
        if(line>4096) {ops.unpin();return kIOReturnUnsupported;}
        const uintptr_t stop=size_t(end-address)>run_bytes?address+run_bytes:end;
        ops.barrier();
        for(;address<stop;address+=line)ops.maintain(address);
        ops.barrier();
        ops.unpin();
    }
    return kIOReturnSuccess;
}
/* The largest backing object allocate(), allocatePooled(), importTask() and importDevice() take (their byte budget's bound). */
#ifdef ADRENO830_MACOS
/* UniXNU-piano (2026-11-12): 4 GiB less a page, the largest allocation Turnip's buffer size fields can describe (its
 * maxMemoryAllocationSize is at most 0xFFFFFFFF), instead of upstream's 256 MiB: Metal's 16384x16384 textures are 1 GiB at 4 bytes a
 * texel and more with UBWC metadata. What bounds a BO in practice is the connection's GPU window (NativeAdrenoUserClient::
 * maxObjectBytes: a BO the window cannot hold could never be mapped), the BO pool or the pages XNU gives, and the VM's table ranges,
 * each refused with its reason on the console. */
enum : uint64_t {NativeAdrenoMemoryMaxBytes=UINT64_C(0xFFFFF000)};
/* UniXNU-piano (2026-11-12): the most free extents of the BO pool one BO is cut from when none holds it whole (allocatePooled). */
enum : size_t {NativeAdrenoPoolMaxPieces=64};
/* UniXNU-piano (2026-11-12, the 13 GiB boot's vm_resident.c:6226 "!mem->vmp_gobbled" panic): the largest physically contiguous block
 * reservePool and allocate ask XNU for. k27's kernel map refuses a single mapping above vm_map_kernel_max_simple_mappable_size() (2 GiB
 * less a page; vm_map_kernel_alloc_limit_mode REJECT), and kmem_alloc_contig() finds that out only after cpm_allocate() has taken the
 * contiguous pages: its error path gives them back to the free list still marked gobbled (k27 up to 0064; patches/k27/0065), and the
 * first such page an IOPL wires and later unwires stops the kernel. The pool's first request was 2048 MiB on every board since
 * 2026-11-12 (a quarter of the RAM, at most 2048): never granted, it now goes unasked and the halving starts at 1024. */
enum : uint64_t {NativeAdrenoContiguousMaxBytes=(UINT64_C(2)<<30)-4096};
#else
enum : uint64_t {NativeAdrenoMemoryMaxBytes=UINT64_C(256)*1024*1024};
#endif
/* Every CPU mapping of the spans' pages becomes write-combined (true) or takes the default cacheable attribute again (false). */
IOReturn NativeAdrenoSetPagesCacheMode(const NativeAdrenoPhysicalSpan *,size_t count,bool write_combined);
/* int-100 found a write-combined BO's page back at the default (cacheable) attribute with dirty IB lines: XNU's view machinery sets a page's
 * attribute when it populates or tears down a device-pager view. Every page of the spans no longer write-combined is made so again (the pmap
 * then rewrites every mapping it tracks and writes the page's cache lines back); *reset counts them. */
IOReturn NativeAdrenoReassertWriteCombined(const NativeAdrenoPhysicalSpan *,size_t count,uint32_t *reset);

/* Native XNU backing store, not a Metal device or user ABI. No IOMMU mapper,
 * Linux fd/ioctl, hardware address, guessed PA or implicit destructor cleanup.
 * Driver owns this object until release() succeeds; do not destroy/copy it
 * with outstanding memory. Serialize every call under the queue/resource gate.
 * Every published mapping/job must hold a device reference BEFORE publication,
 * and retire it only after actual DMA quiescence and completed native TLB unmap.
 * References are lifetime accounting, never fences or proof of quiescence. */
class NativeAdrenoMemory final {
#ifdef ADRENO830_HOST_TEST
    /* Test-only access to clear an injected quarantine after the fake failure is removed. */
    friend struct NativeAdrenoMemoryTestAccess;
#endif
    IOBufferMemoryDescriptor *descriptor_=nullptr;
    IOMemoryDescriptor *imported_=nullptr;
    bool read_only_=false,device_=false,live_import_=false;
    bool unmapped_=false,accounted_=false;
    NativeAdrenoMemoryFailure failure_{};
    const volatile uint32_t *cancel_=nullptr;
    IOReturn allocateBacking(size_t,unsigned,bool,size_t,bool,bool,bool);
    void *mapping_=nullptr;
    NativeAdrenoPhysicalSpan *spans_=nullptr;
    size_t bytes_=0,span_count_=0,span_capacity_=0;
    uint32_t device_references_=0;
    bool prepared_=false,quarantined_=false,write_combined_=false,pooled_=false,tier_=false;
    bool unzeroed_=false;   /* pool or tier pages must be zeroed before publication */
    size_t pool_offset_=0;
    IOReturn maintainImported(size_t offset,size_t bytes,NativeAdrenoCacheOperation);
    IOReturn takePooled(size_t bytes,uint64_t limit,bool contiguous);
    /* UniXNU-piano (GPU-PAGED P1b): the parts of a split user BO (null: one descriptor_ or none) and their CPU view. */
    IOBufferMemoryDescriptor **parts_=nullptr;
    uint32_t part_count_=0,part_capacity_=0;
    size_t huge2m_bytes_=0;
    IOMultiMemoryDescriptor *multi_=nullptr;
    IOReturn allocateParts(size_t bytes,uint64_t limit,unsigned parts,bool wc);
    IOReturn allocateHuge2m(size_t bytes,uint64_t limit,bool wc=false);
    void releaseParts();
public:
    NativeAdrenoMemory()=default;
    ~NativeAdrenoMemory()=default;
    NativeAdrenoMemory(const NativeAdrenoMemory &)=delete;
    NativeAdrenoMemory &operator=(const NativeAdrenoMemory &)=delete;
    /* Explicit driver budget; bounded to 256MiB per backing object for now.
     * Error may retain quarantined allocation state if complete() fails.
     * Caller always keeps this object and checks quarantined(), even on error.
     * CPU native4K state and kernel page ABI are checked before allocation.
     * prepare(), raw unmapped physical segments, span/PA bounds and optional
     * physical contiguity are verified before zeroing/PoC publication. */
    /* `pooled`: take the bytes from the BO pool when one is reserved and has room. Only user BOs do: the pool is write-combined for
     * the CPU (writeCombinePool), and the kernel's own objects (SMMU tables, ring, fence and firmware pages) are walked or read by the
     * CPU through their cacheable mapping (int-153: page tables from the write-combined pool made each map's table update 2.6x slower). */
    IOReturn allocate(size_t bytes,unsigned output_bits,bool contiguous,size_t byte_budget,bool pooled=false);
    /* Only the user BO fallback opts in; kernel objects and explicit contiguous requests keep allocate().
     * Named VM object, no lifetime KVA, explicitly prepared until fences and CPU leases retire. */
    void setCancel(const volatile uint32_t *cancel) {cancel_=cancel;}
    IOReturn allocateUser(size_t bytes,unsigned bits,size_t budget,bool write_combined)
    {return allocateBacking(bytes,bits,false,budget,false,true,write_combined);}
    static void setUnmappedUser(bool enabled);
    static bool unmappedUser();
    static void setHuge2mUser(bool enabled);
    static bool huge2mUser();
    static uint64_t huge2mLiveBytes();
    /* Stage B.5 (r9.16): huge2m admission counters for the pt4 row of machdep.piano_gpu_pt. */
    static uint64_t huge2mTries();
    static uint64_t huge2mSuccesses();
    static uint64_t huge2mFallbacks();
    static uint64_t huge2mQuarantinedCount();
    static uint64_t huge2mSkipWcCount();
    static uint64_t huge2mSkipSizeCount();
    static NativeAdrenoBackingTotals backingTotals();
    NativeAdrenoMemoryFailure lastFailure() const {return failure_;}
    bool unmapped() const {return unmapped_;}
    IOBufferMemoryDescriptor *retainVmCpuDescriptor();
    /* allocate()'s pool step alone: the bytes from the BO pool, or kIOReturnNoResources without a pool or room in it (nothing else
     * is tried). The pool's free list and figures are shared: the caller holds the Memory lock (NativeAdrenoSubmitLockMemory). A BO
     * outside the pool (allocate with pooled false: the contiguous attempt, the scattered pages, makeWriteCombined, release) touches
     * nothing shared but atomic figures, so the user-client cores allocate and release it without that lock (int-152: 3 ms a BO,
     * 90-130 ms a surface-sized one, of page attribute changes). The BO is not zeroed yet: finishPooled does that.
     * UniXNU-piano (2026-11-12): with a write-combined pool, a BO no single free extent holds is cut from several (at most
     * NativeAdrenoPoolMaxPieces, one span each, mapping() null) unless `contiguous` (the caller asked for one span). */
    IOReturn allocatePooled(size_t bytes,unsigned output_bits,bool contiguous=false);
    /* allocatePooled's zero fill (allocate(..., pooled=true) calls it itself): the pages are this object's alone, so it needs no lock
     * and the caller drops the Memory lock first (pagani-gpu-kopt bit 0): every process's BoAlloc, BoImport and BoFree waited for the
     * write-combined zeros of the largest BO anyone asked for. Until it succeeded holdForDevice refuses, so a BO whose fill was forgotten
     * or failed cannot reach the GPU. That gate is the device's alone: a client's CPU view does not look at it, a client is kept out
     * by the user client publishing the BO only after this succeeded. On a failure the caller releases the object (under the Memory
     * lock, as ever for a pooled BO). Nothing to do for any other object, or twice. */
    IOReturn finishPooled();
    /* Configured once at board start, tested before publishing the accelerator. */
    static a830tier::Parse configureTier(unsigned mode,const uint8_t *property,size_t length,
                                       uint64_t xnuBase,uint64_t xnuSize);
    static void qualifyTier(unsigned bits,bool write_combined,bool cached_coherent,
        bool (*probe)(uint64_t,unsigned,void *),void *ctx,void (*line)(const char *,void *));
    static NativeAdrenoTierStats tierStats();
    static void noteTierRequest(NativeAdrenoTierRequest request);
    static bool tierEligible(size_t bytes);
    IOReturn allocateTier(size_t bytes,unsigned bits);
    bool tier() const {return tier_;}
    bool sharedBacking() const {return pooled_ || tier_;}
    /* One physically contiguous block taken from the VM early (while memory is not yet fragmented) and cut into BOs afterwards: a BO from it is
     * one span of the GPU's table instead of one per scattered page (int-137: 59474 spans for 332 MiB, the 65536 span capacity ran out,
     * BoMap failed, the translator answered out of device memory and the compositor fell back to the CPU; each map also walked every span, 167 ms).
     * allocate(..., pooled=true) uses the pool when one is reserved and has room, else the scattered path. Only the board calls this.
     * Best fit over free extents kept sorted and merged; the extent table never overflows (a BO comes from the pool only while fewer
     * than 16383 pooled BOs are alive, and those leave at most one gap more than their number), so every release returns its pages:
     * native_adreno_pool_shape counts the extents, the pooled BOs alive and the allocations the bound sent elsewhere. */
    static IOReturn reservePool(unsigned output_bits,size_t bytes);
    /* ARCHITECTURE 3.4 S3: the pool of pagani-gpu-pool (512 MiB) while memory is still unfragmented, halved until a reservation
     * succeeds, never below min_mib; *reserved_mib is what was reserved (0: none, not an error). With write_combined the pool's
     * pages become write-combined once (writeCombinePool). A pool already reserved is kept and reported. */
    static IOReturn reservePoolBestEffort(unsigned output_bits,uint32_t mib,uint32_t min_mib,bool write_combined,
        uint32_t *reserved_mib);
    static size_t poolBytes();
    /* Pool bytes not handed out (0 without a pool). Read under the Memory lock by an allocation that must leave part of the pool to the
     * render server (NativeAdrenoUserClient::setReserve). */
    static size_t poolFreeBytes();
#ifdef ADRENO830_MACOS
    /* UniXNU-piano (2026-11-12): the pool's largest free extent in bytes (0 without a pool) and, with extents, how many free extents
     * there are: what a BoAlloc that found no room in the pool says. Read under the Memory lock. */
    static size_t poolLargestFree(uint32_t *extents=nullptr);
#endif
    /* The pool's first physical byte (0 without a pool): its pages belong to pooled BOs alone. */
    static uint64_t poolPhysical();
    /* The status page's MEM row (ARCHITECTURE 8.4): pool MiB, pool MiB in use, live imports (task and device). */
    static void usage(uint32_t *pool_mib,uint32_t *used_mib,uint32_t *imports);
    /* The whole pool write-combined once, for good: a pooled BO then takes no page-attribute change on allocation or release.
     * Board only, after reservePool, when user BOs are write-combined. */
    static IOReturn writeCombinePool();
    /* pagani-gpu-kopt (NativeAdrenoKopt.h): S0 stores the accepted bits, before anything reads them. */
    static void setKopt(uint32_t bits);
    /* Pins bytes at address in task (a user task's own pages) instead of allocating; prepare() wires them until release().
     * There is no kernel mapping: the owner keeps its CPU mapping and does its own cache maintenance around GPU use, so
     * publishForDevice/acquireDeviceWrites have nothing to do for this object. Spans and PA bounds are checked as for allocate. */
    IOReturn importTask(void *task,uint64_t address,size_t bytes,unsigned output_bits,size_t byte_budget);
    /* M9 (ARCHITECTURE 4.14.1, IMPLEMENTATION_PLAN M9): the scanout buffer of the display hand-off as a BO, from the physical
     * segments of the presenter's IODeviceMemory at [offset, offset + bytes) (page aligned). Device memory is not wired and has no
     * kernel mapping here; the descriptor is not retained (the presenter's scanout memory lives for the boot) and must outlive the
     * BO. The GPU maps it non-cacheable for writing (NativeAdrenoVm::attributes); no CPU cache maintenance applies to it. */
    IOReturn importDevice(IOMemoryDescriptor *scanout,uint64_t offset,size_t bytes);
    bool imported() const {return imported_!=nullptr;}
    bool scanout() const {return device_;}
    bool pooled() const {return pooled_;}
    /* An import of memory the owner maps read-only (the kernel could pin it for reading only): the GPU may read it, never write it. */
    bool readOnly() const {return read_only_;}
    /* After allocate(), before any device or client mapping: cleans and invalidates the pages and makes every CPU mapping of them
     * write-combined, so publishForDevice/acquireDeviceWrites have nothing left to do. release() restores the default attribute. */
    IOReturn makeWriteCombined();
    bool writeCombined() const {return write_combined_;}
    /* NativeAdrenoReassertWriteCombined over this object's pages; nothing for an object that is not write-combined, nor for one from the
     * BO pool: XNU set scattered BOs' pages back to the default attribute (int-160: 123847 pages), never a pool page (int-161: none in
     * 1280 submissions, while walking the pool's pages took 0.65 ms of each). The submissions' line audit still covers every object. */
    IOReturn reassertWriteCombined(uint32_t *reset) const
    {return write_combined_ && span_count_ && !sharedBacking()?NativeAdrenoReassertWriteCombined(spans_,span_count_,reset):kIOReturnSuccess;}
    bool backed() const {return descriptor_ || parts_ || imported_ || sharedBacking() || device_;}
    /* UniXNU-piano (GPU-PAGED P1b): named entries the BO is made of (1 for one descriptor, 0 for other backings). */
    size_t partCount() const {return parts_?part_count_:descriptor_?1:0;}
    const IOMultiMemoryDescriptor *partsView() const {return multi_;}
    /* The CPU view of a user BO (the named entry, or the parts' IOMultiMemoryDescriptor), retained; null as retainVmCpuDescriptor. */
    IOMemoryDescriptor *retainCpuView();
    /* Refuses device references/quarantine; only clears ownership after real
     * descriptor complete() succeeds. No automatic reset or resource recycling. */
    IOReturn release();
    IOReturn holdForDevice();
    IOReturn retireAfterQuiescence();
    void quarantine() {quarantined_=true;}
    /* Requires real CPU/device exclusion and retained ownership. Before GPU
     * writes, clean+invalidate; after genuine completion, invalidate only.
     * CPU must not dirty these pages while the device owns access. */
    /* A write-combined object is skipped unless include_write_combined: then its pages are maintained through the physical aperture,
     * for a client whose view turned out to be cacheable after all (NativeAdrenoVm::distrustWriteCombined). */
    IOReturn publishForDevice(size_t offset,size_t bytes,bool device_writes,bool include_write_combined=false);
    IOReturn acquireDeviceWrites(size_t offset,size_t bytes);
    bool quarantined() const {return quarantined_;}
    uint32_t deviceReferences() const {return device_references_;}
    size_t bytes() const {return bytes_;}
    size_t spanCount() const {return span_count_;}
    const NativeAdrenoPhysicalSpan *spans() const {return spans_;}
    void *mapping() const {return mapping_;}
    /* Borrowed descriptor, never release independently or expose table pools
     * through clientMemoryForType. Sharing requires a separate owner/task ABI. */
    IOBufferMemoryDescriptor *descriptor() const {return descriptor_;}
};
#endif
