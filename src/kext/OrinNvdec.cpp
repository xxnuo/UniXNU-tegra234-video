/*
 * OrinNvdec - IOKit driver + IOUserClient for Tegra234 NVDEC@15480000 (NVC7B0)
 *
 * Full Phase 3 bring-up:
 *   - BPMP: PD 0x17 ON -> clk 0x53 (nvdec, 998.4 MHz) + clk 0x28 (fuse) + clk 0x9a (tsec_pka) -> rst 0x2c deassert
 *   - SMMU-500: dual-instance smmu_niso1 (0x08000000 + 0x07000000) SID 0x29 Stage-1 4K-page CB
 *     (gated on `orin-video-smmu-stage1=1`, with clean dual-instance bypass fallback)
 *   - RISC-V bootrom: MC@0x02c10c0c carveout read + BL/OS two-stage boot (with ACTIVE_STATE fast path;
 *     zero legacy Falcon 0x104c PRI-faulting reads)
 *   - IOUserClient: pageable 4K Stage-1 or contiguous DMA buffer alloc + createMappingInTask user VA,
 *     serialized OrinHost1x CDMA gather submit + low-CPU syncpt wait (200 us spin + IOSleep(1))
 *   - Publishes NativeSandboxGrantProcess + optional `orin-video-avd-caps=1` IOAVD capabilities
 */

#if defined(KERNEL) && defined(__APPLE__)

#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSArray.h>
#include <pexpert/pexpert.h>

#include "NvdecClc7b0.h"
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
    OrinNvdec *fOwner   = nullptr;
    task_t     fTask    = nullptr;
    IOLock    *fBufLock = nullptr;

    struct BufEntry {
        uint64_t handle;
        uint64_t iova;
        uint64_t phys;
        uint64_t physSeg0Len;
        uint64_t size;
        uint64_t mappedBytes;
        uint64_t userAddr;
        bool     stage1Mapped;
        IOBufferMemoryDescriptor *desc;
        IOMemoryMap *userMap;
        IOMemoryMap *kernMap;
    };
    static constexpr uint32_t kMaxBufs = 128u;
    BufEntry fBufs[kMaxBufs] = {};
    uint64_t fNextHandle = 1ULL;
    uint64_t fClientStatusIova = 0ULL;
    uint64_t fClientLumaIova   = 0ULL;

    BufEntry *findBufLocked(uint64_t handle) {
        for (auto &b : fBufs) {
            if (b.desc && b.handle == handle) return &b;
        }
        return nullptr;
    }

    static void *bufKernelPtr(const BufEntry &b) {
        if (!b.desc) return nullptr;
        if (void *p = b.desc->getBytesNoCopy()) return p;
        return b.kernMap ? reinterpret_cast<void *>(b.kernMap->getAddress()) : nullptr;
    }

    void releaseBufLocked(BufEntry &b);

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
    orin_video::Niso1Stage1Domain fStage1Smmu;
    IOLock *fSubmitLock    = nullptr;
    IOMemoryMap *fNvdecMap = nullptr;
    IOMemoryMap *fMcMap    = nullptr;
    volatile uint32_t *fNvdecRegs = nullptr;
    volatile uint32_t *fMcRegs    = nullptr;
    uint64_t fCarveoutBase = 0ULL;
    int64_t  fClockHz      = 0;
    uint32_t fBooted       = 0u;
    uint32_t fSmmuReady    = 0u;
    uint32_t fStage1Active = 0u;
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
    static constexpr uint32_t kTfbifTranscfg    = 0x2c44u;
    static constexpr uint32_t kMthdActmonMask   = 0x00cau;
    static constexpr uint32_t kMthdActmonBorps  = 0x00cbu;
    static constexpr uint32_t kSemSentinel      = 0x5a5a1234u;
    /* NOTE: Never read legacy Falcon 0x104c (FALCON_IDLESTATE) in NVRISCV mode:
     * it triggers PRI errors (0xbadf5620/0xbadf5720) on Tegra234 NVDEC. */

    uint32_t fThiDirect       = 0u;
    uint64_t fLastStatusIova  = 0ULL;
    uint64_t fLastLumaIova    = 0ULL;
    IOBufferMemoryDescriptor *fSemDesc = nullptr;
    uint32_t *fSemVirt        = nullptr;
    uint64_t fSemIova         = 0ULL;
    uint64_t fSemMappedBytes  = 0ULL;
    bool     fSemStage1Mapped = false;

    static OrinNvdec *sInstance;

    void configureEngineRegsLocked() {
        if (!fNvdecRegs || !fBooted) return;
        struct TegraMmioOps ops = { const_cast<uint32_t *>(fNvdecRegs),
                                    orin_video::mmioRead32, orin_video::mmioWrite32 };
        /* Match linux-nv-oot/drivers/gpu/drm/tegra/util.c: TRANSCFG_ATT(1,FALCON)|ATT(0,HW)=0x20 */
        orin_video::mmioWrite32(ops.ctx, kTfbifTranscfg, 0x20u);
        orin_video::mmioWrite32(ops.ctx, kThiStreamId0, TEGRA234_SID_NVDEC);
        orin_video::mmioWrite32(ops.ctx, kThiStreamId1, TEGRA234_SID_NVDEC);
        /* Clear any stale THI interrupt status */
        orin_video::mmioWrite32(ops.ctx, kThiIntStatus, 0xffffffffu);
        /* Match nvdec.c:566 actmon method init */
        orin_video::mmioWrite32(ops.ctx, kThiMethodOff, kMthdActmonMask);
        orin_video::mmioWrite32(ops.ctx, kThiMethodData, 0x7u);
        orin_video::mmioWrite32(ops.ctx, kThiMethodOff, kMthdActmonBorps);
        orin_video::mmioWrite32(ops.ctx, kThiMethodData, 0x80u);

        if (!fSemDesc) {
            fSemDesc = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
                kernel_task,
                (IOOptionBits)kIODirectionInOut | (IOOptionBits)kIOMemoryMapperNone |
                (IOOptionBits)kIOMemoryPhysicallyContiguous,
                16384u, 0x000000ffffffc000ULL);
            if (fSemDesc && fSemDesc->prepare(kIODirectionInOut) == kIOReturnSuccess) {
                fSemVirt = static_cast<uint32_t *>(fSemDesc->getBytesNoCopy());
                if (fStage1Active &&
                    fStage1Smmu.mapDescriptor(fSemDesc, 16384u, &fSemIova, &fSemMappedBytes)) {
                    fSemStage1Mapped = true;
                } else {
                    fSemIova = fSemDesc->getPhysicalSegment(0, nullptr, kIOMemoryMapperNone);
                }
                if (fSemVirt) {
                    fSemVirt[0] = 0u;
                    orin_video::dcacheCleanInvRange(fSemVirt, 64u);
                }
            }
        }

        /* Only run direct-THI syncpt poke if Host1x CDMA is unavailable */
        if (!orinHost1xCdmaHealthy()) {
            orinHost1xDisableSyncptProt();
            const uint32_t spPre = orinHost1xReadSyncpt(fSyncptId);
            orin_video::mmioWrite32(ops.ctx, kThiIncrSyncpt, host1x_op_incr_syncpt_val(0u, fSyncptId));
            IODelay(100u);
            const uint32_t spPost = orinHost1xReadSyncpt(fSyncptId);
            IOLog("OrinNvdec: thi_selftest sp=%u (%u->%u) ok=%u sp_err=0x%x sid0=0x%x sid1=0x%x int=0x%x\n",
                  fSyncptId, spPre, spPost, (spPost > spPre) ? 1u : 0u,
                  orin_video::mmioRead32(ops.ctx, kThiIncrSyncptErr),
                  orin_video::mmioRead32(ops.ctx, kThiStreamId0),
                  orin_video::mmioRead32(ops.ctx, kThiStreamId1),
                  orin_video::mmioRead32(ops.ctx, kThiIntStatus));
        }
    }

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

    bool resetAndBootLocked(bool forceCold) {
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
        if (fBooted) {
            configureEngineRegsLocked();
        }
        IOLog("OrinNvdec: boot_riscv force=%d was_active=%d rc=%d debuginfo=0x%08x cpuctl=0x%08x br_retcode=0x%08x\n",
              forceCold ? 1 : 0,
              wasActive,
              rc,
              fNvdecRegs[NVDEC_FALCON_DEBUGINFO >> 2],
              fNvdecRegs[NVDEC_RISCV_CPUCTL >> 2],
              fNvdecRegs[NVDEC_RISCV_BR_RETCODE >> 2]);
        return fBooted != 0u;
    }

    IOReturn submitGatherDirectThiLocked(const uint32_t *words, uint32_t numWords,
                                         uint32_t incrs, OrinVideoSubmitResp *resp) {
        if (!fNvdecRegs || !fBooted || !words || numWords == 0u) {
            resp->status = -1;
            return kIOReturnNotReady;
        }
        struct TegraMmioOps ops = { const_cast<uint32_t *>(fNvdecRegs),
                                    orin_video::mmioRead32, orin_video::mmioWrite32 };
        uint32_t cpuctlPre = orin_video::mmioRead32(ops.ctx, NVDEC_RISCV_CPUCTL);
        uint32_t thiIntPre = orin_video::mmioRead32(ops.ctx, kThiIntStatus);
        if (thiIntPre != 0u) {
            orin_video::mmioWrite32(ops.ctx, kThiIntStatus, 0xffffffffu);
            IODelay(20u);
            cpuctlPre = orin_video::mmioRead32(ops.ctx, NVDEC_RISCV_CPUCTL);
        }
        if (NVDEC_RISCV_CPUCTL_ACTIVE_STATE(cpuctlPre) == 0u) {
            IOLog("OrinNvdec: direct-THI RISC-V inactive (cpuctl=0x%x int=0x%x), force-rebooting\n",
                  cpuctlPre, thiIntPre);
            if (!resetAndBootLocked(true)) {
                resp->status = -2;
                return kIOReturnNotReady;
            }
        } else {
            orin_video::mmioWrite32(ops.ctx, kTfbifTranscfg, 0x20u);
            orin_video::mmioWrite32(ops.ctx, kThiStreamId0, TEGRA234_SID_NVDEC);
            orin_video::mmioWrite32(ops.ctx, kThiStreamId1, TEGRA234_SID_NVDEC);
        }

        orin_video::mmioWrite32(ops.ctx, kThiIntStatus, 0xffffffffu);
        if (fSemVirt) {
            fSemVirt[0] = 0u;
            orin_video::dcacheCleanInvRange(fSemVirt, 64u);
        }
        fLastStatusIova = 0ULL;
        fLastLumaIova = 0ULL;
        const uint32_t base = orinHost1xReadSyncpt(fSyncptId);
        uint32_t thiWrites = 0u;
        uint32_t spWrites = 0u;
        uint32_t pendingSp[4] = {};
        uint32_t pendingSpCount = 0u;
        uint32_t lastMthdByteOff = 0u;
        bool gatherHasSem = false;
        uint32_t i = 0u;

        auto emitThiMthd = [&](uint32_t mthdByteOff, uint32_t val) {
            orin_video::mmioWrite32(ops.ctx, kThiMethodOff, mthdByteOff >> 2);
            orin_video::mmioWrite32(ops.ctx, kThiMethodData, val);
            thiWrites += 2u;
        };
        auto handleThiWord = [&](uint32_t reg, uint32_t wval) {
            if (reg == kThiMethodOff) {
                lastMthdByteOff = wval << 2;
                if (lastMthdByteOff == NVC7B0_SEMAPHORE_A) {
                    gatherHasSem = true;
                }
                if (lastMthdByteOff == NVC7B0_EXECUTE && !gatherHasSem && fSemIova != 0ULL) {
                    /* Ensure SEMAPHORE_A/B/C are latched strictly BEFORE EXECUTE */
                    emitThiMthd(NVC7B0_SEMAPHORE_A, (uint32_t)((fSemIova >> 32) & 0xffu));
                    emitThiMthd(NVC7B0_SEMAPHORE_B, (uint32_t)(fSemIova & 0xffffffffULL));
                    emitThiMthd(NVC7B0_SEMAPHORE_C, kSemSentinel);
                }
                orin_video::mmioWrite32(ops.ctx, kThiMethodOff, wval);
                thiWrites++;
            } else if (reg == kThiMethodData) {
                if (lastMthdByteOff == NVC7B0_SET_NVDEC_STATUS_OFFSET) {
                    fLastStatusIova = (uint64_t)wval << 8;
                } else if (lastMthdByteOff == NVC7B0_SET_PICTURE_LUMA_OFFSET(0u)) {
                    fLastLumaIova = (uint64_t)wval << 8;
                } else if (lastMthdByteOff == NVC7B0_EXECUTE) {
                    /* Clear AWAKEN_ENABLE so THI_INT_STATUS=0x1 never stalls frame 2 */
                    wval &= ~NVC7B0_EXECUTE_AWAKEN_ENABLE;
                    if (gatherHasSem || fSemIova != 0ULL) {
                        wval |= NVC7B0_EXECUTE_NOTIFY_ENABLE;
                    }
                }
                orin_video::mmioWrite32(ops.ctx, kThiMethodData, wval);
                thiWrites++;
                if (lastMthdByteOff == NVC7B0_EXECUTE && !gatherHasSem && fSemIova != 0ULL) {
                    emitThiMthd(NVC7B0_SEMAPHORE_D, NVC7B0_SEMAPHORE_D_RELEASE_32BIT);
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
                        handleThiWord(reg, words[i]);
                    }
                }
            } else if (opc == 2u) { /* NONINCR(off, count) */
                const uint32_t count = op & 0xffffu;
                for (uint32_t k = 0u; k < count && i < numWords; k++, i++) {
                    const uint32_t reg = off * 4u;
                    if (reg == kThiIncrSyncpt) {
                        if (pendingSpCount < 4u) pendingSp[pendingSpCount++] = words[i];
                    } else if (reg == kThiMethodOff || reg == kThiMethodData) {
                        handleThiWord(reg, words[i]);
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
        for (uint32_t k = 0u; k < pendingSpCount; k++) {
            orin_video::mmioWrite32(ops.ctx, kThiIncrSyncpt, pendingSp[k]);
            spWrites++;
        }
        const uint32_t fence = base + (spWrites ? spWrites : (incrs ? incrs : 1u));
        fSyncptFence = fence;
        resp->syncpt_id = fSyncptId;
        resp->syncpt_fence = fence;
        resp->status = 0;
        if (__atomic_load_n(&fSubmitted, __ATOMIC_RELAXED) <= 5ULL) {
            IOLog("OrinNvdec: direct-THI submitted sp=%u base=%u fence=%u words=%u thiW=%u spW=%u sem=0x%llx stat=0x%llx luma=0x%llx int=0x%x dbg=0x%x\n",
                  fSyncptId, base, fence, numWords, thiWrites, spWrites,
                  (unsigned long long)fSemIova, (unsigned long long)fLastStatusIova, (unsigned long long)fLastLumaIova,
                  orin_video::mmioRead32(ops.ctx, kThiIntStatus),
                  orin_video::mmioRead32(ops.ctx, NVDEC_FALCON_DEBUGINFO));
        }
        return kIOReturnSuccess;
    }

public:
    static OrinNvdec *shared() { return sInstance; }
    bool isEngineReady() const { return fBooted != 0u && fSmmuReady != 0u; }
    bool isStage1Active() const { return fStage1Active != 0u; }

    bool mapStage1Buffer(IOMemoryDescriptor *desc, uint64_t bytes,
                         uint64_t *outIova, uint64_t *outMappedBytes) {
        return fStage1Active && fStage1Smmu.mapDescriptor(desc, bytes, outIova, outMappedBytes);
    }

    void unmapStage1Buffer(uint64_t iova, uint64_t mappedBytes) {
        if (fStage1Active) {
            fStage1Smmu.unmapIova(iova, mappedBytes);
        }
    }

    bool start(IOService *provider) override {
        uint32_t enabled = 0u;
        if (!PE_parse_boot_argn("orin-video", &enabled, sizeof(enabled)) || enabled == 0u) {
            return false;
        }
        if (!IOService::start(provider)) {
            return false;
        }
        fSubmitLock = IOLockAlloc();
        if (!fSubmitLock) {
            stop(provider);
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

        /* Optional Stage-1 4K-page Context Bank on dual-instance smmu_niso1 (0x08000000 + 0x07000000)
         * for non-contiguous kIOMemoryPageable 4K DPB buffers; clean dual-instance bypass fallback. */
        uint32_t stage1 = 0u;
        PE_parse_boot_argn("orin-video-smmu-stage1", &stage1, sizeof(stage1));
        if (stage1 != 0u && fStage1Smmu.init(TEGRA234_SID_NVDEC, 0x0129u, "OrinNvdec")) {
            fStage1Active = 1u;
            fSmmuReady = 1u;
        } else {
            if (stage1 != 0u) {
                IOLog("OrinNvdec: Stage-1 CB unavailable; falling back to dual-instance smmu_niso1 bypass\n");
            }
            fStage1Active = 0u;
            fSmmuReady = orin_video::verifyOrBypassSmmuNiso1(TEGRA234_SID_NVDEC, "OrinNvdec") ? 1u : 0u;
        }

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
            (void)resetAndBootLocked(false);
            fThiDirect = orinHost1xCdmaHealthy() ? 0u : 1u;
        } else {
            fBooted = (uint32_t)NVDEC_RISCV_CPUCTL_ACTIVE_STATE(fNvdecRegs[NVDEC_RISCV_CPUCTL >> 2]);
            IOLog("OrinNvdec: probe-only mode, skipping RISC-V bootrom writes\n");
        }

        uint32_t avdCaps = 0u;
        if (PE_parse_boot_argn("orin-video-avd-caps", &avdCaps, sizeof(avdCaps)) && avdCaps != 0u) {
            publishAvdCapabilities();
        }
        setProperty("NativeSandboxGrantProcess",
                    "orin-vdec-cli,orin_vdec_cli,orin-vt-test,orin_vt_test,"
                    "VTDecoderXPCService,VTEncoderXPCService,Safari,"
                    "com.apple.WebKit.GPU,com.apple.WebKit.WebContent,"
                    "QuickTime Player,QuickLookUIService,QuickLookThumbnailing,"
                    "QuickLookSatellite,Preview,Photos,Finder,WindowServer,"
                    "WallpaperVideoExtension,WallpaperAerialsExtension,"
                    "mediaanalysisd,photoanalysisd,avconferenced,mediaremoted,"
                    "replayd,ffmpeg,ffplay,mpv,VLC,IINA");
        setProperty("IOUserClientClass", "OrinNvdecUserClient");
        setProperty("OrinNvdecCarveoutBase", fCarveoutBase, 64);
        setProperty("OrinNvdecBooted", fBooted, 32);
        setProperty("OrinNvdecSmmuReady", fSmmuReady, 32);
        setProperty("OrinNvdecSmmuStage1", fStage1Active, 32);
        setProperty("OrinNvdecSyncptID", fSyncptId, 32);
        sInstance = this;
        registerService();

        IOLog("OrinNvdec: RISC-V %s carveout=0x%llx sid=0x%x smmu=%u stage1=%u cdma=%u clk=%lld kHz syncpt=%u\n",
              fBooted ? "active" : "offline",
              (unsigned long long)fCarveoutBase,
              TEGRA234_SID_NVDEC,
              fSmmuReady,
              fStage1Active,
              fThiDirect ? 0u : 1u,
              (long long)(fClockHz / 1000LL),
              fSyncptId);
        return true;
    }

    void stop(IOService *provider) override {
        if (sInstance == this) {
            sInstance = nullptr;
        }
        if (fSemDesc) {
            if (fSemStage1Mapped) {
                fStage1Smmu.unmapIova(fSemIova, fSemMappedBytes);
                fSemStage1Mapped = false;
            }
            fSemDesc->complete(kIODirectionInOut);
            fSemDesc->release();
            fSemDesc = nullptr;
            fSemVirt = nullptr;
            fSemIova = 0ULL;
            fSemMappedBytes = 0ULL;
        }
        fStage1Smmu.release();
        fStage1Active = 0u;
        if (fMcMap)    { fMcMap->release();    fMcMap = nullptr; }
        if (fNvdecMap) { fNvdecMap->release(); fNvdecMap = nullptr; }
        fBpmp.release();
        if (fSubmitLock) { IOLockFree(fSubmitLock); fSubmitLock = nullptr; }
        IOService::stop(provider);
    }

    bool resetAndBoot(bool forceCold = false) {
        if (!fSubmitLock) {
            return resetAndBootLocked(forceCold);
        }
        IOLockLock(fSubmitLock);
        bool ok = resetAndBootLocked(forceCold);
        IOLockUnlock(fSubmitLock);
        return ok;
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
        st->frames_submitted = __atomic_load_n(&fSubmitted, __ATOMIC_RELAXED);
        st->frames_completed = __atomic_load_n(&fCompleted, __ATOMIC_RELAXED);
        st->syncpt_value = orinHost1xReadSyncpt(fSyncptId);
        if (fNvdecRegs) {
            st->active = (uint32_t)NVDEC_RISCV_CPUCTL_ACTIVE_STATE(fNvdecRegs[NVDEC_RISCV_CPUCTL >> 2]);
            st->falcon_debuginfo = fNvdecRegs[NVDEC_FALCON_DEBUGINFO >> 2];
            st->riscv_cpuctl     = fNvdecRegs[NVDEC_RISCV_CPUCTL >> 2];
            st->riscv_br_retcode = fNvdecRegs[NVDEC_RISCV_BR_RETCODE >> 2];
        }
    }

    IOReturn submitGather(uint64_t gatherPhysOrIova, uint32_t numWords,
                          uint32_t incrs, OrinVideoSubmitResp *resp,
                          const uint32_t *gatherCpuWords = nullptr) {
        if (!fSubmitLock) {
            resp->status = -1;
            return kIOReturnNotReady;
        }
        IOLockLock(fSubmitLock);
        __atomic_fetch_add(&fSubmitted, 1ULL, __ATOMIC_RELAXED);
        resp->syncpt_id = fSyncptId;
        if (!fBooted || !fSmmuReady || gatherPhysOrIova == 0ULL || numWords == 0u) {
            resp->syncpt_fence = fSyncptFence;
            resp->status = -1;
            IOLockUnlock(fSubmitLock);
            return kIOReturnNotReady;
        }
        if ((fThiDirect || !orinHost1xCdmaHealthy()) && gatherCpuWords) {
            IOReturn rc = submitGatherDirectThiLocked(gatherCpuWords, numWords, incrs, resp);
            IOLockUnlock(fSubmitLock);
            return rc;
        }
        uint32_t fence = 0u;
        bool ok = orinHost1xSubmitGather(fChannelId,
                                         TEGRA234_HOST1X_CLASS_NVDEC,
                                         TEGRA234_SID_NVDEC,
                                         TEGRA_THI_STREAMID0,
                                         fSyncptId,
                                         gatherPhysOrIova,
                                         numWords,
                                         incrs,
                                         &fence);
        if (!ok) {
            resp->status = -3;
            IOLockUnlock(fSubmitLock);
            return kIOReturnIOError;
        }
        fSyncptFence = fence;
        resp->syncpt_fence = fence;
        resp->status = 0;
        IOLockUnlock(fSubmitLock);
        return kIOReturnSuccess;
    }

    IOReturn waitSyncpt(uint32_t syncptId, uint32_t fence, uint32_t timeoutMs,
                        void *statVirt = nullptr, size_t statBytes = 0u,
                        const void *lumaVirt = nullptr, size_t lumaBytes = 0u) {
        if (!fSubmitLock) {
            return kIOReturnNotReady;
        }
        IOLockLock(fSubmitLock);
        bool done = false;
        const char *doneBy = "syncpt";
        uint32_t *st = (statVirt && statBytes >= 32u) ? static_cast<uint32_t *>(statVirt) : nullptr;
        uint32_t semVal = 0u;

        /* Fast 200 us short spin (20 x 10 us) before yielding CPU cleanly with IOSleep(1) */
        for (uint32_t p = 0u; p < 20u; p++) {
            uint32_t cur = orinHost1xReadSyncpt(syncptId);
            if ((int32_t)(cur - fence) >= 0) {
                done = true;
                doneBy = "syncpt";
                break;
            }
            IODelay(10u);
        }

        const uint32_t maxMs = timeoutMs ? timeoutMs : 1000u;
        for (uint32_t ms = 0u; !done && ms <= maxMs; ms++) {
            uint32_t cur = orinHost1xReadSyncpt(syncptId);
            if ((int32_t)(cur - fence) >= 0) {
                done = true;
                doneBy = "syncpt";
                break;
            }
            if (fThiDirect) {
                if (fSemVirt) {
                    orin_video::dcacheCleanInvRange(fSemVirt, 64u);
                    semVal = fSemVirt[0];
                    if (semVal == kSemSentinel) {
                        done = true;
                        doneBy = "semaphore";
                        break;
                    }
                }
                if (st && ms >= 10u) {
                    orin_video::dcacheCleanInvRange(st, 64u);
                    if (st[0] != 0u || st[1] != 0u || st[2] != 0u || st[3] != 0u) {
                        done = true;
                        doneBy = "status";
                        break;
                    }
                }
            }
            if (ms < maxMs) {
                IOSleep(1);
            }
        }

        if (fSemVirt) {
            orin_video::dcacheCleanInvRange(fSemVirt, 64u);
            semVal = fSemVirt[0];
        }
        if (st) {
            size_t flushSz = (statBytes < 512u) ? statBytes : 512u;
            orin_video::dcacheCleanInvRange(st, flushSz);
            uint32_t userSem = (statBytes >= 260u) ? st[256u / 4u] : semVal;
            IOLog("OrinNvdec: status mbs_ok=%u mbs_err=%u cycles=%u err=0x%x sem=0x%x\n",
                  st[0], st[1], st[2], st[3], userSem);
        }
        if (lumaVirt && lumaBytes > 0u) {
            const auto *lp = static_cast<const uint8_t *>(lumaVirt);
            size_t scan = (lumaBytes < 32768u) ? lumaBytes : 32768u;
            orin_video::dcacheCleanInvRange(lp, scan);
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
        if (done) {
            __atomic_fetch_add(&fCompleted, 1ULL, __ATOMIC_RELAXED);
            uint32_t thiInt = fNvdecRegs ? fNvdecRegs[kThiIntStatus >> 2] : 0u;
            uint32_t cpuctl = fNvdecRegs ? fNvdecRegs[NVDEC_RISCV_CPUCTL >> 2] : 0u;
            if (thiInt != 0u && fNvdecRegs) {
                orin_video::mmioWrite32(const_cast<uint32_t *>(fNvdecRegs), kThiIntStatus, 0xffffffffu);
            }
            IOLog("OrinNvdec: waitSyncpt OK by=%s sp=%u fence=%u cur=%u sem=0x%x int=0x%x cpuctl=0x%x\n",
                  doneBy, syncptId, fence, orinHost1xReadSyncpt(syncptId), semVal, thiInt, cpuctl);
            IOLockUnlock(fSubmitLock);
            return kIOReturnSuccess;
        }
        IOLog("OrinNvdec: waitSyncpt TIMEOUT sp=%u fence=%u cur=%u sem=0x%x sp_err=0x%x timeout_ms=%u int=0x%x dbg=0x%x cpuctl=0x%x br=0x%x thi=%u\n",
              syncptId, fence, orinHost1xReadSyncpt(syncptId), semVal,
              fNvdecRegs ? fNvdecRegs[kThiIncrSyncptErr >> 2] : 0u,
              timeoutMs,
              fNvdecRegs ? fNvdecRegs[kThiIntStatus >> 2] : 0u,
              fNvdecRegs ? fNvdecRegs[NVDEC_FALCON_DEBUGINFO >> 2] : 0u,
              fNvdecRegs ? fNvdecRegs[NVDEC_RISCV_CPUCTL >> 2] : 0u,
              fNvdecRegs ? fNvdecRegs[NVDEC_RISCV_BR_RETCODE >> 2] : 0u,
              fThiDirect);
        if (!fThiDirect) {
            orinHost1xDumpChannel(fChannelId, syncptId, fence);
        }
        IOLockUnlock(fSubmitLock);
        return kIOReturnTimeout;
    }

    /*
     * Atomic kernel-internal submit + wait used by OrinVtHost so concurrent vtpv
     * decode sessions share OrinNvdec strictly serialized under fSubmitLock.
     */
    IOReturn executeGatherAndWait(uint64_t gatherPhysOrIova,
                                  const uint32_t *gatherCpuWords,
                                  uint32_t numWords,
                                  void *statVirt,
                                  size_t statBytes,
                                  uint32_t timeoutMs) {
        if (!fSubmitLock) {
            return kIOReturnNotReady;
        }
        IOLockLock(fSubmitLock);
        __atomic_fetch_add(&fSubmitted, 1ULL, __ATOMIC_RELAXED);
        if (!fBooted || !fSmmuReady || (gatherPhysOrIova == 0ULL && !gatherCpuWords) || numWords == 0u) {
            IOLockUnlock(fSubmitLock);
            return kIOReturnNotReady;
        }

        OrinVideoSubmitResp resp = {};
        resp.syncpt_id = fSyncptId;
        if ((fThiDirect || !orinHost1xCdmaHealthy()) && gatherCpuWords) {
            IOReturn rc = submitGatherDirectThiLocked(gatherCpuWords, numWords, 1u, &resp);
            if (rc != kIOReturnSuccess) {
                IOLockUnlock(fSubmitLock);
                return rc;
            }
        } else {
            uint32_t fence = 0u;
            bool ok = orinHost1xSubmitGather(fChannelId,
                                             TEGRA234_HOST1X_CLASS_NVDEC,
                                             TEGRA234_SID_NVDEC,
                                             TEGRA_THI_STREAMID0,
                                             fSyncptId,
                                             gatherPhysOrIova,
                                             numWords,
                                             1u,
                                             &fence);
            if (!ok) {
                IOLockUnlock(fSubmitLock);
                return kIOReturnIOError;
            }
            fSyncptFence = fence;
            resp.syncpt_fence = fence;
        }

        const uint32_t syncptId = resp.syncpt_id;
        const uint32_t fence    = resp.syncpt_fence;
        uint32_t *st  = (statVirt && statBytes >= 32u) ? static_cast<uint32_t *>(statVirt) : nullptr;
        uint32_t *sem = (statVirt && statBytes >= 260u) ? (static_cast<uint32_t *>(statVirt) + 64u) : nullptr;
        bool done = false;

        auto checkDone = [&]() -> bool {
            uint32_t cur = orinHost1xReadSyncpt(syncptId);
            if ((int32_t)(cur - fence) >= 0) {
                return true;
            }
            if (fThiDirect) {
                if (sem) {
                    orin_video::dcacheCleanInvRange(sem, 64u);
                    if (sem[0] != 0u) return true;
                }
                if (fSemVirt) {
                    orin_video::dcacheCleanInvRange(fSemVirt, 64u);
                    if (fSemVirt[0] == kSemSentinel) return true;
                }
                if (st) {
                    orin_video::dcacheCleanInvRange(st, 64u);
                    if (st[0] != 0u || st[1] != 0u || st[2] != 0u || st[3] != 0u) return true;
                }
            }
            return false;
        };

        for (uint32_t p = 0u; p < 20u; p++) {
            if (checkDone()) {
                done = true;
                break;
            }
            IODelay(10u);
        }

        const uint32_t maxMs = timeoutMs ? timeoutMs : 1000u;
        for (uint32_t ms = 0u; !done && ms <= maxMs; ms++) {
            if (checkDone()) {
                done = true;
                break;
            }
            if (fThiDirect && st && ms >= 10u) {
                orin_video::dcacheCleanInvRange(st, 64u);
                if (st[0] != 0u || st[1] != 0u || st[2] != 0u || st[3] != 0u) {
                    done = true;
                    break;
                }
            }
            if (ms < maxMs) {
                IOSleep(1);
            }
        }

        if (st) {
            size_t flushSz = (statBytes < 512u) ? statBytes : 512u;
            orin_video::dcacheCleanInvRange(st, flushSz);
        }
        if (done) {
            __atomic_fetch_add(&fCompleted, 1ULL, __ATOMIC_RELAXED);
            if (fNvdecRegs) {
                uint32_t thiInt = fNvdecRegs[kThiIntStatus >> 2];
                if (thiInt != 0u) {
                    orin_video::mmioWrite32(const_cast<uint32_t *>(fNvdecRegs), kThiIntStatus, 0xffffffffu);
                }
            }
            IOLockUnlock(fSubmitLock);
            return kIOReturnSuccess;
        }

        IOLog("OrinNvdec: vtpv execute TIMEOUT sp=%u fence=%u cur=%u timeout_ms=%u int=0x%x dbg=0x%x cpuctl=0x%x\n",
              syncptId, fence, orinHost1xReadSyncpt(syncptId), maxMs,
              fNvdecRegs ? fNvdecRegs[kThiIntStatus >> 2] : 0u,
              fNvdecRegs ? fNvdecRegs[NVDEC_FALCON_DEBUGINFO >> 2] : 0u,
              fNvdecRegs ? fNvdecRegs[NVDEC_RISCV_CPUCTL >> 2] : 0u);
        if (!fThiDirect) {
            orinHost1xDumpChannel(fChannelId, syncptId, fence);
        }
        IOLockUnlock(fSubmitLock);
        return kIOReturnTimeout;
    }
};

OrinNvdec *OrinNvdec::sInstance = nullptr;

OSDefineMetaClassAndStructors(OrinNvdec, IOService)
OSDefineMetaClassAndStructors(OrinNvdecUserClient, IOUserClient)

const IOExternalMethodDispatch OrinNvdecUserClient::sMethods[ORIN_VIDEO_SEL_COUNT] = {
    /* 0: ORIN_VIDEO_SEL_GET_CAPS         */ { sGetCaps,     0, 0, 0, sizeof(OrinVideoCaps) },
    /* 1: ORIN_VIDEO_SEL_ALLOC_BUFFER     */ { sAllocBuf,    0, sizeof(OrinVideoAllocReq), 0, sizeof(OrinVideoAllocResp) },
    /* 2: ORIN_VIDEO_SEL_FREE_BUFFER      */ { sFreeBuf,     1, 0, 0, 0 },
    /* 3: ORIN_VIDEO_SEL_IMPORT_IOSURFACE */ { nullptr,      0, sizeof(OrinVideoImportIOSurfaceReq), 0, sizeof(OrinVideoAllocResp) },
    /* 4: ORIN_VIDEO_SEL_SUBMIT_GATHER    */ { sSubmit,      0, sizeof(OrinVideoSubmitReq), 0, sizeof(OrinVideoSubmitResp) },
    /* 5: ORIN_VIDEO_SEL_WAIT_SYNCPT      */ { sWaitSyncpt,  0, sizeof(OrinVideoWaitReq), 0, 0 },
    /* 6: ORIN_VIDEO_SEL_GET_STATUS       */ { sGetStatus,   0, 0, 0, sizeof(OrinVideoStatusResp) },
    /* 7: ORIN_VIDEO_SEL_RESET_ENGINE     */ { sResetEngine, 0, 0, 0, 0 },
};

void OrinNvdecUserClient::releaseBufLocked(BufEntry &b) {
    if (b.userMap) { b.userMap->release(); b.userMap = nullptr; }
    if (b.kernMap) { b.kernMap->release(); b.kernMap = nullptr; }
    if (b.stage1Mapped && fOwner) {
        fOwner->unmapStage1Buffer(b.iova, b.mappedBytes);
        b.stage1Mapped = false;
    }
    if (b.desc) {
        b.desc->complete(kIODirectionInOut);
        b.desc->release();
        b.desc = nullptr;
    }
    b = {};
}

bool OrinNvdecUserClient::start(IOService *provider) {
    fOwner = OSDynamicCast(OrinNvdec, provider);
    if (!fOwner) return false;
    fBufLock = IOLockAlloc();
    if (!fBufLock) {
        fOwner = nullptr;
        return false;
    }
    if (!IOUserClient::start(provider)) {
        IOLockFree(fBufLock);
        fBufLock = nullptr;
        fOwner = nullptr;
        return false;
    }
    return true;
}

void OrinNvdecUserClient::stop(IOService *provider) {
    if (fBufLock) {
        IOLockLock(fBufLock);
    }
    for (auto &b : fBufs) {
        if (b.desc) {
            releaseBufLocked(b);
        }
    }
    if (fBufLock) {
        IOLockUnlock(fBufLock);
        IOLockFree(fBufLock);
        fBufLock = nullptr;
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
    if (!uc || !uc->fOwner || !uc->fBufLock || !req || !resp ||
        req->size == 0 || req->size > (256ULL << 20)) {
        return kIOReturnBadArgument;
    }

    const bool isCmdBuf = ((req->flags & ORIN_BUF_FLAG_CMDBUF) != 0u);
    const bool useStage1 = uc->fOwner->isStage1Active() && !isCmdBuf;
    const uint64_t allocSize = (req->size < 0x4000ULL)
        ? 0x4000ULL
        : ((req->size + 0x3fffULL) & ~0x3fffULL);
    const bool needContig = !useStage1 || (allocSize <= 0x4000ULL);

    /*
     * Use inTaskWithPhysicalMask (normal WB-cacheable kernel_task pages so ARM64
     * dc zva inside _bzero never faults with ESR 0x96000061 like kIOMemoryPageable).
     * Omit kIOMemoryPhysicallyContiguous when Stage-1 SMMU maps non-contiguous pages.
     */
    IOOptionBits maskOpts = (IOOptionBits)kIODirectionInOut |
                            (IOOptionBits)kIOMemoryMapperNone;
    if (needContig) {
        maskOpts |= (IOOptionBits)kIOMemoryPhysicallyContiguous;
    }

    IOBufferMemoryDescriptor *desc = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
        kernel_task, maskOpts, (mach_vm_size_t)allocSize, 0x000000ffffffc000ULL);
    if (!desc) return kIOReturnNoMemory;
    if (desc->prepare(kIODirectionInOut) != kIOReturnSuccess) {
        desc->release();
        return kIOReturnNoMemory;
    }

    uint64_t iova = 0ULL;
    uint64_t mappedBytes = 0ULL;
    bool stage1Mapped = false;
    if (useStage1) {
        if (!uc->fOwner->mapStage1Buffer(desc, allocSize, &iova, &mappedBytes)) {
            desc->complete(kIODirectionInOut);
            desc->release();
            return kIOReturnNoMemory;
        }
        stage1Mapped = true;
    } else {
        iova = desc->getPhysicalSegment(0, nullptr, kIOMemoryMapperNone);
    }

    IOByteCount seg0Len = 0u;
    const uint64_t phys0 = desc->getPhysicalSegment(0, &seg0Len, kIOMemoryMapperNone);
    IOMemoryMap *kmap = nullptr;
    if (!desc->getBytesNoCopy()) {
        kmap = desc->createMappingInTask(kernel_task, 0, kIOMapAnywhere | kIOMapDefaultCache);
    }
    IOMemoryMap *umap = nullptr;
    uint64_t uaddr = 0ULL;
    if (uc->fTask) {
        umap = desc->createMappingInTask(uc->fTask, 0, kIOMapAnywhere | kIOMapDefaultCache);
        if (umap) {
            uaddr = umap->getAddress();
        }
    }

    IOLockLock(uc->fBufLock);
    for (auto &b : uc->fBufs) {
        if (!b.desc) {
            b.handle = uc->fNextHandle++;
            b.iova = iova;
            b.phys = phys0;
            b.physSeg0Len = (uint64_t)seg0Len;
            b.size = req->size;
            b.mappedBytes = mappedBytes;
            b.userAddr = uaddr;
            b.stage1Mapped = stage1Mapped;
            b.desc = desc;
            b.userMap = umap;
            b.kernMap = kmap;
            resp->handle = b.handle;
            resp->iova = b.iova;
            resp->size = b.size;
            resp->user_addr = b.userAddr;
            args->structureOutputSize = sizeof(*resp);
            IOLockUnlock(uc->fBufLock);
            return kIOReturnSuccess;
        }
    }
    IOLockUnlock(uc->fBufLock);

    if (umap) umap->release();
    if (kmap) kmap->release();
    if (stage1Mapped) uc->fOwner->unmapStage1Buffer(iova, mappedBytes);
    desc->complete(kIODirectionInOut);
    desc->release();
    return kIOReturnNoResources;
}

IOReturn OrinNvdecUserClient::sFreeBuf(OSObject *target, void *, IOExternalMethodArguments *args) {
    auto *uc = static_cast<OrinNvdecUserClient *>(target);
    if (!uc || !uc->fBufLock) return kIOReturnBadArgument;
    IOLockLock(uc->fBufLock);
    BufEntry *b = uc->findBufLocked(args->scalarInput[0]);
    if (!b) {
        IOLockUnlock(uc->fBufLock);
        return kIOReturnNotFound;
    }
    uc->releaseBufLocked(*b);
    IOLockUnlock(uc->fBufLock);
    return kIOReturnSuccess;
}

IOReturn OrinNvdecUserClient::sSubmit(OSObject *target, void *, IOExternalMethodArguments *args) {
    auto *uc = static_cast<OrinNvdecUserClient *>(target);
    auto *req = static_cast<const OrinVideoSubmitReq *>(args->structureInput);
    auto *resp = static_cast<OrinVideoSubmitResp *>(args->structureOutput);
    if (!uc || !uc->fOwner || !uc->fBufLock || !req || !resp) return kIOReturnBadArgument;

    IOLockLock(uc->fBufLock);
    BufEntry *b = uc->findBufLocked(req->cmdbuf_handle);
    if (!b || req->num_words == 0u ||
        (uint64_t)req->cmdbuf_offset + (uint64_t)req->num_words * 4ULL > b->size) {
        IOLockUnlock(uc->fBufLock);
        return kIOReturnBadArgument;
    }
    void *cmdBaseVirt = bufKernelPtr(*b);
    if (!cmdBaseVirt) {
        IOLockUnlock(uc->fBufLock);
        return kIOReturnNoMemory;
    }
    /* Host1x CDMA runs in SID 0x7f passthrough and requires physical gather address */
    if ((uint64_t)req->cmdbuf_offset + (uint64_t)req->num_words * 4ULL > b->physSeg0Len ||
        b->phys == 0ULL) {
        IOLockUnlock(uc->fBufLock);
        return kIOReturnBadArgument;
    }
    const uint64_t gatherHost1xPhys = b->phys + req->cmdbuf_offset;
    const auto *cpuWords = reinterpret_cast<const uint32_t *>(
        static_cast<const uint8_t *>(cmdBaseVirt) + req->cmdbuf_offset);

    /* Record per-session status/luma IOVA for waitSyncpt cache invalidate & telemetry */
    uint32_t lastMthdOff = 0u;
    for (uint32_t i = 0u; i + 1u < req->num_words; i++) {
        uint32_t op = cpuWords[i];
        if (((op >> 28) == 2u) && ((op & 0xffffu) == 1u)) {
            uint32_t reg = ((op >> 16) & 0xfffu) * 4u;
            uint32_t val = cpuWords[i + 1u];
            if (reg == TEGRA_THI_METHOD_OFFSET * 4u) {
                lastMthdOff = val << 2;
            } else if (reg == TEGRA_THI_METHOD_DATA * 4u) {
                if (lastMthdOff == NVC7B0_SET_NVDEC_STATUS_OFFSET) {
                    uc->fClientStatusIova = (uint64_t)val << 8;
                } else if (lastMthdOff == NVC7B0_SET_PICTURE_LUMA_OFFSET(0u)) {
                    uc->fClientLumaIova = (uint64_t)val << 8;
                }
            }
            i++;
        }
    }

    /* Flush all client DMA buffers so NVDEC sees coherent RAM before EXECUTE */
    for (auto &e : uc->fBufs) {
        if (e.desc) {
            if (void *p = bufKernelPtr(e)) {
                orin_video::dcacheCleanInvRange(p, e.desc->getLength());
            }
        }
    }
    IOLockUnlock(uc->fBufLock);

    args->structureOutputSize = sizeof(*resp);
    return uc->fOwner->submitGather(gatherHost1xPhys, req->num_words,
                                    req->syncpt_incrs, resp, cpuWords);
}

IOReturn OrinNvdecUserClient::sWaitSyncpt(OSObject *target, void *, IOExternalMethodArguments *args) {
    auto *uc = static_cast<OrinNvdecUserClient *>(target);
    auto *req = static_cast<const OrinVideoWaitReq *>(args->structureInput);
    if (!uc || !uc->fOwner || !uc->fBufLock || !req) return kIOReturnBadArgument;

    void *statVirt = nullptr;
    size_t statBytes = 0u;
    const void *lumaVirt = nullptr;
    size_t lumaBytes = 0u;

    IOLockLock(uc->fBufLock);
    const uint64_t statIova = uc->fClientStatusIova;
    const uint64_t lumaIova = uc->fClientLumaIova;
    for (auto &e : uc->fBufs) {
        if (!e.desc) continue;
        if (statIova != 0ULL && e.iova == statIova) {
            statVirt = bufKernelPtr(e);
            statBytes = (size_t)e.size;
        }
        if (lumaIova != 0ULL && e.iova == lumaIova) {
            lumaVirt = bufKernelPtr(e);
            lumaBytes = (size_t)e.size;
        }
    }
    IOLockUnlock(uc->fBufLock);

    return uc->fOwner->waitSyncpt(req->syncpt_id, req->threshold, req->timeout_ms,
                                  statVirt, statBytes, lumaVirt, lumaBytes);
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

extern "C" {

bool orinNvdecIsReady(void) {
    OrinNvdec *nv = OrinNvdec::shared();
    return nv && nv->isEngineReady();
}

void orinNvdecGetCaps(struct OrinVideoCaps *outCaps) {
    if (!outCaps) return;
    if (OrinNvdec *nv = OrinNvdec::shared()) {
        nv->fillCaps(outCaps);
    } else {
        bzero(outCaps, sizeof(*outCaps));
    }
}

bool orinNvdecAllocKernelBuffer(uint64_t size,
                                uint32_t flags,
                                orin_video::KernelDmaBuffer *outBuf) {
    OrinNvdec *nv = OrinNvdec::shared();
    if (!nv || !outBuf || size == 0ULL || size > (256ULL << 20)) {
        return false;
    }
    *outBuf = {};

    const bool isCmdBuf   = ((flags & ORIN_BUF_FLAG_CMDBUF) != 0u);
    const bool useStage1  = nv->isStage1Active() && !isCmdBuf;
    const uint64_t allocSize = (size < 0x4000ULL)
        ? 0x4000ULL
        : ((size + 0x3fffULL) & ~0x3fffULL);
    const bool needContig = !useStage1 || (allocSize <= 0x4000ULL);

    /*
     * Use inTaskWithPhysicalMask (normal WB-cacheable kernel_task pages so ARM64
     * dc zva inside _bzero never faults with ESR 0x96000061 like kIOMemoryPageable).
     * Omit kIOMemoryPhysicallyContiguous when Stage-1 4K SMMU CB maps non-contiguous
     * pages, eliminating vm_page_find_contiguous fragmentation failures on 4K DPBs.
     */
    IOOptionBits maskOpts = (IOOptionBits)kIODirectionInOut |
                            (IOOptionBits)kIOMemoryMapperNone;
    if (needContig) {
        maskOpts |= (IOOptionBits)kIOMemoryPhysicallyContiguous;
    }

    IOBufferMemoryDescriptor *desc = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
        kernel_task, maskOpts, (mach_vm_size_t)allocSize, 0x000000ffffffc000ULL);
    if (!desc) {
        return false;
    }
    if (desc->prepare(kIODirectionInOut) != kIOReturnSuccess) {
        desc->release();
        return false;
    }

    uint64_t iova        = 0ULL;
    uint64_t mappedBytes = 0ULL;
    bool     stage1Mapped = false;
    if (useStage1) {
        if (!nv->mapStage1Buffer(desc, allocSize, &iova, &mappedBytes)) {
            desc->complete(kIODirectionInOut);
            desc->release();
            return false;
        }
        stage1Mapped = true;
    } else {
        iova = desc->getPhysicalSegment(0u, nullptr, kIOMemoryMapperNone);
    }

    IOByteCount seg0Len = 0u;
    const uint64_t phys0 = desc->getPhysicalSegment(0u, &seg0Len, kIOMemoryMapperNone);
    IOMemoryMap *kmap = nullptr;
    void *virt = desc->getBytesNoCopy();
    if (!virt) {
        kmap = desc->createMappingInTask(kernel_task, 0, kIOMapAnywhere | kIOMapDefaultCache);
        if (kmap) {
            virt = reinterpret_cast<void *>(kmap->getAddress());
        }
    }
    if (!virt || iova == 0ULL || (isCmdBuf && (phys0 == 0ULL || seg0Len < size))) {
        if (kmap) kmap->release();
        if (stage1Mapped) nv->unmapStage1Buffer(iova, mappedBytes);
        desc->complete(kIODirectionInOut);
        desc->release();
        return false;
    }

    bzero(virt, (size_t)allocSize);
    orin_video::dcacheCleanInvRange(virt, (size_t)allocSize);

    outBuf->iova         = iova;
    outBuf->phys         = phys0;
    outBuf->physSeg0Len  = (uint64_t)seg0Len;
    outBuf->size         = size;
    outBuf->allocSize    = allocSize;
    outBuf->mappedBytes  = mappedBytes;
    outBuf->virt         = virt;
    outBuf->stage1Mapped = stage1Mapped;
    outBuf->desc         = desc;
    outBuf->kernMap      = kmap;
    return true;
}

void orinNvdecFreeKernelBuffer(orin_video::KernelDmaBuffer *buf) {
    if (!buf) return;
    if (buf->kernMap) {
        buf->kernMap->release();
        buf->kernMap = nullptr;
    }
    if (buf->stage1Mapped) {
        if (OrinNvdec *nv = OrinNvdec::shared()) {
            nv->unmapStage1Buffer(buf->iova, buf->mappedBytes);
        }
        buf->stage1Mapped = false;
    }
    if (buf->desc) {
        buf->desc->complete(kIODirectionInOut);
        buf->desc->release();
        buf->desc = nullptr;
    }
    *buf = {};
}

IOReturn orinNvdecExecuteFrame(const orin_video::KernelDmaBuffer *cmdBuf,
                               uint32_t numWords,
                               void *statusVirt,
                               size_t statusBytes,
                               uint32_t timeoutMs) {
    OrinNvdec *nv = OrinNvdec::shared();
    if (!nv || !cmdBuf || !cmdBuf->virt || numWords == 0u ||
        (uint64_t)numWords * 4ULL > cmdBuf->size) {
        return kIOReturnBadArgument;
    }
    return nv->executeGatherAndWait(cmdBuf->phys,
                                    static_cast<const uint32_t *>(cmdBuf->virt),
                                    numWords,
                                    statusVirt,
                                    statusBytes,
                                    timeoutMs);
}

bool orinNvdecCreateAndStart(IOService *provider) {
    if (OrinNvdec::shared()) return true;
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

} // extern "C"

#endif /* KERNEL && __APPLE__ */
