#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "OrinVideoABI.h"
#include "TegraHost1xHw.h"
#include "TegraNvdecHw.h"
#include "TegraNvencHw.h"
#include "NvdecClc7b0.h"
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

static void test_host1x_opcodes_and_cdma() {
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

    /* Cold boot path */
    auto *nv = new MockMmio();
    nv->auto_boot_pass = 1;
    struct TegraMmioOps nvOps = { nv, mock_read, mock_write };
    struct TegraNvdecPlatformOps plat = { nv, mock_reset, nullptr };
    assert(tegra_nvdec_boot_riscv(&nvOps, &plat, carveout, 1000u) == 0);
    assert(nv->resets == 1);
    /* Verify OS desc addresses (>>8) were programmed last */
    uint64_t expected_os_code = (carveout + TEGRA234_NVDEC_OS_CODE_OFF) >> 8;
    assert(nv->regs[NVDEC_RISCV_BCR_FMCCODE_LO >> 2] == (uint32_t)(expected_os_code & 0xffffffffULL));
    assert(nv->regs[NVDEC_RISCV_BCR_FMCCODE_HI >> 2] == (uint32_t)(expected_os_code >> 32));
    /* Verify CG registers applied */
    assert(nv->regs[NVDEC_CG3 >> 2] == 0xfc800000u);
    assert(nv->regs[NVDEC_CG12 >> 2] == 0xffffff80u);

    /* Fast path when already active */
    uint32_t prev_writes = nv->writes;
    nv->regs[NVDEC_RISCV_CPUCTL >> 2] = (1u << 7);
    assert(tegra_nvdec_boot_riscv(&nvOps, &plat, carveout, 1000u) == 0);
    assert(nv->writes == prev_writes);
    delete nv;
    printf("[PASS] test_nvdec_riscv_boot\n");
}

static void test_nvdec_c7b0_and_untile() {
    struct NvdecC7b0Job job = {};
    job.codec = NVC7B0_CTRL_CODEC_H264;
    job.stream_id = TEGRA234_SID_NVDEC;
    job.syncpt_id = 16u;
    job.err_conceal = 1u;
    job.bufs.pic_setup_iova = 0x100000000ULL;
    job.bufs.bitstream_iova = 0x100010000ULL;
    job.bufs.slice_offsets_iova = 0x100020000ULL;
    job.bufs.coloc_iova = 0x100030000ULL;
    job.bufs.mbhist_iova = 0x100040000ULL;
    job.bufs.dpb_luma_iova[0] = 0x101000000ULL;
    job.bufs.dpb_chroma_iova[0] = 0x101100000ULL;
    job.bufs.disp_luma_iova = 0x102000000ULL;
    job.bufs.disp_chroma_iova = 0x102100000ULL;
    job.bufs.disp_buf_size = nvdec_bl_surface_size(256u, 128u, 0u);

    uint32_t words[256];
    uint32_t nwords = 0;
    assert(nvdec_c7b0_build_gather(&job, words, 256u, &nwords) == 0);
    assert(nwords > 40u);
    assert(words[0] == host1x_op_nonincr(TEGRA_THI_METHOD_OFFSET, 1u));
    assert(words[1] == (NVC7B0_SET_APPLICATION_ID >> 2));
    assert(words[3] == NVC7B0_APP_ID_H264);
    assert(words[nwords - 2u] == host1x_op_nonincr(HOST1X08_UCLASS_INCR_SYNCPT, 1u));
    assert(words[nwords - 1u] == host1x_op_incr_syncpt_val(1u, 16u));

    /* Verify block-linear untile bijectivity on a 128x32 byte plane (gob_height=0 => GOB_2 = 16 rows) */
    const uint32_t W = 128u, H = 32u, gob_log2 = 0u;
    uint32_t bl_sz = nvdec_bl_surface_size(W, H, gob_log2);
    assert(bl_sz == W * H);
    /* gob_height=1 => GOB_4 = 32 rows per block */
    assert(nvdec_bl_surface_size(256u, 128u, 1u) == 256u * 128u);
    assert(nvdec_bl_surface_size(256u, 20u, 0u) == 256u * 32u);
    assert(nvdec_bl_surface_size(256u, 20u, 1u) == 256u * 32u);
    assert(nvdec_bl_surface_size(256u, 36u, 1u) == 256u * 64u);
    uint8_t *bl = (uint8_t *)calloc(1, bl_sz);
    uint8_t *lin = (uint8_t *)calloc(1, W * H);
    uint8_t *expected = (uint8_t *)calloc(1, W * H);
    for (uint32_t y = 0; y < H; y++) {
        for (uint32_t x = 0; x < W; x++) {
            uint8_t v = (uint8_t)((y * 7u + x * 3u) & 0xffu);
            expected[y * W + x] = v;
            uint32_t by = y / 16u;
            uint32_t gy = (y / 8u) % 2u;
            uint32_t yg = y & 7u;
            uint32_t gx = x / 64u;
            uint32_t xg = x & 63u;
            uint32_t goff = ((xg & 0x20u) << 3) | ((yg & 0x06u) << 5) |
                            ((xg & 0x10u) << 1) | ((yg & 0x01u) << 4) | (xg & 0x0fu);
            uint32_t off = (by * 2u + gx) * 1024u + gy * 512u + goff;
            bl[off] = v;
        }
    }
    assert(nvdec_bl_untile_plane(bl, lin, W, H, W, W, gob_log2) == 0);
    assert(memcmp(lin, expected, W * H) == 0);
    free(bl); free(lin); free(expected);
    printf("[PASS] test_nvdec_c7b0_and_untile\n");
}

static void test_nvenc_fw_and_c7b7() {
    uint8_t fw[64] = {};
    /* bin_magic=0x10de, ver=1, size=64, hdr_off=0, data_off=32, data_size=16, num_apps=1 */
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
    /* Bit-accurate Baseline 64x64 H.264 Annex-B SPS + PPS + IDR slice */
    static const uint8_t au[] = {
        0x00, 0x00, 0x00, 0x01, 0x67, 0x42, 0xc0, 0x0a, 0xf4, 0x21, 0x32,
        0x00, 0x00, 0x00, 0x01, 0x68, 0xce, 0x3c, 0x80,
        0x00, 0x00, 0x00, 0x01, 0x65, 0x88, 0x84, 0x20
    };
    struct Tegra234DecodeConfig cfg = { ORIN_VIDEO_CODEC_H264, 0u, 0u, T234_BACKEND_MOCK, 1u };
    Tegra234DecoderCtx *dec = tegra234_decoder_create(&cfg);
    assert(dec != nullptr);
    struct Tegra234DecodedFrame frame;
    int rc = tegra234_decoder_submit_annexb(dec, au, sizeof(au), 0x1234u, &frame);
    tegra234_decoder_destroy(dec);
    assert(rc == 0);
    assert(frame.width == 64u && frame.height == 64u);
    assert(frame.y_pitch == 256u && frame.uv_pitch == 256u);
    assert(frame.iosurface_id == 0x1234u);
    assert(frame.gather_words > 20u);
    assert(frame.pic_setup_bytes >= 512u && (frame.pic_setup_bytes % 256u) == 0u);

    /* Exact PPS from real_128x128_idr.h264: trailing 0x80 must NOT set transform_8x8_mode_flag */
    static const uint8_t real_pps[] = { 0x68, 0xce, 0x0f, 0x2c, 0x80 };
    struct H264Pps pps;
    assert(h264_parse_pps(real_pps, sizeof(real_pps), &pps) == 0);
    assert(pps.transform_8x8_mode_flag == 0u);
    assert(pps.chroma_qp_index_offset == -2);
    assert(pps.second_chroma_qp_index_offset == -2);
    assert(pps.pic_init_qp_minus26 == -3);
    printf("[PASS] test_h264_annexb_and_api (%ux%u gather=%u pic_setup=%llu)\n",
           frame.width, frame.height, frame.gather_words,
           (unsigned long long)frame.pic_setup_bytes);
}

static void mock_barrier(void *) {}

static void test_smmu500_bypass() {
    auto *sm = new MockMmio();
    struct TegraSmmuIo io = { sm, TEGRA234_SMMU_MAP_BYTES, mock_read, mock_write, mock_barrier };

    /* Global bypass when CLIENTPD is set */
    sm->regs[TEGRA_SMMU_SCR0 >> 2] = TEGRA_SMMU_SCR0_CLIENTPD;
    auto rep = tegra_smmu_inspect_stream(&io, TEGRA234_SID_NVDEC);
    assert(rep.action == TEGRA_SMMU_GLOBAL_BYPASS);

    /* Needs translation -> explicit bypass on exact SMR slot */
    memset(sm->regs, 0, sizeof(sm->regs));
    sm->regs[TEGRA_SMMU_IDR0 >> 2] = TEGRA_SMMU_IDR0_SMS | (15u << 9) | 8u; /* 8 SMRGs, 15-bit SID */
    sm->regs[TEGRA_SMMU_SCR0 >> 2] = TEGRA_SMMU_SCR0_USFCFG;
    sm->regs[(TEGRA_SMMU_SMR_BASE + 8u) >> 2] = TEGRA_SMMU_SMR_VALID | TEGRA234_SID_NVDEC;
    sm->regs[(TEGRA_SMMU_S2CR_BASE + 8u) >> 2] = TEGRA_SMMU_S2CR_TYPE_TRANS;
    rep = tegra_smmu_inspect_stream(&io, TEGRA234_SID_NVDEC);
    assert(rep.action == TEGRA_SMMU_NEEDS_TRANSLATION && rep.matched_slot == 2u);
    assert(tegra_smmu_configure_bypass(&io, TEGRA234_SID_NVDEC, &rep) == 0);
    assert(rep.action == TEGRA_SMMU_MATCHED_BYPASS);

    /* Refuse to clobber shared masked SMR */
    sm->regs[(TEGRA_SMMU_SMR_BASE + 12u) >> 2] = TEGRA_SMMU_SMR_VALID | (0x01u << 16) | TEGRA234_SID_HOST1X;
    sm->regs[(TEGRA_SMMU_S2CR_BASE + 12u) >> 2] = TEGRA_SMMU_S2CR_TYPE_TRANS;
    assert(tegra_smmu_configure_bypass(&io, TEGRA234_SID_HOST1X, &rep) == -3);

    /* Refuse when GFSR fault is pending */
    sm->regs[TEGRA_SMMU_GFSR >> 2] = 1u;
    rep = tegra_smmu_inspect_stream(&io, TEGRA234_SID_NVENC);
    assert(rep.action == TEGRA_SMMU_FAULT_PENDING);
    assert(tegra_smmu_configure_bypass(&io, TEGRA234_SID_NVENC, &rep) == -2);

    delete sm;
    printf("[PASS] test_smmu500_bypass\n");
}

int main() {
    test_host1x_opcodes_and_cdma();
    test_nvdec_riscv_boot();
    test_nvdec_c7b0_and_untile();
    test_nvenc_fw_and_c7b7();
    test_h264_annexb_and_api();
    test_smmu500_bypass();
    printf("ALL TEGRA234 VIDEO TESTS PASSED\n");
    return 0;
}
