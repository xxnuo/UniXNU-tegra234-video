// SPDX-License-Identifier: BSD-2-Clause-Patent
/*
 * OrinVtHost.cpp - Kernel host side of macOS 27.3 VideoToolbox paravirtualization ('vtpv')
 * wired directly to Tegra234 OrinNvdec (NVC7B0) + NvdecH264Core + NvdecHevcCore.
 *
 * Capabilities & lifecycle:
 *   - Advertises H.264 ('avc1') and HEVC ('hvc1' & 'hev1', 8-bit Main & 10-bit Main10)
 *     with VTRating = 400.
 *   - Session-scoped lazy NVDEC DMA pool over OrinNvdec Stage-1 4K pageable SMMU CB
 *     (or single-16K-page pageable / contiguous fallback) with idle background session
 *     pool reclamation so 4K multi-session playback never blows vm_page_find_contiguous.
 *   - On 'dsta': validates ImageDescription, parses 'avcC' / 'hvcC' extradata, launches
 *     dedicated session worker thread, and sends 'Dpba' requesting '420v' (8-bit NV12)
 *     or 'x420' (10-bit P010) IOSurfaces.
 *   - On 'dfrm': queues AU without blocking selector 3; worker runs NvdecH264Core /
 *     NvdecHevcCore -> packs NVC7B0 picparams & gather -> executes on OrinNvdec ->
 *     requests guest CVPixelBuffer via 'Dbuf' -> looks up guest IOSurface via
 *     IOSurfaceRootUserClient (IOUserClient2022 selector 4, 0xc68 lock result, holder
 *     fallback 0x23/0x22, 48-entry LRU cache with macOS 27 IOConnectTrap1(4,id)+(5,id)
 *     release) -> untiles Block-Linear GOB output (nvdec_bl_untile_nv12 /
 *     nvdec_bl_untile_p010) directly into guest IOSurface Y/UV planes -> emits 'Demt'.
 *   - Handles 'dfin' (drains/flushes POC reorder queue), 'dinv', '-dec', and clientClose
 *     with zero leaked DMA buffers, threads, or IOSurfaces.
 */

#if (defined(KERNEL) && defined(__APPLE__)) || defined(ORIN_VT_HOST_TEST)

#include "NvdecClc7b0.h"
#include "NvdecH264Core.h"
#include "NvdecHevcCore.h"
#include "OrinVideoABI.h"
#include "OrinVtWire.h"

#if defined(KERNEL) && defined(__APPLE__)
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOKitKeys.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <kern/thread.h>
#include <libkern/c++/OSString.h>
#include <pexpert/pexpert.h>

#include "OrinVideoKextCommon.h"

extern "C" {
int proc_selfpid(void);
ipc_space_t get_task_ipcspace(task_t task);
kern_return_t mach_port_deallocate(ipc_space_t space, mach_port_name_t name);
}
#else /* ORIN_VT_HOST_TEST */
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

typedef void *task_t;
typedef int IOReturn;
enum : IOReturn {
    kIOReturnSuccess     = 0,
    kIOReturnUnsupported = -536870201,
};

namespace orin_video {
struct KernelDmaBuffer {
    uint64_t iova        = 0ULL;
    uint64_t phys        = 0ULL;
    uint64_t physSeg0Len = 0ULL;
    uint64_t size        = 0ULL;
    uint64_t allocSize   = 0ULL;
    uint64_t mappedBytes = 0ULL;
    void    *virt        = nullptr;
};
inline void dcacheCleanInvRange(const void *, size_t) {}
} // namespace orin_video

struct OrinVtHostTestSurface {
    uint32_t id;
    uint32_t format;
    uint32_t planes;
    uint8_t *base;
    uint64_t size;
    struct {
        uint64_t width;
        uint64_t height;
        uint64_t offset;
        uint64_t bytesPerRow;
    } plane[2];
};

struct OrinVtHostTestBackend {
    void *ctx;
    bool (*is_ready)(void *ctx);
    void (*get_caps)(void *ctx, struct OrinVideoCaps *out_caps);
    bool (*alloc_dma)(void *ctx, uint64_t size, uint32_t flags, orin_video::KernelDmaBuffer *out_buf);
    void (*free_dma)(void *ctx, orin_video::KernelDmaBuffer *buf);
    IOReturn (*execute_frame)(void *ctx,
                              const orin_video::KernelDmaBuffer *cmd_buf,
                              uint32_t num_words,
                              void *status_virt,
                              size_t status_bytes,
                              uint32_t timeout_ms);
    bool (*lookup_surface)(void *ctx, uint32_t surface_id, OrinVtHostTestSurface *out_surf);
    void (*release_surface)(void *ctx, uint32_t surface_id);
    bool (*boot_arg)(void *ctx, const char *name, void *out_val, size_t max_len);
};

extern "C" void orin_vt_host_test_set_backend(const OrinVtHostTestBackend *backend);
#endif /* KERNEL && __APPLE__ */

using namespace orin_vtwire;

extern "C" {
volatile uint32_t vt_host_sessions       = 0u;
volatile uint32_t vt_host_frames_in      = 0u;
volatile uint32_t vt_host_frames_out     = 0u;
volatile uint32_t vt_host_frames_dropped = 0u;
volatile uint32_t vt_host_errors         = 0u;
volatile uint32_t vt_host_error_stage    = 0u;
volatile int32_t  vt_host_error_value    = 0;
volatile uint32_t vt_host_replies        = 0u;
volatile uint32_t vt_host_unknown        = 0u;
volatile uint32_t vt_host_last_unknown   = 0u;
volatile uint32_t vt_host_stage_cap      = 7u;
}

namespace {

/* ---- Platform primitives (XNU kernel vs host unit-test pthread harness) ---- */
#if defined(KERNEL) && defined(__APPLE__)

using VtLock   = IOLock *;
using VtThread = thread_t;

inline void *vtZeroAlloc(size_t bytes) {
    if (bytes == 0u) return nullptr;
    void *p = IOMalloc(static_cast<vm_size_t>(bytes));
    if (p) bzero(p, bytes);
    return p;
}

inline void vtFree(void *p, size_t bytes) {
    if (p) IOFree(p, static_cast<vm_size_t>(bytes));
}

inline VtLock vtLockAlloc() { return IOLockAlloc(); }
inline void vtLockFree(VtLock l) { if (l) IOLockFree(l); }
inline void vtLock(VtLock l) { IOLockLock(l); }
inline void vtUnlock(VtLock l) { IOLockUnlock(l); }

inline void vtWakeAll(VtLock l, void *event) {
    IOLockWakeup(l, event, false);
}

inline void vtSleep(VtLock l, void *event) {
    IOLockSleep(l, event, THREAD_UNINT);
}

inline uint64_t vtNowNs() {
    uint64_t abst = mach_absolute_time();
    uint64_t ns = 0ULL;
    absolutetime_to_nanoseconds(abst, &ns);
    return ns;
}

inline bool vtSleepDeadlineNs(VtLock l, void *event, uint64_t deadlineNs) {
    const uint64_t now = vtNowNs();
    if (now >= deadlineNs) {
        return false;
    }
    uint64_t deltaAbs = 0ULL;
    nanoseconds_to_absolutetime(deadlineNs - now, &deltaAbs);
    AbsoluteTime dl = mach_absolute_time() + deltaAbs;
    return IOLockSleepDeadline(l, event, dl, THREAD_UNINT) != THREAD_TIMED_OUT;
}

inline void vtDelayMs(uint32_t ms) {
    IOSleep(ms);
}

inline bool vtParseBootArg(const char *name, void *val, size_t size) {
    return PE_parse_boot_argn(name, val, int(size));
}

#define VT_LOG(...) IOLog(__VA_ARGS__)

#else /* ORIN_VT_HOST_TEST */

static OrinVtHostTestBackend gTestBackend = {};

struct HostLock {
    pthread_mutex_t mu;
    pthread_cond_t  cv;
};
using VtLock   = HostLock *;
using VtThread = pthread_t;

inline void *vtZeroAlloc(size_t bytes) {
    return bytes ? calloc(1u, bytes) : nullptr;
}

inline void vtFree(void *p, size_t) {
    free(p);
}

inline VtLock vtLockAlloc() {
    auto *l = static_cast<HostLock *>(calloc(1u, sizeof(HostLock)));
    if (!l) return nullptr;
    pthread_mutex_init(&l->mu, nullptr);
    pthread_cond_init(&l->cv, nullptr);
    return l;
}

inline void vtLockFree(VtLock l) {
    if (!l) return;
    pthread_cond_destroy(&l->cv);
    pthread_mutex_destroy(&l->mu);
    free(l);
}

inline void vtLock(VtLock l) { pthread_mutex_lock(&l->mu); }
inline void vtUnlock(VtLock l) { pthread_mutex_unlock(&l->mu); }
inline void vtWakeAll(VtLock l, void *) { pthread_cond_broadcast(&l->cv); }
inline void vtSleep(VtLock l, void *) { pthread_cond_wait(&l->cv, &l->mu); }

inline uint64_t vtNowNs() {
    struct timespec ts = {};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return uint64_t(ts.tv_sec) * 1000000000ULL + uint64_t(ts.tv_nsec);
}

inline bool vtSleepDeadlineNs(VtLock l, void *, uint64_t deadlineNs) {
    const uint64_t now = vtNowNs();
    if (now >= deadlineNs) return false;
    const uint64_t diff = deadlineNs - now;
    struct timespec rt = {};
    clock_gettime(CLOCK_REALTIME, &rt);
    uint64_t sec = uint64_t(rt.tv_sec) + (diff / 1000000000ULL);
    uint64_t nsec = uint64_t(rt.tv_nsec) + (diff % 1000000000ULL);
    if (nsec >= 1000000000ULL) {
        sec += 1ULL;
        nsec -= 1000000000ULL;
    }
    struct timespec abst = { time_t(sec), long(nsec) };
    return pthread_cond_timedwait(&l->cv, &l->mu, &abst) == 0;
}

inline void vtDelayMs(uint32_t ms) {
    struct timespec ts = { time_t(ms / 1000u), long((ms % 1000u) * 1000000ULL) };
    nanosleep(&ts, nullptr);
}

inline bool vtParseBootArg(const char *name, void *val, size_t size) {
    if (gTestBackend.boot_arg) {
        return gTestBackend.boot_arg(gTestBackend.ctx, name, val, size);
    }
    return false;
}

#define VT_LOG(...) ((void)0)

#endif /* KERNEL && __APPLE__ */

inline void recordError(uint32_t stage, int32_t value) {
    const uint32_t cnt = __atomic_fetch_add(&vt_host_errors, 1u, __ATOMIC_RELAXED);
    __atomic_store_n(&vt_host_error_stage, stage, __ATOMIC_RELAXED);
    __atomic_store_n(&vt_host_error_value, value, __ATOMIC_RELAXED);
    if (cnt < 32u) {
        VT_LOG("OrinVtHost: stage %u error %d\n", stage, value);
    }
}

/* ---- Backend wrappers for OrinNvdec ---- */
inline bool backendIsReady() {
#if defined(KERNEL) && defined(__APPLE__)
    return orinNvdecIsReady();
#else
    return gTestBackend.is_ready ? gTestBackend.is_ready(gTestBackend.ctx) : true;
#endif
}

inline void backendGetCaps(struct OrinVideoCaps *caps) {
    memset(caps, 0, sizeof(*caps));
#if defined(KERNEL) && defined(__APPLE__)
    orinNvdecGetCaps(caps);
#else
    if (gTestBackend.get_caps) {
        gTestBackend.get_caps(gTestBackend.ctx, caps);
    } else {
        caps->abi_version   = ORIN_VIDEO_ABI_VERSION;
        caps->engine_class  = ORIN_CLASS_NVC7B0_NVDEC;
        caps->host1x_class  = TEGRA234_HOST1X_CLASS_NVDEC;
        caps->codecs_mask   = ORIN_VIDEO_CODEC_H264 | ORIN_VIDEO_CODEC_HEVC;
        caps->max_width     = 8192u;
        caps->max_height    = 8192u;
        caps->max_bit_depth = 10u;
        caps->syncpt_id     = 16u;
        caps->stream_id     = TEGRA234_SID_NVDEC;
        caps->engine_ready  = 1u;
    }
#endif
}

inline bool backendAllocDma(uint64_t size, uint32_t flags, orin_video::KernelDmaBuffer *out) {
#if defined(KERNEL) && defined(__APPLE__)
    return orinNvdecAllocKernelBuffer(size, flags, out);
#else
    if (gTestBackend.alloc_dma) {
        return gTestBackend.alloc_dma(gTestBackend.ctx, size, flags, out);
    }
    return false;
#endif
}

inline void backendFreeDma(orin_video::KernelDmaBuffer *buf) {
    if (!buf || buf->iova == 0ULL) return;
#if defined(KERNEL) && defined(__APPLE__)
    orinNvdecFreeKernelBuffer(buf);
#else
    if (gTestBackend.free_dma) {
        gTestBackend.free_dma(gTestBackend.ctx, buf);
    }
    *buf = {};
#endif
}

inline IOReturn backendExecuteFrame(const orin_video::KernelDmaBuffer *cmdBuf,
                                    uint32_t numWords,
                                    void *statusVirt,
                                    size_t statusBytes,
                                    uint32_t timeoutMs) {
#if defined(KERNEL) && defined(__APPLE__)
    return orinNvdecExecuteFrame(cmdBuf, numWords, statusVirt, statusBytes, timeoutMs);
#else
    if (gTestBackend.execute_frame) {
        return gTestBackend.execute_frame(gTestBackend.ctx, cmdBuf, numWords,
                                          statusVirt, statusBytes, timeoutMs);
    }
    return kIOReturnUnsupported;
#endif
}

/* ---- IOSurfaceRootUserClient lookup & macOS 27 trap release ---- */
struct SurfaceView {
    uint64_t base   = 0ULL;
    uint64_t size   = 0ULL;
    uint32_t id     = 0u;
    uint32_t format = 0u;
    uint32_t planes = 0u;
    struct {
        uint64_t width;
        uint64_t height;
        uint64_t offset;
        uint64_t bytesPerRow;
    } plane[2] = {};
};

#if defined(KERNEL) && defined(__APPLE__)

constexpr uint32_t LockResultBytes         = 0xc68u;
constexpr uint32_t SurfaceReleaseSel       = 1u;
constexpr uint32_t SurfaceLookupSel        = 4u;
constexpr uint32_t SurfaceLookupFromPort   = 0x22u;
constexpr uint32_t SurfaceCreatePort       = 0x23u;
constexpr uint32_t SurfaceTrapRelease      = 4u;
constexpr uint32_t SurfaceTrapDestroyMap   = 5u;

IOService *surfaceRoot() {
    static IOService *root = nullptr;
    if (!root) {
        OSDictionary *matching = IOService::serviceMatching("IOSurfaceRoot");
        IOService *found = matching ? IOService::waitForMatchingService(matching, 1000000000ULL) : nullptr;
        OSSafeReleaseNULL(matching);
        if (found && !__sync_bool_compare_and_swap(&root, static_cast<IOService *>(nullptr), found)) {
            found->release();
        }
    }
    return root;
}

IOUserClient *openSurfaceClient(task_t task) {
    IOService *root = surfaceRoot();
    if (!root) return nullptr;
    IOUserClient *client = nullptr;
    const IOReturn r = root->newUserClient(task, task, 0, nullptr, &client);
    if (r != kIOReturnSuccess) {
        OSSafeReleaseNULL(client);
        return nullptr;
    }
    return client;
}

IOReturn surfaceMethod(IOUserClient *client,
                       uint32_t selector,
                       const uint64_t *input,
                       uint32_t inputCount,
                       uint64_t *output,
                       uint32_t outputCount,
                       void *structure,
                       uint32_t structureSize) {
    if (!client) return kIOReturnBadArgument;
    IOExternalMethodArguments arguments = {};
    arguments.version           = kIOExternalMethodArgumentsCurrentVersion;
    arguments.selector          = selector;
    arguments.scalarInput       = input;
    arguments.scalarInputCount  = inputCount;
    arguments.scalarOutput      = output;
    arguments.scalarOutputCount = outputCount;
    arguments.structureOutput   = structure;
    arguments.structureOutputSize = structureSize;
    /*
     * IOSurfaceRootUserClient on macOS 27 is an IOUserClient2022. A client opened
     * in-kernel via IOSurfaceRoot::newUserClient() does not go through
     * is_io_service_open_extended(), so IOUserClient::uc2022 stays false and
     * callExternalMethod() would route to the 5-arg stub which panics
     * ("wrong externalMethod for IOUserClient2022"). Dispatch directly via
     * IOUserClient2022::externalMethod() when OSDynamicCast succeeds.
     */
    IOUserClient2022 *client2022 = OSDynamicCast(IOUserClient2022, client);
    return client2022
        ? client2022->externalMethod(selector, reinterpret_cast<IOExternalMethodArgumentsOpaque *>(&arguments))
        : client->callExternalMethod(selector, &arguments);
}

IOUserClient *processSurfaceClient(int pid) {
    IOService *root = surfaceRoot();
    OSIterator *clients = root ? root->getClientIterator() : nullptr;
    if (!clients) return nullptr;
    char prefix[24] = {};
    snprintf(prefix, sizeof(prefix), "pid %d,", pid);
    const size_t prefixLen = strlen(prefix);
    IOUserClient *found = nullptr;
    while (OSObject *object = clients->getNextObject()) {
        IOUserClient *client = OSDynamicCast(IOUserClient, object);
        OSString *creator = client ? OSDynamicCast(OSString, client->getProperty(kIOUserClientCreatorKey)) : nullptr;
        if (creator && creator->getCStringNoCopy() &&
            strncmp(creator->getCStringNoCopy(), prefix, prefixLen) == 0) {
            found = client;
            found->retain();
            break;
        }
    }
    clients->release();
    return found;
}

IOReturn surfaceTrap(IOUserClient *client, uint32_t index, uint32_t id) {
    IOService *target = nullptr;
    IOExternalTrap *trap = client ? client->getTargetAndTrapForIndex(&target, index) : nullptr;
    if (!trap || !target || !trap->func) {
        return kIOReturnUnsupported;
    }
    IOTrap func = trap->func;
    return (target->*func)(reinterpret_cast<void *>(uintptr_t(id)),
                           nullptr, nullptr, nullptr, nullptr, nullptr);
}

void releaseSurface(IOUserClient *client, uint32_t id) {
    if (!client || id == 0u) {
        return;
    }
    /*
     * Exact macOS 27.3 IOSurfaceClientRelease sequence:
     *   IOConnectTrap1(4, id) (SurfaceTrapRelease) followed by IOConnectTrap1(5, id) (SurfaceTrapDestroyMap).
     * Falls back cleanly to externalMethod selector 1 if traps are absent.
     */
    IOReturn r = surfaceTrap(client, SurfaceTrapRelease, id);
    if (r == kIOReturnSuccess) {
        r = surfaceTrap(client, SurfaceTrapDestroyMap, id);
    } else if (r == kIOReturnUnsupported) {
        const uint64_t input = id;
        r = surfaceMethod(client, SurfaceReleaseSel, &input, 1u, nullptr, 0u, nullptr, 0u);
    }
    if (r != kIOReturnSuccess) {
        recordError(43u, r);
    }
}

bool lookupSurface(IOUserClient *client,
                   uint32_t id,
                   SurfaceView &view,
                   IOUserClient *holder = nullptr,
                   IOReturn *outStatus = nullptr) {
    auto *result = static_cast<uint8_t *>(vtZeroAlloc(LockResultBytes));
    if (!result) {
        if (outStatus) *outStatus = kIOReturnNoMemory;
        return false;
    }
    IOReturn status = kIOReturnBadArgument;
    if (holder) {
        const uint64_t create[2] = { id, 0ULL };
        uint64_t port = 0ULL;
        status = surfaceMethod(holder, SurfaceCreatePort, create, 2u, &port, 1u, nullptr, 0u);
        if (status == kIOReturnSuccess) {
            status = surfaceMethod(client, SurfaceLookupFromPort, &port, 1u,
                                   nullptr, 0u, result, LockResultBytes);
            mach_port_deallocate(get_task_ipcspace(current_task()), mach_port_name_t(port));
        } else {
            recordError(42u, status);
        }
    } else {
        const uint64_t input = id;
        status = surfaceMethod(client, SurfaceLookupSel, &input, 1u,
                               nullptr, 0u, result, LockResultBytes);
    }
    if (outStatus) *outStatus = status;

    bool good = (status == kIOReturnSuccess);
    if (good) {
        auto u64 = [&](uint32_t at) { uint64_t v = 0ULL; memcpy(&v, result + at, 8u); return v; };
        auto u32 = [&](uint32_t at) { uint32_t v = 0u;   memcpy(&v, result + at, 4u); return v; };
        view.base   = u64(0x00u);
        view.id     = u32(0x18u);
        view.size   = u64(0x20u);
        view.format = u32(0x48u);
        view.planes = u32(0x58u);
        for (uint32_t p = 0u; p < 2u && p < view.planes; ++p) {
            const uint32_t at = 0x88u + p * 0x98u;
            view.plane[p] = { u64(at), u64(at + 0x08u), u64(at + 0x18u), u64(at + 0x20u) };
        }
        good = (view.id == id && view.base != 0ULL && view.size != 0ULL && view.planes == 2u);
        if (!good) {
            recordError(40u, int32_t(view.planes));
            releaseSurface(client, id);
        }
    } else if (holder || status != kIOReturnNotPermitted) {
        recordError(41u, status);
    }
    vtFree(result, LockResultBytes);
    return good;
}

#endif /* KERNEL && __APPLE__ */

/* ---- Session, DMA Pool, and Worker Constants ---- */
constexpr uint64_t MaxSendBytes          = 64ULL << 20;
constexpr unsigned MaxInputs             = 1024u;
constexpr unsigned MaxKnownSurfaces      = 48u;
constexpr unsigned MaxSyncReplies        = 16u;
constexpr unsigned AsyncInFlight         = 3u;
constexpr uint64_t AsyncDemtTimeoutNs    = 2000ULL * 1000000ULL;
constexpr uint64_t HostRequestTimeoutNs  = 2000ULL * 1000000ULL;
constexpr uint64_t FinishTimeoutNs       = 2000ULL * 1000000ULL;
constexpr uint64_t IdlePollNs            = 1000ULL * 1000000ULL;
constexpr uint64_t EvictIdleNs           = 500ULL * 1000000ULL;
constexpr uint64_t DbufPauseNs           = 500ULL * 1000000ULL;
constexpr unsigned SoftActivePools       = 3u;
constexpr unsigned HardActivePools       = 5u;

struct SessionDmaPool {
    orin_video::KernelDmaBuffer pic_setup;
    orin_video::KernelDmaBuffer bitstream;
    orin_video::KernelDmaBuffer slice_offsets;
    orin_video::KernelDmaBuffer coloc;
    orin_video::KernelDmaBuffer history;
    orin_video::KernelDmaBuffer status;
    orin_video::KernelDmaBuffer mbhist;
    orin_video::KernelDmaBuffer hevc_scaling;
    orin_video::KernelDmaBuffer hevc_tiles;
    orin_video::KernelDmaBuffer hevc_filter;
    orin_video::KernelDmaBuffer cmdbuf;
    orin_video::KernelDmaBuffer dpb_surfaces[NVDEC_MAX_DPB_SURFACES];

    uint32_t dpb_luma_bytes   = 0u;
    uint32_t dpb_chroma_bytes = 0u;
    uint32_t alloc_calls      = 0u;
    uint32_t reuse_hits       = 0u;
    bool     active           = false;
};

struct Client;

struct Session {
    Session *next   = nullptr;
    Client  *client = nullptr;
    uint8_t  uuid[16] = {};
    uint32_t codec  = 0u;
    uint32_t width  = 0u;
    uint32_t height = 0u;
    uint32_t nalLength      = 4u;
    uint32_t p010ShiftLeft  = 0u;
    uint8_t  temporalLayers = 0u;
    bool     tenBit         = false;
    bool     dpbaTenBit     = false;
    uint32_t dpbaWidth      = 0u;
    uint32_t dpbaHeight     = 0u;
    bool     started        = false;
    bool     decodeOrder    = true;
    uint32_t hwSeq          = 0u;

    struct OrinVideoCaps         caps    = {};
    struct NvdecH264Core         h264    = {};
    struct NvdecHevcCore         hevc    = {};
    struct NvdecH264DecodeOutput h264Out = {};
    struct NvdecHevcDecodeOutput hevcOut = {};
    struct SessionDmaPool        pool    = {};

    /* Heap-resident scratch inside Session to keep XNU 16K stack frame < 512 B */
    uint8_t *packedBs        = nullptr;
    size_t   packedBsCap     = 0u;
    uint8_t  picBlob[1024]   = {};
    uint32_t sliceOffsets[65] = {};
    uint32_t gatherWords[256] = {};

    /* Per-DPB-slot decoded frame metadata for immediate or POC-reordered emission */
    int64_t  slotFrameId[NVDEC_MAX_DPB_SURFACES]   = {};
    uint32_t slotWidth[NVDEC_MAX_DPB_SURFACES]     = {};
    uint32_t slotHeight[NVDEC_MAX_DPB_SURFACES]    = {};
    uint32_t slotPitchY[NVDEC_MAX_DPB_SURFACES]    = {};
    uint32_t slotPitchUv[NVDEC_MAX_DPB_SURFACES]   = {};
    uint32_t slotGobLog2[NVDEC_MAX_DPB_SURFACES]   = {};
    uint32_t slotBitDepth[NVDEC_MAX_DPB_SURFACES]  = {};
    uint32_t slotLumaBytes[NVDEC_MAX_DPB_SURFACES] = {};
    bool     slotEmitted[NVDEC_MAX_DPB_SURFACES]   = {};

    VtLock   lock = nullptr;
    struct Input {
        int64_t  frame;
        uint8_t *bytes;
        uint32_t size;
        uint32_t capacity;
        int64_t  ptsUs;
        bool     sync;
        bool     isIdr;
    } inputs[MaxInputs] = {};
    unsigned inputHead = 0u;
    unsigned inputTail = 0u;

    uint32_t pendingFrames             = 0u;
    int64_t  outstanding[MaxInputs]    = {};
    unsigned outstandingCount          = 0u;

    bool     finishWanted      = false;
    bool     finished          = false;
    uint64_t finishRequest     = 0ULL;
    uint64_t finishDeadlineNs  = 0ULL;
    uint32_t pendingAtDeadline = 0u;

    bool     stopping          = false;
    bool     workerRunning     = false;
    bool     evictPoolWanted   = false;
    bool     poolEvicted       = false;
    uint64_t lastInputNs       = 0ULL;
    uint64_t dbufPauseUntilNs  = 0ULL;
    VtThread worker            = {};

    struct SyncReply {
        int64_t  frame;
        uint64_t request;
        uint64_t demt;
        bool     async;
    } syncReplies[MaxSyncReplies] = {};
    unsigned syncReplyCount = 0u;

    struct SentDemt {
        uint64_t request;
        uint64_t sentNs;
    } sentDemts[32] = {};
    unsigned sentDemtCount = 0u;

    uint32_t statIn      = 0u;
    uint32_t statOut     = 0u;
    uint32_t statDropped = 0u;

    /* Per-session IOSurfaceRootUserClient & 48-slot LRU cache */
    VtLock surfaceLock = nullptr;
#if defined(KERNEL) && defined(__APPLE__)
    IOUserClient *surfaces = nullptr;
    IOUserClient *holder   = nullptr;
#endif
    struct KnownSurface {
        uint32_t    id;
        SurfaceView view;
    } known[MaxKnownSurfaces] = {};
    unsigned knownCount = 0u;

    /* Host -> Guest request/reply synchronization (Dbuf, sync Demt) */
    uint64_t    nextHostRequest = 100ULL;
    uint64_t    awaitedRequest  = 0ULL;
    bool        replied         = false;
    int32_t     replyError      = 0;
    bool        replyHasUuid    = false;
    uint8_t     replyUuid[16]   = {};
    bool        replyHasSurface = false;
    SurfaceView replySurface    = {};
};

struct Client {
    void *transport = nullptr;
    bool (*send)(void *transport, const uint8_t *bytes, uint32_t size) = nullptr;
    task_t   task     = nullptr;
    int      pid      = 0;
    VtLock   lock     = nullptr;
    VtLock   listLock = nullptr;
    Session *sessions = nullptr;
};

static VtLock   gTableLock  = nullptr;
static Session *gTable[32]  = {};

void ensureGlobalLock() {
    if (__atomic_load_n(&gTableLock, __ATOMIC_ACQUIRE)) {
        return;
    }
    VtLock created = vtLockAlloc();
    VtLock expected = nullptr;
    if (!__atomic_compare_exchange_n(&gTableLock, &expected, created, false,
                                     __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        vtLockFree(created);
    }
}

void registerGlobalSession(Session *s) {
    ensureGlobalLock();
    if (!gTableLock) return;
    vtLock(gTableLock);
    bool exists = false;
    for (Session *slot : gTable) {
        if (slot == s) { exists = true; break; }
    }
    if (!exists) {
        for (Session *&slot : gTable) {
            if (!slot) { slot = s; break; }
        }
    }
    vtUnlock(gTableLock);
}

void unregisterGlobalSession(Session *s) {
    if (!gTableLock) return;
    vtLock(gTableLock);
    for (Session *&slot : gTable) {
        if (slot == s) { slot = nullptr; }
    }
    vtUnlock(gTableLock);
}

inline bool isHevcCodec(uint32_t codec) {
    return codec == CodecHvc1 || codec == CodecHev1;
}

bool hevcOffered() {
    uint32_t val = 1u;
    if (vtParseBootArg("vt-hevc", &val, sizeof(val))) {
        return val != 0u;
    }
    return true;
}

/* ---- DMA Pool Management ---- */
void poolReleaseDpb(Session *s) {
    for (uint32_t i = 0u; i < NVDEC_MAX_DPB_SURFACES; ++i) {
        backendFreeDma(&s->pool.dpb_surfaces[i]);
        s->slotEmitted[i] = true;
    }
    s->pool.dpb_luma_bytes = 0u;
    s->pool.dpb_chroma_bytes = 0u;
}

void poolReleaseAll(Session *s) {
    poolReleaseDpb(s);
    backendFreeDma(&s->pool.cmdbuf);
    backendFreeDma(&s->pool.hevc_filter);
    backendFreeDma(&s->pool.hevc_tiles);
    backendFreeDma(&s->pool.hevc_scaling);
    backendFreeDma(&s->pool.mbhist);
    backendFreeDma(&s->pool.status);
    backendFreeDma(&s->pool.history);
    backendFreeDma(&s->pool.coloc);
    backendFreeDma(&s->pool.slice_offsets);
    backendFreeDma(&s->pool.bitstream);
    backendFreeDma(&s->pool.pic_setup);
    __atomic_store_n(&s->pool.active, false, __ATOMIC_RELEASE);
}

void reclaimIdleSessionPools(Session *requester, bool force) {
    if (!gTableLock) return;
    const uint64_t now = vtNowNs();
    vtLock(gTableLock);
    unsigned activeCount = 0u;
    Session *bestIdle = nullptr;
    Session *oldestQuiet = nullptr;
    for (Session *cand : gTable) {
        if (!cand || cand == requester || !__atomic_load_n(&cand->pool.active, __ATOMIC_ACQUIRE)) {
            continue;
        }
        ++activeCount;
        const uint64_t lastIn = __atomic_load_n(&cand->lastInputNs, __ATOMIC_RELAXED);
        const uint32_t pend = __atomic_load_n(&cand->pendingFrames, __ATOMIC_RELAXED);
        if (pend == 0u) {
            if (!oldestQuiet || lastIn < oldestQuiet->lastInputNs) {
                oldestQuiet = cand;
            }
            if ((cand->finished || (now >= lastIn && (now - lastIn) >= EvictIdleNs)) &&
                (!bestIdle || (cand->finished && !bestIdle->finished) || lastIn < bestIdle->lastInputNs)) {
                bestIdle = cand;
            }
        }
    }
    Session *victim = nullptr;
    if (force) {
        victim = bestIdle ? bestIdle : oldestQuiet;
    } else if (activeCount >= HardActivePools) {
        victim = bestIdle ? bestIdle : oldestQuiet;
    } else if (activeCount >= SoftActivePools) {
        victim = bestIdle;
    }
    if (victim && victim->lock) {
        vtLock(victim->lock);
        victim->evictPoolWanted = true;
        vtWakeAll(victim->lock, &victim->inputs);
        vtUnlock(victim->lock);
    }
    vtUnlock(gTableLock);
    if (victim && force) {
        for (uint32_t w = 0u; w < 50u; ++w) {
            if (!__atomic_load_n(&victim->pool.active, __ATOMIC_ACQUIRE)) break;
            vtDelayMs(2u);
        }
    }
}

bool poolEnsureSlot(Session *s,
                    orin_video::KernelDmaBuffer *slot,
                    uint64_t minSize,
                    uint32_t flags) {
    if (minSize == 0ULL) {
        minSize = 4096ULL;
    }
    if (slot->iova != 0ULL && slot->virt != nullptr && slot->size >= minSize) {
        s->pool.reuse_hits++;
        return true;
    }
    backendFreeDma(slot);

    const uint64_t allocSz = (minSize + 0xfffULL) & ~0xfffULL;
    if (!backendAllocDma(allocSz, flags | ORIN_BUF_FLAG_COHERENT, slot)) {
        reclaimIdleSessionPools(s, true);
        if (!backendAllocDma(allocSz, flags | ORIN_BUF_FLAG_COHERENT, slot)) {
            return false;
        }
    }
    s->pool.alloc_calls++;
    __atomic_store_n(&s->pool.active, true, __ATOMIC_RELEASE);
    return true;
}

bool ensurePackedScratch(Session *s, size_t needed) {
    if (s->packedBs && s->packedBsCap >= needed) {
        return true;
    }
    size_t newCap = (s->packedBsCap > 0u) ? s->packedBsCap : 65536u;
    while (newCap < needed) {
        if (newCap > (MaxSendBytes / 2u)) {
            newCap = needed;
            break;
        }
        newCap *= 2u;
    }
    auto *nb = static_cast<uint8_t *>(vtZeroAlloc(newCap));
    if (!nb) {
        return false;
    }
    if (s->packedBs) {
        vtFree(s->packedBs, s->packedBsCap);
    }
    s->packedBs = nb;
    s->packedBsCap = newCap;
    return true;
}

/* ---- Known IOSurface LRU Cache ---- */
void releaseKnownSurfaceEntry(Session *s, uint32_t surfaceId) {
    if (surfaceId == 0u) return;
#if defined(KERNEL) && defined(__APPLE__)
    releaseSurface(s->surfaces, surfaceId);
#else
    (void)s;
    if (gTestBackend.release_surface) {
        gTestBackend.release_surface(gTestBackend.ctx, surfaceId);
    }
#endif
}

bool findKnownSurfaceLocked(Session *s, uint32_t id, SurfaceView &view) {
    for (unsigned i = 0u; i < s->knownCount; ++i) {
        if (s->known[i].id == id) {
            view = s->known[i].view;
            if (i + 1u < s->knownCount) {
                const auto hit = s->known[i];
                memmove(&s->known[i], &s->known[i + 1u], (s->knownCount - 1u - i) * sizeof(s->known[0]));
                s->known[s->knownCount - 1u] = hit;
            }
            return true;
        }
    }
    return false;
}

void rememberSurfaceLocked(Session *s, uint32_t id, const SurfaceView &view) {
    if (s->knownCount >= MaxKnownSurfaces) {
        releaseKnownSurfaceEntry(s, s->known[0].id);
        memmove(&s->known[0], &s->known[1], (MaxKnownSurfaces - 1u) * sizeof(s->known[0]));
        --s->knownCount;
    }
    s->known[s->knownCount++] = { id, view };
}

void releaseAllKnownSurfaces(Session *s) {
    if (!s || !s->surfaceLock) return;
    vtLock(s->surfaceLock);
    for (unsigned i = 0u; i < s->knownCount; ++i) {
        releaseKnownSurfaceEntry(s, s->known[i].id);
    }
    s->knownCount = 0u;
#if defined(KERNEL) && defined(__APPLE__)
    if (s->surfaces) {
        s->surfaces->clientClose();
        OSSafeReleaseNULL(s->surfaces);
    }
    OSSafeReleaseNULL(s->holder);
#endif
    vtUnlock(s->surfaceLock);
}

/* ---- Guest Messaging Helpers ---- */
bool sendToGuest(Client *c, const Writer &w, const uint8_t *buffer) {
    if (!c || !c->send || !w.ok()) {
        recordError(20u, int32_t(w.size()));
        return false;
    }
    __atomic_fetch_add(&vt_host_replies, 1u, __ATOMIC_RELAXED);
    return c->send(c->transport, buffer, w.size());
}

void replyStatus(Client *c, const Header &h, int32_t error) {
    uint8_t buffer[128];
    Writer w(buffer, sizeof(buffer));
    w.header(h.type, FlagReply, h.uuid, h.request);
    w.s32(cc(",err"), error);
    (void)sendToGuest(c, w, buffer);
}

bool hostRequest(Session *s, const Writer &w, const uint8_t *buffer, uint64_t request) {
    vtLock(s->lock);
    s->awaitedRequest  = request;
    s->replied         = false;
    s->replyError      = 0;
    s->replyHasUuid    = false;
    s->replyHasSurface = false;
    vtUnlock(s->lock);

    if (!sendToGuest(s->client, w, buffer)) {
        vtLock(s->lock);
        s->awaitedRequest = 0ULL;
        vtUnlock(s->lock);
        return false;
    }

    const uint64_t deadlineNs = vtNowNs() + HostRequestTimeoutNs;
    vtLock(s->lock);
    while (!s->replied && !s->stopping) {
        if (!vtSleepDeadlineNs(s->lock, &s->replied, deadlineNs)) {
            break;
        }
    }
    const bool gotReply = s->replied;
    s->awaitedRequest = 0ULL;
    vtUnlock(s->lock);
    if (!gotReply) {
        recordError(30u, int32_t(request));
    }
    return gotReply;
}

void forgetGuestSurfaceUuid(Session *s, const uint8_t uuid[16]) {
    uint8_t message[96];
    const uint64_t req = __atomic_fetch_add(&s->nextHostRequest, 1ULL, __ATOMIC_RELAXED);
    Writer w(message, sizeof(message));
    w.header(MsgDfub, FlagHostRequest, s->uuid, req);
    w.uuids(cc(",uu+"), uuid, 1u);
    (void)sendToGuest(s->client, w, message);
}

void sendPixelBufferAttributes(Session *s) {
    auto *p = static_cast<Plist *>(vtZeroAlloc(sizeof(Plist)));
    if (!p) return;
    uint8_t buffer[512];
    const int format = p->integer(s->tenBit ? int64_t(PixFmtX420) : int64_t(PixFmt420v));
    const int keys[6] = {
        p->string("Width"),
        p->string("Height"),
        p->string("PixelFormatType"),
        p->string("BytesPerRowAlignment"),
        p->string("PlaneAlignment"),
        p->string("IOSurfaceProperties"),
    };
    const int values[6] = {
        p->integer(int64_t(s->width)),
        p->integer(int64_t(s->height)),
        p->array(&format, 1u),
        p->integer(s->tenBit ? 64 : 128),
        p->integer(256),
        p->dict(nullptr, nullptr, 0u),
    };
    const int attrs = p->dict(keys, values, 6u);
    Writer w(buffer, sizeof(buffer));
    w.header(MsgDpba, FlagOneWay, s->uuid, 0ULL);
    w.plist(cc(",pba"), *p, attrs);
    (void)sendToGuest(s->client, w, buffer);
    s->dpbaWidth  = s->width;
    s->dpbaHeight = s->height;
    s->dpbaTenBit = s->tenBit;
    vtFree(p, sizeof(Plist));
}

/* ---- Synchronous & Throttled Asynchronous dfrm Accounting ---- */
unsigned asyncOutLocked(Session *s) {
    const uint64_t now = vtNowNs();
    unsigned n = s->outstandingCount;
    for (unsigned i = 0u; i < s->sentDemtCount;) {
        if (now >= s->sentDemts[i].sentNs && (now - s->sentDemts[i].sentNs) >= AsyncDemtTimeoutNs) {
            s->sentDemts[i] = s->sentDemts[--s->sentDemtCount];
        } else {
            ++n;
            ++i;
        }
    }
    return n;
}

void sendDfrmReply(Session *s, uint64_t request, int32_t error, bool async) {
    uint8_t buffer[128];
    Writer w(buffer, sizeof(buffer));
    w.header(MsgDfrm, FlagReply, s->uuid, request);
    w.s32(cc(",err"), error);
    w.u32(cc(",inf"), async ? VtDecodeInfoAsynchronous : VtDecodeInfoSynchronous);
    (void)sendToGuest(s->client, w, buffer);
}

bool isSyncFrame(Session *s, int64_t frame) {
    vtLock(s->lock);
    bool found = false;
    for (unsigned i = 0u; i < s->syncReplyCount; ++i) {
        if (!s->syncReplies[i].async && s->syncReplies[i].frame == frame) {
            found = true;
            break;
        }
    }
    vtUnlock(s->lock);
    return found;
}

void answerSyncFrame(Session *s, int64_t frame, int32_t error, uint64_t demtRequest = 0ULL) {
    uint64_t request = 0ULL;
    bool found = false;
    vtLock(s->lock);
    for (unsigned i = 0u; i < s->syncReplyCount; ++i) {
        if (!s->syncReplies[i].async &&
            (demtRequest ? (s->syncReplies[i].demt == demtRequest) : (s->syncReplies[i].frame == frame))) {
            request = s->syncReplies[i].request;
            s->syncReplies[i] = s->syncReplies[--s->syncReplyCount];
            found = true;
            break;
        }
    }
    vtUnlock(s->lock);
    if (found) {
        sendDfrmReply(s, request, error, false);
    }
}

void releaseAsyncReplies(Session *s, int32_t error = 0, bool all = false) {
    for (;;) {
        uint64_t request = 0ULL;
        bool found = false;
        vtLock(s->lock);
        if (all || asyncOutLocked(s) <= AsyncInFlight) {
            unsigned oldest = s->syncReplyCount;
            for (unsigned i = 0u; i < s->syncReplyCount; ++i) {
                if (s->syncReplies[i].async &&
                    (oldest == s->syncReplyCount || s->syncReplies[i].request < s->syncReplies[oldest].request)) {
                    oldest = i;
                }
            }
            if (oldest < s->syncReplyCount) {
                request = s->syncReplies[oldest].request;
                s->syncReplies[oldest] = s->syncReplies[--s->syncReplyCount];
                found = true;
            }
        }
        vtUnlock(s->lock);
        if (!found) return;
        sendDfrmReply(s, request, error, true);
    }
}

void answerAllDeferredFrames(Session *s, int32_t error) {
    releaseAsyncReplies(s, error, true);
    for (;;) {
        int64_t frame = 0;
        bool any = false;
        vtLock(s->lock);
        if (s->syncReplyCount > 0u) {
            frame = s->syncReplies[0].frame;
            any = true;
        }
        vtUnlock(s->lock);
        if (!any) return;
        answerSyncFrame(s, frame, error);
    }
}

void forgetDemt(Session *s, uint64_t request) {
    vtLock(s->lock);
    for (unsigned i = 0u; i < s->sentDemtCount; ++i) {
        if (s->sentDemts[i].request == request) {
            s->sentDemts[i] = s->sentDemts[--s->sentDemtCount];
            break;
        }
    }
    vtUnlock(s->lock);
}

bool takeOutstandingFrame(Session *s, int64_t frame) {
    bool found = false;
    vtLock(s->lock);
    for (unsigned i = 0u; i < s->outstandingCount; ++i) {
        if (s->outstanding[i] == frame) {
            s->outstanding[i] = s->outstanding[--s->outstandingCount];
            if (s->pendingFrames > 0u) {
                --s->pendingFrames;
            }
            found = true;
            break;
        }
    }
    vtUnlock(s->lock);
    return found;
}

bool sendDemtMessage(Session *s,
                     const Writer &e,
                     const uint8_t *message,
                     uint64_t request,
                     int64_t frame,
                     bool sync,
                     bool waitReply = true) {
    if (!sync) {
        vtLock(s->lock);
        if (s->decodeOrder && s->sentDemtCount < 32u) {
            s->sentDemts[s->sentDemtCount++] = { request, vtNowNs() };
        }
        vtUnlock(s->lock);
        const bool sent = sendToGuest(s->client, e, message);
        if (!sent) {
            forgetDemt(s, request);
        }
        releaseAsyncReplies(s);
        return sent;
    }

    vtLock(s->lock);
    for (unsigned i = 0u; i < s->syncReplyCount; ++i) {
        if (!s->syncReplies[i].async && s->syncReplies[i].frame == frame) {
            s->syncReplies[i].demt = request;
        }
    }
    vtUnlock(s->lock);

    const bool ok = waitReply ? hostRequest(s, e, message, request) : sendToGuest(s->client, e, message);
    if (ok == waitReply) {
        answerSyncFrame(s, frame, 0);
    }
    return ok;
}

void handOverDropped(Session *s, int64_t frame, bool waitReply = true) {
    ++s->statDropped;
    const bool sync = isSyncFrame(s, frame);
    uint8_t message[160];
    const uint64_t req = __atomic_fetch_add(&s->nextHostRequest, 1ULL, __ATOMIC_RELAXED);
    Writer e(message, sizeof(message));
    e.header(MsgDemt, FlagHostRequest, s->uuid, req);
    e.s64(cc(",frm"), frame);
    e.s32(cc(",err"), 0);
    e.u32(cc(",inf"), (sync ? VtDecodeInfoSynchronous : VtDecodeInfoAsynchronous) | VtDecodeInfoFrameDropped);
    if (sendDemtMessage(s, e, message, req, frame, sync, waitReply)) {
        __atomic_fetch_add(&vt_host_frames_dropped, 1u, __ATOMIC_RELAXED);
    }
}

void dropAllOutstanding(Session *s) {
    for (;;) {
        int64_t frame = 0;
        bool hasOne = false;
        vtLock(s->lock);
        if (s->outstandingCount > 0u) {
            frame = s->outstanding[--s->outstandingCount];
            if (s->pendingFrames > 0u) {
                --s->pendingFrames;
            }
            hasOne = true;
        }
        vtUnlock(s->lock);
        if (!hasOne) return;
        handOverDropped(s, frame, false);
    }
}

/* ---- Block-Linear GOB -> Guest IOSurface Plane Untiling ---- */
bool untileIntoGuestSurface(Session *s, uint32_t slot, const SurfaceView &to) {
    const auto &surfBuf = s->pool.dpb_surfaces[slot];
    if (!surfBuf.virt || to.planes < 2u || to.base == 0ULL || to.size == 0ULL) {
        return false;
    }

    const uint32_t srcW      = s->slotWidth[slot];
    const uint32_t srcH      = s->slotHeight[slot];
    const uint32_t pitchY    = s->slotPitchY[slot];
    const uint32_t pitchUv   = s->slotPitchUv[slot];
    const uint32_t gobLog2   = s->slotGobLog2[slot];
    const uint32_t bitDepth  = s->slotBitDepth[slot];
    const uint32_t lumaBytes = s->slotLumaBytes[slot];

    const uint32_t dstW = (srcW < to.plane[0].width)  ? srcW : uint32_t(to.plane[0].width);
    const uint32_t dstH = (srcH < to.plane[0].height) ? srcH : uint32_t(to.plane[0].height);
    if (dstW == 0u || dstH == 0u) {
        return false;
    }
    const uint32_t uvSamplesW = ((dstW + 1u) / 2u) * 2u;
    const uint32_t uvRowsH    = (dstH + 1u) / 2u;
    if (to.plane[1].height < uvRowsH) {
        return false;
    }

    const bool dstWide = (to.format == PixFmtX420 || to.format == PixFmtXf20);
    const bool dstNv12 = (to.format == PixFmt420v || to.format == PixFmt420f);
    if (!dstWide && !dstNv12) {
        recordError(62u, int32_t(to.format));
        return false;
    }

    const uint64_t bpp        = dstWide ? 2ULL : 1ULL;
    const uint64_t needRowY   = uint64_t(dstW) * bpp;
    const uint64_t needRowUv  = uint64_t(uvSamplesW) * bpp;
    const uint64_t strideY    = to.plane[0].bytesPerRow;
    const uint64_t strideUv   = to.plane[1].bytesPerRow;
    if (strideY < needRowY || strideUv < needRowUv ||
        strideY > 0xffffffffULL || strideUv > 0xffffffffULL ||
        (dstWide && (((strideY & 1ULL) != 0ULL) || ((strideUv & 1ULL) != 0ULL)))) {
        recordError(63u, int32_t(strideY));
        return false;
    }

    auto planeInBounds = [&](uint64_t off, uint64_t stride, uint32_t rows, uint64_t rowBytes) {
        if (rows == 0u || off > to.size || rowBytes > to.size - off) return false;
        const uint64_t span = uint64_t(rows - 1u) * stride;
        if (rows > 1u && span / uint64_t(rows - 1u) != stride) return false;
        return span <= (to.size - off - rowBytes);
    };
    if (!planeInBounds(to.plane[0].offset, strideY, dstH, needRowY) ||
        !planeInBounds(to.plane[1].offset, strideUv, uvRowsH, needRowUv)) {
        recordError(64u, int32_t(to.size));
        return false;
    }

    /* Invalidate CPU cache lines over non-coherent NVDEC DRAM output before untiling */
    orin_video::dcacheCleanInvRange(surfBuf.virt, size_t(surfBuf.size));

    const auto *srcY  = static_cast<const uint8_t *>(surfBuf.virt);
    const auto *srcUv = srcY + NVDEC_ALIGN_256(lumaBytes);

#if defined(KERNEL) && defined(__APPLE__)
    IOMemoryDescriptor *memory = IOMemoryDescriptor::withAddressRange(
        to.base, to.size, kIODirectionInOut, s->client->task);
    if (!memory || memory->prepare() != kIOReturnSuccess) {
        OSSafeReleaseNULL(memory);
        recordError(60u, 0);
        return false;
    }
    IOMemoryMap *map = memory->createMappingInTask(kernel_task, 0, kIOMapAnywhere);
    uint8_t *surface = map ? reinterpret_cast<uint8_t *>(map->getVirtualAddress()) : nullptr;
    if (!surface) {
        OSSafeReleaseNULL(map);
        memory->complete();
        memory->release();
        recordError(61u, 0);
        return false;
    }
#else
    uint8_t *surface = reinterpret_cast<uint8_t *>(uintptr_t(to.base));
#endif

    uint8_t *dstY  = surface + to.plane[0].offset;
    uint8_t *dstUv = surface + to.plane[1].offset;
    int rc = -1;

    if (bitDepth > 8u && dstWide) {
        rc = nvdec_bl_untile_p010(srcY, srcUv,
                                  reinterpret_cast<uint16_t *>(dstY),
                                  reinterpret_cast<uint16_t *>(dstUv),
                                  dstW, dstH,
                                  pitchY, pitchUv,
                                  uint32_t(strideY), uint32_t(strideUv),
                                  gobLog2, s->p010ShiftLeft);
    } else if (bitDepth <= 8u && dstNv12) {
        rc = nvdec_bl_untile_nv12(srcY, srcUv,
                                  dstY, dstUv,
                                  dstW, dstH,
                                  pitchY, pitchUv,
                                  uint32_t(strideY), uint32_t(strideUv),
                                  gobLog2);
    } else if (bitDepth <= 8u && dstWide) {
        /* 8-bit GOB -> 10-bit P010 surface fallback: untile into high bytes, then widen in-place */
        rc = nvdec_bl_untile_nv12(srcY, srcUv,
                                  dstY, dstUv,
                                  dstW, dstH,
                                  pitchY, pitchUv,
                                  uint32_t(strideY), uint32_t(strideUv),
                                  gobLog2);
        if (rc == 0) {
            for (uint32_t y = 0u; y < dstH; ++y) {
                auto *row8  = dstY + uint64_t(y) * strideY;
                auto *row16 = reinterpret_cast<uint16_t *>(row8);
                for (uint32_t x = dstW; x > 0u; --x) {
                    row16[x - 1u] = static_cast<uint16_t>(uint32_t(row8[x - 1u]) << 8);
                }
            }
            for (uint32_t y = 0u; y < uvRowsH; ++y) {
                auto *row8  = dstUv + uint64_t(y) * strideUv;
                auto *row16 = reinterpret_cast<uint16_t *>(row8);
                for (uint32_t x = uvSamplesW; x > 0u; --x) {
                    row16[x - 1u] = static_cast<uint16_t>(uint32_t(row8[x - 1u]) << 8);
                }
            }
        }
    } else {
        /* 10-bit GOB -> 8-bit NV12 surface fallback: scalar GOB byte lookup with zero extra alloc */
        auto untile10To8 = [&](const uint8_t *srcBl, uint32_t srcPitch,
                               uint8_t *dstLin, uint64_t dstStride,
                               uint32_t wSamples, uint32_t hRows) {
            const uint32_t gobsY     = 2u << (gobLog2 & 0x7u);
            const uint32_t blockW    = (srcPitch + 63u) / 64u;
            const uint32_t blockSize = gobsY * 512u;
            for (uint32_t y = 0u; y < hRows; ++y) {
                const uint32_t by  = y / (gobsY * 8u);
                const uint32_t gy  = (y / 8u) % gobsY;
                const uint32_t yg  = y & 7u;
                const uint32_t rowBase = (by * blockW) * blockSize + gy * 512u;
                uint8_t *drow = dstLin + uint64_t(y) * dstStride;
                for (uint32_t sx = 0u; sx < wSamples; ++sx) {
                    const uint32_t xb0 = sx * 2u;
                    const uint32_t gx  = xb0 / 64u;
                    const uint32_t xg0 = xb0 & 63u;
                    const uint32_t xg1 = xg0 + 1u;
                    const uint32_t off0 = rowBase + gx * blockSize +
                        (((xg0 & 0x20u) << 3) | ((yg & 0x06u) << 5) | ((xg0 & 0x10u) << 1) | ((yg & 0x01u) << 4) | (xg0 & 0x0fu));
                    const uint32_t off1 = rowBase + gx * blockSize +
                        (((xg1 & 0x20u) << 3) | ((yg & 0x06u) << 5) | ((xg1 & 0x10u) << 1) | ((yg & 0x01u) << 4) | (xg1 & 0x0fu));
                    const uint16_t raw = static_cast<uint16_t>(uint32_t(srcBl[off0]) | (uint32_t(srcBl[off1]) << 8));
                    const uint16_t p010 = static_cast<uint16_t>((uint32_t(raw) << s->p010ShiftLeft) & 0xffc0u);
                    drow[sx] = uint8_t(p010 >> 8);
                }
            }
        };
        untile10To8(srcY, pitchY, dstY, strideY, dstW, dstH);
        untile10To8(srcUv, pitchUv, dstUv, strideUv, uvSamplesW, uvRowsH);
        rc = 0;
    }

    if (rc == 0) {
        orin_video::dcacheCleanInvRange(dstY, size_t(uint64_t(dstH - 1u) * strideY + needRowY));
        orin_video::dcacheCleanInvRange(dstUv, size_t(uint64_t(uvRowsH - 1u) * strideUv + needRowUv));
    } else {
        recordError(65u, rc);
    }

#if defined(KERNEL) && defined(__APPLE__)
    OSSafeReleaseNULL(map);
    memory->complete();
    memory->release();
#endif
    return rc == 0;
}

void emitDecodedSlot(Session *s, uint32_t slot, int64_t frameId) {
    if (!takeOutstandingFrame(s, frameId)) {
        return;
    }
    if (vtNowNs() < s->dbufPauseUntilNs) {
        handOverDropped(s, frameId);
        return;
    }

    /* Ask guest VideoToolbox for a CVPixelBuffer / IOSurface from its Dpba pool */
    uint8_t reqMsg[128];
    const uint64_t dbufReq = __atomic_fetch_add(&s->nextHostRequest, 1ULL, __ATOMIC_RELAXED);
    Writer w(reqMsg, sizeof(reqMsg));
    w.header(MsgDbuf, FlagHostRequest, s->uuid, dbufReq);
    w.s64(cc(",frm"), frameId);
    const bool replied = hostRequest(s, w, reqMsg, dbufReq);
    if (!replied || s->replyError != 0 || !s->replyHasSurface || !s->replyHasUuid) {
        if (replied && s->replyError == 0 && s->replyHasUuid) {
            forgetGuestSurfaceUuid(s, s->replyUuid);
        }
        recordError(31u, s->replyError);
        if (!replied) {
            s->dbufPauseUntilNs = vtNowNs() + DbufPauseNs;
        }
        handOverDropped(s, frameId);
        return;
    }

    uint8_t pixelBufferUuid[16];
    memcpy(pixelBufferUuid, s->replyUuid, 16u);
    const SurfaceView surface = s->replySurface;

    const uint32_t cap = __atomic_load_n(&vt_host_stage_cap, __ATOMIC_ACQUIRE);
    const bool ok = (cap >= 6u) ? untileIntoGuestSurface(s, slot, surface) : true;
    if (s->statOut < 3u || !ok || cap < 7u) {
        VT_LOG("OrinVtHost: emit cap=%u frame=%lld slot=%u surf=%u fmt=0x%x base=0x%llx sz=%llu untile=%u\n",
               cap, (long long)frameId, slot, surface.id, surface.format,
               (unsigned long long)surface.base, (unsigned long long)surface.size, ok ? 1u : 0u);
    }

    uint8_t emitMsg[256];
    const bool sync = isSyncFrame(s, frameId);
    const uint64_t emitReq = __atomic_fetch_add(&s->nextHostRequest, 1ULL, __ATOMIC_RELAXED);
    Writer e(emitMsg, sizeof(emitMsg));
    e.header(MsgDemt, FlagHostRequest, s->uuid, emitReq);
    e.s64(cc(",frm"), frameId);
    e.s32(cc(",err"), ok ? VtOk : VtErrMalfunction);
    e.u32(cc(",inf"), sync ? VtDecodeInfoSynchronous : VtDecodeInfoAsynchronous);
    e.uuid(cc(",uui"), pixelBufferUuid);
    if (sendDemtMessage(s, e, emitMsg, emitReq, frameId, sync, true) && ok) {
        __atomic_fetch_add(&vt_host_frames_out, 1u, __ATOMIC_RELAXED);
        ++s->statOut;
    }
}

/* ---- Decode One Queued Access Unit on OrinNvdec ---- */
void decodeAndEmitInput(Session *s, const Session::Input &in) {
    if (s->poolEvicted) {
        if (!in.isIdr) {
            if (takeOutstandingFrame(s, in.frame)) {
                handOverDropped(s, in.frame);
            }
            return;
        }
        s->poolEvicted = false;
    }

    if (!ensurePackedScratch(s, size_t(in.size) + 512u)) {
        recordError(11u, int32_t(in.size));
        if (takeOutstandingFrame(s, in.frame)) {
            handOverDropped(s, in.frame);
        }
        return;
    }

    size_t   picBytes      = 0u;
    uint32_t packedLen     = 0u;
    uint32_t sliceCnt      = 0u;
    uint32_t c7b0Codec     = 0u;
    uint32_t width         = 0u;
    uint32_t height        = 0u;
    uint32_t codedH        = 0u;
    uint32_t bitDepth      = 8u;
    uint32_t pitchY        = 0u;
    uint32_t pitchUv       = 0u;
    uint32_t gobLog2       = 0u;
    uint32_t currSlot      = 0u;
    int32_t  currPoc       = 0;
    uint64_t colocSz       = 65536ULL;
    uint64_t histSz        = 262144ULL;
    uint64_t mbhSz         = 65536ULL;
    uint64_t hevcFilterSz  = 0ULL;
    uint32_t hevcSaoOff    = 0u;
    uint8_t  activeSlots[NVDEC_MAX_DPB_SURFACES] = {};

    if (!isHevcCodec(s->codec)) {
        int rc = nvdec_h264_core_decode_au(&s->h264,
                                           in.bytes, in.size,
                                           s->nalLength,
                                           s->packedBs, s->packedBsCap,
                                           s->sliceOffsets, 65u,
                                           &s->h264Out);
        if (rc != 0) {
            VT_LOG("OrinVtHost: h264 parse fail rc=%d size=%u\n", rc, in.size);
            recordError(12u, rc);
            if (takeOutstandingFrame(s, in.frame)) {
                handOverDropped(s, in.frame);
            }
            return;
        }
        const struct NvdecH264PicParams *pp = &s->h264Out.pic_params;
        picBytes = nvdec_h264_pack_picparams(pp, s->picBlob, sizeof(s->picBlob));
        if (picBytes == 0u) {
            recordError(13u, 0);
            if (takeOutstandingFrame(s, in.frame)) {
                handOverDropped(s, in.frame);
            }
            return;
        }

        c7b0Codec = NVC7B0_CTRL_CODEC_H264;
        packedLen = s->h264Out.packed_bitstream_len;
        sliceCnt  = s->h264Out.slice_count;
        width     = pp->width;
        height    = pp->height;
        codedH    = height;
        bitDepth  = 8u;
        pitchY    = pp->pitch_luma;
        pitchUv   = pp->pitch_chroma;
        gobLog2   = pp->gob_height_log2;
        currSlot  = s->h264Out.curr_pic_idx;
        currPoc   = s->h264Out.curr_poc;

        if (currSlot < NVDEC_MAX_DPB_SURFACES) activeSlots[currSlot] = 1u;
        for (uint32_t i = 0u; i < 16u; ++i) {
            if (!pp->dpb[i].not_existing && pp->dpb[i].state != 0u &&
                pp->dpb[i].index < NVDEC_MAX_DPB_SURFACES) {
                activeSlots[pp->dpb[i].index] = 1u;
            }
        }
        const uint64_t perPicColoc = NVDEC_ALIGN_256(((width + 15u) / 16u) * ((height + 15u) / 16u) * 64u);
        colocSz = perPicColoc * NVDEC_MAX_DPB_SURFACES + 4096ULL;
        if (colocSz < 65536ULL) colocSz = 65536ULL;
        histSz = pp->hist_buffer_size ? uint64_t(pp->hist_buffer_size) : 262144ULL;
        mbhSz  = NVDEC_ALIGN_256(pp->mbhist_buffer_size + 4096u);
        if (mbhSz < 65536ULL) mbhSz = 65536ULL;
    } else {
        int rc = nvdec_hevc_core_decode_au(&s->hevc,
                                           in.bytes, in.size,
                                           s->nalLength,
                                           s->packedBs, s->packedBsCap,
                                           s->sliceOffsets, 65u,
                                           &s->hevcOut);
        if (rc != 0) {
            VT_LOG("OrinVtHost: hevc parse fail rc=%d size=%u\n", rc, in.size);
            recordError(14u, rc);
            if (takeOutstandingFrame(s, in.frame)) {
                handOverDropped(s, in.frame);
            }
            return;
        }
        const struct NvdecHevcPicParams *pp = &s->hevcOut.pic_params;
        picBytes = nvdec_hevc_pack_picparams(pp, s->picBlob, sizeof(s->picBlob));
        if (picBytes == 0u) {
            recordError(15u, 0);
            if (takeOutstandingFrame(s, in.frame)) {
                handOverDropped(s, in.frame);
            }
            return;
        }

        c7b0Codec    = NVC7B0_CTRL_CODEC_HEVC;
        packedLen    = s->hevcOut.packed_bitstream_len;
        sliceCnt     = s->hevcOut.slice_count;
        width        = s->hevcOut.display_width;
        height       = s->hevcOut.display_height;
        codedH       = uint32_t(pp->pic_height_in_luma_samples);
        bitDepth     = s->hevcOut.bit_depth;
        pitchY       = pp->pitch_luma;
        pitchUv      = pp->pitch_chroma;
        gobLog2      = pp->gob_height_log2;
        currSlot     = s->hevcOut.curr_pic_idx;
        currPoc      = s->hevcOut.curr_poc;
        hevcFilterSz = pp->filter_buf_total_bytes;
        hevcSaoOff   = pp->sao_buf_offset_bytes;

        if (currSlot < NVDEC_MAX_DPB_SURFACES) activeSlots[currSlot] = 1u;
        for (uint32_t i = 0u; i < NVDEC_HEVC_DPB_SLOTS; ++i) {
            if (s->hevc.dpb[i].used_for_reference) {
                activeSlots[i] = 1u;
            }
        }
        colocSz = uint64_t(pp->colmv_buf_size_bytes) * NVDEC_HEVC_MAX_DPB_SURFACES + 4096ULL;
        if (colocSz < 65536ULL) colocSz = 65536ULL;
    }

    if (currSlot >= NVDEC_MAX_DPB_SURFACES || width == 0u || height == 0u) {
        recordError(16u, int32_t(currSlot));
        if (takeOutstandingFrame(s, in.frame)) {
            handOverDropped(s, in.frame);
        }
        return;
    }
    const uint32_t cap = __atomic_load_n(&vt_host_stage_cap, __ATOMIC_ACQUIRE);
    if (cap <= 1u) {
        VT_LOG("OrinVtHost: cap=1 stop after parse frame=%lld slot=%u %ux%u packed=%u slices=%u\n",
               (long long)in.frame, currSlot, width, height, packedLen, sliceCnt);
        if (takeOutstandingFrame(s, in.frame)) {
            handOverDropped(s, in.frame);
        }
        return;
    }

    /* Update guest CVPixelBufferPool via Dpba if in-band SPS changed geometry or bit-depth */
    const bool nowTenBit = (bitDepth > 8u);
    if (width != s->dpbaWidth || height != s->dpbaHeight || nowTenBit != s->dpbaTenBit) {
        s->width  = width;
        s->height = height;
        s->tenBit = nowTenBit;
        sendPixelBufferAttributes(s);
    }

    /*
     * In POC display-order mode (vt-order=0), if pre-decode bumping (e.g. IDR or full 17-slot DPB)
     * scheduled an earlier un-emitted frame that occupied `currSlot` or lower POCs before overwrite,
     * emit any pre-decode bumped slot `currSlot` BEFORE NVDEC overwrites `dpb_surfaces[currSlot]`.
     */
    if (!s->decodeOrder) {
        if (!isHevcCodec(s->codec)) {
            for (uint32_t d = 0u; d < s->h264Out.display_count; ++d) {
                const auto &df = s->h264Out.display_frames[d];
                if (df.dpb_slot == currSlot && df.poc != currPoc &&
                    !s->slotEmitted[currSlot] && s->pool.dpb_surfaces[currSlot].virt != nullptr) {
                    emitDecodedSlot(s, currSlot, s->slotFrameId[currSlot]);
                    s->slotEmitted[currSlot] = true;
                }
            }
        } else {
            for (uint32_t d = 0u; d < s->hevcOut.display_count; ++d) {
                const auto &df = s->hevcOut.display_frames[d];
                if (df.dpb_slot == currSlot && df.poc != currPoc &&
                    !s->slotEmitted[currSlot] && s->pool.dpb_surfaces[currSlot].virt != nullptr) {
                    emitDecodedSlot(s, currSlot, s->slotFrameId[currSlot]);
                    s->slotEmitted[currSlot] = true;
                }
            }
        }
    }

    const uint32_t lumaBytes   = nvdec_bl_surface_size(pitchY, codedH, gobLog2);
    const uint32_t chromaBytes = nvdec_bl_surface_size(pitchUv, (codedH + 1u) / 2u, gobLog2);
    const uint64_t surfSz      = uint64_t(NVDEC_ALIGN_256(lumaBytes)) + uint64_t(NVDEC_ALIGN_256(chromaBytes));

    if ((s->pool.dpb_luma_bytes != 0u && s->pool.dpb_luma_bytes != lumaBytes) ||
        (s->pool.dpb_chroma_bytes != 0u && s->pool.dpb_chroma_bytes != chromaBytes)) {
        poolReleaseDpb(s);
    }
    s->pool.dpb_luma_bytes   = lumaBytes;
    s->pool.dpb_chroma_bytes = chromaBytes;

    const uint64_t bsMin = (packedLen + 4096u > 262144u) ? uint64_t(packedLen + 4096u) : 262144ULL;
    bool poolOk =
        poolEnsureSlot(s, &s->pool.pic_setup,     4096ULL, ORIN_BUF_FLAG_PIC_SETUP) &&
        poolEnsureSlot(s, &s->pool.bitstream,     bsMin,   ORIN_BUF_FLAG_BITSTREAM) &&
        poolEnsureSlot(s, &s->pool.slice_offsets, 4096ULL, ORIN_BUF_FLAG_SCRATCH)   &&
        poolEnsureSlot(s, &s->pool.coloc,         colocSz, ORIN_BUF_FLAG_COLOC)     &&
        poolEnsureSlot(s, &s->pool.history,       histSz,  ORIN_BUF_FLAG_SCRATCH)   &&
        poolEnsureSlot(s, &s->pool.status,        4096ULL, ORIN_BUF_FLAG_SCRATCH)   &&
        poolEnsureSlot(s, &s->pool.cmdbuf,        4096ULL, ORIN_BUF_FLAG_CMDBUF);

    if (poolOk && c7b0Codec == NVC7B0_CTRL_CODEC_H264) {
        poolOk = poolEnsureSlot(s, &s->pool.mbhist, mbhSz, ORIN_BUF_FLAG_SCRATCH);
    } else if (poolOk && c7b0Codec == NVC7B0_CTRL_CODEC_HEVC) {
        const uint64_t hevcFilterTotal = NVDEC_ALIGN_256(hevcFilterSz) + 65536ULL; /* +64 KiB INTRA_TOP_BUF */
        poolOk =
            poolEnsureSlot(s, &s->pool.hevc_scaling, NVDEC_HEVC_SCALING_LIST_SIZE, ORIN_BUF_FLAG_SCRATCH) &&
            poolEnsureSlot(s, &s->pool.hevc_tiles,   NVDEC_HEVC_TILE_SIZES_SIZE,   ORIN_BUF_FLAG_SCRATCH) &&
            poolEnsureSlot(s, &s->pool.hevc_filter,  hevcFilterTotal,              ORIN_BUF_FLAG_SCRATCH);
    }
    for (uint32_t slot = 0u; poolOk && slot < NVDEC_MAX_DPB_SURFACES; ++slot) {
        if (activeSlots[slot]) {
            poolOk = poolEnsureSlot(s, &s->pool.dpb_surfaces[slot], surfSz, ORIN_BUF_FLAG_SURFACE_LUMA);
        }
    }
    if (!poolOk) {
        recordError(17u, int32_t(surfSz));
        if (takeOutstandingFrame(s, in.frame)) {
            handOverDropped(s, in.frame);
        }
        return;
    }
    if (cap <= 2u) {
        VT_LOG("OrinVtHost: cap=2 stop after pool frame=%lld pic=0x%llx bs=0x%llx filt=0x%llx dpb=0x%llx\n",
               (long long)in.frame,
               (unsigned long long)s->pool.pic_setup.iova,
               (unsigned long long)s->pool.bitstream.iova,
               (unsigned long long)s->pool.hevc_filter.iova,
               (unsigned long long)s->pool.dpb_surfaces[currSlot].iova);
        if (takeOutstandingFrame(s, in.frame)) {
            handOverDropped(s, in.frame);
        }
        return;
    }

    /* Populate per-frame NVDEC DMA inputs and flush CPU cache lines before EXECUTE */
    memset(s->pool.pic_setup.virt, 0, 1024u);
    memcpy(s->pool.pic_setup.virt, s->picBlob, picBytes);
    orin_video::dcacheCleanInvRange(s->pool.pic_setup.virt, 1024u);

    memcpy(s->pool.bitstream.virt, s->packedBs, packedLen);
    orin_video::dcacheCleanInvRange(s->pool.bitstream.virt, packedLen);

    auto *so = static_cast<uint32_t *>(s->pool.slice_offsets.virt);
    const uint32_t soCount = (sliceCnt + 1u <= 65u) ? (sliceCnt + 1u) : 65u;
    memset(so, 0, 260u);
    for (uint32_t i = 0u; i < soCount; ++i) {
        so[i] = s->sliceOffsets[i];
    }
    orin_video::dcacheCleanInvRange(so, 260u);

    memset(s->pool.status.virt, 0, 512u);
    orin_video::dcacheCleanInvRange(s->pool.status.virt, 512u);

    if (c7b0Codec == NVC7B0_CTRL_CODEC_HEVC) {
        memcpy(s->pool.hevc_scaling.virt, s->hevcOut.scaling_list_blob, NVDEC_HEVC_SCALING_LIST_SIZE);
        orin_video::dcacheCleanInvRange(s->pool.hevc_scaling.virt, NVDEC_HEVC_SCALING_LIST_SIZE);
        memcpy(s->pool.hevc_tiles.virt, s->hevcOut.tile_sizes_blob, NVDEC_HEVC_TILE_SIZES_SIZE);
        orin_video::dcacheCleanInvRange(s->pool.hevc_tiles.virt, NVDEC_HEVC_TILE_SIZES_SIZE);
    }

    struct NvdecC7b0Job job = {};
    job.codec                   = c7b0Codec;
    job.picture_index           = currSlot;
    job.stream_id               = TEGRA234_SID_NVDEC;
    job.syncpt_id               = s->caps.syncpt_id ? s->caps.syncpt_id : 16u;
    job.err_conceal             = 1u;
    job.bufs.pic_setup_iova     = s->pool.pic_setup.iova;
    job.bufs.bitstream_iova     = s->pool.bitstream.iova;
    job.bufs.slice_offsets_iova = s->pool.slice_offsets.iova;
    job.bufs.coloc_iova         = s->pool.coloc.iova;
    job.bufs.history_iova       = s->pool.history.iova;
    job.bufs.status_iova        = s->pool.status.iova;
    job.bufs.semaphore_iova     = s->pool.status.iova + 256ULL;
    job.bufs.semaphore_payload  = 0x5a5a0000u | ((++s->hwSeq) & 0xffffu);

    if (c7b0Codec == NVC7B0_CTRL_CODEC_H264) {
        job.bufs.mbhist_iova = s->pool.mbhist.iova;
    } else {
        job.bufs.hevc_scaling_iova    = s->pool.hevc_scaling.iova;
        job.bufs.hevc_tile_sizes_iova = s->pool.hevc_tiles.iova;
        job.bufs.hevc_filter_iova     = s->pool.hevc_filter.iova;
        job.bufs.hevc_sao_iova        = s->pool.hevc_filter.iova + uint64_t(hevcSaoOff);
        job.bufs.hevc_intra_top_iova  = s->pool.hevc_filter.iova + uint64_t(NVDEC_ALIGN_256(hevcFilterSz));
    }
    const uint64_t fallbackLuma   = s->pool.dpb_surfaces[currSlot].iova;
    const uint64_t fallbackChroma = fallbackLuma + NVDEC_ALIGN_256(lumaBytes);
    for (uint32_t slot = 0u; slot < NVDEC_MAX_DPB_SURFACES; ++slot) {
        if (s->pool.dpb_surfaces[slot].iova != 0ULL) {
            job.bufs.dpb_luma_iova[slot]   = s->pool.dpb_surfaces[slot].iova;
            job.bufs.dpb_chroma_iova[slot] = s->pool.dpb_surfaces[slot].iova + NVDEC_ALIGN_256(lumaBytes);
        } else if (c7b0Codec == NVC7B0_CTRL_CODEC_HEVC && slot < NVDEC_HEVC_MAX_DPB_SURFACES && fallbackLuma != 0ULL) {
            job.bufs.dpb_luma_iova[slot]   = fallbackLuma;
            job.bufs.dpb_chroma_iova[slot] = fallbackChroma;
        }
    }

    uint32_t numGatherWords = 0u;
    if (nvdec_c7b0_build_gather(&job, s->gatherWords, 256u, &numGatherWords) != 0 || numGatherWords == 0u) {
        recordError(18u, 0);
        if (takeOutstandingFrame(s, in.frame)) {
            handOverDropped(s, in.frame);
        }
        return;
    }

    memcpy(s->pool.cmdbuf.virt, s->gatherWords, size_t(numGatherWords) * sizeof(uint32_t));
    orin_video::dcacheCleanInvRange(s->pool.cmdbuf.virt, size_t(numGatherWords) * sizeof(uint32_t));

    const IOReturn hwRc = backendExecuteFrame(&s->pool.cmdbuf,
                                              numGatherWords,
                                              s->pool.status.virt,
                                              size_t(s->pool.status.size),
                                              1000u);
    if (s->statIn <= 3u || hwRc != kIOReturnSuccess) {
        const auto *stWords = static_cast<const uint32_t *>(s->pool.status.virt);
        (void)stWords;
        VT_LOG("OrinVtHost: hw frame=%lld rc=0x%x slot=%u %ux%u pitch=(%u,%u) gob=%u st=[%u,%u,%u,0x%x]\n",
               (long long)in.frame, (unsigned)hwRc, currSlot, width, height, pitchY, pitchUv, gobLog2,
               stWords ? stWords[0] : 0u, stWords ? stWords[1] : 0u,
               stWords ? stWords[2] : 0u, stWords ? stWords[3] : 0u);
    }
    if (hwRc != kIOReturnSuccess) {
        recordError(19u, hwRc);
        if (takeOutstandingFrame(s, in.frame)) {
            handOverDropped(s, in.frame);
        }
        return;
    }
    if (cap <= 3u) {
        VT_LOG("OrinVtHost: cap=3 stop after hw_exec frame=%lld\n", (long long)in.frame);
        if (takeOutstandingFrame(s, in.frame)) {
            handOverDropped(s, in.frame);
        }
        return;
    }

    /* Record decoded surface metadata on currSlot */
    s->slotFrameId[currSlot]   = in.frame;
    s->slotWidth[currSlot]     = width;
    s->slotHeight[currSlot]    = height;
    s->slotPitchY[currSlot]    = pitchY;
    s->slotPitchUv[currSlot]   = pitchUv;
    s->slotGobLog2[currSlot]   = gobLog2;
    s->slotBitDepth[currSlot]  = bitDepth;
    s->slotLumaBytes[currSlot] = lumaBytes;
    s->slotEmitted[currSlot]   = false;

    if (s->decodeOrder || in.sync) {
        emitDecodedSlot(s, currSlot, in.frame);
        s->slotEmitted[currSlot] = true;
    } else if (!isHevcCodec(s->codec)) {
        for (uint32_t d = 0u; d < s->h264Out.display_count; ++d) {
            const uint32_t slot = s->h264Out.display_frames[d].dpb_slot;
            if (slot < NVDEC_MAX_DPB_SURFACES && !s->slotEmitted[slot] &&
                s->pool.dpb_surfaces[slot].virt != nullptr) {
                emitDecodedSlot(s, slot, s->slotFrameId[slot]);
                s->slotEmitted[slot] = true;
            }
        }
    } else {
        for (uint32_t d = 0u; d < s->hevcOut.display_count; ++d) {
            const uint32_t slot = s->hevcOut.display_frames[d].dpb_slot;
            if (slot < NVDEC_MAX_DPB_SURFACES && !s->slotEmitted[slot] &&
                s->pool.dpb_surfaces[slot].virt != nullptr) {
                emitDecodedSlot(s, slot, s->slotFrameId[slot]);
                s->slotEmitted[slot] = true;
            }
        }
    }
}

void flushPocReorderQueue(Session *s) {
    if (!isHevcCodec(s->codec)) {
        struct NvdecH264DisplayFrame flushed[NVDEC_H264_DPB_SLOTS];
        uint32_t count = 0u;
        if (nvdec_h264_core_flush(&s->h264, flushed, NVDEC_H264_DPB_SLOTS, &count) == 0) {
            for (uint32_t i = 0u; i < count; ++i) {
                const uint32_t slot = flushed[i].dpb_slot;
                if (slot < NVDEC_MAX_DPB_SURFACES && !s->slotEmitted[slot] &&
                    s->pool.dpb_surfaces[slot].virt != nullptr) {
                    emitDecodedSlot(s, slot, s->slotFrameId[slot]);
                    s->slotEmitted[slot] = true;
                }
            }
        }
    } else {
        struct NvdecHevcDisplayFrame flushed[NVDEC_HEVC_DPB_SLOTS];
        uint32_t count = 0u;
        if (nvdec_hevc_core_flush(&s->hevc, flushed, NVDEC_HEVC_DPB_SLOTS, &count) == 0) {
            for (uint32_t i = 0u; i < count; ++i) {
                const uint32_t slot = flushed[i].dpb_slot;
                if (slot < NVDEC_MAX_DPB_SURFACES && !s->slotEmitted[slot] &&
                    s->pool.dpb_surfaces[slot].virt != nullptr) {
                    emitDecodedSlot(s, slot, s->slotFrameId[slot]);
                    s->slotEmitted[slot] = true;
                }
            }
        }
    }
}

/* ---- Session Worker Thread ---- */
void sessionWorkerLoop(Session *s) {
    for (;;) {
        Session::Input nextIn = {};
        bool haveInput = false;
        bool doFinish  = false;
        bool doEvict   = false;
        uint64_t finishReq = 0ULL;

        vtLock(s->lock);
        while (!s->stopping) {
            if (s->inputTail != s->inputHead) {
                nextIn = s->inputs[s->inputTail++ % MaxInputs];
                haveInput = true;
                break;
            }
            if (s->finishWanted) {
                doFinish = true;
                finishReq = s->finishRequest;
                s->finishWanted = false;
                break;
            }
            if (s->evictPoolWanted) {
                doEvict = true;
                s->evictPoolWanted = false;
                break;
            }
            const uint64_t dl = vtNowNs() + IdlePollNs;
            (void)vtSleepDeadlineNs(s->lock, &s->inputs, dl);
        }
        const bool stopping = s->stopping;
        vtUnlock(s->lock);

        if (stopping) {
            break;
        }
        if (haveInput) {
            decodeAndEmitInput(s, nextIn);
            vtFree(nextIn.bytes, nextIn.capacity);
            continue;
        }
        if (doFinish) {
            flushPocReorderQueue(s);
            dropAllOutstanding(s);
            vtLock(s->lock);
            s->pendingFrames = 0u;
            s->finished = true;
            vtUnlock(s->lock);

            Header h = {};
            h.type = MsgDfin;
            h.flags = FlagRequest;
            memcpy(h.uuid, s->uuid, 16u);
            h.request = finishReq;
            replyStatus(s->client, h, VtOk);
            continue;
        }
        if (doEvict) {
            flushPocReorderQueue(s);
            dropAllOutstanding(s);
            poolReleaseAll(s);
            s->poolEvicted = true;
            continue;
        }
    }

    vtLock(s->lock);
    s->workerRunning = false;
    vtWakeAll(s->lock, &s->workerRunning);
    vtUnlock(s->lock);
}

#if defined(KERNEL) && defined(__APPLE__)
void workerEntry(void *arg, wait_result_t) {
    sessionWorkerLoop(static_cast<Session *>(arg));
    thread_terminate(current_thread());
}
#else
void *workerEntryPosix(void *arg) {
    sessionWorkerLoop(static_cast<Session *>(arg));
    return nullptr;
}
#endif

bool startWorkerThread(Session *s) {
    s->stopping = false;
    s->workerRunning = true;
#if defined(KERNEL) && defined(__APPLE__)
    if (kernel_thread_start(workerEntry, s, &s->worker) != KERN_SUCCESS) {
        s->workerRunning = false;
        return false;
    }
    thread_deallocate(s->worker);
    return true;
#else
    if (pthread_create(&s->worker, nullptr, workerEntryPosix, s) != 0) {
        s->workerRunning = false;
        return false;
    }
    pthread_detach(s->worker);
    return true;
#endif
}

/* ---- Session Teardown & Lifecycle ---- */
void teardownSession(Session *s) {
    if (!s) return;
    if (s->lock && s->workerRunning) {
        vtLock(s->lock);
        s->stopping = true;
        vtWakeAll(s->lock, &s->inputs);
        vtWakeAll(s->lock, &s->replied);
        while (s->workerRunning) {
            vtSleep(s->lock, &s->workerRunning);
        }
        s->stopping = false;
        vtUnlock(s->lock);
    }

    if (s->lock) {
        vtLock(s->lock);
        while (s->inputTail != s->inputHead) {
            const Session::Input &in = s->inputs[s->inputTail++ % MaxInputs];
            vtFree(in.bytes, in.capacity);
        }
        s->pendingFrames    = 0u;
        s->outstandingCount = 0u;
        s->sentDemtCount    = 0u;
        s->finishWanted     = false;
        s->finished         = false;
        s->evictPoolWanted  = false;
        s->poolEvicted      = false;
        vtUnlock(s->lock);
    }

    unregisterGlobalSession(s);
    poolReleaseAll(s);
    if (s->packedBs) {
        vtFree(s->packedBs, s->packedBsCap);
        s->packedBs = nullptr;
        s->packedBsCap = 0u;
    }
    releaseAllKnownSurfaces(s);
    s->started = false;
}

Session *findSession(Client *c, const uint8_t uuid[16]) {
    for (Session *s = c->sessions; s; s = s->next) {
        if (memcmp(s->uuid, uuid, 16u) == 0) {
            return s;
        }
    }
    return nullptr;
}

/* ---- vtpv Request Handlers ---- */
void handleDecoderList(Client *c, const Header &h) {
    auto *p = static_cast<Plist *>(vtZeroAlloc(sizeof(Plist)));
    auto *buffer = static_cast<uint8_t *>(vtZeroAlloc(4096u));
    if (p && buffer) {
        int entries[2] = {};
        uint32_t count = 0u;
        if (backendIsReady()) {
            /* H.264 ('avc1') */
            {
                const int avcType = p->string("avc1");
                const int keys[5] = {
                    p->string("VTCodecType"),
                    p->string("CMClassImplementationName"),
                    p->string("IsPreferredInternalPlugin"),
                    p->string("VTRating"),
                    p->string("CMClassImplementationID"),
                };
                const int values[5] = {
                    p->array(&avcType, 1u),
                    p->string("UniXNU Video Decoder - AVC (Tegra234 NVDEC)"),
                    p->boolean(false),
                    p->integer(400),
                    p->string("com.unixnu.videodecoder.orin.avc"),
                };
                entries[count++] = p->dict(keys, values, 5u);
            }
            /* HEVC ('hvc1' & 'hev1', 8-bit Main & 10-bit Main10) */
            if (hevcOffered()) {
                const int hevcTypes[2] = { p->string("hvc1"), p->string("hev1") };
                const int keys[5] = {
                    p->string("VTCodecType"),
                    p->string("CMClassImplementationName"),
                    p->string("IsPreferredInternalPlugin"),
                    p->string("VTRating"),
                    p->string("CMClassImplementationID"),
                };
                const int values[5] = {
                    p->array(hevcTypes, 2u),
                    p->string("UniXNU Video Decoder - HEVC (Tegra234 NVDEC)"),
                    p->boolean(false),
                    p->integer(400),
                    p->string("com.unixnu.videodecoder.orin.hevc"),
                };
                entries[count++] = p->dict(keys, values, 5u);
            }
        }
        const int list = p->array(entries, count);
        Writer w(buffer, 4096u);
        w.header(h.type, FlagReply, h.uuid, h.request);
        w.plist(cc(",dec"), *p, list);
        w.u32(cc(",ver"), ProtocolVersion);
        (void)sendToGuest(c, w, buffer);
    }
    vtFree(buffer, 4096u);
    vtFree(p, sizeof(Plist));
}

void handleEncoderList(Client *c, const Header &h) {
    auto *p = static_cast<Plist *>(vtZeroAlloc(sizeof(Plist)));
    auto *buffer = static_cast<uint8_t *>(vtZeroAlloc(512u));
    if (p && buffer) {
        const int empty = p->array(nullptr, 0u);
        Writer w(buffer, 512u);
        w.header(h.type, FlagReply, h.uuid, h.request);
        w.plist(cc(",enc"), *p, empty);
        w.u32(cc(",ver"), ProtocolVersion);
        (void)sendToGuest(c, w, buffer);
    }
    vtFree(buffer, 512u);
    vtFree(p, sizeof(Plist));
}

void handleCreateDecoder(Client *c, const Header &h, const uint8_t *m, uint32_t n) {
    int32_t codec = 0;
    (void)paramS32(m, n, cc(",cod"), codec);
    const uint32_t ucodec = uint32_t(codec);
    if (ucodec != CodecAvc1 && ucodec != CodecHvc1 && ucodec != CodecHev1) {
        replyStatus(c, h, VtErrCouldNotFindVideoDecoder);
        return;
    }
    if (isHevcCodec(ucodec) && !hevcOffered()) {
        replyStatus(c, h, VtErrCouldNotFindVideoDecoder);
        return;
    }

    Session *s = findSession(c, h.uuid);
    if (!s) {
        s = static_cast<Session *>(vtZeroAlloc(sizeof(Session)));
        if (!s || !(s->lock = vtLockAlloc()) || !(s->surfaceLock = vtLockAlloc())) {
            if (s) {
                vtLockFree(s->lock);
                vtLockFree(s->surfaceLock);
                vtFree(s, sizeof(Session));
            }
            replyStatus(c, h, VtErrAllocationFailed);
            return;
        }
        s->client = c;
        memcpy(s->uuid, h.uuid, 16u);
        s->nextHostRequest = 100ULL;
        vtLock(c->listLock);
        s->next = c->sessions;
        c->sessions = s;
        vtUnlock(c->listLock);
        __atomic_fetch_add(&vt_host_sessions, 1u, __ATOMIC_RELAXED);
    }
    s->codec = ucodec;

    auto *p = static_cast<Plist *>(vtZeroAlloc(sizeof(Plist)));
    if (!p) {
        replyStatus(c, h, VtErrAllocationFailed);
        return;
    }
    uint8_t buffer[256];
    const int keys[1]   = { p->string("VTHostBuildVersion") };
    const int values[1] = { p->string("UniXNU Tegra234 NVDEC") };
    const int info      = p->dict(keys, values, 1u);
    Writer w(buffer, sizeof(buffer));
    w.header(h.type, FlagReply, h.uuid, h.request);
    w.s32(cc(",err"), VtOk);
    w.u32(cc(",ver"), ProtocolVersion);
    w.plist(cc(",hin"), *p, info);
    (void)sendToGuest(c, w, buffer);
    vtFree(p, sizeof(Plist));
}

void handleSupportedProperties(Client *c, const Header &h) {
    auto *p = static_cast<Plist *>(vtZeroAlloc(sizeof(Plist)));
    if (!p) {
        replyStatus(c, h, VtErrAllocationFailed);
        return;
    }
    uint8_t buffer[384];
    const int typeKeys[2]   = { p->string("PropertyType"), p->string("ReadWriteStatus") };
    const int typeValues[2] = { p->string("Boolean"), p->string("ReadOnly") };
    const int names[1]      = { p->string("UsingHardwareAcceleratedVideoDecoder") };
    const int values[1]     = { p->dict(typeKeys, typeValues, 2u) };
    const int supported     = p->dict(names, values, 1u);
    Writer w(buffer, sizeof(buffer));
    w.header(h.type, FlagReply, h.uuid, h.request);
    w.s32(cc(",err"), VtOk);
    w.plist(cc(",sup"), *p, supported);
    (void)sendToGuest(c, w, buffer);
    vtFree(p, sizeof(Plist));
}

void handleCopyProperty(Client *c, const Header &h, const uint8_t *m, uint32_t n) {
    Param key;
    char name[96] = "";
    if (param(m, n, cc(",key"), key)) {
        (void)plistString(key.value, key.size, name, sizeof(name));
    }
    if (strcmp(name, "UsingHardwareAcceleratedVideoDecoder") != 0) {
        replyStatus(c, h, VtErrPropertyNotSupported);
        return;
    }
    auto *p = static_cast<Plist *>(vtZeroAlloc(sizeof(Plist)));
    if (!p) {
        replyStatus(c, h, VtErrAllocationFailed);
        return;
    }
    uint8_t buffer[192];
    const int yes = p->boolean(true);
    Writer w(buffer, sizeof(buffer));
    w.header(h.type, FlagReply, h.uuid, h.request);
    w.s32(cc(",err"), VtOk);
    w.plist(cc(",val"), *p, yes);
    (void)sendToGuest(c, w, buffer);
    vtFree(p, sizeof(Plist));
}

int32_t handleStartSession(Session *s, const uint8_t *m, uint32_t n) {
    if (!s) return VtErrInvalidSession;
    if (!backendIsReady()) return VtErrCouldNotFindVideoDecoder;

    Param fds;
    ImageDescription d;
    if (!param(m, n, cc(",fds"), fds) || !imageDescription(fds.value, fds.size, d)) {
        return VtErrParameter;
    }
    if (d.codec != CodecAvc1 && d.codec != CodecHvc1 && d.codec != CodecHev1) {
        return VtErrCouldNotFindVideoDecoder;
    }
    if (isHevcCodec(d.codec) && !hevcOffered()) {
        return VtErrCouldNotFindVideoDecoder;
    }
    if (d.width < 16u || d.height < 16u || d.width > 8192u || d.height > 8192u) {
        return VtErrUnsupportedDataFormat;
    }

    teardownSession(s);
    backendGetCaps(&s->caps);
    s->codec          = d.codec;
    s->width          = d.width;
    s->height         = d.height;
    s->tenBit         = false;
    s->temporalLayers = 0u;
    s->p010ShiftLeft  = 0u;
    uint32_t shiftArg = 0u;
    if (vtParseBootArg("vt-p010-shift", &shiftArg, sizeof(shiftArg)) && shiftArg <= 6u) {
        s->p010ShiftLeft = shiftArg;
    }
    uint32_t orderArg = 1u;
    vtParseBootArg("vt-order", &orderArg, sizeof(orderArg));
    s->decodeOrder = (orderArg != 0u);

    nvdec_h264_core_init(&s->h264);
    nvdec_hevc_core_init(&s->hevc);
    for (uint32_t i = 0u; i < NVDEC_MAX_DPB_SURFACES; ++i) {
        s->slotEmitted[i] = true;
    }

    Atom ext;
    if (d.codec == CodecAvc1) {
        if (!find(d.extensions, d.extensionsSize, cc("avcC"), ext) || ext.size < 7u) {
            return VtErrBadData;
        }
        const uint8_t profile = ext.body[1];
        if (profile != 66u && profile != 77u && profile != 88u && profile != 100u) {
            return VtErrUnsupportedDataFormat;
        }
        const int rc = nvdec_h264_core_parse_avcc(&s->h264, ext.body, ext.size);
        if (rc != 0) {
            if (rc != -7) {
                return VtErrBadData;
            }
            s->h264.nal_length_size = uint32_t(ext.body[4] & 0x03u) + 1u;
        }
        for (uint32_t i = 0u; i < NVDEC_H264_MAX_SPS; ++i) {
            if (!s->h264.sps[i].valid) continue;
            if (s->h264.sps[i].chroma_format_idc != 1u ||
                s->h264.sps[i].bit_depth_luma_minus8 != 0u ||
                s->h264.sps[i].bit_depth_chroma_minus8 != 0u ||
                s->h264.sps[i].frame_mbs_only_flag == 0u) {
                return VtErrUnsupportedDataFormat;
            }
            if (s->h264.sps[i].width > 0u && s->h264.sps[i].height > 0u) {
                s->width  = s->h264.sps[i].width;
                s->height = s->h264.sps[i].height;
            }
            break;
        }
        s->nalLength = s->h264.nal_length_size ? s->h264.nal_length_size : 4u;
    } else {
        if (!find(d.extensions, d.extensionsSize, cc("hvcC"), ext) || ext.size < 23u) {
            return VtErrBadData;
        }
        const uint8_t chroma      = ext.body[16] & 0x03u;
        const uint8_t lumaDepth   = uint8_t((ext.body[17] & 0x07u) + 8u);
        const uint8_t chromaDepth = uint8_t((ext.body[18] & 0x07u) + 8u);
        if (chroma != 1u || (lumaDepth != 8u && lumaDepth != 10u) || lumaDepth != chromaDepth) {
            return VtErrUnsupportedDataFormat;
        }
        s->tenBit         = (lumaDepth == 10u);
        s->temporalLayers = (ext.body[21] >> 3) & 0x07u;
        const int rc = nvdec_hevc_core_parse_hvcc(&s->hevc, ext.body, ext.size);
        if (rc != 0) {
            /* 'hev1' streams may omit out-of-band SPS/PPS in hvcC (rc == -7) and carry them in-band */
            if (!(d.codec == CodecHev1 && rc == -7)) {
                return VtErrBadData;
            }
            s->hevc.nal_length_size = uint32_t(ext.body[21] & 0x03u) + 1u;
        }
        for (uint32_t i = 0u; i < NVDEC_HEVC_MAX_SPS; ++i) {
            if (!s->hevc.sps[i].valid) continue;
            if (s->hevc.sps[i].chroma_format_idc != 1u ||
                s->hevc.sps[i].bit_depth_luma_minus8 > 2u ||
                s->hevc.sps[i].bit_depth_chroma_minus8 > 2u) {
                return VtErrUnsupportedDataFormat;
            }
            s->tenBit = (s->hevc.sps[i].bit_depth_luma_minus8 > 0u);
            if (s->hevc.sps[i].display_width > 0u && s->hevc.sps[i].display_height > 0u) {
                s->width  = s->hevc.sps[i].display_width;
                s->height = s->hevc.sps[i].display_height;
            }
            break;
        }
        s->nalLength = s->hevc.nal_length_size ? s->hevc.nal_length_size : 4u;
    }

    reclaimIdleSessionPools(s, false);
    s->lastInputNs = vtNowNs();
    registerGlobalSession(s);
    if (!startWorkerThread(s)) {
        unregisterGlobalSession(s);
        return VtErrAllocationFailed;
    }

    s->started = true;
    sendPixelBufferAttributes(s);
    VT_LOG("OrinVtHost: started %c%c%c%c %ux%u %u-bit nalLen=%u order=%s\n",
           char(s->codec >> 24), char(s->codec >> 16), char(s->codec >> 8), char(s->codec),
           s->width, s->height, s->tenBit ? 10u : 8u, s->nalLength,
           s->decodeOrder ? "decode" : "display");
    return VtOk;
}

bool sampleIsSyncIdr(const Session *s, const uint8_t *p, uint32_t size) {
    if (!p || size == 0u) return false;
    const uint8_t *end = p + size;
    const uint32_t nls = s->nalLength;
    if (nls == 0u || nls > 4u) return false;
    while (size_t(end - p) > nls) {
        uint32_t len = 0u;
        for (uint32_t i = 0u; i < nls; ++i) {
            len = (len << 8) | uint32_t(p[i]);
        }
        p += nls;
        if (len == 0u || len > size_t(end - p)) {
            return false;
        }
        if (isHevcCodec(s->codec)) {
            const uint32_t nt = (p[0] >> 1) & 0x3fu;
            if (nt < 32u) return nt >= 16u && nt <= 23u;
        } else {
            const uint32_t nt = p[0] & 0x1fu;
            if (nt >= 1u && nt <= 5u) return nt == 5u;
        }
        p += len;
    }
    return false;
}

constexpr int32_t kFrameReplyDeferred = 1;

int32_t handleDecodeFrame(Session *s, const Header &h, const uint8_t *m, uint32_t n, bool sync) {
    if (!s || !s->started || !s->workerRunning) {
        return VtErrInvalidSession;
    }
    int64_t frame = 0;
    if (!paramS64(m, n, cc(",frm"), frame)) {
        return VtErrParameter;
    }
    Param sbf;
    Atom sbuf, sdat;
    if (!param(m, n, cc(",sbf"), sbf) ||
        !find(sbf.value, sbf.size, cc("sbuf"), sbuf) ||
        !find(sbuf.body, sbuf.size, cc("sdat"), sdat) ||
        sdat.size == 0u || sdat.size > MaxSendBytes) {
        return VtErrParameter;
    }

    auto *copy = static_cast<uint8_t *>(vtZeroAlloc(sdat.size));
    if (!copy) {
        return VtErrAllocationFailed;
    }
    memcpy(copy, sdat.body, sdat.size);
    const int64_t ptsUs = presentationUs(sbuf);
    const bool isIdr = sampleIsSyncIdr(s, copy, sdat.size);

    vtLock(s->lock);
    if (s->inputHead - s->inputTail >= MaxInputs || s->outstandingCount >= MaxInputs) {
        vtUnlock(s->lock);
        vtFree(copy, sdat.size);
        recordError(6u, 0);
        return VtErrMalfunction;
    }

    const bool deferSync = sync && s->decodeOrder && (s->syncReplyCount < MaxSyncReplies);
    if (deferSync) {
        s->syncReplies[s->syncReplyCount++] = { frame, h.request, 0ULL, false };
    }

    __atomic_store_n(&s->lastInputNs, vtNowNs(), __ATOMIC_RELAXED);
    s->finished = false;
    s->inputs[s->inputHead++ % MaxInputs] = {
        frame, copy, sdat.size, sdat.size, ptsUs, sync, isIdr
    };
    ++s->pendingFrames;
    ++s->statIn;
    s->outstanding[s->outstandingCount++] = frame;

    bool holdAsync = false;
    if (!deferSync && !sync && s->decodeOrder &&
        asyncOutLocked(s) > AsyncInFlight && s->syncReplyCount < MaxSyncReplies) {
        s->syncReplies[s->syncReplyCount++] = { frame, h.request, 0ULL, true };
        holdAsync = true;
    }
    vtWakeAll(s->lock, &s->inputs);
    vtUnlock(s->lock);

    __atomic_fetch_add(&vt_host_frames_in, 1u, __ATOMIC_RELAXED);
    if (holdAsync) {
        releaseAsyncReplies(s);
        return kFrameReplyDeferred;
    }
    return deferSync ? kFrameReplyDeferred : VtOk;
}

} // namespace

#if defined(ORIN_VT_HOST_TEST)
extern "C" void orin_vt_host_test_set_backend(const OrinVtHostTestBackend *backend) {
    if (backend) {
        gTestBackend = *backend;
    } else {
        gTestBackend = {};
    }
}
#endif

extern "C" {

bool orin_vt_host_available(void) {
    return backendIsReady();
}

void *orin_vt_host_client_open(void *transport,
                               bool (*send)(void *, const uint8_t *, uint32_t),
                               task_t task,
                               int pid) {
    ensureGlobalLock();
    auto *c = static_cast<Client *>(vtZeroAlloc(sizeof(Client)));
    if (!c) return nullptr;
    c->transport = transport;
    c->send      = send;
    c->task      = task;
    c->pid       = pid;
    c->lock      = vtLockAlloc();
    c->listLock  = vtLockAlloc();
    c->sessions  = nullptr;
    if (!c->lock || !c->listLock) {
        vtLockFree(c->lock);
        vtLockFree(c->listLock);
        vtFree(c, sizeof(Client));
        return nullptr;
    }
    return c;
}

void orin_vt_host_client_close(void *host) {
    auto *c = static_cast<Client *>(host);
    if (!c) return;
    for (;;) {
        vtLock(c->listLock);
        Session *s = c->sessions;
        if (s) c->sessions = s->next;
        vtUnlock(c->listLock);
        if (!s) break;
        teardownSession(s);
        answerAllDeferredFrames(s, VtErrInvalidSession);
        vtLockFree(s->lock);
        vtLockFree(s->surfaceLock);
        vtFree(s, sizeof(Session));
    }
    vtLockFree(c->lock);
    vtLockFree(c->listLock);
    vtFree(c, sizeof(Client));
}

int orin_vt_host_message(void *host,
                         const uint8_t *m,
                         uint32_t n,
                         const uint32_t *surfaces,
                         unsigned surfaceCount) {
    auto *c = static_cast<Client *>(host);
    Header h;
    if (!c || !header(m, n, h)) {
        return -1;
    }

    /* Guest replies to our Dbuf / Demt host requests arrive outside c->lock */
    if ((h.flags & FlagGuestReply) != 0u) {
        vtLock(c->listLock);
        Session *s = findSession(c, h.uuid);
        if (!s) {
            vtUnlock(c->listLock);
            return 0;
        }
        int32_t error = 0;
        (void)paramS32(m, n, cc(",err"), error);

        uint8_t pbUuid[16] = {};
        const bool hasUuid = (h.type == MsgDbuf && error == 0 && paramUuid(m, n, cc(",uui"), pbUuid));
        SurfaceView view = {};
        bool gotSurface = false;

        const uint32_t cap = __atomic_load_n(&vt_host_stage_cap, __ATOMIC_ACQUIRE);
        if (hasUuid && surfaceCount > 0u && surfaces && surfaces[0] != 0u && cap >= 5u) {
            vtLock(s->surfaceLock);
            gotSurface = findKnownSurfaceLocked(s, surfaces[0], view);
            if (!gotSurface) {
#if defined(KERNEL) && defined(__APPLE__)
                if (!s->surfaces) {
                    s->surfaces = openSurfaceClient(c->task);
                }
                IOReturn lookupErr = kIOReturnSuccess;
                gotSurface = s->surfaces && lookupSurface(s->surfaces, surfaces[0], view, nullptr, &lookupErr);
                if (!gotSurface && s->surfaces && lookupErr == kIOReturnNotPermitted) {
                    if (!s->holder) {
                        s->holder = processSurfaceClient(c->pid);
                    }
                    gotSurface = s->holder && lookupSurface(s->surfaces, surfaces[0], view, s->holder);
                }
#else
                OrinVtHostTestSurface ts = {};
                if (gTestBackend.lookup_surface &&
                    gTestBackend.lookup_surface(gTestBackend.ctx, surfaces[0], &ts)) {
                    view.base   = uint64_t(uintptr_t(ts.base));
                    view.size   = ts.size;
                    view.id     = ts.id;
                    view.format = ts.format;
                    view.planes = ts.planes;
                    for (uint32_t p = 0u; p < 2u; ++p) {
                        view.plane[p] = {
                            ts.plane[p].width,
                            ts.plane[p].height,
                            ts.plane[p].offset,
                            ts.plane[p].bytesPerRow,
                        };
                    }
                    gotSurface = (view.id == surfaces[0] && view.base != 0ULL && view.planes == 2u);
                }
#endif
                if (gotSurface) {
                    rememberSurfaceLocked(s, surfaces[0], view);
                }
            }
            vtUnlock(s->surfaceLock);
            if (!gotSurface) {
                recordError(42u, int32_t(surfaces[0]));
            }
        }

        bool matched = false;
        vtLock(s->lock);
        if (s->awaitedRequest == h.request) {
            s->replyError      = error;
            s->replyHasUuid    = hasUuid;
            s->replyHasSurface = gotSurface;
            if (hasUuid)    memcpy(s->replyUuid, pbUuid, 16u);
            if (gotSurface) s->replySurface = view;
            s->replied = true;
            matched    = true;
            vtWakeAll(s->lock, &s->replied);
        }
        vtUnlock(s->lock);

        if (!matched && hasUuid) {
            forgetGuestSurfaceUuid(s, pbUuid);
        }
        if (h.type == MsgDemt) {
            answerSyncFrame(s, 0, 0, h.request);
            forgetDemt(s, h.request);
            releaseAsyncReplies(s);
        }
        vtUnlock(c->listLock);
        return 0;
    }

    vtLock(c->lock);
    Session *s = findSession(c, h.uuid);
    switch (h.type) {
    case MsgDecs:
        handleDecoderList(c, h);
        break;
    case MsgEncs:
        handleEncoderList(c, h);
        break;
    case MsgAddDec:
        handleCreateDecoder(c, h, m, n);
        break;
    case MsgDset:
    case MsgDmul:
        replyStatus(c, h, VtOk);
        break;
    case MsgDsup:
        handleSupportedProperties(c, h);
        break;
    case MsgDcop:
        handleCopyProperty(c, h, m, n);
        break;
    case MsgDsta:
        replyStatus(c, h, handleStartSession(s, m, n));
        break;
    case MsgDfrm: {
        int32_t flags = 0;
        (void)paramS32(m, n, cc(",dfl"), flags);
        const bool sync = ((flags & 1) == 0);
        const int32_t rc = handleDecodeFrame(s, h, m, n, sync);
        if (rc != kFrameReplyDeferred) {
            sendDfrmReply(s, h.request, rc, !sync);
        }
        break;
    }
    case MsgDfin:
        if (s && s->workerRunning) {
            vtLock(s->lock);
            s->finishWanted      = true;
            s->finishRequest     = h.request;
            s->finishDeadlineNs  = vtNowNs() + FinishTimeoutNs;
            s->pendingAtDeadline = s->pendingFrames;
            vtWakeAll(s->lock, &s->inputs);
            vtUnlock(s->lock);
        } else {
            replyStatus(c, h, VtOk);
        }
        break;
    case MsgDinv:
        if (s) {
            teardownSession(s);
            answerAllDeferredFrames(s, VtErrInvalidSession);
        }
        replyStatus(c, h, VtOk);
        break;
    case MsgDelDec:
        if (s) {
            teardownSession(s);
            answerAllDeferredFrames(s, VtErrInvalidSession);
            vtLock(c->listLock);
            for (Session **at = &c->sessions; *at; at = &(*at)->next) {
                if (*at == s) {
                    *at = s->next;
                    break;
                }
            }
            vtUnlock(c->listLock);
            vtLockFree(s->lock);
            vtLockFree(s->surfaceLock);
            vtFree(s, sizeof(Session));
        }
        if ((h.flags & FlagRequest) != 0u) {
            replyStatus(c, h, VtOk);
        }
        break;
    case MsgAddEnc:
    case MsgEsta:
        replyStatus(c, h, VtErrCouldNotFindVideoDecoder);
        break;
    case MsgDelEnc:
        if ((h.flags & FlagRequest) != 0u) {
            replyStatus(c, h, VtOk);
        }
        break;
    default:
        __atomic_fetch_add(&vt_host_unknown, 1u, __ATOMIC_RELAXED);
        __atomic_store_n(&vt_host_last_unknown, h.type, __ATOMIC_RELAXED);
        if ((h.flags & FlagRequest) != 0u) {
            replyStatus(c, h, VtErrPropertyNotSupported);
        }
        break;
    }
    vtUnlock(c->lock);
    return 0;
}

} // extern "C"

#endif /* (KERNEL && __APPLE__) || ORIN_VT_HOST_TEST */
