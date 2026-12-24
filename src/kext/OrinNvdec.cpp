/*
 * OrinNvdec - IOKit driver + IOUserClient for Tegra234 NVDEC@15480000 (NVC7B0)
 *
 * Full Wave 2 bring-up:
 *   - BPMP: PD 0x17 ON -> clk 0x53 (nvdec, 998.4 MHz) + clk 0x28 (fuse) + clk 0x9a (tsec_pka) -> rst 0x2c deassert
 *   - SMMU-500: smmu0@0x08000000 SID 0x29 inspect/opt-in bypass (dma-coherent=YES)
 *   - RISC-V bootrom: MC@0x02c10c0c carveout read + BL/OS two-stage boot (with ACTIVE_STATE fast path)
 *   - IOUserClient: real contiguous DMA buffer alloc + createMappingInTask user VA,
 *     real OrinHost1x CDMA gather submit + syncpt wait, engine reset, status telemetry
 *   - Optional `orin-video-avd-caps=1` publishes IOAVDH264/HEVCDecodeCapabilities
 */

#if defined(KERNEL) && defined(__APPLE__)

#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSArray.h>
#include <pexpert/pexpert.h>

#include "OrinVideoABI.h"
#include "OrinVideoKextCommon.h"
#include "TegraHost1xHw.h"
#include "TegraNvdecHw.h"

extern "C" {
uint32_t orinHost1xAllocateSyncpt(uint32_t channelId);
uint32_t orinHost1xReadSyncpt(uint32_t syncptId);
bool orinHost1xCdmaHealthy();
void orinHost1xDisableSyncptProt();
bool orinHost1xSubmitGather(uint32_t channelId, uint32_t classId, uint32_t streamId,
                            uint32_t sidRegByteOff, uint32_t syncptId,
                            uint64_t gatherIova, uint32_t numWords,
                            uint32_t syncptIncrs, uint32_t *outFence);
bool orinHost1xWaitSyncpt(uint32_t syncptId, uint32_t threshold, uint32_t timeoutMs);
void orinHost1xDumpChannel(uint32_t channelId, uint32_t syncptId, uint32_t expected);
}

class OrinNvdec;

class OrinNvdecUserClient : public IOUserClient {
    OSDeclareDefaultStructors(OrinNvdecUserClient)

private:
    OrinNvdec *fOwner = nullptr;
    task_t     fTask  = nullptr;

    struct BufEntry {
        uint64_t handle;
        uint64_t iova;
        uint64_t size;
        uint64_t userAddr;
        IOBufferMemoryDescriptor *desc;
        IOMemoryMap *userMap;
    };
    static constexpr uint32_t kMaxBufs = 64u;
    BufEntry fBufs[kMaxBufs] = {};
    uint64_t fNextHandle = 1ULL;

    BufEntry *findBuf(uint64_t handle) {
        for (auto &b : fBufs) {
            if (b.desc && b.handle == handle) return &b;
        }
        return nullptr;
    }

    static IOReturn sGetCaps(OSObject *target, void *ref, IOExternalMethodArguments *args);
    static IOReturn sAllocBuf(OSObject *target, void *ref, IOExternalMethodArguments *args);
    static IOReturn sFreeBuf(OSObject *target, void *ref, IOExternalMethodArguments *args);
    static IOReturn sSubmit(OSObject *target, void *ref, IOExternalMethodArguments *args);
    static IOReturn sWaitSyncpt(OSObject *target, void *ref, IOExternalMethodArguments *args);
    static IOReturn sGetStatus(OSObject *target, void *ref, IOExternalMethodArguments *args);
    static IOReturn sResetEngine(OSObject *target, void *ref, IOExternalMethodArguments *args);

    static const IOExternalMethodDispatch sMethods[ORIN_VIDEO_SEL_COUNT];

public:
    bool initWithTask(task_t owningTask, void *securityToken, UInt32 type, OSDictionary *props) override {
        if (!IOUserClient::initWithTask(owningTask, securityToken, type, props)) return false;
        fTask = owningTask;
        return true;
    }
    bool start(IOService *provider) override;
    void stop(IOService *provider) override;
    IOReturn externalMethod(uint32_t selector,
                            IOExternalMethodArguments *args,
                            IOExternalMethodDispatch *dispatch,
                            OSObject *target,
                            void *reference) override;
};

class OrinNvdec : public IOService {
    OSDeclareDefaultStructors(OrinNvdec)

private:
    orin_video::BpmpHandle fBpmp;
    IOMemoryMap *fNvdecMap = nullptr;
    IOMemoryMap *fMcMap    = nullptr;
    volatile uint32_t *fNvdecRegs = nullptr;
    volatile uint32_t *fMcRegs    = nullptr;
    uint64_t fCarveoutBase = 0ULL;
    int64_t  fClockHz      = 0;
    uint32_t fBooted       = 0u;
    uint32_t fSmmuReady    = 0u;
    uint32_t fChannelId    = 1u;
    uint32_t fSyncptId     = 16u;
    uint32_t fSyncptFence  = 0u;
    uint64_t fSubmitted    = 0ULL;
    uint64_t fCompleted    = 0ULL;

    static constexpr uint32_t kThiIncrSyncpt    = 0x0000u;
    static constexpr uint32_t kThiIncrSyncptErr = 0x0004u;
    static constexpr uint32_t kThiStreamId0     = 0x0030u;
    static constexpr uint32_t kThiStreamId1     = 0x0034u;
    static constexpr uint32_t kThiMethodOff     = 0x0040u;
    static constexpr uint32_t kThiMethodData    = 0x0044u;
    static constexpr uint32_t kThiIntStatus     = 0x0078u;
    static constexpr uint32_t kFalconIdleState  = 0x104cu;
    static constexpr uint32_t kTfbifTranscfg    = 0x2c44u;
    static constexpr uint32_t kMthdActmonMask   = 0x00cau;
    static constexpr uint32_t kMthdActmonBorps  = 0x00cbu;
    static constexpr uint32_t kSemSentinel      = 0x5a5a1234u;

    static void dcacheCleanInvRange(const void *ptr, size_t bytes) {
        uintptr_t p = reinterpret_cast<uintptr_t>(ptr) & ~63ULL;
        uintptr_t end = (reinterpret_cast<uintptr_t>(ptr) + bytes + 63ULL) & ~63ULL;
        for (; p < end; p += 64ULL) {
            __asm__ volatile("dc civac, %0" :: "r"(p) : "memory");
        }
        __asm__ volatile("dsb sy" ::: "memory");
    }

    void initThiDirect() {
        if (!fNvdecRegs || !fBooted) return;
        struct TegraMmioOps ops = { const_cast<uint32_t *>(fNvdecRegs),
                                    orin_video::mmioRead32, orin_video::mmioWrite32 };
        /* Direct-THI has no Host1x channel ID; disable HV SYNCPT_PROT_EN (0x1724) */
        if (!orinHost1xCdmaHealthy()) {
            orinHost1xDisableSyncptProt();
        }
        /* Match linux-nv-oot/drivers/gpu/drm/tegra/util.c: TRANSCFG_ATT(1,FALCON)|ATT(0,HW)=0x20 */
        orin_video::mmioWrite32(ops.ctx, kTfbifTranscfg, 0x20u);
        orin_video::mmioWrite32(ops.ctx, kThiStreamId0, TEGRA234_SID_NVDEC);
        orin_video::mmioWrite32(ops.ctx, kThiStreamId1, TEGRA234_SID_NVDEC);
        /* Match nvdec.c:566 actmon method init */
        orin_video::mmioWrite32(ops.ctx, kThiMethodOff, kMthdActmonMask);
        orin_video::mmioWrite32(ops.ctx, kThiMethodData, 0x7u);
        orin_video::mmioWrite32(ops.ctx, kThiMethodOff, kMthdActmonBorps);
        orin_video::mmioWrite32(ops.ctx, kThiMethodData, 0x80u);
        /* Lightweight THI_INCR_SYNCPT immediate self-test (host1x08: cond<<10 | sp) */
        const uint32_t spPre = orinHost1xReadSyncpt(fSyncptId);
        orin_video::mmioWrite32(ops.ctx, kThiIncrSyncpt, host1x_op_incr_syncpt_val(0u, fSyncptId));
        IODelay(100u);
        const uint32_t spPost10 = orinHost1xReadSyncpt(fSyncptId);
        if (spPost10 == spPre) {
            /* Also probe legacy cond<<8 encoding (same value for cond=0; distinguishes err bits) */
            orin_video::mmioWrite32(ops.ctx, kThiIncrSyncpt, (0u << 8) | (fSyncptId & 0xffu));
            IODelay(100u);
        }
        const uint32_t spPost = orinHost1xReadSyncpt(fSyncptId);
        IOLog("OrinNvdec: thi_selftest sp=%u (%u->%u->%u) ok=%u sp_err=0x%x sid0=0x%x sid1=0x%x idle=0x%x int=0x%x\n",
              fSyncptId, spPre, spPost10, spPost, (spPost > spPre) ? 1u : 0u,
              orin_video::mmioRead32(ops.ctx, kThiIncrSyncptErr),
              orin_video::mmioRead32(ops.ctx, kThiStreamId0),
              orin_video::mmioRead32(ops.ctx, kThiStreamId1),
              orin_video::mmioRead32(ops.ctx, kFalconIdleState),
              orin_video::mmioRead32(ops.ctx, kThiIntStatus));
        if (!fSemDesc) {
            fSemDesc = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
                kernel_task,
                (IOOptionBits)kIODirectionInOut | (IOOptionBits)kIOMemoryMapperNone |
                (IOOptionBits)kIOMemoryPhysicallyContiguous,
                16384u, 0x000000ffffffc000ULL);
            if (fSemDesc && fSemDesc->prepare(kIODirectionInOut) == kIOReturnSuccess) {
                fSemVirt = static_cast<uint32_t *>(fSemDesc->getBytesNoCopy());
                fSemIova = fSemDesc->getPhysicalSegment(0, nullptr, kIOMemoryMapperNone);
                if (fSemVirt) {
                    fSemVirt[0] = 0u;
                    dcacheCleanInvRange(fSemVirt, 64u);
                }
            }
        }
    }

    uint32_t fThiDirect       = 0u;
    uint64_t fLastStatusIova  = 0ULL;
    uint64_t fLastLumaIova    = 0ULL;
    IOBufferMemoryDescriptor *fSemDesc = nullptr;
    uint32_t *fSemVirt        = nullptr;
    uint64_t fSemIova         = 0ULL;
    static int bpmpResetCb(void *ctx) {
        auto *self = static_cast<OrinNvdec *>(ctx);
        if (!self || !self->fBpmp.ready) {
            return 0;
        }
        return tegra_bpmp_reset_module(&self->fBpmp.ctx, TEGRA234_RESET_NVDEC);
    }

    void publishAvdCapabilities() {
        auto *capsDict = OSDictionary::withCapacity(2);
        auto *profiles = OSArray::withCapacity(4);
        if (capsDict && profiles) {
            const uint32_t h264Profiles[] = { 66u, 77u, 100u };
            for (uint32_t p : h264Profiles) {
                auto *n = OSNumber::withNumber(p, 32);
                if (n) { profiles->setObject(n); n->release(); }
            }
            capsDict->setObject("VTSupportedProfileArray", profiles);
            setProperty("IOAVDH264DecodeCapabilities", capsDict);
            setProperty("IOAVDHEVCDecodeCapabilities", capsDict);
        }
        if (profiles) profiles->release();
        if (capsDict) capsDict->release();
    }

public:
    bool start(IOService *provider) override {
        uint32_t enabled = 0u;
        if (!PE_parse_boot_argn("orin-video", &enabled, sizeof(enabled)) || enabled == 0u) {
            return false;
        }
        if (!IOService::start(provider)) {
            return false;
        }

        const uint32_t clks[] = {
            TEGRA234_CLK_NVDEC,
            TEGRA234_CLK_FUSE,
            TEGRA234_CLK_TSEC_PKA,
        };
        if (!fBpmp.init() ||
            !orin_video::powerUpModule(fBpmp, "OrinNvdec",
                                       TEGRA234_PD_NVDEC,
                                       clks, 3u,
                                       TEGRA234_RESET_NVDEC,
                                       998400000LL, &fClockHz)) {
            IOLog("OrinNvdec: refusing MMIO (BPMP PD/clk/rst not confirmed ON)\n");
            stop(provider);
            return false;
        }

        fSmmuReady = orin_video::verifyOrBypassSmmu(TEGRA234_SMMU0_BASE,
                                                    TEGRA234_SID_NVDEC,
                                                    "OrinNvdec") ? 1u : 0u;

        fNvdecMap = orin_video::mapPhysRange(TEGRA234_NVDEC_BASE, TEGRA234_NVDEC_SIZE);
        fMcMap    = orin_video::mapPhysRange(TEGRA234_MC_CARVEOUT_NVDEC_REG & ~0xfffULL, 0x1000ULL);
        if (!fNvdecMap || !fMcMap) {
            IOLog("OrinNvdec: MMIO map failed\n");
            stop(provider);
            return false;
        }
        fNvdecRegs = reinterpret_cast<volatile uint32_t *>(fNvdecMap->getVirtualAddress());
        auto *mcPage = reinterpret_cast<volatile uint8_t *>(fMcMap->getVirtualAddress());
        fMcRegs = reinterpret_cast<volatile uint32_t *>(mcPage + (TEGRA234_MC_CARVEOUT_NVDEC_REG & 0xfffu));

        struct TegraMmioOps mcOps = { const_cast<uint32_t *>(fMcRegs),
                                      orin_video::mmioRead32, orin_video::mmioWrite32 };
        const uint32_t mcLo = fMcRegs[0];
        const uint32_t mcHi = fMcRegs[1];
        fCarveoutBase = tegra_nvdec_read_carveout_base(&mcOps);
        IOLog("OrinNvdec: MC@0x%llx raw lo=0x%08x hi=0x%08x carveout=0x%llx\n",
              (unsigned long long)TEGRA234_MC_CARVEOUT_NVDEC_REG, mcLo, mcHi,
              (unsigned long long)fCarveoutBase);
        if (fCarveoutBase == ~0ULL || (fCarveoutBase & 0xffULL) != 0ULL) {
            IOLog("OrinNvdec: ignoring invalid carveout address 0x%llx\n",
                  (unsigned long long)fCarveoutBase);
            fCarveoutBase = 0ULL;
        }
        IOLog("OrinNvdec: regs debuginfo=0x%08x cpuctl=0x%08x br_retcode=0x%08x\n",
              fNvdecRegs[NVDEC_FALCON_DEBUGINFO >> 2],
              fNvdecRegs[NVDEC_RISCV_CPUCTL >> 2],
              fNvdecRegs[NVDEC_RISCV_BR_RETCODE >> 2]);

        fSyncptId = orinHost1xAllocateSyncpt(fChannelId);

        uint32_t probeOnly = 0u;
        PE_parse_boot_argn("orin-video-probe-only", &probeOnly, sizeof(probeOnly));
        if (probeOnly == 0u) {
            (void)resetAndBoot();
            initThiDirect();
            fThiDirect = orinHost1xCdmaHealthy() ? 0u : 1u;
        } else {
            fBooted = (uint32_t)NVDEC_RISCV_CPUCTL_ACTIVE_STATE(fNvdecRegs[NVDEC_RISCV_CPUCTL >> 2]);
            IOLog("OrinNvdec: probe-only mode, skipping RISC-V bootrom writes\n");
        }

        uint32_t avdCaps = 0u;
        if (PE_parse_boot_argn("orin-video-avd-caps", &avdCaps, sizeof(avdCaps)) && avdCaps != 0u) {
            publishAvdCapabilities();
        }
        setProperty("IOUserClientClass", "OrinNvdecUserClient");
        setProperty("OrinNvdecCarveoutBase", fCarveoutBase, 64);
        setProperty("OrinNvdecBooted", fBooted, 32);
        setProperty("OrinNvdecSmmuReady", fSmmuReady, 32);
        setProperty("OrinNvdecSyncptID", fSyncptId, 32);
        registerService();

        IOLog("OrinNvdec: RISC-V %s carveout=0x%llx sid=0x%x smmu=%u clk=%lld kHz syncpt=%u\n",
              fBooted ? "active" : "offline",
              (unsigned long long)fCarveoutBase,
              TEGRA234_SID_NVDEC,
              fSmmuReady,
              (long long)(fClockHz / 1000LL),
              fSyncptId);
        return true;
    }

    void stop(IOService *provider) override {
        if (fSemDesc)  { fSemDesc->complete(kIODirectionInOut); fSemDesc->release(); fSemDesc = nullptr; fSemVirt = nullptr; fSemIova = 0ULL; }
        if (fMcMap)    { fMcMap->release();    fMcMap = nullptr; }
        if (fNvdecMap) { fNvdecMap->release(); fNvdecMap = nullptr; }
        fBpmp.release();
        IOService::stop(provider);
    }

    bool resetAndBoot(bool forceCold = false) {
        if (!fNvdecRegs || fCarveoutBase == 0ULL) {
            fBooted = 0u;
            return false;
        }
        struct TegraMmioOps nvdecOps = { const_cast<uint32_t *>(fNvdecRegs),
                                         orin_video::mmioRead32, orin_video::mmioWrite32 };
        struct TegraNvdecPlatformOps plat = { this, bpmpResetCb, orin_video::delayUs };
        if (forceCold) {
            (void)bpmpResetCb(this);
            orin_video::delayUs(nullptr, 50u);
        }
        const int wasActive = tegra_nvdec_is_active(&nvdecOps);
        int rc = tegra_nvdec_boot_riscv(&nvdecOps, &plat, fCarveoutBase, 100000u);
        fBooted = (rc == 0) ? 1u : 0u;
        IOLog("OrinNvdec: boot_riscv force=%d was_active=%d rc=%d debuginfo=0x%08x cpuctl=0x%08x br_retcode=0x%08x\n",
              forceCold ? 1 : 0,
              wasActive,
              rc,
              fNvdecRegs[NVDEC_FALCON_DEBUGINFO >> 2],
              fNvdecRegs[NVDEC_RISCV_CPUCTL >> 2],
              fNvdecRegs[NVDEC_RISCV_BR_RETCODE >> 2]);
        return fBooted != 0u;
    }

    void fillCaps(OrinVideoCaps *caps) const {
        bzero(caps, sizeof(*caps));
        caps->abi_version   = ORIN_VIDEO_ABI_VERSION;
        caps->engine_class  = ORIN_CLASS_NVC7B0_NVDEC;
        caps->host1x_class  = TEGRA234_HOST1X_CLASS_NVDEC;
        caps->codecs_mask   = ORIN_VIDEO_CODEC_H264 | ORIN_VIDEO_CODEC_HEVC |
                              ORIN_VIDEO_CODEC_VP9  | ORIN_VIDEO_CODEC_AV1;
        caps->max_width     = 8192u;
        caps->max_height    = 8192u;
        caps->max_bit_depth = 10u;
        caps->clock_khz     = fClockHz > 0 ? (uint32_t)(fClockHz / 1000LL) : 998400u;
        caps->carveout_base = fCarveoutBase;
        caps->syncpt_id     = fSyncptId;
        caps->stream_id     = TEGRA234_SID_NVDEC;
        caps->engine_ready  = (fBooted && fSmmuReady) ? 1u : 0u;
    }

    void fillStatus(OrinVideoStatusResp *st) const {
        bzero(st, sizeof(*st));
        st->booted = fBooted;
        st->frames_submitted = fSubmitted;
        st->frames_completed = fCompleted;
        st->syncpt_value = orinHost1xReadSyncpt(fSyncptId);
        if (fNvdecRegs) {
            st->active = (uint32_t)NVDEC_RISCV_CPUCTL_ACTIVE_STATE(fNvdecRegs[NVDEC_RISCV_CPUCTL >> 2]);
            st->falcon_debuginfo = fNvdecRegs[NVDEC_FALCON_DEBUGINFO >> 2];
            st->riscv_cpuctl     = fNvdecRegs[NVDEC_RISCV_CPUCTL >> 2];
            st->riscv_br_retcode = fNvdecRegs[NVDEC_RISCV_BR_RETCODE >> 2];
        }
    }

    IOReturn submitGatherDirectThi(const uint32_t *words, uint32_t numWords,
                                   uint32_t incrs, OrinVideoSubmitResp *resp) {
        if (!fNvdecRegs || !fBooted || !words || numWords == 0u) {
            resp->status = -1;
            return kIOReturnNotReady;
        }
        struct TegraMmioOps ops = { const_cast<uint32_t *>(fNvdecRegs),
                                    orin_video::mmioRead32, orin_video::mmioWrite32 };
        uint32_t cpuctlPre = orin_video::mmioRead32(ops.ctx, NVDEC_RISCV_CPUCTL);
        const uint32_t idlePre   = orin_video::mmioRead32(ops.ctx, kFalconIdleState);
        const uint32_t irqPre    = orin_video::mmioRead32(ops.ctx, 0x1008u);
        if (irqPre != 0u) {
            orin_video::mmioWrite32(ops.ctx, 0x1004u, irqPre);
            orin_video::mmioWrite32(ops.ctx, kThiIntStatus, 0xffffffffu);
            IODelay(100u);
            cpuctlPre = orin_video::mmioRead32(ops.ctx, NVDEC_RISCV_CPUCTL);
            IOLog("OrinNvdec: cleared irq=0x%x -> cpuctl=0x%x irq=0x%x idle=0x%x\n",
                  irqPre, cpuctlPre,
                  orin_video::mmioRead32(ops.ctx, 0x1008u),
                  orin_video::mmioRead32(ops.ctx, kFalconIdleState));
        }
        if ((cpuctlPre & 0x20u) == 0u) {
            IOLog("OrinNvdec: direct-THI RISC-V parked (cpuctl=0x%x idle=0x%x irq=0x%x), force-rebooting\n",
                  cpuctlPre, idlePre, irqPre);
            if (!resetAndBoot(true)) {
                resp->status = -2;
                return kIOReturnNotReady;
            }
            orin_video::mmioWrite32(ops.ctx, kTfbifTranscfg, 0x20u);
            orin_video::mmioWrite32(ops.ctx, kThiStreamId0, TEGRA234_SID_NVDEC);
            orin_video::mmioWrite32(ops.ctx, kThiStreamId1, TEGRA234_SID_NVDEC);
            orin_video::mmioWrite32(ops.ctx, kThiMethodOff, kMthdActmonMask);
            orin_video::mmioWrite32(ops.ctx, kThiMethodData, 0x7u);
            orin_video::mmioWrite32(ops.ctx, kThiMethodOff, kMthdActmonBorps);
            orin_video::mmioWrite32(ops.ctx, kThiMethodData, 0x80u);
        } else {
            orin_video::mmioWrite32(ops.ctx, kTfbifTranscfg, 0x20u);
            orin_video::mmioWrite32(ops.ctx, kThiStreamId0, TEGRA234_SID_NVDEC);
            orin_video::mmioWrite32(ops.ctx, kThiStreamId1, TEGRA234_SID_NVDEC);
        }

        orin_video::mmioWrite32(ops.ctx, kThiIntStatus, 0xffffffffu);
        if (fSemVirt) {
            fSemVirt[0] = 0u;
            dcacheCleanInvRange(fSemVirt, 64u);
        }
        fLastStatusIova = 0ULL;
        fLastLumaIova = 0ULL;
        const uint32_t base = orinHost1xReadSyncpt(fSyncptId);
        uint32_t thiWrites = 0u;
        uint32_t spWrites = 0u;
        uint32_t pendingSp[4] = {};
        uint32_t pendingSpCount = 0u;
        uint32_t lastMthdByteOff = 0u;
        uint32_t i = 0u;
        auto emitThiMthd = [&](uint32_t mthdByteOff, uint32_t val) {
            orin_video::mmioWrite32(ops.ctx, kThiMethodOff, mthdByteOff >> 2);
            orin_video::mmioWrite32(ops.ctx, kThiMethodData, val);
            thiWrites += 2u;
        };
        auto recordMthd = [&](uint32_t reg, uint32_t val) {
            if (reg == kThiMethodOff) {
                lastMthdByteOff = val << 2;
            } else if (reg == kThiMethodData) {
                if (lastMthdByteOff == 0x0424u) {
                    fLastStatusIova = (uint64_t)val << 8;
                } else if (lastMthdByteOff == 0x0430u) {
                    fLastLumaIova = (uint64_t)val << 8;
                }
            }
        };
        while (i < numWords) {
            const uint32_t op = words[i++];
            const uint32_t opc = op >> 28;
            const uint32_t off = (op >> 16) & 0xfffu;
            if (opc == 1u) { /* INCR(off, count) */
                const uint32_t count = op & 0xffffu;
                for (uint32_t k = 0u; k < count && i < numWords; k++, i++) {
                    const uint32_t reg = (off + k) * 4u;
                    if (reg == kThiIncrSyncpt) {
                        if (pendingSpCount < 4u) pendingSp[pendingSpCount++] = words[i];
                    } else if (reg == kThiMethodOff || reg == kThiMethodData) {
                        uint32_t wval = words[i];
                        if (reg == kThiMethodData && lastMthdByteOff == 0x0300u) {
                            wval &= ~0x101u; /* direct-THI: clear NOTIFY_ENABLE | AWAKEN_ENABLE */
                        }
                        recordMthd(reg, wval);
                        orin_video::mmioWrite32(ops.ctx, reg, wval);
                        thiWrites++;
                    }
                }
            } else if (opc == 2u) { /* NONINCR(off, count) */
                const uint32_t count = op & 0xffffu;
                for (uint32_t k = 0u; k < count && i < numWords; k++, i++) {
                    const uint32_t reg = off * 4u;
                    if (reg == kThiIncrSyncpt) {
                        if (pendingSpCount < 4u) pendingSp[pendingSpCount++] = words[i];
                    } else if (reg == kThiMethodOff || reg == kThiMethodData) {
                        uint32_t wval = words[i];
                        if (reg == kThiMethodData && lastMthdByteOff == 0x0300u) {
                            wval &= ~0x101u; /* direct-THI: clear NOTIFY_ENABLE | AWAKEN_ENABLE */
                        }
                        recordMthd(reg, wval);
                        orin_video::mmioWrite32(ops.ctx, reg, wval);
                        thiWrites++;
                    }
                }
            } else if (opc == 4u) { /* IMM(off, val) */
                const uint32_t reg = off * 4u;
                const uint32_t val = op & 0xffffu;
                if (reg == kThiIncrSyncpt) {
                    if (pendingSpCount < 4u) pendingSp[pendingSpCount++] = val;
                }
            }
        }
        /* Append NVC7B0 hardware semaphore RELEASE before THI_INCR_SYNCPT (OP_DONE) */
        if (fSemIova != 0ULL) {
            emitThiMthd(0x0240u, (uint32_t)((fSemIova >> 32) & 0xffu));
            emitThiMthd(0x0244u, (uint32_t)(fSemIova & 0xffffffffULL));
            emitThiMthd(0x0248u, kSemSentinel);
            emitThiMthd(0x0304u, 0x0u); /* STRUCTURE_SIZE_ONE | OPERATION_RELEASE | 32BIT */
        }
        for (uint32_t k = 0u; k < pendingSpCount; k++) {
            orin_video::mmioWrite32(ops.ctx, kThiIncrSyncpt, pendingSp[k]);
            spWrites++;
        }
        const uint32_t fence = base + (spWrites ? spWrites : (incrs ? incrs : 1u));
        fSyncptFence = fence;
        resp->syncpt_id = fSyncptId;
        resp->syncpt_fence = fence;
        resp->status = 0;
        IOLog("OrinNvdec: direct-THI submitted sp=%u base=%u fence=%u words=%u thiW=%u spW=%u sem=0x%llx stat=0x%llx luma=0x%llx idle=0x%x int=0x%x dbg=0x%x\n",
              fSyncptId, base, fence, numWords, thiWrites, spWrites,
              (unsigned long long)fSemIova, (unsigned long long)fLastStatusIova, (unsigned long long)fLastLumaIova,
              orin_video::mmioRead32(ops.ctx, kFalconIdleState),
              orin_video::mmioRead32(ops.ctx, kThiIntStatus),
              orin_video::mmioRead32(ops.ctx, NVDEC_FALCON_DEBUGINFO));
        return kIOReturnSuccess;
    }

    IOReturn submitGather(uint64_t gatherIova, uint32_t numWords,
                          uint32_t incrs, OrinVideoSubmitResp *resp,
                          const uint32_t *gatherCpuWords = nullptr) {
        fSubmitted++;
        resp->syncpt_id = fSyncptId;
        if (!fBooted || !fSmmuReady || gatherIova == 0ULL || numWords == 0u) {
            resp->syncpt_fence = fSyncptFence;
            resp->status = -1;
            return kIOReturnNotReady;
        }
        if ((fThiDirect || !orinHost1xCdmaHealthy()) && gatherCpuWords) {
            return submitGatherDirectThi(gatherCpuWords, numWords, incrs, resp);
        }
        uint32_t fence = 0u;
        bool ok = orinHost1xSubmitGather(fChannelId,
                                         TEGRA234_HOST1X_CLASS_NVDEC,
                                         TEGRA234_SID_NVDEC,
                                         TEGRA_THI_STREAMID0,
                                         fSyncptId,
                                         gatherIova,
                                         numWords,
                                         incrs,
                                         &fence);
        if (!ok) {
            resp->status = -3;
            return kIOReturnIOError;
        }
        fSyncptFence = fence;
        resp->syncpt_fence = fence;
        resp->status = 0;
        return kIOReturnSuccess;
    }

    IOReturn waitSyncpt(uint32_t syncptId, uint32_t fence, uint32_t timeoutMs,
                        IOBufferMemoryDescriptor *statDesc = nullptr,
                        IOBufferMemoryDescriptor *lumaDesc = nullptr) {
        const uint32_t maxPolls = (timeoutMs ? timeoutMs : 1000u) * 20u;
        bool done = false;
        const char *doneBy = "syncpt";
        uint32_t *st = statDesc ? static_cast<uint32_t *>(statDesc->getBytesNoCopy()) : nullptr;
        uint32_t semVal = 0u;
        for (uint32_t p = 0u; p < maxPolls; p++) {
            uint32_t cur = orinHost1xReadSyncpt(syncptId);
            if ((int32_t)(cur - fence) >= 0) {
                done = true;
                doneBy = "syncpt";
                break;
            }
            if (fThiDirect && (p % 20u == 0u)) {
                if (fSemVirt) {
                    dcacheCleanInvRange(fSemVirt, 64u);
                    semVal = fSemVirt[0];
                    if (semVal == kSemSentinel) {
                        done = true;
                        doneBy = "semaphore";
                        break;
                    }
                }
                /* Wait up to 10ms for syncpt/semaphore before falling back to NvdecStatus */
                if (st && p >= 200u) {
                    dcacheCleanInvRange(st, 64u);
                    if (st[0] != 0u || st[1] != 0u || st[2] != 0u || st[3] != 0u) {
                        done = true;
                        doneBy = "status";
                        break;
                    }
                }
            }
            IODelay(50u);
        }
        if (fSemVirt) {
            dcacheCleanInvRange(fSemVirt, 64u);
            semVal = fSemVirt[0];
        }
        if (st) dcacheCleanInvRange(st, 256u);
        if (st) {
            IOLog("OrinNvdec: status mbs_ok=%u mbs_err=%u cycles=%u err=0x%x w4=0x%x w5=0x%x w6=0x%x w7=0x%x sem=0x%x\n",
                  st[0], st[1], st[2], st[3], st[4], st[5], st[6], st[7], semVal);
        }
        if (lumaDesc) {
            auto *lp = static_cast<const uint8_t *>(lumaDesc->getBytesNoCopy());
            size_t lsz = lumaDesc->getLength();
            if (lp && lsz > 0u) {
                size_t scan = (lsz < 32768u) ? lsz : 32768u;
                dcacheCleanInvRange(lp, scan);
                uint32_t nz = 0u, mn = 255u, mx = 0u;
                for (size_t i = 0u; i < scan; i++) {
                    uint8_t v = lp[i];
                    if (v != 0u) nz++;
                    if (v < mn) mn = v;
                    if (v > mx) mx = v;
                }
                IOLog("OrinNvdec: luma[0] scan=%zu nz=%u min=%u max=%u px=[%02x %02x %02x %02x %02x %02x %02x %02x]\n",
                      scan, nz, mn, mx,
                      lp[0], lp[1], lp[2], lp[3], lp[4], lp[5], lp[6], lp[7]);
            }
        }
        if (done) {
            fCompleted++;
            IOLog("OrinNvdec: waitSyncpt OK by=%s sp=%u fence=%u cur=%u sem=0x%x idle=0x%x int=0x%x irq=0x%x cpuctl=0x%x\n",
                  doneBy, syncptId, fence, orinHost1xReadSyncpt(syncptId), semVal,
                  fNvdecRegs ? fNvdecRegs[kFalconIdleState >> 2] : 0u,
                  fNvdecRegs ? fNvdecRegs[kThiIntStatus >> 2] : 0u,
                  fNvdecRegs ? fNvdecRegs[0x1008u >> 2] : 0u,
                  fNvdecRegs ? fNvdecRegs[NVDEC_RISCV_CPUCTL >> 2] : 0u);
            if (fThiDirect && fNvdecRegs) {
                uint32_t irq = fNvdecRegs[0x1008u >> 2];
                if (irq != 0u) fNvdecRegs[0x1004u >> 2] = irq;
                fNvdecRegs[kThiIntStatus >> 2] = 0xffffffffu;
            }
            return kIOReturnSuccess;
        }
        IOLog("OrinNvdec: waitSyncpt TIMEOUT sp=%u fence=%u cur=%u sem=0x%x sp_err=0x%x timeout_ms=%u idle=0x%x int=0x%x dbg=0x%x cpuctl=0x%x br=0x%x thi=%u\n",
              syncptId, fence, orinHost1xReadSyncpt(syncptId), semVal,
              fNvdecRegs ? fNvdecRegs[kThiIncrSyncptErr >> 2] : 0u,
              timeoutMs,
              fNvdecRegs ? fNvdecRegs[kFalconIdleState >> 2] : 0u,
              fNvdecRegs ? fNvdecRegs[kThiIntStatus >> 2] : 0u,
              fNvdecRegs ? fNvdecRegs[NVDEC_FALCON_DEBUGINFO >> 2] : 0u,
              fNvdecRegs ? fNvdecRegs[NVDEC_RISCV_CPUCTL >> 2] : 0u,
              fNvdecRegs ? fNvdecRegs[NVDEC_RISCV_BR_RETCODE >> 2] : 0u,
              fThiDirect);
        if (!fThiDirect) {
            orinHost1xDumpChannel(fChannelId, syncptId, fence);
        }
        return kIOReturnTimeout;
    }

    uint64_t lastStatusIova() const { return fLastStatusIova; }
    uint64_t lastLumaIova() const { return fLastLumaIova; }

    static void flushUserBuf(IOBufferMemoryDescriptor *desc) {
        if (!desc) return;
        if (void *p = desc->getBytesNoCopy()) {
            dcacheCleanInvRange(p, desc->getLength());
        }
    }
};

OSDefineMetaClassAndStructors(OrinNvdec, IOService)
OSDefineMetaClassAndStructors(OrinNvdecUserClient, IOUserClient)

const IOExternalMethodDispatch OrinNvdecUserClient::sMethods[ORIN_VIDEO_SEL_COUNT] = {
    [ORIN_VIDEO_SEL_GET_CAPS]         = { sGetCaps,     0, 0, 0, sizeof(OrinVideoCaps) },
    [ORIN_VIDEO_SEL_ALLOC_BUFFER]     = { sAllocBuf,    0, sizeof(OrinVideoAllocReq), 0, sizeof(OrinVideoAllocResp) },
    [ORIN_VIDEO_SEL_FREE_BUFFER]      = { sFreeBuf,     1, 0, 0, 0 },
    [ORIN_VIDEO_SEL_IMPORT_IOSURFACE] = { nullptr,      0, sizeof(OrinVideoImportIOSurfaceReq), 0, sizeof(OrinVideoAllocResp) },
    [ORIN_VIDEO_SEL_SUBMIT_GATHER]    = { sSubmit,      0, sizeof(OrinVideoSubmitReq), 0, sizeof(OrinVideoSubmitResp) },
    [ORIN_VIDEO_SEL_WAIT_SYNCPT]      = { sWaitSyncpt,  0, sizeof(OrinVideoWaitReq), 0, 0 },
    [ORIN_VIDEO_SEL_GET_STATUS]       = { sGetStatus,   0, 0, 0, sizeof(OrinVideoStatusResp) },
    [ORIN_VIDEO_SEL_RESET_ENGINE]     = { sResetEngine, 0, 0, 0, 0 },
};

bool OrinNvdecUserClient::start(IOService *provider) {
    fOwner = OSDynamicCast(OrinNvdec, provider);
    return fOwner && IOUserClient::start(provider);
}

void OrinNvdecUserClient::stop(IOService *provider) {
    for (auto &b : fBufs) {
        if (b.userMap) { b.userMap->release(); b.userMap = nullptr; }
        if (b.desc)    { b.desc->complete(); b.desc->release(); b.desc = nullptr; }
    }
    fOwner = nullptr;
    IOUserClient::stop(provider);
}

IOReturn OrinNvdecUserClient::externalMethod(uint32_t selector,
                                             IOExternalMethodArguments *args,
                                             IOExternalMethodDispatch *,
                                             OSObject *,
                                             void *) {
    if (selector >= ORIN_VIDEO_SEL_COUNT || !sMethods[selector].function) {
        return kIOReturnUnsupported;
    }
    return IOUserClient::externalMethod(selector, args,
                                        const_cast<IOExternalMethodDispatch *>(&sMethods[selector]),
                                        this, nullptr);
}

IOReturn OrinNvdecUserClient::sGetCaps(OSObject *target, void *, IOExternalMethodArguments *args) {
    auto *uc = static_cast<OrinNvdecUserClient *>(target);
    if (!uc || !uc->fOwner || !args->structureOutput) return kIOReturnBadArgument;
    uc->fOwner->fillCaps(static_cast<OrinVideoCaps *>(args->structureOutput));
    args->structureOutputSize = sizeof(OrinVideoCaps);
    return kIOReturnSuccess;
}

IOReturn OrinNvdecUserClient::sAllocBuf(OSObject *target, void *, IOExternalMethodArguments *args) {
    auto *uc = static_cast<OrinNvdecUserClient *>(target);
    auto *req = static_cast<const OrinVideoAllocReq *>(args->structureInput);
    auto *resp = static_cast<OrinVideoAllocResp *>(args->structureOutput);
    if (!uc || !req || !resp || req->size == 0 || req->size > (256ULL << 20)) return kIOReturnBadArgument;
    for (auto &b : uc->fBufs) {
        if (!b.desc) {
            auto *desc = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
                kernel_task, (IOOptionBits)kIODirectionInOut | (IOOptionBits)kIOMemoryPhysicallyContiguous, req->size, 0xffffffffffULL);
            if (!desc) return kIOReturnNoMemory;
            if (desc->prepare() != kIOReturnSuccess) {
                desc->release();
                return kIOReturnNoMemory;
            }
            IOMemoryMap *umap = nullptr;
            uint64_t uaddr = 0ULL;
            if (uc->fTask) {
                umap = desc->createMappingInTask(uc->fTask, 0, kIOMapAnywhere | kIOMapDefaultCache);
                if (umap) {
                    uaddr = umap->getAddress();
                }
            }
            b.handle = uc->fNextHandle++;
            b.iova = desc->getPhysicalSegment(0, nullptr, kIOMemoryMapperNone);
            b.size = req->size;
            b.userAddr = uaddr;
            b.desc = desc;
            b.userMap = umap;
            resp->handle = b.handle;
            resp->iova = b.iova;
            resp->size = b.size;
            resp->user_addr = b.userAddr;
            args->structureOutputSize = sizeof(*resp);
            return kIOReturnSuccess;
        }
    }
    return kIOReturnNoResources;
}

IOReturn OrinNvdecUserClient::sFreeBuf(OSObject *target, void *, IOExternalMethodArguments *args) {
    auto *uc = static_cast<OrinNvdecUserClient *>(target);
    BufEntry *b = uc ? uc->findBuf(args->scalarInput[0]) : nullptr;
    if (!b) return kIOReturnNotFound;
    if (b->userMap) { b->userMap->release(); b->userMap = nullptr; }
    b->desc->complete();
    b->desc->release();
    *b = {};
    return kIOReturnSuccess;
}

IOReturn OrinNvdecUserClient::sSubmit(OSObject *target, void *, IOExternalMethodArguments *args) {
    auto *uc = static_cast<OrinNvdecUserClient *>(target);
    auto *req = static_cast<const OrinVideoSubmitReq *>(args->structureInput);
    auto *resp = static_cast<OrinVideoSubmitResp *>(args->structureOutput);
    if (!uc || !uc->fOwner || !req || !resp) return kIOReturnBadArgument;
    BufEntry *b = uc->findBuf(req->cmdbuf_handle);
    if (!b || (uint64_t)req->cmdbuf_offset + (uint64_t)req->num_words * 4ULL > b->size) {
        return kIOReturnBadArgument;
    }
    /* Flush all client DMA buffers so NVDEC sees coherent RAM before EXECUTE */
    for (auto &e : uc->fBufs) {
        if (e.desc) OrinNvdec::flushUserBuf(e.desc);
    }
    const auto *cpuWords = reinterpret_cast<const uint32_t *>(
        static_cast<const uint8_t *>(b->desc->getBytesNoCopy()) + req->cmdbuf_offset);
    args->structureOutputSize = sizeof(*resp);
    return uc->fOwner->submitGather(b->iova + req->cmdbuf_offset,
                                    req->num_words, req->syncpt_incrs, resp, cpuWords);
}

IOReturn OrinNvdecUserClient::sWaitSyncpt(OSObject *target, void *, IOExternalMethodArguments *args) {
    auto *uc = static_cast<OrinNvdecUserClient *>(target);
    auto *req = static_cast<const OrinVideoWaitReq *>(args->structureInput);
    if (!uc || !uc->fOwner || !req) return kIOReturnBadArgument;
    IOBufferMemoryDescriptor *statDesc = nullptr;
    IOBufferMemoryDescriptor *lumaDesc = nullptr;
    const uint64_t statIova = uc->fOwner->lastStatusIova();
    const uint64_t lumaIova = uc->fOwner->lastLumaIova();
    for (auto &e : uc->fBufs) {
        if (!e.desc) continue;
        if (statIova != 0ULL && e.iova == statIova) statDesc = e.desc;
        if (lumaIova != 0ULL && e.iova == lumaIova) lumaDesc = e.desc;
    }
    return uc->fOwner->waitSyncpt(req->syncpt_id, req->threshold, req->timeout_ms, statDesc, lumaDesc);
}

IOReturn OrinNvdecUserClient::sGetStatus(OSObject *target, void *, IOExternalMethodArguments *args) {
    auto *uc = static_cast<OrinNvdecUserClient *>(target);
    if (!uc || !uc->fOwner || !args->structureOutput) return kIOReturnBadArgument;
    uc->fOwner->fillStatus(static_cast<OrinVideoStatusResp *>(args->structureOutput));
    args->structureOutputSize = sizeof(OrinVideoStatusResp);
    return kIOReturnSuccess;
}

IOReturn OrinNvdecUserClient::sResetEngine(OSObject *target, void *, IOExternalMethodArguments *) {
    auto *uc = static_cast<OrinNvdecUserClient *>(target);
    if (!uc || !uc->fOwner) return kIOReturnBadArgument;
    return uc->fOwner->resetAndBoot() ? kIOReturnSuccess : kIOReturnIOError;
}

extern "C" bool orinNvdecCreateAndStart(IOService *provider) {
    auto *svc = new OrinNvdec();
    if (!svc || !svc->init()) { if (svc) svc->release(); return false; }
    if (provider && !svc->attach(provider)) { svc->release(); return false; }
    if (!svc->start(provider)) {
        if (provider) svc->detach(provider);
        svc->release();
        return false;
    }
    return true;
}

#endif /* KERNEL && __APPLE__ */
