#ifndef TEGRA_NVDEC_HW_H
#define TEGRA_NVDEC_HW_H

#include <stdint.h>
#include "TegraHost1xHw.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Tegra234 NVDEC@15480000 RISC-V bootrom & clock-gating definitions.
 * Verified directly from nv-tegra/drivers/linux-nv-oot/drivers/gpu/drm/tegra/
 * (nvdec.c lines 35-70, 195-246, 800-820, 890-915; riscv.c lines 15-110).
 */

#define NVDEC_FALCON_DEBUGINFO              0x1094u
#define NVDEC_FALCON_DEBUGINFO_BOOT_SENTINEL 0xabcd1234u

#define NVDEC_TFBIF_TRANSCFG                0x2c44u
#define NVDEC_TFBIF_ACTMON_ACTIVE_MASK      0x2c4cu
#define NVDEC_TFBIF_ACTMON_ACTIVE_BORPS     0x2c50u
#define NVDEC_TFBIF_ACTMON_ACTIVE_WEIGHT    0x2c54u

#define NVDEC_CG_SLCG_CTRL                  0x297cu
#define NVDEC_CG_SLCG_CTRL_IDLE_SLCG_DIS    (1u << 9)
#define NVDEC_CG2                           0x2328u
#define NVDEC_CG3                           0x232cu
#define NVDEC_CG4                           0x2950u
#define NVDEC_CG5                           0x2954u
#define NVDEC_CG6                           0x2958u
#define NVDEC_CG7                           0x295cu
#define NVDEC_CG8                           0x2960u
#define NVDEC_CG9                           0x2964u
#define NVDEC_CG10                          0x2968u
#define NVDEC_CG11                          0x296cu
#define NVDEC_CG12                          0x2970u

#define NVDEC_RISCV_CPUCTL                  0x4388u
#define NVDEC_RISCV_CPUCTL_STARTCPU         (1u << 0)
#define NVDEC_RISCV_CPUCTL_ACTIVE_STATE(x)  (((x) >> 7) & 0x1u)

#define NVDEC_RISCV_CG                      0x4398u
#define NVDEC_RISCV_BR_RETCODE              0x465cu
#define NVDEC_RISCV_BR_RETCODE_RESULT(x)    ((x) & 0x3u)
#define NVDEC_RISCV_BR_RETCODE_PASS         3u

#define NVDEC_RISCV_BCR_CTRL                0x4668u
#define NVDEC_RISCV_BCR_CTRL_CORE_RISCV     (1u << 4)
#define NVDEC_RISCV_BCR_DMACFG              0x466cu
#define NVDEC_RISCV_BCR_DMACFG_LOCAL_FB     (0u << 0)
#define NVDEC_RISCV_BCR_DMACFG_LOCK         (1u << 31)
#define NVDEC_RISCV_BCR_PKCPARAM_LO         0x4670u
#define NVDEC_RISCV_BCR_PKCPARAM_HI         0x4674u
#define NVDEC_RISCV_BCR_FMCCODE_LO          0x4678u
#define NVDEC_RISCV_BCR_FMCCODE_HI          0x467cu
#define NVDEC_RISCV_BCR_FMCDATA_LO          0x4680u
#define NVDEC_RISCV_BCR_FMCDATA_HI          0x4684u
#define NVDEC_RISCV_BCR_DMACFG_SEC          0x4694u
#define NVDEC_RISCV_BCR_DMACFG_SEC_GSCID(v) ((v) << 16)

/* Official Tegra234 RISC-V carveout offsets (linux-nv-oot/nvdec.c:907-912) */
#define TEGRA234_NVDEC_BL_MANIFEST_OFF      0x00100u
#define TEGRA234_NVDEC_BL_DATA_OFF          0x00900u
#define TEGRA234_NVDEC_BL_CODE_OFF          0x05500u
#define TEGRA234_NVDEC_OS_MANIFEST_OFF      0x0c000u
#define TEGRA234_NVDEC_OS_DATA_OFF          0x0c800u
#define TEGRA234_NVDEC_OS_CODE_OFF          0x0e800u
#define TEGRA234_NVDEC_DEFAULT_GSCID        1u

struct TegraNvdecRiscvDesc {
    uint32_t manifest_offset;
    uint32_t data_offset;
    uint32_t code_offset;
};

struct TegraNvdecCgReg {
    uint32_t offset;
    uint32_t value;
};

/* Callback hooks for platform reset / sleep during RISC-V boot */
typedef int  (*TegraNvdecResetFn)(void *ctx);
typedef void (*TegraNvdecDelayUsFn)(void *ctx, uint32_t us);

struct TegraNvdecPlatformOps {
    void *ctx;
    TegraNvdecResetFn   reset_assert_deassert;
    TegraNvdecDelayUsFn delay_us;
};

uint64_t tegra_nvdec_read_carveout_base(const struct TegraMmioOps *mc_carveout_mmio);
int      tegra_nvdec_is_active(const struct TegraMmioOps *nvdec_mmio);
void     tegra_nvdec_apply_cg_regs(const struct TegraMmioOps *nvdec_mmio);
int      tegra_nvdec_boot_riscv_stage(const struct TegraMmioOps *nvdec_mmio,
                                      const struct TegraNvdecPlatformOps *plat,
                                      uint64_t carveout_base,
                                      uint32_t gscid,
                                      const struct TegraNvdecRiscvDesc *desc,
                                      uint32_t timeout_us);
int      tegra_nvdec_boot_riscv(const struct TegraMmioOps *nvdec_mmio,
                                const struct TegraNvdecPlatformOps *plat,
                                uint64_t carveout_base,
                                uint32_t timeout_us);

/* Default Tegra234 NVDEC descriptors and CG table */
extern const struct TegraNvdecRiscvDesc kTegra234NvdecBlDesc;
extern const struct TegraNvdecRiscvDesc kTegra234NvdecOsDesc;
extern const struct TegraNvdecCgReg     kTegra234NvdecCgRegs[];
extern const uint32_t                   kTegra234NvdecCgRegCount;

#ifdef __cplusplus
}
#endif

#endif /* TEGRA_NVDEC_HW_H */
