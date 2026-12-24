#ifndef ORIN_VIDEO_KEXT_COMMON_H
#define ORIN_VIDEO_KEXT_COMMON_H

#if defined(KERNEL) && defined(__APPLE__)

#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <pexpert/pexpert.h>

#include "TegraBpmp.h"
#include "TegraSmmu500.h"

namespace orin_video {

inline uint32_t mmioRead32(void *ctx, uint32_t off) {
    return reinterpret_cast<volatile uint32_t *>(ctx)[off >> 2];
}

inline void mmioWrite32(void *ctx, uint32_t off, uint32_t val) {
    reinterpret_cast<volatile uint32_t *>(ctx)[off >> 2] = val;
    __asm__ volatile("dmb oshst" ::: "memory");
}

inline void mmioBarrier(void *) {
    __asm__ volatile("dmb osh" ::: "memory");
}

inline void delayUs(void *, uint32_t us) {
    IODelay(us);
}

inline IOMemoryMap *mapPhysRange(uint64_t base, uint64_t size) {
    IODeviceMemory *mem = IODeviceMemory::withRange(base, size);
    if (!mem) {
        return nullptr;
    }
    IOMemoryMap *map = mem->map(kIOMapInhibitCache);
    mem->release();
    return map;
}

struct BpmpHandle {
    IOMemoryMap *hspMap = nullptr;
    IOMemoryMap *txMap  = nullptr;
    IOMemoryMap *rxMap  = nullptr;
    tegra_bpmp_t ctx    = {};
    bool ready          = false;

    bool init() {
        hspMap = mapPhysRange(TEGRA234_HSP_TOP0_PHYS, TEGRA234_HSP_TOP0_SIZE);
        txMap  = mapPhysRange(TEGRA234_BPMP_SHMEM_TX_PHYS, TEGRA234_BPMP_SHMEM_TX_SIZE);
        rxMap  = mapPhysRange(TEGRA234_BPMP_SHMEM_RX_PHYS, TEGRA234_BPMP_SHMEM_RX_SIZE);
        if (!hspMap || !txMap || !rxMap) {
            release();
            return false;
        }
        auto *hsp = reinterpret_cast<volatile uint8_t *>(hspMap->getVirtualAddress());
        auto *tx  = reinterpret_cast<volatile uint8_t *>(txMap->getVirtualAddress());
        auto *rx  = reinterpret_cast<volatile uint8_t *>(rxMap->getVirtualAddress());
        if (tegra_bpmp_init(&ctx, hsp, TEGRA234_HSP_TOP0_SIZE, tx, rx, delayUs, nullptr) != 0) {
            release();
            return false;
        }
        /* Match OrinPlatformMisc.cpp: reuse live synced channel without forcing resync */
        const uint32_t txState = *reinterpret_cast<volatile uint32_t *>(ctx.tx_queue + 4u);
        if (txState == TEGRA_IVC_STATE_ESTABLISHED) {
            ctx.synced = 1u;
        }
        uint32_t reply = 0u;
        if (tegra_bpmp_ping(&ctx, 0x56494431u, &reply) != 0) {
            if (tegra_bpmp_channel_sync(&ctx, 500000u) != 0 ||
                tegra_bpmp_ping(&ctx, 0x56494431u, &reply) != 0) {
                release();
                return false;
            }
        }
        ready = true;
        return true;
    }

    void release() {
        ready = false;
        if (rxMap)  { rxMap->release();  rxMap = nullptr; }
        if (txMap)  { txMap->release();  txMap = nullptr; }
        if (hspMap) { hspMap->release(); hspMap = nullptr; }
    }
};

inline bool powerUpModule(BpmpHandle &bpmp,
                          const char *name,
                          uint32_t pdId,
                          const uint32_t *clkIds,
                          uint32_t clkCount,
                          uint32_t resetId,
                          int64_t targetHz,
                          int64_t *outActualHz) {
    if (!bpmp.ready) {
        return false;
    }
    bool allOk = true;
    if (pdId != 0u) {
        int rc = tegra_bpmp_pg_set_state(&bpmp.ctx, pdId, BPMP_PG_STATE_ON);
        if (rc != 0) {
            IOLog("%s: BPMP PG_ON pd=0x%x rc=%d\n", name, pdId, rc);
            allOk = false;
        }
    }
    for (uint32_t i = 0u; i < clkCount; i++) {
        int rc = tegra_bpmp_clk_enable(&bpmp.ctx, clkIds[i]);
        if (rc != 0) {
            IOLog("%s: BPMP clk_enable clk=0x%x rc=%d\n", name, clkIds[i], rc);
            allOk = false;
        }
    }
    if (allOk && clkCount > 0u && targetHz > 0) {
        int64_t actual = 0;
        if (tegra_bpmp_clk_set_rate(&bpmp.ctx, clkIds[0], targetHz, &actual) == 0) {
            if (outActualHz) *outActualHz = actual;
        } else if (outActualHz) {
            (void)tegra_bpmp_clk_get_rate(&bpmp.ctx, clkIds[0], outActualHz);
        }
    }
    if (allOk && resetId != 0u) {
        int rc = tegra_bpmp_reset_deassert(&bpmp.ctx, resetId);
        if (rc != 0) {
            IOLog("%s: BPMP reset_deassert rst=0x%x rc=%d\n", name, resetId, rc);
            allOk = false;
        }
    }
    return allOk;
}

inline bool verifyOrBypassSmmu(uint64_t smmuBase, uint16_t sid, const char *name) {
    IOMemoryMap *map = mapPhysRange(smmuBase, TEGRA234_SMMU_MAP_BYTES);
    if (!map) {
        IOLog("%s: failed to map SMMU-500 0x%llx\n", name, (unsigned long long)smmuBase);
        return false;
    }
    auto *regs = reinterpret_cast<volatile uint32_t *>(map->getVirtualAddress());
    struct TegraSmmuIo io = { const_cast<uint32_t *>(regs), TEGRA234_SMMU_MAP_BYTES,
                              mmioRead32, mmioWrite32, mmioBarrier };
    struct TegraSmmuReport rep = tegra_smmu_inspect_stream(&io, sid);
    bool ok = false;

    if (rep.action == TEGRA_SMMU_GLOBAL_BYPASS ||
        rep.action == TEGRA_SMMU_MATCHED_BYPASS ||
        rep.action == TEGRA_SMMU_UNMATCHED_BYPASS) {
        IOLog("%s: SMMU 0x%llx sid=0x%x bypass active action=%u IDR0=0x%x sCR0=0x%x slot=%u\n",
              name, (unsigned long long)smmuBase, sid, (unsigned)rep.action,
              rep.idr0, rep.scr0, rep.matched_slot);
        ok = true;
    } else {
        uint32_t allowBypass = 0u;
        PE_parse_boot_argn("orin-video-smmu-bypass", &allowBypass, sizeof(allowBypass));
        if (allowBypass == 1u &&
            tegra_smmu_configure_bypass(&io, sid, &rep) == 0) {
            IOLog("%s: SMMU 0x%llx sid=0x%x reconfigured to bypass slot=%u SMR=0x%x S2CR=0x%x\n",
                  name, (unsigned long long)smmuBase, sid, rep.matched_slot, rep.smr, rep.s2cr);
            ok = true;
        } else {
            IOLog("%s: SMMU 0x%llx sid=0x%x not bypassed action=%u IDR0=0x%x sCR0=0x%x GFSR=0x%x\n",
                  name, (unsigned long long)smmuBase, sid, (unsigned)rep.action,
                  rep.idr0, rep.scr0, rep.gfsr);
        }
    }
    map->release();
    return ok;
}

} // namespace orin_video

#endif /* KERNEL && __APPLE__ */

#endif /* ORIN_VIDEO_KEXT_COMMON_H */
