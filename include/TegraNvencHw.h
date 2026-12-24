#ifndef TEGRA_NVENC_HW_H
#define TEGRA_NVENC_HW_H

#include <stddef.h>
#include <stdint.h>
#include "TegraHost1xHw.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Tegra234 NVENC@154c0000 Falcon boot skeleton & NVC7B7 (0xC7B7) encoder helper.
 * Firmware file on Jetson AGX Orin Linux:
 *   /lib/firmware/nvidia/tegra234/nvenc.bin -> tegra23x/nvhost_nvenc080.fw (271872 B)
 * Verified from nv-tegra/drivers/linux-nv-oot/drivers/gpu/drm/tegra/nvenc.c
 * and reference/open-gpu-doc/classes/video/clc7b7.h.
 */

#define NVENC_TFBIF_TRANSCFG               0x1844u
#define NVENC_FALCON_IRQMSET               0x1010u
#define NVENC_FALCON_IRQDEST               0x101cu
#define NVENC_FALCON_ITFEN                 0x1048u
#define NVENC_FALCON_CPUCTL                0x1100u
#define NVENC_FALCON_BOOTVEC               0x1104u
#define NVENC_FALCON_DMACTL                0x110cu
#define NVENC_FALCON_DMATRFBASE            0x1110u
#define NVENC_FALCON_DMATRFMOFFS           0x1114u
#define NVENC_FALCON_DMATRFCMD             0x1118u
#define NVENC_FALCON_DMATRFFBOFFS          0x111cu
#define NVENC_FALCON_IDLESTATE             0x104cu

/* NVC7B7 class methods (byte offsets, word offset = method >> 2) */
#define NVC7B7_VIDEO_ENCODER               0xc7b7u
#define NVC7B7_NOP                         0x0100u
#define NVC7B7_SET_APPLICATION_ID          0x0200u
#define NVC7B7_SET_APP_ID_H264             1u
#define NVC7B7_SET_APP_ID_VP8              2u
#define NVC7B7_SET_APP_ID_H265             3u
#define NVC7B7_SET_APP_ID_VP9              4u
#define NVC7B7_SET_WATCHDOG_TIMER          0x0204u
#define NVC7B7_SEMAPHORE_A                 0x0240u
#define NVC7B7_SEMAPHORE_B                 0x0244u
#define NVC7B7_SEMAPHORE_C                 0x0248u
#define NVC7B7_EXECUTE                     0x0300u
#define NVC7B7_SEMAPHORE_D                 0x0304u
#define NVC7B7_SET_IN_REF_PIC0_LUMA        0x0400u

/* Standard NVIDIA Falcon firmware header (matches linux drm/tegra/falcon.h) */
struct TegraFalconFwHeader {
    uint32_t bin_magic;
    uint32_t bin_version;
    uint32_t bin_size;
    uint32_t header_offset;
    uint32_t data_offset;
    uint32_t data_size;
    uint32_t num_apps;
};

struct TegraNvencJobParams {
    uint32_t app_id;              /* NVC7B7_SET_APP_ID_* */
    uint32_t stream_id;           /* TEGRA234_SID_NVENC */
    uint32_t syncpt_id;
    uint32_t watchdog_cycles;
    uint64_t ref_pic0_luma_iova;
    uint64_t semaphore_iova;
    uint32_t semaphore_payload;
};

int tegra_nvenc_parse_fw_header(const void *fw_data,
                                size_t fw_size,
                                struct TegraFalconFwHeader *out);

int tegra_nvenc_build_c7b7_gather(const struct TegraNvencJobParams *params,
                                  uint32_t *out_words,
                                  uint32_t max_words,
                                  uint32_t *out_num_words);

#ifdef __cplusplus
}
#endif

#endif /* TEGRA_NVENC_HW_H */
