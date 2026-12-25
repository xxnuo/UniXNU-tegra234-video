#include "NvdecH264Core.h"

#include <string.h>

/* ITU-T H.264 Table 8-13: 4x4 zig-zag scan -> raster index */
static const uint8_t kH264ZigZag4x4[16] = {
    0u,  1u,  4u,  8u,
    5u,  2u,  3u,  6u,
    9u, 12u, 13u, 10u,
    7u, 11u, 14u, 15u
};

/* ITU-T H.264 Table 8-14: 8x8 zig-zag scan -> raster index */
static const uint8_t kH264ZigZag8x8[64] = {
     0u,  1u,  8u, 16u,  9u,  2u,  3u, 10u,
    17u, 24u, 32u, 25u, 18u, 11u,  4u,  5u,
    12u, 19u, 26u, 33u, 40u, 48u, 41u, 34u,
    27u, 20u, 13u,  6u,  7u, 14u, 21u, 28u,
    35u, 42u, 49u, 56u, 57u, 50u, 43u, 36u,
    29u, 22u, 15u, 23u, 30u, 37u, 44u, 51u,
    58u, 59u, 52u, 45u, 38u, 31u, 39u, 46u,
    53u, 60u, 61u, 54u, 47u, 55u, 62u, 63u
};

/* ITU-T H.264 Table 7-3: Default 4x4 scaling lists (in zig-zag scan order) */
static const uint8_t kH264Default4x4Intra[16] = {
    6u, 13u, 13u, 20u, 20u, 20u, 28u, 28u, 28u, 28u, 32u, 32u, 32u, 37u, 37u, 42u
};

static const uint8_t kH264Default4x4Inter[16] = {
    10u, 14u, 14u, 20u, 20u, 20u, 24u, 24u, 24u, 24u, 27u, 27u, 27u, 30u, 30u, 34u
};

/* ITU-T H.264 Table 7-4: Default 8x8 scaling lists (in zig-zag scan order) */
static const uint8_t kH264Default8x8Intra[64] = {
     6u, 10u, 10u, 13u, 11u, 13u, 16u, 16u, 16u, 16u, 18u, 18u, 18u, 18u, 18u, 23u,
    23u, 23u, 23u, 23u, 23u, 25u, 25u, 25u, 25u, 25u, 25u, 25u, 27u, 27u, 27u, 27u,
    27u, 27u, 27u, 27u, 29u, 29u, 29u, 29u, 29u, 29u, 29u, 31u, 31u, 31u, 31u, 31u,
    31u, 33u, 33u, 33u, 33u, 33u, 36u, 36u, 36u, 36u, 38u, 38u, 38u, 40u, 40u, 42u
};

static const uint8_t kH264Default8x8Inter[64] = {
     9u, 13u, 13u, 15u, 13u, 15u, 17u, 17u, 17u, 17u, 19u, 19u, 19u, 19u, 19u, 21u,
    21u, 21u, 21u, 21u, 21u, 22u, 22u, 22u, 22u, 22u, 22u, 22u, 24u, 24u, 24u, 24u,
    24u, 24u, 24u, 24u, 25u, 25u, 25u, 25u, 25u, 25u, 25u, 27u, 27u, 27u, 27u, 27u,
    27u, 28u, 28u, 28u, 28u, 28u, 30u, 30u, 30u, 30u, 32u, 32u, 32u, 33u, 33u, 35u
};

/*
 * Zero-copy EBSP -> RBSP BitReader with automatic 0x000003 emulation-prevention
 * stripping and strict overflow/UBSan-safe bounds checking.
 */
struct H264RbspReader {
    const uint8_t *data;
    size_t         size;
    size_t         byte_pos;
    uint32_t       bit_pos;
    uint32_t       zero_run;
    size_t         stop_byte;
    uint32_t       stop_bit;
    int            has_stop;
    int            overflow;
};

static void rbsp_init(struct H264RbspReader *br, const uint8_t *ebsp, size_t len) {
    br->data = ebsp;
    br->size = len;
    br->byte_pos = 0u;
    br->bit_pos = 0u;
    br->zero_run = 0u;
    br->stop_byte = 0u;
    br->stop_bit = 0u;
    br->has_stop = 0;
    br->overflow = (ebsp == NULL || len == 0u) ? 1 : 0;

    if (ebsp && len > 0u) {
        /* Locate RBSP trailing stop bit ('1' followed by zero alignment bits) */
        size_t idx = len;
        while (idx > 0u && ebsp[idx - 1u] == 0u) {
            idx--;
        }
        if (idx > 0u) {
            uint8_t last = ebsp[idx - 1u];
            for (uint32_t b = 7u;; b--) {
                if ((last >> (7u - b)) & 1u) {
                    br->stop_byte = idx - 1u;
                    br->stop_bit = b;
                    br->has_stop = 1;
                    break;
                }
                if (b == 0u) break;
            }
        }
        /* Advance if very first byte happens to follow two zeros (not possible at pos 0) */
    }
}

static void rbsp_skip_epb_at_byte_start(struct H264RbspReader *br) {
    if (br->bit_pos == 0u && br->byte_pos < br->size) {
        if (br->zero_run >= 2u && br->data[br->byte_pos] == 0x03u) {
            /* Per H.264 7.4.1, 0x000003 is only valid before 0x00..0x03 */
            br->byte_pos++;
            br->zero_run = 0u;
        }
    }
}

static int rbsp_more_data(struct H264RbspReader *br) {
    if (br->overflow || !br->has_stop) {
        return 0;
    }
    rbsp_skip_epb_at_byte_start(br);
    if (br->byte_pos > br->stop_byte) {
        return 0;
    }
    if (br->byte_pos == br->stop_byte && br->bit_pos >= br->stop_bit) {
        return 0;
    }
    return 1;
}

static uint32_t rbsp_read_bit(struct H264RbspReader *br) {
    rbsp_skip_epb_at_byte_start(br);
    if (br->byte_pos >= br->size) {
        br->overflow = 1;
        return 0u;
    }
    uint8_t cur = br->data[br->byte_pos];
    uint32_t bit = (cur >> (7u - br->bit_pos)) & 1u;
    br->bit_pos++;
    if (br->bit_pos == 8u) {
        br->bit_pos = 0u;
        br->zero_run = (cur == 0u) ? (br->zero_run + 1u) : 0u;
        br->byte_pos++;
    }
    return bit;
}

static uint32_t rbsp_read_bits(struct H264RbspReader *br, uint32_t n) {
    if (n == 0u) {
        return 0u;
    }
    if (n > 32u) {
        br->overflow = 1;
        return 0u;
    }
    uint32_t val = 0u;
    for (uint32_t i = 0u; i < n; i++) {
        val = (val << 1) | rbsp_read_bit(br);
    }
    return val;
}

static uint32_t rbsp_read_ue(struct H264RbspReader *br) {
    uint32_t zeros = 0u;
    while (!br->overflow) {
        uint32_t b = rbsp_read_bit(br);
        if (b != 0u) {
            break;
        }
        zeros++;
        if (zeros > 31u) {
            br->overflow = 1;
            return 0u;
        }
    }
    if (br->overflow || zeros == 0u) {
        return 0u;
    }
    uint64_t base = (1ULL << zeros) - 1ULL;
    uint64_t suffix = (uint64_t)rbsp_read_bits(br, zeros);
    uint64_t res = base + suffix;
    if (res > 0xfffffffeULL) {
        br->overflow = 1;
        return 0u;
    }
    return (uint32_t)res;
}

static int32_t rbsp_read_se(struct H264RbspReader *br) {
    uint32_t code = rbsp_read_ue(br);
    if (br->overflow || code == 0u) {
        return 0;
    }
    uint32_t mag = (code >> 1) + (code & 1u);
    if (code & 1u) {
        return (mag > 0x7fffffffu) ? 0x7fffffff : (int32_t)mag;
    }
    if (mag > 0x7fffffffu) {
        return -2147483647 - 1;
    }
    return -(int32_t)mag;
}

static int32_t clamp_i64_to_i32(int64_t v) {
    if (v > 2147483647LL) return 2147483647;
    if (v < -2147483648LL) return -2147483647 - 1;
    return (int32_t)v;
}

void nvdec_h264_core_init(struct NvdecH264Core *core) {
    if (!core) {
        return;
    }
    memset(core, 0, sizeof(*core));
    core->active_sps_id = -1;
    core->active_pps_id = -1;
    core->max_long_term_frame_idx = -1;
}

void nvdec_h264_core_reset_dpb(struct NvdecH264Core *core) {
    if (!core) {
        return;
    }
    memset(core->dpb, 0, sizeof(core->dpb));
    core->max_long_term_frame_idx = -1;
    core->prev_poc_msb = 0;
    core->prev_poc_lsb = 0;
    core->prev_frame_num = 0u;
    core->prev_frame_num_offset = 0u;
    core->prev_ref_has_mmco5 = 0u;
    core->have_prev_frame = 0u;
}

static size_t find_annexb_start_code(const uint8_t *buf, size_t len, size_t start, size_t *sc_len) {
    for (size_t i = start; i + 3u <= len; i++) {
        if (buf[i] == 0u && buf[i + 1u] == 0u) {
            if (buf[i + 2u] == 1u) {
                *sc_len = 3u;
                return i;
            }
            if (i + 4u <= len && buf[i + 2u] == 0u && buf[i + 3u] == 1u) {
                *sc_len = 4u;
                return i;
            }
        }
    }
    *sc_len = 0u;
    return len;
}

int nvdec_h264_split_nalus(const uint8_t *buf,
                           size_t len,
                           uint32_t nal_length_size,
                           struct NvdecH264Nalu *out_nalus,
                           size_t max_nalus,
                           size_t *out_count) {
    if (!buf || !out_nalus || max_nalus == 0u || !out_count) {
        return -1;
    }
    *out_count = 0u;
    if (len == 0u) {
        return -2;
    }

    if (nal_length_size == 0u) {
        size_t count = 0u;
        size_t sc_len = 0u;
        size_t pos = find_annexb_start_code(buf, len, 0u, &sc_len);
        while (pos < len && count < max_nalus) {
            size_t data_start = pos + sc_len;
            size_t next_sc_len = 0u;
            size_t next_pos = find_annexb_start_code(buf, len, data_start, &next_sc_len);
            /* Trim trailing zero bytes before next 3-byte start code if >4 zeros */
            size_t data_end = next_pos;
            if (next_pos < len) {
                while (data_end > data_start + 1u && buf[data_end - 1u] == 0u) {
                    data_end--;
                }
            }
            if (data_start < data_end) {
                uint8_t hdr = buf[data_start];
                if ((hdr & 0x80u) == 0u) { /* forbidden_zero_bit == 0 */
                    out_nalus[count].data = buf + data_start;
                    out_nalus[count].size = data_end - data_start;
                    out_nalus[count].offset_from_base = (uint32_t)pos;
                    out_nalus[count].nal_ref_idc = (hdr >> 5) & 0x3u;
                    out_nalus[count].nal_unit_type = hdr & 0x1fu;
                    count++;
                }
            }
            pos = next_pos;
            sc_len = next_sc_len;
        }
        *out_count = count;
        return (count > 0u) ? 0 : -3;
    }

    if (nal_length_size != 1u && nal_length_size != 2u &&
        nal_length_size != 3u && nal_length_size != 4u) {
        return -4;
    }

    size_t count = 0u;
    size_t pos = 0u;
    while (pos < len) {
        if (len - pos < nal_length_size) {
            return -5; /* Truncated length field */
        }
        uint32_t nalu_len = 0u;
        for (uint32_t b = 0u; b < nal_length_size; b++) {
            nalu_len = (nalu_len << 8) | (uint32_t)buf[pos + b];
        }
        pos += nal_length_size;
        if (nalu_len > len - pos) {
            return -6; /* Truncated NALU payload */
        }
        if (nalu_len > 0u) {
            uint8_t hdr = buf[pos];
            if ((hdr & 0x80u) != 0u) {
                return -7; /* Invalid forbidden_zero_bit */
            }
            if (count >= max_nalus) {
                break;
            }
            out_nalus[count].data = buf + pos;
            out_nalus[count].size = nalu_len;
            out_nalus[count].offset_from_base = (uint32_t)(pos - nal_length_size);
            out_nalus[count].nal_ref_idc = (hdr >> 5) & 0x3u;
            out_nalus[count].nal_unit_type = hdr & 0x1fu;
            count++;
        }
        pos += nalu_len;
    }
    *out_count = count;
    return (count > 0u) ? 0 : -3;
}

static int parse_h264_scaling_list(struct H264RbspReader *br,
                                   uint8_t *out_zz,
                                   uint32_t size,
                                   uint8_t *out_use_default) {
    int32_t last_scale = 8;
    int32_t next_scale = 8;
    *out_use_default = 0u;
    for (uint32_t j = 0u; j < size; j++) {
        if (next_scale != 0) {
            int32_t delta_scale = rbsp_read_se(br);
            if (br->overflow || delta_scale < -128 || delta_scale > 127) {
                return -1;
            }
            next_scale = (last_scale + delta_scale + 256) % 256;
            if (j == 0u && next_scale == 0) {
                *out_use_default = 1u;
            }
        }
        out_zz[j] = (uint8_t)((next_scale == 0) ? last_scale : next_scale);
        last_scale = (int32_t)out_zz[j];
    }
    return br->overflow ? -1 : 0;
}

static void skip_h264_hrd_parameters(struct H264RbspReader *br) {
    uint32_t cpb_cnt_minus1 = rbsp_read_ue(br);
    if (br->overflow || cpb_cnt_minus1 > 31u) {
        br->overflow = 1;
        return;
    }
    (void)rbsp_read_bits(br, 8u); /* bit_rate_scale(4) + cpb_size_scale(4) */
    for (uint32_t i = 0u; i <= cpb_cnt_minus1 && !br->overflow; i++) {
        (void)rbsp_read_ue(br);
        (void)rbsp_read_ue(br);
        (void)rbsp_read_bits(br, 1u);
    }
    (void)rbsp_read_bits(br, 20u); /* 4 x 5-bit delay/time lengths */
}

int nvdec_h264_core_parse_sps(struct NvdecH264Core *core,
                              const uint8_t *nalu_data,
                              size_t nalu_size) {
    if (!core || !nalu_data || nalu_size < 4u) {
        return -1;
    }
    if ((nalu_data[0] & 0x80u) != 0u || (nalu_data[0] & 0x1fu) != 7u) {
        return -2;
    }

    struct H264RbspReader br;
    rbsp_init(&br, nalu_data + 1u, nalu_size - 1u);

    struct NvdecH264Sps parsed;
    memset(&parsed, 0, sizeof(parsed));
    parsed.profile_idc = (uint8_t)rbsp_read_bits(&br, 8u);
    parsed.constraint_flags = (uint8_t)rbsp_read_bits(&br, 8u);
    parsed.level_idc = (uint8_t)rbsp_read_bits(&br, 8u);
    uint32_t sps_id = rbsp_read_ue(&br);
    if (br.overflow || sps_id >= NVDEC_H264_MAX_SPS) {
        return -3;
    }
    parsed.sps_id = (uint8_t)sps_id;
    parsed.chroma_format_idc = 1u;

    if (parsed.profile_idc == 100u || parsed.profile_idc == 110u ||
        parsed.profile_idc == 122u || parsed.profile_idc == 244u ||
        parsed.profile_idc == 44u  || parsed.profile_idc == 83u  ||
        parsed.profile_idc == 86u  || parsed.profile_idc == 118u ||
        parsed.profile_idc == 128u || parsed.profile_idc == 138u ||
        parsed.profile_idc == 139u || parsed.profile_idc == 134u) {
        uint32_t cfi = rbsp_read_ue(&br);
        if (br.overflow || cfi > 3u) return -4;
        parsed.chroma_format_idc = (uint8_t)cfi;
        if (parsed.chroma_format_idc == 3u) {
            parsed.separate_colour_plane_flag = (uint8_t)rbsp_read_bits(&br, 1u);
        }
        uint32_t bdy = rbsp_read_ue(&br);
        uint32_t bdc = rbsp_read_ue(&br);
        if (br.overflow || bdy > 6u || bdc > 6u) return -4;
        parsed.bit_depth_luma_minus8 = (uint8_t)bdy;
        parsed.bit_depth_chroma_minus8 = (uint8_t)bdc;
        parsed.qpprime_y_zero_transform_bypass_flag = (uint8_t)rbsp_read_bits(&br, 1u);
        parsed.seq_scaling_matrix_present_flag = (uint8_t)rbsp_read_bits(&br, 1u);
        if (parsed.seq_scaling_matrix_present_flag) {
            uint32_t lists = (parsed.chroma_format_idc != 3u) ? 8u : 12u;
            for (uint32_t i = 0u; i < lists; i++) {
                if (rbsp_read_bits(&br, 1u)) {
                    parsed.seq_scaling_list_present_mask |= (uint16_t)(1u << i);
                    uint8_t use_def = 0u;
                    int rc = (i < 6u)
                        ? parse_h264_scaling_list(&br, parsed.scaling_list_4x4[i], 16u, &use_def)
                        : parse_h264_scaling_list(&br, parsed.scaling_list_8x8[i - 6u], 64u, &use_def);
                    if (rc != 0) return -5;
                    if (use_def) {
                        parsed.seq_use_default_scaling_mask |= (uint16_t)(1u << i);
                    }
                }
            }
        }
    }

    uint32_t log2_fn = rbsp_read_ue(&br);
    uint32_t poc_type = rbsp_read_ue(&br);
    if (br.overflow || log2_fn > 12u || poc_type > 2u) {
        return -6;
    }
    parsed.log2_max_frame_num_minus4 = (uint8_t)log2_fn;
    parsed.pic_order_cnt_type = (uint8_t)poc_type;

    if (poc_type == 0u) {
        uint32_t log2_poc = rbsp_read_ue(&br);
        if (br.overflow || log2_poc > 12u) return -6;
        parsed.log2_max_pic_order_cnt_lsb_minus4 = (uint8_t)log2_poc;
    } else if (poc_type == 1u) {
        parsed.delta_pic_order_always_zero_flag = (uint8_t)rbsp_read_bits(&br, 1u);
        parsed.offset_for_non_ref_pic = rbsp_read_se(&br);
        parsed.offset_for_top_to_bottom_field = rbsp_read_se(&br);
        uint32_t cycle = rbsp_read_ue(&br);
        if (br.overflow || cycle > 255u) return -6;
        parsed.num_ref_frames_in_pic_order_cnt_cycle = cycle;
        for (uint32_t i = 0u; i < cycle; i++) {
            parsed.offset_for_ref_frame[i] = rbsp_read_se(&br);
            if (br.overflow) return -6;
        }
    }

    parsed.max_num_ref_frames = rbsp_read_ue(&br);
    if (br.overflow || parsed.max_num_ref_frames > 16u) {
        return -7;
    }
    parsed.gaps_in_frame_num_value_allowed_flag = (uint8_t)rbsp_read_bits(&br, 1u);
    uint32_t w_mbs_minus1 = rbsp_read_ue(&br);
    uint32_t h_map_minus1 = rbsp_read_ue(&br);
    if (br.overflow || w_mbs_minus1 > 1023u || h_map_minus1 > 1023u) {
        return -7;
    }
    parsed.pic_width_in_mbs = w_mbs_minus1 + 1u;
    parsed.pic_height_in_map_units = h_map_minus1 + 1u;
    parsed.frame_mbs_only_flag = (uint8_t)rbsp_read_bits(&br, 1u);
    if (!parsed.frame_mbs_only_flag) {
        parsed.mb_adaptive_frame_field_flag = (uint8_t)rbsp_read_bits(&br, 1u);
    }
    parsed.direct_8x8_inference_flag = (uint8_t)rbsp_read_bits(&br, 1u);

    uint32_t crop_l = 0u, crop_r = 0u, crop_t = 0u, crop_b = 0u;
    if (rbsp_read_bits(&br, 1u)) {
        crop_l = rbsp_read_ue(&br);
        crop_r = rbsp_read_ue(&br);
        crop_t = rbsp_read_ue(&br);
        crop_b = rbsp_read_ue(&br);
        if (br.overflow) return -8;
    }

    uint32_t chroma_array_type = parsed.separate_colour_plane_flag ? 0u : parsed.chroma_format_idc;
    uint32_t sub_x = (chroma_array_type == 1u || chroma_array_type == 2u) ? 2u : 1u;
    uint32_t sub_y = (chroma_array_type == 1u) ? 2u : 1u;
    uint32_t frame_h_mbs = (2u - parsed.frame_mbs_only_flag) * parsed.pic_height_in_map_units;
    uint32_t coded_w = parsed.pic_width_in_mbs * 16u;
    uint32_t coded_h = frame_h_mbs * 16u;
    uint64_t crop_x = (uint64_t)(crop_l + crop_r) * sub_x;
    uint64_t crop_y = (uint64_t)(crop_t + crop_b) * sub_y * (2u - parsed.frame_mbs_only_flag);
    if (crop_x >= coded_w || crop_y >= coded_h) {
        return -8;
    }
    parsed.width = coded_w - (uint32_t)crop_x;
    parsed.height = coded_h - (uint32_t)crop_y;

    /* Default reorder / DPB buffering limits (ITU-T H.264 Annex E.2.1) */
    uint32_t def_buf = parsed.max_num_ref_frames ? parsed.max_num_ref_frames : 1u;
    if (def_buf > 16u) def_buf = 16u;
    parsed.max_dec_frame_buffering = def_buf;
    const int constraint_set3 = (parsed.constraint_flags & (1u << 4)) != 0u; /* bit 4 in byte = constraint_set3_flag */
    if (parsed.pic_order_cnt_type == 2u || parsed.profile_idc == 66u ||
        ((parsed.profile_idc == 44u || parsed.profile_idc == 86u ||
          parsed.profile_idc == 100u || parsed.profile_idc == 110u ||
          parsed.profile_idc == 122u || parsed.profile_idc == 244u) && constraint_set3)) {
        parsed.max_num_reorder_frames = 0u;
    } else {
        parsed.max_num_reorder_frames = def_buf;
    }

    /* Optional VUI parameters (for exact max_num_reorder_frames / max_dec_frame_buffering) */
    if (!br.overflow && rbsp_more_data(&br) && rbsp_read_bits(&br, 1u)) {
        if (rbsp_read_bits(&br, 1u)) { /* aspect_ratio_info_present_flag */
            uint32_t ar_idc = rbsp_read_bits(&br, 8u);
            if (ar_idc == 255u) (void)rbsp_read_bits(&br, 32u);
        }
        if (rbsp_read_bits(&br, 1u)) (void)rbsp_read_bits(&br, 1u); /* overscan */
        if (rbsp_read_bits(&br, 1u)) { /* video_signal_type */
            (void)rbsp_read_bits(&br, 4u);
            if (rbsp_read_bits(&br, 1u)) (void)rbsp_read_bits(&br, 24u);
        }
        if (rbsp_read_bits(&br, 1u)) { /* chroma_loc_info */
            (void)rbsp_read_ue(&br);
            (void)rbsp_read_ue(&br);
        }
        if (rbsp_read_bits(&br, 1u)) { /* timing_info */
            (void)rbsp_read_bits(&br, 32u);
            (void)rbsp_read_bits(&br, 32u);
            (void)rbsp_read_bits(&br, 1u);
        }
        uint32_t nal_hrd = rbsp_read_bits(&br, 1u);
        if (nal_hrd) skip_h264_hrd_parameters(&br);
        uint32_t vcl_hrd = rbsp_read_bits(&br, 1u);
        if (vcl_hrd) skip_h264_hrd_parameters(&br);
        if (nal_hrd || vcl_hrd) (void)rbsp_read_bits(&br, 1u);
        (void)rbsp_read_bits(&br, 1u); /* pic_struct_present_flag */
        if (!br.overflow && rbsp_read_bits(&br, 1u)) { /* bitstream_restriction_flag */
            (void)rbsp_read_bits(&br, 1u);
            (void)rbsp_read_ue(&br);
            (void)rbsp_read_ue(&br);
            (void)rbsp_read_ue(&br);
            (void)rbsp_read_ue(&br);
            uint32_t reorder = rbsp_read_ue(&br);
            uint32_t dec_buf = rbsp_read_ue(&br);
            if (!br.overflow && reorder <= 16u && dec_buf <= 16u) {
                parsed.vui_restriction_present = 1u;
                parsed.max_num_reorder_frames = reorder;
                if (dec_buf >= parsed.max_num_ref_frames && dec_buf > 0u) {
                    parsed.max_dec_frame_buffering = dec_buf;
                }
            }
        }
    }

    parsed.valid = 1u;
    core->sps[sps_id] = parsed;
    if (core->active_sps_id < 0) {
        core->active_sps_id = (int32_t)sps_id;
    }
    return 0;
}

int nvdec_h264_core_parse_pps(struct NvdecH264Core *core,
                              const uint8_t *nalu_data,
                              size_t nalu_size) {
    if (!core || !nalu_data || nalu_size < 2u) {
        return -1;
    }
    if ((nalu_data[0] & 0x80u) != 0u || (nalu_data[0] & 0x1fu) != 8u) {
        return -2;
    }

    struct H264RbspReader br;
    rbsp_init(&br, nalu_data + 1u, nalu_size - 1u);

    struct NvdecH264Pps parsed;
    memset(&parsed, 0, sizeof(parsed));
    uint32_t pps_id = rbsp_read_ue(&br);
    uint32_t sps_id = rbsp_read_ue(&br);
    if (br.overflow || pps_id >= NVDEC_H264_MAX_PPS || sps_id >= NVDEC_H264_MAX_SPS) {
        return -3;
    }
    parsed.pps_id = (uint8_t)pps_id;
    parsed.sps_id = (uint8_t)sps_id;
    parsed.entropy_coding_mode_flag = (uint8_t)rbsp_read_bits(&br, 1u);
    parsed.bottom_field_pic_order_in_frame_present_flag = (uint8_t)rbsp_read_bits(&br, 1u);
    uint32_t num_slice_groups_minus1 = rbsp_read_ue(&br);
    if (br.overflow || num_slice_groups_minus1 > 0u) {
        return -4; /* FMO not supported by NVDEC hardware */
    }

    uint32_t l0_def = rbsp_read_ue(&br);
    uint32_t l1_def = rbsp_read_ue(&br);
    if (br.overflow || l0_def > 31u || l1_def > 31u) {
        return -5;
    }
    parsed.num_ref_idx_l0_default_active_minus1 = (uint8_t)l0_def;
    parsed.num_ref_idx_l1_default_active_minus1 = (uint8_t)l1_def;
    parsed.weighted_pred_flag = (uint8_t)rbsp_read_bits(&br, 1u);
    parsed.weighted_bipred_idc = (uint8_t)rbsp_read_bits(&br, 2u);
    if (parsed.weighted_bipred_idc > 2u) {
        return -5;
    }

    int32_t init_qp = rbsp_read_se(&br);
    int32_t init_qs = rbsp_read_se(&br);
    int32_t cqp_off = rbsp_read_se(&br);
    (void)init_qs;
    if (br.overflow || init_qp < -62 || init_qp > 25 || cqp_off < -12 || cqp_off > 12) {
        return -6;
    }
    parsed.pic_init_qp_minus26 = (int8_t)init_qp;
    parsed.chroma_qp_index_offset = (int8_t)cqp_off;
    parsed.second_chroma_qp_index_offset = (int8_t)cqp_off;
    parsed.deblocking_filter_control_present_flag = (uint8_t)rbsp_read_bits(&br, 1u);
    parsed.constrained_intra_pred_flag = (uint8_t)rbsp_read_bits(&br, 1u);
    parsed.redundant_pic_cnt_present_flag = (uint8_t)rbsp_read_bits(&br, 1u);
    if (br.overflow) {
        return -6;
    }

    if (rbsp_more_data(&br)) {
        parsed.transform_8x8_mode_flag = (uint8_t)rbsp_read_bits(&br, 1u);
        parsed.pic_scaling_matrix_present_flag = (uint8_t)rbsp_read_bits(&br, 1u);
        if (parsed.pic_scaling_matrix_present_flag) {
            uint32_t cfi = core->sps[sps_id].valid ? core->sps[sps_id].chroma_format_idc : 1u;
            uint32_t extra_8x8 = parsed.transform_8x8_mode_flag ? ((cfi != 3u) ? 2u : 6u) : 0u;
            uint32_t cnt = 6u + extra_8x8;
            for (uint32_t i = 0u; i < cnt; i++) {
                if (rbsp_read_bits(&br, 1u)) {
                    parsed.pic_scaling_list_present_mask |= (uint16_t)(1u << i);
                    uint8_t use_def = 0u;
                    int rc = (i < 6u)
                        ? parse_h264_scaling_list(&br, parsed.scaling_list_4x4[i], 16u, &use_def)
                        : parse_h264_scaling_list(&br, parsed.scaling_list_8x8[i - 6u], 64u, &use_def);
                    if (rc != 0) return -7;
                    if (use_def) {
                        parsed.pic_use_default_scaling_mask |= (uint16_t)(1u << i);
                    }
                }
            }
        }
        int32_t scqp = rbsp_read_se(&br);
        if (br.overflow || scqp < -12 || scqp > 12) {
            return -7;
        }
        parsed.second_chroma_qp_index_offset = (int8_t)scqp;
    }

    parsed.valid = 1u;
    core->pps[pps_id] = parsed;
    if (core->active_pps_id < 0) {
        core->active_pps_id = (int32_t)pps_id;
    }
    return 0;
}

int nvdec_h264_core_parse_avcc(struct NvdecH264Core *core,
                               const uint8_t *extradata,
                               size_t extradata_len) {
    if (!core || !extradata || extradata_len < 7u) {
        return -1;
    }
    if (extradata[0] != 1u) {
        return -2; /* configurationVersion must be 1 */
    }
    uint32_t nal_len_size = (uint32_t)(extradata[4] & 0x03u) + 1u;
    uint32_t num_sps = (uint32_t)(extradata[5] & 0x1fu);
    size_t pos = 6u;
    uint32_t parsed_sps = 0u;

    for (uint32_t i = 0u; i < num_sps; i++) {
        if (extradata_len - pos < 2u) return -3;
        uint32_t slen = ((uint32_t)extradata[pos] << 8) | (uint32_t)extradata[pos + 1u];
        pos += 2u;
        if (slen == 0u || slen > extradata_len - pos) return -3;
        if (nvdec_h264_core_parse_sps(core, extradata + pos, slen) != 0) return -4;
        parsed_sps++;
        pos += slen;
    }

    if (extradata_len - pos < 1u) return -5;
    uint32_t num_pps = (uint32_t)extradata[pos++];
    uint32_t parsed_pps = 0u;
    for (uint32_t i = 0u; i < num_pps; i++) {
        if (extradata_len - pos < 2u) return -5;
        uint32_t plen = ((uint32_t)extradata[pos] << 8) | (uint32_t)extradata[pos + 1u];
        pos += 2u;
        if (plen == 0u || plen > extradata_len - pos) return -5;
        if (nvdec_h264_core_parse_pps(core, extradata + pos, plen) != 0) return -6;
        parsed_pps++;
        pos += plen;
    }

    if (parsed_sps == 0u || parsed_pps == 0u) {
        return -7;
    }
    core->nal_length_size = nal_len_size;
    return 0;
}

/*
 * ITU-T H.264 Table 7-2 scaling matrix derivation (Fall-back rules A and B),
 * converting zig-zag scaling lists into raster-order WeightScale[6][16] & WeightScale8x8[2][64].
 */
static void derive_h264_scaling_lists(const struct NvdecH264Sps *sps,
                                      const struct NvdecH264Pps *pps,
                                      uint8_t out_4x4[6][16],
                                      uint8_t out_8x8[2][64]) {
    uint8_t sps_4x4[6][16];
    uint8_t sps_8x8[6][64];
    uint8_t final_4x4[6][16];
    uint8_t final_8x8[6][64];

    if (sps->seq_scaling_matrix_present_flag) {
        for (uint32_t i = 0u; i < 6u; i++) {
            if (sps->seq_scaling_list_present_mask & (1u << i)) {
                if (sps->seq_use_default_scaling_mask & (1u << i)) {
                    memcpy(sps_4x4[i], (i < 3u) ? kH264Default4x4Intra : kH264Default4x4Inter, 16u);
                } else {
                    memcpy(sps_4x4[i], sps->scaling_list_4x4[i], 16u);
                }
            } else { /* Fall-back rule A */
                if (i == 0u)      memcpy(sps_4x4[i], kH264Default4x4Intra, 16u);
                else if (i == 3u) memcpy(sps_4x4[i], kH264Default4x4Inter, 16u);
                else              memcpy(sps_4x4[i], sps_4x4[i - 1u], 16u);
            }
        }
        uint32_t n8 = (sps->chroma_format_idc != 3u) ? 2u : 6u;
        for (uint32_t j = 0u; j < n8; j++) {
            uint32_t i = j + 6u;
            if (sps->seq_scaling_list_present_mask & (1u << i)) {
                if (sps->seq_use_default_scaling_mask & (1u << i)) {
                    memcpy(sps_8x8[j], ((j & 1u) == 0u) ? kH264Default8x8Intra : kH264Default8x8Inter, 64u);
                } else {
                    memcpy(sps_8x8[j], sps->scaling_list_8x8[j], 64u);
                }
            } else { /* Fall-back rule A */
                if (j == 0u)      memcpy(sps_8x8[j], kH264Default8x8Intra, 64u);
                else if (j == 1u) memcpy(sps_8x8[j], kH264Default8x8Inter, 64u);
                else              memcpy(sps_8x8[j], sps_8x8[j - 2u], 64u);
            }
        }
    } else {
        memset(sps_4x4, 16, sizeof(sps_4x4));
        memset(sps_8x8, 16, sizeof(sps_8x8));
    }

    if (pps->pic_scaling_matrix_present_flag) {
        for (uint32_t i = 0u; i < 6u; i++) {
            if (pps->pic_scaling_list_present_mask & (1u << i)) {
                if (pps->pic_use_default_scaling_mask & (1u << i)) {
                    memcpy(final_4x4[i], (i < 3u) ? kH264Default4x4Intra : kH264Default4x4Inter, 16u);
                } else {
                    memcpy(final_4x4[i], pps->scaling_list_4x4[i], 16u);
                }
            } else if (sps->seq_scaling_matrix_present_flag) { /* Fall-back rule B */
                if (i == 0u || i == 3u) memcpy(final_4x4[i], sps_4x4[i], 16u);
                else                    memcpy(final_4x4[i], final_4x4[i - 1u], 16u);
            } else { /* Fall-back rule A */
                if (i == 0u)      memcpy(final_4x4[i], kH264Default4x4Intra, 16u);
                else if (i == 3u) memcpy(final_4x4[i], kH264Default4x4Inter, 16u);
                else              memcpy(final_4x4[i], final_4x4[i - 1u], 16u);
            }
        }
        if (pps->transform_8x8_mode_flag) {
            uint32_t n8 = (sps->chroma_format_idc != 3u) ? 2u : 6u;
            for (uint32_t j = 0u; j < n8; j++) {
                uint32_t i = j + 6u;
                if (pps->pic_scaling_list_present_mask & (1u << i)) {
                    if (pps->pic_use_default_scaling_mask & (1u << i)) {
                        memcpy(final_8x8[j], ((j & 1u) == 0u) ? kH264Default8x8Intra : kH264Default8x8Inter, 64u);
                    } else {
                        memcpy(final_8x8[j], pps->scaling_list_8x8[j], 64u);
                    }
                } else if (sps->seq_scaling_matrix_present_flag) { /* Fall-back rule B */
                    if (j == 0u || j == 1u) memcpy(final_8x8[j], sps_8x8[j], 64u);
                    else                    memcpy(final_8x8[j], final_8x8[j - 2u], 64u);
                } else { /* Fall-back rule A */
                    if (j == 0u)      memcpy(final_8x8[j], kH264Default8x8Intra, 64u);
                    else if (j == 1u) memcpy(final_8x8[j], kH264Default8x8Inter, 64u);
                    else              memcpy(final_8x8[j], final_8x8[j - 2u], 64u);
                }
            }
        } else {
            memcpy(final_8x8, sps_8x8, sizeof(final_8x8));
        }
    } else {
        memcpy(final_4x4, sps_4x4, sizeof(final_4x4));
        memcpy(final_8x8, sps_8x8, sizeof(final_8x8));
    }

    /* Convert zig-zag -> raster scan order expected by nvdec_h264_pic_s */
    for (uint32_t i = 0u; i < 6u; i++) {
        for (uint32_t j = 0u; j < 16u; j++) {
            out_4x4[i][kH264ZigZag4x4[j]] = final_4x4[i][j];
        }
    }
    for (uint32_t i = 0u; i < 2u; i++) {
        for (uint32_t j = 0u; j < 64u; j++) {
            out_8x8[i][kH264ZigZag8x8[j]] = final_8x8[i][j];
        }
    }
}

static int parse_rplm(struct H264RbspReader *br,
                      uint8_t *out_flag,
                      struct NvdecH264RplmOp *out_ops,
                      uint8_t *out_count) {
    *out_flag = (uint8_t)rbsp_read_bits(br, 1u);
    *out_count = 0u;
    if (!*out_flag) {
        return br->overflow ? -1 : 0;
    }
    for (uint32_t i = 0u; i < NVDEC_H264_MAX_RPLM_OPS; i++) {
        uint32_t idc = rbsp_read_ue(br);
        if (br->overflow || idc > 3u) {
            return -1;
        }
        if (idc == 3u) {
            return 0;
        }
        uint32_t param = rbsp_read_ue(br);
        if (br->overflow) {
            return -1;
        }
        out_ops[*out_count].idc = (uint8_t)idc;
        out_ops[*out_count].param = param;
        (*out_count)++;
    }
    return -1; /* Missing terminating idc == 3 */
}

static int skip_pred_weight_table(struct H264RbspReader *br,
                                  const struct NvdecH264Sps *sps,
                                  const struct NvdecH264SliceHeader *sh) {
    uint32_t luma_denom = rbsp_read_ue(br);
    if (br->overflow || luma_denom > 7u) return -1;
    uint32_t chroma_array = sps->separate_colour_plane_flag ? 0u : sps->chroma_format_idc;
    if (chroma_array != 0u) {
        uint32_t chroma_denom = rbsp_read_ue(br);
        if (br->overflow || chroma_denom > 7u) return -1;
    }
    for (uint32_t i = 0u; i <= sh->num_ref_idx_l0_active_minus1; i++) {
        if (rbsp_read_bits(br, 1u)) {
            (void)rbsp_read_se(br);
            (void)rbsp_read_se(br);
        }
        if (chroma_array != 0u && rbsp_read_bits(br, 1u)) {
            (void)rbsp_read_se(br); (void)rbsp_read_se(br);
            (void)rbsp_read_se(br); (void)rbsp_read_se(br);
        }
        if (br->overflow) return -1;
    }
    if (sh->slice_type == NVDEC_H264_SLICE_B) {
        for (uint32_t i = 0u; i <= sh->num_ref_idx_l1_active_minus1; i++) {
            if (rbsp_read_bits(br, 1u)) {
                (void)rbsp_read_se(br);
                (void)rbsp_read_se(br);
            }
            if (chroma_array != 0u && rbsp_read_bits(br, 1u)) {
                (void)rbsp_read_se(br); (void)rbsp_read_se(br);
                (void)rbsp_read_se(br); (void)rbsp_read_se(br);
            }
            if (br->overflow) return -1;
        }
    }
    return 0;
}

static int parse_h264_slice_header(const struct NvdecH264Core *core,
                                   const struct NvdecH264Nalu *nalu,
                                   struct NvdecH264SliceHeader *out,
                                   const struct NvdecH264Sps **out_sps,
                                   const struct NvdecH264Pps **out_pps) {
    if (nalu->size < 2u) {
        return -1;
    }
    struct H264RbspReader br;
    rbsp_init(&br, nalu->data + 1u, nalu->size - 1u);

    memset(out, 0, sizeof(*out));
    out->is_idr = (nalu->nal_unit_type == 5u) ? 1u : 0u;
    out->nal_ref_idc = nalu->nal_ref_idc;

    out->first_mb_in_slice = rbsp_read_ue(&br);
    out->raw_slice_type = rbsp_read_ue(&br);
    if (br.overflow || out->raw_slice_type > 9u) {
        return -2;
    }
    out->slice_type = out->raw_slice_type % 5u;

    uint32_t pps_id = rbsp_read_ue(&br);
    if (br.overflow || pps_id >= NVDEC_H264_MAX_PPS || !core->pps[pps_id].valid) {
        return -3;
    }
    const struct NvdecH264Pps *pps = &core->pps[pps_id];
    if (pps->sps_id >= NVDEC_H264_MAX_SPS || !core->sps[pps->sps_id].valid) {
        return -4;
    }
    const struct NvdecH264Sps *sps = &core->sps[pps->sps_id];
    out->pps_id = pps_id;

    if (sps->separate_colour_plane_flag) {
        (void)rbsp_read_bits(&br, 2u);
    }
    out->frame_num = rbsp_read_bits(&br, (uint32_t)sps->log2_max_frame_num_minus4 + 4u);
    if (!sps->frame_mbs_only_flag) {
        out->field_pic_flag = (uint8_t)rbsp_read_bits(&br, 1u);
        if (out->field_pic_flag) {
            out->bottom_field_flag = (uint8_t)rbsp_read_bits(&br, 1u);
        }
    }
    if (out->is_idr) {
        out->idr_pic_id = rbsp_read_ue(&br);
    }
    if (br.overflow) {
        return -5;
    }

    if (sps->pic_order_cnt_type == 0u) {
        out->pic_order_cnt_lsb =
            rbsp_read_bits(&br, (uint32_t)sps->log2_max_pic_order_cnt_lsb_minus4 + 4u);
        if (pps->bottom_field_pic_order_in_frame_present_flag && !out->field_pic_flag) {
            out->delta_pic_order_cnt_bottom = rbsp_read_se(&br);
        }
    } else if (sps->pic_order_cnt_type == 1u && !sps->delta_pic_order_always_zero_flag) {
        out->delta_pic_order_cnt[0] = rbsp_read_se(&br);
        if (pps->bottom_field_pic_order_in_frame_present_flag && !out->field_pic_flag) {
            out->delta_pic_order_cnt[1] = rbsp_read_se(&br);
        }
    }
    if (pps->redundant_pic_cnt_present_flag) {
        out->redundant_pic_cnt = rbsp_read_ue(&br);
        if (out->redundant_pic_cnt > 127u) return -5;
    }
    if (br.overflow) {
        return -5;
    }

    if (out->slice_type == NVDEC_H264_SLICE_B) {
        out->direct_spatial_mv_pred_flag = (uint8_t)rbsp_read_bits(&br, 1u);
    }

    out->num_ref_idx_l0_active_minus1 = pps->num_ref_idx_l0_default_active_minus1;
    out->num_ref_idx_l1_active_minus1 = pps->num_ref_idx_l1_default_active_minus1;
    if (out->slice_type == NVDEC_H264_SLICE_P ||
        out->slice_type == NVDEC_H264_SLICE_SP ||
        out->slice_type == NVDEC_H264_SLICE_B) {
        out->num_ref_idx_active_override_flag = (uint8_t)rbsp_read_bits(&br, 1u);
        if (out->num_ref_idx_active_override_flag) {
            out->num_ref_idx_l0_active_minus1 = rbsp_read_ue(&br);
            if (out->slice_type == NVDEC_H264_SLICE_B) {
                out->num_ref_idx_l1_active_minus1 = rbsp_read_ue(&br);
            }
            if (br.overflow || out->num_ref_idx_l0_active_minus1 > 31u ||
                out->num_ref_idx_l1_active_minus1 > 31u) {
                return -6;
            }
        }
    }

    /* ref_pic_list_modification() */
    if (out->slice_type != NVDEC_H264_SLICE_I && out->slice_type != NVDEC_H264_SLICE_SI) {
        if (parse_rplm(&br, &out->ref_pic_list_modification_flag_l0,
                       out->rplm_l0, &out->rplm_l0_count) != 0) {
            return -7;
        }
    }
    if (out->slice_type == NVDEC_H264_SLICE_B) {
        if (parse_rplm(&br, &out->ref_pic_list_modification_flag_l1,
                       out->rplm_l1, &out->rplm_l1_count) != 0) {
            return -7;
        }
    }

    /* pred_weight_table() */
    if ((pps->weighted_pred_flag &&
         (out->slice_type == NVDEC_H264_SLICE_P || out->slice_type == NVDEC_H264_SLICE_SP)) ||
        (pps->weighted_bipred_idc == 1u && out->slice_type == NVDEC_H264_SLICE_B)) {
        if (skip_pred_weight_table(&br, sps, out) != 0) {
            return -8;
        }
    }

    /* dec_ref_pic_marking() */
    if (out->nal_ref_idc != 0u) {
        if (out->is_idr) {
            out->no_output_of_prior_pics_flag = (uint8_t)rbsp_read_bits(&br, 1u);
            out->long_term_reference_flag = (uint8_t)rbsp_read_bits(&br, 1u);
            if (br.overflow) return -9;
        } else {
            out->adaptive_ref_pic_marking_mode_flag = (uint8_t)rbsp_read_bits(&br, 1u);
            if (br.overflow) return -9;
            if (out->adaptive_ref_pic_marking_mode_flag) {
                int saw_end = 0;
                for (uint32_t i = 0u; i < NVDEC_H264_MAX_MMCO_OPS; i++) {
                    uint32_t op = rbsp_read_ue(&br);
                    if (br.overflow || op > 6u) return -9;
                    if (op == 0u) {
                        saw_end = 1;
                        break;
                    }
                    struct NvdecH264MmcoOp m = { (uint8_t)op, 0u, 0u };
                    if (op == 1u || op == 3u) {
                        m.arg0 = rbsp_read_ue(&br);
                    }
                    if (op == 2u) {
                        m.arg0 = rbsp_read_ue(&br);
                    }
                    if (op == 3u) {
                        m.arg1 = rbsp_read_ue(&br);
                        if (m.arg1 > 16u) return -9;
                    } else if (op == 6u) {
                        m.arg0 = rbsp_read_ue(&br);
                        if (m.arg0 > 16u) return -9;
                    } else if (op == 4u) {
                        m.arg0 = rbsp_read_ue(&br);
                        if (m.arg0 > 17u) return -9;
                    } else if (op == 5u) {
                        out->has_mmco5 = 1u;
                    }
                    if (br.overflow) return -9;
                    out->mmco[out->mmco_count++] = m;
                }
                if (!saw_end) return -9;
            }
        }
    }

    *out_sps = sps;
    *out_pps = pps;
    return 0;
}

static void compute_h264_poc(struct NvdecH264Core *core,
                             const struct NvdecH264Sps *sps,
                             const struct NvdecH264SliceHeader *sh,
                             int32_t *out_top_poc,
                             int32_t *out_bot_poc,
                             uint32_t *out_frame_num_offset) {
    const uint32_t max_frame_num = 1u << ((uint32_t)sps->log2_max_frame_num_minus4 + 4u);
    uint32_t fn_offset = 0u;
    uint32_t prev_fn = core->prev_ref_has_mmco5 ? 0u : core->prev_frame_num;
    uint32_t prev_fno = core->prev_ref_has_mmco5 ? 0u : core->prev_frame_num_offset;

    if (sh->is_idr) {
        fn_offset = 0u;
    } else if (core->have_prev_frame && prev_fn > sh->frame_num) {
        fn_offset = prev_fno + max_frame_num;
    } else {
        fn_offset = prev_fno;
    }
    *out_frame_num_offset = fn_offset;

    if (sps->pic_order_cnt_type == 0u) {
        const int32_t max_poc_lsb = (int32_t)(1u << ((uint32_t)sps->log2_max_pic_order_cnt_lsb_minus4 + 4u));
        int32_t prev_msb = sh->is_idr ? 0 : (core->prev_ref_has_mmco5 ? 0 : core->prev_poc_msb);
        int32_t prev_lsb = sh->is_idr ? 0 : core->prev_poc_lsb;
        int32_t poc_lsb = (int32_t)sh->pic_order_cnt_lsb;
        int32_t poc_msb = 0;

        if ((poc_lsb < prev_lsb) && ((prev_lsb - poc_lsb) >= (max_poc_lsb / 2))) {
            poc_msb = clamp_i64_to_i32((int64_t)prev_msb + (int64_t)max_poc_lsb);
        } else if ((poc_lsb > prev_lsb) && ((poc_lsb - prev_lsb) > (max_poc_lsb / 2))) {
            poc_msb = clamp_i64_to_i32((int64_t)prev_msb - (int64_t)max_poc_lsb);
        } else {
            poc_msb = prev_msb;
        }

        int32_t top_poc = clamp_i64_to_i32((int64_t)poc_msb + (int64_t)poc_lsb);
        int32_t bot_poc = sh->field_pic_flag
            ? top_poc
            : clamp_i64_to_i32((int64_t)top_poc + (int64_t)sh->delta_pic_order_cnt_bottom);

        if (sh->nal_ref_idc != 0u) {
            if (sh->has_mmco5) {
                core->prev_poc_msb = 0;
                core->prev_poc_lsb = 0;
            } else {
                core->prev_poc_msb = poc_msb;
                core->prev_poc_lsb = poc_lsb;
            }
        }
        *out_top_poc = top_poc;
        *out_bot_poc = bot_poc;
        return;
    }

    if (sps->pic_order_cnt_type == 1u) {
        int64_t abs_fn = 0;
        if (sps->num_ref_frames_in_pic_order_cnt_cycle != 0u) {
            abs_fn = (int64_t)fn_offset + (int64_t)sh->frame_num;
        }
        if (sh->nal_ref_idc == 0u && abs_fn > 0) {
            abs_fn -= 1;
        }
        int64_t expected_poc = 0;
        if (abs_fn > 0 && sps->num_ref_frames_in_pic_order_cnt_cycle > 0u) {
            uint32_t cyc = sps->num_ref_frames_in_pic_order_cnt_cycle;
            int64_t cyc_delta = 0;
            for (uint32_t i = 0u; i < cyc; i++) {
                cyc_delta += (int64_t)sps->offset_for_ref_frame[i];
            }
            int64_t cyc_cnt = (abs_fn - 1) / (int64_t)cyc;
            uint32_t idx_in_cyc = (uint32_t)((abs_fn - 1) % (int64_t)cyc);
            expected_poc = cyc_cnt * cyc_delta;
            for (uint32_t i = 0u; i <= idx_in_cyc; i++) {
                expected_poc += (int64_t)sps->offset_for_ref_frame[i];
            }
        }
        if (sh->nal_ref_idc == 0u) {
            expected_poc += (int64_t)sps->offset_for_non_ref_pic;
        }
        int64_t top_poc = expected_poc + (int64_t)sh->delta_pic_order_cnt[0];
        int64_t bot_poc = sh->field_pic_flag
            ? top_poc
            : (top_poc + (int64_t)sps->offset_for_top_to_bottom_field + (int64_t)sh->delta_pic_order_cnt[1]);
        *out_top_poc = clamp_i64_to_i32(top_poc);
        *out_bot_poc = clamp_i64_to_i32(bot_poc);
        return;
    }

    /* POC Type 2 */
    int64_t temp_poc = 0;
    if (!sh->is_idr) {
        int64_t sum = (int64_t)fn_offset + (int64_t)sh->frame_num;
        temp_poc = (sh->nal_ref_idc == 0u) ? (2 * sum - 1) : (2 * sum);
    }
    *out_top_poc = clamp_i64_to_i32(temp_poc);
    *out_bot_poc = clamp_i64_to_i32(temp_poc);
}

static inline int32_t slot_pic_num(const struct NvdecH264DpbSlot *s,
                                   uint32_t curr_frame_num,
                                   uint32_t max_frame_num) {
    return (s->frame_num > curr_frame_num)
        ? ((int32_t)s->frame_num - (int32_t)max_frame_num)
        : (int32_t)s->frame_num;
}

static int pop_lowest_poc_display_frame(struct NvdecH264Core *core,
                                        struct NvdecH264DisplayFrame *out_frame) {
    int best = -1;
    for (uint32_t i = 0u; i < NVDEC_H264_DPB_SLOTS; i++) {
        const struct NvdecH264DpbSlot *s = &core->dpb[i];
        if (!s->needed_for_output) continue;
        if (best < 0 || s->poc < core->dpb[best].poc ||
            (s->poc == core->dpb[best].poc && s->decode_seq < core->dpb[best].decode_seq)) {
            best = (int)i;
        }
    }
    if (best < 0) {
        return 0;
    }
    struct NvdecH264DpbSlot *s = &core->dpb[best];
    s->needed_for_output = 0u;
    if (out_frame) {
        out_frame->dpb_slot = (uint32_t)best;
        out_frame->poc = s->poc;
        out_frame->frame_num = s->frame_num;
        out_frame->width = s->width;
        out_frame->height = s->height;
        out_frame->is_idr = s->is_idr;
        out_frame->is_ref = (s->used_for_reference != 0u) ? 1u : 0u;
    }
    return 1;
}

static void drain_all_display_frames(struct NvdecH264Core *core,
                                     struct NvdecH264DecodeOutput *out) {
    struct NvdecH264DisplayFrame df;
    while (pop_lowest_poc_display_frame(core, &df)) {
        if (out && out->display_count < NVDEC_H264_DPB_SLOTS) {
            out->display_frames[out->display_count++] = df;
        }
    }
}

static void count_dpb_usage(const struct NvdecH264Core *core,
                            uint32_t *out_in_use,
                            uint32_t *out_needed_output,
                            uint32_t *out_refs) {
    uint32_t in_use = 0u, needed = 0u, refs = 0u;
    for (uint32_t i = 0u; i < NVDEC_H264_DPB_SLOTS; i++) {
        const struct NvdecH264DpbSlot *s = &core->dpb[i];
        if (s->used_for_reference || s->needed_for_output) in_use++;
        if (s->needed_for_output) needed++;
        if (s->used_for_reference) refs++;
    }
    if (out_in_use) *out_in_use = in_use;
    if (out_needed_output) *out_needed_output = needed;
    if (out_refs) *out_refs = refs;
}

static void apply_rplm_list(const struct NvdecH264Core *core,
                            uint32_t curr_frame_num,
                            uint32_t max_frame_num,
                            const struct NvdecH264RplmOp *ops,
                            uint8_t op_count,
                            uint32_t num_active,
                            uint8_t list[32],
                            uint8_t *io_count) {
    int32_t pic_num_pred = (int32_t)curr_frame_num;
    uint32_t ref_idx = 0u;
    uint32_t cur_len = *io_count;

    for (uint8_t k = 0u; k < op_count && ref_idx < num_active && ref_idx < 32u; k++) {
        int found_slot = -1;
        if (ops[k].idc == 0u || ops[k].idc == 1u) {
            int64_t diff = (int64_t)ops[k].param + 1LL;
            int64_t no_wrap = (ops[k].idc == 0u)
                ? ((int64_t)pic_num_pred - diff)
                : ((int64_t)pic_num_pred + diff);
            if (no_wrap < 0) {
                no_wrap += (int64_t)max_frame_num;
            } else if (no_wrap >= (int64_t)max_frame_num) {
                no_wrap -= (int64_t)max_frame_num;
            }
            if (no_wrap < 0 || no_wrap >= (int64_t)max_frame_num) {
                continue;
            }
            pic_num_pred = (int32_t)no_wrap;
            int32_t target_pic_num = (pic_num_pred > (int32_t)curr_frame_num)
                ? (pic_num_pred - (int32_t)max_frame_num)
                : pic_num_pred;

            for (uint32_t s = 0u; s < NVDEC_H264_DPB_SLOTS; s++) {
                if (core->dpb[s].used_for_reference && !core->dpb[s].is_long_term &&
                    slot_pic_num(&core->dpb[s], curr_frame_num, max_frame_num) == target_pic_num) {
                    found_slot = (int)s;
                    break;
                }
            }
        } else if (ops[k].idc == 2u) {
            for (uint32_t s = 0u; s < NVDEC_H264_DPB_SLOTS; s++) {
                if (core->dpb[s].used_for_reference && core->dpb[s].is_long_term &&
                    core->dpb[s].long_term_frame_idx == (int32_t)ops[k].param) {
                    found_slot = (int)s;
                    break;
                }
            }
        }

        if (found_slot < 0) {
            continue;
        }

        /* ITU-T H.264 8.2.4.3.1: shift [ref_idx..cur_len-1] right, place found_slot, compact duplicate */
        uint8_t tmp[33];
        for (uint32_t i = 0u; i < ref_idx; i++) tmp[i] = list[i];
        tmp[ref_idx] = (uint8_t)found_slot;
        uint32_t nidx = ref_idx + 1u;
        for (uint32_t i = ref_idx; i < cur_len && nidx < 32u; i++) {
            if (list[i] != (uint8_t)found_slot) {
                tmp[nidx++] = list[i];
            }
        }
        if (nidx > 32u) nidx = 32u;
        memcpy(list, tmp, nidx);
        cur_len = nidx;
        ref_idx++;
    }
    if (cur_len > num_active && num_active > 0u) {
        cur_len = num_active;
    }
    *io_count = (uint8_t)cur_len;
}

static void build_h264_ref_lists(const struct NvdecH264Core *core,
                                 const struct NvdecH264Sps *sps,
                                 const struct NvdecH264SliceHeader *sh,
                                 int32_t curr_poc,
                                 struct NvdecH264DecodeOutput *out) {
    const uint32_t max_frame_num = 1u << ((uint32_t)sps->log2_max_frame_num_minus4 + 4u);
    uint8_t st_slots[16];
    uint8_t lt_slots[16];
    uint32_t st_cnt = 0u, lt_cnt = 0u;

    for (uint32_t i = 0u; i < NVDEC_H264_DPB_SLOTS; i++) {
        if (!core->dpb[i].used_for_reference) continue;
        if (core->dpb[i].is_long_term) {
            if (lt_cnt < 16u) lt_slots[lt_cnt++] = (uint8_t)i;
        } else {
            if (st_cnt < 16u) st_slots[st_cnt++] = (uint8_t)i;
        }
    }

    /* Sort long-term ascending by long_term_frame_idx */
    for (uint32_t i = 0u; i < lt_cnt; i++) {
        for (uint32_t j = i + 1u; j < lt_cnt; j++) {
            if (core->dpb[lt_slots[j]].long_term_frame_idx < core->dpb[lt_slots[i]].long_term_frame_idx) {
                uint8_t t = lt_slots[i]; lt_slots[i] = lt_slots[j]; lt_slots[j] = t;
            }
        }
    }

    /* Sort short-term descending by PicNum for DPB packing and P-slice L0 */
    uint8_t st_by_picnum[16];
    memcpy(st_by_picnum, st_slots, st_cnt);
    for (uint32_t i = 0u; i < st_cnt; i++) {
        for (uint32_t j = i + 1u; j < st_cnt; j++) {
            int32_t pn_i = slot_pic_num(&core->dpb[st_by_picnum[i]], sh->frame_num, max_frame_num);
            int32_t pn_j = slot_pic_num(&core->dpb[st_by_picnum[j]], sh->frame_num, max_frame_num);
            if (pn_j > pn_i) {
                uint8_t t = st_by_picnum[i]; st_by_picnum[i] = st_by_picnum[j]; st_by_picnum[j] = t;
            }
        }
    }

    /* Populate nvdec_h264_pic_s.dpb[16] */
    uint32_t dpb_idx = 0u;
    for (uint32_t i = 0u; i < st_cnt && dpb_idx < 16u; i++, dpb_idx++) {
        uint8_t sidx = st_by_picnum[i];
        const struct NvdecH264DpbSlot *s = &core->dpb[sidx];
        struct NvdecDpbEntry *dst = &out->pic_params.dpb[dpb_idx];
        memset(dst, 0, sizeof(*dst));
        dst->index = sidx & 0x7fu;
        dst->col_idx = sidx & 0x1fu;
        dst->state = s->used_for_reference & 0x3u;
        dst->is_long_term = 0u;
        dst->not_existing = s->not_existing & 1u;
        dst->field_order_cnt[0] = (uint32_t)s->top_poc;
        dst->field_order_cnt[1] = (uint32_t)s->bottom_poc;
        dst->frame_idx = (int32_t)s->frame_num;
    }
    for (uint32_t i = 0u; i < lt_cnt && dpb_idx < 16u; i++, dpb_idx++) {
        uint8_t sidx = lt_slots[i];
        const struct NvdecH264DpbSlot *s = &core->dpb[sidx];
        struct NvdecDpbEntry *dst = &out->pic_params.dpb[dpb_idx];
        memset(dst, 0, sizeof(*dst));
        dst->index = sidx & 0x7fu;
        dst->col_idx = sidx & 0x1fu;
        dst->state = s->used_for_reference & 0x3u;
        dst->is_long_term = 1u;
        dst->not_existing = s->not_existing & 1u;
        dst->field_order_cnt[0] = (uint32_t)s->top_poc;
        dst->field_order_cnt[1] = (uint32_t)s->bottom_poc;
        dst->frame_idx = s->long_term_frame_idx;
    }
    out->active_ref_count = dpb_idx;
    for (; dpb_idx < 16u; dpb_idx++) {
        struct NvdecDpbEntry *dst = &out->pic_params.dpb[dpb_idx];
        memset(dst, 0, sizeof(*dst));
        dst->index = 0x7fu; /* -1 in 7-bit unsigned field */
        dst->not_existing = 1u;
        dst->state = 0u;
    }

    out->ref_list_l0_count = 0u;
    out->ref_list_l1_count = 0u;
    out->coloc_ref_idx = 0xffu;

    if (sh->slice_type == NVDEC_H264_SLICE_I || sh->slice_type == NVDEC_H264_SLICE_SI) {
        return;
    }

    if (sh->slice_type == NVDEC_H264_SLICE_P || sh->slice_type == NVDEC_H264_SLICE_SP) {
        uint8_t n0 = 0u;
        for (uint32_t i = 0u; i < st_cnt && n0 < 32u; i++) out->ref_list_l0[n0++] = st_by_picnum[i];
        for (uint32_t i = 0u; i < lt_cnt && n0 < 32u; i++) out->ref_list_l0[n0++] = lt_slots[i];
        if (sh->ref_pic_list_modification_flag_l0) {
            apply_rplm_list(core, sh->frame_num, max_frame_num, sh->rplm_l0, sh->rplm_l0_count,
                            sh->num_ref_idx_l0_active_minus1 + 1u, out->ref_list_l0, &n0);
        } else if (n0 > sh->num_ref_idx_l0_active_minus1 + 1u) {
            n0 = (uint8_t)(sh->num_ref_idx_l0_active_minus1 + 1u);
        }
        out->ref_list_l0_count = n0;
        if (n0 > 0u) out->coloc_ref_idx = out->ref_list_l0[0];
        return;
    }

    /* B-slice initial L0 & L1 (ITU-T H.264 8.2.4.2.3) */
    uint8_t st_le[16], st_gt[16];
    uint32_t n_le = 0u, n_gt = 0u;
    for (uint32_t i = 0u; i < st_cnt; i++) {
        if (core->dpb[st_slots[i]].poc <= curr_poc) st_le[n_le++] = st_slots[i];
        else                                        st_gt[n_gt++] = st_slots[i];
    }
    /* st_le descending POC */
    for (uint32_t i = 0u; i < n_le; i++) {
        for (uint32_t j = i + 1u; j < n_le; j++) {
            if (core->dpb[st_le[j]].poc > core->dpb[st_le[i]].poc) {
                uint8_t t = st_le[i]; st_le[i] = st_le[j]; st_le[j] = t;
            }
        }
    }
    /* st_gt ascending POC */
    for (uint32_t i = 0u; i < n_gt; i++) {
        for (uint32_t j = i + 1u; j < n_gt; j++) {
            if (core->dpb[st_gt[j]].poc < core->dpb[st_gt[i]].poc) {
                uint8_t t = st_gt[i]; st_gt[i] = st_gt[j]; st_gt[j] = t;
            }
        }
    }

    uint8_t n0 = 0u, n1 = 0u;
    for (uint32_t i = 0u; i < n_le && n0 < 32u; i++) out->ref_list_l0[n0++] = st_le[i];
    for (uint32_t i = 0u; i < n_gt && n0 < 32u; i++) out->ref_list_l0[n0++] = st_gt[i];
    for (uint32_t i = 0u; i < lt_cnt && n0 < 32u; i++) out->ref_list_l0[n0++] = lt_slots[i];

    for (uint32_t i = 0u; i < n_gt && n1 < 32u; i++) out->ref_list_l1[n1++] = st_gt[i];
    for (uint32_t i = 0u; i < n_le && n1 < 32u; i++) out->ref_list_l1[n1++] = st_le[i];
    for (uint32_t i = 0u; i < lt_cnt && n1 < 32u; i++) out->ref_list_l1[n1++] = lt_slots[i];

    if (n1 > 1u && n1 == n0 && memcmp(out->ref_list_l0, out->ref_list_l1, n1) == 0) {
        uint8_t t = out->ref_list_l1[0];
        out->ref_list_l1[0] = out->ref_list_l1[1];
        out->ref_list_l1[1] = t;
    }

    if (sh->ref_pic_list_modification_flag_l0) {
        apply_rplm_list(core, sh->frame_num, max_frame_num, sh->rplm_l0, sh->rplm_l0_count,
                        sh->num_ref_idx_l0_active_minus1 + 1u, out->ref_list_l0, &n0);
    } else if (n0 > sh->num_ref_idx_l0_active_minus1 + 1u) {
        n0 = (uint8_t)(sh->num_ref_idx_l0_active_minus1 + 1u);
    }

    if (sh->ref_pic_list_modification_flag_l1) {
        apply_rplm_list(core, sh->frame_num, max_frame_num, sh->rplm_l1, sh->rplm_l1_count,
                        sh->num_ref_idx_l1_active_minus1 + 1u, out->ref_list_l1, &n1);
    } else if (n1 > sh->num_ref_idx_l1_active_minus1 + 1u) {
        n1 = (uint8_t)(sh->num_ref_idx_l1_active_minus1 + 1u);
    }

    out->ref_list_l0_count = n0;
    out->ref_list_l1_count = n1;
    if (n1 > 0u) out->coloc_ref_idx = out->ref_list_l1[0];
    else if (n0 > 0u) out->coloc_ref_idx = out->ref_list_l0[0];
}

static uint32_t allocate_dpb_slot(struct NvdecH264Core *core,
                                  uint32_t curr_frame_num,
                                  uint32_t max_frame_num,
                                  struct NvdecH264DecodeOutput *out) {
    for (uint32_t i = 0u; i < NVDEC_H264_DPB_SLOTS; i++) {
        if (!core->dpb[i].used_for_reference && !core->dpb[i].needed_for_output) {
            return i;
        }
    }
    /* Bump lowest-POC output frame to free a non-referenced slot */
    struct NvdecH264DisplayFrame df;
    while (pop_lowest_poc_display_frame(core, &df)) {
        if (out && out->display_count < NVDEC_H264_DPB_SLOTS) {
            out->display_frames[out->display_count++] = df;
        }
        for (uint32_t i = 0u; i < NVDEC_H264_DPB_SLOTS; i++) {
            if (!core->dpb[i].used_for_reference && !core->dpb[i].needed_for_output) {
                return i;
            }
        }
    }
    /* Fallback for malformed stream exceeding 17 active references: evict oldest short-term ref */
    int victim = 0;
    int32_t best_pn = 0x7fffffff;
    for (uint32_t i = 0u; i < NVDEC_H264_DPB_SLOTS; i++) {
        int32_t pn = core->dpb[i].is_long_term
            ? (0x40000000 + core->dpb[i].long_term_frame_idx)
            : slot_pic_num(&core->dpb[i], curr_frame_num, max_frame_num);
        if (pn < best_pn) {
            best_pn = pn;
            victim = (int)i;
        }
    }
    memset(&core->dpb[victim], 0, sizeof(core->dpb[victim]));
    return (uint32_t)victim;
}

static void apply_post_decode_marking(struct NvdecH264Core *core,
                                      const struct NvdecH264Sps *sps,
                                      const struct NvdecH264SliceHeader *sh,
                                      uint32_t curr_slot,
                                      int32_t *io_top_poc,
                                      int32_t *io_bot_poc,
                                      int32_t *io_poc,
                                      struct NvdecH264DecodeOutput *out) {
    const uint32_t max_frame_num = 1u << ((uint32_t)sps->log2_max_frame_num_minus4 + 4u);
    struct NvdecH264DpbSlot *cur = &core->dpb[curr_slot];

    if (sh->nal_ref_idc == 0u) {
        cur->used_for_reference = 0u;
        cur->is_long_term = 0u;
        return;
    }

    if (sh->is_idr) {
        if (sh->long_term_reference_flag) {
            cur->used_for_reference = 3u;
            cur->is_long_term = 1u;
            cur->long_term_frame_idx = 0;
            core->max_long_term_frame_idx = 0;
        } else {
            cur->used_for_reference = 3u;
            cur->is_long_term = 0u;
            core->max_long_term_frame_idx = -1;
        }
        return;
    }

    if (!sh->adaptive_ref_pic_marking_mode_flag) {
        /* Sliding window reference picture marking (ITU-T H.264 8.2.5.3) */
        uint32_t num_st = 0u, num_lt = 0u;
        int oldest_st = -1;
        int32_t min_pn = 0x7fffffff;
        for (uint32_t i = 0u; i < NVDEC_H264_DPB_SLOTS; i++) {
            if (i == curr_slot || !core->dpb[i].used_for_reference) continue;
            if (core->dpb[i].is_long_term) {
                num_lt++;
            } else {
                num_st++;
                int32_t pn = slot_pic_num(&core->dpb[i], sh->frame_num, max_frame_num);
                if (oldest_st < 0 || pn < min_pn) {
                    min_pn = pn;
                    oldest_st = (int)i;
                }
            }
        }
        uint32_t max_refs = sps->max_num_ref_frames ? sps->max_num_ref_frames : 1u;
        if (num_st + num_lt >= max_refs && oldest_st >= 0) {
            core->dpb[oldest_st].used_for_reference = 0u;
        }
        cur->used_for_reference = 3u;
        cur->is_long_term = 0u;
        return;
    }

    /* Adaptive memory control decoded reference picture marking (MMCO 1..6, ITU-T H.264 8.2.5.4) */
    int marked_current_lt = 0;
    int saw_mmco5 = 0;
    const int32_t curr_pic_num = (int32_t)sh->frame_num;

    for (uint8_t k = 0u; k < sh->mmco_count; k++) {
        const struct NvdecH264MmcoOp *m = &sh->mmco[k];
        if (m->op == 1u) {
            /* Mark a short-term reference picture as unused for reference */
            int32_t target_pn = clamp_i64_to_i32((int64_t)curr_pic_num - ((int64_t)m->arg0 + 1LL));
            for (uint32_t i = 0u; i < NVDEC_H264_DPB_SLOTS; i++) {
                if (i != curr_slot && core->dpb[i].used_for_reference && !core->dpb[i].is_long_term &&
                    slot_pic_num(&core->dpb[i], sh->frame_num, max_frame_num) == target_pn) {
                    core->dpb[i].used_for_reference = 0u;
                    break;
                }
            }
        } else if (m->op == 2u) {
            /* Mark a long-term reference picture as unused for reference */
            for (uint32_t i = 0u; i < NVDEC_H264_DPB_SLOTS; i++) {
                if (i != curr_slot && core->dpb[i].used_for_reference && core->dpb[i].is_long_term &&
                    core->dpb[i].long_term_frame_idx == (int32_t)m->arg0) {
                    core->dpb[i].used_for_reference = 0u;
                    core->dpb[i].is_long_term = 0u;
                    break;
                }
            }
        } else if (m->op == 3u) {
            /* Assign a LongTermFrameIdx to a short-term reference picture */
            int32_t target_pn = clamp_i64_to_i32((int64_t)curr_pic_num - ((int64_t)m->arg0 + 1LL));
            int32_t lt_idx = (int32_t)m->arg1;
            for (uint32_t i = 0u; i < NVDEC_H264_DPB_SLOTS; i++) {
                if (i != curr_slot && core->dpb[i].used_for_reference && core->dpb[i].is_long_term &&
                    core->dpb[i].long_term_frame_idx == lt_idx) {
                    core->dpb[i].used_for_reference = 0u;
                    core->dpb[i].is_long_term = 0u;
                }
            }
            for (uint32_t i = 0u; i < NVDEC_H264_DPB_SLOTS; i++) {
                if (i != curr_slot && core->dpb[i].used_for_reference && !core->dpb[i].is_long_term &&
                    slot_pic_num(&core->dpb[i], sh->frame_num, max_frame_num) == target_pn) {
                    core->dpb[i].is_long_term = 1u;
                    core->dpb[i].long_term_frame_idx = lt_idx;
                    if (lt_idx > core->max_long_term_frame_idx) {
                        core->max_long_term_frame_idx = lt_idx;
                    }
                    break;
                }
            }
        } else if (m->op == 4u) {
            /* Specify max_long_term_frame_idx_plus1 */
            core->max_long_term_frame_idx = (int32_t)m->arg0 - 1;
            for (uint32_t i = 0u; i < NVDEC_H264_DPB_SLOTS; i++) {
                if (i != curr_slot && core->dpb[i].used_for_reference && core->dpb[i].is_long_term &&
                    core->dpb[i].long_term_frame_idx > core->max_long_term_frame_idx) {
                    core->dpb[i].used_for_reference = 0u;
                    core->dpb[i].is_long_term = 0u;
                }
            }
        } else if (m->op == 5u) {
            /* Mark all reference pictures as unused & reset frame_num and POC */
            saw_mmco5 = 1;
            for (uint32_t i = 0u; i < NVDEC_H264_DPB_SLOTS; i++) {
                if (i != curr_slot) {
                    core->dpb[i].used_for_reference = 0u;
                    core->dpb[i].is_long_term = 0u;
                }
            }
            /* Drain prior output pictures in ascending POC order BEFORE resetting current POC to 0 */
            uint8_t saved_cur_out = cur->needed_for_output;
            cur->needed_for_output = 0u;
            drain_all_display_frames(core, out);
            cur->needed_for_output = saved_cur_out;

            core->max_long_term_frame_idx = -1;
            int32_t temp_poc = *io_poc;
            *io_top_poc = clamp_i64_to_i32((int64_t)(*io_top_poc) - (int64_t)temp_poc);
            *io_bot_poc = clamp_i64_to_i32((int64_t)(*io_bot_poc) - (int64_t)temp_poc);
            *io_poc = 0;
            cur->frame_num = 0u;
            cur->top_poc = *io_top_poc;
            cur->bottom_poc = *io_bot_poc;
            cur->poc = 0;
        } else if (m->op == 6u) {
            /* Assign a LongTermFrameIdx to the current picture */
            int32_t lt_idx = (int32_t)m->arg0;
            for (uint32_t i = 0u; i < NVDEC_H264_DPB_SLOTS; i++) {
                if (i != curr_slot && core->dpb[i].used_for_reference && core->dpb[i].is_long_term &&
                    core->dpb[i].long_term_frame_idx == lt_idx) {
                    core->dpb[i].used_for_reference = 0u;
                    core->dpb[i].is_long_term = 0u;
                }
            }
            cur->used_for_reference = 3u;
            cur->is_long_term = 1u;
            cur->long_term_frame_idx = lt_idx;
            if (lt_idx > core->max_long_term_frame_idx) {
                core->max_long_term_frame_idx = lt_idx;
            }
            marked_current_lt = 1;
        }
    }

    if (!marked_current_lt) {
        cur->used_for_reference = 3u;
        cur->is_long_term = 0u;
    }
    if (saw_mmco5) {
        core->prev_ref_has_mmco5 = 1u;
    }
}

int nvdec_h264_core_decode_au(struct NvdecH264Core *core,
                              const uint8_t *au_data,
                              size_t au_len,
                              uint32_t nal_length_size,
                              uint8_t *out_bitstream,
                              size_t out_bitstream_cap,
                              uint32_t *out_slice_offsets,
                              uint32_t max_slice_offsets,
                              struct NvdecH264DecodeOutput *out) {
    if (!core || !au_data || au_len == 0u || !out_bitstream ||
        !out_slice_offsets || max_slice_offsets < 2u || !out) {
        return -1;
    }
    memset(out, 0, sizeof(*out));
    out->coloc_ref_idx = 0xffu;

    struct NvdecH264Nalu nalus[NVDEC_H264_MAX_NALUS_PER_AU];
    size_t n_nalus = 0u;
    int split_rc = nvdec_h264_split_nalus(au_data, au_len, nal_length_size,
                                          nalus, NVDEC_H264_MAX_NALUS_PER_AU, &n_nalus);
    if (split_rc != 0 || n_nalus == 0u) {
        return -2;
    }

    struct NvdecH264SliceHeader first_sh;
    memset(&first_sh, 0, sizeof(first_sh));
    const struct NvdecH264Sps *active_sps = NULL;
    const struct NvdecH264Pps *active_pps = NULL;
    int got_first_slice = 0;

    size_t packed_len = 0u;
    uint32_t slice_cnt = 0u;

    for (size_t i = 0u; i < n_nalus; i++) {
        uint8_t nt = nalus[i].nal_unit_type;
        if (nt == 7u) {
            int rc = nvdec_h264_core_parse_sps(core, nalus[i].data, nalus[i].size);
            if (rc != 0) return -3;
        } else if (nt == 8u) {
            int rc = nvdec_h264_core_parse_pps(core, nalus[i].data, nalus[i].size);
            if (rc != 0) return -4;
        } else if (nt == 1u || nt == 5u) {
            struct NvdecH264SliceHeader sh;
            const struct NvdecH264Sps *sps = NULL;
            const struct NvdecH264Pps *pps = NULL;
            int rc = parse_h264_slice_header(core, &nalus[i], &sh, &sps, &pps);
            if (rc != 0) {
                return -5;
            }
            if (sh.redundant_pic_cnt > 0u) {
                continue; /* Ignore redundant slice representations */
            }
            if (!got_first_slice) {
                first_sh = sh;
                active_sps = sps;
                active_pps = pps;
                got_first_slice = 1;
            }
            if (slice_cnt + 1u >= max_slice_offsets) {
                break;
            }
            if (packed_len + 3u + nalus[i].size + 32u > out_bitstream_cap) {
                return -6; /* Output bitstream buffer too small */
            }
            out_slice_offsets[slice_cnt++] = (uint32_t)packed_len;
            out_bitstream[packed_len++] = 0x00u;
            out_bitstream[packed_len++] = 0x00u;
            out_bitstream[packed_len++] = 0x01u;
            memcpy(out_bitstream + packed_len, nalus[i].data, nalus[i].size);
            packed_len += nalus[i].size;
        }
    }

    if (!got_first_slice || slice_cnt == 0u || !active_sps || !active_pps) {
        return -7;
    }

    /* Append 16-byte H.264 Annex-B EOS sequence + align to 16 bytes for NVDEC VLD */
    static const uint8_t kH264Eos16[16] = {
        0x00u, 0x00u, 0x01u, 0x0bu, 0x00u, 0x00u, 0x01u, 0x0bu,
        0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u,
    };
    if (packed_len + sizeof(kH264Eos16) + 16u > out_bitstream_cap) {
        return -6;
    }
    memcpy(out_bitstream + packed_len, kH264Eos16, sizeof(kH264Eos16));
    packed_len += sizeof(kH264Eos16);
    while ((packed_len & 15u) != 0u) {
        out_bitstream[packed_len++] = 0x00u;
    }
    out_slice_offsets[slice_cnt] = (uint32_t)packed_len;

    /* Handle IDR DPB clear / prior output draining BEFORE current slot allocation */
    if (first_sh.is_idr) {
        if (!first_sh.no_output_of_prior_pics_flag) {
            drain_all_display_frames(core, out);
        }
        memset(core->dpb, 0, sizeof(core->dpb));
        core->max_long_term_frame_idx = -1;
    }

    int32_t top_poc = 0, bot_poc = 0;
    uint32_t fn_offset = 0u;
    compute_h264_poc(core, active_sps, &first_sh, &top_poc, &bot_poc, &fn_offset);
    int32_t curr_poc = (top_poc < bot_poc) ? top_poc : bot_poc;

    core->prev_ref_has_mmco5 = 0u;
    if (first_sh.nal_ref_idc != 0u) {
        core->prev_frame_num = first_sh.is_idr ? 0u : first_sh.frame_num;
        core->prev_frame_num_offset = first_sh.is_idr ? 0u : fn_offset;
        core->have_prev_frame = 1u;
    } else if (!core->have_prev_frame) {
        core->prev_frame_num = first_sh.frame_num;
        core->prev_frame_num_offset = fn_offset;
        core->have_prev_frame = 1u;
    }

    const uint32_t max_frame_num = 1u << ((uint32_t)active_sps->log2_max_frame_num_minus4 + 4u);
    const uint32_t curr_slot = allocate_dpb_slot(core, first_sh.frame_num, max_frame_num, out);

    /* Populate NvdecH264PicParams using BEFORE-marking DPB state */
    struct NvdecH264PicParams *pp = &out->pic_params;
    pp->width = active_sps->width;
    pp->height = active_sps->height;
    pp->stream_len = (uint32_t)packed_len;
    pp->slice_count = slice_cnt;
    uint32_t mbhist_min = active_sps->pic_width_in_mbs * 1024u;
    if (mbhist_min < 65536u) mbhist_min = 65536u;
    pp->mbhist_buffer_size = NVDEC_ALIGN_256(mbhist_min);
    pp->hist_buffer_size = 262144u;
    pp->explicit_eos = 1u;
    pp->pitch_luma = NVDEC_ALIGN_256(active_sps->width);
    pp->pitch_chroma = pp->pitch_luma;
    pp->luma_frame_offset = 0u;
    pp->chroma_frame_offset = 0u;
    pp->log2_max_frame_num_minus4 = active_sps->log2_max_frame_num_minus4;
    pp->log2_max_pic_order_cnt_lsb_minus4 = active_sps->log2_max_pic_order_cnt_lsb_minus4;
    pp->pic_order_cnt_type = active_sps->pic_order_cnt_type;
    pp->chroma_format_idc = active_sps->chroma_format_idc;
    pp->pic_init_qp_minus26 = active_pps->pic_init_qp_minus26;
    pp->chroma_qp_index_offset = active_pps->chroma_qp_index_offset;
    pp->second_chroma_qp_index_offset = active_pps->second_chroma_qp_index_offset;
    pp->frame_mbs_only_flag = active_sps->frame_mbs_only_flag;
    pp->delta_pic_order_always_zero_flag = active_sps->delta_pic_order_always_zero_flag;
    pp->entropy_coding_mode_flag = active_pps->entropy_coding_mode_flag;
    pp->pic_order_present_flag = active_pps->bottom_field_pic_order_in_frame_present_flag;
    pp->num_ref_idx_l0_active_minus1 = first_sh.num_ref_idx_l0_active_minus1;
    pp->num_ref_idx_l1_active_minus1 = first_sh.num_ref_idx_l1_active_minus1;
    pp->deblocking_filter_control_present_flag = active_pps->deblocking_filter_control_present_flag;
    pp->redundant_pic_cnt_present_flag = active_pps->redundant_pic_cnt_present_flag;
    pp->transform_8x8_mode_flag = active_pps->transform_8x8_mode_flag;
    pp->direct_8x8_inference_flag = active_sps->direct_8x8_inference_flag;
    pp->weighted_pred_flag = active_pps->weighted_pred_flag;
    pp->weighted_bipred_idc = active_pps->weighted_bipred_idc;
    pp->constrained_intra_pred_flag = active_pps->constrained_intra_pred_flag;
    pp->qpprime_y_zero_transform_bypass_flag = active_sps->qpprime_y_zero_transform_bypass_flag;
    pp->ref_pic_flag = (first_sh.nal_ref_idc != 0u) ? 1u : 0u;
    pp->frame_num = first_sh.frame_num;
    pp->curr_pic_idx = curr_slot;
    pp->curr_col_idx = curr_slot;
    pp->curr_poc[0] = top_poc;
    pp->curr_poc[1] = bot_poc;
    pp->gob_height_log2 = 0u;

    derive_h264_scaling_lists(active_sps, active_pps,
                              pp->weight_scale_4x4, pp->weight_scale_8x8);
    build_h264_ref_lists(core, active_sps, &first_sh, curr_poc, out);

    /* Insert current picture into DPB slot and apply post-decode marking */
    struct NvdecH264DpbSlot *cur = &core->dpb[curr_slot];
    memset(cur, 0, sizeof(*cur));
    cur->needed_for_output = 1u;
    cur->is_idr = first_sh.is_idr;
    cur->frame_num = first_sh.frame_num;
    cur->top_poc = top_poc;
    cur->bottom_poc = bot_poc;
    cur->poc = curr_poc;
    cur->width = active_sps->width;
    cur->height = active_sps->height;
    cur->decode_seq = ++core->decode_seq_counter;

    apply_post_decode_marking(core, active_sps, &first_sh, curr_slot,
                              &top_poc, &bot_poc, &curr_poc, out);
    if (core->prev_ref_has_mmco5) {
        core->prev_frame_num = 0u;
        core->prev_frame_num_offset = 0u;
        core->prev_poc_msb = 0;
        core->prev_poc_lsb = 0;
    }

    /* POC reorder / DPB bumping (ITU-T H.264 C.4.5.3) */
    uint32_t max_reorder = active_sps->max_num_reorder_frames;
    uint32_t max_dec_buf = active_sps->max_dec_frame_buffering;
    if (max_dec_buf < active_sps->max_num_ref_frames) {
        max_dec_buf = active_sps->max_num_ref_frames;
    }
    if (max_dec_buf == 0u) max_dec_buf = 1u;

    for (;;) {
        uint32_t in_use = 0u, needed = 0u;
        count_dpb_usage(core, &in_use, &needed, NULL);
        if (needed <= max_reorder && in_use <= max_dec_buf) {
            break;
        }
        struct NvdecH264DisplayFrame df;
        if (!pop_lowest_poc_display_frame(core, &df)) {
            break;
        }
        if (out->display_count < NVDEC_H264_DPB_SLOTS) {
            out->display_frames[out->display_count++] = df;
        }
    }

    out->slice = first_sh;
    out->packed_bitstream_len = (uint32_t)packed_len;
    out->slice_count = slice_cnt;
    out->curr_pic_idx = curr_slot;
    out->curr_poc = curr_poc;
    core->active_sps_id = (int32_t)active_sps->sps_id;
    core->active_pps_id = (int32_t)active_pps->pps_id;
    return 0;
}

int nvdec_h264_core_flush(struct NvdecH264Core *core,
                          struct NvdecH264DisplayFrame *out_frames,
                          uint32_t max_frames,
                          uint32_t *out_count) {
    if (!core || !out_count || (max_frames > 0u && !out_frames)) {
        return -1;
    }
    uint32_t emitted = 0u;
    struct NvdecH264DisplayFrame df;
    while (emitted < max_frames && pop_lowest_poc_display_frame(core, &df)) {
        out_frames[emitted++] = df;
    }
    *out_count = emitted;
    return 0;
}
