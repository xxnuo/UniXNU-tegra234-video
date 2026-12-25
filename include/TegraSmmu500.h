#ifndef TEGRA_SMMU500_H
#define TEGRA_SMMU500_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Tegra234 ARM SMMU-500 stream inspection, dual-instance bypass, and
 * Stage-1 4K-page Context Bank configuration.
 * Matches tegra234.dtsi + arm-smmu-nvidia.c + OrinUsbXhci.cpp:
 *   - smmu_niso1 spans TWO interleaved instances that MUST be programmed identically:
 *       inst0 @ 0x08000000 (16 MiB) + inst1 @ 0x07000000 (16 MiB)
 *     hosting host1x (0x27), nvdec (0x29), vic (0x34)  [dma-coherent=YES]
 *   - smmu_niso0 @ 0x12000000: nvenc (0x24)            [dma-coherent=YES]
 */

#define TEGRA234_SMMU0_BASE             0x08000000ULL
#define TEGRA234_SMMU0_INST1_BASE       0x07000000ULL
#define TEGRA234_SMMU_NISO1_INST0_BASE  0x08000000ULL
#define TEGRA234_SMMU_NISO1_INST1_BASE  0x07000000ULL
#define TEGRA234_SMMU2_BASE             0x12000000ULL
#define TEGRA234_SMMU_MAP_BYTES         0x00002000u
#define TEGRA234_SMMU_FULL_MAP_BYTES    0x01000000u

#define TEGRA_SMMU_SCR0                 0x0000u
#define TEGRA_SMMU_IDR0                 0x0020u
#define TEGRA_SMMU_IDR1                 0x0024u
#define TEGRA_SMMU_IDR2                 0x0028u
#define TEGRA_SMMU_GFSR                 0x0048u
#define TEGRA_SMMU_TLBIALLNSNH          0x0060u
#define TEGRA_SMMU_TLBGSYNC             0x0070u
#define TEGRA_SMMU_TLBGSTATUS           0x0074u
#define TEGRA_SMMU_SMR_BASE             0x0800u
#define TEGRA_SMMU_S2CR_BASE            0x0c00u

#define TEGRA_SMMU_SCR0_CLIENTPD        (1u << 0)
#define TEGRA_SMMU_SCR0_EXIDENABLE      (1u << 3)
#define TEGRA_SMMU_SCR0_USFCFG          (1u << 10)
/* L4T Tegra234 active sCR0 minus USFCFG so unmatched streams continue to bypass */
#define TEGRA_SMMU_SCR0_L4T_NO_USF      0x00201806u

#define TEGRA_SMMU_IDR0_S1TS            (1u << 30)
#define TEGRA_SMMU_IDR0_SMS             (1u << 27)
#define TEGRA_SMMU_IDR0_EXIDS           (1u << 8)
#define TEGRA_SMMU_IDR1_PAGESIZE_64K    (1u << 31)
#define TEGRA_SMMU_IDR1_NUMPAGENDXB_SH  28u
#define TEGRA_SMMU_IDR1_NUMS2CB_SH      16u
#define TEGRA_SMMU_IDR2_PTFSV8_4K       (1u << 12)

#define TEGRA_SMMU_SMR_VALID            (1u << 31)
/* tegra234.dtsi stream-match-mask = <0x7f80>: upper bits [14:7] carry TBU index */
#define TEGRA234_SMMU_SMR_TBU_MASK      0x7f80u
#define TEGRA_SMMU_S2CR_CBNDX_MASK      0x000000ffu
#define TEGRA_SMMU_S2CR_TYPE_MASK       0x00030000u
#define TEGRA_SMMU_S2CR_TYPE_TRANS      0x00000000u
#define TEGRA_SMMU_S2CR_TYPE_BYPASS     0x00010000u
#define TEGRA_SMMU_S2CR_EXIDVALID       (1u << 10)

/* GR1 & Stage-1 Context Bank offsets (relative to GR1 base / CBn base) */
#define TEGRA_SMMU_GR1_CBA2R_OFF        0x0800u
#define TEGRA_SMMU_CBA2R_VA64           0x00000001u
#define TEGRA_SMMU_CBAR_S1_BPS2         0x0001f300u

#define TEGRA_SMMU_CB_SCTLR             0x000u
#define TEGRA_SMMU_CB_ACTLR             0x004u
#define TEGRA_SMMU_CB_TCR2              0x010u
#define TEGRA_SMMU_CB_TTBR0_LO          0x020u
#define TEGRA_SMMU_CB_TTBR0_HI          0x024u
#define TEGRA_SMMU_CB_TTBR1_LO          0x028u
#define TEGRA_SMMU_CB_TTBR1_HI          0x02cu
#define TEGRA_SMMU_CB_TCR               0x030u
#define TEGRA_SMMU_CB_MAIR0             0x038u
#define TEGRA_SMMU_CB_MAIR1             0x03cu
#define TEGRA_SMMU_CB_FSR               0x058u
#define TEGRA_SMMU_CB_FAR_LO            0x060u
#define TEGRA_SMMU_CB_FAR_HI            0x064u
#define TEGRA_SMMU_CB_TLBIASID          0x610u
#define TEGRA_SMMU_CB_TLBIALL           0x618u
#define TEGRA_SMMU_CB_TLBSYNC           0x7f0u
#define TEGRA_SMMU_CB_TLBSTATUS         0x7f4u

#define TEGRA_SMMU_CB_SCTLR_M           (1u << 0)
#define TEGRA_SMMU_CB_SCTLR_ENABLE      0x00000167u /* M|TRE|AFE|CFRE|CFIE|HUPCF */
#define TEGRA_SMMU_CB_ACTLR_L4T         0x00000001u
#define TEGRA_SMMU_CB_TCR_48BIT_4K      0x00802010u /* T0SZ=16 (4-level 4K), SH0=OS, EPD1=1 */
#define TEGRA_SMMU_CB_TCR2_OA48_AS16    0x00038075u /* PASize=48b, AS=16b, TBI0/1, SEP=48b */
#define TEGRA_SMMU_CB_MAIR0_NC_WB       0xf404ff44u /* Attr0=0x44 Normal-NC, Attr1=0xff WB */
#define TEGRA_SMMU_CB_FSR_FAULT_MASK    0xc00001feu

/* ARMv8-A VMSAv8-64 Stage-1 4 KiB granule descriptors (Tegra234 walk-cache erratum: 4K only) */
#define TEGRA_SMMU_PTE_TABLE            0x3ULL
#define TEGRA_SMMU_PTE_ADDR_MASK        0x0000fffffffff000ULL
#define TEGRA_SMMU_PTE_PAGE_4K_RW       ((3ULL << 53) | /* UXN|PXN */ \
                                         (1ULL << 11) | /* nG */      \
                                         (1ULL << 10) | /* AF */      \
                                         (3ULL << 8)  | /* SH_IS */   \
                                         (1ULL << 6)  | /* AP RW */   \
                                         (1ULL << 2)  | /* Attr1 WB */\
                                         3ULL)          /* L3 4K Page */

/* Default 1 GiB Stage-1 IOVA window [0x80000000, 0xC0000000) -> L0[0], L1[2], L2[0..511] */
#define TEGRA_SMMU_S1_IOVA_BASE         0x80000000ULL
#define TEGRA_SMMU_S1_IOVA_BYTES        0x40000000ULL
#define TEGRA_SMMU_S1_PAGE_BYTES        4096u
#define TEGRA_SMMU_S1_TOTAL_PAGES       (uint32_t)(TEGRA_SMMU_S1_IOVA_BYTES / TEGRA_SMMU_S1_PAGE_BYTES)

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
    /* Refuse to clobber a shared masked SMR entry covering multiple 7-bit Tegra SIDs
     * (allow Tegra234 TBU index mask 0x7f80 in bits [14:7]). */
    uint32_t tbu_mask_bits = 0u;
    if (out->match_count == 1u) {
        uint32_t mask = (out->smr >> 16) & (out->exids ? 0xffffu : 0x7fffu);
        uint32_t sid_bits_mask = tegra_smmu_sid_mask(out->idr0, out->scr0) & ~TEGRA234_SMMU_SMR_TBU_MASK;
        if ((mask & sid_bits_mask) != 0u) {
            return -3;
        }
        tbu_mask_bits = out->smr & (TEGRA234_SMMU_SMR_TBU_MASK << 16);
    } else if (sid <= 0x7fu && tegra_smmu_sid_mask(out->idr0, out->scr0) >= 0x7fffu) {
        tbu_mask_bits = (TEGRA234_SMMU_SMR_TBU_MASK << 16);
    }
    if (out->match_count == 0u && !out->has_free_slot) {
        return -4;
    }
    uint32_t slot = (out->match_count == 1u) ? out->matched_slot : out->first_free_slot;
    uint32_t smr_off = TEGRA_SMMU_SMR_BASE + slot * 4u;
    uint32_t s2cr_off = TEGRA_SMMU_S2CR_BASE + slot * 4u;
    uint32_t desired_smr = (out->exids ? 0u : TEGRA_SMMU_SMR_VALID) | tbu_mask_bits | (uint32_t)sid;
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

static inline int tegra_smmu_is_bypass_active(enum TegraSmmuAction action) {
    return (action == TEGRA_SMMU_GLOBAL_BYPASS ||
            action == TEGRA_SMMU_MATCHED_BYPASS ||
            action == TEGRA_SMMU_UNMATCHED_BYPASS) ? 1 : 0;
}

/* Inspect & configure bypass identically across dual-instance smmu_niso1 (0x08000000 + 0x07000000) */
static inline int tegra_smmu_configure_bypass_pair(const struct TegraSmmuIo *io0,
                                                   const struct TegraSmmuIo *io1,
                                                   uint16_t sid,
                                                   struct TegraSmmuReport *out0,
                                                   struct TegraSmmuReport *out1) {
    if (!io0 || !io1 || !out0 || !out1) {
        return -1;
    }
    int rc0 = tegra_smmu_configure_bypass(io0, sid, out0);
    if (rc0 != 0) {
        *out1 = tegra_smmu_inspect_stream(io1, sid);
        return rc0;
    }
    int rc1 = tegra_smmu_configure_bypass(io1, sid, out1);
    if (rc1 != 0) {
        return rc1 - 10;
    }
    return 0;
}

static inline uint32_t tegra_smmu_page_size(uint32_t idr1) {
    return (idr1 & TEGRA_SMMU_IDR1_PAGESIZE_64K) ? 0x10000u : 0x1000u;
}

static inline uint32_t tegra_smmu_cb_offset(uint32_t idr1, uint32_t cb) {
    uint32_t num_pages = 1u << (((idr1 >> TEGRA_SMMU_IDR1_NUMPAGENDXB_SH) & 0x7u) + 1u);
    return (num_pages + cb) * tegra_smmu_page_size(idr1);
}

struct TegraSmmuStage1Config {
    uint16_t sid;
    uint16_t asid;
    uint32_t cb;
    uint32_t cb_off;
    uint32_t page_size;
    uint32_t slot[2];
    uint32_t orig_scr0[2];
    uint32_t orig_smr[2];
    uint32_t orig_s2cr[2];
    int      active;
};

static inline int tegra_smmu_global_tlb_sync_one(const struct TegraSmmuIo *io) {
    if (!io || !io->read32 || !io->write32 || !io->barrier) return -1;
    io->barrier(io->ctx);
    io->write32(io->ctx, TEGRA_SMMU_TLBIALLNSNH, 0u);
    io->write32(io->ctx, TEGRA_SMMU_TLBGSYNC, 0u);
    io->barrier(io->ctx);
    for (uint32_t i = 0u; i < 4096u; i++) {
        if ((io->read32(io->ctx, TEGRA_SMMU_TLBGSTATUS) & 1u) == 0u) {
            io->barrier(io->ctx);
            return 0;
        }
    }
    return -1;
}

static inline int tegra_smmu_stage1_tlb_sync_pair(const struct TegraSmmuIo *io0,
                                                  const struct TegraSmmuIo *io1,
                                                  const struct TegraSmmuStage1Config *cfg) {
    if (!io0 || !io1 || !cfg || cfg->cb_off == 0u) return -1;
    const struct TegraSmmuIo *ios[2] = { io0, io1 };
    for (uint32_t k = 0u; k < 2u; k++) {
        ios[k]->barrier(ios[k]->ctx);
        ios[k]->write32(ios[k]->ctx, cfg->cb_off + TEGRA_SMMU_CB_TLBIALL, 0u);
        ios[k]->write32(ios[k]->ctx, cfg->cb_off + TEGRA_SMMU_CB_TLBSYNC, 0xffffffffu);
        ios[k]->barrier(ios[k]->ctx);
    }
    for (uint32_t i = 0u; i < 4096u; i++) {
        uint32_t st0 = io0->read32(io0->ctx, cfg->cb_off + TEGRA_SMMU_CB_TLBSTATUS) & 1u;
        uint32_t st1 = io1->read32(io1->ctx, cfg->cb_off + TEGRA_SMMU_CB_TLBSTATUS) & 1u;
        if ((st0 | st1) == 0u) {
            io0->barrier(io0->ctx);
            io1->barrier(io1->ctx);
            return 0;
        }
    }
    return -1;
}

static inline void tegra_smmu_stage1_disable_pair(const struct TegraSmmuIo *io0,
                                                  const struct TegraSmmuIo *io1,
                                                  struct TegraSmmuStage1Config *cfg) {
    if (!io0 || !io1 || !cfg) return;
    const struct TegraSmmuIo *ios[2] = { io0, io1 };
    for (uint32_t k = 0u; k < 2u; k++) {
        if (!ios[k]->write32 || !ios[k]->barrier) continue;
        if (cfg->slot[k] != 0xffffffffu) {
            ios[k]->write32(ios[k]->ctx, TEGRA_SMMU_SMR_BASE + cfg->slot[k] * 4u, cfg->orig_smr[k]);
            ios[k]->write32(ios[k]->ctx, TEGRA_SMMU_S2CR_BASE + cfg->slot[k] * 4u, cfg->orig_s2cr[k]);
            ios[k]->write32(ios[k]->ctx, TEGRA_SMMU_SCR0, cfg->orig_scr0[k]);
        }
        if (cfg->cb_off != 0u && cfg->cb_off + 0x800u <= ios[k]->register_bytes) {
            ios[k]->write32(ios[k]->ctx, cfg->cb_off + TEGRA_SMMU_CB_SCTLR, 0u);
        }
        ios[k]->barrier(ios[k]->ctx);
        (void)tegra_smmu_global_tlb_sync_one(ios[k]);
    }
    cfg->active = 0;
}

/*
 * Program an identical Stage-1 4K-page Context Bank across BOTH smmu_niso1 instances
 * (0x08000000 + 0x07000000) for `sid` (e.g. TEGRA234_SID_NVDEC = 0x29).
 * Rolls back cleanly and returns < 0 on any capability mismatch, conflict, or fault.
 */
static inline int tegra_smmu_stage1_enable_pair(const struct TegraSmmuIo *io0,
                                                const struct TegraSmmuIo *io1,
                                                uint16_t sid,
                                                uint16_t asid,
                                                uint64_t l0_phys,
                                                struct TegraSmmuStage1Config *out_cfg) {
    if (!io0 || !io1 || !out_cfg || !io0->read32 || !io0->write32 || !io0->barrier ||
        !io1->read32 || !io1->write32 || !io1->barrier) {
        return -1;
    }
    if (l0_phys == 0ULL || (l0_phys & 0xfffULL) != 0ULL || (l0_phys >> 40) != 0ULL) {
        return -1;
    }
    *out_cfg = {};
    out_cfg->sid = sid;
    out_cfg->asid = asid;
    out_cfg->slot[0] = 0xffffffffu;
    out_cfg->slot[1] = 0xffffffffu;

    const struct TegraSmmuIo *ios[2] = { io0, io1 };
    uint32_t idr0[2] = {}, idr1[2] = {}, idr2[2] = {}, scr0[2] = {};
    uint32_t chosen_slot[2] = { 0xffffffffu, 0xffffffffu };
    uint32_t exids[2] = {};
    uint64_t cb_used_lo = 0ULL;
    uint64_t cb_used_hi = 0ULL;

    for (uint32_t k = 0u; k < 2u; k++) {
        if (ios[k]->register_bytes < (TEGRA_SMMU_S2CR_BASE + 4u)) return -2;
        idr0[k] = ios[k]->read32(ios[k]->ctx, TEGRA_SMMU_IDR0);
        idr1[k] = ios[k]->read32(ios[k]->ctx, TEGRA_SMMU_IDR1);
        idr2[k] = ios[k]->read32(ios[k]->ctx, TEGRA_SMMU_IDR2);
        scr0[k] = ios[k]->read32(ios[k]->ctx, TEGRA_SMMU_SCR0);
        uint32_t gfsr = ios[k]->read32(ios[k]->ctx, TEGRA_SMMU_GFSR);
        uint32_t num_smrg = idr0[k] & 0xffu;
        uint32_t num_cb = idr1[k] & 0xffu;
        uint32_t num_s2cb = (idr1[k] >> TEGRA_SMMU_IDR1_NUMS2CB_SH) & 0xffu;
        if ((idr0[k] & TEGRA_SMMU_IDR0_S1TS) == 0u ||
            (idr0[k] & TEGRA_SMMU_IDR0_SMS) == 0u ||
            (idr2[k] & TEGRA_SMMU_IDR2_PTFSV8_4K) == 0u ||
            num_smrg == 0u || num_cb <= num_s2cb || gfsr != 0u ||
            (TEGRA_SMMU_S2CR_BASE + (size_t)num_smrg * 4u) > ios[k]->register_bytes) {
            return -2;
        }
        exids[k] = (uint32_t)tegra_smmu_exids_active(idr0[k], scr0[k]);
        uint32_t sid_mask = tegra_smmu_sid_mask(idr0[k], scr0[k]);
        if (((uint32_t)sid & ~sid_mask) != 0u) return -2;

        uint32_t match_cnt = 0u;
        uint32_t matched = 0xffffffffu;
        uint32_t first_free = 0xffffffffu;
        uint32_t smrg_cap = (num_smrg > 128u) ? 128u : num_smrg;
        for (uint32_t s = 0u; s < smrg_cap; s++) {
            uint32_t smr = ios[k]->read32(ios[k]->ctx, TEGRA_SMMU_SMR_BASE + s * 4u);
            uint32_t s2cr = ios[k]->read32(ios[k]->ctx, TEGRA_SMMU_S2CR_BASE + s * 4u);
            if (!tegra_smmu_slot_valid(idr0[k], scr0[k], smr, s2cr)) {
                if (first_free == 0xffffffffu) first_free = s;
                continue;
            }
            if (tegra_smmu_smr_matches(idr0[k], scr0[k], smr, sid)) {
                uint32_t mask = (smr >> 16) & (exids[k] ? 0xffffu : 0x7fffu);
                if ((mask & (sid_mask & ~TEGRA234_SMMU_SMR_TBU_MASK)) != 0u) {
                    return -3; /* Refuse to hijack shared multi-SID masked SMR */
                }
                if (match_cnt == 0u) matched = s;
                match_cnt++;
                continue;
            }
            if ((s2cr & TEGRA_SMMU_S2CR_TYPE_MASK) == TEGRA_SMMU_S2CR_TYPE_TRANS) {
                uint32_t ref_cb = s2cr & TEGRA_SMMU_S2CR_CBNDX_MASK;
                if (ref_cb < 64u) cb_used_lo |= (1ULL << ref_cb);
                else if (ref_cb < 128u) cb_used_hi |= (1ULL << (ref_cb - 64u));
                /* Never clear CLIENTPD if an unrelated valid SMR points to a dead CB */
                if ((scr0[k] & TEGRA_SMMU_SCR0_CLIENTPD) != 0u) {
                    uint32_t ref_off = tegra_smmu_cb_offset(idr1[k], ref_cb);
                    if (ref_off + 4u > ios[k]->register_bytes ||
                        (ios[k]->read32(ios[k]->ctx, ref_off + TEGRA_SMMU_CB_SCTLR) &
                         TEGRA_SMMU_CB_SCTLR_M) == 0u) {
                        return -3;
                    }
                }
            }
        }
        if (match_cnt > 1u) return -3;
        chosen_slot[k] = (match_cnt == 1u) ? matched : first_free;
        if (chosen_slot[k] == 0xffffffffu) return -4;
    }

    if (tegra_smmu_page_size(idr1[0]) != tegra_smmu_page_size(idr1[1])) {
        return -2;
    }
    const uint32_t page_sz = tegra_smmu_page_size(idr1[0]);
    const uint32_t num_cb0 = idr1[0] & 0xffu;
    const uint32_t num_cb1 = idr1[1] & 0xffu;
    const uint32_t num_cb = (num_cb0 < num_cb1) ? num_cb0 : num_cb1;
    const uint32_t s2cb0 = (idr1[0] >> TEGRA_SMMU_IDR1_NUMS2CB_SH) & 0xffu;
    const uint32_t s2cb1 = (idr1[1] >> TEGRA_SMMU_IDR1_NUMS2CB_SH) & 0xffu;
    const uint32_t first_s1cb = (s2cb0 > s2cb1) ? s2cb0 : s2cb1;

    uint32_t free_cb = 0xffffffffu;
    uint32_t cb_off = 0u;
    for (uint32_t cb = first_s1cb; cb < num_cb; cb++) {
        int used = (cb < 64u) ? ((cb_used_lo & (1ULL << cb)) != 0ULL)
                              : ((cb < 128u) && ((cb_used_hi & (1ULL << (cb - 64u))) != 0ULL));
        if (used) continue;
        uint32_t off0 = tegra_smmu_cb_offset(idr1[0], cb);
        uint32_t off1 = tegra_smmu_cb_offset(idr1[1], cb);
        if (off0 != off1) continue;
        if (off0 + 0x800u > io0->register_bytes || off0 + 0x800u > io1->register_bytes) continue;
        if (page_sz + TEGRA_SMMU_GR1_CBA2R_OFF + cb * 4u + 4u > io0->register_bytes ||
            page_sz + TEGRA_SMMU_GR1_CBA2R_OFF + cb * 4u + 4u > io1->register_bytes) continue;
        uint32_t sctlr0 = io0->read32(io0->ctx, off0 + TEGRA_SMMU_CB_SCTLR);
        uint32_t sctlr1 = io1->read32(io1->ctx, off0 + TEGRA_SMMU_CB_SCTLR);
        if (((sctlr0 | sctlr1) & TEGRA_SMMU_CB_SCTLR_M) == 0u) {
            free_cb = cb;
            cb_off = off0;
            break;
        }
    }
    if (free_cb == 0xffffffffu) {
        return -5;
    }

    out_cfg->cb = free_cb;
    out_cfg->cb_off = cb_off;
    out_cfg->page_size = page_sz;
    for (uint32_t k = 0u; k < 2u; k++) {
        out_cfg->slot[k] = chosen_slot[k];
        out_cfg->orig_scr0[k] = scr0[k];
        out_cfg->orig_smr[k] = ios[k]->read32(ios[k]->ctx, TEGRA_SMMU_SMR_BASE + chosen_slot[k] * 4u);
        out_cfg->orig_s2cr[k] = ios[k]->read32(ios[k]->ctx, TEGRA_SMMU_S2CR_BASE + chosen_slot[k] * 4u);
    }

    const uint64_t ttbr0 = ((uint64_t)asid << 48) | (l0_phys & TEGRA_SMMU_PTE_ADDR_MASK);
    const uint64_t ttbr1 = ((uint64_t)asid << 48);

    for (uint32_t k = 0u; k < 2u; k++) {
        ios[k]->write32(ios[k]->ctx, cb_off + TEGRA_SMMU_CB_SCTLR, 0u);
        ios[k]->barrier(ios[k]->ctx);
        ios[k]->write32(ios[k]->ctx, page_sz + TEGRA_SMMU_GR1_CBA2R_OFF + free_cb * 4u,
                        TEGRA_SMMU_CBA2R_VA64);
        ios[k]->write32(ios[k]->ctx, page_sz + free_cb * 4u, TEGRA_SMMU_CBAR_S1_BPS2);
        ios[k]->write32(ios[k]->ctx, cb_off + TEGRA_SMMU_CB_ACTLR, TEGRA_SMMU_CB_ACTLR_L4T);
        ios[k]->write32(ios[k]->ctx, cb_off + TEGRA_SMMU_CB_TCR2, TEGRA_SMMU_CB_TCR2_OA48_AS16);
        ios[k]->write32(ios[k]->ctx, cb_off + TEGRA_SMMU_CB_TCR, TEGRA_SMMU_CB_TCR_48BIT_4K);
        ios[k]->write32(ios[k]->ctx, cb_off + TEGRA_SMMU_CB_TTBR0_LO, (uint32_t)(ttbr0 & 0xffffffffULL));
        ios[k]->write32(ios[k]->ctx, cb_off + TEGRA_SMMU_CB_TTBR0_HI, (uint32_t)(ttbr0 >> 32));
        ios[k]->write32(ios[k]->ctx, cb_off + TEGRA_SMMU_CB_TTBR1_LO, (uint32_t)(ttbr1 & 0xffffffffULL));
        ios[k]->write32(ios[k]->ctx, cb_off + TEGRA_SMMU_CB_TTBR1_HI, (uint32_t)(ttbr1 >> 32));
        ios[k]->write32(ios[k]->ctx, cb_off + TEGRA_SMMU_CB_MAIR0, TEGRA_SMMU_CB_MAIR0_NC_WB);
        ios[k]->write32(ios[k]->ctx, cb_off + TEGRA_SMMU_CB_MAIR1, 0xffffffffu);
        uint32_t cur_fsr = ios[k]->read32(ios[k]->ctx, cb_off + TEGRA_SMMU_CB_FSR);
        if (cur_fsr != 0u) {
            ios[k]->write32(ios[k]->ctx, cb_off + TEGRA_SMMU_CB_FSR, cur_fsr);
        }
        ios[k]->barrier(ios[k]->ctx);
    }
    if (tegra_smmu_stage1_tlb_sync_pair(io0, io1, out_cfg) != 0) {
        tegra_smmu_stage1_disable_pair(io0, io1, out_cfg);
        return -6;
    }

    for (uint32_t k = 0u; k < 2u; k++) {
        ios[k]->write32(ios[k]->ctx, cb_off + TEGRA_SMMU_CB_SCTLR, TEGRA_SMMU_CB_SCTLR_ENABLE);
        ios[k]->barrier(ios[k]->ctx);
        if ((ios[k]->read32(ios[k]->ctx, cb_off + TEGRA_SMMU_CB_SCTLR) & TEGRA_SMMU_CB_SCTLR_M) == 0u) {
            tegra_smmu_stage1_disable_pair(io0, io1, out_cfg);
            return -6;
        }
        uint32_t tbu_mask = (sid <= 0x7fu && tegra_smmu_sid_mask(idr0[k], scr0[k]) >= 0x7fffu)
            ? (TEGRA234_SMMU_SMR_TBU_MASK << 16) : 0u;
        uint32_t s2cr_val = TEGRA_SMMU_S2CR_TYPE_TRANS | (free_cb & TEGRA_SMMU_S2CR_CBNDX_MASK) |
                            (exids[k] ? TEGRA_SMMU_S2CR_EXIDVALID : 0u);
        uint32_t smr_val = (exids[k] ? 0u : TEGRA_SMMU_SMR_VALID) | tbu_mask | (uint32_t)sid;

        uint32_t cur_gfsr = ios[k]->read32(ios[k]->ctx, TEGRA_SMMU_GFSR);
        if (cur_gfsr != 0u) {
            ios[k]->write32(ios[k]->ctx, TEGRA_SMMU_GFSR, cur_gfsr);
        }
        ios[k]->write32(ios[k]->ctx, TEGRA_SMMU_S2CR_BASE + chosen_slot[k] * 4u, s2cr_val);
        ios[k]->barrier(ios[k]->ctx);
        ios[k]->write32(ios[k]->ctx, TEGRA_SMMU_SMR_BASE + chosen_slot[k] * 4u, smr_val);
        ios[k]->barrier(ios[k]->ctx);
        if (exids[k]) {
            ios[k]->write32(ios[k]->ctx, TEGRA_SMMU_S2CR_BASE + chosen_slot[k] * 4u, s2cr_val);
            ios[k]->barrier(ios[k]->ctx);
        }
        (void)tegra_smmu_global_tlb_sync_one(ios[k]);
        if ((scr0[k] & (TEGRA_SMMU_SCR0_CLIENTPD | TEGRA_SMMU_SCR0_USFCFG)) != 0u) {
            uint32_t new_scr0 = (scr0[k] & TEGRA_SMMU_SCR0_CLIENTPD)
                ? ((scr0[k] & ~(TEGRA_SMMU_SCR0_CLIENTPD | TEGRA_SMMU_SCR0_USFCFG)) |
                   (TEGRA_SMMU_SCR0_L4T_NO_USF & ~(TEGRA_SMMU_SCR0_EXIDENABLE)))
                : (scr0[k] & ~TEGRA_SMMU_SCR0_USFCFG);
            ios[k]->write32(ios[k]->ctx, TEGRA_SMMU_SCR0, new_scr0);
            ios[k]->barrier(ios[k]->ctx);
            (void)tegra_smmu_global_tlb_sync_one(ios[k]);
        }
    }

    for (uint32_t k = 0u; k < 2u; k++) {
        uint32_t rb_scr0 = ios[k]->read32(ios[k]->ctx, TEGRA_SMMU_SCR0);
        uint32_t post_gfsr = ios[k]->read32(ios[k]->ctx, TEGRA_SMMU_GFSR);
        uint32_t post_fsr = ios[k]->read32(ios[k]->ctx, cb_off + TEGRA_SMMU_CB_FSR);
        if ((rb_scr0 & TEGRA_SMMU_SCR0_CLIENTPD) != 0u ||
            post_gfsr != 0u ||
            (post_fsr & TEGRA_SMMU_CB_FSR_FAULT_MASK) != 0u) {
            tegra_smmu_stage1_disable_pair(io0, io1, out_cfg);
            return -7;
        }
    }

    out_cfg->active = 1;
    return 0;
}

/* Populate 4 KiB L3 page descriptors (validates 4K alignment & 40-bit Tegra234 PA) */
static inline int tegra_smmu_l3_map_4k(uint64_t *l3_table,
                                       uint32_t start_idx,
                                       uint32_t page_count,
                                       uint64_t phys_base) {
    if (!l3_table || page_count == 0u || start_idx + page_count > 512u) return -1;
    if (phys_base == 0ULL || (phys_base & 0xfffULL) != 0ULL) return -1;
    uint64_t end_pa = phys_base + (uint64_t)page_count * 4096ULL;
    if (end_pa < phys_base || (end_pa > (1ULL << 40))) return -1;
    for (uint32_t i = 0u; i < page_count; i++) {
        uint64_t pa = phys_base + (uint64_t)i * 4096ULL;
        l3_table[start_idx + i] = (pa & TEGRA_SMMU_PTE_ADDR_MASK) | TEGRA_SMMU_PTE_PAGE_4K_RW;
    }
    return 0;
}

static inline void tegra_smmu_l3_unmap_4k(uint64_t *l3_table,
                                          uint32_t start_idx,
                                          uint32_t page_count) {
    if (!l3_table || start_idx >= 512u) return;
    uint32_t end = start_idx + page_count;
    if (end > 512u) end = 512u;
    for (uint32_t i = start_idx; i < end; i++) {
        l3_table[i] = 0ULL;
    }
}

#ifdef __cplusplus
}
#endif

#endif /* TEGRA_SMMU500_H */
