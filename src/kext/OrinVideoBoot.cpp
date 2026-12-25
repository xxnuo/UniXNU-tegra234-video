/*
 * OrinVideoBoot.cpp - Zero-personality C self-registration entry point.
 *
 * Call orin_video_boot_start() once after IOService::getPlatform() is ready
 * (e.g., from platform probe hook). Respects `orin-video=1` master gate:
 * when absent or 0, returns immediately with zero MMIO/BPMP/SMMU touches.
 */

#if defined(KERNEL) && defined(__APPLE__)

#include <IOKit/IOService.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOLib.h>
#include <pexpert/pexpert.h>

extern "C" {
bool orinHost1xCreateAndStart(IOService *provider);
bool orinNvdecCreateAndStart(IOService *provider);
bool orinNvencCreateAndStart(IOService *provider);
int  orin_vt_paravirt_attach(void);

static volatile int gOrinVideoStarted = 0;

void orin_video_boot_start(void) {
    uint32_t enabled = 0u;
    if (!PE_parse_boot_argn("orin-video", &enabled, sizeof(enabled)) || enabled == 0u) {
        return;
    }
    if (!__sync_bool_compare_and_swap(&gOrinVideoStarted, 0, 1)) {
        return;
    }
    IOService *platform = IOService::getPlatform();
    if (!platform) {
        IOLog("OrinVideo: platform root unavailable\n");
        gOrinVideoStarted = 0;
        return;
    }
    const bool h1x = orinHost1xCreateAndStart(platform);
    const bool dec = orinNvdecCreateAndStart(platform);
    const bool enc = orinNvencCreateAndStart(platform);
    int vtpv = -1;
    if (h1x && dec) {
        vtpv = orin_vt_paravirt_attach();
    }
    IOLog("OrinVideo: boot_start done host1x=%u nvdec=%u nvenc=%u vtpv=%d\n",
          h1x ? 1u : 0u, dec ? 1u : 0u, enc ? 1u : 0u, vtpv);
}
}

#endif /* KERNEL && __APPLE__ */
