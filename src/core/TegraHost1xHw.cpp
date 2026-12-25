#include "TegraHost1xHw.h"

#include <string.h>

static inline uint32_t mmio_r32(const struct TegraMmioOps *ops, uint32_t off) {
    return ops->read32(ops->ctx, off);
}

static inline void mmio_w32(const struct TegraMmioOps *ops, uint32_t off, uint32_t val) {
    ops->write32(ops->ctx, off, val);
}

int tegra_host1x_pb_init(struct TegraHost1xPushbuf *pb,
                         uint32_t *storage,
                         uint64_t dma_base,
                         uint32_t total_bytes) {
    if (!pb || !storage || total_bytes < 16u || (total_bytes & 3u) != 0u) {
        return -1;
    }
    pb->words = storage;
    pb->dma_base = dma_base;
    /* Reserve final 4-byte slot for RESTART(0), matching host1x/hw/cdma_hw.c */
    pb->capacity_bytes = total_bytes - 4u;
    pb->pos_bytes = 0u;
    pb->last_put_bytes = 0u;
    pb->words[pb->capacity_bytes / 4u] = host1x_op_restart(0u);
    return 0;
}

int tegra_host1x_pb_push(struct TegraHost1xPushbuf *pb, uint32_t word) {
    if (!pb || !pb->words) {
        return -1;
    }
    if (pb->pos_bytes + 4u > pb->capacity_bytes) {
        pb->pos_bytes = 0u;
    }
    pb->words[pb->pos_bytes / 4u] = word;
    pb->pos_bytes += 4u;
    return 0;
}

int tegra_host1x_pb_push_wide(struct TegraHost1xPushbuf *pb,
                              uint32_t w0, uint32_t w1,
                              uint32_t w2, uint32_t w3) {
    if (!pb || !pb->words || pb->capacity_bytes < 16u) {
        return -1;
    }
    /* Keep 4-word wide sequences contiguous without splitting across wrap */
    if (pb->pos_bytes + 16u > pb->capacity_bytes) {
        while (pb->pos_bytes < pb->capacity_bytes) {
            pb->words[pb->pos_bytes / 4u] = host1x_op_nop();
            pb->pos_bytes += 4u;
        }
        pb->pos_bytes = 0u;
    }
    uint32_t idx = pb->pos_bytes / 4u;
    pb->words[idx + 0u] = w0;
    pb->words[idx + 1u] = w1;
    pb->words[idx + 2u] = w2;
    pb->words[idx + 3u] = w3;
    pb->pos_bytes += 16u;
    return 0;
}

int tegra_host1x_pb_push_setclass_sid(struct TegraHost1xPushbuf *pb,
                                      uint32_t class_id,
                                      uint32_t stream_id,
                                      uint32_t sid_reg_byte_offset) {
    /* Exact sequence from linux-nv-oot/host1x/hw/channel_hw.c (HOST1X_HW >= 6) */
    return tegra_host1x_pb_push_wide(
        pb,
        host1x_op_setclass(class_id, 0u, 0u),
        host1x_op_setpayload(stream_id),
        host1x_op_setstreamid(sid_reg_byte_offset / 4u),
        host1x_op_nop());
}

int tegra_host1x_pb_push_gather(struct TegraHost1xPushbuf *pb,
                                uint64_t gather_iova,
                                uint32_t num_words) {
    if (num_words == 0u || (gather_iova & 3u) != 0u) {
        return -1;
    }
    uint32_t lo = (uint32_t)(gather_iova & 0xffffffffULL);
    uint32_t hi = (uint32_t)(gather_iova >> 32);
    if (hi != 0u) {
        return tegra_host1x_pb_push_wide(
            pb,
            host1x_op_gather_wide(num_words),
            lo,
            hi,
            host1x_op_nop());
    }
    if (tegra_host1x_pb_push(pb, host1x_op_gather(num_words)) != 0) {
        return -1;
    }
    return tegra_host1x_pb_push(pb, lo);
}

int tegra_host1x_pb_push_wait_syncpt(struct TegraHost1xPushbuf *pb,
                                     uint32_t syncpt_id,
                                     uint32_t threshold) {
    /* Exact HOST1X_HW >= 2 sequence from channel_hw.c:submit_wait() */
    return tegra_host1x_pb_push_wide(
        pb,
        host1x_op_setclass(HOST1X08_UCLASS_INCR_SYNCPT + 1u,
                           HOST1X08_UCLASS_LOAD_SYNCPT_PAYLOAD32,
                           (1u << 0) | (1u << 2)),
        threshold,
        syncpt_id,
        host1x_op_nop());
}

int tegra_host1x_pb_push_incr_syncpt(struct TegraHost1xPushbuf *pb,
                                     uint32_t cond,
                                     uint32_t syncpt_id) {
    return tegra_host1x_pb_push(pb, host1x_op_imm_incr_syncpt(cond, syncpt_id));
}

int tegra_host1x_pb_push_job(struct TegraHost1xPushbuf *pb,
                             uint32_t class_id,
                             uint32_t stream_id,
                             uint32_t sid_reg_byte_offset,
                             uint32_t syncpt_id,
                             uint32_t syncpt_base,
                             uint64_t gather_iova,
                             uint32_t num_words,
                             uint32_t syncpt_incrs,
                             uint32_t *out_fence) {
    /* Full host1x08 job requires 28 words (112 bytes) max; pad with NOPs and
     * wrap before pushing so no multi-word opcode splits across RESTART(0). */
    const uint32_t kJobMaxBytes = 112u;
    if (!pb || !pb->words || pb->capacity_bytes < kJobMaxBytes ||
        gather_iova == 0ULL || (gather_iova & 3u) != 0u || num_words == 0u) {
        return -1;
    }
    if (pb->pos_bytes + kJobMaxBytes > pb->capacity_bytes) {
        while (pb->pos_bytes < pb->capacity_bytes) {
            pb->words[pb->pos_bytes / 4u] = host1x_op_nop();
            pb->pos_bytes += 4u;
        }
        pb->pos_bytes = 0u;
    }

    /* Exact Tegra234 host1x08 sequence from drivers/gpu/host1x/hw/channel_hw.c:236-276 */
    /* 1. Acquire MLOCK and enter class with invalid SID 0 */
    if (tegra_host1x_pb_push_wide(pb,
            host1x_op_acquire_mlock(class_id),
            host1x_op_setclass(class_id, 0u, 0u),
            host1x_op_setpayload(0u),
            host1x_op_setstreamid(sid_reg_byte_offset / 4u)) != 0) return -1;

    /* 2. Ensure engine idle (RD_DONE = 4) before switching SID */
    uint32_t f1 = syncpt_base + 1u;
    if (tegra_host1x_pb_push(pb, host1x_op_nonincr(HOST1X08_UCLASS_INCR_SYNCPT, 1u)) != 0) return -1;
    if (tegra_host1x_pb_push(pb, host1x_op_incr_syncpt_val(HOST1X_SYNCPT_COND_RD_DONE, syncpt_id)) != 0) return -1;
    if (tegra_host1x_pb_push_wait_syncpt(pb, syncpt_id, f1) != 0) return -1;

    /* 3. Switch to real stream ID and submit gather */
    if (tegra_host1x_pb_push_setclass_sid(pb, class_id, stream_id, sid_reg_byte_offset) != 0) return -1;
    uint32_t work_fence = f1 + (syncpt_incrs ? syncpt_incrs : 1u);
    if (tegra_host1x_pb_push_gather(pb, gather_iova, num_words) != 0) return -1;

    /* 4. Ensure engine RD_DONE (COND = 4, NOT OP_DONE = 1 which deadlocks because
     *    gather's EXECUTE already consumed OP_DONE; matches channel_hw.c:270) */
    uint32_t f2 = work_fence + 1u;
    if (tegra_host1x_pb_push(pb, host1x_op_nonincr(HOST1X08_UCLASS_INCR_SYNCPT, 1u)) != 0) return -1;
    if (tegra_host1x_pb_push(pb, host1x_op_incr_syncpt_val(HOST1X_SYNCPT_COND_RD_DONE, syncpt_id)) != 0) return -1;
    if (tegra_host1x_pb_push_wait_syncpt(pb, syncpt_id, f2) != 0) return -1;
    if (tegra_host1x_pb_push_wide(pb, host1x_op_nop(), host1x_op_release_mlock(class_id),
                                  host1x_op_nop(), host1x_op_nop()) != 0) return -1;

    if (out_fence) {
        *out_fence = f2;
    }
    return 0;
}

void tegra_host1x_cdma_start(const struct TegraMmioOps *ch_mmio,
                             struct TegraHost1xPushbuf *pb) {
    if (!ch_mmio || !pb) {
        return;
    }
    uint64_t start = pb->dma_base;
    uint64_t end = (uint64_t)pb->capacity_bytes + 4ULL;

    mmio_w32(ch_mmio, HOST1X08_CHANNEL_DMACTRL, HOST1X08_CHANNEL_DMACTRL_DMASTOP);
    mmio_w32(ch_mmio, HOST1X08_CHANNEL_DMASTART, (uint32_t)(start & 0xffffffffULL));
    mmio_w32(ch_mmio, HOST1X08_CHANNEL_DMASTART_HI, (uint32_t)(start >> 32));
    mmio_w32(ch_mmio, HOST1X08_CHANNEL_DMAPUT, pb->pos_bytes);
    mmio_w32(ch_mmio, HOST1X08_CHANNEL_DMAPUT_HI, 0u);
    mmio_w32(ch_mmio, HOST1X08_CHANNEL_DMAEND, (uint32_t)(end & 0xffffffffULL));
    mmio_w32(ch_mmio, HOST1X08_CHANNEL_DMAEND_HI, (uint32_t)(end >> 32));
    mmio_w32(ch_mmio, HOST1X08_CHANNEL_DMACTRL,
             HOST1X08_CHANNEL_DMACTRL_DMASTOP |
             HOST1X08_CHANNEL_DMACTRL_DMAGETRST |
             HOST1X08_CHANNEL_DMACTRL_DMAINITGET);
    mmio_w32(ch_mmio, HOST1X08_CHANNEL_DMACTRL, 0u);
    pb->last_put_bytes = pb->pos_bytes;
}

void tegra_host1x_cdma_flush(const struct TegraMmioOps *ch_mmio,
                             struct TegraHost1xPushbuf *pb) {
    if (!ch_mmio || !pb || pb->pos_bytes == pb->last_put_bytes) {
        return;
    }
    mmio_w32(ch_mmio, HOST1X08_CHANNEL_DMAPUT, pb->pos_bytes);
    pb->last_put_bytes = pb->pos_bytes;
}

void tegra_host1x_cdma_stop(const struct TegraMmioOps *ch_mmio) {
    if (!ch_mmio) {
        return;
    }
    mmio_w32(ch_mmio, HOST1X08_CHANNEL_DMACTRL, HOST1X08_CHANNEL_DMACTRL_DMASTOP);
}

void tegra_host1x_syncpt_assign(const struct TegraMmioOps *vm_mmio,
                                uint32_t syncpt_id,
                                uint32_t channel_id) {
    if (!vm_mmio) {
        return;
    }
    mmio_w32(vm_mmio,
             HOST1X08_SYNC_SYNCPT_CH_APP(syncpt_id),
             HOST1X08_SYNC_SYNCPT_CH_APP_CH(channel_id));
}

uint32_t tegra_host1x_syncpt_read(const struct TegraMmioOps *vm_mmio,
                                  uint32_t syncpt_id) {
    if (!vm_mmio) {
        return 0u;
    }
    return mmio_r32(vm_mmio, HOST1X08_SYNC_SYNCPT(syncpt_id));
}
