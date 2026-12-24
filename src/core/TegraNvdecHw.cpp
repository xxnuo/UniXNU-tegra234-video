#include "TegraNvdecHw.h"

/* Official Tegra234 NVDEC RISC-V offsets (linux-nv-oot/drivers/gpu/drm/tegra/nvdec.c) */
const struct TegraNvdecRiscvDesc kTegra234NvdecBlDesc = {
    TEGRA234_NVDEC_BL_MANIFEST_OFF,
    TEGRA234_NVDEC_BL_DATA_OFF,
    TEGRA234_NVDEC_BL_CODE_OFF
};

const struct TegraNvdecRiscvDesc kTegra234NvdecOsDesc = {
    TEGRA234_NVDEC_OS_MANIFEST_OFF,
    TEGRA234_NVDEC_OS_DATA_OFF,
    TEGRA234_NVDEC_OS_CODE_OFF
};

/* Official Tegra234 NVDEC clock-gating register values (nvdec.c:800-814) */
const struct TegraNvdecCgReg kTegra234NvdecCgRegs[] = {
    { NVDEC_CG2,  0x00000000u },
    { NVDEC_CG3,  0xfc800000u },
    { NVDEC_CG4,  0xffffffc0u },
    { NVDEC_CG5,  0x00000040u },
    { NVDEC_CG6,  0x04004000u },
    { NVDEC_CG7,  0xfc000000u },
    { NVDEC_CG8,  0x00000000u },
    { NVDEC_CG9,  0x80000000u },
    { NVDEC_CG10, 0xfffffb00u },
    { NVDEC_CG11, 0xfff80000u },
    { NVDEC_CG12, 0xffffff80u },
};

const uint32_t kTegra234NvdecCgRegCount =
    (uint32_t)(sizeof(kTegra234NvdecCgRegs) / sizeof(kTegra234NvdecCgRegs[0]));

static inline uint32_t r32(const struct TegraMmioOps *ops, uint32_t off) {
    return ops->read32(ops->ctx, off);
}

static inline void w32(const struct TegraMmioOps *ops, uint32_t off, uint32_t val) {
    ops->write32(ops->ctx, off, val);
}

uint64_t tegra_nvdec_read_carveout_base(const struct TegraMmioOps *mc_carveout_mmio) {
    if (!mc_carveout_mmio) {
        return 0ULL;
    }
    uint64_t lo = (uint64_t)r32(mc_carveout_mmio, 0u);
    uint64_t hi = (uint64_t)r32(mc_carveout_mmio, 4u);
    return lo | (hi << 32);
}

int tegra_nvdec_is_active(const struct TegraMmioOps *nvdec_mmio) {
    if (!nvdec_mmio) {
        return 0;
    }
    uint32_t val = r32(nvdec_mmio, NVDEC_RISCV_CPUCTL);
    return (int)NVDEC_RISCV_CPUCTL_ACTIVE_STATE(val);
}

void tegra_nvdec_apply_cg_regs(const struct TegraMmioOps *nvdec_mmio) {
    if (!nvdec_mmio) {
        return;
    }
    for (uint32_t i = 0u; i < kTegra234NvdecCgRegCount; i++) {
        w32(nvdec_mmio, kTegra234NvdecCgRegs[i].offset, kTegra234NvdecCgRegs[i].value);
    }
}

static int poll_reg_eq(const struct TegraMmioOps *ops,
                       const struct TegraNvdecPlatformOps *plat,
                       uint32_t offset,
                       uint32_t mask,
                       uint32_t expected,
                       uint32_t timeout_us) {
    const uint32_t step_us = 10u;
    uint32_t elapsed = 0u;
    for (;;) {
        uint32_t val = r32(ops, offset);
        if ((val & mask) == expected) {
            return 0;
        }
        if (elapsed >= timeout_us) {
            return -1;
        }
        if (plat && plat->delay_us) {
            plat->delay_us(plat->ctx, step_us);
        }
        elapsed += step_us;
    }
}

int tegra_nvdec_boot_riscv_stage(const struct TegraMmioOps *nvdec_mmio,
                                 const struct TegraNvdecPlatformOps *plat,
                                 uint64_t carveout_base,
                                 uint32_t gscid,
                                 const struct TegraNvdecRiscvDesc *desc,
                                 uint32_t timeout_us) {
    if (!nvdec_mmio || !desc || carveout_base == 0ULL) {
        return -1;
    }
    /* Match tegra_drm_riscv_boot_bootrom() in linux-nv-oot/drm/tegra/riscv.c */
    w32(nvdec_mmio, NVDEC_FALCON_DEBUGINFO, NVDEC_FALCON_DEBUGINFO_BOOT_SENTINEL);
    w32(nvdec_mmio, NVDEC_RISCV_BCR_CTRL, NVDEC_RISCV_BCR_CTRL_CORE_RISCV);

    uint64_t pkc = carveout_base + desc->manifest_offset;
    w32(nvdec_mmio, NVDEC_RISCV_BCR_PKCPARAM_LO, (uint32_t)((pkc >> 8) & 0xffffffffULL));
    w32(nvdec_mmio, NVDEC_RISCV_BCR_PKCPARAM_HI, (uint32_t)(pkc >> 40));

    uint64_t code = carveout_base + desc->code_offset;
    w32(nvdec_mmio, NVDEC_RISCV_BCR_FMCCODE_LO, (uint32_t)((code >> 8) & 0xffffffffULL));
    w32(nvdec_mmio, NVDEC_RISCV_BCR_FMCCODE_HI, (uint32_t)(code >> 40));

    uint64_t data = carveout_base + desc->data_offset;
    w32(nvdec_mmio, NVDEC_RISCV_BCR_FMCDATA_LO, (uint32_t)((data >> 8) & 0xffffffffULL));
    w32(nvdec_mmio, NVDEC_RISCV_BCR_FMCDATA_HI, (uint32_t)(data >> 40));

    w32(nvdec_mmio, NVDEC_RISCV_BCR_DMACFG_SEC, NVDEC_RISCV_BCR_DMACFG_SEC_GSCID(gscid));
    w32(nvdec_mmio, NVDEC_RISCV_BCR_DMACFG,
        NVDEC_RISCV_BCR_DMACFG_LOCAL_FB | NVDEC_RISCV_BCR_DMACFG_LOCK);
    w32(nvdec_mmio, NVDEC_RISCV_CPUCTL, NVDEC_RISCV_CPUCTL_STARTCPU);

    if (poll_reg_eq(nvdec_mmio, plat, NVDEC_RISCV_BR_RETCODE,
                    0x3u, NVDEC_RISCV_BR_RETCODE_PASS, timeout_us) != 0) {
        return -2;
    }
    if (poll_reg_eq(nvdec_mmio, plat, NVDEC_FALCON_DEBUGINFO,
                    0xffffffffu, 0u, timeout_us) != 0) {
        return -3;
    }
    return 0;
}

int tegra_nvdec_boot_riscv(const struct TegraMmioOps *nvdec_mmio,
                           const struct TegraNvdecPlatformOps *plat,
                           uint64_t carveout_base,
                           uint32_t timeout_us) {
    if (!nvdec_mmio || carveout_base == 0ULL) {
        return -1;
    }
    /* Fast path: if power domain kept NVDEC active, do not reboot (nvdec.c:205) */
    if (tegra_nvdec_is_active(nvdec_mmio)) {
        return 0;
    }
    int err = tegra_nvdec_boot_riscv_stage(nvdec_mmio, plat, carveout_base,
                                           TEGRA234_NVDEC_DEFAULT_GSCID,
                                           &kTegra234NvdecBlDesc, timeout_us);
    if (err != 0) {
        return err;
    }
    if (plat && plat->reset_assert_deassert) {
        err = plat->reset_assert_deassert(plat->ctx);
        if (err != 0) {
            return -4;
        }
    }
    err = tegra_nvdec_boot_riscv_stage(nvdec_mmio, plat, carveout_base,
                                       TEGRA234_NVDEC_DEFAULT_GSCID,
                                       &kTegra234NvdecOsDesc, timeout_us);
    if (err != 0) {
        return err;
    }
    tegra_nvdec_apply_cg_regs(nvdec_mmio);
    return 0;
}
