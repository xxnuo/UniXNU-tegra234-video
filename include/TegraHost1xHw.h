#ifndef TEGRA_HOST1X_HW_H
#define TEGRA_HOST1X_HW_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Tegra234 host1x08 register map & opcode builders.
 * Derived directly from nv-tegra/drivers/linux-nv-oot/drivers/gpu/host1x/hw/
 * (hw_host1x08_common.h, hw_host1x08_vm.h, hw_host1x08_uclass.h, opcodes.h).
 */

/* Common region (0x13e00000) */
#define HOST1X08_COMMON_INTR_CPU0_MASK        0x0004u
#define HOST1X08_COMMON_THOST_INTRSTATUS      0x001cu
#define HOST1X08_COMMON_THOST_INTRMASK        0x0030u
#define HOST1X08_COMMON_THOST_GLOBAL_INTRMASK 0x0044u
#define HOST1X08_COMMON_OFA_MLOCK             0x4050u
#define HOST1X08_COMMON_NVJPG1_MLOCK          0x4070u
#define HOST1X08_COMMON_VIC_MLOCK             0x4078u
#define HOST1X08_COMMON_NVENC_MLOCK           0x407cu
#define HOST1X08_COMMON_NVDEC_MLOCK           0x4080u
#define HOST1X08_COMMON_NVJPG_MLOCK           0x4084u

/* VM channel region (0x13e40000 + ch * 0x100 on host1x08) */
#define HOST1X08_CHANNEL_DMASTART             0x0000u
#define HOST1X08_CHANNEL_DMASTART_HI          0x0004u
#define HOST1X08_CHANNEL_DMAPUT               0x0008u
#define HOST1X08_CHANNEL_DMAPUT_HI            0x000cu
#define HOST1X08_CHANNEL_DMAGET               0x0010u
#define HOST1X08_CHANNEL_DMAGET_HI            0x0014u
#define HOST1X08_CHANNEL_DMAEND               0x0018u
#define HOST1X08_CHANNEL_DMAEND_HI            0x001cu
#define HOST1X08_CHANNEL_DMACTRL              0x0020u
#define HOST1X08_CHANNEL_DMACTRL_DMASTOP      (1u << 0)
#define HOST1X08_CHANNEL_DMACTRL_DMAGETRST    (1u << 1)
#define HOST1X08_CHANNEL_DMACTRL_DMAINITGET   (1u << 2)
#define HOST1X08_CHANNEL_CMDFIFO_STAT         0x0024u
#define HOST1X08_CHANNEL_CMDFIFO_STAT_EMPTY   (1u << 13)
#define HOST1X08_CHANNEL_CMDFIFO_RDATA        0x0028u
#define HOST1X08_CHANNEL_CMDP_OFFSET          0x0030u
#define HOST1X08_CHANNEL_CMDP_CLASS           0x0034u
#define HOST1X08_CHANNEL_CHANNELSTAT          0x0038u
#define HOST1X08_CHANNEL_CMDPROC_STOP         0x0048u
#define HOST1X08_CHANNEL_TEARDOWN             0x004cu
#define HOST1X08_CHANNEL_SMMU_STREAMID        0x0084u

/* Syncpoint registers in VM region */
#define HOST1X08_SYNC_SYNCPT_CPU_INCR(x)      (0x6400u + 4u * (x))
#define HOST1X08_SYNC_SYNCPT_INT_STATUS(x)    (0x6600u + 4u * (x))
#define HOST1X08_SYNC_SYNCPT_INTR_DEST(x)     (0x6684u + 4u * (x))
#define HOST1X08_SYNC_SYNCPT_INT_EN_CPU0(x)   (0x770cu + 4u * (x))
#define HOST1X08_SYNC_SYNCPT_INT_DISABLE(x)   (0x7790u + 4u * (x))
#define HOST1X08_SYNC_SYNCPT(x)               (0x8080u + 4u * (x))
#define HOST1X08_SYNC_SYNCPT_INT_THRESH(x)    (0xa088u + 4u * (x))
#define HOST1X08_SYNC_SYNCPT_CH_APP(x)        (0xb090u + 4u * (x))
#define HOST1X08_SYNC_SYNCPT_CH_APP_CH(v)     (((v) & 0x3fu) << 8)

/* HV SID table entries (from tegra234_sid_table in host1x/dev.c) */
#define HOST1X08_HV_NVDEC_CH_SID_BASE         0x17c8u
#define HOST1X08_HV_NVDEC_MMIO_SID_BASE       0x1698u
#define HOST1X08_HV_NVENC_CH_SID_BASE         0x17c0u
#define HOST1X08_HV_NVENC_MMIO_SID_BASE       0x1690u
#define HOST1X08_HV_VIC_CH_SID_BASE           0x17b8u
#define HOST1X08_HV_VIC_MMIO_SID_BASE         0x1688u

/* Host1x UCLASS offsets & syncpt conditions */
#define HOST1X08_UCLASS_INCR_SYNCPT           0x00u
#define HOST1X08_UCLASS_WAIT_SYNCPT           0x08u
#define HOST1X08_UCLASS_LOAD_SYNCPT_PAYLOAD32 0x4eu
#define HOST1X08_UCLASS_WAIT_SYNCPT_32        0x50u
#define HOST1X_SYNCPT_COND_IMMEDIATE          0u
#define HOST1X_SYNCPT_COND_OP_DONE            1u
#define HOST1X_SYNCPT_COND_RD_DONE            4u

/* Falcon UCLASS method forwarding (from nv-oot/nvdec.c) */
#define TEGRA_THI_METHOD_OFFSET               0x10u /* word offset = 0x40 >> 2 */
#define TEGRA_THI_METHOD_DATA                 0x11u /* word offset = 0x44 >> 2 */
#define TEGRA_THI_STREAMID0                   0x30u /* byte offset */
#define TEGRA_THI_STREAMID1                   0x34u /* byte offset */

/* Host1x opcode encoders (exact match to linux-nv-oot/host1x/hw/opcodes.h) */
static inline uint32_t host1x_op_setclass(uint32_t class_id, uint32_t offset, uint32_t mask) {
    return (0u << 28) | ((offset & 0xfffu) << 16) | ((class_id & 0x3ffu) << 6) | (mask & 0x3fu);
}

static inline uint32_t host1x_op_incr(uint32_t offset, uint32_t count) {
    return (1u << 28) | ((offset & 0xfffu) << 16) | (count & 0xffffu);
}

static inline uint32_t host1x_op_nonincr(uint32_t offset, uint32_t count) {
    return (2u << 28) | ((offset & 0xfffu) << 16) | (count & 0xffffu);
}

static inline uint32_t host1x_op_mask(uint32_t offset, uint32_t mask) {
    return (3u << 28) | ((offset & 0xfffu) << 16) | (mask & 0xffffu);
}

static inline uint32_t host1x_op_imm(uint32_t offset, uint32_t value) {
    return (4u << 28) | ((offset & 0xfffu) << 16) | (value & 0xffffu);
}

static inline uint32_t host1x_op_restart(uint32_t address) {
    return (5u << 28) | (address >> 4);
}

static inline uint32_t host1x_op_gather(uint32_t count) {
    return (6u << 28) | (count & 0xffffu);
}

static inline uint32_t host1x_op_setstreamid(uint32_t streamid) {
    return (7u << 28) | (streamid & 0x0fffffffu);
}

static inline uint32_t host1x_op_setpayload(uint32_t payload) {
    return (9u << 28) | (payload & 0x0fffffffu);
}

static inline uint32_t host1x_op_gather_wide(uint32_t count) {
    return (12u << 28) | (count & 0x0fffffffu);
}

static inline uint32_t host1x_op_acquire_mlock(uint32_t mlock) {
    return (14u << 28) | (0u << 24) | (mlock & 0xffu);
}

static inline uint32_t host1x_op_release_mlock(uint32_t mlock) {
    return (14u << 28) | (1u << 24) | (mlock & 0xffu);
}

static inline uint32_t host1x_op_nop(void) {
    return host1x_op_nonincr(0u, 0u);
}

static inline uint32_t host1x_op_incr_syncpt_val(uint32_t cond, uint32_t indx) {
    return ((cond & 0xffu) << 10) | (indx & 0x3ffu);
}

static inline uint32_t host1x_op_imm_incr_syncpt(uint32_t cond, uint32_t indx) {
    return host1x_op_imm(HOST1X08_UCLASS_INCR_SYNCPT, host1x_op_incr_syncpt_val(cond, indx));
}

/* Host-testable MMIO abstraction */
typedef uint32_t (*TegraMmioReadFn)(void *ctx, uint32_t offset);
typedef void (*TegraMmioWriteFn)(void *ctx, uint32_t offset, uint32_t value);

struct TegraMmioOps {
    void *ctx;
    TegraMmioReadFn read32;
    TegraMmioWriteFn write32;
};

/* Pushbuffer ring state (tracks byte offsets matching HOST1X_CHANNEL_DMAPUT) */
struct TegraHost1xPushbuf {
    uint32_t *words;
    uint64_t  dma_base;
    uint32_t  capacity_bytes;  /* Usable ring size (excluding trailing RESTART slot) */
    uint32_t  pos_bytes;
    uint32_t  last_put_bytes;
};

int  tegra_host1x_pb_init(struct TegraHost1xPushbuf *pb,
                          uint32_t *storage,
                          uint64_t dma_base,
                          uint32_t total_bytes);
int  tegra_host1x_pb_push(struct TegraHost1xPushbuf *pb, uint32_t word);
int  tegra_host1x_pb_push_wide(struct TegraHost1xPushbuf *pb,
                               uint32_t w0, uint32_t w1,
                               uint32_t w2, uint32_t w3);
int  tegra_host1x_pb_push_setclass_sid(struct TegraHost1xPushbuf *pb,
                                       uint32_t class_id,
                                       uint32_t stream_id,
                                       uint32_t sid_reg_byte_offset);
int  tegra_host1x_pb_push_gather(struct TegraHost1xPushbuf *pb,
                                 uint64_t gather_iova,
                                 uint32_t num_words);
int  tegra_host1x_pb_push_wait_syncpt(struct TegraHost1xPushbuf *pb,
                                      uint32_t syncpt_id,
                                      uint32_t threshold);
int  tegra_host1x_pb_push_incr_syncpt(struct TegraHost1xPushbuf *pb,
                                      uint32_t cond,
                                      uint32_t syncpt_id);
int  tegra_host1x_pb_push_job(struct TegraHost1xPushbuf *pb,
                              uint32_t class_id,
                              uint32_t stream_id,
                              uint32_t sid_reg_byte_offset,
                              uint32_t syncpt_id,
                              uint32_t syncpt_base,
                              uint64_t gather_iova,
                              uint32_t num_words,
                              uint32_t syncpt_incrs,
                              uint32_t *out_fence);

void tegra_host1x_cdma_start(const struct TegraMmioOps *ch_mmio,
                             struct TegraHost1xPushbuf *pb);
void tegra_host1x_cdma_flush(const struct TegraMmioOps *ch_mmio,
                             struct TegraHost1xPushbuf *pb);
void tegra_host1x_cdma_stop(const struct TegraMmioOps *ch_mmio);
void tegra_host1x_syncpt_assign(const struct TegraMmioOps *vm_mmio,
                                uint32_t syncpt_id,
                                uint32_t channel_id);
uint32_t tegra_host1x_syncpt_read(const struct TegraMmioOps *vm_mmio,
                                  uint32_t syncpt_id);

#ifdef __cplusplus
}
#endif

#endif /* TEGRA_HOST1X_HW_H */
