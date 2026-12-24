/*
 * OrinNvenc - IOKit driver for Tegra234 NVENC@154c0000 (NVC7B7)
 *
 * Wave 2 bring-up:
 *   - BPMP: PD 0x19 ON -> clk 0x59 (nvenc, 998.4 MHz) -> rst 0x3b deassert
 *   - SMMU-500: smmu2@0x12000000 SID 0x24 inspect/opt-in bypass (dma-coherent=YES)
 * Firmware verified on live Orin Linux:
 *   /lib/firmware/nvidia/tegra234/nvenc.bin -> tegra23x/nvhost_nvenc080.fw (271872 B)
 * Gated on `orin-video=1`.
 */

#if defined(KERNEL) && defined(__APPLE__)

#include <IOKit/IOService.h>
#include <IOKit/IOLib.h>
#include <pexpert/pexpert.h>

#include "OrinVideoABI.h"
#include "OrinVideoKextCommon.h"
#include "TegraNvencHw.h"

class OrinNvenc : public IOService {
    OSDeclareDefaultStructors(OrinNvenc)

private:
    orin_video::BpmpHandle fBpmp;
    IOMemoryMap *fRegsMap = nullptr;
    int64_t fClockHz      = 0;
    bool    fSmmuReady    = false;

public:
    bool start(IOService *provider) override {
        uint32_t enabled = 0u;
        if (!PE_parse_boot_argn("orin-video", &enabled, sizeof(enabled)) || enabled == 0u) {
            return false;
        }
        if (!IOService::start(provider)) {
            return false;
        }
        const uint32_t clks[] = { TEGRA234_CLK_NVENC };
        if (!fBpmp.init() ||
            !orin_video::powerUpModule(fBpmp, "OrinNvenc",
                                       TEGRA234_PD_NVENC,
                                       clks, 1u,
                                       TEGRA234_RESET_NVENC,
                                       998400000LL, &fClockHz)) {
            IOLog("OrinNvenc: refusing MMIO (BPMP PD/clk/rst not confirmed ON)\n");
            stop(provider);
            return false;
        }
        fSmmuReady = orin_video::verifyOrBypassSmmu(TEGRA234_SMMU2_BASE,
                                                    TEGRA234_SID_NVENC,
                                                    "OrinNvenc");
        fRegsMap = orin_video::mapPhysRange(TEGRA234_NVENC_BASE, TEGRA234_NVENC_SIZE);
        if (!fRegsMap) {
            stop(provider);
            return false;
        }
        setProperty("OrinNvencClass", NVC7B7_VIDEO_ENCODER, 32);
        setProperty("OrinNvencStreamID", TEGRA234_SID_NVENC, 32);
        setProperty("OrinNvencSmmuReady", fSmmuReady ? 1u : 0u, 32);
        setProperty("OrinNvencClockHz", (uint64_t)fClockHz, 64);
        setProperty("OrinNvencFirmware", "nvidia/tegra234/nvenc.bin");
        registerService();
        IOLog("OrinNvenc: ready (base=0x%llx class=0x%x sid=0x%x smmu=%u clk=%lld kHz)\n",
              (unsigned long long)TEGRA234_NVENC_BASE,
              NVC7B7_VIDEO_ENCODER,
              TEGRA234_SID_NVENC,
              fSmmuReady ? 1u : 0u,
              (long long)(fClockHz / 1000LL));
        return true;
    }

    void stop(IOService *provider) override {
        if (fRegsMap) { fRegsMap->release(); fRegsMap = nullptr; }
        fBpmp.release();
        IOService::stop(provider);
    }
};

OSDefineMetaClassAndStructors(OrinNvenc, IOService)

extern "C" bool orinNvencCreateAndStart(IOService *provider) {
    auto *svc = new OrinNvenc();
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
