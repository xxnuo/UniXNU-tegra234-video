// SPDX-License-Identifier: BSD-2-Clause-Patent
/*
 * OrinVtParavirt.cpp - AppleVideoToolboxParavirtualizationDriver + UserClient
 * kernel transport for Jetson AGX Orin (Tegra234 NVDEC NVC7B0) on macOS 27.3.
 *
 * Matches macOS 27.3 VideoToolboxParavirtualizationSupport.framework (IOServiceOpen type 0):
 *   selector 0: scalars {size} -> {capacity, send_va, queue_va}
 *   selector 1: structureIn 16B UUID (register session)
 *   selector 2: structureIn 16B UUID (deregister session)
 *   selector 3: scalars {length, surface_ids[0..5]} -> {status}
 *   selector 4: queue drained ack
 *   notification port type 0: IOSharedDataQueue notification port
 *
 * Gated on `orin-video=1` AND `vt-paravirt` (default 1 when `orin-video=1`,
 * disabled via `vt-paravirt=0`). Exports `kern.vt_paravirt` sysctl + IORegistry stats.
 */

#if defined(KERNEL) && defined(__APPLE__)

#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOService.h>
#include <IOKit/IOSharedDataQueue.h>
#include <IOKit/IOUserClient.h>
#include <libkern/c++/OSMetaClass.h>
#include <pexpert/pexpert.h>
#include <sys/errno.h>
#include <sys/sysctl.h>

#include "OrinVideoKextCommon.h"
#include "OrinVtWire.h"

extern "C" int proc_selfpid(void);

namespace {
constexpr uint32_t FirstSendBytes = 0x4000u;          /* 16 KiB initial request */
constexpr uint64_t MaxSendBytes   = 64ULL << 20;      /* 64 MiB compressed AU ceiling */
constexpr uint32_t QueueBytes     = 256u * 1024u;     /* 256 KiB host -> guest queue */
constexpr uint32_t MaxSurfaces    = 5u;
constexpr unsigned LogEntries     = 32u;
} // namespace

extern "C" {
struct vt_paravirt_record {
    uint32_t seq;
    uint32_t pid;
    uint32_t length;
    uint32_t surface_count;
    uint32_t type;
    uint32_t flags;
    uint64_t request;
    uint8_t  uuid[16];
    uint32_t surfaces[MaxSurfaces];
    uint32_t reserved;
    uint8_t  payload[64];
};

volatile uint32_t vt_paravirt_stage         = 0u;
volatile uint32_t vt_paravirt_opens         = 0u;
volatile uint32_t vt_paravirt_closes        = 0u;
volatile uint32_t vt_paravirt_messages      = 0u;
volatile uint32_t vt_paravirt_refused       = 0u;
volatile uint32_t vt_paravirt_uuids         = 0u;
volatile uint32_t vt_paravirt_sent          = 0u;
volatile uint32_t vt_paravirt_dropped       = 0u;
volatile uint32_t vt_paravirt_selectors[8]  = {};
volatile uint32_t vt_paravirt_notify_calls  = 0u;
volatile uint32_t vt_paravirt_notify_type   = 0u;
volatile uint32_t vt_paravirt_notify_result = 0u;
volatile uint32_t vt_paravirt_buffer_fail   = 0u;
struct vt_paravirt_record vt_paravirt_log[LogEntries] = {};

extern volatile uint32_t vt_host_sessions;
extern volatile uint32_t vt_host_frames_in;
extern volatile uint32_t vt_host_frames_out;
extern volatile uint32_t vt_host_frames_dropped;
extern volatile uint32_t vt_host_errors;
extern volatile uint32_t vt_host_stage_cap;
}

class AppleVideoToolboxParavirtualizationDriver : public IOService {
    OSDeclareDefaultStructors(AppleVideoToolboxParavirtualizationDriver)

public:
    bool start(IOService *provider) override {
        if (!IOService::start(provider)) {
            return false;
        }
        setProperty("IOUserClientClass", "AppleVideoToolboxParavirtualizationUserClient");
        setProperty("VTParavirtBackend", "Tegra234-NVDEC");
        setProperty("VTParavirtStage", 2u, 32);
        setProperty("VTParavirtVersion", orin_vtwire::ProtocolVersion, 32);
        registerService();
        return true;
    }

    void refreshTelemetry() {
        setProperty("VTParavirtOpens", __atomic_load_n(&vt_paravirt_opens, __ATOMIC_RELAXED), 32);
        setProperty("VTParavirtCloses", __atomic_load_n(&vt_paravirt_closes, __ATOMIC_RELAXED), 32);
        setProperty("VTParavirtMessages", __atomic_load_n(&vt_paravirt_messages, __ATOMIC_RELAXED), 32);
        setProperty("VTParavirtSent", __atomic_load_n(&vt_paravirt_sent, __ATOMIC_RELAXED), 32);
        setProperty("VTHostSessions", __atomic_load_n(&vt_host_sessions, __ATOMIC_RELAXED), 32);
        setProperty("VTHostFramesIn", __atomic_load_n(&vt_host_frames_in, __ATOMIC_RELAXED), 32);
        setProperty("VTHostFramesOut", __atomic_load_n(&vt_host_frames_out, __ATOMIC_RELAXED), 32);
        setProperty("VTHostFramesDropped", __atomic_load_n(&vt_host_frames_dropped, __ATOMIC_RELAXED), 32);
        setProperty("VTHostErrors", __atomic_load_n(&vt_host_errors, __ATOMIC_RELAXED), 32);
    }
};

OSDefineMetaClassAndStructors(AppleVideoToolboxParavirtualizationDriver, IOService)

static AppleVideoToolboxParavirtualizationDriver *gPublishedDriver = nullptr;

class AppleVideoToolboxParavirtualizationUserClient : public IOUserClient {
    OSDeclareDefaultStructors(AppleVideoToolboxParavirtualizationUserClient)
    typedef IOUserClient super;

private:
    task_t                    owner    = nullptr;
    IOLock                   *lock     = nullptr;
    IOLock                   *sendLock = nullptr;
    IOBufferMemoryDescriptor *send     = nullptr;
    IOMemoryMap              *sendMap  = nullptr;
    IOSharedDataQueue        *queue    = nullptr;
    IOMemoryMap              *queueMap = nullptr;
    uint64_t                  capacity = 0ULL;
    void                     *host     = nullptr;

    static bool sendToGuest(void *transport, const uint8_t *bytes, uint32_t size);
    IOReturn buffers(uint64_t size, uint64_t *out);
    IOReturn message(uint64_t length, const uint64_t *surfaces, unsigned count, uint64_t *status);

public:
    bool initWithTask(task_t owningTask, void *securityToken, UInt32 type, OSDictionary *properties) override;
    bool start(IOService *provider) override;
    IOReturn clientClose() override;
    void free() override;
    IOReturn externalMethod(uint32_t selector,
                            IOExternalMethodArguments *arguments,
                            IOExternalMethodDispatch *dispatch,
                            OSObject *target,
                            void *reference) override;
    IOReturn registerNotificationPort(mach_port_t port, UInt32 type, io_user_reference_t refCon) override;
};

OSDefineMetaClassAndStructors(AppleVideoToolboxParavirtualizationUserClient, IOUserClient)

bool AppleVideoToolboxParavirtualizationUserClient::initWithTask(task_t owningTask,
                                                                 void *securityToken,
                                                                 UInt32 type,
                                                                 OSDictionary *properties) {
    if (type != 0u || !super::initWithTask(owningTask, securityToken, type, properties)) {
        return false;
    }
    owner = owningTask;
    lock = IOLockAlloc();
    sendLock = IOLockAlloc();
    return lock != nullptr && sendLock != nullptr;
}

bool AppleVideoToolboxParavirtualizationUserClient::start(IOService *provider) {
    if (!super::start(provider)) {
        return false;
    }
    __atomic_fetch_add(&vt_paravirt_opens, 1u, __ATOMIC_RELAXED);
    host = orin_vt_host_client_open(this, sendToGuest, owner, proc_selfpid());
    if (gPublishedDriver) {
        gPublishedDriver->refreshTelemetry();
    }
    return host != nullptr;
}

IOReturn AppleVideoToolboxParavirtualizationUserClient::clientClose() {
    __atomic_fetch_add(&vt_paravirt_closes, 1u, __ATOMIC_RELAXED);
    void *closing = nullptr;
    if (lock) {
        IOLockLock(lock);
        closing = host;
        host = nullptr;
        IOLockUnlock(lock);
    } else {
        closing = host;
        host = nullptr;
    }
    if (closing) {
        orin_vt_host_client_close(closing);
    }
    if (gPublishedDriver) {
        gPublishedDriver->refreshTelemetry();
    }
    if (!isInactive()) {
        terminate();
    }
    return kIOReturnSuccess;
}

void AppleVideoToolboxParavirtualizationUserClient::free() {
    if (host) {
        void *closing = host;
        host = nullptr;
        orin_vt_host_client_close(closing);
    }
    OSSafeReleaseNULL(sendMap);
    OSSafeReleaseNULL(send);
    OSSafeReleaseNULL(queueMap);
    OSSafeReleaseNULL(queue);
    if (lock) {
        IOLockFree(lock);
        lock = nullptr;
    }
    if (sendLock) {
        IOLockFree(sendLock);
        sendLock = nullptr;
    }
    super::free();
}

IOReturn AppleVideoToolboxParavirtualizationUserClient::buffers(uint64_t size, uint64_t *out) {
    const uint64_t pageBytes = uint64_t(page_size ? page_size : 0x4000u);
    size = (size < FirstSendBytes) ? FirstSendBytes : ((size + pageBytes - 1ULL) & ~(pageBytes - 1ULL));
    if (size > MaxSendBytes) {
        __atomic_store_n(&vt_paravirt_buffer_fail, 5u, __ATOMIC_RELAXED);
        return kIOReturnNoMemory;
    }
    if (!queue) {
        queue = IOSharedDataQueue::withCapacity(QueueBytes);
        if (!queue) {
            __atomic_store_n(&vt_paravirt_buffer_fail, 1u, __ATOMIC_RELAXED);
            return kIOReturnNoMemory;
        }
        IOMemoryDescriptor *memory = queue->getMemoryDescriptor();
        queueMap = memory ? memory->createMappingInTask(owner, 0, kIOMapAnywhere) : nullptr;
        OSSafeReleaseNULL(memory);
        if (!queueMap) {
            __atomic_store_n(&vt_paravirt_buffer_fail, 2u, __ATOMIC_RELAXED);
            OSSafeReleaseNULL(queue);
            return kIOReturnNoMemory;
        }
    }
    if (!send || size > capacity) {
        IOBufferMemoryDescriptor *buffer = IOBufferMemoryDescriptor::inTaskWithOptions(
            kernel_task,
            IOOptionBits(kIODirectionInOut) | IOOptionBits(kIOMemoryKernelUserShared),
            static_cast<vm_size_t>(size),
            static_cast<vm_offset_t>(pageBytes));
        IOMemoryMap *map = buffer ? buffer->createMappingInTask(owner, 0, kIOMapAnywhere) : nullptr;
        if (!map) {
            __atomic_store_n(&vt_paravirt_buffer_fail, buffer ? 4u : 3u, __ATOMIC_RELAXED);
            OSSafeReleaseNULL(buffer);
            return kIOReturnNoMemory;
        }
        OSSafeReleaseNULL(sendMap);
        OSSafeReleaseNULL(send);
        send = buffer;
        sendMap = map;
        capacity = size;
    }
    out[0] = capacity;
    out[1] = sendMap->getAddress();
    out[2] = queueMap->getAddress();
    return kIOReturnSuccess;
}

IOReturn AppleVideoToolboxParavirtualizationUserClient::message(uint64_t length,
                                                                const uint64_t *surfaces,
                                                                unsigned count,
                                                                uint64_t *status) {
    if (!send || length < orin_vtwire::HeaderBytes || length > capacity) {
        __atomic_fetch_add(&vt_paravirt_refused, 1u, __ATOMIC_RELAXED);
        return kIOReturnBadArgument;
    }
    const auto *bytes = static_cast<const uint8_t *>(send->getBytesNoCopy());
    if (!bytes) {
        __atomic_fetch_add(&vt_paravirt_refused, 1u, __ATOMIC_RELAXED);
        return kIOReturnNoMemory;
    }

    const uint32_t seq = __atomic_fetch_add(&vt_paravirt_messages, 1u, __ATOMIC_RELAXED);
    vt_paravirt_record &r = vt_paravirt_log[seq % LogEntries];
    r.seq = seq;
    r.pid = uint32_t(proc_selfpid());
    r.length = uint32_t(length);
    r.type = orin_vtwire::be32(bytes + 8);
    r.flags = orin_vtwire::be32(bytes + 12);
    memcpy(r.uuid, bytes + 16, sizeof(r.uuid));
    r.request = orin_vtwire::be64(bytes + 32);
    r.surface_count = 0u;
    for (unsigned i = 0u; i < count && i < MaxSurfaces && surfaces[i] != 0ULL; ++i) {
        r.surfaces[r.surface_count++] = uint32_t(surfaces[i]);
    }
    bzero(r.payload, sizeof(r.payload));
    const uint64_t payRem = length - orin_vtwire::HeaderBytes;
    const size_t payCopy = (payRem < sizeof(r.payload)) ? size_t(payRem) : sizeof(r.payload);
    if (payCopy > 0u) {
        memcpy(r.payload, bytes + orin_vtwire::HeaderBytes, payCopy);
    }

    uint32_t ids[MaxSurfaces] = {};
    for (unsigned i = 0u; i < r.surface_count; ++i) {
        ids[i] = r.surfaces[i];
    }
    if (host) {
        (void)orin_vt_host_message(host, bytes, uint32_t(length), ids, r.surface_count);
    }
    *status = 0ULL;
    return kIOReturnSuccess;
}

bool AppleVideoToolboxParavirtualizationUserClient::sendToGuest(void *transport,
                                                                const uint8_t *bytes,
                                                                uint32_t size) {
    auto *self = static_cast<AppleVideoToolboxParavirtualizationUserClient *>(transport);
    if (!self || !self->sendLock || !bytes || size == 0u) {
        __atomic_fetch_add(&vt_paravirt_dropped, 1u, __ATOMIC_RELAXED);
        return false;
    }
    IOLockLock(self->sendLock);
    const bool sent = self->queue && self->queue->enqueue(const_cast<uint8_t *>(bytes), size);
    IOLockUnlock(self->sendLock);
    if (sent) {
        __atomic_fetch_add(&vt_paravirt_sent, 1u, __ATOMIC_RELAXED);
    } else {
        __atomic_fetch_add(&vt_paravirt_dropped, 1u, __ATOMIC_RELAXED);
    }
    return sent;
}

IOReturn AppleVideoToolboxParavirtualizationUserClient::externalMethod(uint32_t selector,
                                                                       IOExternalMethodArguments *a,
                                                                       IOExternalMethodDispatch *dispatch,
                                                                       OSObject *target,
                                                                       void *reference) {
    (void)dispatch;
    (void)target;
    (void)reference;
    if (!a || !lock) {
        return kIOReturnBadArgument;
    }
    if (selector < 8u) {
        __atomic_fetch_add(&vt_paravirt_selectors[selector], 1u, __ATOMIC_RELAXED);
    }
    IOReturn result = kIOReturnUnsupported;
    IOLockLock(lock);
    switch (selector) {
    case 0u:
        if (a->scalarInputCount != 1u || a->scalarOutputCount < 3u) {
            result = kIOReturnBadArgument;
            break;
        }
        result = buffers(a->scalarInput[0], a->scalarOutput);
        if (result == kIOReturnSuccess) {
            a->scalarOutputCount = 3u;
        }
        break;
    case 1u:
    case 2u:
        if (a->structureInputSize != 16u) {
            result = kIOReturnBadArgument;
            break;
        }
        if (selector == 1u) {
            __atomic_fetch_add(&vt_paravirt_uuids, 1u, __ATOMIC_RELAXED);
        }
        result = kIOReturnSuccess;
        break;
    case 3u:
        if (a->scalarInputCount < 1u || a->scalarInputCount > 1u + MaxSurfaces || a->scalarOutputCount < 1u) {
            result = kIOReturnBadArgument;
            break;
        }
        result = message(a->scalarInput[0], a->scalarInput + 1, a->scalarInputCount - 1u, a->scalarOutput);
        if (result == kIOReturnSuccess) {
            a->scalarOutputCount = 1u;
        }
        break;
    case 4u:
        result = kIOReturnSuccess;
        break;
    default:
        result = kIOReturnUnsupported;
        break;
    }
    IOLockUnlock(lock);
    return result;
}

IOReturn AppleVideoToolboxParavirtualizationUserClient::registerNotificationPort(mach_port_t port,
                                                                                 UInt32 type,
                                                                                 io_user_reference_t refCon) {
    (void)refCon;
    __atomic_fetch_add(&vt_paravirt_notify_calls, 1u, __ATOMIC_RELAXED);
    __atomic_store_n(&vt_paravirt_notify_type, type, __ATOMIC_RELAXED);
    if (type != 0u || !lock) {
        __atomic_store_n(&vt_paravirt_notify_result, uint32_t(kIOReturnBadArgument), __ATOMIC_RELAXED);
        return kIOReturnBadArgument;
    }
    IOLockLock(lock);
    IOReturn result = kIOReturnNotReady;
    if (!queue) {
        uint64_t out[3] = {};
        result = buffers(FirstSendBytes, out);
    }
    if (queue) {
        queue->setNotificationPort(port);
        result = kIOReturnSuccess;
    }
    IOLockUnlock(lock);
    __atomic_store_n(&vt_paravirt_notify_result, uint32_t(result), __ATOMIC_RELAXED);
    return result;
}

static IOLock *gPublishLock = nullptr;
static struct sysctl_oid gVtParavirtOid = {};
static struct sysctl_oid gVtStageCapOid = {};
static volatile int gVtAttached = 0;

static int publishDriver(void) {
    const uint32_t curStage = __atomic_load_n(&vt_paravirt_stage, __ATOMIC_ACQUIRE);
    if (curStage == 2u) {
        return 0;
    }
    if (curStage != 1u) {
        return -1;
    }
    if (!orin_vt_host_available()) {
        IOLog("OrinVtParavirt: OrinNvdec unavailable, keeping VideoToolbox software codecs\n");
        return -1;
    }
    IOService *resources = IOService::getResourceService();
    if (!resources) {
        resources = IOService::getPlatform();
    }
    auto *driver = OSTypeAlloc(AppleVideoToolboxParavirtualizationDriver);
    if (!driver || !resources || !driver->init() || !driver->attach(resources)) {
        OSSafeReleaseNULL(driver);
        return -1;
    }
    if (!driver->start(resources)) {
        driver->detach(resources);
        driver->release();
        return -1;
    }
    gPublishedDriver = driver;
    __atomic_store_n(&vt_paravirt_stage, 2u, __ATOMIC_RELEASE);
    IOLog("OrinVtParavirt: published AppleVideoToolboxParavirtualizationDriver (stage=2)\n");
    return 0;
}

static int vtParavirtSysctl(struct sysctl_oid *oidp, void *arg1, int arg2, struct sysctl_req *req) {
    (void)arg1;
    (void)arg2;
    if (gPublishedDriver) {
        gPublishedDriver->refreshTelemetry();
    }
    int value = int(__atomic_load_n(&vt_paravirt_stage, __ATOMIC_ACQUIRE));
    const int error = sysctl_handle_int(oidp, &value, 0, req);
    if (error != 0 || !req->newptr) {
        return error;
    }
    if (value != 1) {
        return EINVAL;
    }
    if (!gPublishLock) {
        return EIO;
    }
    IOLockLock(gPublishLock);
    const int rc = publishDriver();
    IOLockUnlock(gPublishLock);
    return (rc == 0) ? 0 : EIO;
}

static int vtStageCapSysctl(struct sysctl_oid *oidp, void *arg1, int arg2, struct sysctl_req *req) {
    (void)arg1;
    (void)arg2;
    int value = int(__atomic_load_n(&vt_host_stage_cap, __ATOMIC_ACQUIRE));
    const int error = sysctl_handle_int(oidp, &value, 0, req);
    if (error != 0 || !req->newptr) {
        return error;
    }
    if (value < 0 || value > 7) {
        return EINVAL;
    }
    __atomic_store_n(&vt_host_stage_cap, uint32_t(value), __ATOMIC_RELEASE);
    return 0;
}

extern "C" int orin_vt_paravirt_attach(void) {
    uint32_t orinVideo = 0u;
    if (!PE_parse_boot_argn("orin-video", &orinVideo, sizeof(orinVideo)) || orinVideo == 0u) {
        return 0;
    }
    if (!__sync_bool_compare_and_swap(&gVtAttached, 0, 1)) {
        return (__atomic_load_n(&vt_paravirt_stage, __ATOMIC_ACQUIRE) == 2u) ? 0 : -1;
    }
    gPublishLock = IOLockAlloc();
    if (!gPublishLock) {
        gVtAttached = 0;
        return -1;
    }
    __atomic_store_n(&vt_paravirt_stage, 1u, __ATOMIC_RELEASE);

    bzero(&gVtParavirtOid, sizeof(gVtParavirtOid));
    gVtParavirtOid.oid_parent  = &sysctl__kern_children;
    gVtParavirtOid.oid_number  = OID_AUTO;
    gVtParavirtOid.oid_kind    = int(CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_OID2);
    gVtParavirtOid.oid_name    = "vt_paravirt";
    gVtParavirtOid.oid_handler = vtParavirtSysctl;
    gVtParavirtOid.oid_fmt     = "I";
    gVtParavirtOid.oid_descr   = "Tegra234 VideoToolbox paravirtualization stage";
    gVtParavirtOid.oid_version = SYSCTL_OID_VERSION;
    sysctl_register_oid(&gVtParavirtOid);

    bzero(&gVtStageCapOid, sizeof(gVtStageCapOid));
    gVtStageCapOid.oid_parent  = &sysctl__kern_children;
    gVtStageCapOid.oid_number  = OID_AUTO;
    gVtStageCapOid.oid_kind    = int(CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_OID2);
    gVtStageCapOid.oid_name    = "vt_stage_cap";
    gVtStageCapOid.oid_handler = vtStageCapSysctl;
    gVtStageCapOid.oid_fmt     = "I";
    gVtStageCapOid.oid_descr   = "Tegra234 VideoToolbox host decode pipeline stage cap (1..7)";
    gVtStageCapOid.oid_version = SYSCTL_OID_VERSION;
    sysctl_register_oid(&gVtStageCapOid);

    /* Default enabled = 1 when orin-video=1; vt-paravirt=0 disables paravirt bridge */
    uint32_t vtEnabled = 1u;
    PE_parse_boot_argn("vt-paravirt", &vtEnabled, sizeof(vtEnabled));
    if (vtEnabled == 0u) {
        IOLog("OrinVtParavirt: disabled via vt-paravirt=0 (stage=1, sysctl kern.vt_paravirt ready)\n");
        return 0;
    }

    IOLockLock(gPublishLock);
    const int rc = publishDriver();
    IOLockUnlock(gPublishLock);
    return rc;
}

extern "C" int vt_paravirt_attach(void) {
    return orin_vt_paravirt_attach();
}

#endif /* KERNEL && __APPLE__ */
