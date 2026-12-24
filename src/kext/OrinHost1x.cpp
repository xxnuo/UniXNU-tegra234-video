/*
 * OrinHost1x - IOKit driver for Tegra234 host1x08 (0x13e00000)
 *
 * Brings up:
 *   1. BPMP clock enable/rate for host1x (clk 0x2e, 204 MHz nominal / 408 MHz max)
 *   2. SMMU-500 smmu0@0x08000000 stream 0x27 inspect/opt-in bypass
 *   3. Physically contiguous CDMA pushbuffer + real DMAPUT submission + syncpt polling
 *
 * Gated on boot-arg `orin-video=1` (default 0 = completely inert, zero regression).
 */

#if defined(KERNEL) && defined(__APPLE__)

#include <IOKit/IOService.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <pexpert/pexpert.h>

#include "OrinVideoABI.h"
#include "OrinVideoKextCommon.h"
#include "TegraHost1xHw.h"

class OrinHost1x;
extern "C" OrinHost1x *orinHost1xShared();

class OrinHost1x : public IOService {
    OSDeclareDefaultStructors(OrinHost1x)

private:
    static constexpr uint32_t kPushbufBytes = 16384u; /* 16 KiB ring */
    static constexpr uint32_t kDefaultCh    = 1u;

    orin_video::BpmpHandle fBpmp;
    IOMemoryMap *fCommonMap = nullptr;
    IOMemoryMap *fHvMap     = nullptr;
    IOMemoryMap *fVmMap     = nullptr;
    volatile uint32_t *fCommonRegs = nullptr;
    volatile uint32_t *fHvRegs     = nullptr;
    volatile uint32_t *fVmRegs     = nullptr;
    IOBufferMemoryDescriptor *fPbDesc = nullptr;
    IOMemoryMap *fPbNcMap = nullptr;
    struct TegraHost1xPushbuf fPb     = {};
    IOLock *fLock = nullptr;
    uint32_t fNextSyncpt = 16u;
    uint32_t fNextChannel = kDefaultCh;
    uint32_t fActiveCh    = kDefaultCh;
    uint32_t fExpectedFence = 0u;
    bool fSmmuReady = false;
    bool fCdmaStarted = false;
    bool fCdmaHealthy = false;
    bool fLateProbed = false;

    static OrinHost1x *sInstance;

    struct TegraMmioOps chOpsLocked(uint32_t chId) const {
        auto *base = reinterpret_cast<volatile uint8_t *>(fVmRegs) + (chId * 0x100u);
        return { const_cast<uint8_t *>(base), orin_video::mmioRead32, orin_video::mmioWrite32 };
    }

    struct TegraMmioOps vmOps() const {
        return { const_cast<uint32_t *>(fVmRegs), orin_video::mmioRead32, orin_video::mmioWrite32 };
    }

    static void dcacheCleanInvRange(const void *ptr, size_t bytes) {
        uintptr_t p = reinterpret_cast<uintptr_t>(ptr) & ~63ULL;
        uintptr_t end = (reinterpret_cast<uintptr_t>(ptr) + bytes + 63ULL) & ~63ULL;
        for (; p < end; p += 64ULL) {
            __asm__ volatile("dc civac, %0" :: "r"(p) : "memory");
        }
        __asm__ volatile("dsb sy" ::: "memory");
    }

    /*
     * Exact Tegra234 host1x08 virtualization table init from
     * nv-tegra/drivers/linux-nv-oot/drivers/gpu/host1x/dev.c:304-543,716-745.
     * Required on bare-metal UEFI handoff where Linux host1x has not run.
     */
    void setupVirtualizationTables() {
        if (!fHvRegs) {
            IOLog("OrinHost1x: HV regs unmapped; skipping VM table init\n");
            return;
        }
        struct SidEntry { uint32_t base, offset, limit; };
        static const SidEntry kT234SidTable[] = {
            { 0x1650u, 0x90u, 0x90u },   /* SE1 MMIO */
            { 0x1658u, 0x90u, 0x90u },   /* SE2 MMIO */
            { 0x1660u, 0x90u, 0x90u },   /* SE4 MMIO */
            { 0x1730u, 0x90u, 0x90u },   /* SE1 channel */
            { 0x1738u, 0x90u, 0x90u },   /* SE2 channel */
            { 0x1740u, 0x90u, 0x90u },   /* SE4 channel */
            { 0x17b8u, 0x30u, 0x30u },   /* VIC channel */
            { 0x1688u, 0x34u, 0x34u },   /* VIC MMIO */
            { 0x17c8u, 0x30u, 0x30u },   /* NVDEC channel */
            { 0x1698u, 0x30u, 0x34u },   /* NVDEC MMIO (allow THI_STREAMID0/1 for Direct-THI) */
            { 0x17c0u, 0x30u, 0x30u },   /* NVENC channel */
            { 0x1690u, 0x30u, 0x34u },   /* NVENC MMIO (allow THI_STREAMID0/1 for Direct-THI) */
            { 0x17d0u, 0x30u, 0x30u },   /* NVJPG channel */
            { 0x16a0u, 0x34u, 0x34u },   /* NVJPG MMIO */
            { 0x17a8u, 0x30u, 0x30u },   /* NVJPG1 channel */
            { 0x16b0u, 0x34u, 0x34u },   /* NVJPG1 MMIO */
            { 0x17e0u, 0x30u, 0x34u },   /* NVDLA0 channel */
            { 0x16d8u, 0x30u, 0x34u },   /* NVDLA0 MMIO */
            { 0x17e8u, 0x30u, 0x34u },   /* NVDLA1 channel */
            { 0x16e0u, 0x30u, 0x34u },   /* NVDLA1 MMIO */
            { 0x1768u, 0x30u, 0x30u },   /* OFA channel */
            { 0x16e8u, 0x34u, 0x34u },   /* OFA MMIO */
            { 0x16a8u, 0x30u, 0x34u },   /* TSEC MMIO */
            { 0x16b8u, 0x800u, 0x800u }, /* VI MMIO */
            { 0x16c0u, 0x30u, 0x34u },   /* VI_THI MMIO */
            { 0x1680u, 0x800u, 0x800u }, /* ISP MMIO */
            { 0x16c8u, 0x30u, 0x34u },   /* ISP_THI MMIO */
            { 0x16f0u, 0x800u, 0x800u }, /* VI2 MMIO */
            { 0x16f8u, 0x30u, 0x34u },   /* VI2_THI MMIO */
        };
        struct TegraMmioOps hv = { const_cast<uint32_t *>(fHvRegs),
                                   orin_video::mmioRead32, orin_video::mmioWrite32 };
        /* Log pre-init HW values to compare directly against Linux orin-hw-host1x-linux.txt */
        IOLog("OrinHost1x: HV pre 1604=0x%x 1608=0x%x 160c=0x%x 1724=0x%x 1700=0x%x 1710=0x%x\n",
              orin_video::mmioRead32(hv.ctx, 0x1604u),
              orin_video::mmioRead32(hv.ctx, 0x1608u),
              orin_video::mmioRead32(hv.ctx, 0x160cu),
              orin_video::mmioRead32(hv.ctx, 0x1724u),
              orin_video::mmioRead32(hv.ctx, 0x1700u),
              orin_video::mmioRead32(hv.ctx, 0x1710u));
        for (const auto &e : kT234SidTable) {
            orin_video::mmioWrite32(hv.ctx, e.base, e.offset);
            orin_video::mmioWrite32(hv.ctx, e.base + 4u, e.limit);
        }
        /* streamid_vm_table: base=0x1004, count=128 -> allow all VMs (0xff) */
        for (uint32_t i = 0u; i < 128u; i++) {
            orin_video::mmioWrite32(hv.ctx, 0x1004u + 4u * i, 0xffu);
        }
        /* classid_vm_table: base=0x1404, count=25 -> allow all VMs (0xff) */
        for (uint32_t i = 0u; i < 25u; i++) {
            orin_video::mmioWrite32(hv.ctx, 0x1404u + 4u * i, 0xffu);
        }
        /* mmio_vm_table: base=0x1504, count=25 -> VM1 originator (0x1) */
        for (uint32_t i = 0u; i < 25u; i++) {
            orin_video::mmioWrite32(hv.ctx, 0x1504u + 4u * i, 0x1u);
        }
        /* Enable syncpt channel protection (matches Linux host1x syncpt_hw.c:137, HV+0x1724 = 0x2) */
        orin_video::mmioWrite32(hv.ctx, 0x1724u, 0x2u);
        /* Allow kernel gather buffer on kDefaultCh and ch3 */
        uint32_t gbuf = orin_video::mmioRead32(hv.ctx, 0x1710u);
        orin_video::mmioWrite32(hv.ctx, 0x1710u, gbuf | (1u << kDefaultCh) | (1u << 3u));
        IOLog("OrinHost1x: HV tables init done sid_vm0=0x%x cls_vm0=0x%x mmio_vm0=0x%x nvdec_ch_sid=0x%x gbuf=0x%x mlock_en=0x%x prot_en=0x%x\n",
              orin_video::mmioRead32(hv.ctx, 0x1004u),
              orin_video::mmioRead32(hv.ctx, 0x1404u),
              orin_video::mmioRead32(hv.ctx, 0x1504u),
              orin_video::mmioRead32(hv.ctx, 0x17c8u),
              orin_video::mmioRead32(hv.ctx, 0x1710u),
              orin_video::mmioRead32(hv.ctx, 0x1700u),
              orin_video::mmioRead32(hv.ctx, 0x1724u));
    }

public:
    static OrinHost1x *shared() { return sInstance; }

    bool start(IOService *provider) override {
        uint32_t enabled = 0u;
        if (!PE_parse_boot_argn("orin-video", &enabled, sizeof(enabled)) || enabled == 0u) {
            return false;
        }
        if (!IOService::start(provider)) {
            return false;
        }
        fLock = IOLockAlloc();
        if (!fLock) {
            return false;
        }

        const uint32_t clks[] = { TEGRA234_CLK_HOST1X };
        int64_t actualHz = 0;
        if (!fBpmp.init() ||
            !orin_video::powerUpModule(fBpmp, "OrinHost1x", 0u, clks, 1u, 0u,
                                       204000000LL, &actualHz)) {
            IOLog("OrinHost1x: refusing MMIO (BPMP host1x clk not confirmed ON)\n");
            stop(provider);
            return false;
        }
        int actmonRc = tegra_bpmp_clk_enable(&fBpmp.ctx, 1u /* TEGRA234_CLK_ACTMON */);
        IOLog("OrinHost1x: actmon clk_enable rc=%d\n", actmonRc);

        fSmmuReady = orin_video::verifyOrBypassSmmu(TEGRA234_SMMU0_BASE,
                                                    TEGRA234_SID_HOST1X,
                                                    "OrinHost1x");

        fCommonMap = orin_video::mapPhysRange(TEGRA234_HOST1X_COMMON_BASE, TEGRA234_HOST1X_COMMON_SIZE);
        fHvMap     = orin_video::mapPhysRange(TEGRA234_HOST1X_HV_BASE, TEGRA234_HOST1X_HV_SIZE);
        fVmMap     = orin_video::mapPhysRange(TEGRA234_HOST1X_VM_BASE, TEGRA234_HOST1X_VM_SIZE);
        if (!fCommonMap || !fVmMap) {
            IOLog("OrinHost1x: failed to map host1x08 MMIO\n");
            stop(provider);
            return false;
        }
        fCommonRegs = reinterpret_cast<volatile uint32_t *>(fCommonMap->getVirtualAddress());
        fHvRegs     = fHvMap ? reinterpret_cast<volatile uint32_t *>(fHvMap->getVirtualAddress()) : nullptr;
        fVmRegs     = reinterpret_cast<volatile uint32_t *>(fVmMap->getVirtualAddress());

        setupVirtualizationTables();

        /* Grab a true <4 GiB 16K-aligned single page from the pageable vm_page pool
         * (same pool that gives WindowServer IOSurface pa0=0x80b3c000/0x8abd0000),
         * then wire it permanently with prepare(). */
        const IOOptionBits pbPageOpts =
            (IOOptionBits)kIODirectionInOut |
            (IOOptionBits)kIOMemoryPageable |
            (IOOptionBits)kIOMemoryMapperNone;
        const IOOptionBits pbFallbackOpts =
            (IOOptionBits)kIODirectionInOut |
            (IOOptionBits)kIOMemoryMapperNone |
            (IOOptionBits)kIOMemoryPhysicallyContiguous;
        uint32_t low4gAlloc = 0u;
        uint64_t minPa = ~0ULL;
        uint64_t maxPa = 0ULL;
        uint32_t tries = 0u;
        IOBufferMemoryDescriptor *tmpDescs[64] = {};
        uint32_t tmpCount = 0u;
        for (uint32_t t = 0u; t < 64u; t++) {
            IOBufferMemoryDescriptor *d = IOBufferMemoryDescriptor::inTaskWithOptions(
                kernel_task, pbPageOpts, kPushbufBytes, 0x4000u);
            if (!d) {
                break;
            }
            tries++;
            if (d->prepare(kIODirectionInOut) == kIOReturnSuccess) {
                IOByteCount sl = 0u;
                uint64_t pa = d->getPhysicalSegment(0, &sl, kIOMemoryMapperNone);
                if (pa != 0ULL) {
                    if (pa < minPa) minPa = pa;
                    if (pa > maxPa) maxPa = pa;
                }
                if (pa != 0ULL && pa < 0x100000000ULL && sl >= kPushbufBytes) {
                    fPbDesc = d;
                    low4gAlloc = 1u;
                    break;
                }
                d->complete(kIODirectionInOut);
            }
            tmpDescs[tmpCount++] = d;
        }
        if (!fPbDesc && tmpCount > 0u) {
            fPbDesc = tmpDescs[--tmpCount];
            if (fPbDesc->prepare(kIODirectionInOut) != kIOReturnSuccess) {
                fPbDesc->release();
                fPbDesc = nullptr;
            }
        }
        for (uint32_t t = 0u; t < tmpCount; t++) {
            tmpDescs[t]->release();
        }
        if (!fPbDesc) {
            fPbDesc = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
                kernel_task, pbFallbackOpts, kPushbufBytes, 0x000000ffffffc000ULL);
            if (fPbDesc && fPbDesc->prepare(kIODirectionInOut) != kIOReturnSuccess) {
                fPbDesc->release();
                fPbDesc = nullptr;
            }
        }
        uint32_t activeCh = kDefaultCh;
        bool cdmaOk = false;
        if (fPbDesc) {
            auto *pbCacheVirt = static_cast<uint32_t *>(fPbDesc->getBytesNoCopy());
            IOByteCount segLen = 0u;
            const uint64_t pbPhys = fPbDesc->getPhysicalSegment(0, &segLen, kIOMemoryMapperNone);
            IOLog("OrinHost1x: pb alloc pageable=1 low4g=%u tries=%u phys=0x%llx min=0x%llx max=0x%llx seg=%llu virt=%p\n",
                  low4gAlloc, tries, (unsigned long long)pbPhys,
                  (unsigned long long)minPa, (unsigned long long)maxPa,
                  (unsigned long long)segLen, pbCacheVirt);
            if (pbCacheVirt && pbPhys != 0ULL && segLen >= kPushbufBytes && fSmmuReady) {
                sInstance = this;
                uint32_t selfTestSp = allocateSyncpt(kDefaultCh);
                uint32_t spBefore = readSyncpt(selfTestSp);
                struct TegraMmioOps vm = vmOps();
                orin_video::mmioWrite32(vm.ctx, HOST1X08_SYNC_SYNCPT_CPU_INCR(selfTestSp / 32u),
                                        1u << (selfTestSp % 32u));
                uint32_t spCpu = readSyncpt(selfTestSp);

                uint32_t commonPre[128] = {};
                if (fCommonRegs) {
                    for (uint32_t i = 0u; i < 128u; i++) commonPre[i] = fCommonRegs[i];
                }
                IOLog("OrinHost1x: common pre 0x04=0x%x 0x1c=0x%x 0x30=0x%x 0x44=0x%x 0x50=0x%x vm_1fc=0x%x vm_3fc=0x%x\n",
                      commonPre[HOST1X08_COMMON_INTR_CPU0_MASK >> 2],
                      commonPre[HOST1X08_COMMON_THOST_INTRSTATUS >> 2],
                      commonPre[HOST1X08_COMMON_THOST_INTRMASK >> 2],
                      commonPre[HOST1X08_COMMON_THOST_GLOBAL_INTRMASK >> 2],
                      commonPre[0x50u >> 2],
                      orin_video::mmioRead32(vm.ctx, 0x1fcu),
                      orin_video::mmioRead32(vm.ctx, 0x3fcu));
                if (fCommonRegs && commonPre[HOST1X08_COMMON_THOST_INTRSTATUS >> 2] != 0u) {
                    orin_video::mmioWrite32(const_cast<uint32_t *>(fCommonRegs),
                                            HOST1X08_COMMON_THOST_INTRSTATUS,
                                            commonPre[HOST1X08_COMMON_THOST_INTRSTATUS >> 2]);
                }

                struct ProbeCfg { const char *name; uint32_t chId; uint32_t sid; uint32_t mode; bool absEnd; };
                const ProbeCfg probes[] = {
                    { "ch1_s27_nop",  1u, TEGRA234_SID_HOST1X, 0u, false },
                    { "ch1_s35_nop",  1u, 0x35u,               0u, false }, /* TEGRA234_SID_HOST1X_CTX0 */
                    { "ch1_s29_nop",  1u, TEGRA234_SID_NVDEC,  0u, false }, /* TEGRA234_SID_NVDEC */
                    { "ch3_s27_incr", 3u, TEGRA234_SID_HOST1X, 1u, false },
                };
                for (uint32_t pi = 0u; pi < (sizeof(probes) / sizeof(probes[0])); pi++) {
                    const auto &p = probes[pi];
                    uint32_t thostPre = fCommonRegs ? fCommonRegs[HOST1X08_COMMON_THOST_INTRSTATUS >> 2] : 0u;
                    (void)tegra_host1x_pb_init(&fPb, pbCacheVirt, pbPhys, kPushbufBytes);
                    if (p.mode == 0u) {
                        for (uint32_t k = 0u; k < 16u; k++) {
                            (void)tegra_host1x_pb_push(&fPb, host1x_op_nop());
                        }
                    } else {
                        (void)tegra_host1x_pb_push(&fPb, host1x_op_setclass(TEGRA234_HOST1X_CLASS_HOST1X, 0u, 0u));
                        (void)tegra_host1x_pb_push(&fPb, host1x_op_nonincr(HOST1X08_UCLASS_INCR_SYNCPT, 1u));
                        (void)tegra_host1x_pb_push(&fPb, host1x_op_incr_syncpt_val(0u, selfTestSp));
                        for (uint32_t k = 0u; k < 5u; k++) {
                            (void)tegra_host1x_pb_push(&fPb, host1x_op_nop());
                        }
                    }
                    __asm__ volatile("dsb sy" ::: "memory");
                    dcacheCleanInvRange(pbCacheVirt, kPushbufBytes);

                    struct TegraMmioOps ch = chOpsLocked(p.chId);
                    tegra_host1x_syncpt_assign(&vm, selfTestSp, p.chId);
                    orin_video::mmioWrite32(ch.ctx, HOST1X08_CHANNEL_CMDPROC_STOP, 1u);
                    orin_video::mmioWrite32(ch.ctx, HOST1X08_CHANNEL_DMACTRL, HOST1X08_CHANNEL_DMACTRL_DMASTOP);
                    orin_video::mmioWrite32(ch.ctx, HOST1X08_CHANNEL_TEARDOWN, 1u);
                    IODelay(100u);
                    orin_video::mmioWrite32(ch.ctx, HOST1X08_CHANNEL_TEARDOWN, 0u);
                    orin_video::mmioWrite32(ch.ctx, HOST1X08_CHANNEL_CMDPROC_STOP, 0u);

                    const uint64_t endVal = p.absEnd ? (pbPhys + kPushbufBytes) : (uint64_t)kPushbufBytes;
                    orin_video::mmioWrite32(ch.ctx, HOST1X08_CHANNEL_SMMU_STREAMID, p.sid);
                    orin_video::mmioWrite32(ch.ctx, HOST1X08_CHANNEL_DMASTART, (uint32_t)(pbPhys & 0xffffffffULL));
                    orin_video::mmioWrite32(ch.ctx, HOST1X08_CHANNEL_DMASTART_HI, (uint32_t)(pbPhys >> 32));
                    orin_video::mmioWrite32(ch.ctx, HOST1X08_CHANNEL_DMAEND, (uint32_t)(endVal & 0xffffffffULL));
                    orin_video::mmioWrite32(ch.ctx, HOST1X08_CHANNEL_DMAEND_HI, (uint32_t)(endVal >> 32));
                    orin_video::mmioWrite32(ch.ctx, HOST1X08_CHANNEL_DMAPUT, 0u);
                    orin_video::mmioWrite32(ch.ctx, HOST1X08_CHANNEL_DMAPUT_HI, 0u);
                    orin_video::mmioWrite32(ch.ctx, HOST1X08_CHANNEL_DMACTRL,
                                            HOST1X08_CHANNEL_DMACTRL_DMASTOP |
                                            HOST1X08_CHANNEL_DMACTRL_DMAGETRST |
                                            HOST1X08_CHANNEL_DMACTRL_DMAINITGET);
                    IODelay(10u);
                    orin_video::mmioWrite32(ch.ctx, HOST1X08_CHANNEL_DMACTRL, 0u);
                    IODelay(10u);
                    uint32_t thostMid = fCommonRegs ? fCommonRegs[HOST1X08_COMMON_THOST_INTRSTATUS >> 2] : 0u;
                    uint32_t getPre = orin_video::mmioRead32(ch.ctx, HOST1X08_CHANNEL_DMAGET);
                    uint32_t spPre = readSyncpt(selfTestSp);
                    fPb.last_put_bytes = 0u;
                    tegra_host1x_cdma_flush(&ch, &fPb);
                    bool ok = false;
                    if (p.mode == 0u) {
                        for (uint32_t w = 0u; w < 1000u; w++) {
                            if (orin_video::mmioRead32(ch.ctx, HOST1X08_CHANNEL_DMAGET) >= fPb.pos_bytes) {
                                ok = true;
                                break;
                            }
                            IODelay(50u);
                        }
                    } else {
                        ok = waitSyncpt(selfTestSp, spPre + 1u, 50u);
                    }
                    uint32_t spAfter = readSyncpt(selfTestSp);
                    uint32_t thostPost = fCommonRegs ? fCommonRegs[HOST1X08_COMMON_THOST_INTRSTATUS >> 2] : 0u;
                    IOLog("OrinHost1x: probe[%s] sid=0x%x start=0x%x:%x end=0x%x:%x getPre=0x%x get=0x%x:%x put=0x%x cf=0x%x rdata=0x%x ch=0x%x cls=0x%x thost=%x/%x/%x sp(%u->%u) ok=%u\n",
                          p.name,
                          orin_video::mmioRead32(ch.ctx, HOST1X08_CHANNEL_SMMU_STREAMID),
                          orin_video::mmioRead32(ch.ctx, HOST1X08_CHANNEL_DMASTART_HI),
                          orin_video::mmioRead32(ch.ctx, HOST1X08_CHANNEL_DMASTART),
                          orin_video::mmioRead32(ch.ctx, HOST1X08_CHANNEL_DMAEND_HI),
                          orin_video::mmioRead32(ch.ctx, HOST1X08_CHANNEL_DMAEND),
                          getPre,
                          orin_video::mmioRead32(ch.ctx, HOST1X08_CHANNEL_DMAGET_HI),
                          orin_video::mmioRead32(ch.ctx, HOST1X08_CHANNEL_DMAGET),
                          orin_video::mmioRead32(ch.ctx, HOST1X08_CHANNEL_DMAPUT),
                          orin_video::mmioRead32(ch.ctx, HOST1X08_CHANNEL_CMDFIFO_STAT),
                          orin_video::mmioRead32(ch.ctx, HOST1X08_CHANNEL_CMDFIFO_RDATA),
                          orin_video::mmioRead32(ch.ctx, HOST1X08_CHANNEL_CHANNELSTAT),
                          orin_video::mmioRead32(ch.ctx, HOST1X08_CHANNEL_CMDP_CLASS),
                          thostPre, thostMid, thostPost, spPre, spAfter, ok ? 1u : 0u);
                    if (pi == 0u && fCommonRegs) {
                        for (uint32_t i = 0u; i < 128u; i++) {
                            uint32_t v = fCommonRegs[i];
                            if (v != commonPre[i] || (i >= 24u && v != 0u && (v & 0xffff0000u) != 0xdead0000u)) {
                                IOLog("OrinHost1x: common[0x%03x] 0x%x->0x%x\n", i * 4u, commonPre[i], v);
                            }
                        }
                    }
                    if (thostPost != 0u && fCommonRegs) {
                        orin_video::mmioWrite32(const_cast<uint32_t *>(fCommonRegs),
                                                HOST1X08_COMMON_THOST_INTRSTATUS, thostPost);
                    }
                    if (p.mode == 1u && ok) {
                        activeCh = p.chId;
                        cdmaOk = true;
                        fCdmaStarted = true;
                        break;
                    }
                    tegra_host1x_cdma_stop(&ch);
                }
                IOLog("OrinHost1x: cdma_selftest sp=%u before=%u cpu=%u ok=%u activeCh=%u pb_w=[%08x %08x %08x %08x]\n",
                      selfTestSp, spBefore, spCpu, cdmaOk ? 1u : 0u, activeCh,
                      pbCacheVirt[0], pbCacheVirt[1], pbCacheVirt[2], pbCacheVirt[3]);
                if (!cdmaOk) {
                    fCdmaStarted = true;
                }
                fCdmaHealthy = cdmaOk;
            }
        }
        fActiveCh = activeCh;
        sInstance = this;
        setProperty("OrinHost1xClass", "host1x08");
        setProperty("OrinHost1xStreamID", TEGRA234_SID_HOST1X, 32);
        setProperty("OrinHost1xClockHz", (uint64_t)actualHz, 64);
        setProperty("OrinHost1xSmmuReady", fSmmuReady ? 1u : 0u, 32);
        setProperty("OrinHost1xCdmaStarted", fCdmaStarted ? 1u : 0u, 32);
        registerService();
        IOLog("OrinHost1x: ready (common=0x%llx vm=0x%llx clk=%lld Hz smmu=%u cdma=%u)\n",
              (unsigned long long)TEGRA234_HOST1X_COMMON_BASE,
              (unsigned long long)TEGRA234_HOST1X_VM_BASE,
              (long long)actualHz,
              fSmmuReady ? 1u : 0u,
              fCdmaStarted ? 1u : 0u);
        return true;
    }

    void stop(IOService *provider) override {
        if (sInstance == this) {
            sInstance = nullptr;
        }
        if (fCdmaStarted && fVmRegs) {
            struct TegraMmioOps ch = chOpsLocked(fActiveCh);
            tegra_host1x_cdma_stop(&ch);
            fCdmaStarted = false;
        }
        if (fPbNcMap) { fPbNcMap->release(); fPbNcMap = nullptr; }
        if (fPbDesc) { fPbDesc->complete(); fPbDesc->release(); fPbDesc = nullptr; }
        if (fVmMap)  { fVmMap->release();  fVmMap = nullptr; }
        if (fHvMap)  { fHvMap->release();  fHvMap = nullptr; }
        if (fCommonMap) { fCommonMap->release(); fCommonMap = nullptr; }
        fBpmp.release();
        fCommonRegs = fHvRegs = fVmRegs = nullptr;
        if (fLock) { IOLockFree(fLock); fLock = nullptr; }
        IOService::stop(provider);
    }

    uint32_t allocateSyncpt(uint32_t channelId) {
        uint32_t sp = __sync_fetch_and_add(&fNextSyncpt, 1u);
        if (fVmRegs) {
            struct TegraMmioOps vm = vmOps();
            tegra_host1x_syncpt_assign(&vm, sp, channelId);
        }
        return sp;
    }

    uint32_t allocateChannel() {
        return __sync_fetch_and_add(&fNextChannel, 1u);
    }

    bool isCdmaHealthy() const { return fCdmaHealthy; }
    void disableSyncptProt() {
        if (fHvRegs) {
            orin_video::mmioWrite32(const_cast<uint32_t *>(fHvRegs), 0x1724u, 0x0u);
        }
    }
    uint32_t readSyncpt(uint32_t syncptId) const {
        if (!fVmRegs) return 0u;
        struct TegraMmioOps vm = vmOps();
        return tegra_host1x_syncpt_read(&vm, syncptId);
    }

    /* Late single-shot <4 GiB probe (runs when userspace/WindowServer is already up,
     * where vm_page free list serves 0x80xxxxxx pages unlike early boot). */
    void runLateLow4gProbeLocked() {
        if (fLateProbed || !fVmRegs || !fCommonRegs) {
            return;
        }
        fLateProbed = true;
        const uint64_t curPa = fPb.dma_base;
        if (curPa != 0ULL && curPa < 0x100000000ULL) {
            return;
        }
        /* First try kmem_alloc_contig(<4 GiB) via 32 KiB physical mask now that boot finished */
        const IOOptionBits contigOpts =
            (IOOptionBits)kIODirectionInOut |
            (IOOptionBits)kIOMemoryMapperNone |
            (IOOptionBits)kIOMemoryPhysicallyContiguous;
        IOBufferMemoryDescriptor *found = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
            kernel_task, contigOpts, 32768u, 0x00000000ffffc000ULL);
        if (found) {
            if (found->prepare(kIODirectionInOut) == kIOReturnSuccess) {
                IOByteCount sl = 0u;
                uint64_t pa = found->getPhysicalSegment(0, &sl, kIOMemoryMapperNone);
                IOLog("OrinHost1x: late 32K contig pa=0x%llx seg=%llu\n",
                      (unsigned long long)pa, (unsigned long long)sl);
                if (pa == 0ULL || pa >= 0x100000000ULL || sl < kPushbufBytes) {
                    found->complete(kIODirectionInOut);
                    found->release();
                    found = nullptr;
                }
            } else {
                found->release();
                found = nullptr;
            }
        }
        /* Read-only SMMU_NISO1 config summary */
        if (IOMemoryMap *sm = orin_video::mapPhysRange(TEGRA234_SMMU0_BASE, 0x1000u)) {
            auto *r = reinterpret_cast<volatile uint32_t *>(sm->getVirtualAddress());
            uint32_t validSlots = 0u;
            for (uint32_t i = 0u; i < 64u; i++) {
                uint32_t smr = r[(0x800u + i * 4u) >> 2];
                if (smr & (1u << 31)) {
                    validSlots++;
                    if (validSlots <= 8u) {
                        IOLog("OrinHost1x: smmu0 slot=%u smr=0x%x s2cr=0x%x\n",
                              i, smr, r[(0xc00u + i * 4u) >> 2]);
                    }
                }
            }
            IOLog("OrinHost1x: smmu0 sCR0=0x%x sCR1=0x%x sCR2=0x%x gfsr=0x%x validSmr=%u\n",
                  r[0x00u >> 2], r[0x04u >> 2], r[0x08u >> 2], r[0x48u >> 2], validSlots);
            sm->release();
        }
        const IOOptionBits opts =
            (IOOptionBits)kIODirectionInOut |
            (IOOptionBits)kIOMemoryPageable |
            (IOOptionBits)kIOMemoryMapperNone;
        task_t t = current_task();
        uint64_t minPa = ~0ULL, maxPa = 0ULL;
        uint32_t tries = 0u;
        IOBufferMemoryDescriptor *tmp[128] = {};
        uint32_t ntmp = 0u;
        for (uint32_t i = 0u; !found && i < 128u; i++) {
            IOBufferMemoryDescriptor *d = IOBufferMemoryDescriptor::inTaskWithOptions(
                t ? t : kernel_task, opts, kPushbufBytes, 0x4000u);
            if (!d) break;
            tries++;
            if (d->prepare(kIODirectionInOut) == kIOReturnSuccess) {
                IOByteCount sl = 0u;
                uint64_t pa = d->getPhysicalSegment(0, &sl, kIOMemoryMapperNone);
                if (pa != 0ULL) {
                    if (pa < minPa) minPa = pa;
                    if (pa > maxPa) maxPa = pa;
                }
                if (pa != 0ULL && pa < 0x100000000ULL && sl >= kPushbufBytes) {
                    found = d;
                    break;
                }
                d->complete(kIODirectionInOut);
            }
            tmp[ntmp++] = d;
        }
        for (uint32_t i = 0u; i < ntmp; i++) {
            tmp[i]->release();
        }
        if (!found) {
            IOLog("OrinHost1x: late pb low4g=0 tries=%u min=0x%llx max=0x%llx\n",
                  tries, (unsigned long long)minPa, (unsigned long long)maxPa);
            return;
        }
        IOMemoryMap *kmap = found->createMappingInTask(
            kernel_task, 0, kIOMapAnywhere | kIOMapDefaultCache);
        uint32_t *kvirt = kmap ? reinterpret_cast<uint32_t *>(kmap->getAddress()) : nullptr;
        uint64_t pa = found->getPhysicalSegment(0, nullptr, kIOMemoryMapperNone);
        IOLog("OrinHost1x: late pb low4g=1 tries=%u phys=0x%llx min=0x%llx max=0x%llx kvirt=%p\n",
              tries, (unsigned long long)pa, (unsigned long long)minPa,
              (unsigned long long)maxPa, kvirt);
        if (!kvirt) {
            if (kmap) kmap->release();
            found->complete(kIODirectionInOut);
            found->release();
            return;
        }
        struct TegraHost1xPushbuf savedPb = fPb;
        struct TegraMmioOps ch = chOpsLocked(3u);
        uint32_t thostPre = fCommonRegs[HOST1X08_COMMON_THOST_INTRSTATUS >> 2];
        if (thostPre != 0u) {
            orin_video::mmioWrite32(const_cast<uint32_t *>(fCommonRegs),
                                    HOST1X08_COMMON_THOST_INTRSTATUS, thostPre);
        }
        (void)tegra_host1x_pb_init(&fPb, kvirt, pa, kPushbufBytes);
        for (uint32_t k = 0u; k < 16u; k++) (void)tegra_host1x_pb_push(&fPb, host1x_op_nop());
        __asm__ volatile("dsb sy" ::: "memory");
        dcacheCleanInvRange(kvirt, kPushbufBytes);
        orin_video::mmioWrite32(ch.ctx, HOST1X08_CHANNEL_CMDPROC_STOP, 1u);
        orin_video::mmioWrite32(ch.ctx, HOST1X08_CHANNEL_DMACTRL, HOST1X08_CHANNEL_DMACTRL_DMASTOP);
        orin_video::mmioWrite32(ch.ctx, HOST1X08_CHANNEL_TEARDOWN, 1u);
        IODelay(100u);
        orin_video::mmioWrite32(ch.ctx, HOST1X08_CHANNEL_TEARDOWN, 0u);
        orin_video::mmioWrite32(ch.ctx, HOST1X08_CHANNEL_CMDPROC_STOP, 0u);
        orin_video::mmioWrite32(ch.ctx, HOST1X08_CHANNEL_SMMU_STREAMID, TEGRA234_SID_HOST1X);
        orin_video::mmioWrite32(ch.ctx, HOST1X08_CHANNEL_DMASTART, (uint32_t)(pa & 0xffffffffULL));
        orin_video::mmioWrite32(ch.ctx, HOST1X08_CHANNEL_DMASTART_HI, (uint32_t)(pa >> 32));
        orin_video::mmioWrite32(ch.ctx, HOST1X08_CHANNEL_DMAEND, (uint32_t)kPushbufBytes);
        orin_video::mmioWrite32(ch.ctx, HOST1X08_CHANNEL_DMAEND_HI, 0u);
        orin_video::mmioWrite32(ch.ctx, HOST1X08_CHANNEL_DMAPUT, 0u);
        orin_video::mmioWrite32(ch.ctx, HOST1X08_CHANNEL_DMAPUT_HI, 0u);
        orin_video::mmioWrite32(ch.ctx, HOST1X08_CHANNEL_DMACTRL,
                                HOST1X08_CHANNEL_DMACTRL_DMASTOP |
                                HOST1X08_CHANNEL_DMACTRL_DMAGETRST |
                                HOST1X08_CHANNEL_DMACTRL_DMAINITGET);
        IODelay(10u);
        orin_video::mmioWrite32(ch.ctx, HOST1X08_CHANNEL_DMACTRL, 0u);
        fPb.last_put_bytes = 0u;
        tegra_host1x_cdma_flush(&ch, &fPb);
        bool ok = false;
        for (uint32_t w = 0u; w < 1000u; w++) {
            if (orin_video::mmioRead32(ch.ctx, HOST1X08_CHANNEL_DMAGET) >= fPb.pos_bytes) {
                ok = true;
                break;
            }
            IODelay(50u);
        }
        uint32_t thostPost = fCommonRegs[HOST1X08_COMMON_THOST_INTRSTATUS >> 2];
        IOLog("OrinHost1x: late[ch3_lo_s27_nop] start=0x%x:%x get=0x%x:%x put=0x%x cf=0x%x rdata=0x%x ch=0x%x thost=%x->%x ok=%u\n",
              orin_video::mmioRead32(ch.ctx, HOST1X08_CHANNEL_DMASTART_HI),
              orin_video::mmioRead32(ch.ctx, HOST1X08_CHANNEL_DMASTART),
              orin_video::mmioRead32(ch.ctx, HOST1X08_CHANNEL_DMAGET_HI),
              orin_video::mmioRead32(ch.ctx, HOST1X08_CHANNEL_DMAGET),
              orin_video::mmioRead32(ch.ctx, HOST1X08_CHANNEL_DMAPUT),
              orin_video::mmioRead32(ch.ctx, HOST1X08_CHANNEL_CMDFIFO_STAT),
              orin_video::mmioRead32(ch.ctx, HOST1X08_CHANNEL_CMDFIFO_RDATA),
              orin_video::mmioRead32(ch.ctx, HOST1X08_CHANNEL_CHANNELSTAT),
              thostPre, thostPost, ok ? 1u : 0u);
        if (ok) {
            if (fPbNcMap) { fPbNcMap->release(); fPbNcMap = nullptr; }
            if (fPbDesc)  { fPbDesc->complete(kIODirectionInOut); fPbDesc->release(); fPbDesc = nullptr; }
            fPbDesc = found;
            fPbNcMap = kmap;
            fActiveCh = 3u;
            return;
        }
        fPb = savedPb;
        tegra_host1x_cdma_stop(&ch);
        kmap->release();
        found->complete(kIODirectionInOut);
        found->release();
    }

    bool submitGather(uint32_t channelId,
                      uint32_t classId,
                      uint32_t streamId,
                      uint32_t sidRegByteOff,
                      uint32_t syncptId,
                      uint64_t gatherIova,
                      uint32_t numWords,
                      uint32_t syncptIncrs,
                      uint32_t *outFence) {
        if (!fCdmaStarted || !fLock || gatherIova == 0ULL || numWords == 0u) {
            IOLog("OrinHost1x: submitGather rejected cdma=%u iova=0x%llx words=%u\n",
                  fCdmaStarted ? 1u : 0u, (unsigned long long)gatherIova, numWords);
            return false;
        }
        IOLockLock(fLock);
        runLateLow4gProbeLocked();
        const uint32_t chId = fActiveCh;
        struct TegraMmioOps vm = vmOps();
        struct TegraMmioOps ch = chOpsLocked(chId);
        orin_video::mmioWrite32(ch.ctx, HOST1X08_CHANNEL_SMMU_STREAMID, TEGRA234_SID_HOST1X);
        tegra_host1x_syncpt_assign(&vm, syncptId, chId);
        uint32_t base = tegra_host1x_syncpt_read(&vm, syncptId);

        /* Exact Tegra234 host1x08 sequence from linux-nv-oot/host1x/hw/channel_hw.c:254-289 */
        /* 1. Acquire MLOCK and enter class with invalid SID 0 */
        (void)tegra_host1x_pb_push_wide(&fPb,
            host1x_op_acquire_mlock(classId),
            host1x_op_setclass(classId, 0u, 0u),
            host1x_op_setpayload(0u),
            host1x_op_setstreamid(sidRegByteOff / 4u));
        /* 2. Ensure engine idle before switching SID (exact channel_hw.c:263) */
        uint32_t f1 = base + 1u;
        (void)tegra_host1x_pb_push(&fPb, host1x_op_nonincr(HOST1X08_UCLASS_INCR_SYNCPT, 1u));
        (void)tegra_host1x_pb_push(&fPb, host1x_op_incr_syncpt_val(4u, syncptId));
        (void)tegra_host1x_pb_push_wait_syncpt(&fPb, syncptId, f1);
        /* 3. Switch to real stream ID and gather work */
        (void)tegra_host1x_pb_push_setclass_sid(&fPb, classId, streamId, sidRegByteOff);
        uint32_t workFence = f1 + (syncptIncrs ? syncptIncrs : 1u);
        (void)tegra_host1x_pb_push_gather(&fPb, gatherIova, numWords);
        /* 4. Ensure engine OP_DONE before releasing MLOCK (exact channel_hw.c:281) */
        uint32_t f2 = workFence + 1u;
        (void)tegra_host1x_pb_push(&fPb, host1x_op_nonincr(HOST1X08_UCLASS_INCR_SYNCPT, 1u));
        (void)tegra_host1x_pb_push(&fPb, host1x_op_incr_syncpt_val(1u, syncptId));
        (void)tegra_host1x_pb_push_wait_syncpt(&fPb, syncptId, f2);
        (void)tegra_host1x_pb_push_wide(&fPb, host1x_op_nop(), host1x_op_release_mlock(classId),
                                        host1x_op_nop(), host1x_op_nop());

        dcacheCleanInvRange(fPb.words, kPushbufBytes);
        tegra_host1x_cdma_flush(&ch, &fPb);
        fExpectedFence = f2;
        if (outFence) {
            *outFence = f2;
        }
        IOLockUnlock(fLock);
        IOLog("OrinHost1x: submitted ch=%u cls=0x%x sp=%u base=%u fence=%u gather=0x%llx words=%u dmaput=0x%x\n",
              chId, classId, syncptId, base, f2, (unsigned long long)gatherIova, numWords,
              orin_video::mmioRead32(ch.ctx, HOST1X08_CHANNEL_DMAPUT));
        return true;
    }

    void dumpChannelState(uint32_t channelId, uint32_t syncptId, uint32_t expected) const {
        if (!fVmRegs) return;
        struct TegraMmioOps ch = chOpsLocked(fActiveCh);
        IOLog("OrinHost1x: dump ch=%u sp=%u val=%u exp=%u dmaget=0x%x dmaput=0x%x cfstat=0x%x cfrdata=0x%x chstat=0x%x cmdp_cls=0x%x cmdp_off=0x%x\n",
              fActiveCh, syncptId, readSyncpt(syncptId), expected,
              orin_video::mmioRead32(ch.ctx, HOST1X08_CHANNEL_DMAGET),
              orin_video::mmioRead32(ch.ctx, HOST1X08_CHANNEL_DMAPUT),
              orin_video::mmioRead32(ch.ctx, HOST1X08_CHANNEL_CMDFIFO_STAT),
              orin_video::mmioRead32(ch.ctx, HOST1X08_CHANNEL_CMDFIFO_RDATA),
              orin_video::mmioRead32(ch.ctx, HOST1X08_CHANNEL_CHANNELSTAT),
              orin_video::mmioRead32(ch.ctx, HOST1X08_CHANNEL_CMDP_CLASS),
              orin_video::mmioRead32(ch.ctx, HOST1X08_CHANNEL_CMDP_OFFSET));
    }

    bool waitSyncpt(uint32_t syncptId, uint32_t threshold, uint32_t timeoutMs) const {
        if (!fVmRegs) {
            return false;
        }
        const uint32_t maxPolls = (timeoutMs ? timeoutMs : 500u) * 20u;
        for (uint32_t i = 0u; i < maxPolls; i++) {
            uint32_t cur = readSyncpt(syncptId);
            if ((int32_t)(cur - threshold) >= 0) {
                return true;
            }
            IODelay(50u);
        }
        return false;
    }
};

OrinHost1x *OrinHost1x::sInstance = nullptr;
OSDefineMetaClassAndStructors(OrinHost1x, IOService)

extern "C" {
OrinHost1x *orinHost1xShared() {
    return OrinHost1x::shared();
}
uint32_t orinHost1xAllocateSyncpt(uint32_t channelId) {
    OrinHost1x *h = OrinHost1x::shared();
    return h ? h->allocateSyncpt(channelId) : 16u;
}
bool orinHost1xCdmaHealthy() {
    OrinHost1x *h = OrinHost1x::shared();
    return h && h->isCdmaHealthy();
}
void orinHost1xDisableSyncptProt() {
    if (OrinHost1x *h = OrinHost1x::shared()) {
        h->disableSyncptProt();
    }
}
uint32_t orinHost1xReadSyncpt(uint32_t syncptId) {
    OrinHost1x *h = OrinHost1x::shared();
    return h ? h->readSyncpt(syncptId) : 0u;
}
bool orinHost1xSubmitGather(uint32_t channelId, uint32_t classId, uint32_t streamId,
                            uint32_t sidRegByteOff, uint32_t syncptId,
                            uint64_t gatherIova, uint32_t numWords,
                            uint32_t syncptIncrs, uint32_t *outFence) {
    OrinHost1x *h = OrinHost1x::shared();
    return h && h->submitGather(channelId, classId, streamId, sidRegByteOff,
                                syncptId, gatherIova, numWords, syncptIncrs, outFence);
}
bool orinHost1xWaitSyncpt(uint32_t syncptId, uint32_t threshold, uint32_t timeoutMs) {
    OrinHost1x *h = OrinHost1x::shared();
    return h && h->waitSyncpt(syncptId, threshold, timeoutMs);
}
void orinHost1xDumpChannel(uint32_t channelId, uint32_t syncptId, uint32_t expected) {
    if (OrinHost1x *h = OrinHost1x::shared()) {
        h->dumpChannelState(channelId, syncptId, expected);
    }
}
bool orinHost1xCreateAndStart(IOService *provider) {
    if (OrinHost1x::shared()) return true;
    auto *svc = new OrinHost1x();
    if (!svc || !svc->init()) { if (svc) svc->release(); return false; }
    if (provider && !svc->attach(provider)) { svc->release(); return false; }
    if (!svc->start(provider)) {
        if (provider) svc->detach(provider);
        svc->release();
        return false;
    }
    return true;
}
}

#endif /* KERNEL && __APPLE__ */
