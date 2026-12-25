#ifndef ORIN_VIDEO_ABI_H
#define ORIN_VIDEO_ABI_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Stable kernel <-> userspace ABI for Jetson AGX Orin (Tegra234)
 * OrinHost1x / OrinNvdec / OrinNvenc IOUserClient services.
 *
 * All structs use explicit fixed-width fields with natural 8-byte alignment
 * so arm64e macOS 27.x userspace and XNU kernel agree without padding drift.
 */

#define ORIN_VIDEO_ABI_VERSION          1u
#define ORIN_VIDEO_SERVICE_HOST1X       "OrinHost1x"
#define ORIN_VIDEO_SERVICE_NVDEC        "OrinNvdec"
#define ORIN_VIDEO_SERVICE_NVENC        "OrinNvenc"

/* Tegra234 verified MMIO base addresses (from L4T DT + Phase 0 live dump) */
#define TEGRA234_HOST1X_COMMON_BASE     0x13e00000ULL
#define TEGRA234_HOST1X_COMMON_SIZE     0x00010000ULL
#define TEGRA234_HOST1X_HV_BASE         0x13e10000ULL
#define TEGRA234_HOST1X_HV_SIZE         0x00010000ULL
#define TEGRA234_HOST1X_VM_BASE         0x13e40000ULL
#define TEGRA234_HOST1X_VM_SIZE         0x00010000ULL
#define TEGRA234_HOST1X_ACTMON_BASE     0x13ef0000ULL
#define TEGRA234_HOST1X_ACTMON_SIZE     0x00060000ULL

#define TEGRA234_NVDEC_BASE             0x15480000ULL
#define TEGRA234_NVDEC_SIZE             0x00040000ULL
#define TEGRA234_NVENC_BASE             0x154c0000ULL
#define TEGRA234_NVENC_SIZE             0x00040000ULL
#define TEGRA234_VIC_BASE               0x15340000ULL
#define TEGRA234_VIC_SIZE               0x00040000ULL
#define TEGRA234_MC_CARVEOUT_NVDEC_REG  0x02c10c0cULL

/* Tegra234 SMMU stream IDs (live Phase 0 snapshot + tegra234-mc.h) */
#define TEGRA234_SID_INVALID            0x00u
#define TEGRA234_SID_NVENC              0x24u
#define TEGRA234_SID_HOST1X             0x27u
#define TEGRA234_SID_NVDEC              0x29u
#define TEGRA234_SID_VIC                0x34u
#define TEGRA234_SID_PASSTHROUGH        0x7fu

/* Tegra234 Host1x class IDs */
#define TEGRA234_HOST1X_CLASS_HOST1X    0x01u
#define TEGRA234_HOST1X_CLASS_NVENC     0x21u
#define TEGRA234_HOST1X_CLASS_VIC       0x5du
#define TEGRA234_HOST1X_CLASS_NVDEC     0xf0u

/* Tegra234 BPMP clock & reset & power-domain IDs */
#define TEGRA234_CLK_HOST1X             0x2eu
#define TEGRA234_CLK_NVDEC              0x53u
#define TEGRA234_CLK_FUSE               0x28u
#define TEGRA234_CLK_TSEC_PKA           0x9au
#define TEGRA234_CLK_NVENC              0x59u
#define TEGRA234_CLK_VIC                0xa7u
#define TEGRA234_RESET_NVDEC            0x2cu
#define TEGRA234_RESET_NVENC            0x3bu
#define TEGRA234_RESET_VIC              0x71u
#define TEGRA234_PD_NVDEC               0x17u
#define TEGRA234_PD_NVENC               0x19u
#define TEGRA234_PD_VIC                 0x1du

/* Hardware video classes */
#define ORIN_CLASS_NVC7B0_NVDEC         0xc7b0u
#define ORIN_CLASS_NVC7B7_NVENC         0xc7b7u

/* Codec capability flags */
#define ORIN_VIDEO_CODEC_H264           (1u << 0)
#define ORIN_VIDEO_CODEC_HEVC           (1u << 1)
#define ORIN_VIDEO_CODEC_VP9            (1u << 2)
#define ORIN_VIDEO_CODEC_AV1            (1u << 3)
#define ORIN_VIDEO_CODEC_VP8            (1u << 4)
#define ORIN_VIDEO_CODEC_MPEG2          (1u << 5)

/* IOUserClient selectors */
enum OrinVideoSelector {
    ORIN_VIDEO_SEL_GET_CAPS          = 0,
    ORIN_VIDEO_SEL_ALLOC_BUFFER      = 1,
    ORIN_VIDEO_SEL_FREE_BUFFER       = 2,
    ORIN_VIDEO_SEL_IMPORT_IOSURFACE  = 3,
    ORIN_VIDEO_SEL_SUBMIT_GATHER     = 4,
    ORIN_VIDEO_SEL_WAIT_SYNCPT       = 5,
    ORIN_VIDEO_SEL_GET_STATUS        = 6,
    ORIN_VIDEO_SEL_RESET_ENGINE      = 7,
    ORIN_VIDEO_SEL_COUNT             = 8
};

/* Buffer usage flags */
#define ORIN_BUF_FLAG_BITSTREAM         (1u << 0)
#define ORIN_BUF_FLAG_PIC_SETUP         (1u << 1)
#define ORIN_BUF_FLAG_SURFACE_LUMA      (1u << 2)
#define ORIN_BUF_FLAG_SURFACE_CHROMA    (1u << 3)
#define ORIN_BUF_FLAG_COLOC             (1u << 4)
#define ORIN_BUF_FLAG_SCRATCH           (1u << 5)
#define ORIN_BUF_FLAG_CMDBUF            (1u << 6)
#define ORIN_BUF_FLAG_COHERENT          (1u << 7)

struct OrinVideoCaps {
    uint32_t abi_version;
    uint32_t engine_class;       /* 0xc7b0 (NVDEC) or 0xc7b7 (NVENC) */
    uint32_t host1x_class;       /* 0xf0 (NVDEC) or 0x21 (NVENC) */
    uint32_t codecs_mask;        /* ORIN_VIDEO_CODEC_* */
    uint32_t max_width;
    uint32_t max_height;
    uint32_t max_bit_depth;
    uint32_t clock_khz;
    uint64_t carveout_base;      /* NVDEC RISC-V carveout from MC@0x02c10c0c */
    uint32_t syncpt_id;
    uint32_t stream_id;
    uint32_t engine_ready;       /* 1 if booted and idle/active */
    uint32_t reserved;
};

struct OrinVideoAllocReq {
    uint64_t size;
    uint32_t alignment;
    uint32_t flags;
};

struct OrinVideoAllocResp {
    uint64_t handle;
    uint64_t iova;               /* Device DMA/IOVA (>>8 aligned for NVC7B0) */
    uint64_t size;
    uint64_t user_addr;          /* Mapped VA when supported, else 0 */
};

struct OrinVideoImportIOSurfaceReq {
    uint32_t iosurface_id;
    uint32_t plane_index;        /* 0 = Y, 1 = UV */
    uint32_t flags;
    uint32_t reserved;
};

struct OrinVideoSubmitReq {
    uint64_t cmdbuf_handle;      /* Handle containing host1x gather words */
    uint32_t cmdbuf_offset;      /* Byte offset inside cmdbuf */
    uint32_t num_words;          /* Number of 32-bit host1x words */
    uint32_t syncpt_incrs;       /* Expected syncpt increments */
    uint32_t flags;
};

struct OrinVideoSubmitResp {
    uint32_t syncpt_id;
    uint32_t syncpt_fence;       /* Wait until syncpt >= fence */
    int32_t  status;
    uint32_t reserved;
};

struct OrinVideoWaitReq {
    uint32_t syncpt_id;
    uint32_t threshold;
    uint32_t timeout_ms;
    uint32_t reserved;
};

struct OrinVideoStatusResp {
    uint32_t booted;
    uint32_t active;
    uint32_t syncpt_value;
    uint32_t falcon_debuginfo;
    uint32_t riscv_cpuctl;
    uint32_t riscv_br_retcode;
    uint64_t frames_submitted;
    uint64_t frames_completed;
};

#ifdef __cplusplus
}
#endif

#endif /* ORIN_VIDEO_ABI_H */
