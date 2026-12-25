#ifndef ORIN_VIDEO_KEXT_COMMON_H
#define ORIN_VIDEO_KEXT_COMMON_H

#if defined(KERNEL) && defined(__APPLE__)

#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <pexpert/pexpert.h>

#include "OrinVideoABI.h"
#include "TegraBpmp.h"
#include "TegraSmmu500.h"

namespace orin_video {

inline void *allocZero(size_t bytes) {
    if (bytes == 0u) {
        return nullptr;
    }
    void *p = IOMalloc(static_cast<vm_size_t>(bytes));
    if (p) {
        bzero(p, bytes);
    }
    return p;
}

inline void dcacheCleanInvRange(const void *ptr, size_t bytes) {
    if (!ptr || bytes == 0u) {
        return;
    }
    uintptr_t p = reinterpret_cast<uintptr_t>(ptr) & ~63ULL;
    uintptr_t end = (reinterpret_cast<uintptr_t>(ptr) + bytes + 63ULL) & ~63ULL;
    for (; p < end; p += 64ULL) {
        __asm__ volatile("dc civac, %0" :: "r"(p) : "memory");
    }
    __asm__ volatile("dsb sy" ::: "memory");
}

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

/*
 * Check and (when orin-video-smmu-bypass=1) program BOTH interleaved instances
 * of a dual-instance Tegra234 ARM SMMU-500 (e.g. smmu_niso1 @ 0x08000000 + 0x07000000).
 * Matches OrinUsbXhci.cpp dual-instance smmu_niso1 bring-up pattern.
 */
inline bool verifyOrBypassSmmuDual(uint64_t smmuBase0,
                                   uint64_t smmuBase1,
                                   uint16_t sid,
                                   const char *name) {
    IOMemoryMap *map0 = mapPhysRange(smmuBase0, TEGRA234_SMMU_MAP_BYTES);
    IOMemoryMap *map1 = mapPhysRange(smmuBase1, TEGRA234_SMMU_MAP_BYTES);
    if (!map0 || !map1) {
        IOLog("%s: failed to map dual SMMU-500 (0x%llx=%p 0x%llx=%p)\n",
              name,
              (unsigned long long)smmuBase0, map0,
              (unsigned long long)smmuBase1, map1);
        if (map0) map0->release();
        if (map1) map1->release();
        return false;
    }
    auto *regs0 = reinterpret_cast<volatile uint32_t *>(map0->getVirtualAddress());
    auto *regs1 = reinterpret_cast<volatile uint32_t *>(map1->getVirtualAddress());
    struct TegraSmmuIo io0 = { const_cast<uint32_t *>(regs0), TEGRA234_SMMU_MAP_BYTES,
                               mmioRead32, mmioWrite32, mmioBarrier };
    struct TegraSmmuIo io1 = { const_cast<uint32_t *>(regs1), TEGRA234_SMMU_MAP_BYTES,
                               mmioRead32, mmioWrite32, mmioBarrier };
    struct TegraSmmuReport rep0 = tegra_smmu_inspect_stream(&io0, sid);
    struct TegraSmmuReport rep1 = tegra_smmu_inspect_stream(&io1, sid);

    bool ok0 = tegra_smmu_is_bypass_active(rep0.action) != 0;
    bool ok1 = tegra_smmu_is_bypass_active(rep1.action) != 0;
    bool ok = ok0 && ok1;

    if (ok) {
        IOLog("%s: dual SMMU sid=0x%x bypass active (0x%llx: act=%u sCR0=0x%x slot=%u; 0x%llx: act=%u sCR0=0x%x slot=%u)\n",
              name, sid,
              (unsigned long long)smmuBase0, (unsigned)rep0.action, rep0.scr0, rep0.matched_slot,
              (unsigned long long)smmuBase1, (unsigned)rep1.action, rep1.scr0, rep1.matched_slot);
    } else {
        uint32_t allowBypass = 0u;
        PE_parse_boot_argn("orin-video-smmu-bypass", &allowBypass, sizeof(allowBypass));
        if (allowBypass == 1u &&
            tegra_smmu_configure_bypass_pair(&io0, &io1, sid, &rep0, &rep1) == 0) {
            IOLog("%s: dual SMMU sid=0x%x reconfigured to bypass (0x%llx: slot=%u SMR=0x%x S2CR=0x%x; 0x%llx: slot=%u SMR=0x%x S2CR=0x%x)\n",
                  name, sid,
                  (unsigned long long)smmuBase0, rep0.matched_slot, rep0.smr, rep0.s2cr,
                  (unsigned long long)smmuBase1, rep1.matched_slot, rep1.smr, rep1.s2cr);
            ok = true;
        } else {
            IOLog("%s: dual SMMU sid=0x%x not bypassed (0x%llx: act=%u sCR0=0x%x GFSR=0x%x; 0x%llx: act=%u sCR0=0x%x GFSR=0x%x)\n",
                  name, sid,
                  (unsigned long long)smmuBase0, (unsigned)rep0.action, rep0.scr0, rep0.gfsr,
                  (unsigned long long)smmuBase1, (unsigned)rep1.action, rep1.scr0, rep1.gfsr);
        }
    }
    map1->release();
    map0->release();
    return ok;
}

inline bool verifyOrBypassSmmuNiso1(uint16_t sid, const char *name) {
    return verifyOrBypassSmmuDual(TEGRA234_SMMU0_BASE, TEGRA234_SMMU0_INST1_BASE, sid, name);
}

/*
 * Stage-1 4K-page SMMU-500 Context Bank mapper across BOTH smmu_niso1 instances
 * (0x08000000 + 0x07000000) for non-contiguous kIOMemoryPageable buffers
 * (e.g. 4K 17-frame H.264/HEVC DPB on TEGRA234_SID_NVDEC = 0x29).
 *
 * Maps a 1 GiB IOVA window [0x80000000, 0xC0000000) via 4-level VMSAv8-64 4 KiB pages
 * (obeying Tegra234 SMMU walk-cache erratum: 4K leaf descriptors only).
 */
struct Niso1Stage1Domain {
    static constexpr uint32_t kNumL2Entries = 512u; /* 512 * 2 MiB = 1 GiB */
    static constexpr uint32_t kBitmapWords  = TEGRA_SMMU_S1_TOTAL_PAGES / 64u; /* 4096 words = 32 KiB */
    static constexpr uint64_t kMcSidBase    = 0x02c00000ULL;
    static constexpr uint32_t kMcNvdecsrdOff = 0x3c0u;
    static constexpr uint32_t kMcNvdecswrOff = 0x3c8u;

    IOLock *lock = nullptr;
    IOMemoryMap *map0 = nullptr;
    IOMemoryMap *map1 = nullptr;
    struct TegraSmmuIo io0 = {};
    struct TegraSmmuIo io1 = {};
    struct TegraSmmuStage1Config cfg = {};

    IOBufferMemoryDescriptor *l0Desc = nullptr;
    IOBufferMemoryDescriptor *l1Desc = nullptr;
    IOBufferMemoryDescriptor *l2Desc = nullptr;
    uint64_t *l0Virt = nullptr;
    uint64_t *l1Virt = nullptr;
    uint64_t *l2Virt = nullptr;
    uint64_t  l0Phys = 0ULL;
    uint64_t  l1Phys = 0ULL;
    uint64_t  l2Phys = 0ULL;

    IOBufferMemoryDescriptor **l3Descs = nullptr;
    uint64_t **l3Virts = nullptr;
    uint64_t *pageBitmap = nullptr;

    bool mcSidProgrammed = false;
    uint32_t mcOrigSrd = 0u;
    uint32_t mcOrigSwr = 0u;
    bool ready = false;

    static bool allocTable4k(IOBufferMemoryDescriptor **outDesc,
                             uint64_t **outVirt,
                             uint64_t *outPhys) {
        const IOOptionBits opts = (IOOptionBits)kIODirectionInOut |
                                  (IOOptionBits)kIOMemoryMapperNone |
                                  (IOOptionBits)kIOMemoryPhysicallyContiguous;
        auto *d = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
            kernel_task, opts, 4096u, 0x000000fffffff000ULL);
        if (!d || d->prepare(kIODirectionInOut) != kIOReturnSuccess) {
            if (d) d->release();
            return false;
        }
        IOByteCount segLen = 0u;
        uint64_t pa = d->getPhysicalSegment(0u, &segLen, kIOMemoryMapperNone);
        auto *v = static_cast<uint64_t *>(d->getBytesNoCopy());
        if (!v || segLen < 4096u || pa == 0ULL || (pa & 0xfffULL) != 0ULL || (pa >> 40) != 0ULL) {
            d->complete(kIODirectionInOut);
            d->release();
            return false;
        }
        bzero(v, 4096u);
        dcacheCleanInvRange(v, 4096u);
        *outDesc = d;
        *outVirt = v;
        *outPhys = pa;
        return true;
    }

    bool init(uint16_t sid, uint16_t asid, const char *name) {
        lock = IOLockAlloc();
        if (!lock) {
            return false;
        }
        map0 = mapPhysRange(TEGRA234_SMMU0_BASE, TEGRA234_SMMU_FULL_MAP_BYTES);
        map1 = mapPhysRange(TEGRA234_SMMU0_INST1_BASE, TEGRA234_SMMU_FULL_MAP_BYTES);
        if (!map0 || !map1) {
            IOLog("%s: Stage-1 smmu_niso1 16M map failed (%p/%p)\n", name, map0, map1);
            release();
            return false;
        }
        io0 = { reinterpret_cast<void *>(map0->getVirtualAddress()),
                TEGRA234_SMMU_FULL_MAP_BYTES, mmioRead32, mmioWrite32, mmioBarrier };
        io1 = { reinterpret_cast<void *>(map1->getVirtualAddress()),
                TEGRA234_SMMU_FULL_MAP_BYTES, mmioRead32, mmioWrite32, mmioBarrier };

        l3Descs = static_cast<IOBufferMemoryDescriptor **>(
            allocZero(kNumL2Entries * sizeof(IOBufferMemoryDescriptor *)));
        l3Virts = static_cast<uint64_t **>(
            allocZero(kNumL2Entries * sizeof(uint64_t *)));
        pageBitmap = static_cast<uint64_t *>(
            allocZero(kBitmapWords * sizeof(uint64_t)));
        if (!l3Descs || !l3Virts || !pageBitmap ||
            !allocTable4k(&l0Desc, &l0Virt, &l0Phys) ||
            !allocTable4k(&l1Desc, &l1Virt, &l1Phys) ||
            !allocTable4k(&l2Desc, &l2Virt, &l2Phys)) {
            IOLog("%s: Stage-1 table allocation failed\n", name);
            release();
            return false;
        }

        /* Wire L0[0] -> L1, L1[2] -> L2 ([0x80000000, 0xC0000000)) */
        l1Virt[2u] = (l2Phys & TEGRA_SMMU_PTE_ADDR_MASK) | TEGRA_SMMU_PTE_TABLE;
        dcacheCleanInvRange(l1Virt, 4096u);
        l0Virt[0u] = (l1Phys & TEGRA_SMMU_PTE_ADDR_MASK) | TEGRA_SMMU_PTE_TABLE;
        dcacheCleanInvRange(l0Virt, 4096u);

        int rc = tegra_smmu_stage1_enable_pair(&io0, &io1, sid, asid, l0Phys, &cfg);
        if (rc != 0) {
            IOLog("%s: Stage-1 smmu_niso1 enable sid=0x%x failed rc=%d\n", name, sid, rc);
            release();
            return false;
        }

        /* If UEFI left MC_SID NVDECSRD/NVDECSWR unlocked in override mode (0x7f), switch to 0x29 */
        if (sid == TEGRA234_SID_NVDEC) {
            if (IOMemoryMap *mcMap = mapPhysRange(kMcSidBase, 0x1000ULL)) {
                void *mc = reinterpret_cast<void *>(mcMap->getVirtualAddress());
                const uint32_t srdOv = mmioRead32(mc, kMcNvdecsrdOff);
                const uint32_t srdSc = mmioRead32(mc, kMcNvdecsrdOff + 4u);
                const uint32_t swrOv = mmioRead32(mc, kMcNvdecswrOff);
                const uint32_t swrSc = mmioRead32(mc, kMcNvdecswrOff + 4u);
                const bool srdNeeds = ((srdSc & 0x100u) != 0u) && ((srdSc & 0x10000u) == 0u) && (srdOv != sid);
                const bool swrNeeds = ((swrSc & 0x100u) != 0u) && ((swrSc & 0x10000u) == 0u) && (swrOv != sid);
                if (srdNeeds || swrNeeds) {
                    mcOrigSrd = srdOv;
                    mcOrigSwr = swrOv;
                    if (srdNeeds) mmioWrite32(mc, kMcNvdecsrdOff, sid);
                    if (swrNeeds) mmioWrite32(mc, kMcNvdecswrOff, sid);
                    mmioBarrier(nullptr);
                    mcSidProgrammed = true;
                }
                IOLog("%s: MC_SID nvdecsrd=0x%x->0x%x(sec=0x%x) nvdecswr=0x%x->0x%x(sec=0x%x)\n",
                      name, srdOv, mmioRead32(mc, kMcNvdecsrdOff), srdSc,
                      swrOv, mmioRead32(mc, kMcNvdecswrOff), swrSc);
                mcMap->release();
            }
        }

        ready = true;
        IOLog("%s: Stage-1 smmu_niso1 ACTIVE sid=0x%x cb=%u slots=(%u,%u) cbOff=0x%x l0=0x%llx iova=[0x%llx..0x%llx)\n",
              name, sid, cfg.cb, cfg.slot[0], cfg.slot[1], cfg.cb_off,
              (unsigned long long)l0Phys,
              (unsigned long long)TEGRA_SMMU_S1_IOVA_BASE,
              (unsigned long long)(TEGRA_SMMU_S1_IOVA_BASE + TEGRA_SMMU_S1_IOVA_BYTES));
        return true;
    }

    bool isPageUsedLocked(uint32_t idx) const {
        return (pageBitmap[idx >> 6] & (1ULL << (idx & 63u))) != 0ULL;
    }

    void setPagesUsedLocked(uint32_t startPage, uint32_t count, bool used) {
        for (uint32_t i = 0u; i < count; i++) {
            uint32_t idx = startPage + i;
            if (used) pageBitmap[idx >> 6] |= (1ULL << (idx & 63u));
            else      pageBitmap[idx >> 6] &= ~(1ULL << (idx & 63u));
        }
    }

    bool allocPagesLocked(uint32_t neededPages, uint32_t *outStartPage) {
        /* 16 KiB (4 x 4K pages) alignment + 1 trailing 4K guard page */
        const uint32_t span = neededPages + 1u;
        if (neededPages == 0u || span > TEGRA_SMMU_S1_TOTAL_PAGES) {
            return false;
        }
        uint32_t cur = 0u;
        while (cur + span <= TEGRA_SMMU_S1_TOTAL_PAGES) {
            bool conflict = false;
            for (uint32_t i = 0u; i < span; i++) {
                if (isPageUsedLocked(cur + i)) {
                    cur = ((cur + i + 4u) & ~3u);
                    conflict = true;
                    break;
                }
            }
            if (!conflict) {
                setPagesUsedLocked(cur, span, true);
                *outStartPage = cur;
                return true;
            }
        }
        return false;
    }

    bool ensureL3Locked(uint32_t l2Idx) {
        if (l2Idx >= kNumL2Entries) return false;
        if (l3Virts[l2Idx]) return true;
        IOBufferMemoryDescriptor *d = nullptr;
        uint64_t *v = nullptr;
        uint64_t pa = 0ULL;
        if (!allocTable4k(&d, &v, &pa)) {
            return false;
        }
        l3Descs[l2Idx] = d;
        l3Virts[l2Idx] = v;
        l2Virt[l2Idx] = (pa & TEGRA_SMMU_PTE_ADDR_MASK) | TEGRA_SMMU_PTE_TABLE;
        dcacheCleanInvRange(&l2Virt[l2Idx], sizeof(uint64_t));
        return true;
    }

    bool mapDescriptor(IOMemoryDescriptor *desc,
                       uint64_t bytes,
                       uint64_t *outIova,
                       uint64_t *outMappedBytes) {
        if (!ready || !lock || !desc || bytes == 0ULL || !outIova || !outMappedBytes) {
            return false;
        }
        const uint64_t alignedBytes = (bytes + 0xfffULL) & ~0xfffULL;
        if (alignedBytes > TEGRA_SMMU_S1_IOVA_BYTES) {
            return false;
        }
        const uint32_t numPages = (uint32_t)(alignedBytes >> 12);

        IOLockLock(lock);
        uint32_t startPage = 0u;
        if (!allocPagesLocked(numPages, &startPage)) {
            IOLockUnlock(lock);
            return false;
        }

        uint64_t off = 0ULL;
        uint32_t pageIdx = 0u;
        bool ok = true;
        while (off < alignedBytes && pageIdx < numPages) {
            IOByteCount segLen = 0u;
            uint64_t segPa = desc->getPhysicalSegment((IOByteCount)off, &segLen, kIOMemoryMapperNone);
            if (segPa == 0ULL || segLen == 0u || (segPa & 0xfffULL) != 0ULL) {
                ok = false;
                break;
            }
            uint64_t remSeg = (segLen > (alignedBytes - off)) ? (alignedBytes - off) : (uint64_t)segLen;
            remSeg = (remSeg + 0xfffULL) & ~0xfffULL;
            for (uint64_t pOff = 0ULL; pOff < remSeg && pageIdx < numPages; pOff += 4096ULL, pageIdx++) {
                uint32_t absPage = startPage + pageIdx;
                uint32_t l2Idx = absPage >> 9;
                uint32_t l3Idx = absPage & 511u;
                if (!ensureL3Locked(l2Idx) ||
                    tegra_smmu_l3_map_4k(l3Virts[l2Idx], l3Idx, 1u, segPa + pOff) != 0) {
                    ok = false;
                    break;
                }
            }
            if (!ok) break;
            off += remSeg;
        }

        const uint32_t firstL2 = startPage >> 9;
        const uint32_t lastL2  = (startPage + numPages - 1u) >> 9;
        if (!ok || pageIdx != numPages) {
            for (uint32_t p = 0u; p < pageIdx; p++) {
                uint32_t absPage = startPage + p;
                if (l3Virts[absPage >> 9]) {
                    l3Virts[absPage >> 9][absPage & 511u] = 0ULL;
                }
            }
            for (uint32_t l2 = firstL2; l2 <= lastL2 && l2 < kNumL2Entries; l2++) {
                if (l3Virts[l2]) dcacheCleanInvRange(l3Virts[l2], 4096u);
            }
            (void)tegra_smmu_stage1_tlb_sync_pair(&io0, &io1, &cfg);
            setPagesUsedLocked(startPage, numPages + 1u, false);
            IOLockUnlock(lock);
            return false;
        }

        for (uint32_t l2 = firstL2; l2 <= lastL2; l2++) {
            dcacheCleanInvRange(l3Virts[l2], 4096u);
        }
        if (tegra_smmu_stage1_tlb_sync_pair(&io0, &io1, &cfg) != 0) {
            for (uint32_t p = 0u; p < numPages; p++) {
                uint32_t absPage = startPage + p;
                l3Virts[absPage >> 9][absPage & 511u] = 0ULL;
            }
            for (uint32_t l2 = firstL2; l2 <= lastL2; l2++) {
                dcacheCleanInvRange(l3Virts[l2], 4096u);
            }
            setPagesUsedLocked(startPage, numPages + 1u, false);
            IOLockUnlock(lock);
            return false;
        }

        *outIova = TEGRA_SMMU_S1_IOVA_BASE + ((uint64_t)startPage << 12);
        *outMappedBytes = alignedBytes;
        IOLockUnlock(lock);
        return true;
    }

    void unmapIova(uint64_t iova, uint64_t mappedBytes) {
        if (!ready || !lock || mappedBytes == 0ULL ||
            iova < TEGRA_SMMU_S1_IOVA_BASE ||
            iova >= TEGRA_SMMU_S1_IOVA_BASE + TEGRA_SMMU_S1_IOVA_BYTES ||
            (iova & 0xfffULL) != 0ULL) {
            return;
        }
        const uint64_t alignedBytes = (mappedBytes + 0xfffULL) & ~0xfffULL;
        const uint32_t startPage = (uint32_t)((iova - TEGRA_SMMU_S1_IOVA_BASE) >> 12);
        const uint32_t numPages  = (uint32_t)(alignedBytes >> 12);
        if (numPages == 0u || startPage + numPages + 1u > TEGRA_SMMU_S1_TOTAL_PAGES) {
            return;
        }

        IOLockLock(lock);
        for (uint32_t p = 0u; p < numPages; p++) {
            uint32_t absPage = startPage + p;
            uint32_t l2Idx = absPage >> 9;
            if (l3Virts[l2Idx]) {
                l3Virts[l2Idx][absPage & 511u] = 0ULL;
            }
        }
        const uint32_t firstL2 = startPage >> 9;
        const uint32_t lastL2  = (startPage + numPages - 1u) >> 9;
        for (uint32_t l2 = firstL2; l2 <= lastL2; l2++) {
            if (l3Virts[l2]) dcacheCleanInvRange(l3Virts[l2], 4096u);
        }
        /* Flush SMMU TLB on BOTH instances BEFORE releasing IOVA pages for reuse */
        (void)tegra_smmu_stage1_tlb_sync_pair(&io0, &io1, &cfg);
        setPagesUsedLocked(startPage, numPages + 1u, false);
        IOLockUnlock(lock);
    }

    void release() {
        ready = false;
        if (mcSidProgrammed) {
            if (IOMemoryMap *mcMap = mapPhysRange(kMcSidBase, 0x1000ULL)) {
                void *mc = reinterpret_cast<void *>(mcMap->getVirtualAddress());
                mmioWrite32(mc, kMcNvdecsrdOff, mcOrigSrd);
                mmioWrite32(mc, kMcNvdecswrOff, mcOrigSwr);
                mmioBarrier(nullptr);
                mcMap->release();
            }
            mcSidProgrammed = false;
        }
        if (cfg.active && map0 && map1) {
            tegra_smmu_stage1_disable_pair(&io0, &io1, &cfg);
        }
        if (l3Descs) {
            for (uint32_t i = 0u; i < kNumL2Entries; i++) {
                if (l3Descs[i]) {
                    l3Descs[i]->complete(kIODirectionInOut);
                    l3Descs[i]->release();
                    l3Descs[i] = nullptr;
                }
            }
            IOFree(l3Descs, kNumL2Entries * sizeof(IOBufferMemoryDescriptor *));
            l3Descs = nullptr;
        }
        if (l3Virts) {
            IOFree(l3Virts, kNumL2Entries * sizeof(uint64_t *));
            l3Virts = nullptr;
        }
        if (pageBitmap) {
            IOFree(pageBitmap, kBitmapWords * sizeof(uint64_t));
            pageBitmap = nullptr;
        }
        auto freeTbl = [](IOBufferMemoryDescriptor *&d, uint64_t *&v, uint64_t &pa) {
            if (d) { d->complete(kIODirectionInOut); d->release(); d = nullptr; }
            v = nullptr;
            pa = 0ULL;
        };
        freeTbl(l2Desc, l2Virt, l2Phys);
        freeTbl(l1Desc, l1Virt, l1Phys);
        freeTbl(l0Desc, l0Virt, l0Phys);
        if (map1) { map1->release(); map1 = nullptr; }
        if (map0) { map0->release(); map0 = nullptr; }
        if (lock) { IOLockFree(lock); lock = nullptr; }
    }
};

struct KernelDmaBuffer {
    uint64_t iova         = 0ULL;
    uint64_t phys         = 0ULL;
    uint64_t physSeg0Len  = 0ULL;
    uint64_t size         = 0ULL;
    uint64_t allocSize    = 0ULL;
    uint64_t mappedBytes  = 0ULL;
    void    *virt         = nullptr;
    bool     stage1Mapped = false;
    IOBufferMemoryDescriptor *desc    = nullptr;
    IOMemoryMap              *kernMap = nullptr;
};

} // namespace orin_video

extern "C" {
bool orinNvdecIsReady(void);
void orinNvdecGetCaps(struct OrinVideoCaps *outCaps);
bool orinNvdecAllocKernelBuffer(uint64_t size, uint32_t flags, orin_video::KernelDmaBuffer *outBuf);
void orinNvdecFreeKernelBuffer(orin_video::KernelDmaBuffer *buf);
IOReturn orinNvdecExecuteFrame(const orin_video::KernelDmaBuffer *cmdBuf,
                               uint32_t numWords,
                               void *statusVirt,
                               size_t statusBytes,
                               uint32_t timeoutMs);

int  orin_vt_paravirt_attach(void);
int  vt_paravirt_attach(void);
bool orin_vt_host_available(void);
void *orin_vt_host_client_open(void *transport,
                               bool (*send)(void *, const uint8_t *, uint32_t),
                               task_t task,
                               int pid);
void orin_vt_host_client_close(void *host);
int  orin_vt_host_message(void *host,
                          const uint8_t *m,
                          uint32_t n,
                          const uint32_t *surfaces,
                          unsigned surfaceCount);
}

#endif /* KERNEL && __APPLE__ */

#endif /* ORIN_VIDEO_KEXT_COMMON_H */
