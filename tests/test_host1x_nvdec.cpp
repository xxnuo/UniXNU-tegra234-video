#include <assert.h>
#include <pthread.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <atomic>
#include <condition_variable>
#include <map>
#include <mutex>
#include <vector>

#include "OrinVideoABI.h"
#include "OrinVtWire.h"
#include "TegraHost1xHw.h"
#include "TegraNvdecHw.h"
#include "TegraNvencHw.h"
#include "NvdecClc7b0.h"
#include "NvdecH264Core.h"
#include "NvdecHevcCore.h"
#include "TegraSmmu500.h"
#include "h264_annexb.h"
#include "tegra234_video.h"

struct MockMmio {
    uint32_t regs[0x4000];
    uint32_t writes;
    uint32_t last_off;
    uint32_t last_val;
    int      auto_boot_pass;
    int      resets;
};

static uint32_t mock_read(void *ctx, uint32_t off) {
    auto *m = static_cast<MockMmio *>(ctx);
    assert((off & 3u) == 0u && (off >> 2) < 0x4000u);
    return m->regs[off >> 2];
}

static void mock_write(void *ctx, uint32_t off, uint32_t val) {
    auto *m = static_cast<MockMmio *>(ctx);
    assert((off & 3u) == 0u && (off >> 2) < 0x4000u);
    m->regs[off >> 2] = val;
    m->writes++;
    m->last_off = off;
    m->last_val = val;
    if (m->auto_boot_pass && off == NVDEC_RISCV_CPUCTL && (val & NVDEC_RISCV_CPUCTL_STARTCPU)) {
        m->regs[NVDEC_RISCV_BR_RETCODE >> 2] = NVDEC_RISCV_BR_RETCODE_PASS;
        m->regs[NVDEC_FALCON_DEBUGINFO >> 2] = 0u;
    }
}

static int mock_reset(void *ctx) {
    static_cast<MockMmio *>(ctx)->resets++;
    return 0;
}

/* Bit-accurate RBSP -> EBSP NALU synthesizer for H.264 & HEVC unit tests */
struct TestBitWriter {
    uint8_t  rbsp[2048];
    uint32_t bit_len;

    void init() {
        memset(rbsp, 0, sizeof(rbsp));
        bit_len = 0u;
    }
    void put_bit(uint32_t b) {
        assert((bit_len >> 3) < sizeof(rbsp));
        if (b & 1u) {
            rbsp[bit_len >> 3] |= (uint8_t)(1u << (7u - (bit_len & 7u)));
        }
        bit_len++;
    }
    void put_u(uint32_t n, uint32_t val) {
        for (uint32_t i = 0u; i < n; i++) {
            put_bit((val >> (n - 1u - i)) & 1u);
        }
    }
    void put_ue(uint32_t val) {
        uint32_t code = val + 1u;
        uint32_t bits = 0u;
        for (uint32_t t = code; t > 0u; t >>= 1) bits++;
        uint32_t zeros = bits - 1u;
        for (uint32_t i = 0u; i < zeros; i++) put_bit(0u);
        put_u(bits, code);
    }
    void put_se(int32_t val) {
        if (val == 0) {
            put_ue(0u);
            return;
        }
        uint32_t mag = (val > 0) ? (uint32_t)val : (uint32_t)(-val);
        uint32_t code = (val > 0) ? (2u * mag - 1u) : (2u * mag);
        put_ue(code);
    }
    void finish_rbsp() {
        put_bit(1u);
        while ((bit_len & 7u) != 0u) put_bit(0u);
    }
    size_t emit_ebsp_payload(uint8_t *dst, size_t cap) const {
        const size_t nbytes = bit_len >> 3;
        size_t out = 0u;
        uint32_t zeros = 0u;
        for (size_t i = 0u; i < nbytes; i++) {
            uint8_t c = rbsp[i];
            if (zeros >= 2u && c <= 0x03u) {
                assert(out < cap);
                dst[out++] = 0x03u;
                zeros = 0u;
            }
            assert(out < cap);
            dst[out++] = c;
            zeros = (c == 0u) ? (zeros + 1u) : 0u;
        }
        return out;
    }
    size_t emit_h264_nalu(uint8_t nal_ref_idc, uint8_t nal_type, uint8_t *dst, size_t cap) const {
        assert(cap >= 2u);
        dst[0] = (uint8_t)(((nal_ref_idc & 0x3u) << 5) | (nal_type & 0x1fu));
        return 1u + emit_ebsp_payload(dst + 1u, cap - 1u);
    }
    size_t emit_hevc_nalu(uint8_t nal_type, uint8_t tid_plus1, uint8_t *dst, size_t cap) const {
        assert(cap >= 3u);
        dst[0] = (uint8_t)((nal_type & 0x3fu) << 1);
        dst[1] = (uint8_t)(tid_plus1 & 0x07u);
        return 2u + emit_ebsp_payload(dst + 2u, cap - 2u);
    }
};

static size_t wrap_nalu_annexb(const uint8_t *nalu, size_t nlen, uint8_t *dst, size_t pos, int four_byte) {
    if (four_byte) dst[pos++] = 0x00u;
    dst[pos++] = 0x00u;
    dst[pos++] = 0x00u;
    dst[pos++] = 0x01u;
    memcpy(dst + pos, nalu, nlen);
    return pos + nlen;
}

static size_t wrap_nalu_length(const uint8_t *nalu, size_t nlen, uint8_t *dst, size_t pos, uint32_t len_bytes) {
    for (uint32_t b = 0u; b < len_bytes; b++) {
        dst[pos++] = (uint8_t)((nlen >> (8u * (len_bytes - 1u - b))) & 0xffu);
    }
    memcpy(dst + pos, nalu, nlen);
    return pos + nlen;
}

static void test_host1x_opcodes_and_cdma() {
    assert(TEGRA234_SID_PASSTHROUGH == 0x7fu);
    assert(host1x_op_setclass(TEGRA234_HOST1X_CLASS_NVDEC, 0u, 0u) == (0xf0u << 6));
    assert(host1x_op_gather_wide(32u) == ((12u << 28) | 32u));
    assert(host1x_op_setstreamid(0x30u / 4u) == ((7u << 28) | 0x0cu));
    assert(host1x_op_setpayload(TEGRA234_SID_NVDEC) == ((9u << 28) | 0x29u));
    assert(host1x_op_restart(0u) == (5u << 28));

    uint32_t storage[64] = {};
    struct TegraHost1xPushbuf pb;
    assert(tegra_host1x_pb_init(&pb, storage, 0x100000000ULL, sizeof(storage)) == 0);
    assert(storage[63] == host1x_op_restart(0u));
    assert(tegra_host1x_pb_push_setclass_sid(&pb, TEGRA234_HOST1X_CLASS_NVDEC,
                                             TEGRA234_SID_NVDEC, TEGRA_THI_STREAMID0) == 0);
    assert(tegra_host1x_pb_push_gather(&pb, 0x100001000ULL, 16u) == 0);
    assert(tegra_host1x_pb_push_wait_syncpt(&pb, 16u, 5u) == 0);
    assert(tegra_host1x_pb_push_incr_syncpt(&pb, 1u, 16u) == 0);
    assert(pb.pos_bytes == (4u + 4u + 4u + 1u) * 4u);

    uint32_t ring[4096] = {};
    struct TegraHost1xPushbuf jobPb;
    assert(tegra_host1x_pb_init(&jobPb, ring, 0x80000000ULL, sizeof(ring)) == 0);
    uint32_t fence = 0u;
    assert(tegra_host1x_pb_push_job(&jobPb,
                                    TEGRA234_HOST1X_CLASS_NVDEC,
                                    TEGRA234_SID_NVDEC,
                                    TEGRA_THI_STREAMID0,
                                    16u,
                                    10u,
                                    0x100002000ULL,
                                    48u,
                                    1u,
                                    &fence) == 0);
    assert(fence == 13u);
    uint32_t jobWords = jobPb.pos_bytes / 4u;
    uint32_t incrCount = 0u;
    for (uint32_t i = 0u; i + 1u < jobWords; i++) {
        if (ring[i] == host1x_op_nonincr(HOST1X08_UCLASS_INCR_SYNCPT, 1u)) {
            uint32_t cond = (ring[i + 1u] >> 10) & 0xffu;
            uint32_t sp   = ring[i + 1u] & 0x3ffu;
            assert(sp == 16u);
            assert(cond == HOST1X_SYNCPT_COND_RD_DONE);
            incrCount++;
        }
    }
    assert(incrCount == 2u);

    uint32_t curBase = fence;
    for (uint32_t f = 0u; f < 300u; f++) {
        uint32_t outF = 0u;
        assert(tegra_host1x_pb_push_job(&jobPb,
                                        TEGRA234_HOST1X_CLASS_NVDEC,
                                        TEGRA234_SID_NVDEC,
                                        TEGRA_THI_STREAMID0,
                                        16u,
                                        curBase,
                                        0x100002000ULL + (uint64_t)f * 0x1000ULL,
                                        52u,
                                        1u,
                                        &outF) == 0);
        assert(outF == curBase + 3u);
        assert(ring[4095] == host1x_op_restart(0u));
        curBase = outF;
    }

    auto *ch = new MockMmio();
    struct TegraMmioOps chOps = { ch, mock_read, mock_write };
    tegra_host1x_cdma_start(&chOps, &pb);
    assert(ch->regs[HOST1X08_CHANNEL_DMASTART >> 2] == 0x00000000u);
    assert(ch->regs[HOST1X08_CHANNEL_DMASTART_HI >> 2] == 0x00000001u);
    assert(ch->regs[HOST1X08_CHANNEL_DMAPUT >> 2] == pb.pos_bytes);
    assert(ch->regs[HOST1X08_CHANNEL_DMACTRL >> 2] == 0u);
    tegra_host1x_cdma_stop(&chOps);
    assert(ch->regs[HOST1X08_CHANNEL_DMACTRL >> 2] == HOST1X08_CHANNEL_DMACTRL_DMASTOP);
    delete ch;
    printf("[PASS] test_host1x_opcodes_and_cdma\n");
}

static void test_nvdec_riscv_boot() {
    auto *mc = new MockMmio();
    mc->regs[0] = 0x49800000u;
    mc->regs[1] = 0x00000010u;
    struct TegraMmioOps mcOps = { mc, mock_read, mock_write };
    uint64_t carveout = tegra_nvdec_read_carveout_base(&mcOps);
    assert(carveout == 0x1049800000ULL);
    delete mc;

    auto *nv = new MockMmio();
    nv->auto_boot_pass = 1;
    struct TegraMmioOps nvOps = { nv, mock_read, mock_write };
    struct TegraNvdecPlatformOps plat = { nv, mock_reset, nullptr };
    assert(tegra_nvdec_boot_riscv(&nvOps, &plat, carveout, 1000u) == 0);
    assert(nv->resets == 1);
    uint64_t expected_os_code = (carveout + TEGRA234_NVDEC_OS_CODE_OFF) >> 8;
    assert(nv->regs[NVDEC_RISCV_BCR_FMCCODE_LO >> 2] == (uint32_t)(expected_os_code & 0xffffffffULL));
    assert(nv->regs[NVDEC_RISCV_BCR_FMCCODE_HI >> 2] == (uint32_t)(expected_os_code >> 32));
    assert(nv->regs[NVDEC_CG3 >> 2] == 0xfc800000u);
    assert(nv->regs[NVDEC_CG12 >> 2] == 0xffffff80u);

    uint32_t prev_writes = nv->writes;
    nv->regs[NVDEC_RISCV_CPUCTL >> 2] = (1u << 7);
    assert(tegra_nvdec_boot_riscv(&nvOps, &plat, carveout, 1000u) == 0);
    assert(nv->writes == prev_writes);
    delete nv;
    printf("[PASS] test_nvdec_riscv_boot\n");
}

static void verify_c7b0_sem_and_exec_order(const uint32_t *words,
                                           uint32_t nwords,
                                           uint64_t expected_sem_iova,
                                           uint32_t expected_sem_payload,
                                           uint32_t expected_syncpt) {
    int idx_sem_a = -1, idx_sem_b = -1, idx_sem_c = -1, idx_exec = -1, idx_sem_d = -1;
    uint32_t val_sem_a = 0u, val_sem_b = 0u, val_sem_c = 0u, val_exec = 0u, val_sem_d = ~0u;
    for (uint32_t i = 0u; i + 3u < nwords; i++) {
        if (words[i] == host1x_op_nonincr(TEGRA_THI_METHOD_OFFSET, 1u) &&
            words[i + 2u] == host1x_op_nonincr(TEGRA_THI_METHOD_DATA, 1u)) {
            uint32_t mthd = words[i + 1u] << 2;
            uint32_t data = words[i + 3u];
            if (mthd == NVC7B0_SEMAPHORE_A)      { idx_sem_a = (int)i; val_sem_a = data; }
            else if (mthd == NVC7B0_SEMAPHORE_B) { idx_sem_b = (int)i; val_sem_b = data; }
            else if (mthd == NVC7B0_SEMAPHORE_C) { idx_sem_c = (int)i; val_sem_c = data; }
            else if (mthd == NVC7B0_EXECUTE)     { idx_exec  = (int)i; val_exec  = data; }
            else if (mthd == NVC7B0_SEMAPHORE_D) { idx_sem_d = (int)i; val_sem_d = data; }
        }
    }
    assert(idx_sem_a > 0 && idx_sem_b > idx_sem_a && idx_sem_c > idx_sem_b);
    assert(idx_exec > idx_sem_c);
    assert(idx_sem_d > idx_exec);
    assert(val_sem_a == (uint32_t)((expected_sem_iova >> 32) & 0xffu));
    assert(val_sem_b == (uint32_t)(expected_sem_iova & 0xffffffffULL));
    assert(val_sem_c == expected_sem_payload);
    assert(val_exec == NVC7B0_EXECUTE_NOTIFY_ENABLE);
    assert((val_exec & NVC7B0_EXECUTE_AWAKEN_ENABLE) == 0u);
    assert(val_sem_d == NVC7B0_SEMAPHORE_D_RELEASE_32BIT);
    assert(words[nwords - 2u] == host1x_op_nonincr(HOST1X08_UCLASS_INCR_SYNCPT, 1u));
    assert(words[nwords - 1u] == host1x_op_incr_syncpt_val(HOST1X_SYNCPT_COND_OP_DONE, expected_syncpt));
}

static uint32_t ref_gob_offset(uint32_t x_byte, uint32_t y_row, uint32_t src_pitch_bytes, uint32_t gob_log2) {
    uint32_t gobs_y = 2u << (gob_log2 & 0x7u);
    uint32_t block_h = gobs_y * 8u;
    uint32_t block_w_gobs = (src_pitch_bytes + 63u) / 64u;
    uint32_t by = y_row / block_h;
    uint32_t gy = (y_row / 8u) % gobs_y;
    uint32_t yg = y_row & 7u;
    uint32_t gx = x_byte / 64u;
    uint32_t xg = x_byte & 63u;
    uint32_t goff = ((xg & 0x20u) << 3) | ((yg & 0x06u) << 5) |
                    ((xg & 0x10u) << 1) | ((yg & 0x01u) << 4) | (xg & 0x0fu);
    return (by * block_w_gobs + gx) * (gobs_y * 512u) + gy * 512u + goff;
}

static void test_nvdec_c7b0_and_untile_nv12_p010() {
    for (uint32_t frameIdx = 0u; frameIdx < NVDEC_MAX_DPB_SURFACES; frameIdx++) {
        struct NvdecC7b0Job job = {};
        job.codec = NVC7B0_CTRL_CODEC_H264;
        job.picture_index = frameIdx;
        job.stream_id = TEGRA234_SID_NVDEC;
        job.syncpt_id = 16u;
        job.err_conceal = 1u;
        job.bufs.pic_setup_iova = 0x100000000ULL + (uint64_t)frameIdx * 0x1000ULL;
        job.bufs.bitstream_iova = 0x100020000ULL + (uint64_t)frameIdx * 0x4000ULL;
        job.bufs.slice_offsets_iova = 0x100080000ULL;
        job.bufs.coloc_iova = 0x100090000ULL;
        job.bufs.status_iova = 0x1000a0000ULL;
        job.bufs.semaphore_iova = 0x1000a0100ULL;
        job.bufs.semaphore_payload = 0x5a5a0000u | (frameIdx + 1u);
        job.bufs.mbhist_iova = 0x1000b0000ULL;
        job.bufs.dpb_luma_iova[frameIdx] = 0x101000000ULL + (uint64_t)frameIdx * 0x200000ULL;
        job.bufs.dpb_chroma_iova[frameIdx] = 0x101100000ULL + (uint64_t)frameIdx * 0x200000ULL;
        job.bufs.disp_luma_iova = 0x105000000ULL;
        job.bufs.disp_chroma_iova = 0x105100000ULL;
        job.bufs.disp_buf_size = nvdec_bl_surface_size(256u, 128u, 0u);

        uint32_t words[256];
        uint32_t nwords = 0;
        assert(nvdec_c7b0_build_gather(&job, words, 256u, &nwords) == 0);
        assert(nwords > 50u);
        assert(words[0] == host1x_op_nonincr(TEGRA_THI_METHOD_OFFSET, 1u));
        assert(words[1] == (NVC7B0_SET_APPLICATION_ID >> 2));
        assert(words[3] == NVC7B0_APP_ID_H264);
        verify_c7b0_sem_and_exec_order(words, nwords,
                                       job.bufs.semaphore_iova,
                                       job.bufs.semaphore_payload,
                                       16u);
    }

    assert(nvdec_bl_surface_size(256u, 128u, 1u) == 256u * 128u);
    assert(nvdec_bl_surface_size(256u, 20u, 0u) == 256u * 32u);
    assert(nvdec_bl_surface_size(256u, 20u, 1u) == 256u * 32u);
    assert(nvdec_bl_surface_size(256u, 36u, 1u) == 256u * 64u);

    /* Bit-exact NV12 (8-bit 420v/420f) untile across aligned + unaligned/odd geometries & GOB heights */
    const struct { uint32_t w, h, gob; } kCases[] = {
        { 128u, 32u, 0u },
        { 192u, 64u, 1u },
        { 130u, 35u, 0u }, /* Non-multiple of 64 width + odd height row tail */
        { 100u, 50u, 2u }, /* GOB_8 = 64 rows */
    };
    for (size_t c = 0u; c < sizeof(kCases) / sizeof(kCases[0]); c++) {
        const uint32_t W = kCases[c].w, H = kCases[c].h, gob = kCases[c].gob;
        const uint32_t uvW = ((W + 1u) / 2u) * 2u;
        const uint32_t uvH = (H + 1u) / 2u;
        const uint32_t srcPitch = NVDEC_ALIGN_256(W);
        const uint32_t dstYPitch = W + 17u;
        const uint32_t dstUvPitch = uvW + 12u;
        const uint32_t blYSz = nvdec_bl_surface_size(srcPitch, H, gob);
        const uint32_t blUvSz = nvdec_bl_surface_size(srcPitch, uvH, gob);

        uint8_t *blY = (uint8_t *)calloc(1u, blYSz);
        uint8_t *blUv = (uint8_t *)calloc(1u, blUvSz);
        uint8_t *dstY = (uint8_t *)calloc(1u, (size_t)dstYPitch * H);
        uint8_t *dstUv = (uint8_t *)calloc(1u, (size_t)dstUvPitch * uvH);
        uint8_t *expY = (uint8_t *)calloc(1u, (size_t)dstYPitch * H);
        uint8_t *expUv = (uint8_t *)calloc(1u, (size_t)dstUvPitch * uvH);

        for (uint32_t y = 0u; y < H; y++) {
            for (uint32_t x = 0u; x < W; x++) {
                uint8_t v = (uint8_t)((y * 13u + x * 7u + 0x29u) & 0xffu);
                expY[(size_t)y * dstYPitch + x] = v;
                blY[ref_gob_offset(x, y, srcPitch, gob)] = v;
            }
        }
        for (uint32_t y = 0u; y < uvH; y++) {
            for (uint32_t x = 0u; x < uvW; x++) {
                uint8_t v = (uint8_t)((y * 19u + x * 5u + 0x81u) & 0xffu);
                expUv[(size_t)y * dstUvPitch + x] = v;
                blUv[ref_gob_offset(x, y, srcPitch, gob)] = v;
            }
        }

        assert(nvdec_bl_untile_nv12(blY, blUv, dstY, dstUv, W, H,
                                    srcPitch, srcPitch, dstYPitch, dstUvPitch, gob) == 0);
        assert(memcmp(dstY, expY, (size_t)dstYPitch * H) == 0);
        assert(memcmp(dstUv, expUv, (size_t)dstUvPitch * uvH) == 0);
        free(blY); free(blUv); free(dstY); free(dstUv); free(expY); free(expUv);
    }

    /* Bit-exact P010 (10-bit x420/xf20) untile for BOTH LSB-aligned (shift=6) & MSB-aligned (shift=0) */
    for (uint32_t shift_mode = 0u; shift_mode <= 6u; shift_mode += 6u) {
        for (size_t c = 0u; c < sizeof(kCases) / sizeof(kCases[0]); c++) {
            const uint32_t W = kCases[c].w, H = kCases[c].h, gob = kCases[c].gob;
            const uint32_t uvSamples = ((W + 1u) / 2u) * 2u;
            const uint32_t uvH = (H + 1u) / 2u;
            const uint32_t srcPitch = NVDEC_ALIGN_256(uvSamples * 2u);
            const uint32_t dstYPitch = (W + 7u) * 2u;
            const uint32_t dstUvPitch = (uvSamples + 6u) * 2u;
            const uint32_t blYSz = nvdec_bl_surface_size(srcPitch, H, gob);
            const uint32_t blUvSz = nvdec_bl_surface_size(srcPitch, uvH, gob);

            uint8_t *blY = (uint8_t *)calloc(1u, blYSz);
            uint8_t *blUv = (uint8_t *)calloc(1u, blUvSz);
            uint16_t *dstY = (uint16_t *)calloc(1u, (size_t)dstYPitch * H);
            uint16_t *dstUv = (uint16_t *)calloc(1u, (size_t)dstUvPitch * uvH);
            uint16_t *expY = (uint16_t *)calloc(1u, (size_t)dstYPitch * H);
            uint16_t *expUv = (uint16_t *)calloc(1u, (size_t)dstUvPitch * uvH);

            for (uint32_t y = 0u; y < H; y++) {
                for (uint32_t x = 0u; x < W; x++) {
                    uint16_t sample10 = (uint16_t)((y * 37u + x * 11u + 0x155u) & 0x03ffu);
                    uint16_t raw_word = (shift_mode == 6u)
                        ? (uint16_t)(sample10 | 0xfc00u)   /* High garbage bits stripped on << 6 */
                        : (uint16_t)((sample10 << 6) | 0x2au); /* Low 6 bits masked to 0 in P010 */
                    expY[(size_t)y * (dstYPitch / 2u) + x] = (uint16_t)(sample10 << 6);
                    uint32_t off0 = ref_gob_offset(x * 2u, y, srcPitch, gob);
                    uint32_t off1 = ref_gob_offset(x * 2u + 1u, y, srcPitch, gob);
                    blY[off0] = (uint8_t)(raw_word & 0xffu);
                    blY[off1] = (uint8_t)(raw_word >> 8);
                }
            }
            for (uint32_t y = 0u; y < uvH; y++) {
                for (uint32_t x = 0u; x < uvSamples; x++) {
                    uint16_t sample10 = (uint16_t)((y * 23u + x * 17u + 0x2aau) & 0x03ffu);
                    uint16_t raw_word = (shift_mode == 6u)
                        ? sample10
                        : (uint16_t)((sample10 << 6) | 0x1fu);
                    expUv[(size_t)y * (dstUvPitch / 2u) + x] = (uint16_t)(sample10 << 6);
                    uint32_t off0 = ref_gob_offset(x * 2u, y, srcPitch, gob);
                    uint32_t off1 = ref_gob_offset(x * 2u + 1u, y, srcPitch, gob);
                    blUv[off0] = (uint8_t)(raw_word & 0xffu);
                    blUv[off1] = (uint8_t)(raw_word >> 8);
                }
            }

            assert(nvdec_bl_untile_p010(blY, blUv, dstY, dstUv, W, H,
                                        srcPitch, srcPitch, dstYPitch, dstUvPitch,
                                        gob, shift_mode) == 0);
            assert(memcmp(dstY, expY, (size_t)dstYPitch * H) == 0);
            assert(memcmp(dstUv, expUv, (size_t)dstUvPitch * uvH) == 0);
            /* Verify every output P010 sample has clean zero LSBs [5:0] */
            for (uint32_t y = 0u; y < H; y++) {
                for (uint32_t x = 0u; x < W; x++) {
                    assert((dstY[(size_t)y * (dstYPitch / 2u) + x] & 0x3fu) == 0u);
                }
            }
            free(blY); free(blUv); free(dstY); free(dstUv); free(expY); free(expUv);
        }
    }
    printf("[PASS] test_nvdec_c7b0_and_untile_nv12_p010\n");
}

static void test_nvenc_fw_and_c7b7() {
    uint8_t fw[64] = {};
    uint32_t hdr[7] = { 0x10deu, 1u, 64u, 0u, 32u, 16u, 1u };
    memcpy(fw, hdr, sizeof(hdr));
    struct TegraFalconFwHeader parsed;
    assert(tegra_nvenc_parse_fw_header(fw, sizeof(fw), &parsed) == 0);
    assert(parsed.bin_size == 64u && parsed.data_offset == 32u && parsed.data_size == 16u);

    struct TegraNvencJobParams ep = {};
    ep.app_id = NVC7B7_SET_APP_ID_H264;
    ep.stream_id = TEGRA234_SID_NVENC;
    ep.syncpt_id = 17u;
    ep.ref_pic0_luma_iova = 0x103000000ULL;
    ep.semaphore_iova = 0x103010000ULL;
    ep.semaphore_payload = 0x42u;
    uint32_t words[64];
    uint32_t n = 0;
    assert(tegra_nvenc_build_c7b7_gather(&ep, words, 64u, &n) == 0);
    assert(n > 16u);
    assert(words[1] == (NVC7B7_SET_APPLICATION_ID >> 2));
    assert(words[3] == NVC7B7_SET_APP_ID_H264);
    assert(words[n - 1u] == host1x_op_imm_incr_syncpt(1u, 17u));
    printf("[PASS] test_nvenc_fw_and_c7b7\n");
}

static void test_h264_annexb_and_api() {
    static const uint8_t au[] = {
        0x00, 0x00, 0x00, 0x01, 0x67, 0x42, 0xc0, 0x0a, 0xf4, 0x21, 0x32,
        0x00, 0x00, 0x00, 0x01, 0x68, 0xce, 0x3c, 0x80,
        0x00, 0x00, 0x00, 0x01, 0x65, 0x88, 0x84, 0x20
    };
    struct Tegra234DecodeConfig cfg = { ORIN_VIDEO_CODEC_H264, 0u, 0u, T234_BACKEND_MOCK, 1u };
    Tegra234DecoderCtx *dec = tegra234_decoder_create(&cfg);
    assert(dec != nullptr);
    struct Tegra234DecodedFrame frame = {};
    uint32_t first_alloc_calls = 0u;
    for (uint32_t f = 1u; f <= 16u; f++) {
        int rc = tegra234_decoder_submit_annexb(dec, au, sizeof(au), 0x1200u + f, &frame);
        assert(rc == 0);
        assert(frame.width == 64u && frame.height == 64u);
        assert(frame.y_pitch == 256u && frame.uv_pitch == 256u);
        assert(frame.iosurface_id == 0x1200u + f);
        assert(frame.syncpt_fence == f);
        assert(frame.gather_words > 36u);
        assert(frame.pic_setup_bytes >= 512u && (frame.pic_setup_bytes % 256u) == 0u);
        if (f == 1u) {
            first_alloc_calls = frame.pool_alloc_calls;
            assert(first_alloc_calls > 0u);
        } else {
            /* Persistent DMA pool reuses buffers instead of re-allocating every frame */
            assert(frame.pool_reuse_hits > 0u);
        }
    }
    tegra234_decoder_destroy(dec);

    static const uint8_t real_pps[] = { 0x68, 0xce, 0x0f, 0x2c, 0x80 };
    struct H264Pps pps;
    assert(h264_parse_pps(real_pps, sizeof(real_pps), &pps) == 0);
    assert(pps.transform_8x8_mode_flag == 0u);
    assert(pps.chroma_qp_index_offset == -2);
    assert(pps.second_chroma_qp_index_offset == -2);
    assert(pps.pic_init_qp_minus26 == -3);
    printf("[PASS] test_h264_annexb_and_api (%ux%u gather=%u pic_setup=%llu frames=16 pool_reuse=%u)\n",
           frame.width, frame.height, frame.gather_words,
           (unsigned long long)frame.pic_setup_bytes, frame.pool_reuse_hits);
}

static size_t build_h264_high_sps(uint32_t sps_id,
                                  uint32_t max_ref_frames,
                                  uint32_t reorder_frames,
                                  uint32_t poc_type,
                                  int custom_scaling,
                                  uint8_t *out,
                                  size_t cap) {
    TestBitWriter bw;
    bw.init();
    bw.put_u(8u, 100u); /* High profile */
    bw.put_u(8u, 0x00u);
    bw.put_u(8u, 40u);  /* Level 4.0 */
    bw.put_ue(sps_id);
    bw.put_ue(1u);      /* chroma_format_idc = 4:2:0 */
    bw.put_ue(0u);      /* bit_depth_luma_minus8 */
    bw.put_ue(0u);      /* bit_depth_chroma_minus8 */
    bw.put_bit(0u);     /* qpprime_y_zero_transform_bypass_flag */
    bw.put_bit(custom_scaling ? 1u : 0u);
    if (custom_scaling) {
        /* List 0: custom 4x4 in zig-zag: zz[0]=10 (delta=+2), zz[1]=20 (delta=+10), zz[2]=30 (delta=+10), rest 30 (delta=0) */
        bw.put_bit(1u);
        bw.put_se(2);
        bw.put_se(10);
        bw.put_se(10);
        for (uint32_t j = 3u; j < 16u; j++) bw.put_se(0);
        /* List 1: absent -> fallback rule A copies List 0 */
        bw.put_bit(0u);
        /* List 2: present with useDefaultScalingMatrixFlag (first delta = -8 -> nextScale = 0 -> Default_4x4_Intra) */
        bw.put_bit(1u);
        bw.put_se(-8);
        /* Lists 3..5: absent -> List 3 falls back to Default_4x4_Inter, 4..5 copy List 3 */
        bw.put_bit(0u);
        bw.put_bit(0u);
        bw.put_bit(0u);
        /* List 6 (8x8 Y Intra): custom zz[0]=12 (delta=+4), zz[1]=25 (delta=+13), zz[2]=33 (delta=+8), rest 33 */
        bw.put_bit(1u);
        bw.put_se(4);
        bw.put_se(13);
        bw.put_se(8);
        for (uint32_t j = 3u; j < 64u; j++) bw.put_se(0);
        /* List 7 (8x8 Y Inter): absent -> fallback rule A uses Default_8x8_Inter */
        bw.put_bit(0u);
    }
    bw.put_ue(0u); /* log2_max_frame_num_minus4 = 0 -> MaxFrameNum = 16 */
    bw.put_ue(poc_type);
    if (poc_type == 0u) {
        bw.put_ue(0u); /* log2_max_pic_order_cnt_lsb_minus4 = 0 -> MaxPicOrderCntLsb = 16 */
    } else if (poc_type == 1u) {
        bw.put_bit(0u); /* delta_pic_order_always_zero_flag = 0 */
        bw.put_se(-1);  /* offset_for_non_ref_pic */
        bw.put_se(0);   /* offset_for_top_to_bottom_field */
        bw.put_ue(2u);  /* num_ref_frames_in_pic_order_cnt_cycle = 2 */
        bw.put_se(2);
        bw.put_se(4);
    }
    bw.put_ue(max_ref_frames);
    bw.put_bit(0u);     /* gaps_in_frame_num_value_allowed_flag */
    bw.put_ue(7u);      /* pic_width_in_mbs_minus1 = 7 -> 128 */
    bw.put_ue(5u);      /* pic_height_in_map_units_minus1 = 5 -> 96 */
    bw.put_bit(1u);     /* frame_mbs_only_flag = 1 */
    bw.put_bit(1u);     /* direct_8x8_inference_flag = 1 */
    bw.put_bit(1u);     /* frame_cropping_flag = 1 -> crop 4 right, 4 bottom -> 120x88 */
    bw.put_ue(0u); bw.put_ue(2u); bw.put_ue(0u); bw.put_ue(2u);
    /* VUI with bitstream_restriction_flag */
    bw.put_bit(1u);
    for (uint32_t k = 0u; k < 8u; k++) bw.put_bit(0u); /* aspect..pic_struct = 0 */
    bw.put_bit(1u); /* bitstream_restriction_flag */
    bw.put_bit(1u);
    bw.put_ue(0u); bw.put_ue(0u); bw.put_ue(0u); bw.put_ue(0u);
    bw.put_ue(reorder_frames);
    bw.put_ue(max_ref_frames);
    bw.finish_rbsp();
    return bw.emit_h264_nalu(3u, 7u, out, cap);
}

static size_t build_h264_high_pps(uint32_t pps_id, uint32_t sps_id, int transform_8x8,
                                  uint8_t *out, size_t cap) {
    TestBitWriter bw;
    bw.init();
    bw.put_ue(pps_id);
    bw.put_ue(sps_id);
    bw.put_bit(1u); /* CABAC */
    bw.put_bit(0u); /* bottom_field_pic_order_in_frame_present_flag */
    bw.put_ue(0u);  /* num_slice_groups_minus1 */
    bw.put_ue(1u);  /* num_ref_idx_l0_default_active_minus1 = 1 (2 refs) */
    bw.put_ue(0u);  /* num_ref_idx_l1_default_active_minus1 = 0 (1 ref) */
    bw.put_bit(0u); /* weighted_pred_flag */
    bw.put_u(2u, 0u); /* weighted_bipred_idc */
    bw.put_se(-2);  /* pic_init_qp_minus26 */
    bw.put_se(0);
    bw.put_se(1);   /* chroma_qp_index_offset */
    bw.put_bit(1u); /* deblocking_filter_control_present_flag */
    bw.put_bit(0u); /* constrained_intra_pred_flag */
    bw.put_bit(0u); /* redundant_pic_cnt_present_flag */
    bw.put_bit(transform_8x8 ? 1u : 0u);
    bw.put_bit(0u); /* pic_scaling_matrix_present_flag = 0 -> inherit SPS scaling lists */
    bw.put_se(-3);  /* second_chroma_qp_index_offset */
    bw.finish_rbsp();
    return bw.emit_h264_nalu(3u, 8u, out, cap);
}

struct H264SliceSpec {
    uint8_t  nal_ref_idc;
    uint8_t  is_idr;
    uint32_t slice_type; /* 0=P, 1=B, 2=I */
    uint32_t pps_id;
    uint32_t frame_num;
    uint32_t idr_pic_id;
    uint32_t poc_lsb;
    int32_t  delta_poc0;
    uint32_t poc_type;
    int      override_refs;
    uint32_t l0_minus1;
    uint32_t l1_minus1;
    int      rplm_l0_op; /* -1 = none, 0 = sub diff_minus1, 2 = long_term_pic_num */
    uint32_t rplm_l0_arg;
    int      mmco_op;    /* 0 = sliding window, 1..6 = single MMCO op */
    uint32_t mmco_arg0;
    uint32_t mmco_arg1;
    size_t   pad_bytes;  /* Extra payload bytes (e.g. >256B for 4-byte avcC test) */
};

static size_t build_h264_slice_nalu(const H264SliceSpec &sp, uint8_t *out, size_t cap) {
    TestBitWriter bw;
    bw.init();
    bw.put_ue(0u); /* first_mb_in_slice */
    bw.put_ue(sp.slice_type);
    bw.put_ue(sp.pps_id);
    bw.put_u(4u, sp.frame_num & 0xfu);
    if (sp.is_idr) {
        bw.put_ue(sp.idr_pic_id);
    }
    if (sp.poc_type == 0u) {
        bw.put_u(4u, sp.poc_lsb & 0xfu);
    } else if (sp.poc_type == 1u) {
        bw.put_se(sp.delta_poc0);
    }
    if (sp.slice_type == NVDEC_H264_SLICE_B) {
        bw.put_bit(1u); /* direct_spatial_mv_pred_flag */
    }
    if (sp.slice_type == NVDEC_H264_SLICE_P || sp.slice_type == NVDEC_H264_SLICE_B) {
        bw.put_bit(sp.override_refs ? 1u : 0u);
        if (sp.override_refs) {
            bw.put_ue(sp.l0_minus1);
            if (sp.slice_type == NVDEC_H264_SLICE_B) {
                bw.put_ue(sp.l1_minus1);
            }
        }
        /* ref_pic_list_modification L0 */
        if (sp.rplm_l0_op >= 0) {
            bw.put_bit(1u);
            bw.put_ue((uint32_t)sp.rplm_l0_op);
            bw.put_ue(sp.rplm_l0_arg);
            bw.put_ue(3u);
        } else {
            bw.put_bit(0u);
        }
        if (sp.slice_type == NVDEC_H264_SLICE_B) {
            bw.put_bit(0u); /* no L1 mod */
        }
    }
    if (sp.nal_ref_idc != 0u) {
        if (sp.is_idr) {
            bw.put_bit(0u); /* no_output_of_prior_pics_flag */
            bw.put_bit(0u); /* long_term_reference_flag */
        } else if (sp.mmco_op > 0) {
            bw.put_bit(1u); /* adaptive_ref_pic_marking_mode_flag */
            bw.put_ue((uint32_t)sp.mmco_op);
            if (sp.mmco_op == 1 || sp.mmco_op == 2 || sp.mmco_op == 4 || sp.mmco_op == 6) {
                bw.put_ue(sp.mmco_arg0);
            } else if (sp.mmco_op == 3) {
                bw.put_ue(sp.mmco_arg0);
                bw.put_ue(sp.mmco_arg1);
            }
            bw.put_ue(0u); /* end MMCO */
        } else {
            bw.put_bit(0u); /* sliding window */
        }
    }
    /* Dummy slice payload bits + optional padding to test >256-byte 4B avcC lengths */
    bw.put_u(8u, 0x5au);
    for (size_t p = 0u; p < sp.pad_bytes; p++) {
        bw.put_u(8u, 0xa5u);
    }
    bw.finish_rbsp();
    return bw.emit_h264_nalu(sp.nal_ref_idc, sp.is_idr ? 5u : 1u, out, cap);
}

static void test_h264_stateless_ipb_dpb_poc_mmco() {
    uint8_t sps_nal[256], pps_nal[128];
    size_t sps_len = build_h264_high_sps(3u, 3u, 2u, 0u, 1, sps_nal, sizeof(sps_nal));
    size_t pps_len = build_h264_high_pps(12u, 3u, 1, pps_nal, sizeof(pps_nal));

    /* Build avcC extradata with 4-byte NALU length size (lengthSizeMinusOne = 3) */
    uint8_t avcc[512];
    size_t ap = 0u;
    avcc[ap++] = 1u;
    avcc[ap++] = sps_nal[1];
    avcc[ap++] = sps_nal[2];
    avcc[ap++] = sps_nal[3];
    avcc[ap++] = 0xffu; /* lengthSizeMinusOne = 3 -> 4 bytes */
    avcc[ap++] = 0xe1u; /* 1 SPS */
    avcc[ap++] = (uint8_t)(sps_len >> 8);
    avcc[ap++] = (uint8_t)(sps_len & 0xffu);
    memcpy(avcc + ap, sps_nal, sps_len); ap += sps_len;
    avcc[ap++] = 1u;    /* 1 PPS */
    avcc[ap++] = (uint8_t)(pps_len >> 8);
    avcc[ap++] = (uint8_t)(pps_len & 0xffu);
    memcpy(avcc + ap, pps_nal, pps_len); ap += pps_len;

    struct NvdecH264Core core;
    nvdec_h264_core_init(&core);
    assert(nvdec_h264_core_parse_avcc(&core, avcc, ap) == 0);
    assert(core.nal_length_size == 4u);
    assert(core.sps[3].valid && core.sps[3].width == 124u && core.sps[3].height == 92u);
    assert(core.pps[12].valid && core.pps[12].second_chroma_qp_index_offset == -3);

    /*
     * Multi-frame I/P/B GOP in decode order:
     *   0: IDR  fn=0  poc_lsb=0  (POC 0)  ref
     *   1: P    fn=1  poc_lsb=6  (POC 6)  ref
     *   2: B    fn=2  poc_lsb=2  (POC 2)  non-ref (coloc = P(POC 6))
     *   3: B    fn=2  poc_lsb=4  (POC 4)  ref     (B-ref)
     *   4: P    fn=3  poc_lsb=12 (POC 12) ref     (evicts oldest ST ref fn=0 via sliding window max_refs=3!)
     *   5: B    fn=4  poc_lsb=8  (POC 8)  non-ref
     *   6: B    fn=4  poc_lsb=10 (POC 10) non-ref
     *   7: P    fn=5  poc_lsb=2  (POC 18, MSB wrap +16!) ref, MMCO 3 promotes fn=3 -> LT idx 1
     *   8: P    fn=6  poc_lsb=4  (POC 20) ref, RPLM L0 forces LT idx 1 to L0[0], MMCO 1 drops fn=5
     */
    const H264SliceSpec gop[] = {
        { 3u, 1u, NVDEC_H264_SLICE_I, 12u, 0u, 7u,  0u, 0, 0u, 0, 0u, 0u, -1, 0u, 0, 0u, 0u, 270u },
        { 2u, 0u, NVDEC_H264_SLICE_P, 12u, 1u, 0u,  6u, 0, 0u, 1, 0u, 0u, -1, 0u, 0, 0u, 0u, 0u },
        { 0u, 0u, NVDEC_H264_SLICE_B, 12u, 2u, 0u,  2u, 0, 0u, 1, 0u, 0u, -1, 0u, 0, 0u, 0u, 0u },
        { 1u, 0u, NVDEC_H264_SLICE_B, 12u, 2u, 0u,  4u, 0, 0u, 1, 0u, 0u, -1, 0u, 0, 0u, 0u, 0u },
        { 2u, 0u, NVDEC_H264_SLICE_P, 12u, 3u, 0u, 12u, 0, 0u, 1, 1u, 0u, -1, 0u, 0, 0u, 0u, 0u },
        { 0u, 0u, NVDEC_H264_SLICE_B, 12u, 4u, 0u,  8u, 0, 0u, 1, 0u, 0u, -1, 0u, 0, 0u, 0u, 0u },
        { 0u, 0u, NVDEC_H264_SLICE_B, 12u, 4u, 0u, 10u, 0, 0u, 1, 0u, 0u, -1, 0u, 0, 0u, 0u, 0u },
        /* Frame 7: POC wraps 12 -> lsb 2 => MSB=16, POC=18; MMCO 3: diff_minus1 = (5 - 3) - 1 = 1 -> fn=3 becomes LT idx 1 */
        { 2u, 0u, NVDEC_H264_SLICE_P, 12u, 5u, 0u,  2u, 0, 0u, 1, 1u, 0u, -1, 0u, 3, 1u, 1u, 0u },
        /* Frame 8: POC=20; RPLM L0 op=2 selects LT idx 1 into L0[0]; MMCO 1 diff_minus1=0 drops fn=5 */
        { 2u, 0u, NVDEC_H264_SLICE_P, 12u, 6u, 0u,  4u, 0, 0u, 1, 1u, 0u,  2, 1u, 1, 0u, 0u, 0u },
    };

    uint8_t bs_out[4096];
    uint32_t so_out[65];
    int32_t display_pocs[32];
    uint32_t n_disp = 0u;
    uint32_t p6_slot = 0xffu, p12_slot = 0xffu;

    /* Test 1/2/4-byte avcC lengths AND Annex-B across the GOP */
    for (size_t i = 0u; i < sizeof(gop) / sizeof(gop[0]); i++) {
        uint8_t raw_nal[1024], pkt[1200];
        size_t nlen = build_h264_slice_nalu(gop[i], raw_nal, sizeof(raw_nal));
        uint32_t len_mode = (i == 0u) ? 4u : ((i == 1u) ? 2u : ((i == 2u) ? 1u : 0u));
        size_t pkt_len = (len_mode == 0u)
            ? wrap_nalu_annexb(raw_nal, nlen, pkt, 0u, (i & 1u) != 0u)
            : wrap_nalu_length(raw_nal, nlen, pkt, 0u, len_mode);

        struct NvdecH264DecodeOutput dec_out;
        assert(nvdec_h264_core_decode_au(&core, pkt, pkt_len, len_mode,
                                         bs_out, sizeof(bs_out), so_out, 65u, &dec_out) == 0);

        if (i == 0u) {
            /* Verify zig-zag -> raster custom scaling lists & H.264 default fallback tables */
            /* zz[0]=10 -> raster[0], zz[1]=20 -> raster[1], zz[2]=30 -> raster[4] (row 1 col 0!) */
            assert(dec_out.pic_params.weight_scale_4x4[0][0] == 10u);
            assert(dec_out.pic_params.weight_scale_4x4[0][1] == 20u);
            assert(dec_out.pic_params.weight_scale_4x4[0][4] == 30u);
            /* List 1 copied List 0 (fallback A); List 2 used Default_4x4_Intra (raster[0]=6, [1]=13, [4]=13, [15]=42) */
            assert(dec_out.pic_params.weight_scale_4x4[1][4] == 30u);
            assert(dec_out.pic_params.weight_scale_4x4[2][0] == 6u);
            assert(dec_out.pic_params.weight_scale_4x4[2][1] == 13u);
            assert(dec_out.pic_params.weight_scale_4x4[2][15] == 42u);
            /* List 3 used Default_4x4_Inter (raster[0]=10, [1]=14, [15]=34) */
            assert(dec_out.pic_params.weight_scale_4x4[3][0] == 10u);
            assert(dec_out.pic_params.weight_scale_4x4[3][15] == 34u);
            /* 8x8 Y Intra: zz[0]=12->raster[0], zz[1]=25->raster[1], zz[2]=33->raster[8] (row 1 col 0!) */
            assert(dec_out.pic_params.weight_scale_8x8[0][0] == 12u);
            assert(dec_out.pic_params.weight_scale_8x8[0][1] == 25u);
            assert(dec_out.pic_params.weight_scale_8x8[0][8] == 33u);
            /* 8x8 Y Inter: Default_8x8_Inter (raster[0]=9, [63]=35) */
            assert(dec_out.pic_params.weight_scale_8x8[1][0] == 9u);
            assert(dec_out.pic_params.weight_scale_8x8[1][63] == 35u);
            assert(dec_out.curr_poc == 0);
        } else if (i == 1u) {
            p6_slot = dec_out.curr_pic_idx;
            assert(dec_out.curr_poc == 6 && dec_out.active_ref_count == 1u);
        } else if (i == 2u) {
            /* B-frame POC 2: L0[0]=IDR(0), L1[0]=P(6) -> coloc_ref_idx == p6_slot */
            assert(dec_out.curr_poc == 2);
            assert(dec_out.coloc_ref_idx == p6_slot);
        } else if (i == 4u) {
            p12_slot = dec_out.curr_pic_idx;
            assert(dec_out.curr_poc == 12 && dec_out.active_ref_count == 3u);
        } else if (i == 5u) {
            /* Sliding window on frame 4 evicted fn=0, so active refs are {fn=1, fn=2(B-ref), fn=3} = 3 refs */
            assert(dec_out.active_ref_count == 3u);
            for (uint32_t r = 0u; r < 3u; r++) {
                assert(dec_out.pic_params.dpb[r].frame_idx != 0);
            }
        } else if (i == 7u) {
            assert(dec_out.curr_poc == 18); /* POC MSB wrap (+16 + 2) */
        } else if (i == 8u) {
            assert(dec_out.curr_poc == 20);
            /* Verify MMCO 3 promoted fn=3 (p12_slot) to long-term idx 1 in dpb[], and RPLM put it at L0[0] */
            int saw_lt = 0;
            for (uint32_t r = 0u; r < dec_out.active_ref_count; r++) {
                if (dec_out.pic_params.dpb[r].is_long_term) {
                    assert(dec_out.pic_params.dpb[r].index == p12_slot);
                    assert(dec_out.pic_params.dpb[r].frame_idx == 1);
                    saw_lt = 1;
                }
            }
            assert(saw_lt == 1);
            assert(dec_out.ref_list_l0[0] == p12_slot);
        }

        for (uint32_t d = 0u; d < dec_out.display_count; d++) {
            display_pocs[n_disp++] = dec_out.display_frames[d].poc;
        }
    }

    /* Flush remaining DPB frames and verify strictly ascending display POC sequence */
    struct NvdecH264DisplayFrame flushed[17];
    uint32_t n_flushed = 0u;
    assert(nvdec_h264_core_flush(&core, flushed, 17u, &n_flushed) == 0);
    for (uint32_t d = 0u; d < n_flushed; d++) {
        display_pocs[n_disp++] = flushed[d].poc;
    }
    const int32_t kExpectedPocs[9] = { 0, 2, 4, 6, 8, 10, 12, 18, 20 };
    assert(n_disp == 9u);
    for (uint32_t i = 0u; i < 9u; i++) {
        assert(display_pocs[i] == kExpectedPocs[i]);
    }

    /* Also verify POC Type 1 and Type 2 + MMCO 5 & 6 */
    for (uint32_t pt = 1u; pt <= 2u; pt++) {
        struct NvdecH264Core c2;
        nvdec_h264_core_init(&c2);
        size_t sl = build_h264_high_sps(0u, 2u, 0u, pt, 0, sps_nal, sizeof(sps_nal));
        size_t pl = build_h264_high_pps(0u, 0u, 0, pps_nal, sizeof(pps_nal));
        assert(nvdec_h264_core_parse_sps(&c2, sps_nal, sl) == 0);
        assert(nvdec_h264_core_parse_pps(&c2, pps_nal, pl) == 0);

        uint8_t raw[256], pkt[300];
        struct NvdecH264DecodeOutput o;
        H264SliceSpec s0 = { 3u, 1u, NVDEC_H264_SLICE_I, 0u, 0u, 1u, 0u, 0, pt, 0, 0u, 0u, -1, 0u, 0, 0u, 0u, 0u };
        size_t nl = build_h264_slice_nalu(s0, raw, sizeof(raw));
        size_t pkl = wrap_nalu_annexb(raw, nl, pkt, 0u, 1);
        assert(nvdec_h264_core_decode_au(&c2, pkt, pkl, 0u, bs_out, sizeof(bs_out), so_out, 65u, &o) == 0);
        assert(o.curr_poc == 0);

        /* P-frame with MMCO 6 (mark current as LT idx 0) */
        H264SliceSpec s1 = { 2u, 0u, NVDEC_H264_SLICE_P, 0u, 1u, 0u, 0u, 0, pt, 0, 0u, 0u, -1, 0u, 6, 0u, 0u, 0u };
        nl = build_h264_slice_nalu(s1, raw, sizeof(raw));
        pkl = wrap_nalu_annexb(raw, nl, pkt, 0u, 1);
        assert(nvdec_h264_core_decode_au(&c2, pkt, pkl, 0u, bs_out, sizeof(bs_out), so_out, 65u, &o) == 0);
        assert(o.curr_poc == 2);
        assert(c2.dpb[o.curr_pic_idx].is_long_term == 1u);

        /* P-frame with MMCO 5 (clear all refs & reset POC to 0) */
        H264SliceSpec s2 = { 2u, 0u, NVDEC_H264_SLICE_P, 0u, 2u, 0u, 0u, 0, pt, 0, 0u, 0u, -1, 0u, 5, 0u, 0u, 0u };
        nl = build_h264_slice_nalu(s2, raw, sizeof(raw));
        pkl = wrap_nalu_annexb(raw, nl, pkt, 0u, 1);
        assert(nvdec_h264_core_decode_au(&c2, pkt, pkl, 0u, bs_out, sizeof(bs_out), so_out, 65u, &o) == 0);
        assert(o.curr_poc == 0);
    }

    printf("[PASS] test_h264_stateless_ipb_dpb_poc_mmco\n");
}

static void write_hevc_ptl(TestBitWriter &bw, uint8_t profile_idc) {
    bw.put_u(2u, 0u);
    bw.put_bit(0u);
    bw.put_u(5u, profile_idc);
    bw.put_u(32u, 1u << (31u - (profile_idc & 31u)));
    bw.put_u(24u, 0xb00000u);
    bw.put_u(24u, 0x000000u);
    bw.put_u(8u, 120u); /* Level 4.0 */
}

static size_t build_hevc_vps(uint8_t vps_id, uint8_t profile_idc, uint8_t *out, size_t cap) {
    TestBitWriter bw;
    bw.init();
    bw.put_u(4u, vps_id);
    bw.put_u(2u, 3u);
    bw.put_u(6u, 0u);
    bw.put_u(3u, 0u);
    bw.put_bit(1u);
    bw.put_u(16u, 0xffffu);
    write_hevc_ptl(bw, profile_idc);
    bw.put_bit(1u);
    bw.put_ue(4u); /* max_dec_pic_buffering_minus1 = 4 (5 surfaces) */
    bw.put_ue(2u); /* max_num_reorder_pics = 2 */
    bw.put_ue(0u);
    bw.put_u(6u, 0u);
    bw.put_ue(0u);
    bw.put_bit(0u);
    bw.put_bit(0u);
    bw.finish_rbsp();
    return bw.emit_hevc_nalu(NVDEC_HEVC_NAL_VPS, 1u, out, cap);
}

static size_t build_hevc_sps(uint8_t sps_id, uint8_t vps_id, uint8_t bit_depth,
                             int enable_scaling, int custom_scaling, int enable_pcm,
                             uint8_t *out, size_t cap) {
    TestBitWriter bw;
    bw.init();
    bw.put_u(4u, vps_id);
    bw.put_u(3u, 0u);
    bw.put_bit(1u);
    write_hevc_ptl(bw, (bit_depth == 10u) ? 2u : 1u);
    bw.put_ue(sps_id);
    bw.put_ue(1u);     /* 4:2:0 */
    bw.put_ue(192u);   /* width = 192 */
    bw.put_ue(128u);   /* height = 128 */
    bw.put_bit(0u);    /* conformance_window_flag */
    bw.put_ue(bit_depth - 8u);
    bw.put_ue(bit_depth - 8u);
    bw.put_ue(0u);     /* log2_max_pic_order_cnt_lsb_minus4 = 0 -> MaxPicOrderCntLsb = 16 */
    bw.put_bit(1u);
    bw.put_ue(4u);     /* max_dec_pic_buffering_minus1 = 4 */
    bw.put_ue(2u);     /* max_num_reorder_pics = 2 */
    bw.put_ue(0u);

    bw.put_ue(0u);     /* log2_min_cb_minus3 = 0 -> 8 */
    bw.put_ue(3u);     /* log2_diff_cb = 3 -> CTB = 64 */
    bw.put_ue(0u);     /* log2_min_tb_minus2 = 0 -> 4 */
    bw.put_ue(3u);     /* log2_diff_tb = 3 -> max TB = 32 */
    bw.put_ue(2u);     /* depth_inter */
    bw.put_ue(2u);     /* depth_intra */

    bw.put_bit(enable_scaling ? 1u : 0u);
    if (enable_scaling) {
        bw.put_bit(custom_scaling ? 1u : 0u);
        if (custom_scaling) {
            for (uint32_t size_id = 0u; size_id < 4u; size_id++) {
                uint32_t step = (size_id == 3u) ? 3u : 1u;
                for (uint32_t matrix_id = 0u; matrix_id < 6u; matrix_id += step) {
                    if (size_id == 0u && matrix_id == 0u) {
                        /* Custom 4x4[0]: diag[0]=18 (+10), diag[1]=22 (+4), diag[2]=25 (+3), rest 25 */
                        bw.put_bit(1u);
                        bw.put_se(10);
                        bw.put_se(4);
                        bw.put_se(3);
                        for (uint32_t k = 3u; k < 16u; k++) bw.put_se(0);
                    } else if (size_id == 2u && matrix_id == 0u) {
                        /* Custom 16x16[0] with DC=21 (dc_minus8=+13) and flat 21 */
                        bw.put_bit(1u);
                        bw.put_se(13);
                        for (uint32_t k = 0u; k < 64u; k++) bw.put_se(0);
                    } else {
                        /* pred_mode=0, delta=0 -> ITU-T H.265 default table */
                        bw.put_bit(0u);
                        bw.put_ue(0u);
                    }
                }
            }
        }
    }

    bw.put_bit(1u); /* amp_enabled_flag */
    bw.put_bit(1u); /* sample_adaptive_offset_enabled_flag */
    bw.put_bit(enable_pcm ? 1u : 0u);
    if (enable_pcm) {
        bw.put_u(4u, bit_depth - 1u);
        bw.put_u(4u, bit_depth - 1u);
        bw.put_ue(0u); /* min pcm 8 */
        bw.put_ue(2u); /* max pcm 32 */
        bw.put_bit(1u);
    }

    /* 2 SPS short-term RPS sets:
     *   RPS[0] (direct): 1 neg (-4, used=1), 0 pos
     *   RPS[1] (inter-RPS predicted from RPS[0]): deltaRps=+2 -> (-4+2=-2 used=1, 0+2=+2 used=1) for B-frame! */
    bw.put_ue(2u);
    /* RPS[0] */
    bw.put_ue(1u); bw.put_ue(0u);
    bw.put_ue(3u); bw.put_bit(1u); /* -4, used=1 */
    /* RPS[1]: inter_ref_pic_set_prediction_flag = 1 */
    bw.put_bit(1u);
    bw.put_bit(0u); /* delta_rps_sign = 0 (+) */
    bw.put_ue(1u);  /* abs_delta_rps_minus1 = 1 -> deltaRps = +2 */
    bw.put_bit(1u); /* j=0 (-4 + 2 = -2): used_by_curr = 1 */
    bw.put_bit(1u); /* j=1 ( 0 + 2 = +2): used_by_curr = 1 */

    /* Long-term ref pics in SPS: 1 entry with poc_lsb = 0, used = 1 */
    bw.put_bit(1u);
    bw.put_ue(1u);
    bw.put_u(4u, 0u);
    bw.put_bit(1u);

    bw.put_bit(1u); /* sps_temporal_mvp_enabled_flag */
    bw.put_bit(1u); /* strong_intra_smoothing_enabled_flag */
    bw.put_bit(0u); /* vui_parameters_present_flag */
    bw.put_bit(0u); /* sps_extension_present_flag */
    bw.finish_rbsp();
    return bw.emit_hevc_nalu(NVDEC_HEVC_NAL_SPS, 1u, out, cap);
}

static size_t build_hevc_pps(uint8_t pps_id, uint8_t sps_id, int tiles, uint8_t *out, size_t cap) {
    TestBitWriter bw;
    bw.init();
    bw.put_ue(pps_id);
    bw.put_ue(sps_id);
    bw.put_bit(0u); /* dependent_slice_segments_enabled_flag */
    bw.put_bit(1u); /* output_flag_present_flag = 1 */
    bw.put_u(3u, 0u);
    bw.put_bit(1u); /* sign_data_hiding_enabled_flag */
    bw.put_bit(1u); /* cabac_init_present_flag */
    bw.put_ue(1u);  /* l0_default_minus1 = 1 */
    bw.put_ue(0u);  /* l1_default_minus1 = 0 */
    bw.put_se(-2);  /* init_qp_minus26 = -2 -> init_qp = 24 */
    bw.put_bit(0u);
    bw.put_bit(1u); /* transform_skip_enabled_flag */
    bw.put_bit(1u); /* cu_qp_delta_enabled_flag */
    bw.put_ue(1u);  /* diff_cu_qp_delta_depth */
    bw.put_se(-1);  /* cb_qp_offset */
    bw.put_se(2);   /* cr_qp_offset */
    bw.put_bit(0u);
    bw.put_bit(0u);
    bw.put_bit(0u);
    bw.put_bit(0u);
    bw.put_bit(tiles ? 1u : 0u);
    bw.put_bit(0u);
    if (tiles) {
        /* 192x128 @ CTB 64 = 3x2 CTBs; non-uniform 2x2 tiles: cols [1, 2], rows [1, 1] */
        bw.put_ue(1u); /* num_tile_columns_minus1 = 1 (2 cols) */
        bw.put_ue(1u); /* num_tile_rows_minus1 = 1 (2 rows) */
        bw.put_bit(0u); /* uniform_spacing_flag = 0 */
        bw.put_ue(0u);  /* col 0 width_minus1 = 0 -> 1 CTB, col 1 = 3 - 1 = 2 CTBs */
        bw.put_ue(0u);  /* row 0 height_minus1 = 0 -> 1 CTB, row 1 = 2 - 1 = 1 CTB */
        bw.put_bit(1u); /* loop_filter_across_tiles_enabled_flag */
    }
    bw.put_bit(1u); /* pps_loop_filter_across_slices_enabled_flag */
    bw.put_bit(1u); /* deblocking_filter_control_present_flag */
    bw.put_bit(0u);
    bw.put_bit(0u);
    bw.put_se(-2);  /* beta_offset_div2 = -2 -> pps_beta_offset = -4 */
    bw.put_se(3);   /* tc_offset_div2 = +3 -> pps_tc_offset = +6 */
    bw.put_bit(0u); /* pps_scaling_list_data_present_flag */
    bw.put_bit(1u); /* lists_modification_present_flag */
    bw.put_ue(0u);  /* log2_parallel_merge_level_minus2 */
    bw.put_bit(0u);
    bw.put_bit(0u);
    bw.finish_rbsp();
    return bw.emit_hevc_nalu(NVDEC_HEVC_NAL_PPS, 1u, out, cap);
}

struct HevcSliceSpec {
    uint8_t  nal_type;
    uint8_t  pps_id;
    uint8_t  slice_type; /* 0=B, 1=P, 2=I */
    uint32_t poc_lsb;
    int      use_sps_rps;
    uint32_t sps_rps_idx;
    int32_t  inline_neg_delta; /* e.g. -2 */
    int32_t  inline_pos_delta; /* e.g. +2, or 0 for none */
    int      use_lt_sps0;
};

static size_t build_hevc_slice_nalu(const HevcSliceSpec &sp, uint8_t *out, size_t cap) {
    TestBitWriter bw;
    bw.init();
    const bool is_irap = (sp.nal_type >= 16u && sp.nal_type <= 23u);
    const bool is_idr = (sp.nal_type == 19u || sp.nal_type == 20u);
    bw.put_bit(1u); /* first_slice_segment_in_pic_flag */
    if (is_irap) bw.put_bit(0u); /* no_output_of_prior_pics_flag */
    bw.put_ue(sp.pps_id);
    bw.put_ue(sp.slice_type);
    bw.put_bit(1u); /* pic_output_flag (output_flag_present_flag=1) */

    uint32_t num_pic_total_curr = 0u;
    if (!is_idr) {
        bw.put_u(4u, sp.poc_lsb & 0xfu);
        bw.put_bit(sp.use_sps_rps ? 1u : 0u);
        if (!sp.use_sps_rps) {
            bw.put_bit(0u); /* inter_ref_pic_set_prediction_flag = 0 */
            uint32_t nneg = (sp.inline_neg_delta < 0) ? 1u : 0u;
            uint32_t npos = (sp.inline_pos_delta > 0) ? 1u : 0u;
            bw.put_ue(nneg);
            bw.put_ue(npos);
            if (nneg) {
                bw.put_ue((uint32_t)(-sp.inline_neg_delta - 1));
                bw.put_bit(1u);
                num_pic_total_curr++;
            }
            if (npos) {
                bw.put_ue((uint32_t)(sp.inline_pos_delta - 1));
                bw.put_bit(1u);
                num_pic_total_curr++;
            }
        } else {
            bw.put_u(1u, sp.sps_rps_idx & 1u); /* ceil_log2(2) = 1 bit */
            num_pic_total_curr += (sp.sps_rps_idx == 0u) ? 1u : 2u;
        }
        /* long_term_ref_pics_present_flag = 1 */
        if (sp.use_lt_sps0) {
            bw.put_ue(1u); /* num_long_term_sps = 1 */
            bw.put_ue(0u); /* num_long_term_pics = 0 */
            /* num_long_term_ref_pics_sps == 1 -> 0 bits for lt_idx_sps */
            bw.put_bit(0u); /* delta_poc_msb_present_flag = 0 */
            num_pic_total_curr++;
        } else {
            bw.put_ue(0u);
            bw.put_ue(0u);
        }
        bw.put_bit(1u); /* slice_temporal_mvp_enabled_flag */
    }
    /* SAO flags (luma + chroma) */
    bw.put_bit(1u);
    bw.put_bit(1u);
    if (sp.slice_type == NVDEC_HEVC_SLICE_P || sp.slice_type == NVDEC_HEVC_SLICE_B) {
        bw.put_bit(1u); /* num_ref_idx_active_override_flag = 1 */
        bw.put_ue(0u);  /* l0_active_minus1 = 0 */
        if (sp.slice_type == NVDEC_HEVC_SLICE_B) {
            bw.put_ue(0u); /* l1_active_minus1 = 0 */
        }
        if (num_pic_total_curr > 1u) {
            bw.put_bit(0u);
            if (sp.slice_type == NVDEC_HEVC_SLICE_B) bw.put_bit(0u);
        }
    }
    bw.put_u(8u, 0xaa);
    bw.finish_rbsp();
    return bw.emit_hevc_nalu(sp.nal_type, 1u, out, cap);
}

static size_t build_hvcc_record(const uint8_t *vps, size_t vps_len,
                                const uint8_t *sps, size_t sps_len,
                                const uint8_t *pps, size_t pps_len,
                                uint8_t bit_depth, uint32_t len_bytes,
                                uint8_t *out) {
    memset(out, 0, 23u);
    out[0] = 1u;
    out[1] = (bit_depth == 10u) ? 2u : 1u;
    out[12] = 120u;
    out[16] = 0xfdu; /* chromaFormat = 1 */
    out[17] = (uint8_t)(0xf8u | ((bit_depth - 8u) & 0x7u));
    out[18] = (uint8_t)(0xf8u | ((bit_depth - 8u) & 0x7u));
    out[21] = (uint8_t)(0xfcu | ((len_bytes - 1u) & 0x3u));
    out[22] = 3u; /* 3 arrays: VPS, SPS, PPS */
    size_t p = 23u;
    const struct { uint8_t type; const uint8_t *d; size_t l; } arr[3] = {
        { NVDEC_HEVC_NAL_VPS, vps, vps_len },
        { NVDEC_HEVC_NAL_SPS, sps, sps_len },
        { NVDEC_HEVC_NAL_PPS, pps, pps_len },
    };
    for (int i = 0; i < 3; i++) {
        out[p++] = (uint8_t)(0x80u | arr[i].type);
        out[p++] = 0u; out[p++] = 1u;
        out[p++] = (uint8_t)(arr[i].l >> 8);
        out[p++] = (uint8_t)(arr[i].l & 0xffu);
        memcpy(out + p, arr[i].d, arr[i].l);
        p += arr[i].l;
    }
    return p;
}

static void test_hevc_8bit_10bit_and_hw_layout() {
    /* Verify HwNvdecHevcPic raw wire size matches open-gpu-doc nvdec_hevc_pic_s (276 B -> 512 B aligned) */
    assert(nvdec_hevc_raw_pic_struct_size() == 276u);

    for (uint32_t bd_idx = 0u; bd_idx < 2u; bd_idx++) {
        const uint8_t bit_depth = (bd_idx == 0u) ? 8u : 10u;
        uint8_t vps[128], sps[512], pps[256], hvcc[1024];
        size_t vps_l = build_hevc_vps(2u, (bit_depth == 10u) ? 2u : 1u, vps, sizeof(vps));
        size_t sps_l = build_hevc_sps(4u, 2u, bit_depth, 1, 1, 1, sps, sizeof(sps));
        size_t pps_l = build_hevc_pps(9u, 4u, 1, pps, sizeof(pps));
        size_t hvcc_l = build_hvcc_record(vps, vps_l, sps, sps_l, pps, pps_l, bit_depth, 4u, hvcc);

        struct Tegra234DecodeConfig cfg = { ORIN_VIDEO_CODEC_HEVC, 0u, 0u, T234_BACKEND_MOCK, 1u };
        Tegra234DecoderCtx *dec = tegra234_decoder_create(&cfg);
        assert(dec != nullptr);
        assert(tegra234_decoder_set_extradata(dec, hvcc, hvcc_l) == 0);

        /* Also inspect core directly for exact RPS, L0/L1, POC diffs, scaling & tile blobs, and binary layout */
        struct NvdecHevcCore core;
        nvdec_hevc_core_init(&core);
        assert(nvdec_hevc_core_parse_hvcc(&core, hvcc, hvcc_l) == 0);
        assert(core.nal_length_size == 4u);
        assert(core.vps[2].valid && core.sps[4].valid && core.pps[9].valid);
        assert(core.sps[4].bit_depth_luma_minus8 == bit_depth - 8u);
        assert(core.sps[4].pcm_enabled_flag == 1u && core.sps[4].amp_enabled_flag == 1u);
        assert(core.sps[4].sample_adaptive_offset_enabled_flag == 1u);
        assert(core.sps[4].strong_intra_smoothing_enabled_flag == 1u);
        assert(core.sps[4].sps_temporal_mvp_enabled_flag == 1u);

        /*
         * HEVC GOP in decode order:
         *   0: IDR (POC 0)
         *   1: P   (POC 4, SPS RPS[0]: StCurrBefore={0})
         *   2: B   (POC 2, SPS RPS[1] inter-predicted: StCurrBefore={0}, StCurrAfter={4})
         *   3: P   (POC 14, inline ST RPS neg=-10 -> ref POC 4 + LT SPS[0] -> ref POC 0)
         *   4: P   (POC 18, poc_lsb=2 -> 32-bit POC wrap +16, inline ST RPS neg=-4 -> ref POC 14)
         */
        const HevcSliceSpec gop[] = {
            { NVDEC_HEVC_NAL_IDR_W_RADL, 9u, NVDEC_HEVC_SLICE_I,  0u, 1, 0u,  0, 0, 0 },
            { NVDEC_HEVC_NAL_TRAIL_R,    9u, NVDEC_HEVC_SLICE_P,  4u, 1, 0u,  0, 0, 0 },
            { NVDEC_HEVC_NAL_TRAIL_R,    9u, NVDEC_HEVC_SLICE_B,  2u, 1, 1u,  0, 0, 0 },
            { NVDEC_HEVC_NAL_TRAIL_R,    9u, NVDEC_HEVC_SLICE_P,  8u, 0, 0u, -4, 0, 1 },
            { NVDEC_HEVC_NAL_TRAIL_R,    9u, NVDEC_HEVC_SLICE_P, 14u, 0, 0u, -6, 0, 0 },
            { NVDEC_HEVC_NAL_TRAIL_R,    9u, NVDEC_HEVC_SLICE_P,  2u, 0, 0u, -4, 0, 0 },
        };

        uint8_t bs_out[4096], hw_pic[1024];
        uint32_t so_out[65];
        int32_t disp_pocs[16];
        uint32_t n_disp = 0u;
        uint32_t slot_poc0 = 0xffu, slot_poc4 = 0xffu;

        for (size_t i = 0u; i < sizeof(gop) / sizeof(gop[0]); i++) {
            uint8_t raw[512], pkt[600];
            size_t nl = build_hevc_slice_nalu(gop[i], raw, sizeof(raw));
            uint32_t lmode = (i % 2u == 0u) ? 4u : 0u; /* Alternate 4-byte hvcC and Annex-B */
            size_t pkl = (lmode == 4u)
                ? wrap_nalu_length(raw, nl, pkt, 0u, 4u)
                : wrap_nalu_annexb(raw, nl, pkt, 0u, 1);

            struct Tegra234DecodedFrame api_frame = {};
            assert(tegra234_decoder_submit_packet(dec, pkt, pkl, lmode, 0x2000u + (uint32_t)i, &api_frame) == 0);
            assert(api_frame.bit_depth == bit_depth);
            assert(api_frame.width == 192u && api_frame.height == 128u);
            assert(api_frame.y_pitch == ((bit_depth == 10u) ? 512u : 256u));
            assert(api_frame.pic_setup_bytes == 512u);
            assert(api_frame.gather_words > 48u);

            struct NvdecHevcDecodeOutput hout;
            assert(nvdec_hevc_core_decode_au(&core, pkt, pkl, lmode,
                                             bs_out, sizeof(bs_out), so_out, 65u, &hout) == 0);
            assert(nvdec_hevc_pack_picparams(&hout.pic_params, hw_pic, sizeof(hw_pic)) == 512u);

            /* Verify serialized HwNvdecHevcPic binary fields at exact open-gpu-doc offsets */
            uint32_t stride0 = 0u;
            uint16_t hw_w = 0u, hw_h = 0u, hw_lt = 0u, hw_skip = 0u;
            memcpy(&stride0, hw_pic + 68u, 4u);
            memcpy(&hw_w, hw_pic + 88u, 2u);
            memcpy(&hw_h, hw_pic + 90u, 2u);
            memcpy(&hw_lt, hw_pic + 114u, 2u);
            memcpy(&hw_skip, hw_pic + 184u, 2u);
            /* NVDEC HEVC framestride is in samples (bytes / 2 for 10-bit 2bpp output) */
            assert(stride0 == 256u);
            assert(hw_w == 192u && hw_h == 128u);
            assert((int8_t)hw_pic[104] == -1 && (int8_t)hw_pic[105] == 2);
            assert((int8_t)hw_pic[106] == -4 && (int8_t)hw_pic[107] == 6);
            assert(hw_skip == hout.slice.sw_hdr_skip_length);

            if (i == 0u) {
                slot_poc0 = hout.curr_pic_idx;
                assert(hout.curr_poc == 0 && hout.slice.sw_hdr_skip_length == 1u);
                /* Verify GIP 1024-byte scaling list blob:
                 *   [0] = dc_16x16[0] = 21; [6] = dc_32x32[0] = 16;
                 *   4x4[0] at [16..31] stored column-by-column:
                 *   diag[0]=18 -> (0,0) -> col 0 row 0 -> [16]=18
                 *   diag[1]=22 -> (1,0) raster 4 -> col 0 row 1 -> [17]=22
                 *   diag[2]=25 -> (0,1) raster 1 -> col 1 row 0 -> [20]=25 */
                assert(hout.scaling_list_blob[0] == 21u);
                assert(hout.scaling_list_blob[6] == 16u);
                assert(hout.scaling_list_blob[16] == 18u);
                assert(hout.scaling_list_blob[17] == 22u);
                assert(hout.scaling_list_blob[20] == 25u);
                /* Verify GIP tile sizes blob for 2x2 tiles on 3x2 CTBs: (1,1), (2,1), (1,1), (2,1) */
                const uint16_t *ts = reinterpret_cast<const uint16_t *>(hout.tile_sizes_blob);
                assert(ts[0] == 1u && ts[1] == 1u && ts[2] == 2u && ts[3] == 1u);
                assert(ts[4] == 1u && ts[5] == 1u && ts[6] == 2u && ts[7] == 1u);
            } else if (i == 1u) {
                slot_poc4 = hout.curr_pic_idx;
                assert(hout.curr_poc == 4);
                assert(hout.pic_params.initreflistidxl0[0] == slot_poc0);
                assert(hout.pic_params.ref_diff_pic_order_cnts[slot_poc0] == 4);
            } else if (i == 2u) {
                /* B-frame POC 2 using inter-predicted RPS[1]: L0=[POC 0, POC 4], L1=[POC 4, POC 0] */
                assert(hout.curr_poc == 2);
                assert(hout.pic_params.initreflistidxl0[0] == slot_poc0);
                assert(hout.pic_params.initreflistidxl0[1] == slot_poc4);
                assert(hout.pic_params.initreflistidxl1[0] == slot_poc4);
                assert(hout.pic_params.initreflistidxl1[1] == slot_poc0);
                assert(hout.pic_params.ref_diff_pic_order_cnts[slot_poc0] == 2);
                assert(hout.pic_params.ref_diff_pic_order_cnts[slot_poc4] == -2);
            } else if (i == 3u) {
                /* Inline ST RPS + LT SPS[0] (slot_poc0 marked long-term -> bit (15 - slot_poc0) set!) */
                assert(hout.curr_poc == 8);
                assert(hout.slice.num_bits_short_term_ref_pics_in_slice > 0u);
                assert(hw_lt == (uint16_t)(1u << (15u - slot_poc0)));
            } else if (i == 4u) {
                assert(hout.curr_poc == 14);
            } else if (i == 5u) {
                assert(hout.curr_poc == 18); /* 32-bit POC wrap (+16 + 2) */
            }

            for (uint32_t d = 0u; d < hout.display_count; d++) {
                disp_pocs[n_disp++] = hout.display_frames[d].poc;
            }
        }

        struct NvdecHevcDisplayFrame hflush[16];
        uint32_t nhf = 0u;
        assert(nvdec_hevc_core_flush(&core, hflush, 16u, &nhf) == 0);
        for (uint32_t d = 0u; d < nhf; d++) {
            disp_pocs[n_disp++] = hflush[d].poc;
        }
        const int32_t kExpHevcPocs[6] = { 0, 2, 4, 8, 14, 18 };
        assert(n_disp == 6u);
        for (uint32_t k = 0u; k < 6u; k++) {
            assert(disp_pocs[k] == kExpHevcPocs[k]);
        }

        int32_t api_flushed[16];
        uint32_t api_nf = 0u;
        assert(tegra234_decoder_flush(dec, api_flushed, 16u, &api_nf) == 0);
        assert(api_nf > 0u);
        tegra234_decoder_destroy(dec);
    }

    /* Verify HEVC NVC7B0 gather emits APP_ID_HEVC + SCALING/TILE/FILTER/SAO methods + SEMAPHORE order */
    struct NvdecC7b0Job hjob = {};
    hjob.codec = NVC7B0_CTRL_CODEC_HEVC;
    hjob.picture_index = 3u;
    hjob.stream_id = TEGRA234_SID_NVDEC;
    hjob.syncpt_id = 16u;
    hjob.err_conceal = 1u;
    hjob.bufs.pic_setup_iova = 0x100000000ULL;
    hjob.bufs.bitstream_iova = 0x100010000ULL;
    hjob.bufs.slice_offsets_iova = 0x100020000ULL;
    hjob.bufs.coloc_iova = 0x100030000ULL;
    hjob.bufs.status_iova = 0x100040000ULL;
    hjob.bufs.semaphore_iova = 0x100040100ULL;
    hjob.bufs.semaphore_payload = 0x5a5a0099u;
    hjob.bufs.hevc_scaling_iova = 0x100050000ULL;
    hjob.bufs.hevc_tile_sizes_iova = 0x100051000ULL;
    hjob.bufs.hevc_filter_iova = 0x100060000ULL;
    hjob.bufs.hevc_sao_iova = 0x100070000ULL;
    hjob.bufs.dpb_luma_iova[3] = 0x101000000ULL;
    hjob.bufs.dpb_chroma_iova[3] = 0x101100000ULL;

    uint32_t gwords[256];
    uint32_t gn = 0u;
    assert(nvdec_c7b0_build_gather(&hjob, gwords, 256u, &gn) == 0);
    assert(gwords[3] == NVC7B0_APP_ID_HEVC);
    verify_c7b0_sem_and_exec_order(gwords, gn, hjob.bufs.semaphore_iova, hjob.bufs.semaphore_payload, 16u);
    printf("[PASS] test_hevc_8bit_10bit_and_hw_layout\n");
}

static void test_fuzz_malformed_and_truncated_bitstreams() {
    struct NvdecH264Core h264;
    struct NvdecHevcCore hevc;
    nvdec_h264_core_init(&h264);
    nvdec_hevc_core_init(&hevc);

    uint8_t bs_out[1024];
    uint32_t so_out[65];
    struct NvdecH264DecodeOutput o264;
    struct NvdecHevcDecodeOutput o265;

    /* Valid baseline seed NALUs to truncate at every byte offset 0..len-1 */
    uint8_t sps264[256], pps264[128], vps265[128], sps265[512], pps265[256];
    size_t l_sps264 = build_h264_high_sps(0u, 2u, 1u, 0u, 1, sps264, sizeof(sps264));
    size_t l_pps264 = build_h264_high_pps(0u, 0u, 1, pps264, sizeof(pps264));
    size_t l_vps265 = build_hevc_vps(0u, 2u, vps265, sizeof(vps265));
    size_t l_sps265 = build_hevc_sps(0u, 0u, 10u, 1, 1, 1, sps265, sizeof(sps265));
    size_t l_pps265 = build_hevc_pps(0u, 0u, 1, pps265, sizeof(pps265));

    for (size_t cut = 0u; cut < l_sps264; cut++) {
        uint8_t *exact = (uint8_t *)malloc(cut ? cut : 1u);
        if (cut) memcpy(exact, sps264, cut);
        (void)nvdec_h264_core_parse_sps(&h264, exact, cut);
        (void)nvdec_h264_core_parse_avcc(&h264, exact, cut);
        free(exact);
    }
    for (size_t cut = 0u; cut < l_pps264; cut++) {
        uint8_t *exact = (uint8_t *)malloc(cut ? cut : 1u);
        if (cut) memcpy(exact, pps264, cut);
        (void)nvdec_h264_core_parse_pps(&h264, exact, cut);
        free(exact);
    }
    for (size_t cut = 0u; cut < l_sps265; cut++) {
        uint8_t *exact = (uint8_t *)malloc(cut ? cut : 1u);
        if (cut) memcpy(exact, sps265, cut);
        (void)nvdec_hevc_core_parse_sps(&hevc, exact, cut);
        (void)nvdec_hevc_core_parse_hvcc(&hevc, exact, cut);
        free(exact);
    }
    for (size_t cut = 0u; cut < l_pps265; cut++) {
        uint8_t *exact = (uint8_t *)malloc(cut ? cut : 1u);
        if (cut) memcpy(exact, pps265, cut);
        (void)nvdec_hevc_core_parse_pps(&hevc, exact, cut);
        free(exact);
    }

    /* Install valid parameter sets, then fuzz slice headers, length prefixes, zeros, 0xff, and PRNG */
    assert(nvdec_h264_core_parse_sps(&h264, sps264, l_sps264) == 0);
    assert(nvdec_h264_core_parse_pps(&h264, pps264, l_pps264) == 0);
    assert(nvdec_hevc_core_parse_vps(&hevc, vps265, l_vps265) == 0);
    assert(nvdec_hevc_core_parse_sps(&hevc, sps265, l_sps265) == 0);
    assert(nvdec_hevc_core_parse_pps(&hevc, pps265, l_pps265) == 0);

    /* Overflowing 4-byte length prefix (0xffffffff and len+1) */
    const uint8_t bad_len4_a[] = { 0xffu, 0xffu, 0xffu, 0xffu, 0x65u, 0x88u };
    const uint8_t bad_len4_b[] = { 0x00u, 0x00u, 0x00u, 0x10u, 0x65u, 0x88u };
    assert(nvdec_h264_core_decode_au(&h264, bad_len4_a, sizeof(bad_len4_a), 4u,
                                     bs_out, sizeof(bs_out), so_out, 65u, &o264) < 0);
    assert(nvdec_h264_core_decode_au(&h264, bad_len4_b, sizeof(bad_len4_b), 4u,
                                     bs_out, sizeof(bs_out), so_out, 65u, &o264) < 0);
    assert(nvdec_hevc_core_decode_au(&hevc, bad_len4_a, sizeof(bad_len4_a), 4u,
                                     bs_out, sizeof(bs_out), so_out, 65u, &o265) < 0);

    /* Pathological 64-zero-bit Exp-Golomb runs (must never trigger >=32 shift UB!) */
    const uint8_t zero_golomb_264[] = { 0x00, 0x00, 0x01, 0x65, 0x00, 0x00, 0x03, 0x00, 0x00, 0x03, 0x00, 0x00, 0x03, 0x01 };
    const uint8_t zero_golomb_265[] = { 0x00, 0x00, 0x01, 0x26, 0x01, 0x00, 0x00, 0x03, 0x00, 0x00, 0x03, 0x00, 0x00, 0x03, 0x01 };
    assert(nvdec_h264_core_decode_au(&h264, zero_golomb_264, sizeof(zero_golomb_264), 0u,
                                     bs_out, sizeof(bs_out), so_out, 65u, &o264) < 0);
    assert(nvdec_hevc_core_decode_au(&hevc, zero_golomb_265, sizeof(zero_golomb_265), 0u,
                                     bs_out, sizeof(bs_out), so_out, 65u, &o265) < 0);

    /* Deterministic PRNG fuzzing with exact heap-sized buffers so ASan catches any 1-byte OOB read */
    uint32_t rng = 0x9e3779b9u;
    for (uint32_t iter = 0u; iter < 400u; iter++) {
        size_t flen = (iter % 97u) + 1u;
        uint8_t *fbuf = (uint8_t *)malloc(flen);
        for (size_t k = 0u; k < flen; k++) {
            rng ^= rng << 13;
            rng ^= rng >> 17;
            rng ^= rng << 5;
            fbuf[k] = (uint8_t)(rng & 0xffu);
        }
        if ((iter & 3u) == 0u && flen >= 5u) {
            fbuf[0] = 0x00u; fbuf[1] = 0x00u; fbuf[2] = 0x01u;
        }
        uint32_t lmode = (iter & 1u) ? 0u : ((iter % 3u == 0u) ? 1u : ((iter % 3u == 1u) ? 2u : 4u));
        (void)nvdec_h264_core_parse_avcc(&h264, fbuf, flen);
        (void)nvdec_h264_core_parse_sps(&h264, fbuf, flen);
        (void)nvdec_h264_core_parse_pps(&h264, fbuf, flen);
        (void)nvdec_h264_core_decode_au(&h264, fbuf, flen, lmode,
                                        bs_out, sizeof(bs_out), so_out, 65u, &o264);

        (void)nvdec_hevc_core_parse_hvcc(&hevc, fbuf, flen);
        (void)nvdec_hevc_core_parse_vps(&hevc, fbuf, flen);
        (void)nvdec_hevc_core_parse_sps(&hevc, fbuf, flen);
        (void)nvdec_hevc_core_parse_pps(&hevc, fbuf, flen);
        (void)nvdec_hevc_core_decode_au(&hevc, fbuf, flen, lmode,
                                        bs_out, sizeof(bs_out), so_out, 65u, &o265);
        free(fbuf);
    }
    printf("[PASS] test_fuzz_malformed_and_truncated_bitstreams\n");
}

static void mock_barrier(void *) {}

static void test_smmu500_dual_and_stage1() {
    assert(TEGRA234_SMMU0_BASE == 0x08000000ULL);
    assert(TEGRA234_SMMU0_INST1_BASE == 0x07000000ULL);
    assert(TEGRA234_SMMU_NISO1_INST0_BASE == 0x08000000ULL);
    assert(TEGRA234_SMMU_NISO1_INST1_BASE == 0x07000000ULL);
    assert(TEGRA234_SMMU_FULL_MAP_BYTES == 0x01000000u);

    auto *sm0 = new MockMmio();
    auto *sm1 = new MockMmio();
    struct TegraSmmuIo io0 = { sm0, sizeof(sm0->regs), mock_read, mock_write, mock_barrier };
    struct TegraSmmuIo io1 = { sm1, sizeof(sm1->regs), mock_read, mock_write, mock_barrier };

    sm0->regs[TEGRA_SMMU_SCR0 >> 2] = TEGRA_SMMU_SCR0_CLIENTPD;
    auto rep = tegra_smmu_inspect_stream(&io0, TEGRA234_SID_NVDEC);
    assert(rep.action == TEGRA_SMMU_GLOBAL_BYPASS);

    memset(sm0->regs, 0, sizeof(sm0->regs));
    memset(sm1->regs, 0, sizeof(sm1->regs));
    sm0->regs[TEGRA_SMMU_IDR0 >> 2] = TEGRA_SMMU_IDR0_SMS | (15u << 9) | 8u;
    sm1->regs[TEGRA_SMMU_IDR0 >> 2] = TEGRA_SMMU_IDR0_SMS | (15u << 9) | 8u;
    sm0->regs[TEGRA_SMMU_SCR0 >> 2] = TEGRA_SMMU_SCR0_USFCFG;
    sm1->regs[TEGRA_SMMU_SCR0 >> 2] = TEGRA_SMMU_SCR0_USFCFG;
    sm0->regs[(TEGRA_SMMU_SMR_BASE + 8u) >> 2] = TEGRA_SMMU_SMR_VALID | TEGRA234_SID_NVDEC;
    sm0->regs[(TEGRA_SMMU_S2CR_BASE + 8u) >> 2] = TEGRA_SMMU_S2CR_TYPE_TRANS;
    struct TegraSmmuReport rep0 = {}, rep1 = {};
    assert(tegra_smmu_configure_bypass_pair(&io0, &io1, TEGRA234_SID_NVDEC, &rep0, &rep1) == 0);
    assert(rep0.action == TEGRA_SMMU_MATCHED_BYPASS && rep0.matched_slot == 2u);
    assert(rep1.action == TEGRA_SMMU_MATCHED_BYPASS && rep1.matched_slot == 0u);
    assert(tegra_smmu_smr_matches(rep1.idr0, rep1.scr0, rep1.smr,
                                  (uint16_t)((5u << 7) | TEGRA234_SID_NVDEC)) == 1);
    assert(tegra_smmu_smr_matches(rep1.idr0, rep1.scr0, rep1.smr, TEGRA234_SID_HOST1X) == 0);

    sm0->regs[(TEGRA_SMMU_SMR_BASE + 12u) >> 2] = TEGRA_SMMU_SMR_VALID | (0x01u << 16) | TEGRA234_SID_HOST1X;
    sm0->regs[(TEGRA_SMMU_S2CR_BASE + 12u) >> 2] = TEGRA_SMMU_S2CR_TYPE_TRANS;
    assert(tegra_smmu_configure_bypass(&io0, TEGRA234_SID_HOST1X, &rep0) == -3);

    sm1->regs[TEGRA_SMMU_GFSR >> 2] = 1u;
    assert(tegra_smmu_configure_bypass_pair(&io0, &io1, TEGRA234_SID_VIC, &rep0, &rep1) < 0);

    memset(sm0->regs, 0, sizeof(sm0->regs));
    memset(sm1->regs, 0, sizeof(sm1->regs));
    const uint32_t idr0 = TEGRA_SMMU_IDR0_S1TS | TEGRA_SMMU_IDR0_SMS | (15u << 9) | 8u;
    const uint32_t idr1 = 4u;
    const uint32_t idr2 = TEGRA_SMMU_IDR2_PTFSV8_4K;
    sm0->regs[TEGRA_SMMU_IDR0 >> 2] = idr0;
    sm0->regs[TEGRA_SMMU_IDR1 >> 2] = idr1;
    sm0->regs[TEGRA_SMMU_IDR2 >> 2] = idr2;
    sm0->regs[TEGRA_SMMU_SCR0 >> 2] = TEGRA_SMMU_SCR0_CLIENTPD;
    sm1->regs[TEGRA_SMMU_IDR0 >> 2] = idr0;
    sm1->regs[TEGRA_SMMU_IDR1 >> 2] = idr1;
    sm1->regs[TEGRA_SMMU_IDR2 >> 2] = idr2;
    sm1->regs[TEGRA_SMMU_SCR0 >> 2] = TEGRA_SMMU_SCR0_CLIENTPD;
    sm0->regs[(0x2000u + TEGRA_SMMU_CB_SCTLR) >> 2] = TEGRA_SMMU_CB_SCTLR_M;

    struct TegraSmmuStage1Config s1 = {};
    assert(tegra_smmu_stage1_enable_pair(&io0, &io1, TEGRA234_SID_NVDEC,
                                         0x0129u, 0x80004000ULL, &s1) == 0);
    assert(s1.active == 1 && s1.cb == 1u && s1.cb_off == 0x3000u);
    assert((sm0->regs[TEGRA_SMMU_SCR0 >> 2] & (TEGRA_SMMU_SCR0_CLIENTPD | TEGRA_SMMU_SCR0_USFCFG)) == 0u);
    assert((sm1->regs[TEGRA_SMMU_SCR0 >> 2] & (TEGRA_SMMU_SCR0_CLIENTPD | TEGRA_SMMU_SCR0_USFCFG)) == 0u);
    assert(sm0->regs[(0x1000u + TEGRA_SMMU_GR1_CBA2R_OFF + 4u) >> 2] == TEGRA_SMMU_CBA2R_VA64);
    assert(sm1->regs[(0x1000u + TEGRA_SMMU_GR1_CBA2R_OFF + 4u) >> 2] == TEGRA_SMMU_CBA2R_VA64);
    assert(sm0->regs[(0x3000u + TEGRA_SMMU_CB_TTBR0_LO) >> 2] == 0x80004000u);
    assert(sm1->regs[(0x3000u + TEGRA_SMMU_CB_TTBR0_HI) >> 2] == 0x01290000u);
    assert(tegra_smmu_inspect_stream(&io0, TEGRA234_SID_NVDEC).action == TEGRA_SMMU_NEEDS_TRANSLATION);
    assert(tegra_smmu_inspect_stream(&io1, TEGRA234_SID_NVDEC).action == TEGRA_SMMU_NEEDS_TRANSLATION);
    assert(tegra_smmu_inspect_stream(&io0, TEGRA234_SID_HOST1X).action == TEGRA_SMMU_UNMATCHED_BYPASS);
    assert(tegra_smmu_inspect_stream(&io1, TEGRA234_SID_HOST1X).action == TEGRA_SMMU_UNMATCHED_BYPASS);

    uint64_t l3[512] = {};
    assert(tegra_smmu_l3_map_4k(l3, 4u, 8u, 0x104000000ULL) == 0);
    assert((l3[4] & TEGRA_SMMU_PTE_ADDR_MASK) == 0x104000000ULL);
    assert((l3[11] & TEGRA_SMMU_PTE_ADDR_MASK) == 0x104007000ULL);
    assert((l3[4] & 3ULL) == 3ULL);
    assert(tegra_smmu_l3_map_4k(l3, 0u, 1u, 0x104000800ULL) < 0);
    assert(tegra_smmu_l3_map_4k(l3, 0u, 1u, (1ULL << 40)) < 0);
    tegra_smmu_l3_unmap_4k(l3, 4u, 8u);
    assert(l3[4] == 0ULL && l3[11] == 0ULL);
    assert(tegra_smmu_stage1_tlb_sync_pair(&io0, &io1, &s1) == 0);

    tegra_smmu_stage1_disable_pair(&io0, &io1, &s1);
    assert(s1.active == 0);
    assert((sm0->regs[TEGRA_SMMU_SCR0 >> 2] & TEGRA_SMMU_SCR0_CLIENTPD) != 0u);
    assert((sm1->regs[TEGRA_SMMU_SCR0 >> 2] & TEGRA_SMMU_SCR0_CLIENTPD) != 0u);
    assert(sm0->regs[(0x3000u + TEGRA_SMMU_CB_SCTLR) >> 2] == 0u);
    assert(sm1->regs[(0x3000u + TEGRA_SMMU_CB_SCTLR) >> 2] == 0u);

    delete sm1;
    delete sm0;
    printf("[PASS] test_smmu500_dual_and_stage1\n");
}

/* ---- OrinVtWire & OrinVtHost Full-Stack ASan+UBSan Unit Tests ---- */
namespace orin_video {
struct KernelDmaBuffer {
    uint64_t iova        = 0ULL;
    uint64_t phys        = 0ULL;
    uint64_t physSeg0Len = 0ULL;
    uint64_t size        = 0ULL;
    uint64_t allocSize   = 0ULL;
    uint64_t mappedBytes = 0ULL;
    void    *virt        = nullptr;
};
} // namespace orin_video

struct OrinVtHostTestSurface {
    uint32_t id;
    uint32_t format;
    uint32_t planes;
    uint8_t *base;
    uint64_t size;
    struct {
        uint64_t width;
        uint64_t height;
        uint64_t offset;
        uint64_t bytesPerRow;
    } plane[2];
};

struct OrinVtHostTestBackend {
    void *ctx;
    bool (*is_ready)(void *ctx);
    void (*get_caps)(void *ctx, struct OrinVideoCaps *out_caps);
    bool (*alloc_dma)(void *ctx, uint64_t size, uint32_t flags, orin_video::KernelDmaBuffer *out_buf);
    void (*free_dma)(void *ctx, orin_video::KernelDmaBuffer *buf);
    int  (*execute_frame)(void *ctx,
                          const orin_video::KernelDmaBuffer *cmd_buf,
                          uint32_t num_words,
                          void *status_virt,
                          size_t status_bytes,
                          uint32_t timeout_ms);
    bool (*lookup_surface)(void *ctx, uint32_t surface_id, OrinVtHostTestSurface *out_surf);
    void (*release_surface)(void *ctx, uint32_t surface_id);
    bool (*boot_arg)(void *ctx, const char *name, void *out_val, size_t max_len);
};

extern "C" {
void  orin_vt_host_test_set_backend(const OrinVtHostTestBackend *backend);
bool  orin_vt_host_available(void);
void *orin_vt_host_client_open(void *transport,
                               bool (*send)(void *, const uint8_t *, uint32_t),
                               void *task,
                               int pid);
void  orin_vt_host_client_close(void *host);
int   orin_vt_host_message(void *host,
                           const uint8_t *m,
                           uint32_t n,
                           const uint32_t *surfaces,
                           unsigned surfaceCount);
}

static size_t build_qt_image_desc(uint32_t codec_fourcc,
                                  uint16_t width,
                                  uint16_t height,
                                  uint32_t ext_fourcc,
                                  const uint8_t *ext_payload,
                                  size_t ext_len,
                                  uint8_t *out,
                                  size_t cap) {
    const size_t total = 86u + 8u + ext_len;
    assert(total <= cap);
    memset(out, 0, total);
    orin_vtwire::put32(out + 0, (uint32_t)total);
    orin_vtwire::put32(out + 4, codec_fourcc);
    out[32] = (uint8_t)(width >> 8);
    out[33] = (uint8_t)(width & 0xffu);
    out[34] = (uint8_t)(height >> 8);
    out[35] = (uint8_t)(height & 0xffu);
    orin_vtwire::put32(out + 86, (uint32_t)(8u + ext_len));
    orin_vtwire::put32(out + 90, ext_fourcc);
    if (ext_len > 0u) {
        memcpy(out + 94, ext_payload, ext_len);
    }
    return total;
}

static size_t build_sbuf_atom(const uint8_t *au, size_t au_len, int64_t pts_90k, uint8_t *out, size_t cap) {
    orin_vtwire::AtomOut a(out, (uint32_t)cap);
    uint32_t top = a.begin(orin_vtwire::cc("sbuf"));
    if (pts_90k >= 0) {
        uint8_t stia[72] = {};
        int64_t val = pts_90k;
        int32_t scale = 90000;
        uint32_t flags = 1u; /* kCMTimeFlags_Valid */
        memcpy(stia + 24, &val, 8u);
        memcpy(stia + 32, &scale, 4u);
        memcpy(stia + 36, &flags, 4u);
        a.leaf(orin_vtwire::cc("stia"), stia, sizeof(stia));
    }
    a.leaf(orin_vtwire::cc("sdat"), au, (uint32_t)au_len);
    a.end(top);
    assert(a.ok());
    return a.size();
}

static void test_orin_vt_wire_protocol() {
    using namespace orin_vtwire;

    assert(cc("vtpv") == 0x76747076u);
    assert(cc("decs") == MsgDecs);
    assert(cc("dsta") == MsgDsta);
    assert(cc("Dpba") == MsgDpba);
    assert(cc("dfrm") == MsgDfrm);
    assert(cc("Demt") == MsgDemt);
    assert(cc("dfin") == MsgDfin);
    assert(cc("dinv") == MsgDinv);
    assert(cc("-dec") == MsgDelDec);
    assert(PixFmt420v == 875704438u);
    assert(PixFmt420f == 875704422u);

    /* 1. Build & parse complex vtpv message with s32, u32, s64, uuid, uuids, fds, sbf, and nested bplist00 */
    const uint8_t sessUuid[16] = {
        0x10, 0x20, 0x30, 0x40, 0x50, 0x60, 0x70, 0x80,
        0x91, 0xa2, 0xb3, 0xc4, 0xd5, 0xe6, 0xf7, 0x08
    };
    const uint8_t pbUuids[32] = {
        1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,
        17,18,19,20,21,22,23,24,25,26,27,28,29,30,31,32
    };

    char longStr[300];
    for (size_t i = 0u; i < 299u; ++i) longStr[i] = char('A' + (i % 26u));
    longStr[299] = '\0';

    Plist pl;
    int t0 = pl.string("hvc1");
    int t1 = pl.string("hev1");
    int types[2] = { t0, t1 };
    int k0 = pl.string("VTCodecType");
    int k1 = pl.string("VTRating");
    int k2 = pl.string("UsingHardwareAcceleratedVideoDecoder");
    int k3 = pl.string("LongDescription");
    int k4 = pl.string("Blob");
    const uint8_t rawBlob[5] = { 0xde, 0xad, 0xbe, 0xef, 0x42 };
    int keys[5] = { k0, k1, k2, k3, k4 };
    int vals[5] = {
        pl.array(types, 2u),
        pl.integer(400),
        pl.boolean(true),
        pl.string(longStr),
        pl.data(rawBlob, sizeof(rawBlob)),
    };
    int rootDict = pl.dict(keys, vals, 5u);
    assert(pl.ok() && rootDict >= 0);

    uint8_t fdsBuf[128];
    const uint8_t fakeAvcc[11] = { 1, 100, 0, 40, 0xff, 0xe0, 0, 1, 0, 1, 0x68 };
    size_t fdsLen = build_qt_image_desc(CodecAvc1, 1920u, 1080u, cc("avcC"), fakeAvcc, sizeof(fakeAvcc), fdsBuf, sizeof(fdsBuf));

    uint8_t sbufBuf[256];
    const uint8_t fakeAu[8] = { 0, 0, 0, 4, 0x65, 0x88, 0x84, 0x20 };
    size_t sbufLen = build_sbuf_atom(fakeAu, sizeof(fakeAu), 45000, sbufBuf, sizeof(sbufBuf));

    uint8_t msg[2048];
    Writer w(msg, sizeof(msg));
    w.header(MsgDfrm, FlagRequest, sessUuid, 0x1122334455667788ULL);
    w.s32(cc(",err"), -12909);
    w.u32(cc(",ver"), ProtocolVersion);
    w.s64(cc(",frm"), 0x123456789abcdef0LL);
    w.uuid(cc(",uui"), pbUuids);
    w.uuids(cc(",uu+"), pbUuids, 2u);
    w.fds(cc(",fds"), fdsBuf, (uint32_t)fdsLen);
    w.sbf(cc(",sbf"), sbufBuf, (uint32_t)sbufLen);
    w.plist(cc(",pls"), pl, rootDict);
    assert(w.ok());

    Header h;
    assert(header(msg, w.size(), h));
    assert(h.type == MsgDfrm);
    assert(h.flags == FlagRequest);
    assert(memcmp(h.uuid, sessUuid, 16u) == 0);
    assert(h.request == 0x1122334455667788ULL);

    int32_t errVal = 0;
    uint32_t verVal = 0u;
    int64_t frmVal = 0;
    uint8_t gotUuid[16] = {};
    assert(paramS32(msg, w.size(), cc(",err"), errVal) && errVal == -12909);
    assert(paramU32(msg, w.size(), cc(",ver"), verVal) && verVal == ProtocolVersion);
    assert(paramS64(msg, w.size(), cc(",frm"), frmVal) && frmVal == 0x123456789abcdef0LL);
    assert(paramUuid(msg, w.size(), cc(",uui"), gotUuid) && memcmp(gotUuid, pbUuids, 16u) == 0);

    Param uuPlusP, fdsP, sbfP, plsP;
    assert(param(msg, w.size(), cc(",uu+"), uuPlusP) && uuPlusP.type == cc("=uu+") && uuPlusP.size == 32u);
    assert(memcmp(uuPlusP.value, pbUuids, 32u) == 0);

    assert(param(msg, w.size(), cc(",fds"), fdsP) && fdsP.type == cc("=fds"));
    ImageDescription idesc;
    assert(imageDescription(fdsP.value, fdsP.size, idesc));
    assert(idesc.codec == CodecAvc1 && idesc.width == 1920u && idesc.height == 1080u);
    Atom avccAtom;
    assert(find(idesc.extensions, idesc.extensionsSize, cc("avcC"), avccAtom));
    assert(avccAtom.size == sizeof(fakeAvcc) && memcmp(avccAtom.body, fakeAvcc, sizeof(fakeAvcc)) == 0);

    assert(param(msg, w.size(), cc(",sbf"), sbfP) && sbfP.type == cc("=sbf"));
    Atom parsedSbuf, parsedSdat;
    assert(find(sbfP.value, sbfP.size, cc("sbuf"), parsedSbuf));
    assert(presentationUs(parsedSbuf) == 500000LL); /* 45000 / 90000 = 0.5 s = 500,000 us */
    assert(find(parsedSbuf.body, parsedSbuf.size, cc("sdat"), parsedSdat));
    assert(parsedSdat.size == sizeof(fakeAu) && memcmp(parsedSdat.body, fakeAu, sizeof(fakeAu)) == 0);

    assert(param(msg, w.size(), cc(",pls"), plsP) && plsP.type == cc("=pls"));
    bool hwFlag = false;
    assert(plistDictBool(plsP.value, plsP.size, "UsingHardwareAcceleratedVideoDecoder", hwFlag) && hwFlag);

    PlistMeta pm;
    uint64_t topOff = 0ULL, arrOff = 0ULL, ratingOff = 0ULL, longOff = 0ULL;
    assert(plistMeta(plsP.value, plsP.size, pm));
    assert(plistObjOffset(plsP.value, plsP.size, pm, pm.top, topOff));
    assert(plistDictFind(plsP.value, plsP.size, pm, topOff, "VTRating", ratingOff));
    int64_t rating = 0;
    assert(plistNodeInt(plsP.value, plsP.size, pm, ratingOff, rating) && rating == 400);
    assert(plistDictFind(plsP.value, plsP.size, pm, topOff, "LongDescription", longOff));
    char decodedLong[320] = {};
    assert(plistNodeString(plsP.value, plsP.size, pm, longOff, decodedLong, sizeof(decodedLong)));
    assert(strcmp(decodedLong, longStr) == 0);
    assert(plistDictFind(plsP.value, plsP.size, pm, topOff, "VTCodecType", arrOff));
    uint64_t arrCnt = 0ULL, it0 = 0ULL, it1 = 0ULL;
    assert(plistArrayCount(plsP.value, plsP.size, pm, arrOff, arrCnt) && arrCnt == 2ULL);
    assert(plistArrayItem(plsP.value, plsP.size, pm, arrOff, 0ULL, it0));
    assert(plistArrayItem(plsP.value, plsP.size, pm, arrOff, 1ULL, it1));
    char c0[8] = {}, c1[8] = {};
    assert(plistNodeString(plsP.value, plsP.size, pm, it0, c0, sizeof(c0)) && strcmp(c0, "hvc1") == 0);
    assert(plistNodeString(plsP.value, plsP.size, pm, it1, c1, sizeof(c1)) && strcmp(c1, "hev1") == 0);

    /* 2. Test integer-only IEEE-754 binary64 bplist00 decoding (marker 0x23, 60.0 = 0x404e000000000000) */
    uint8_t floatPlist[8 + 9 + 1 + 32] = {};
    memcpy(floatPlist, "bplist00", 8u);
    floatPlist[8] = 0x23u;
    put64(floatPlist + 9, 0x404e000000000000ULL); /* +60.0 */
    floatPlist[17] = 8u; /* offset table: object 0 at offset 8 */
    floatPlist[18 + 6] = 1u;
    floatPlist[18 + 7] = 1u;
    put64(floatPlist + 18 + 8, 1ULL);
    put64(floatPlist + 18 + 16, 0ULL);
    put64(floatPlist + 18 + 24, 17ULL);
    int64_t fpsVal = 0;
    assert(plistInt(floatPlist, sizeof(floatPlist), fpsVal) && fpsVal == 60);

    /* 3. Truncated / malformed fuzzing on exact heap allocations for ASan bounds verification */
    for (uint32_t cut = 0u; cut < w.size(); ++cut) {
        uint8_t *trunc = (uint8_t *)malloc(cut ? cut : 1u);
        if (cut) memcpy(trunc, msg, cut);
        Header th;
        if (header(trunc, cut, th)) {
            Param tp;
            (void)param(trunc, cut, cc(",pls"), tp);
            (void)paramS64(trunc, cut, cc(",frm"), frmVal);
        }
        free(trunc);
    }
    for (uint32_t cut = 0u; cut < plsP.size; ++cut) {
        uint8_t *trunc = (uint8_t *)malloc(cut ? cut : 1u);
        if (cut) memcpy(trunc, plsP.value, cut);
        char sOut[32];
        bool bOut = false;
        int64_t iOut = 0;
        (void)plistString(trunc, cut, sOut, sizeof(sOut));
        (void)plistDictBool(trunc, cut, "VTRating", bOut);
        (void)plistInt(trunc, cut, iOut);
        free(trunc);
    }

    printf("[PASS] test_orin_vt_wire_protocol\n");
}

/* ---- Simulated Tegra234 NVDEC + Guest VideoToolbox Harness for OrinVtHost ---- */
struct VtHostSimHarness {
    std::mutex              dmaMu;
    uint64_t                nextIova       = 0x80010000ULL;
    uint32_t                liveDmaCount   = 0u;
    uint32_t                totalDmaAllocs = 0u;
    uint32_t                totalDmaFrees  = 0u;
    std::map<uint64_t, orin_video::KernelDmaBuffer> dmaByIova;

    std::mutex              surfMu;
    uint32_t                liveSurfaceRefs      = 0u;
    uint32_t                totalSurfaceLookups  = 0u;
    uint32_t                totalSurfaceReleases = 0u;
    std::map<uint32_t, OrinVtHostTestSurface> surfaces;

    std::atomic<uint32_t>   vtOrderBootArg{1u};
    std::atomic<uint32_t>   hwExecCount{0u};
    std::atomic<uint32_t>   nextSurfacePoolIdx{0u};
    std::vector<uint32_t>   activePoolSurfaceIds;

    void                   *hostClient = nullptr;

    struct EmittedRecord {
        int64_t  frame;
        int32_t  err;
        uint32_t inf;
        uint32_t surfaceId;
        uint8_t  uuid[16];
    };

    std::mutex              msgMu;
    std::condition_variable msgCv;
    std::vector<std::vector<uint8_t>> hostMessages;
    std::vector<std::vector<uint8_t>> wireQueue;
    bool                    stopGuestWorker = false;
    pthread_t               guestThread     = {};

    uint32_t                lastDpbaFormat  = 0u;
    uint32_t                lastDpbaWidth   = 0u;
    uint32_t                lastDpbaHeight  = 0u;
    uint32_t                dpbaCount       = 0u;
    std::map<uint8_t, uint32_t> uuidTagToSurfaceId;
    std::vector<EmittedRecord>  emitted;

    uint32_t addSurface(uint32_t id, uint32_t format, uint32_t w, uint32_t h) {
        const uint32_t bpp = (format == orin_vtwire::PixFmtX420 || format == orin_vtwire::PixFmtXf20) ? 2u : 1u;
        const uint32_t strideY  = ((w * bpp) + 127u) & ~127u;
        const uint32_t strideUv = ((((w + 1u) / 2u) * 2u * bpp) + 127u) & ~127u;
        const uint32_t hAlign   = (h + 15u) & ~15u;
        const uint64_t p0Off    = 256ULL;
        const uint64_t p1Off    = ((p0Off + uint64_t(strideY) * hAlign) + 255ULL) & ~255ULL;
        const uint64_t totalSz  = p1Off + uint64_t(strideUv) * ((hAlign + 1u) / 2u) + 256ULL;

        auto *mem = static_cast<uint8_t *>(calloc(1u, size_t(totalSz)));
        assert(mem != nullptr);
        OrinVtHostTestSurface s = {};
        s.id     = id;
        s.format = format;
        s.planes = 2u;
        s.base   = mem;
        s.size   = totalSz;
        s.plane[0] = { w, h, p0Off, strideY };
        s.plane[1] = { (w + 1u) / 2u, (h + 1u) / 2u, p1Off, strideUv };

        std::lock_guard<std::mutex> lk(surfMu);
        surfaces[id] = s;
        return id;
    }

    void freeAllSurfaces() {
        std::lock_guard<std::mutex> lk(surfMu);
        for (auto &kv : surfaces) {
            free(kv.second.base);
        }
        surfaces.clear();
    }

    static bool cbIsReady(void *) { return true; }
    static void cbGetCaps(void *, struct OrinVideoCaps *caps) {
        memset(caps, 0, sizeof(*caps));
        caps->abi_version   = ORIN_VIDEO_ABI_VERSION;
        caps->engine_class  = ORIN_CLASS_NVC7B0_NVDEC;
        caps->host1x_class  = TEGRA234_HOST1X_CLASS_NVDEC;
        caps->codecs_mask   = ORIN_VIDEO_CODEC_H264 | ORIN_VIDEO_CODEC_HEVC;
        caps->max_width     = 8192u;
        caps->max_height    = 8192u;
        caps->max_bit_depth = 10u;
        caps->syncpt_id     = 16u;
        caps->stream_id     = TEGRA234_SID_NVDEC;
        caps->engine_ready  = 1u;
    }

    static bool cbAllocDma(void *ctx, uint64_t size, uint32_t, orin_video::KernelDmaBuffer *out) {
        auto *self = static_cast<VtHostSimHarness *>(ctx);
        std::lock_guard<std::mutex> lk(self->dmaMu);
        const uint64_t aligned = (size + 0xfffULL) & ~0xfffULL;
        void *mem = calloc(1u, size_t(aligned));
        if (!mem) return false;
        const uint64_t iova = self->nextIova;
        self->nextIova += (aligned + 0xffffULL) & ~0xffffULL;

        out->iova        = iova;
        out->phys        = iova;
        out->physSeg0Len = aligned;
        out->size        = size;
        out->allocSize   = aligned;
        out->mappedBytes = aligned;
        out->virt        = mem;
        self->dmaByIova[iova] = *out;
        self->liveDmaCount++;
        self->totalDmaAllocs++;
        return true;
    }

    static void cbFreeDma(void *ctx, orin_video::KernelDmaBuffer *buf) {
        auto *self = static_cast<VtHostSimHarness *>(ctx);
        if (!buf || !buf->virt) return;
        std::lock_guard<std::mutex> lk(self->dmaMu);
        self->dmaByIova.erase(buf->iova);
        free(buf->virt);
        assert(self->liveDmaCount > 0u);
        self->liveDmaCount--;
        self->totalDmaFrees++;
        *buf = {};
    }

    /*
     * Simulated Tegra234 NVC7B0 hardware engine:
     * Parses gather command stream, verifies method invariants, reads serialized
     * HwNvdecH264Pic / HwNvdecHevcPic from pic_setup_iova, and writes deterministic
     * Block-Linear GOB-tiled NV12 (8-bit) or P010 (10-bit) pixels into dpb_surfaces[picIdx].
     */
    static int cbExecuteFrame(void *ctx,
                              const orin_video::KernelDmaBuffer *cmdBuf,
                              uint32_t numWords,
                              void *statusVirt,
                              size_t statusBytes,
                              uint32_t) {
        auto *self = static_cast<VtHostSimHarness *>(ctx);
        const auto *words = static_cast<const uint32_t *>(cmdBuf->virt);
        uint32_t appId = 0u, picIdx = 0u, semPayload = 0u;
        uint64_t picSetupIova = 0ULL, lumaIova[17] = {}, chromaIova[17] = {};
        uint64_t semIova = 0ULL;
        bool sawExec = false, sawSemD = false;

        for (uint32_t i = 0u; i + 3u < numWords; i += 4u) {
            if (words[i] == host1x_op_nonincr(TEGRA_THI_METHOD_OFFSET, 1u) &&
                words[i + 2u] == host1x_op_nonincr(TEGRA_THI_METHOD_DATA, 1u)) {
                const uint32_t mthd = words[i + 1u] << 2;
                const uint32_t val  = words[i + 3u];
                if (mthd == NVC7B0_SET_APPLICATION_ID) appId = val;
                else if (mthd == NVC7B0_SET_PICTURE_INDEX) picIdx = val;
                else if (mthd == NVC7B0_SET_DRV_PIC_SETUP_OFFSET) picSetupIova = uint64_t(val) << 8;
                else if (mthd >= NVC7B0_SET_PICTURE_LUMA_OFFSET(0u) &&
                         mthd < NVC7B0_SET_PICTURE_LUMA_OFFSET(17u)) {
                    lumaIova[(mthd - NVC7B0_SET_PICTURE_LUMA_OFFSET(0u)) / 4u] = uint64_t(val) << 8;
                } else if (mthd >= NVC7B0_SET_PICTURE_CHROMA_OFFSET(0u) &&
                           mthd < NVC7B0_SET_PICTURE_CHROMA_OFFSET(17u)) {
                    chromaIova[(mthd - NVC7B0_SET_PICTURE_CHROMA_OFFSET(0u)) / 4u] = uint64_t(val) << 8;
                } else if (mthd == NVC7B0_SEMAPHORE_A) {
                    semIova = (semIova & 0xffffffffULL) | (uint64_t(val & 0xffu) << 32);
                } else if (mthd == NVC7B0_SEMAPHORE_B) {
                    semIova = (semIova & ~0xffffffffULL) | uint64_t(val);
                } else if (mthd == NVC7B0_SEMAPHORE_C) {
                    semPayload = val;
                } else if (mthd == NVC7B0_EXECUTE) {
                    assert(semIova != 0ULL && semPayload != 0u);
                    assert((val & NVC7B0_EXECUTE_AWAKEN_ENABLE) == 0u);
                    sawExec = true;
                } else if (mthd == NVC7B0_SEMAPHORE_D) {
                    assert(sawExec);
                    sawSemD = true;
                }
            }
        }
        assert(sawExec && sawSemD);
        assert(appId == NVC7B0_APP_ID_H264 || appId == NVC7B0_APP_ID_HEVC);
        assert(picIdx < 17u && lumaIova[picIdx] != 0ULL && chromaIova[picIdx] != 0ULL);

        std::lock_guard<std::mutex> lk(self->dmaMu);
        auto itPic = self->dmaByIova.find(picSetupIova);
        auto itSurf = self->dmaByIova.find(lumaIova[picIdx]);
        assert(itPic != self->dmaByIova.end() && itSurf != self->dmaByIova.end());

        const auto *picSetup = static_cast<const uint8_t *>(itPic->second.virt);
        auto *surfY  = static_cast<uint8_t *>(itSurf->second.virt);
        const uint64_t uvOff = chromaIova[picIdx] - lumaIova[picIdx];
        assert(uvOff < itSurf->second.size);
        auto *surfUv = surfY + uvOff;

        uint32_t w = 0u, h = 0u, pitchY = 0u, gobLog2 = 0u, bitDepth = 8u;
        uint32_t patternTag = 0u;

        if (appId == NVC7B0_APP_ID_H264) {
            int32_t wMbs = 0, hMbs = 0, poc0 = 0;
            uint32_t surfFmt = 0u;
            memcpy(&wMbs, picSetup + 100u, 4u);
            memcpy(&hMbs, picSetup + 104u, 4u);
            memcpy(&surfFmt, picSetup + 108u, 4u);
            memcpy(&pitchY, picSetup + 140u, 4u);
            memcpy(&poc0, picSetup + 184u, 4u);
            w = uint32_t(wMbs) * 16u;
            h = uint32_t(hMbs) * 16u;
            gobLog2 = (surfFmt >> 2) & 0x7u;
            patternTag = uint32_t(poc0 & 0xff);
        } else {
            uint16_t hwW = 0u, hwH = 0u;
            uint32_t bdWord = 0u;
            uint8_t tileGob = picSetup[64];
            memcpy(&pitchY, picSetup + 68u, 4u);
            memcpy(&hwW, picSetup + 88u, 2u);
            memcpy(&hwH, picSetup + 90u, 2u);
            memcpy(&bdWord, picSetup + 92u, 4u);
            w = hwW;
            h = hwH;
            gobLog2 = (tileGob >> 2) & 0x7u;
            bitDepth = (bdWord >> 4) & 0xfu;
            if (bitDepth > 8u) {
                pitchY *= 2u; /* NVDEC HEVC framestride is in samples (bytes / 2 for 10-bit) */
            }
            patternTag = self->hwExecCount.load() + 1u;
        }

        const uint32_t uvH = (h + 1u) / 2u;
        if (bitDepth <= 8u) {
            const uint32_t uvBytesW = ((w + 1u) / 2u) * 2u;
            for (uint32_t y = 0u; y < h; ++y) {
                for (uint32_t x = 0u; x < w; ++x) {
                    surfY[ref_gob_offset(x, y, pitchY, gobLog2)] =
                        uint8_t((patternTag * 29u + y * 7u + x * 3u + 0x11u) & 0xffu);
                }
            }
            for (uint32_t y = 0u; y < uvH; ++y) {
                for (uint32_t x = 0u; x < uvBytesW; ++x) {
                    surfUv[ref_gob_offset(x, y, pitchY, gobLog2)] =
                        uint8_t((patternTag * 17u + y * 11u + x * 5u + 0x43u) & 0xffu);
                }
            }
        } else {
            const uint32_t uvSamples = ((w + 1u) / 2u) * 2u;
            for (uint32_t y = 0u; y < h; ++y) {
                for (uint32_t x = 0u; x < w; ++x) {
                    uint16_t s10 = uint16_t((patternTag * 41u + y * 13u + x * 7u + 0x123u) & 0x03ffu);
                    uint16_t p010 = uint16_t(s10 << 6);
                    surfY[ref_gob_offset(x * 2u, y, pitchY, gobLog2)] = uint8_t(p010 & 0xffu);
                    surfY[ref_gob_offset(x * 2u + 1u, y, pitchY, gobLog2)] = uint8_t(p010 >> 8);
                }
            }
            for (uint32_t y = 0u; y < uvH; ++y) {
                for (uint32_t x = 0u; x < uvSamples; ++x) {
                    uint16_t s10 = uint16_t((patternTag * 31u + y * 19u + x * 9u + 0x211u) & 0x03ffu);
                    uint16_t p010 = uint16_t(s10 << 6);
                    surfUv[ref_gob_offset(x * 2u, y, pitchY, gobLog2)] = uint8_t(p010 & 0xffu);
                    surfUv[ref_gob_offset(x * 2u + 1u, y, pitchY, gobLog2)] = uint8_t(p010 >> 8);
                }
            }
        }

        if (statusVirt && statusBytes >= 260u) {
            auto *st = static_cast<uint32_t *>(statusVirt);
            st[0]  = ((w + 15u) / 16u) * ((h + 15u) / 16u);
            st[64] = semPayload;
        }
        self->hwExecCount.fetch_add(1u);
        return 0;
    }

    static bool cbLookupSurface(void *ctx, uint32_t surfaceId, OrinVtHostTestSurface *outSurf) {
        auto *self = static_cast<VtHostSimHarness *>(ctx);
        std::lock_guard<std::mutex> lk(self->surfMu);
        auto it = self->surfaces.find(surfaceId);
        if (it == self->surfaces.end()) return false;
        *outSurf = it->second;
        self->liveSurfaceRefs++;
        self->totalSurfaceLookups++;
        return true;
    }

    static void cbReleaseSurface(void *ctx, uint32_t surfaceId) {
        auto *self = static_cast<VtHostSimHarness *>(ctx);
        std::lock_guard<std::mutex> lk(self->surfMu);
        assert(self->surfaces.find(surfaceId) != self->surfaces.end());
        assert(self->liveSurfaceRefs > 0u);
        self->liveSurfaceRefs--;
        self->totalSurfaceReleases++;
    }

    static bool cbBootArg(void *ctx, const char *name, void *outVal, size_t maxLen) {
        auto *self = static_cast<VtHostSimHarness *>(ctx);
        if (strcmp(name, "vt-order") == 0 && maxLen >= 4u) {
            uint32_t v = self->vtOrderBootArg.load();
            memcpy(outVal, &v, 4u);
            return true;
        }
        return false;
    }

    static bool cbSendToGuest(void *transport, const uint8_t *bytes, uint32_t size) {
        auto *self = static_cast<VtHostSimHarness *>(transport);
        orin_vtwire::Header h;
        assert(orin_vtwire::header(bytes, size, h));
        /* Single FIFO queue matching XNU IOSharedDataQueue ordering */
        std::lock_guard<std::mutex> lk(self->msgMu);
        self->wireQueue.emplace_back(bytes, bytes + size);
        self->msgCv.notify_all();
        return true;
    }

    static void *guestDequeueLoop(void *arg) {
        auto *self = static_cast<VtHostSimHarness *>(arg);
        for (;;) {
            std::vector<uint8_t> pkt;
            {
                std::unique_lock<std::mutex> lk(self->msgMu);
                self->msgCv.wait(lk, [&]() {
                    return self->stopGuestWorker || !self->wireQueue.empty();
                });
                if (self->stopGuestWorker && self->wireQueue.empty()) {
                    return nullptr;
                }
                pkt = std::move(self->wireQueue.front());
                self->wireQueue.erase(self->wireQueue.begin());
            }

            const uint8_t *bytes = pkt.data();
            const uint32_t size  = uint32_t(pkt.size());
            orin_vtwire::Header h;
            assert(orin_vtwire::header(bytes, size, h));

            if (h.type == orin_vtwire::MsgDpba) {
                orin_vtwire::Param pba;
                assert(orin_vtwire::param(bytes, size, orin_vtwire::cc(",pba"), pba));
                orin_vtwire::PlistMeta pm;
                uint64_t topOff = 0ULL, wOff = 0ULL, hOff = 0ULL, fmtArrOff = 0ULL, fmt0Off = 0ULL;
                int64_t wVal = 0, hVal = 0, fmtVal = 0;
                assert(orin_vtwire::plistMeta(pba.value, pba.size, pm));
                assert(orin_vtwire::plistObjOffset(pba.value, pba.size, pm, pm.top, topOff));
                assert(orin_vtwire::plistDictFind(pba.value, pba.size, pm, topOff, "Width", wOff));
                assert(orin_vtwire::plistDictFind(pba.value, pba.size, pm, topOff, "Height", hOff));
                assert(orin_vtwire::plistDictFind(pba.value, pba.size, pm, topOff, "PixelFormatType", fmtArrOff));
                assert(orin_vtwire::plistArrayItem(pba.value, pba.size, pm, fmtArrOff, 0ULL, fmt0Off));
                assert(orin_vtwire::plistNodeInt(pba.value, pba.size, pm, wOff, wVal));
                assert(orin_vtwire::plistNodeInt(pba.value, pba.size, pm, hOff, hVal));
                assert(orin_vtwire::plistNodeInt(pba.value, pba.size, pm, fmt0Off, fmtVal));
                std::lock_guard<std::mutex> lk(self->msgMu);
                self->lastDpbaWidth  = uint32_t(wVal);
                self->lastDpbaHeight = uint32_t(hVal);
                self->lastDpbaFormat = uint32_t(fmtVal);
                self->dpbaCount++;
                self->msgCv.notify_all();
            } else if ((h.flags & orin_vtwire::FlagHostRequest) != 0u && h.type == orin_vtwire::MsgDbuf) {
                uint32_t idx = self->nextSurfacePoolIdx.fetch_add(1u);
                uint32_t surfId = 0u;
                uint8_t pbUuid[16] = {};
                {
                    std::lock_guard<std::mutex> lk(self->msgMu);
                    assert(!self->activePoolSurfaceIds.empty());
                    surfId = self->activePoolSurfaceIds[idx % self->activePoolSurfaceIds.size()];
                    uint8_t tag = uint8_t((idx & 0xfe) | 1u);
                    memset(pbUuid, tag, 16u);
                    self->uuidTagToSurfaceId[tag] = surfId;
                }
                uint8_t reply[160];
                orin_vtwire::Writer w(reply, sizeof(reply));
                w.header(orin_vtwire::MsgDbuf, orin_vtwire::FlagGuestReply, h.uuid, h.request);
                w.s32(orin_vtwire::cc(",err"), 0);
                w.uuid(orin_vtwire::cc(",uui"), pbUuid);
                assert(orin_vt_host_message(self->hostClient, reply, w.size(), &surfId, 1u) == 0);
            } else if ((h.flags & orin_vtwire::FlagHostRequest) != 0u && h.type == orin_vtwire::MsgDemt) {
                EmittedRecord rec = {};
                assert(orin_vtwire::paramS64(bytes, size, orin_vtwire::cc(",frm"), rec.frame));
                assert(orin_vtwire::paramS32(bytes, size, orin_vtwire::cc(",err"), rec.err));
                assert(orin_vtwire::paramU32(bytes, size, orin_vtwire::cc(",inf"), rec.inf));
                (void)orin_vtwire::paramUuid(bytes, size, orin_vtwire::cc(",uui"), rec.uuid);
                {
                    std::lock_guard<std::mutex> lk(self->msgMu);
                    auto it = self->uuidTagToSurfaceId.find(rec.uuid[0]);
                    if (it != self->uuidTagToSurfaceId.end()) {
                        rec.surfaceId = it->second;
                    }
                    self->emitted.push_back(rec);
                    self->msgCv.notify_all();
                }
                uint8_t reply[128];
                orin_vtwire::Writer w(reply, sizeof(reply));
                w.header(orin_vtwire::MsgDemt, orin_vtwire::FlagGuestReply, h.uuid, h.request);
                w.s32(orin_vtwire::cc(",err"), 0);
                assert(orin_vt_host_message(self->hostClient, reply, w.size(), nullptr, 0u) == 0);
            } else {
                std::lock_guard<std::mutex> lk(self->msgMu);
                self->hostMessages.push_back(std::move(pkt));
                self->msgCv.notify_all();
            }
        }
    }

    std::vector<uint8_t> waitForReply(uint32_t expectedType, uint64_t expectedReq) {
        std::unique_lock<std::mutex> lk(msgMu);
        msgCv.wait(lk, [&]() {
            for (const auto &m : hostMessages) {
                orin_vtwire::Header h;
                if (orin_vtwire::header(m.data(), uint32_t(m.size()), h) &&
                    h.type == expectedType && h.request == expectedReq &&
                    (h.flags & orin_vtwire::FlagReply) != 0u) {
                    return true;
                }
            }
            return false;
        });
        for (size_t i = 0u; i < hostMessages.size(); ++i) {
            orin_vtwire::Header h;
            if (orin_vtwire::header(hostMessages[i].data(), uint32_t(hostMessages[i].size()), h) &&
                h.type == expectedType && h.request == expectedReq &&
                (h.flags & orin_vtwire::FlagReply) != 0u) {
                auto out = std::move(hostMessages[i]);
                hostMessages.erase(hostMessages.begin() + long(i));
                return out;
            }
        }
        abort();
    }
};

static void test_orin_vt_host_h264_and_hevc_sessions() {
    using namespace orin_vtwire;

    VtHostSimHarness sim;
    OrinVtHostTestBackend backend = {
        &sim,
        VtHostSimHarness::cbIsReady,
        VtHostSimHarness::cbGetCaps,
        VtHostSimHarness::cbAllocDma,
        VtHostSimHarness::cbFreeDma,
        VtHostSimHarness::cbExecuteFrame,
        VtHostSimHarness::cbLookupSurface,
        VtHostSimHarness::cbReleaseSurface,
        VtHostSimHarness::cbBootArg,
    };
    orin_vt_host_test_set_backend(&backend);
    assert(orin_vt_host_available());

    sim.hostClient = orin_vt_host_client_open(&sim, VtHostSimHarness::cbSendToGuest, nullptr, 1337);
    assert(sim.hostClient != nullptr);
    assert(pthread_create(&sim.guestThread, nullptr, VtHostSimHarness::guestDequeueLoop, &sim) == 0);

    uint64_t reqSeq = 1ULL;
    const uint8_t zeroUuid[16] = {};

    /* 1. Verify 'decs' advertises H.264 ('avc1') and HEVC ('hvc1' + 'hev1') with VTRating = 400 */
    {
        uint8_t buf[128];
        Writer w(buf, sizeof(buf));
        uint64_t req = reqSeq++;
        w.header(MsgDecs, FlagRequest, zeroUuid, req);
        assert(orin_vt_host_message(sim.hostClient, buf, w.size(), nullptr, 0u) == 0);
        auto rep = sim.waitForReply(MsgDecs, req);

        uint32_t ver = 0u;
        assert(paramU32(rep.data(), uint32_t(rep.size()), cc(",ver"), ver) && ver == ProtocolVersion);
        Param decP;
        assert(param(rep.data(), uint32_t(rep.size()), cc(",dec"), decP) && decP.type == cc("=pls"));
        PlistMeta pm;
        uint64_t topOff = 0ULL, cnt = 0ULL, d0 = 0ULL, d1 = 0ULL;
        assert(plistMeta(decP.value, decP.size, pm));
        assert(plistObjOffset(decP.value, decP.size, pm, pm.top, topOff));
        assert(plistArrayCount(decP.value, decP.size, pm, topOff, cnt) && cnt == 2ULL);
        assert(plistArrayItem(decP.value, decP.size, pm, topOff, 0ULL, d0));
        assert(plistArrayItem(decP.value, decP.size, pm, topOff, 1ULL, d1));

        uint64_t r0Off = 0ULL, r1Off = 0ULL, c0Arr = 0ULL, c1Arr = 0ULL, c0_0 = 0ULL, c1_0 = 0ULL, c1_1 = 0ULL;
        int64_t r0 = 0, r1 = 0;
        assert(plistDictFind(decP.value, decP.size, pm, d0, "VTRating", r0Off));
        assert(plistDictFind(decP.value, decP.size, pm, d1, "VTRating", r1Off));
        assert(plistNodeInt(decP.value, decP.size, pm, r0Off, r0) && r0 == 400);
        assert(plistNodeInt(decP.value, decP.size, pm, r1Off, r1) && r1 == 400);

        assert(plistDictFind(decP.value, decP.size, pm, d0, "VTCodecType", c0Arr));
        assert(plistDictFind(decP.value, decP.size, pm, d1, "VTCodecType", c1Arr));
        uint64_t c1Cnt = 0ULL;
        assert(plistArrayCount(decP.value, decP.size, pm, c1Arr, c1Cnt) && c1Cnt == 2ULL);
        assert(plistArrayItem(decP.value, decP.size, pm, c0Arr, 0ULL, c0_0));
        assert(plistArrayItem(decP.value, decP.size, pm, c1Arr, 0ULL, c1_0));
        assert(plistArrayItem(decP.value, decP.size, pm, c1Arr, 1ULL, c1_1));
        char sAvc[8] = {}, sHvc1[8] = {}, sHev1[8] = {};
        assert(plistNodeString(decP.value, decP.size, pm, c0_0, sAvc, sizeof(sAvc)) && strcmp(sAvc, "avc1") == 0);
        assert(plistNodeString(decP.value, decP.size, pm, c1_0, sHvc1, sizeof(sHvc1)) && strcmp(sHvc1, "hvc1") == 0);
        assert(plistNodeString(decP.value, decP.size, pm, c1_1, sHev1, sizeof(sHev1)) && strcmp(sHev1, "hev1") == 0);
    }

    /* 2. Verify 'encs' replies with empty encoder list [] */
    {
        uint8_t buf[128];
        Writer w(buf, sizeof(buf));
        uint64_t req = reqSeq++;
        w.header(MsgEncs, FlagRequest, zeroUuid, req);
        assert(orin_vt_host_message(sim.hostClient, buf, w.size(), nullptr, 0u) == 0);
        auto rep = sim.waitForReply(MsgEncs, req);
        Param encP;
        assert(param(rep.data(), uint32_t(rep.size()), cc(",enc"), encP));
        PlistMeta pm;
        uint64_t topOff = 0ULL, cnt = 99ULL;
        assert(plistMeta(encP.value, encP.size, pm));
        assert(plistObjOffset(encP.value, encP.size, pm, pm.top, topOff));
        assert(plistArrayCount(encP.value, encP.size, pm, topOff, cnt) && cnt == 0ULL);
    }

    /* 3. H.264 ('avc1') POC display-order B-frame reorder & 'dfin' drain ('vt-order=0') */
    {
        sim.vtOrderBootArg.store(0u); /* Enable POC reorder queue + dfin flush */
        const uint8_t h264Uuid[16] = { 0xa1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16 };

        /* Allocate 4 guest '420v' IOSurfaces (124x92 cropped from 128x96) */
        {
            std::lock_guard<std::mutex> lk(sim.msgMu);
            sim.activePoolSurfaceIds.clear();
            sim.emitted.clear();
        }
        for (uint32_t k = 0u; k < 4u; ++k) {
            uint32_t sid = sim.addSurface(100u + k, PixFmt420v, 124u, 92u);
            std::lock_guard<std::mutex> lk(sim.msgMu);
            sim.activePoolSurfaceIds.push_back(sid);
        }

        /* '+dec' */
        uint8_t msg[2048];
        {
            Writer w(msg, sizeof(msg));
            uint64_t req = reqSeq++;
            w.header(MsgAddDec, FlagRequest, h264Uuid, req);
            w.s32(cc(",cod"), int32_t(CodecAvc1));
            assert(orin_vt_host_message(sim.hostClient, msg, w.size(), nullptr, 0u) == 0);
            auto rep = sim.waitForReply(MsgAddDec, req);
            int32_t err = -1;
            assert(paramS32(rep.data(), uint32_t(rep.size()), cc(",err"), err) && err == 0);
        }

        /* 'dsup' + 'dcop' (UsingHardwareAcceleratedVideoDecoder == true) */
        {
            Writer w(msg, sizeof(msg));
            uint64_t req = reqSeq++;
            w.header(MsgDsup, FlagRequest, h264Uuid, req);
            assert(orin_vt_host_message(sim.hostClient, msg, w.size(), nullptr, 0u) == 0);
            auto rep = sim.waitForReply(MsgDsup, req);
            int32_t err = -1;
            assert(paramS32(rep.data(), uint32_t(rep.size()), cc(",err"), err) && err == 0);

            Plist kp;
            int kTop = kp.string("UsingHardwareAcceleratedVideoDecoder");
            Writer w2(msg, sizeof(msg));
            req = reqSeq++;
            w2.header(MsgDcop, FlagRequest, h264Uuid, req);
            w2.plist(cc(",key"), kp, kTop);
            assert(orin_vt_host_message(sim.hostClient, msg, w2.size(), nullptr, 0u) == 0);
            rep = sim.waitForReply(MsgDcop, req);
            assert(paramS32(rep.data(), uint32_t(rep.size()), cc(",err"), err) && err == 0);
            Param valP;
            assert(param(rep.data(), uint32_t(rep.size()), cc(",val"), valP));
            int64_t bval = 0;
            assert(plistInt(valP.value, valP.size, bval) && bval == 1);
        }

        /* 'dsta' with High-profile avcC -> verify Dpba requests '420v' 124x92 */
        uint8_t spsNal[256], ppsNal[128], avcc[512], fds[640];
        size_t spsLen = build_h264_high_sps(0u, 3u, 2u, 0u, 0, spsNal, sizeof(spsNal));
        size_t ppsLen = build_h264_high_pps(0u, 0u, 1, ppsNal, sizeof(ppsNal));
        size_t ap = 0u;
        avcc[ap++] = 1u; avcc[ap++] = spsNal[1]; avcc[ap++] = spsNal[2]; avcc[ap++] = spsNal[3];
        avcc[ap++] = 0xffu; avcc[ap++] = 0xe1u;
        avcc[ap++] = uint8_t(spsLen >> 8); avcc[ap++] = uint8_t(spsLen);
        memcpy(avcc + ap, spsNal, spsLen); ap += spsLen;
        avcc[ap++] = 1u;
        avcc[ap++] = uint8_t(ppsLen >> 8); avcc[ap++] = uint8_t(ppsLen);
        memcpy(avcc + ap, ppsNal, ppsLen); ap += ppsLen;
        size_t fdsLen = build_qt_image_desc(CodecAvc1, 124u, 92u, cc("avcC"), avcc, ap, fds, sizeof(fds));
        {
            Writer w(msg, sizeof(msg));
            uint64_t req = reqSeq++;
            w.header(MsgDsta, FlagRequest, h264Uuid, req);
            w.fds(cc(",fds"), fds, uint32_t(fdsLen));
            assert(orin_vt_host_message(sim.hostClient, msg, w.size(), nullptr, 0u) == 0);
            auto rep = sim.waitForReply(MsgDsta, req);
            int32_t err = -1;
            assert(paramS32(rep.data(), uint32_t(rep.size()), cc(",err"), err) && err == 0);
            assert(sim.lastDpbaFormat == PixFmt420v);
            assert(sim.lastDpbaWidth == 124u && sim.lastDpbaHeight == 92u);
        }

        /* Submit B-frame GOP in decode order: IDR(POC 0, frm=10), P(POC 6, frm=11), B(POC 2, frm=12), B(POC 4, frm=13) */
        const struct { int64_t frm; H264SliceSpec sp; } kH264Gop[4] = {
            { 10, { 3u, 1u, NVDEC_H264_SLICE_I, 0u, 0u, 1u, 0u, 0, 0u, 0, 0u, 0u, -1, 0u, 0, 0u, 0u, 0u } },
            { 11, { 2u, 0u, NVDEC_H264_SLICE_P, 0u, 1u, 0u, 6u, 0, 0u, 1, 0u, 0u, -1, 0u, 0, 0u, 0u, 0u } },
            { 12, { 0u, 0u, NVDEC_H264_SLICE_B, 0u, 2u, 0u, 2u, 0, 0u, 1, 0u, 0u, -1, 0u, 0, 0u, 0u, 0u } },
            { 13, { 0u, 0u, NVDEC_H264_SLICE_B, 0u, 2u, 0u, 4u, 0, 0u, 1, 0u, 0u, -1, 0u, 0, 0u, 0u, 0u } },
        };
        for (size_t i = 0u; i < 4u; ++i) {
            uint8_t rawNal[512], au[540], sbf[640];
            size_t nl = build_h264_slice_nalu(kH264Gop[i].sp, rawNal, sizeof(rawNal));
            size_t aul = wrap_nalu_length(rawNal, nl, au, 0u, 4u);
            size_t sbfl = build_sbuf_atom(au, aul, int64_t(i) * 3000, sbf, sizeof(sbf));

            Writer w(msg, sizeof(msg));
            uint64_t req = reqSeq++;
            w.header(MsgDfrm, FlagRequest, h264Uuid, req);
            w.s64(cc(",frm"), kH264Gop[i].frm);
            w.s32(cc(",dfl"), 1); /* Asynchronous decode */
            w.sbf(cc(",sbf"), sbf, uint32_t(sbfl));
            assert(orin_vt_host_message(sim.hostClient, msg, w.size(), nullptr, 0u) == 0);
            auto rep = sim.waitForReply(MsgDfrm, req);
            int32_t err = -1;
            assert(paramS32(rep.data(), uint32_t(rep.size()), cc(",err"), err) && err == 0);
        }

        /* 'dfin' drains POC reorder queue in ascending POC order: frm 10 (POC 0), 12 (POC 2), 13 (POC 4), 11 (POC 6) */
        {
            Writer w(msg, sizeof(msg));
            uint64_t req = reqSeq++;
            w.header(MsgDfin, FlagRequest, h264Uuid, req);
            assert(orin_vt_host_message(sim.hostClient, msg, w.size(), nullptr, 0u) == 0);
            auto rep = sim.waitForReply(MsgDfin, req);
            int32_t err = -1;
            assert(paramS32(rep.data(), uint32_t(rep.size()), cc(",err"), err) && err == 0);
        }

        const int64_t kExpectedFrameOrder[4] = { 10, 12, 13, 11 };
        const uint32_t kExpectedPocTag[4]    = { 0u, 2u, 4u, 6u };
        {
            std::lock_guard<std::mutex> lk(sim.msgMu);
            assert(sim.emitted.size() == 4u);
            for (size_t i = 0u; i < 4u; ++i) {
                const auto &em = sim.emitted[i];
                assert(em.frame == kExpectedFrameOrder[i]);
                assert(em.err == 0);
                assert((em.inf & VtDecodeInfoFrameDropped) == 0u);

                /* Verify bit-exact GOB -> linear NV12 untiling on both Y and UV planes */
                std::lock_guard<std::mutex> slk(sim.surfMu);
                const auto &surf = sim.surfaces[em.surfaceId];
                const uint8_t *yBase  = surf.base + surf.plane[0].offset;
                const uint8_t *uvBase = surf.base + surf.plane[1].offset;
                const uint32_t tag = kExpectedPocTag[i];
                for (uint32_t y = 0u; y < 92u; ++y) {
                    for (uint32_t x = 0u; x < 124u; ++x) {
                        uint8_t exp = uint8_t((tag * 29u + y * 7u + x * 3u + 0x11u) & 0xffu);
                        assert(yBase[y * surf.plane[0].bytesPerRow + x] == exp);
                    }
                }
                for (uint32_t y = 0u; y < 46u; ++y) {
                    for (uint32_t x = 0u; x < 124u; ++x) {
                        uint8_t exp = uint8_t((tag * 17u + y * 11u + x * 5u + 0x43u) & 0xffu);
                        assert(uvBase[y * surf.plane[1].bytesPerRow + x] == exp);
                    }
                }
            }
        }

        /* 'dinv' + '-dec' must release 100% of session DMA buffers and IOSurface refs */
        {
            Writer w(msg, sizeof(msg));
            uint64_t req = reqSeq++;
            w.header(MsgDinv, FlagRequest, h264Uuid, req);
            assert(orin_vt_host_message(sim.hostClient, msg, w.size(), nullptr, 0u) == 0);
            auto rep = sim.waitForReply(MsgDinv, req);
            int32_t err = -1;
            assert(paramS32(rep.data(), uint32_t(rep.size()), cc(",err"), err) && err == 0);

            Writer w2(msg, sizeof(msg));
            w2.header(MsgDelDec, FlagOneWay, h264Uuid, 0ULL);
            assert(orin_vt_host_message(sim.hostClient, msg, w2.size(), nullptr, 0u) == 0);
        }
        assert(sim.liveDmaCount == 0u);
        assert(sim.liveSurfaceRefs == 0u);
    }

    /* 4. HEVC 10-bit Main10 ('hvc1' + 'hev1' in-band SPS/PPS) + 52-surface LRU IOSurface release */
    {
        sim.vtOrderBootArg.store(1u); /* Default decode-order immediate emission */
        sim.hwExecCount.store(0u);
        const uint8_t hevcUuid[16] = { 0xb2, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16 };

        {
            std::lock_guard<std::mutex> lk(sim.msgMu);
            sim.activePoolSurfaceIds.clear();
            sim.emitted.clear();
            sim.nextSurfacePoolIdx.store(0u);
        }
        /* Create 52 distinct 'x420' P010 IOSurfaces (> MaxKnownSurfaces = 48) to test LRU release */
        for (uint32_t k = 0u; k < 52u; ++k) {
            uint32_t sid = sim.addSurface(500u + k, PixFmtX420, 192u, 128u);
            std::lock_guard<std::mutex> lk(sim.msgMu);
            sim.activePoolSurfaceIds.push_back(sid);
        }

        uint8_t msg[4096];
        {
            Writer w(msg, sizeof(msg));
            uint64_t req = reqSeq++;
            w.header(MsgAddDec, FlagRequest, hevcUuid, req);
            w.s32(cc(",cod"), int32_t(CodecHev1));
            assert(orin_vt_host_message(sim.hostClient, msg, w.size(), nullptr, 0u) == 0);
            auto rep = sim.waitForReply(MsgAddDec, req);
            int32_t err = -1;
            assert(paramS32(rep.data(), uint32_t(rep.size()), cc(",err"), err) && err == 0);
        }

        /* Build 'hev1' 0-array 10-bit hvcC record (in-band VPS/SPS/PPS carried in first dfrm) */
        uint8_t vps[128], sps[512], pps[256], emptyHvcc[23] = {}, fds[256];
        size_t vpsLen = build_hevc_vps(0u, 2u, vps, sizeof(vps));
        size_t spsLen = build_hevc_sps(0u, 0u, 10u, 1, 0, 0, sps, sizeof(sps));
        size_t ppsLen = build_hevc_pps(0u, 0u, 0, pps, sizeof(pps));
        emptyHvcc[0]  = 1u;
        emptyHvcc[1]  = 2u;     /* Main10 */
        emptyHvcc[12] = 120u;
        emptyHvcc[16] = 0xfdu;  /* 4:2:0 */
        emptyHvcc[17] = 0xfau;  /* bitDepthLumaMinus8 = 2 (10-bit) */
        emptyHvcc[18] = 0xfau;  /* bitDepthChromaMinus8 = 2 (10-bit) */
        emptyHvcc[21] = 0xffu;  /* 4-byte NALU lengths */
        emptyHvcc[22] = 0u;     /* 0 out-of-band arrays -> pure in-band 'hev1' */
        size_t fdsLen = build_qt_image_desc(CodecHev1, 192u, 128u, cc("hvcC"), emptyHvcc, sizeof(emptyHvcc), fds, sizeof(fds));
        {
            Writer w(msg, sizeof(msg));
            uint64_t req = reqSeq++;
            w.header(MsgDsta, FlagRequest, hevcUuid, req);
            w.fds(cc(",fds"), fds, uint32_t(fdsLen));
            assert(orin_vt_host_message(sim.hostClient, msg, w.size(), nullptr, 0u) == 0);
            auto rep = sim.waitForReply(MsgDsta, req);
            int32_t err = -1;
            assert(paramS32(rep.data(), uint32_t(rep.size()), cc(",err"), err) && err == 0);
            assert(sim.lastDpbaFormat == PixFmtX420);
            assert(sim.lastDpbaWidth == 192u && sim.lastDpbaHeight == 128u);
        }

        const uint32_t releasesBefore = sim.totalSurfaceReleases;
        /* Decode 52 synchronous frames (frame 0 carries in-band VPS+SPS+PPS+IDR; frames 1..51 IDR) */
        for (uint32_t f = 0u; f < 52u; ++f) {
            HevcSliceSpec sp = { NVDEC_HEVC_NAL_IDR_W_RADL, 0u, NVDEC_HEVC_SLICE_I, 0u, 1, 0u, 0, 0, 0 };
            uint8_t sliceNal[512], au[1536], sbf[1700];
            size_t slLen = build_hevc_slice_nalu(sp, sliceNal, sizeof(sliceNal));
            size_t pos = 0u;
            if (f == 0u) {
                pos = wrap_nalu_length(vps, vpsLen, au, pos, 4u);
                pos = wrap_nalu_length(sps, spsLen, au, pos, 4u);
                pos = wrap_nalu_length(pps, ppsLen, au, pos, 4u);
            }
            pos = wrap_nalu_length(sliceNal, slLen, au, pos, 4u);
            size_t sbfl = build_sbuf_atom(au, pos, int64_t(f) * 1500, sbf, sizeof(sbf));

            Writer w(msg, sizeof(msg));
            uint64_t req = reqSeq++;
            w.header(MsgDfrm, FlagRequest, hevcUuid, req);
            w.s64(cc(",frm"), int64_t(1000u + f));
            w.s32(cc(",dfl"), 0); /* Synchronous dfrm: reply arrives strictly after Demt */
            w.sbf(cc(",sbf"), sbf, uint32_t(sbfl));
            assert(orin_vt_host_message(sim.hostClient, msg, w.size(), nullptr, 0u) == 0);
            auto rep = sim.waitForReply(MsgDfrm, req);
            int32_t err = -1;
            uint32_t inf = 99u;
            assert(paramS32(rep.data(), uint32_t(rep.size()), cc(",err"), err) && err == 0);
            assert(paramU32(rep.data(), uint32_t(rep.size()), cc(",inf"), inf) && inf == 0u);
        }

        /* 52 unique surfaces through a 48-entry cache must have evicted & released exactly 4 */
        assert(sim.totalSurfaceReleases - releasesBefore == 4u);
        assert(sim.liveSurfaceRefs == 48u);

        /* Verify bit-exact 10-bit Block-Linear GOB -> linear P010 ('x420') untiling on last frame */
        {
            std::lock_guard<std::mutex> lk(sim.msgMu);
            assert(sim.emitted.size() == 52u);
            const auto &lastEm = sim.emitted.back();
            assert(lastEm.frame == 1051 && lastEm.err == 0);

            std::lock_guard<std::mutex> slk(sim.surfMu);
            const auto &surf = sim.surfaces[lastEm.surfaceId];
            const auto *yBase  = reinterpret_cast<const uint16_t *>(surf.base + surf.plane[0].offset);
            const auto *uvBase = reinterpret_cast<const uint16_t *>(surf.base + surf.plane[1].offset);
            const size_t yStride16  = surf.plane[0].bytesPerRow / 2u;
            const size_t uvStride16 = surf.plane[1].bytesPerRow / 2u;
            const uint32_t tag = 52u;
            for (uint32_t y = 0u; y < 128u; ++y) {
                for (uint32_t x = 0u; x < 192u; ++x) {
                    uint16_t exp = uint16_t(((tag * 41u + y * 13u + x * 7u + 0x123u) & 0x03ffu) << 6);
                    uint16_t got = yBase[y * yStride16 + x];
                    assert(got == exp && (got & 0x3fu) == 0u);
                }
            }
            for (uint32_t y = 0u; y < 64u; ++y) {
                for (uint32_t x = 0u; x < 192u; ++x) {
                    uint16_t exp = uint16_t(((tag * 31u + y * 19u + x * 9u + 0x211u) & 0x03ffu) << 6);
                    uint16_t got = uvBase[y * uvStride16 + x];
                    assert(got == exp && (got & 0x3fu) == 0u);
                }
            }
        }
    }

    /* Close client (without explicit -dec on HEVC session) and verify zero leaked DMA or IOSurfaces */
    orin_vt_host_client_close(sim.hostClient);
    sim.hostClient = nullptr;
    assert(sim.liveDmaCount == 0u);
    assert(sim.liveSurfaceRefs == 0u);
    assert(sim.totalDmaAllocs == sim.totalDmaFrees);
    assert(sim.totalSurfaceLookups == sim.totalSurfaceReleases);

    {
        std::lock_guard<std::mutex> lk(sim.msgMu);
        sim.stopGuestWorker = true;
        sim.msgCv.notify_all();
    }
    pthread_join(sim.guestThread, nullptr);
    sim.freeAllSurfaces();
    orin_vt_host_test_set_backend(nullptr);

    printf("[PASS] test_orin_vt_host_h264_and_hevc_sessions (exec=%u dma=%u/%u surf=%u/%u)\n",
           sim.hwExecCount.load(),
           sim.totalDmaAllocs, sim.totalDmaFrees,
           sim.totalSurfaceLookups, sim.totalSurfaceReleases);
}

int main() {
    test_host1x_opcodes_and_cdma();
    test_nvdec_riscv_boot();
    test_nvdec_c7b0_and_untile_nv12_p010();
    test_nvenc_fw_and_c7b7();
    test_h264_annexb_and_api();
    test_h264_stateless_ipb_dpb_poc_mmco();
    test_hevc_8bit_10bit_and_hw_layout();
    test_fuzz_malformed_and_truncated_bitstreams();
    test_smmu500_dual_and_stage1();
    test_orin_vt_wire_protocol();
    test_orin_vt_host_h264_and_hevc_sessions();
    printf("ALL 11 TEGRA234 VIDEO TEST SUITES PASSED\n");
    return 0;
}
