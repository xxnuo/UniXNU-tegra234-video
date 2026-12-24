#ifndef TEGRA_SMMU500_H
#define TEGRA_SMMU500_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Tegra234 ARM SMMU-500 stream inspection and opt-in bypass configuration.
 * Matches UniXNU-tegra234-nvme/TegraNvmeCore.h sequencing (verified on live Orin):
 *   - smmu0@0x08000000: host1x (0x27), nvdec (0x29), vic (0x34)  [dma-coherent=YES]
 *   - smmu2@0x12000000: nvenc (0x24)                             [dma-coherent=YES]
 */

#define TEGRA234_SMMU0_BASE             0x08000000ULL
#define TEGRA234_SMMU2_BASE             0x12000000ULL
#define TEGRA234_SMMU_MAP_BYTES         0x00002000u

#define TEGRA_SMMU_IDR0                 0x0020u
#define TEGRA_SMMU_SCR0                 0x0000u
#define TEGRA_SMMU_GFSR                 0x0048u
#define TEGRA_SMMU_SMR_BASE             0x0800u
#define TEGRA_SMMU_S2CR_BASE            0x0c00u

#define TEGRA_SMMU_SCR0_CLIENTPD        (1u << 0)
#define TEGRA_SMMU_SCR0_USFCFG          (1u << 10)
#define TEGRA_SMMU_SCR0_EXIDENABLE      (1u << 3)
#define TEGRA_SMMU_IDR0_SMS             (1u << 27)
#define TEGRA_SMMU_IDR0_EXIDS           (1u << 8)
#define TEGRA_SMMU_SMR_VALID            (1u << 31)
#define TEGRA_SMMU_S2CR_TYPE_MASK       0x00030000u
#define TEGRA_SMMU_S2CR_TYPE_TRANS      0x00000000u
#define TEGRA_SMMU_S2CR_TYPE_BYPASS     0x00010000u
#define TEGRA_SMMU_S2CR_EXIDVALID       (1u << 10)

enum TegraSmmuAction {
    TEGRA_SMMU_UNSUPPORTED = 0,
    TEGRA_SMMU_IO_ERROR,
    TEGRA_SMMU_FAULT_PENDING,
    TEGRA_SMMU_CONFLICT_AMBIGUOUS,
    TEGRA_SMMU_GLOBAL_BYPASS,
    TEGRA_SMMU_MATCHED_BYPASS,
    TEGRA_SMMU_UNMATCHED_BYPASS,
    TEGRA_SMMU_NEEDS_TRANSLATION,
    TEGRA_SMMU_MATCHED_FAULT,
    TEGRA_SMMU_UNMATCHED_FAULT
};

struct TegraSmmuIo {
    void *ctx;
    size_t register_bytes;
    uint32_t (*read32)(void *ctx, uint32_t offset);
    void (*write32)(void *ctx, uint32_t offset, uint32_t value);
    void (*barrier)(void *ctx);
};

struct TegraSmmuReport {
    enum TegraSmmuAction action;
    uint32_t idr0;
    uint32_t scr0;
    uint32_t gfsr;
    uint32_t num_smrg;
    uint32_t exids;
    uint32_t match_count;
    uint32_t matched_slot;
    uint32_t first_free_slot;
    uint32_t smr;
    uint32_t s2cr;
    int      has_free_slot;
};

static inline int tegra_smmu_exids_active(uint32_t idr0, uint32_t scr0) {
    return ((idr0 & TEGRA_SMMU_IDR0_EXIDS) != 0u) &&
           ((scr0 & TEGRA_SMMU_SCR0_EXIDENABLE) != 0u);
}

static inline uint32_t tegra_smmu_sid_mask(uint32_t idr0, uint32_t scr0) {
    if (tegra_smmu_exids_active(idr0, scr0)) {
        return 0xffffu;
    }
    uint32_t bits = (idr0 >> 9) & 0xfu;
    return (bits >= 16u) ? 0xffffu : ((1u << bits) - 1u);
}

static inline int tegra_smmu_slot_valid(uint32_t idr0, uint32_t scr0,
                                        uint32_t smr, uint32_t s2cr) {
    return tegra_smmu_exids_active(idr0, scr0)
        ? ((s2cr & TEGRA_SMMU_S2CR_EXIDVALID) != 0u)
        : ((smr & TEGRA_SMMU_SMR_VALID) != 0u);
}

static inline int tegra_smmu_smr_matches(uint32_t idr0, uint32_t scr0,
                                         uint32_t smr, uint16_t sid) {
    uint32_t sid_mask = tegra_smmu_sid_mask(idr0, scr0);
    uint32_t id = smr & 0xffffu;
    uint32_t mask = (smr >> 16) & (tegra_smmu_exids_active(idr0, scr0) ? 0xffffu : 0x7fffu);
    return ((((uint32_t)sid ^ id) & ~mask & sid_mask) == 0u) ? 1 : 0;
}

static inline struct TegraSmmuReport tegra_smmu_inspect_stream(const struct TegraSmmuIo *io,
                                                               uint16_t sid) {
    struct TegraSmmuReport rep = {};
    rep.action = TEGRA_SMMU_UNSUPPORTED;
    if (!io || !io->read32 || io->register_bytes < (TEGRA_SMMU_S2CR_BASE + 4u)) {
        return rep;
    }
    rep.idr0 = io->read32(io->ctx, TEGRA_SMMU_IDR0);
    rep.scr0 = io->read32(io->ctx, TEGRA_SMMU_SCR0);
    rep.gfsr = io->read32(io->ctx, TEGRA_SMMU_GFSR);
    rep.num_smrg = rep.idr0 & 0xffu;
    rep.exids = (uint32_t)tegra_smmu_exids_active(rep.idr0, rep.scr0);

    if (rep.scr0 & TEGRA_SMMU_SCR0_CLIENTPD) {
        rep.action = TEGRA_SMMU_GLOBAL_BYPASS;
        return rep;
    }
    if ((rep.idr0 & TEGRA_SMMU_IDR0_SMS) == 0u || rep.num_smrg == 0u ||
        (TEGRA_SMMU_S2CR_BASE + (size_t)rep.num_smrg * 4u) > io->register_bytes) {
        return rep;
    }
    if (rep.gfsr != 0u) {
        rep.action = TEGRA_SMMU_FAULT_PENDING;
        return rep;
    }
    uint32_t sid_mask = tegra_smmu_sid_mask(rep.idr0, rep.scr0);
    if (((uint32_t)sid & ~sid_mask) != 0u) {
        return rep;
    }

    for (uint32_t slot = 0u; slot < rep.num_smrg; slot++) {
        uint32_t smr = io->read32(io->ctx, TEGRA_SMMU_SMR_BASE + slot * 4u);
        uint32_t s2cr = io->read32(io->ctx, TEGRA_SMMU_S2CR_BASE + slot * 4u);
        if (!tegra_smmu_slot_valid(rep.idr0, rep.scr0, smr, s2cr)) {
            if (!rep.has_free_slot) {
                rep.has_free_slot = 1;
                rep.first_free_slot = slot;
            }
            continue;
        }
        if (tegra_smmu_smr_matches(rep.idr0, rep.scr0, smr, sid)) {
            if (rep.match_count == 0u) {
                rep.matched_slot = slot;
                rep.smr = smr;
                rep.s2cr = s2cr;
            }
            rep.match_count++;
        }
    }

    if (rep.match_count > 1u) {
        rep.action = TEGRA_SMMU_CONFLICT_AMBIGUOUS;
        return rep;
    }
    if (rep.match_count == 0u) {
        rep.action = (rep.scr0 & TEGRA_SMMU_SCR0_USFCFG)
            ? TEGRA_SMMU_UNMATCHED_FAULT
            : TEGRA_SMMU_UNMATCHED_BYPASS;
        return rep;
    }
    uint32_t type = rep.s2cr & TEGRA_SMMU_S2CR_TYPE_MASK;
    if (type == TEGRA_SMMU_S2CR_TYPE_BYPASS) {
        rep.action = TEGRA_SMMU_MATCHED_BYPASS;
    } else if (type == TEGRA_SMMU_S2CR_TYPE_TRANS) {
        rep.action = TEGRA_SMMU_NEEDS_TRANSLATION;
    } else {
        rep.action = TEGRA_SMMU_MATCHED_FAULT;
    }
    return rep;
}

static inline int tegra_smmu_configure_bypass(const struct TegraSmmuIo *io,
                                              uint16_t sid,
                                              struct TegraSmmuReport *out) {
    if (!io || !io->write32 || !io->barrier || !out) {
        return -1;
    }
    *out = tegra_smmu_inspect_stream(io, sid);
    if (out->action == TEGRA_SMMU_GLOBAL_BYPASS ||
        out->action == TEGRA_SMMU_MATCHED_BYPASS) {
        return 0;
    }
    if (out->action == TEGRA_SMMU_CONFLICT_AMBIGUOUS ||
        out->action == TEGRA_SMMU_FAULT_PENDING ||
        out->action == TEGRA_SMMU_IO_ERROR ||
        out->action == TEGRA_SMMU_UNSUPPORTED) {
        return -2;
    }
    /* Refuse to clobber a shared masked SMR entry covering multiple SIDs */
    if (out->match_count == 1u) {
        uint32_t mask = (out->smr >> 16) & (out->exids ? 0xffffu : 0x7fffu);
        if ((mask & tegra_smmu_sid_mask(out->idr0, out->scr0)) != 0u) {
            return -3;
        }
    }
    if (out->match_count == 0u && !out->has_free_slot) {
        return -4;
    }
    uint32_t slot = (out->match_count == 1u) ? out->matched_slot : out->first_free_slot;
    uint32_t smr_off = TEGRA_SMMU_SMR_BASE + slot * 4u;
    uint32_t s2cr_off = TEGRA_SMMU_S2CR_BASE + slot * 4u;
    uint32_t desired_smr = (out->exids ? 0u : TEGRA_SMMU_SMR_VALID) | (uint32_t)sid;
    uint32_t desired_s2cr = TEGRA_SMMU_S2CR_TYPE_BYPASS |
                            (out->exids ? TEGRA_SMMU_S2CR_EXIDVALID : 0u);

    io->write32(io->ctx, s2cr_off, TEGRA_SMMU_S2CR_TYPE_BYPASS);
    io->barrier(io->ctx);
    io->write32(io->ctx, smr_off, desired_smr);
    io->barrier(io->ctx);
    if (out->exids) {
        io->write32(io->ctx, s2cr_off, desired_s2cr);
        io->barrier(io->ctx);
    }
    uint32_t rb_smr = io->read32(io->ctx, smr_off);
    uint32_t rb_s2cr = io->read32(io->ctx, s2cr_off);
    if (rb_smr != desired_smr || rb_s2cr != desired_s2cr) {
        return -5;
    }
    *out = tegra_smmu_inspect_stream(io, sid);
    return (out->action == TEGRA_SMMU_MATCHED_BYPASS) ? 0 : -6;
}

#ifdef __cplusplus
}
#endif

#endif /* TEGRA_SMMU500_H */
