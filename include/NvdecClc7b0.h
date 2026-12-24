#ifndef NVDEC_CLC7B0_H
#define NVDEC_CLC7B0_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/*
 * NVIDIA NVDEC class C7B0 (Ampere / Tegra234) method definitions,
 * H.264/HEVC picture setup structures, gather command encoder,
 * and block-linear GOB -> linear NV12 untile helper.
 *
 * Cross-checked against nv-tegra/reference/open-gpu-doc/classes/video/
 * (clc7b0.h and nvdec_drv.h).
 */

#define NVC7B0_VIDEO_DECODER                0xc7b0u

/* Methods (byte offsets; THI method address = offset >> 2) */
#define NVC7B0_NOP                          0x0100u
#define NVC7B0_SET_APPLICATION_ID           0x0200u
#define NVC7B0_APP_ID_H264                  0x03u
#define NVC7B0_APP_ID_HEVC                  0x07u
#define NVC7B0_APP_ID_VP9                   0x09u
#define NVC7B0_APP_ID_AV1                   0x12u /* _AVD in clc7b0.h */
#define NVC7B0_SET_WATCHDOG_TIMER           0x0204u
#define NVC7B0_SEMAPHORE_A                  0x0240u
#define NVC7B0_SEMAPHORE_B                  0x0244u
#define NVC7B0_SEMAPHORE_C                  0x0248u
#define NVC7B0_EXECUTE                      0x0300u
#define NVC7B0_EXECUTE_NOTIFY_ENABLE        (1u << 0)
#define NVC7B0_EXECUTE_AWAKEN_ENABLE        (1u << 8)
#define NVC7B0_SEMAPHORE_D                  0x0304u
#define NVC7B0_SET_CONTROL_PARAMS           0x0400u
#define NVC7B0_CTRL_CODEC_H264              0x03u
#define NVC7B0_CTRL_CODEC_HEVC              0x07u
#define NVC7B0_CTRL_CODEC_VP9               0x09u
#define NVC7B0_CTRL_CODEC_AV1               0x0au
#define NVC7B0_CTRL_GPTIMER_ON              (1u << 4)
#define NVC7B0_CTRL_RET_ERROR               (1u << 5)
#define NVC7B0_CTRL_ERR_CONCEAL_ON          (1u << 6)
#define NVC7B0_SET_DRV_PIC_SETUP_OFFSET     0x0404u
#define NVC7B0_SET_IN_BUF_BASE_OFFSET       0x0408u
#define NVC7B0_SET_PICTURE_INDEX            0x040cu
#define NVC7B0_SET_SLICE_OFFSETS_BUF_OFFSET 0x0410u
#define NVC7B0_SET_COLOC_DATA_OFFSET        0x0414u
#define NVC7B0_SET_HISTORY_OFFSET           0x0418u
#define NVC7B0_SET_DISPLAY_BUF_SIZE         0x041cu
#define NVC7B0_SET_NVDEC_STATUS_OFFSET      0x0424u
#define NVC7B0_SET_DISPLAY_BUF_LUMA_OFFSET  0x0428u
#define NVC7B0_SET_DISPLAY_BUF_CHROMA_OFFSET 0x042cu
#define NVC7B0_SET_PICTURE_LUMA_OFFSET(i)   (0x0430u + 4u * (i))
#define NVC7B0_SET_PICTURE_CHROMA_OFFSET(i) (0x0474u + 4u * (i))
#define NVC7B0_SET_PIC_SCRATCH_BUF_OFFSET   0x04b8u
#define NVC7B0_H264_SET_MBHIST_BUF_OFFSET   0x0500u
#define NVC7B0_HEVC_SET_SCALING_LIST_OFFSET 0x0580u
#define NVC7B0_HEVC_SET_TILE_SIZES_OFFSET   0x0584u
#define NVC7B0_HEVC_SET_FILTER_BUF_OFFSET   0x0588u
#define NVC7B0_HEVC_SET_SAO_BUF_OFFSET      0x058cu
#define NVC7B0_HEVC_SET_SLICE_INFO_OFFSET   0x0590u

#define NVDEC_ALIGN_256(x) (((x) + 255u) & ~255u)
#define NVDEC_MAX_DPB_SURFACES 17u

/* Block-linear GOB constants for Tegra/Ampere NVDEC (64B wide x 8 rows per GOB) */
#define NVDEC_GOB_WIDTH_BYTES 64u
#define NVDEC_GOB_HEIGHT_ROWS 8u

struct NvdecDpbEntry {
    uint32_t index : 7;
    uint32_t col_idx : 5;
    uint32_t state : 2;
    uint32_t is_long_term : 1;
    uint32_t not_existing : 1;
    uint32_t is_field : 1;
    uint32_t top_field_marking : 4;
    uint32_t bottom_field_marking : 4;
    uint32_t output_memory_layout : 1;
    uint32_t reserved : 6;
    uint32_t field_order_cnt[2];
    int32_t  frame_idx;
};

/* Clean portable H.264 picparams matching nvdec_drv.h core fields */
struct NvdecH264PicParams {
    uint32_t width;
    uint32_t height;
    uint32_t stream_len;
    uint32_t slice_count;
    uint32_t mbhist_buffer_size;
    uint32_t hist_buffer_size;
    uint32_t explicit_eos;
    uint32_t pitch_luma;
    uint32_t pitch_chroma;
    uint32_t luma_frame_offset;
    uint32_t chroma_frame_offset;
    uint32_t log2_max_frame_num_minus4;
    uint32_t log2_max_pic_order_cnt_lsb_minus4;
    uint32_t pic_order_cnt_type;
    uint32_t chroma_format_idc;
    int32_t  pic_init_qp_minus26;
    int32_t  chroma_qp_index_offset;
    int32_t  second_chroma_qp_index_offset;
    uint32_t frame_mbs_only_flag;
    uint32_t delta_pic_order_always_zero_flag;
    uint32_t entropy_coding_mode_flag;
    uint32_t pic_order_present_flag;
    uint32_t num_ref_idx_l0_active_minus1;
    uint32_t num_ref_idx_l1_active_minus1;
    uint32_t deblocking_filter_control_present_flag;
    uint32_t transform_8x8_mode_flag;
    uint32_t direct_8x8_inference_flag;
    uint32_t weighted_pred_flag;
    uint32_t weighted_bipred_idc;
    uint32_t constrained_intra_pred_flag;
    uint32_t ref_pic_flag;
    uint32_t frame_num;
    uint32_t curr_pic_idx;
    uint32_t curr_col_idx;
    int32_t  curr_poc[2];
    uint32_t gob_height_log2; /* 0: GOB_2 (16 rows), 1: GOB_4 (32 rows), 2: GOB_8 (64 rows), 3: GOB_16, 4: GOB_32; default 0 */
    uint8_t  weight_scale_4x4[6][16];
    uint8_t  weight_scale_8x8[2][64];
    struct NvdecDpbEntry dpb[16];
};

struct NvdecC7b0FrameBuffers {
    uint64_t pic_setup_iova;
    uint64_t bitstream_iova;
    uint64_t slice_offsets_iova;
    uint64_t coloc_iova;
    uint64_t history_iova;
    uint64_t status_iova;
    uint64_t mbhist_iova;          /* H.264 only */
    uint64_t hevc_scaling_iova;    /* HEVC only */
    uint64_t hevc_tile_sizes_iova; /* HEVC only */
    uint64_t hevc_filter_iova;     /* HEVC only */
    uint64_t hevc_sao_iova;        /* HEVC only */
    uint64_t dpb_luma_iova[NVDEC_MAX_DPB_SURFACES];
    uint64_t dpb_chroma_iova[NVDEC_MAX_DPB_SURFACES];
    uint64_t disp_luma_iova;
    uint64_t disp_chroma_iova;
    uint32_t disp_buf_size;
};

struct NvdecC7b0Job {
    uint32_t codec;                /* NVC7B0_CTRL_CODEC_H264 / _HEVC / _VP9 / _AV1 */
    uint32_t picture_index;
    uint32_t stream_id;            /* TEGRA234_SID_NVDEC */
    uint32_t syncpt_id;
    uint32_t err_conceal;
    uint32_t watchdog_cycles;
    struct NvdecC7b0FrameBuffers bufs;
};

/* Pack NvdecH264PicParams into serialized hardware blob (aligned to 256 B) */
size_t nvdec_h264_pack_picparams(const struct NvdecH264PicParams *in,
                                 uint8_t *out_buf,
                                 size_t out_cap);

/* Build THI-forwarded Host1x gather words for one NVC7B0 decode frame */
int nvdec_c7b0_build_gather(const struct NvdecC7b0Job *job,
                            uint32_t *out_words,
                            uint32_t max_words,
                            uint32_t *out_num_words);

/* Convert Ampere/Tegra block-linear NV12 surface plane into linear pitch buffer */
uint32_t nvdec_bl_surface_size(uint32_t pitch_bytes,
                               uint32_t height_rows,
                               uint32_t gob_height_log2);
int nvdec_bl_untile_plane(const uint8_t *src_bl,
                          uint8_t *dst_linear,
                          uint32_t width_bytes,
                          uint32_t height_rows,
                          uint32_t src_pitch_bytes,
                          uint32_t dst_pitch_bytes,
                          uint32_t gob_height_log2);

#ifdef __cplusplus
}
#endif

#endif /* NVDEC_CLC7B0_H */
