#include "NvdecHevcCore.h"

#include <string.h>

/* ITU-T H.265 Section 6.5.3: 4x4 up-right diagonal scan -> raster index */
static const uint8_t kHevcUpRightDiag4x4[16] = {
    0u,  4u,  1u,  8u,  5u,  2u, 12u,  9u,
    6u,  3u, 13u, 10u,  7u, 14u, 11u, 15u
};

/* ITU-T H.265 Section 6.5.3: 8x8 up-right diagonal scan -> raster index */
static const uint8_t kHevcUpRightDiag8x8[64] = {
     0u,  8u,  1u, 16u,  9u,  2u, 24u, 17u,
    10u,  3u, 32u, 25u, 18u, 11u,  4u, 40u,
    33u, 26u, 19u, 12u,  5u, 48u, 41u, 34u,
    27u, 20u, 13u,  6u, 56u, 49u, 42u, 35u,
    28u, 21u, 14u,  7u, 57u, 50u, 43u, 36u,
    29u, 22u, 15u, 58u, 51u, 44u, 37u, 30u,
    23u, 59u, 52u, 45u, 38u, 31u, 60u, 53u,
    46u, 39u, 61u, 54u, 47u, 62u, 55u, 63u
};

/* ITU-T H.265 Table 7-6: Default 8x8/16x16/32x32 Intra scaling list (up-right diagonal order) */
static const uint8_t kHevcDefaultDiag8x8Intra[64] = {
    16u, 16u, 16u, 16u, 16u, 16u, 16u, 16u, 16u, 16u, 17u, 16u, 17u, 16u, 17u, 18u,
    17u, 18u, 18u, 17u, 18u, 21u, 19u, 20u, 21u, 20u, 19u, 21u, 24u, 22u, 22u, 24u,
    24u, 22u, 22u, 24u, 25u, 25u, 27u, 30u, 27u, 25u, 25u, 29u, 31u, 35u, 35u, 31u,
    29u, 36u, 41u, 44u, 41u, 36u, 47u, 54u, 54u, 47u, 65u, 70u, 65u, 88u, 88u, 115u
};

/* ITU-T H.265 Table 7-6: Default 8x8/16x16/32x32 Inter scaling list (up-right diagonal order) */
static const uint8_t kHevcDefaultDiag8x8Inter[64] = {
    16u, 16u, 16u, 16u, 16u, 16u, 16u, 16u, 16u, 16u, 17u, 17u, 17u, 17u, 17u, 18u,
    18u, 18u, 18u, 18u, 18u, 20u, 20u, 20u, 20u, 20u, 20u, 20u, 24u, 24u, 24u, 24u,
    24u, 24u, 24u, 24u, 25u, 25u, 25u, 25u, 25u, 25u, 25u, 28u, 28u, 28u, 28u, 28u,
    28u, 33u, 33u, 33u, 33u, 33u, 41u, 41u, 41u, 41u, 54u, 54u, 54u, 71u, 71u, 91u
};

struct HevcRbspReader {
    const uint8_t *data;
    size_t         size;
    size_t         byte_pos;
    uint32_t       bit_pos;
    uint32_t       zero_run;
    uint32_t       rbsp_bits_read;
    int            overflow;
};

static void hevc_rbsp_init(struct HevcRbspReader *br, const uint8_t *ebsp, size_t len) {
    br->data = ebsp;
    br->size = len;
    br->byte_pos = 0u;
    br->bit_pos = 0u;
    br->zero_run = 0u;
    br->rbsp_bits_read = 0u;
    br->overflow = (ebsp == NULL || len == 0u) ? 1 : 0;
}

static uint32_t hevc_rbsp_read_bit(struct HevcRbspReader *br) {
    if (br->bit_pos == 0u && br->byte_pos < br->size) {
        if (br->zero_run >= 2u && br->data[br->byte_pos] == 0x03u) {
            br->byte_pos++;
            br->zero_run = 0u;
        }
    }
    if (br->byte_pos >= br->size) {
        br->overflow = 1;
        return 0u;
    }
    uint8_t cur = br->data[br->byte_pos];
    uint32_t bit = (cur >> (7u - br->bit_pos)) & 1u;
    br->bit_pos++;
    br->rbsp_bits_read++;
    if (br->bit_pos == 8u) {
        br->bit_pos = 0u;
        br->zero_run = (cur == 0u) ? (br->zero_run + 1u) : 0u;
        br->byte_pos++;
    }
    return bit;
}

static uint32_t hevc_rbsp_read_bits(struct HevcRbspReader *br, uint32_t n) {
    if (n == 0u) return 0u;
    if (n > 32u) {
        br->overflow = 1;
        return 0u;
    }
    uint32_t val = 0u;
    for (uint32_t i = 0u; i < n; i++) {
        val = (val << 1) | hevc_rbsp_read_bit(br);
    }
    return val;
}

static void hevc_rbsp_skip_bits(struct HevcRbspReader *br, uint32_t n) {
    for (uint32_t i = 0u; i < n && !br->overflow; i++) {
        (void)hevc_rbsp_read_bit(br);
    }
}

static uint32_t hevc_rbsp_read_ue(struct HevcRbspReader *br) {
    uint32_t zeros = 0u;
    while (!br->overflow) {
        if (hevc_rbsp_read_bit(br) != 0u) {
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
    uint64_t res = ((1ULL << zeros) - 1ULL) + (uint64_t)hevc_rbsp_read_bits(br, zeros);
    if (res > 0xfffffffeULL) {
        br->overflow = 1;
        return 0u;
    }
    return (uint32_t)res;
}

static int32_t hevc_rbsp_read_se(struct HevcRbspReader *br) {
    uint32_t code = hevc_rbsp_read_ue(br);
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

static uint32_t ceil_log2_u32(uint32_t n) {
    if (n <= 1u) return 0u;
    uint32_t bits = 0u;
    uint32_t v = n - 1u;
    while (v > 0u) {
        v >>= 1;
        bits++;
    }
    return bits;
}

static int32_t clamp_hevc_i64_to_i32(int64_t v) {
    if (v > 2147483647LL) return 2147483647;
    if (v < -2147483648LL) return -2147483647 - 1;
    return (int32_t)v;
}

static int16_t clamp_poc_diff_i16(int64_t diff) {
    if (diff > 127LL) return 127;
    if (diff < -128LL) return -128;
    return (int16_t)diff;
}

static void fill_hevc_default_scaling(struct NvdecHevcScalingData *out) {
    memset(out->sl_4x4, 16, sizeof(out->sl_4x4));
    for (uint32_t m = 0u; m < 6u; m++) {
        const uint8_t *diag = (m < 3u) ? kHevcDefaultDiag8x8Intra : kHevcDefaultDiag8x8Inter;
        for (uint32_t j = 0u; j < 64u; j++) {
            uint8_t r = kHevcUpRightDiag8x8[j];
            out->sl_8x8[m][r] = diag[j];
            out->sl_16x16[m][r] = diag[j];
        }
        out->dc_16x16[m] = 16u;
    }
    for (uint32_t m = 0u; m < 2u; m++) {
        const uint8_t *diag = (m == 0u) ? kHevcDefaultDiag8x8Intra : kHevcDefaultDiag8x8Inter;
        for (uint32_t j = 0u; j < 64u; j++) {
            out->sl_32x32[m][kHevcUpRightDiag8x8[j]] = diag[j];
        }
        out->dc_32x32[m] = 16u;
    }
}

void nvdec_hevc_core_init(struct NvdecHevcCore *core) {
    if (!core) {
        return;
    }
    memset(core, 0, sizeof(*core));
    core->active_sps_id = -1;
    core->active_pps_id = -1;
}

void nvdec_hevc_core_reset_dpb(struct NvdecHevcCore *core) {
    if (!core) {
        return;
    }
    memset(core->dpb, 0, sizeof(core->dpb));
    core->prev_tid0_poc_msb = 0;
    core->prev_tid0_poc_lsb = 0;
    core->have_prev_tid0 = 0u;
}

static size_t find_hevc_start_code(const uint8_t *buf, size_t len, size_t start, size_t *sc_len) {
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

int nvdec_hevc_split_nalus(const uint8_t *buf,
                           size_t len,
                           uint32_t nal_length_size,
                           struct NvdecHevcNalu *out_nalus,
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
        size_t pos = find_hevc_start_code(buf, len, 0u, &sc_len);
        while (pos < len && count < max_nalus) {
            size_t data_start = pos + sc_len;
            size_t next_sc_len = 0u;
            size_t next_pos = find_hevc_start_code(buf, len, data_start, &next_sc_len);
            size_t data_end = next_pos;
            if (next_pos < len) {
                while (data_end > data_start + 2u && buf[data_end - 1u] == 0u) {
                    data_end--;
                }
            }
            if (data_start + 2u <= data_end) {
                uint8_t h0 = buf[data_start];
                uint8_t h1 = buf[data_start + 1u];
                uint8_t tid_plus1 = h1 & 0x07u;
                if ((h0 & 0x80u) == 0u && tid_plus1 != 0u) {
                    out_nalus[count].data = buf + data_start;
                    out_nalus[count].size = data_end - data_start;
                    out_nalus[count].offset_from_base = (uint32_t)pos;
                    out_nalus[count].nal_unit_type = (h0 >> 1) & 0x3fu;
                    out_nalus[count].nuh_layer_id = (uint8_t)(((h0 & 1u) << 5) | ((h1 >> 3) & 0x1fu));
                    out_nalus[count].nuh_temporal_id_plus1 = tid_plus1;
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
            return -5;
        }
        uint32_t nalu_len = 0u;
        for (uint32_t b = 0u; b < nal_length_size; b++) {
            nalu_len = (nalu_len << 8) | (uint32_t)buf[pos + b];
        }
        pos += nal_length_size;
        if (nalu_len > len - pos) {
            return -6;
        }
        if (nalu_len >= 2u) {
            uint8_t h0 = buf[pos];
            uint8_t h1 = buf[pos + 1u];
            uint8_t tid_plus1 = h1 & 0x07u;
            if ((h0 & 0x80u) != 0u || tid_plus1 == 0u) {
                return -7;
            }
            if (count < max_nalus) {
                out_nalus[count].data = buf + pos;
                out_nalus[count].size = nalu_len;
                out_nalus[count].offset_from_base = (uint32_t)(pos - nal_length_size);
                out_nalus[count].nal_unit_type = (h0 >> 1) & 0x3fu;
                out_nalus[count].nuh_layer_id = (uint8_t)(((h0 & 1u) << 5) | ((h1 >> 3) & 0x1fu));
                out_nalus[count].nuh_temporal_id_plus1 = tid_plus1;
                count++;
            }
        } else if (nalu_len == 1u) {
            return -7;
        }
        pos += nalu_len;
    }
    *out_count = count;
    return (count > 0u) ? 0 : -3;
}

static int parse_hevc_ptl(struct HevcRbspReader *br,
                          int profile_present,
                          uint32_t max_sub_layers_minus1,
                          uint8_t *out_profile_idc,
                          uint8_t *out_tier_flag,
                          uint8_t *out_level_idc) {
    if (max_sub_layers_minus1 > 6u) {
        return -1;
    }
    if (profile_present) {
        (void)hevc_rbsp_read_bits(br, 2u); /* profile_space */
        uint8_t tier = (uint8_t)hevc_rbsp_read_bits(br, 1u);
        uint8_t prof = (uint8_t)hevc_rbsp_read_bits(br, 5u);
        hevc_rbsp_skip_bits(br, 32u); /* profile_compatibility_flag */
        hevc_rbsp_skip_bits(br, 48u); /* constraint_indicator_flags */
        if (out_profile_idc) *out_profile_idc = prof;
        if (out_tier_flag) *out_tier_flag = tier;
    }
    uint8_t lvl = (uint8_t)hevc_rbsp_read_bits(br, 8u);
    if (out_level_idc) *out_level_idc = lvl;

    uint8_t sub_prof[7] = {};
    uint8_t sub_lvl[7] = {};
    for (uint32_t i = 0u; i < max_sub_layers_minus1; i++) {
        sub_prof[i] = (uint8_t)hevc_rbsp_read_bits(br, 1u);
        sub_lvl[i]  = (uint8_t)hevc_rbsp_read_bits(br, 1u);
    }
    if (max_sub_layers_minus1 > 0u) {
        for (uint32_t i = max_sub_layers_minus1; i < 8u; i++) {
            (void)hevc_rbsp_read_bits(br, 2u);
        }
    }
    for (uint32_t i = 0u; i < max_sub_layers_minus1; i++) {
        if (sub_prof[i]) {
            hevc_rbsp_skip_bits(br, 88u);
        }
        if (sub_lvl[i]) {
            hevc_rbsp_skip_bits(br, 8u);
        }
    }
    return br->overflow ? -1 : 0;
}

static int parse_hevc_scaling_list_data(struct HevcRbspReader *br,
                                        uint8_t chroma_format_idc,
                                        struct NvdecHevcScalingData *out) {
    fill_hevc_default_scaling(out);

    /* Keep all 6 matrices for sizeId 3 internally in case chroma_format_idc == 3 */
    uint8_t sl32_all[6][64];
    uint8_t dc32_all[6];
    for (uint32_t m = 0u; m < 6u; m++) {
        memcpy(sl32_all[m], out->sl_32x32[(m < 3u) ? 0u : 1u], 64u);
        dc32_all[m] = 16u;
    }

    for (uint32_t size_id = 0u; size_id < 4u; size_id++) {
        uint32_t step = (size_id == 3u && chroma_format_idc != 3u) ? 3u : 1u;
        for (uint32_t matrix_id = 0u; matrix_id < 6u; matrix_id += step) {
            uint32_t pred_mode = hevc_rbsp_read_bits(br, 1u);
            if (br->overflow) return -1;

            if (!pred_mode) {
                uint32_t delta = hevc_rbsp_read_ue(br);
                if (br->overflow) return -1;
                if (delta == 0u) {
                    /* Default scaling list already pre-populated for this matrix_id */
                } else {
                    uint32_t scaled_delta = delta * step;
                    if (scaled_delta > matrix_id) return -1;
                    uint32_t ref_id = matrix_id - scaled_delta;
                    if (size_id == 0u) {
                        memcpy(out->sl_4x4[matrix_id], out->sl_4x4[ref_id], 16u);
                    } else if (size_id == 1u) {
                        memcpy(out->sl_8x8[matrix_id], out->sl_8x8[ref_id], 64u);
                    } else if (size_id == 2u) {
                        memcpy(out->sl_16x16[matrix_id], out->sl_16x16[ref_id], 64u);
                        out->dc_16x16[matrix_id] = out->dc_16x16[ref_id];
                    } else {
                        memcpy(sl32_all[matrix_id], sl32_all[ref_id], 64u);
                        dc32_all[matrix_id] = dc32_all[ref_id];
                    }
                }
            } else {
                int32_t next_coef = 8;
                uint32_t coef_num = (size_id == 0u) ? 16u : 64u;
                if (size_id > 1u) {
                    int32_t dc_minus8 = hevc_rbsp_read_se(br);
                    if (br->overflow || dc_minus8 < -7 || dc_minus8 > 247) return -1;
                    next_coef = dc_minus8 + 8;
                    if (size_id == 2u) out->dc_16x16[matrix_id] = (uint8_t)next_coef;
                    else               dc32_all[matrix_id]      = (uint8_t)next_coef;
                }
                for (uint32_t i = 0u; i < coef_num; i++) {
                    int32_t delta_coef = hevc_rbsp_read_se(br);
                    if (br->overflow || delta_coef < -128 || delta_coef > 127) return -1;
                    next_coef = (next_coef + delta_coef + 256) & 0xff;
                    if (next_coef == 0) return -1; /* HEVC 7.4.5: ScalingList entries in 1..255 */
                    if (size_id == 0u) {
                        out->sl_4x4[matrix_id][kHevcUpRightDiag4x4[i]] = (uint8_t)next_coef;
                    } else if (size_id == 1u) {
                        out->sl_8x8[matrix_id][kHevcUpRightDiag8x8[i]] = (uint8_t)next_coef;
                    } else if (size_id == 2u) {
                        out->sl_16x16[matrix_id][kHevcUpRightDiag8x8[i]] = (uint8_t)next_coef;
                    } else {
                        sl32_all[matrix_id][kHevcUpRightDiag8x8[i]] = (uint8_t)next_coef;
                    }
                }
            }
        }
    }

    memcpy(out->sl_32x32[0], sl32_all[0], 64u);
    memcpy(out->sl_32x32[1], sl32_all[3], 64u);
    out->dc_32x32[0] = dc32_all[0];
    out->dc_32x32[1] = dc32_all[3];
    return 0;
}

static int parse_hevc_st_rps(struct HevcRbspReader *br,
                             const struct NvdecHevcStRps *sps_sets,
                             uint32_t num_sps_sets,
                             uint32_t st_rps_idx,
                             struct NvdecHevcStRps *out,
                             uint8_t *out_ref_num_delta_pocs) {
    memset(out, 0, sizeof(*out));
    if (out_ref_num_delta_pocs) {
        *out_ref_num_delta_pocs = 0u;
    }

    uint32_t inter_pred = 0u;
    if (st_rps_idx != 0u) {
        inter_pred = hevc_rbsp_read_bits(br, 1u);
    }
    if (br->overflow) return -1;

    if (inter_pred) {
        uint32_t delta_idx_minus1 = 0u;
        if (st_rps_idx == num_sps_sets) {
            delta_idx_minus1 = hevc_rbsp_read_ue(br);
        }
        if (br->overflow || delta_idx_minus1 + 1u > st_rps_idx) {
            return -1;
        }
        uint32_t r_idx = st_rps_idx - (delta_idx_minus1 + 1u);
        if (r_idx >= num_sps_sets || !sps_sets) {
            return -1;
        }
        const struct NvdecHevcStRps *ref = &sps_sets[r_idx];
        uint32_t ref_total = (uint32_t)ref->num_negative_pics + (uint32_t)ref->num_positive_pics;
        if (ref_total > 15u) return -1;
        if (out_ref_num_delta_pocs) {
            *out_ref_num_delta_pocs = (uint8_t)ref_total;
        }

        uint32_t delta_rps_sign = hevc_rbsp_read_bits(br, 1u);
        uint32_t abs_delta_rps_minus1 = hevc_rbsp_read_ue(br);
        if (br->overflow || abs_delta_rps_minus1 >= 32768u) {
            return -1;
        }
        int32_t delta_rps = (1 - 2 * (int32_t)delta_rps_sign) * (int32_t)(abs_delta_rps_minus1 + 1u);

        uint8_t used_flag[17] = {};
        uint8_t use_delta[17] = {};
        for (uint32_t j = 0u; j <= ref_total; j++) {
            used_flag[j] = (uint8_t)hevc_rbsp_read_bits(br, 1u);
            use_delta[j] = used_flag[j] ? 1u : (uint8_t)hevc_rbsp_read_bits(br, 1u);
        }
        if (br->overflow) return -1;

        int32_t neg_dpoc[17], pos_dpoc[17];
        uint8_t neg_used[17], pos_used[17];
        uint32_t n_neg = 0u, n_pos = 0u;

        for (uint32_t j = 0u; j < ref->num_negative_pics; j++) {
            if (use_delta[j]) {
                int32_t dp = ref->delta_poc_s0[j] + delta_rps;
                if (dp < 0)      { neg_dpoc[n_neg] = dp; neg_used[n_neg++] = used_flag[j]; }
                else if (dp > 0) { pos_dpoc[n_pos] = dp; pos_used[n_pos++] = used_flag[j]; }
            }
        }
        for (uint32_t j = 0u; j < ref->num_positive_pics; j++) {
            uint32_t k = (uint32_t)ref->num_negative_pics + j;
            if (use_delta[k]) {
                int32_t dp = ref->delta_poc_s1[j] + delta_rps;
                if (dp < 0)      { neg_dpoc[n_neg] = dp; neg_used[n_neg++] = used_flag[k]; }
                else if (dp > 0) { pos_dpoc[n_pos] = dp; pos_used[n_pos++] = used_flag[k]; }
            }
        }
        if (use_delta[ref_total]) {
            if (delta_rps < 0)      { neg_dpoc[n_neg] = delta_rps; neg_used[n_neg++] = used_flag[ref_total]; }
            else if (delta_rps > 0) { pos_dpoc[n_pos] = delta_rps; pos_used[n_pos++] = used_flag[ref_total]; }
        }

        if (n_neg + n_pos > 15u) return -1;

        /* Sort negative DeltaPocS0 descending (-1 > -2 > -4) */
        for (uint32_t i = 0u; i < n_neg; i++) {
            for (uint32_t j = i + 1u; j < n_neg; j++) {
                if (neg_dpoc[j] > neg_dpoc[i]) {
                    int32_t td = neg_dpoc[i]; neg_dpoc[i] = neg_dpoc[j]; neg_dpoc[j] = td;
                    uint8_t tu = neg_used[i]; neg_used[i] = neg_used[j]; neg_used[j] = tu;
                }
            }
            out->delta_poc_s0[i] = neg_dpoc[i];
            out->used_s0[i] = neg_used[i];
        }
        /* Sort positive DeltaPocS1 ascending (+1 < +2 < +4) */
        for (uint32_t i = 0u; i < n_pos; i++) {
            for (uint32_t j = i + 1u; j < n_pos; j++) {
                if (pos_dpoc[j] < pos_dpoc[i]) {
                    int32_t td = pos_dpoc[i]; pos_dpoc[i] = pos_dpoc[j]; pos_dpoc[j] = td;
                    uint8_t tu = pos_used[i]; pos_used[i] = pos_used[j]; pos_used[j] = tu;
                }
            }
            out->delta_poc_s1[i] = pos_dpoc[i];
            out->used_s1[i] = pos_used[i];
        }
        out->num_negative_pics = (uint8_t)n_neg;
        out->num_positive_pics = (uint8_t)n_pos;
        return 0;
    }

    uint32_t n_neg = hevc_rbsp_read_ue(br);
    uint32_t n_pos = hevc_rbsp_read_ue(br);
    if (br->overflow || n_neg > 15u || n_pos > 15u || (n_neg + n_pos) > 15u) {
        return -1;
    }
    out->num_negative_pics = (uint8_t)n_neg;
    out->num_positive_pics = (uint8_t)n_pos;

    int32_t prev_dp = 0;
    for (uint32_t i = 0u; i < n_neg; i++) {
        uint32_t dp_minus1 = hevc_rbsp_read_ue(br);
        uint8_t used = (uint8_t)hevc_rbsp_read_bits(br, 1u);
        if (br->overflow || dp_minus1 >= 32768u) return -1;
        prev_dp -= (int32_t)(dp_minus1 + 1u);
        out->delta_poc_s0[i] = prev_dp;
        out->used_s0[i] = used;
    }
    prev_dp = 0;
    for (uint32_t i = 0u; i < n_pos; i++) {
        uint32_t dp_minus1 = hevc_rbsp_read_ue(br);
        uint8_t used = (uint8_t)hevc_rbsp_read_bits(br, 1u);
        if (br->overflow || dp_minus1 >= 32768u) return -1;
        prev_dp += (int32_t)(dp_minus1 + 1u);
        out->delta_poc_s1[i] = prev_dp;
        out->used_s1[i] = used;
    }
    return 0;
}

int nvdec_hevc_core_parse_vps(struct NvdecHevcCore *core,
                              const uint8_t *nalu_data,
                              size_t nalu_size) {
    if (!core || !nalu_data || nalu_size < 6u) {
        return -1;
    }
    if ((nalu_data[0] & 0x80u) != 0u || ((nalu_data[0] >> 1) & 0x3fu) != NVDEC_HEVC_NAL_VPS) {
        return -2;
    }
    struct HevcRbspReader br;
    hevc_rbsp_init(&br, nalu_data + 2u, nalu_size - 2u);

    struct NvdecHevcVps parsed;
    memset(&parsed, 0, sizeof(parsed));
    parsed.vps_id = (uint8_t)hevc_rbsp_read_bits(&br, 4u);
    (void)hevc_rbsp_read_bits(&br, 2u); /* base_layer flags */
    parsed.max_layers_minus1 = (uint8_t)hevc_rbsp_read_bits(&br, 6u);
    parsed.max_sub_layers_minus1 = (uint8_t)hevc_rbsp_read_bits(&br, 3u);
    parsed.temporal_id_nesting_flag = (uint8_t)hevc_rbsp_read_bits(&br, 1u);
    (void)hevc_rbsp_read_bits(&br, 16u); /* 0xffff */
    if (br.overflow || parsed.max_sub_layers_minus1 > 6u) {
        return -3;
    }
    if (parse_hevc_ptl(&br, 1, parsed.max_sub_layers_minus1,
                       &parsed.profile_idc, &parsed.tier_flag, &parsed.level_idc) != 0) {
        return -4;
    }
    uint32_t sub_ord = hevc_rbsp_read_bits(&br, 1u);
    uint32_t start_i = sub_ord ? 0u : parsed.max_sub_layers_minus1;
    for (uint32_t i = start_i; i <= parsed.max_sub_layers_minus1; i++) {
        uint32_t dec_buf = hevc_rbsp_read_ue(&br);
        uint32_t reorder = hevc_rbsp_read_ue(&br);
        (void)hevc_rbsp_read_ue(&br); /* max_latency_increase_plus1 */
        if (br.overflow || dec_buf > 15u || reorder > dec_buf) {
            return -5;
        }
        parsed.max_dec_pic_buffering_minus1[i] = (uint8_t)dec_buf;
        parsed.max_num_reorder_pics[i] = (uint8_t)reorder;
    }

    parsed.valid = 1u;
    core->vps[parsed.vps_id] = parsed;
    return 0;
}

int nvdec_hevc_core_parse_sps(struct NvdecHevcCore *core,
                              const uint8_t *nalu_data,
                              size_t nalu_size) {
    if (!core || !nalu_data || nalu_size < 6u) {
        return -1;
    }
    if ((nalu_data[0] & 0x80u) != 0u || ((nalu_data[0] >> 1) & 0x3fu) != NVDEC_HEVC_NAL_SPS) {
        return -2;
    }
    struct HevcRbspReader br;
    hevc_rbsp_init(&br, nalu_data + 2u, nalu_size - 2u);

    struct NvdecHevcSps parsed;
    memset(&parsed, 0, sizeof(parsed));
    parsed.vps_id = (uint8_t)hevc_rbsp_read_bits(&br, 4u);
    parsed.max_sub_layers_minus1 = (uint8_t)hevc_rbsp_read_bits(&br, 3u);
    parsed.temporal_id_nesting_flag = (uint8_t)hevc_rbsp_read_bits(&br, 1u);
    if (br.overflow || parsed.max_sub_layers_minus1 > 6u) {
        return -3;
    }
    if (parse_hevc_ptl(&br, 1, parsed.max_sub_layers_minus1,
                       &parsed.profile_idc, &parsed.tier_flag, &parsed.level_idc) != 0) {
        return -4;
    }

    uint32_t sps_id = hevc_rbsp_read_ue(&br);
    uint32_t cfi = hevc_rbsp_read_ue(&br);
    if (br.overflow || sps_id >= NVDEC_HEVC_MAX_SPS || cfi > 3u) {
        return -5;
    }
    parsed.sps_id = (uint8_t)sps_id;
    parsed.chroma_format_idc = (uint8_t)cfi;
    if (cfi == 3u) {
        parsed.separate_colour_plane_flag = (uint8_t)hevc_rbsp_read_bits(&br, 1u);
    }

    uint32_t pic_w = hevc_rbsp_read_ue(&br);
    uint32_t pic_h = hevc_rbsp_read_ue(&br);
    if (br.overflow || pic_w == 0u || pic_h == 0u || pic_w > 16384u || pic_h > 16384u) {
        return -6;
    }
    parsed.pic_width_in_luma_samples = (uint16_t)pic_w;
    parsed.pic_height_in_luma_samples = (uint16_t)pic_h;
    parsed.display_width = pic_w;
    parsed.display_height = pic_h;

    if (hevc_rbsp_read_bits(&br, 1u)) { /* conformance_window_flag */
        uint32_t cl = hevc_rbsp_read_ue(&br);
        uint32_t cr = hevc_rbsp_read_ue(&br);
        uint32_t ct = hevc_rbsp_read_ue(&br);
        uint32_t cb = hevc_rbsp_read_ue(&br);
        if (br.overflow) return -6;
        uint32_t sub_w = (cfi == 1u || cfi == 2u) ? 2u : 1u;
        uint32_t sub_h = (cfi == 1u) ? 2u : 1u;
        uint64_t cx = (uint64_t)(cl + cr) * sub_w;
        uint64_t cy = (uint64_t)(ct + cb) * sub_h;
        if (cx >= pic_w || cy >= pic_h) return -6;
        parsed.display_width = pic_w - (uint32_t)cx;
        parsed.display_height = pic_h - (uint32_t)cy;
    }

    uint32_t bdy = hevc_rbsp_read_ue(&br);
    uint32_t bdc = hevc_rbsp_read_ue(&br);
    uint32_t log2_poc = hevc_rbsp_read_ue(&br);
    if (br.overflow || bdy > 4u || bdc > 4u || log2_poc > 12u) {
        return -7;
    }
    parsed.bit_depth_luma_minus8 = (uint8_t)bdy;
    parsed.bit_depth_chroma_minus8 = (uint8_t)bdc;
    parsed.log2_max_pic_order_cnt_lsb_minus4 = (uint8_t)log2_poc;

    uint32_t sub_ord = hevc_rbsp_read_bits(&br, 1u);
    uint32_t start_i = sub_ord ? 0u : parsed.max_sub_layers_minus1;
    for (uint32_t i = start_i; i <= parsed.max_sub_layers_minus1; i++) {
        uint32_t dec_buf = hevc_rbsp_read_ue(&br);
        uint32_t reorder = hevc_rbsp_read_ue(&br);
        (void)hevc_rbsp_read_ue(&br);
        if (br.overflow || dec_buf > 15u || reorder > dec_buf) {
            return -7;
        }
        parsed.max_dec_pic_buffering_minus1[i] = (uint8_t)dec_buf;
        parsed.max_num_reorder_pics[i] = (uint8_t)reorder;
    }

    uint32_t min_cb = hevc_rbsp_read_ue(&br);
    uint32_t diff_cb = hevc_rbsp_read_ue(&br);
    uint32_t min_tb = hevc_rbsp_read_ue(&br);
    uint32_t diff_tb = hevc_rbsp_read_ue(&br);
    uint32_t depth_inter = hevc_rbsp_read_ue(&br);
    uint32_t depth_intra = hevc_rbsp_read_ue(&br);
    if (br.overflow || min_cb > 3u || diff_cb > 3u || (min_cb + diff_cb) > 3u ||
        min_tb > 3u || diff_tb > 3u || (min_tb + diff_tb) > 3u ||
        depth_inter > 4u || depth_intra > 4u) {
        return -8;
    }
    parsed.log2_min_luma_coding_block_size_minus3 = (uint8_t)min_cb;
    parsed.log2_diff_max_min_luma_coding_block_size = (uint8_t)diff_cb;
    parsed.log2_min_luma_transform_block_size_minus2 = (uint8_t)min_tb;
    parsed.log2_diff_max_min_luma_transform_block_size = (uint8_t)diff_tb;
    parsed.max_transform_hierarchy_depth_inter = (uint8_t)depth_inter;
    parsed.max_transform_hierarchy_depth_intra = (uint8_t)depth_intra;

    fill_hevc_default_scaling(&parsed.scaling);
    parsed.scaling_list_enabled_flag = (uint8_t)hevc_rbsp_read_bits(&br, 1u);
    if (parsed.scaling_list_enabled_flag) {
        parsed.sps_scaling_list_data_present_flag = (uint8_t)hevc_rbsp_read_bits(&br, 1u);
        if (parsed.sps_scaling_list_data_present_flag) {
            if (parse_hevc_scaling_list_data(&br, parsed.chroma_format_idc, &parsed.scaling) != 0) {
                return -9;
            }
        }
    }

    parsed.amp_enabled_flag = (uint8_t)hevc_rbsp_read_bits(&br, 1u);
    parsed.sample_adaptive_offset_enabled_flag = (uint8_t)hevc_rbsp_read_bits(&br, 1u);
    parsed.pcm_enabled_flag = (uint8_t)hevc_rbsp_read_bits(&br, 1u);
    if (parsed.pcm_enabled_flag) {
        parsed.pcm_sample_bit_depth_luma_minus1 = (uint8_t)hevc_rbsp_read_bits(&br, 4u);
        parsed.pcm_sample_bit_depth_chroma_minus1 = (uint8_t)hevc_rbsp_read_bits(&br, 4u);
        uint32_t min_pcm = hevc_rbsp_read_ue(&br);
        uint32_t diff_pcm = hevc_rbsp_read_ue(&br);
        if (br.overflow || min_pcm > 2u || diff_pcm > 2u || (min_pcm + diff_pcm) > 2u) {
            return -10;
        }
        parsed.log2_min_pcm_luma_coding_block_size_minus3 = (uint8_t)min_pcm;
        parsed.log2_diff_max_min_pcm_luma_coding_block_size = (uint8_t)diff_pcm;
        parsed.pcm_loop_filter_disabled_flag = (uint8_t)hevc_rbsp_read_bits(&br, 1u);
    }

    uint32_t num_st = hevc_rbsp_read_ue(&br);
    if (br.overflow || num_st > NVDEC_HEVC_MAX_ST_RPS) {
        return -11;
    }
    parsed.num_short_term_ref_pic_sets = (uint8_t)num_st;
    for (uint32_t i = 0u; i < num_st; i++) {
        if (parse_hevc_st_rps(&br, parsed.st_rps, num_st, i, &parsed.st_rps[i], NULL) != 0) {
            return -11;
        }
    }

    parsed.long_term_ref_pics_present_flag = (uint8_t)hevc_rbsp_read_bits(&br, 1u);
    if (parsed.long_term_ref_pics_present_flag) {
        uint32_t num_lt = hevc_rbsp_read_ue(&br);
        if (br.overflow || num_lt > NVDEC_HEVC_MAX_LT_RPS) {
            return -12;
        }
        parsed.num_long_term_ref_pics_sps = (uint8_t)num_lt;
        uint32_t poc_bits = (uint32_t)parsed.log2_max_pic_order_cnt_lsb_minus4 + 4u;
        for (uint32_t i = 0u; i < num_lt; i++) {
            parsed.lt_ref_pic_poc_lsb_sps[i] = (uint16_t)hevc_rbsp_read_bits(&br, poc_bits);
            parsed.used_by_curr_pic_lt_sps_flag[i] = (uint8_t)hevc_rbsp_read_bits(&br, 1u);
            if (br.overflow) return -12;
        }
    }

    parsed.sps_temporal_mvp_enabled_flag = (uint8_t)hevc_rbsp_read_bits(&br, 1u);
    parsed.strong_intra_smoothing_enabled_flag = (uint8_t)hevc_rbsp_read_bits(&br, 1u);
    if (br.overflow) {
        return -13;
    }

    parsed.valid = 1u;
    core->sps[sps_id] = parsed;
    if (core->active_sps_id < 0) {
        core->active_sps_id = (int32_t)sps_id;
    }
    return 0;
}

int nvdec_hevc_core_parse_pps(struct NvdecHevcCore *core,
                              const uint8_t *nalu_data,
                              size_t nalu_size) {
    if (!core || !nalu_data || nalu_size < 4u) {
        return -1;
    }
    if ((nalu_data[0] & 0x80u) != 0u || ((nalu_data[0] >> 1) & 0x3fu) != NVDEC_HEVC_NAL_PPS) {
        return -2;
    }
    struct HevcRbspReader br;
    hevc_rbsp_init(&br, nalu_data + 2u, nalu_size - 2u);

    struct NvdecHevcPps parsed;
    memset(&parsed, 0, sizeof(parsed));
    uint32_t pps_id = hevc_rbsp_read_ue(&br);
    uint32_t sps_id = hevc_rbsp_read_ue(&br);
    if (br.overflow || pps_id >= NVDEC_HEVC_MAX_PPS || sps_id >= NVDEC_HEVC_MAX_SPS) {
        return -3;
    }
    parsed.pps_id = (uint8_t)pps_id;
    parsed.sps_id = (uint8_t)sps_id;
    parsed.dependent_slice_segments_enabled_flag = (uint8_t)hevc_rbsp_read_bits(&br, 1u);
    parsed.output_flag_present_flag = (uint8_t)hevc_rbsp_read_bits(&br, 1u);
    parsed.num_extra_slice_header_bits = (uint8_t)hevc_rbsp_read_bits(&br, 3u);
    parsed.sign_data_hiding_enabled_flag = (uint8_t)hevc_rbsp_read_bits(&br, 1u);
    parsed.cabac_init_present_flag = (uint8_t)hevc_rbsp_read_bits(&br, 1u);

    uint32_t l0_def = hevc_rbsp_read_ue(&br);
    uint32_t l1_def = hevc_rbsp_read_ue(&br);
    int32_t init_qp = hevc_rbsp_read_se(&br);
    if (br.overflow || l0_def > 14u || l1_def > 14u || init_qp < -62 || init_qp > 25) {
        return -4;
    }
    parsed.num_ref_idx_l0_default_active_minus1 = (uint8_t)l0_def;
    parsed.num_ref_idx_l1_default_active_minus1 = (uint8_t)l1_def;
    parsed.init_qp_minus26 = (int8_t)init_qp;

    parsed.constrained_intra_pred_flag = (uint8_t)hevc_rbsp_read_bits(&br, 1u);
    parsed.transform_skip_enabled_flag = (uint8_t)hevc_rbsp_read_bits(&br, 1u);
    parsed.cu_qp_delta_enabled_flag = (uint8_t)hevc_rbsp_read_bits(&br, 1u);
    if (parsed.cu_qp_delta_enabled_flag) {
        uint32_t depth = hevc_rbsp_read_ue(&br);
        if (br.overflow || depth > 3u) return -5;
        parsed.diff_cu_qp_delta_depth = (uint8_t)depth;
    }

    int32_t cb_off = hevc_rbsp_read_se(&br);
    int32_t cr_off = hevc_rbsp_read_se(&br);
    if (br.overflow || cb_off < -12 || cb_off > 12 || cr_off < -12 || cr_off > 12) {
        return -5;
    }
    parsed.pps_cb_qp_offset = (int8_t)cb_off;
    parsed.pps_cr_qp_offset = (int8_t)cr_off;
    parsed.pps_slice_chroma_qp_offsets_present_flag = (uint8_t)hevc_rbsp_read_bits(&br, 1u);
    parsed.weighted_pred_flag = (uint8_t)hevc_rbsp_read_bits(&br, 1u);
    parsed.weighted_bipred_flag = (uint8_t)hevc_rbsp_read_bits(&br, 1u);
    parsed.transquant_bypass_enabled_flag = (uint8_t)hevc_rbsp_read_bits(&br, 1u);
    parsed.tiles_enabled_flag = (uint8_t)hevc_rbsp_read_bits(&br, 1u);
    parsed.entropy_coding_sync_enabled_flag = (uint8_t)hevc_rbsp_read_bits(&br, 1u);

    if (parsed.tiles_enabled_flag) {
        uint32_t cols_m1 = hevc_rbsp_read_ue(&br);
        uint32_t rows_m1 = hevc_rbsp_read_ue(&br);
        if (br.overflow || cols_m1 >= NVDEC_HEVC_MAX_TILE_COLS || rows_m1 >= NVDEC_HEVC_MAX_TILE_ROWS) {
            return -6;
        }
        parsed.num_tile_columns_minus1 = (uint8_t)cols_m1;
        parsed.num_tile_rows_minus1 = (uint8_t)rows_m1;
        parsed.uniform_spacing_flag = (uint8_t)hevc_rbsp_read_bits(&br, 1u);
        if (!parsed.uniform_spacing_flag) {
            for (uint32_t i = 0u; i < cols_m1; i++) {
                uint32_t cw = hevc_rbsp_read_ue(&br);
                if (br.overflow || cw > 4095u) return -6;
                parsed.column_width_minus1[i] = (uint16_t)cw;
            }
            for (uint32_t i = 0u; i < rows_m1; i++) {
                uint32_t rh = hevc_rbsp_read_ue(&br);
                if (br.overflow || rh > 4095u) return -6;
                parsed.row_height_minus1[i] = (uint16_t)rh;
            }
        }
        parsed.loop_filter_across_tiles_enabled_flag = (uint8_t)hevc_rbsp_read_bits(&br, 1u);
    } else {
        parsed.uniform_spacing_flag = 1u;
        parsed.loop_filter_across_tiles_enabled_flag = 1u;
    }

    parsed.pps_loop_filter_across_slices_enabled_flag = (uint8_t)hevc_rbsp_read_bits(&br, 1u);
    parsed.deblocking_filter_control_present_flag = (uint8_t)hevc_rbsp_read_bits(&br, 1u);
    if (parsed.deblocking_filter_control_present_flag) {
        parsed.deblocking_filter_override_enabled_flag = (uint8_t)hevc_rbsp_read_bits(&br, 1u);
        parsed.pps_deblocking_filter_disabled_flag = (uint8_t)hevc_rbsp_read_bits(&br, 1u);
        if (!parsed.pps_deblocking_filter_disabled_flag) {
            int32_t beta_div2 = hevc_rbsp_read_se(&br);
            int32_t tc_div2 = hevc_rbsp_read_se(&br);
            if (br.overflow || beta_div2 < -6 || beta_div2 > 6 || tc_div2 < -6 || tc_div2 > 6) {
                return -7;
            }
            parsed.pps_beta_offset_div2 = (int8_t)beta_div2;
            parsed.pps_tc_offset_div2 = (int8_t)tc_div2;
        }
    }

    fill_hevc_default_scaling(&parsed.scaling);
    parsed.pps_scaling_list_data_present_flag = (uint8_t)hevc_rbsp_read_bits(&br, 1u);
    if (parsed.pps_scaling_list_data_present_flag) {
        uint8_t cfi = core->sps[sps_id].valid ? core->sps[sps_id].chroma_format_idc : 1u;
        if (parse_hevc_scaling_list_data(&br, cfi, &parsed.scaling) != 0) {
            return -8;
        }
    }

    parsed.lists_modification_present_flag = (uint8_t)hevc_rbsp_read_bits(&br, 1u);
    uint32_t pmerge = hevc_rbsp_read_ue(&br);
    if (br.overflow || pmerge > 4u) {
        return -9;
    }
    parsed.log2_parallel_merge_level_minus2 = (uint8_t)pmerge;
    parsed.slice_segment_header_extension_present_flag = (uint8_t)hevc_rbsp_read_bits(&br, 1u);
    if (br.overflow) {
        return -9;
    }

    parsed.valid = 1u;
    core->pps[pps_id] = parsed;
    if (core->active_pps_id < 0) {
        core->active_pps_id = (int32_t)pps_id;
    }
    return 0;
}

int nvdec_hevc_core_parse_hvcc(struct NvdecHevcCore *core,
                               const uint8_t *extradata,
                               size_t extradata_len) {
    if (!core || !extradata || extradata_len < 23u) {
        return -1;
    }
    if (extradata[0] != 1u) {
        return -2;
    }
    uint32_t nal_len_size = (uint32_t)(extradata[21] & 0x03u) + 1u;
    uint32_t num_arrays = (uint32_t)extradata[22];
    size_t pos = 23u;
    uint32_t got_sps = 0u, got_pps = 0u;

    for (uint32_t a = 0u; a < num_arrays; a++) {
        if (extradata_len - pos < 3u) return -3;
        uint8_t array_nal_type = extradata[pos] & 0x3fu;
        uint32_t num_nalus = ((uint32_t)extradata[pos + 1u] << 8) | (uint32_t)extradata[pos + 2u];
        pos += 3u;

        for (uint32_t k = 0u; k < num_nalus; k++) {
            if (extradata_len - pos < 2u) return -3;
            uint32_t nlen = ((uint32_t)extradata[pos] << 8) | (uint32_t)extradata[pos + 1u];
            pos += 2u;
            if (nlen < 2u || nlen > extradata_len - pos) return -3;
            uint8_t nt = (extradata[pos] >> 1) & 0x3fu;
            if (array_nal_type == NVDEC_HEVC_NAL_VPS || nt == NVDEC_HEVC_NAL_VPS) {
                if (nvdec_hevc_core_parse_vps(core, extradata + pos, nlen) != 0) return -4;
            } else if (array_nal_type == NVDEC_HEVC_NAL_SPS || nt == NVDEC_HEVC_NAL_SPS) {
                if (nvdec_hevc_core_parse_sps(core, extradata + pos, nlen) != 0) return -5;
                got_sps++;
            } else if (array_nal_type == NVDEC_HEVC_NAL_PPS || nt == NVDEC_HEVC_NAL_PPS) {
                if (nvdec_hevc_core_parse_pps(core, extradata + pos, nlen) != 0) return -6;
                got_pps++;
            }
            pos += nlen;
        }
    }

    if (got_sps == 0u || got_pps == 0u) {
        return -7;
    }
    core->nal_length_size = nal_len_size;
    return 0;
}

static int parse_hevc_slice_header(const struct NvdecHevcCore *core,
                                   const struct NvdecHevcNalu *nalu,
                                   struct NvdecHevcSliceHeader *out,
                                   const struct NvdecHevcSps **out_sps,
                                   const struct NvdecHevcPps **out_pps) {
    if (nalu->size < 3u) {
        return -1;
    }
    struct HevcRbspReader br;
    hevc_rbsp_init(&br, nalu->data + 2u, nalu->size - 2u);

    memset(out, 0, sizeof(*out));
    out->nal_unit_type = nalu->nal_unit_type;
    out->temporal_id = nalu->nuh_temporal_id_plus1 - 1u;
    out->is_irap = (nalu->nal_unit_type >= 16u && nalu->nal_unit_type <= 23u) ? 1u : 0u;
    out->is_idr = (nalu->nal_unit_type == NVDEC_HEVC_NAL_IDR_W_RADL ||
                   nalu->nal_unit_type == NVDEC_HEVC_NAL_IDR_N_LP) ? 1u : 0u;
    out->is_bla = (nalu->nal_unit_type >= 16u && nalu->nal_unit_type <= 18u) ? 1u : 0u;

    out->first_slice_segment_in_pic_flag = (uint8_t)hevc_rbsp_read_bits(&br, 1u);
    if (out->is_irap) {
        out->no_output_of_prior_pics_flag = (uint8_t)hevc_rbsp_read_bits(&br, 1u);
    }
    uint32_t pps_id = hevc_rbsp_read_ue(&br);
    if (br.overflow || pps_id >= NVDEC_HEVC_MAX_PPS || !core->pps[pps_id].valid) {
        return -2;
    }
    const struct NvdecHevcPps *pps = &core->pps[pps_id];
    if (pps->sps_id >= NVDEC_HEVC_MAX_SPS || !core->sps[pps->sps_id].valid) {
        return -3;
    }
    const struct NvdecHevcSps *sps = &core->sps[pps->sps_id];
    out->pps_id = (uint8_t)pps_id;

    const uint32_t log2_ctb = (uint32_t)sps->log2_min_luma_coding_block_size_minus3 + 3u +
                              (uint32_t)sps->log2_diff_max_min_luma_coding_block_size;
    const uint32_t ctb_size = 1u << log2_ctb;
    const uint32_t ctb_w = ((uint32_t)sps->pic_width_in_luma_samples + ctb_size - 1u) / ctb_size;
    const uint32_t ctb_h = ((uint32_t)sps->pic_height_in_luma_samples + ctb_size - 1u) / ctb_size;
    const uint32_t pic_size_in_ctbs = ctb_w * ctb_h;

    if (!out->first_slice_segment_in_pic_flag) {
        if (pps->dependent_slice_segments_enabled_flag) {
            out->dependent_slice_segment_flag = (uint8_t)hevc_rbsp_read_bits(&br, 1u);
        }
        uint32_t addr_bits = ceil_log2_u32(pic_size_in_ctbs);
        out->slice_segment_address = addr_bits ? hevc_rbsp_read_bits(&br, addr_bits) : 0u;
        if (br.overflow || out->slice_segment_address >= pic_size_in_ctbs) {
            return -4;
        }
    }

    if (out->dependent_slice_segment_flag) {
        *out_sps = sps;
        *out_pps = pps;
        return 0;
    }

    if (pps->num_extra_slice_header_bits > 0u) {
        (void)hevc_rbsp_read_bits(&br, pps->num_extra_slice_header_bits);
    }
    uint32_t stype = hevc_rbsp_read_ue(&br);
    if (br.overflow || stype > 2u) {
        return -5;
    }
    out->slice_type = (uint8_t)stype;

    /* sw_hdr_skip_length starts right after slice_type and ends right before slice_temporal_mvp */
    const uint32_t skip_start_bit = br.rbsp_bits_read;

    out->pic_output_flag = 1u;
    if (pps->output_flag_present_flag) {
        out->pic_output_flag = (uint8_t)hevc_rbsp_read_bits(&br, 1u);
    }
    if (sps->separate_colour_plane_flag) {
        (void)hevc_rbsp_read_bits(&br, 2u);
    }

    uint32_t num_pic_total_curr = 0u;
    if (!out->is_idr) {
        uint32_t poc_bits = (uint32_t)sps->log2_max_pic_order_cnt_lsb_minus4 + 4u;
        out->slice_pic_order_cnt_lsb = hevc_rbsp_read_bits(&br, poc_bits);
        out->short_term_ref_pic_set_sps_flag = (uint8_t)hevc_rbsp_read_bits(&br, 1u);
        if (br.overflow) return -6;

        const struct NvdecHevcStRps *active_st = NULL;
        if (!out->short_term_ref_pic_set_sps_flag) {
            uint32_t st_bit_start = br.rbsp_bits_read;
            if (parse_hevc_st_rps(&br, sps->st_rps, sps->num_short_term_ref_pic_sets,
                                  sps->num_short_term_ref_pic_sets, &out->inline_st_rps,
                                  &out->num_delta_pocs_of_rps_idx) != 0) {
                return -6;
            }
            out->num_bits_short_term_ref_pics_in_slice = br.rbsp_bits_read - st_bit_start;
            active_st = &out->inline_st_rps;
        } else {
            if (sps->num_short_term_ref_pic_sets == 0u) {
                return -6;
            }
            uint32_t idx_bits = ceil_log2_u32(sps->num_short_term_ref_pic_sets);
            uint32_t st_idx = idx_bits ? hevc_rbsp_read_bits(&br, idx_bits) : 0u;
            if (br.overflow || st_idx >= sps->num_short_term_ref_pic_sets) {
                return -6;
            }
            out->short_term_ref_pic_set_idx = (uint8_t)st_idx;
            active_st = &sps->st_rps[st_idx];
        }

        for (uint32_t i = 0u; i < active_st->num_negative_pics; i++) {
            if (active_st->used_s0[i]) num_pic_total_curr++;
        }
        for (uint32_t i = 0u; i < active_st->num_positive_pics; i++) {
            if (active_st->used_s1[i]) num_pic_total_curr++;
        }

        if (sps->long_term_ref_pics_present_flag) {
            uint32_t num_lt_sps = (sps->num_long_term_ref_pics_sps > 0u) ? hevc_rbsp_read_ue(&br) : 0u;
            uint32_t num_lt_pics = hevc_rbsp_read_ue(&br);
            if (br.overflow || num_lt_sps > sps->num_long_term_ref_pics_sps ||
                num_lt_pics > 16u || (num_lt_sps + num_lt_pics) > 16u) {
                return -7;
            }
            uint32_t total_lt = num_lt_sps + num_lt_pics;
            out->num_lt_pics = (uint8_t)total_lt;
            uint32_t lt_idx_bits = ceil_log2_u32(sps->num_long_term_ref_pics_sps);
            uint32_t prev_msb_cycle = 0u;

            for (uint32_t i = 0u; i < total_lt; i++) {
                if (i < num_lt_sps) {
                    uint32_t lt_idx = lt_idx_bits ? hevc_rbsp_read_bits(&br, lt_idx_bits) : 0u;
                    if (br.overflow || lt_idx >= sps->num_long_term_ref_pics_sps) return -7;
                    out->poc_lsb_lt[i] = sps->lt_ref_pic_poc_lsb_sps[lt_idx];
                    out->used_by_curr_pic_lt_flag[i] = sps->used_by_curr_pic_lt_sps_flag[lt_idx];
                } else {
                    out->poc_lsb_lt[i] = (uint16_t)hevc_rbsp_read_bits(&br, poc_bits);
                    out->used_by_curr_pic_lt_flag[i] = (uint8_t)hevc_rbsp_read_bits(&br, 1u);
                }
                if (out->used_by_curr_pic_lt_flag[i]) {
                    num_pic_total_curr++;
                }
                out->delta_poc_msb_present_flag[i] = (uint8_t)hevc_rbsp_read_bits(&br, 1u);
                if (out->delta_poc_msb_present_flag[i]) {
                    uint32_t cyc = hevc_rbsp_read_ue(&br);
                    if (br.overflow || cyc > 65535u) return -7;
                    if (i == 0u || i == num_lt_sps) {
                        prev_msb_cycle = cyc;
                    } else {
                        prev_msb_cycle += cyc;
                    }
                    out->delta_poc_msb_cycle_lt[i] = prev_msb_cycle;
                }
                if (br.overflow) return -7;
            }
        }
    }

    out->sw_hdr_skip_length = (uint16_t)(br.rbsp_bits_read - skip_start_bit);

    if (!out->is_idr && sps->sps_temporal_mvp_enabled_flag) {
        out->slice_temporal_mvp_enabled_flag = (uint8_t)hevc_rbsp_read_bits(&br, 1u);
    }
    if (sps->sample_adaptive_offset_enabled_flag) {
        (void)hevc_rbsp_read_bits(&br, 1u); /* slice_sao_luma_flag */
        if (!sps->separate_colour_plane_flag && sps->chroma_format_idc != 0u) {
            (void)hevc_rbsp_read_bits(&br, 1u); /* slice_sao_chroma_flag */
        }
    }

    out->num_ref_idx_l0_active_minus1 = pps->num_ref_idx_l0_default_active_minus1;
    out->num_ref_idx_l1_active_minus1 = pps->num_ref_idx_l1_default_active_minus1;
    if (out->slice_type == NVDEC_HEVC_SLICE_P || out->slice_type == NVDEC_HEVC_SLICE_B) {
        out->num_ref_idx_active_override_flag = (uint8_t)hevc_rbsp_read_bits(&br, 1u);
        if (out->num_ref_idx_active_override_flag) {
            uint32_t l0_m1 = hevc_rbsp_read_ue(&br);
            uint32_t l1_m1 = out->num_ref_idx_l1_active_minus1;
            if (out->slice_type == NVDEC_HEVC_SLICE_B) {
                l1_m1 = hevc_rbsp_read_ue(&br);
            }
            if (br.overflow || l0_m1 > 14u || l1_m1 > 14u) return -8;
            out->num_ref_idx_l0_active_minus1 = (uint8_t)l0_m1;
            out->num_ref_idx_l1_active_minus1 = (uint8_t)l1_m1;
        }
        if (pps->lists_modification_present_flag && num_pic_total_curr > 1u) {
            uint32_t entry_bits = ceil_log2_u32(num_pic_total_curr);
            out->ref_pic_list_modification_flag_l0 = (uint8_t)hevc_rbsp_read_bits(&br, 1u);
            if (out->ref_pic_list_modification_flag_l0) {
                for (uint32_t i = 0u; i <= out->num_ref_idx_l0_active_minus1; i++) {
                    uint32_t e = hevc_rbsp_read_bits(&br, entry_bits);
                    if (br.overflow || e >= num_pic_total_curr) return -8;
                    out->list_entry_l0[i] = (uint8_t)e;
                }
            }
            if (out->slice_type == NVDEC_HEVC_SLICE_B) {
                out->ref_pic_list_modification_flag_l1 = (uint8_t)hevc_rbsp_read_bits(&br, 1u);
                if (out->ref_pic_list_modification_flag_l1) {
                    for (uint32_t i = 0u; i <= out->num_ref_idx_l1_active_minus1; i++) {
                        uint32_t e = hevc_rbsp_read_bits(&br, entry_bits);
                        if (br.overflow || e >= num_pic_total_curr) return -8;
                        out->list_entry_l1[i] = (uint8_t)e;
                    }
                }
            }
        }
    }
    if (br.overflow) {
        return -8;
    }

    *out_sps = sps;
    *out_pps = pps;
    return 0;
}

static int32_t compute_hevc_poc(struct NvdecHevcCore *core,
                                const struct NvdecHevcSps *sps,
                                const struct NvdecHevcSliceHeader *sh) {
    const int32_t max_poc_lsb = (int32_t)(1u << ((uint32_t)sps->log2_max_pic_order_cnt_lsb_minus4 + 4u));
    int32_t poc_msb = 0;
    int32_t poc_lsb = (int32_t)sh->slice_pic_order_cnt_lsb;

    if (sh->is_idr) {
        poc_msb = 0;
        poc_lsb = 0;
    } else if (sh->is_bla || !core->have_prev_tid0) {
        poc_msb = 0;
    } else {
        int32_t prev_lsb = core->prev_tid0_poc_lsb;
        int32_t prev_msb = core->prev_tid0_poc_msb;
        if ((poc_lsb < prev_lsb) && ((prev_lsb - poc_lsb) >= (max_poc_lsb / 2))) {
            poc_msb = clamp_hevc_i64_to_i32((int64_t)prev_msb + (int64_t)max_poc_lsb);
        } else if ((poc_lsb > prev_lsb) && ((poc_lsb - prev_lsb) > (max_poc_lsb / 2))) {
            poc_msb = clamp_hevc_i64_to_i32((int64_t)prev_msb - (int64_t)max_poc_lsb);
        } else {
            poc_msb = prev_msb;
        }
    }

    int32_t curr_poc = clamp_hevc_i64_to_i32((int64_t)poc_msb + (int64_t)poc_lsb);

    /* ITU-T H.265 8.3.1: update prevTid0Pic when TemporalId == 0 and not RASL/RADL/SLNR */
    const uint8_t nt = sh->nal_unit_type;
    const int is_rasl_radl = (nt >= 6u && nt <= 9u);
    const int is_slnr = (nt <= 14u) && ((nt & 1u) == 0u);
    if (sh->temporal_id == 0u && !is_rasl_radl && !is_slnr) {
        core->prev_tid0_poc_msb = poc_msb;
        core->prev_tid0_poc_lsb = poc_lsb;
        core->have_prev_tid0 = 1u;
    }
    return curr_poc;
}

static int pop_lowest_hevc_display_frame(struct NvdecHevcCore *core,
                                         struct NvdecHevcDisplayFrame *out_frame) {
    int best = -1;
    for (uint32_t i = 0u; i < NVDEC_HEVC_DPB_SLOTS; i++) {
        const struct NvdecHevcDpbSlot *s = &core->dpb[i];
        if (!s->needed_for_output) continue;
        if (best < 0 || s->poc < core->dpb[best].poc ||
            (s->poc == core->dpb[best].poc && s->decode_seq < core->dpb[best].decode_seq)) {
            best = (int)i;
        }
    }
    if (best < 0) {
        return 0;
    }
    struct NvdecHevcDpbSlot *s = &core->dpb[best];
    s->needed_for_output = 0u;
    if (out_frame) {
        out_frame->dpb_slot = (uint32_t)best;
        out_frame->poc = s->poc;
        out_frame->width = s->width;
        out_frame->height = s->height;
        out_frame->bit_depth = s->bit_depth;
        out_frame->is_irap = s->is_irap;
        out_frame->is_ref = s->used_for_reference ? 1u : 0u;
    }
    return 1;
}

static void drain_all_hevc_display_frames(struct NvdecHevcCore *core,
                                          struct NvdecHevcDecodeOutput *out) {
    struct NvdecHevcDisplayFrame df;
    while (pop_lowest_hevc_display_frame(core, &df)) {
        if (out && out->display_count < NVDEC_HEVC_DPB_SLOTS) {
            out->display_frames[out->display_count++] = df;
        }
    }
}

static void count_hevc_dpb(const struct NvdecHevcCore *core,
                           uint32_t *out_in_use,
                           uint32_t *out_needed_output) {
    uint32_t in_use = 0u, needed = 0u;
    for (uint32_t i = 0u; i < NVDEC_HEVC_DPB_SLOTS; i++) {
        if (core->dpb[i].used_for_reference || core->dpb[i].needed_for_output) in_use++;
        if (core->dpb[i].needed_for_output) needed++;
    }
    if (out_in_use) *out_in_use = in_use;
    if (out_needed_output) *out_needed_output = needed;
}

static int find_hevc_dpb_by_poc(const struct NvdecHevcCore *core, int32_t target_poc) {
    for (uint32_t i = 0u; i < NVDEC_HEVC_DPB_SLOTS; i++) {
        if (core->dpb[i].used_for_reference && core->dpb[i].poc == target_poc) {
            return (int)i;
        }
    }
    return -1;
}

static int find_hevc_dpb_by_poc_lsb(const struct NvdecHevcCore *core,
                                    uint32_t target_lsb,
                                    uint32_t lsb_mask) {
    for (uint32_t i = 0u; i < NVDEC_HEVC_DPB_SLOTS; i++) {
        if (core->dpb[i].used_for_reference &&
            (((uint32_t)core->dpb[i].poc) & lsb_mask) == target_lsb) {
            return (int)i;
        }
    }
    return -1;
}

static void apply_hevc_rps_and_build_lists(struct NvdecHevcCore *core,
                                           const struct NvdecHevcSps *sps,
                                           const struct NvdecHevcSliceHeader *sh,
                                           int32_t curr_poc,
                                           uint8_t out_st_before[16],
                                           uint32_t *out_n_st_before,
                                           uint8_t out_st_after[16],
                                           uint32_t *out_n_st_after,
                                           uint8_t out_lt_curr[16],
                                           uint32_t *out_n_lt_curr,
                                           struct NvdecHevcDecodeOutput *out) {
    *out_n_st_before = 0u;
    *out_n_st_after = 0u;
    *out_n_lt_curr = 0u;

    if (sh->is_idr || sh->is_bla) {
        if (!sh->no_output_of_prior_pics_flag) {
            drain_all_hevc_display_frames(core, out);
        }
        for (uint32_t i = 0u; i < NVDEC_HEVC_DPB_SLOTS; i++) {
            core->dpb[i].used_for_reference = 0u;
            core->dpb[i].is_long_term = 0u;
            if (sh->no_output_of_prior_pics_flag) {
                core->dpb[i].needed_for_output = 0u;
            }
        }
        return;
    }

    const struct NvdecHevcStRps *st = sh->short_term_ref_pic_set_sps_flag
        ? &sps->st_rps[sh->short_term_ref_pic_set_idx]
        : &sh->inline_st_rps;
    const uint32_t max_poc_lsb = 1u << ((uint32_t)sps->log2_max_pic_order_cnt_lsb_minus4 + 4u);
    const uint32_t lsb_mask = max_poc_lsb - 1u;

    uint8_t keep_st[NVDEC_HEVC_DPB_SLOTS] = {};
    uint8_t keep_lt[NVDEC_HEVC_DPB_SLOTS] = {};

    /* Match long-term RPS entries first (ITU-T H.265 8.3.2) */
    for (uint32_t i = 0u; i < sh->num_lt_pics; i++) {
        int slot = -1;
        if (sh->delta_poc_msb_present_flag[i]) {
            int64_t poc_lt = (int64_t)curr_poc -
                             (int64_t)sh->delta_poc_msb_cycle_lt[i] * (int64_t)max_poc_lsb -
                             (int64_t)(((uint32_t)curr_poc) & lsb_mask) +
                             (int64_t)sh->poc_lsb_lt[i];
            slot = find_hevc_dpb_by_poc(core, clamp_hevc_i64_to_i32(poc_lt));
        } else {
            slot = find_hevc_dpb_by_poc_lsb(core, sh->poc_lsb_lt[i], lsb_mask);
        }
        if (slot >= 0) {
            keep_lt[slot] = 1u;
            if (sh->used_by_curr_pic_lt_flag[i] && *out_n_lt_curr < 16u) {
                out_lt_curr[(*out_n_lt_curr)++] = (uint8_t)slot;
            }
        }
    }

    /* Match short-term negative (StCurrBefore / StFoll) */
    for (uint32_t i = 0u; i < st->num_negative_pics; i++) {
        int32_t tpoc = clamp_hevc_i64_to_i32((int64_t)curr_poc + (int64_t)st->delta_poc_s0[i]);
        int slot = find_hevc_dpb_by_poc(core, tpoc);
        if (slot >= 0 && !keep_lt[slot]) {
            keep_st[slot] = 1u;
            if (st->used_s0[i] && *out_n_st_before < 16u) {
                out_st_before[(*out_n_st_before)++] = (uint8_t)slot;
            }
        }
    }

    /* Match short-term positive (StCurrAfter / StFoll) */
    for (uint32_t i = 0u; i < st->num_positive_pics; i++) {
        int32_t tpoc = clamp_hevc_i64_to_i32((int64_t)curr_poc + (int64_t)st->delta_poc_s1[i]);
        int slot = find_hevc_dpb_by_poc(core, tpoc);
        if (slot >= 0 && !keep_lt[slot]) {
            keep_st[slot] = 1u;
            if (st->used_s1[i] && *out_n_st_after < 16u) {
                out_st_after[(*out_n_st_after)++] = (uint8_t)slot;
            }
        }
    }

    /* Mark any DPB picture not included in the current RPS as unused for reference */
    for (uint32_t i = 0u; i < NVDEC_HEVC_DPB_SLOTS; i++) {
        if (keep_lt[i]) {
            core->dpb[i].used_for_reference = 1u;
            core->dpb[i].is_long_term = 1u;
        } else if (keep_st[i]) {
            core->dpb[i].used_for_reference = 1u;
            core->dpb[i].is_long_term = 0u;
        } else {
            core->dpb[i].used_for_reference = 0u;
            core->dpb[i].is_long_term = 0u;
        }
    }
}

static uint32_t allocate_hevc_dpb_slot(struct NvdecHevcCore *core,
                                       const struct NvdecHevcSps *sps,
                                       struct NvdecHevcDecodeOutput *out) {
    const uint32_t max_sub = sps->max_sub_layers_minus1;
    const uint32_t max_reorder = sps->max_num_reorder_pics[max_sub];
    const uint32_t max_dec_buf = (uint32_t)sps->max_dec_pic_buffering_minus1[max_sub] + 1u;

    /* Pre-decode bumping (ITU-T H.265 C.5.2.2) */
    for (;;) {
        uint32_t in_use = 0u, needed = 0u;
        count_hevc_dpb(core, &in_use, &needed);
        if (needed <= max_reorder && in_use < max_dec_buf && in_use < NVDEC_HEVC_DPB_SLOTS) {
            break;
        }
        struct NvdecHevcDisplayFrame df;
        if (!pop_lowest_hevc_display_frame(core, &df)) {
            break;
        }
        if (out && out->display_count < NVDEC_HEVC_DPB_SLOTS) {
            out->display_frames[out->display_count++] = df;
        }
    }

    for (uint32_t i = 0u; i < NVDEC_HEVC_DPB_SLOTS; i++) {
        if (!core->dpb[i].used_for_reference && !core->dpb[i].needed_for_output) {
            return i;
        }
    }

    /* Fallback if stream violates max_dec_pic_buffering: evict oldest slot */
    uint32_t victim = 0u;
    uint64_t best_seq = core->dpb[0].decode_seq;
    for (uint32_t i = 1u; i < NVDEC_HEVC_DPB_SLOTS; i++) {
        if (core->dpb[i].decode_seq < best_seq) {
            best_seq = core->dpb[i].decode_seq;
            victim = i;
        }
    }
    memset(&core->dpb[victim], 0, sizeof(core->dpb[victim]));
    return victim;
}

int nvdec_hevc_core_decode_au(struct NvdecHevcCore *core,
                              const uint8_t *au_data,
                              size_t au_len,
                              uint32_t nal_length_size,
                              uint8_t *out_bitstream,
                              size_t out_bitstream_cap,
                              uint32_t *out_slice_offsets,
                              uint32_t max_slice_offsets,
                              struct NvdecHevcDecodeOutput *out) {
    if (!core || !au_data || au_len == 0u || !out_bitstream ||
        !out_slice_offsets || max_slice_offsets < 2u || !out) {
        return -1;
    }
    memset(out, 0, sizeof(*out));

    struct NvdecHevcNalu nalus[NVDEC_HEVC_MAX_NALUS_PER_AU];
    size_t n_nalus = 0u;
    if (nvdec_hevc_split_nalus(au_data, au_len, nal_length_size,
                               nalus, NVDEC_HEVC_MAX_NALUS_PER_AU, &n_nalus) != 0 ||
        n_nalus == 0u) {
        return -2;
    }

    struct NvdecHevcSliceHeader first_sh;
    memset(&first_sh, 0, sizeof(first_sh));
    const struct NvdecHevcSps *active_sps = NULL;
    const struct NvdecHevcPps *active_pps = NULL;
    int got_first_slice = 0;

    size_t packed_len = 0u;
    uint32_t slice_cnt = 0u;

    for (size_t i = 0u; i < n_nalus; i++) {
        const uint8_t nt = nalus[i].nal_unit_type;
        if (nt == NVDEC_HEVC_NAL_VPS) {
            if (nvdec_hevc_core_parse_vps(core, nalus[i].data, nalus[i].size) != 0) return -3;
        } else if (nt == NVDEC_HEVC_NAL_SPS) {
            if (nvdec_hevc_core_parse_sps(core, nalus[i].data, nalus[i].size) != 0) return -4;
        } else if (nt == NVDEC_HEVC_NAL_PPS) {
            if (nvdec_hevc_core_parse_pps(core, nalus[i].data, nalus[i].size) != 0) return -5;
        } else if (nt <= 21u) { /* VCL slice segment NALU */
            struct NvdecHevcSliceHeader sh;
            const struct NvdecHevcSps *sps = NULL;
            const struct NvdecHevcPps *pps = NULL;
            if (parse_hevc_slice_header(core, &nalus[i], &sh, &sps, &pps) != 0) {
                return -6;
            }
            if (!got_first_slice) {
                if (sh.dependent_slice_segment_flag) {
                    return -6; /* First slice segment of picture cannot be dependent */
                }
                first_sh = sh;
                active_sps = sps;
                active_pps = pps;
                got_first_slice = 1;
            }
            if (slice_cnt + 1u >= max_slice_offsets) {
                break;
            }
            if (packed_len + 3u + nalus[i].size + 32u > out_bitstream_cap) {
                return -7;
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
        return -8;
    }

    /* Append 16-byte HEVC EOS + zero pad to 16-byte alignment */
    static const uint8_t kHevcEos16[16] = {
        0x00u, 0x00u, 0x01u, 0x48u, 0x01u, 0x00u, 0x00u, 0x01u,
        0x48u, 0x01u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u,
    };
    if (packed_len + sizeof(kHevcEos16) + 16u > out_bitstream_cap) {
        return -7;
    }
    memcpy(out_bitstream + packed_len, kHevcEos16, sizeof(kHevcEos16));
    packed_len += sizeof(kHevcEos16);
    while ((packed_len & 15u) != 0u) {
        out_bitstream[packed_len++] = 0x00u;
    }
    out_slice_offsets[slice_cnt] = (uint32_t)packed_len;

    const int32_t curr_poc = compute_hevc_poc(core, active_sps, &first_sh);

    uint8_t st_before[16] = {}, st_after[16] = {}, lt_curr[16] = {};
    uint32_t n_st_before = 0u, n_st_after = 0u, n_lt_curr = 0u;
    apply_hevc_rps_and_build_lists(core, active_sps, &first_sh, curr_poc,
                                   st_before, &n_st_before,
                                   st_after, &n_st_after,
                                   lt_curr, &n_lt_curr, out);

    const uint32_t curr_slot = allocate_hevc_dpb_slot(core, active_sps, out);

    /* Construct initial L0 & L1 reference picture index lists (ITU-T H.265 8.3.4) */
    uint8_t init_l0[16], init_l1[16];
    uint32_t n0 = 0u, n1 = 0u;
    for (uint32_t i = 0u; i < n_st_before && n0 < 16u; i++) init_l0[n0++] = st_before[i];
    for (uint32_t i = 0u; i < n_st_after  && n0 < 16u; i++) init_l0[n0++] = st_after[i];
    for (uint32_t i = 0u; i < n_lt_curr   && n0 < 16u; i++) init_l0[n0++] = lt_curr[i];

    for (uint32_t i = 0u; i < n_st_after  && n1 < 16u; i++) init_l1[n1++] = st_after[i];
    for (uint32_t i = 0u; i < n_st_before && n1 < 16u; i++) init_l1[n1++] = st_before[i];
    for (uint32_t i = 0u; i < n_lt_curr   && n1 < 16u; i++) init_l1[n1++] = lt_curr[i];

    if (n0 == 0u) {
        memset(init_l0, (int)curr_slot, sizeof(init_l0));
    } else {
        for (uint32_t i = n0; i < 16u; i++) init_l0[i] = init_l0[i % n0];
    }
    if (n1 == 0u) {
        memset(init_l1, (int)curr_slot, sizeof(init_l1));
    } else {
        for (uint32_t i = n1; i < 16u; i++) init_l1[i] = init_l1[i % n1];
    }

    /* Count active DPB references, longtermflag (bit 15 - idx), and RefDiffPicOrderCnts */
    uint16_t lt_mask = 0u;
    int16_t poc_diffs[16] = {};
    uint32_t active_refs = 0u;
    for (uint32_t i = 0u; i < NVDEC_HEVC_DPB_SLOTS; i++) {
        if (core->dpb[i].used_for_reference) {
            active_refs++;
            if (core->dpb[i].is_long_term) {
                lt_mask |= (uint16_t)(1u << (15u - i));
            }
            poc_diffs[i] = clamp_poc_diff_i16((int64_t)curr_poc - (int64_t)core->dpb[i].poc);
        }
    }

    const uint32_t bit_depth = (uint32_t)active_sps->bit_depth_luma_minus8 + 8u;
    const uint32_t bpp = (active_sps->bit_depth_luma_minus8 > 0u ||
                          active_sps->bit_depth_chroma_minus8 > 0u) ? 2u : 1u;
    const uint32_t pitch = NVDEC_ALIGN_256((uint32_t)active_sps->pic_width_in_luma_samples * bpp);

    struct NvdecHevcPicParams *pp = &out->pic_params;
    pp->stream_len = (uint32_t)packed_len;
    pp->gob_height_log2 = 0u;
    pp->sw_start_code_e = 1u;
    pp->disp_output_mode = (bpp == 2u) ? 1u : 0u;
    pp->pitch_luma = pitch;
    pp->pitch_chroma = pitch;
    pp->colmv_buf_size_bytes = nvdec_hevc_colmv_pic_size(active_sps->pic_width_in_luma_samples,
                                                         active_sps->pic_height_in_luma_samples);
    nvdec_hevc_compute_filter_offsets(active_sps->pic_width_in_luma_samples,
                                      active_sps->pic_height_in_luma_samples,
                                      &pp->sao_buf_offset_bytes,
                                      &pp->bsd_ctrl_offset_bytes,
                                      &pp->flt_above_offset_bytes,
                                      &pp->sao_above_offset_bytes,
                                      &pp->filter_buf_total_bytes);

    /* Copy SPS & PPS parameters */
    pp->pic_width_in_luma_samples = active_sps->pic_width_in_luma_samples;
    pp->pic_height_in_luma_samples = active_sps->pic_height_in_luma_samples;
    pp->chroma_format_idc = active_sps->chroma_format_idc;
    pp->bit_depth_luma_minus8 = active_sps->bit_depth_luma_minus8;
    pp->bit_depth_chroma_minus8 = active_sps->bit_depth_chroma_minus8;
    pp->log2_min_luma_coding_block_size_minus3 = active_sps->log2_min_luma_coding_block_size_minus3;
    pp->log2_diff_max_min_luma_coding_block_size = active_sps->log2_diff_max_min_luma_coding_block_size;
    pp->log2_min_luma_transform_block_size_minus2 = active_sps->log2_min_luma_transform_block_size_minus2;
    pp->log2_diff_max_min_luma_transform_block_size = active_sps->log2_diff_max_min_luma_transform_block_size;
    pp->max_transform_hierarchy_depth_inter = active_sps->max_transform_hierarchy_depth_inter;
    pp->max_transform_hierarchy_depth_intra = active_sps->max_transform_hierarchy_depth_intra;
    pp->scaling_list_enabled_flag = active_sps->scaling_list_enabled_flag;
    pp->amp_enabled_flag = active_sps->amp_enabled_flag;
    pp->sample_adaptive_offset_enabled_flag = active_sps->sample_adaptive_offset_enabled_flag;
    pp->pcm_enabled_flag = active_sps->pcm_enabled_flag;
    pp->pcm_sample_bit_depth_luma_minus1 = active_sps->pcm_sample_bit_depth_luma_minus1;
    pp->pcm_sample_bit_depth_chroma_minus1 = active_sps->pcm_sample_bit_depth_chroma_minus1;
    pp->log2_min_pcm_luma_coding_block_size_minus3 = active_sps->log2_min_pcm_luma_coding_block_size_minus3;
    pp->log2_diff_max_min_pcm_luma_coding_block_size = active_sps->log2_diff_max_min_pcm_luma_coding_block_size;
    pp->pcm_loop_filter_disabled_flag = active_sps->pcm_loop_filter_disabled_flag;
    pp->sps_temporal_mvp_enabled_flag = active_sps->sps_temporal_mvp_enabled_flag;
    pp->strong_intra_smoothing_enabled_flag = active_sps->strong_intra_smoothing_enabled_flag;
    pp->separate_colour_plane_flag = active_sps->separate_colour_plane_flag;
    pp->log2_max_pic_order_cnt_lsb_minus4 = active_sps->log2_max_pic_order_cnt_lsb_minus4;
    pp->num_short_term_ref_pic_sets = active_sps->num_short_term_ref_pic_sets;
    pp->long_term_ref_pics_present_flag = active_sps->long_term_ref_pics_present_flag;
    pp->num_long_term_ref_pics_sps = active_sps->num_long_term_ref_pics_sps;

    pp->dependent_slice_segments_enabled_flag = active_pps->dependent_slice_segments_enabled_flag;
    pp->output_flag_present_flag = active_pps->output_flag_present_flag;
    pp->num_extra_slice_header_bits = active_pps->num_extra_slice_header_bits;
    pp->sign_data_hiding_enabled_flag = active_pps->sign_data_hiding_enabled_flag;
    pp->cabac_init_present_flag = active_pps->cabac_init_present_flag;
    pp->num_ref_idx_l0_default_active_minus1 = active_pps->num_ref_idx_l0_default_active_minus1;
    pp->num_ref_idx_l1_default_active_minus1 = active_pps->num_ref_idx_l1_default_active_minus1;
    pp->init_qp_minus26 = active_pps->init_qp_minus26;
    pp->constrained_intra_pred_flag = active_pps->constrained_intra_pred_flag;
    pp->transform_skip_enabled_flag = active_pps->transform_skip_enabled_flag;
    pp->cu_qp_delta_enabled_flag = active_pps->cu_qp_delta_enabled_flag;
    pp->diff_cu_qp_delta_depth = active_pps->diff_cu_qp_delta_depth;
    pp->pps_cb_qp_offset = active_pps->pps_cb_qp_offset;
    pp->pps_cr_qp_offset = active_pps->pps_cr_qp_offset;
    pp->pps_beta_offset = (int8_t)(active_pps->pps_beta_offset_div2 * 2);
    pp->pps_tc_offset = (int8_t)(active_pps->pps_tc_offset_div2 * 2);
    pp->pps_slice_chroma_qp_offsets_present_flag = active_pps->pps_slice_chroma_qp_offsets_present_flag;
    pp->weighted_pred_flag = active_pps->weighted_pred_flag;
    pp->weighted_bipred_flag = active_pps->weighted_bipred_flag;
    pp->transquant_bypass_enabled_flag = active_pps->transquant_bypass_enabled_flag;
    pp->tiles_enabled_flag = active_pps->tiles_enabled_flag;
    pp->entropy_coding_sync_enabled_flag = active_pps->entropy_coding_sync_enabled_flag;
    pp->num_tile_columns_minus1 = active_pps->num_tile_columns_minus1;
    pp->num_tile_rows_minus1 = active_pps->num_tile_rows_minus1;
    pp->loop_filter_across_tiles_enabled_flag = active_pps->loop_filter_across_tiles_enabled_flag;
    pp->pps_loop_filter_across_slices_enabled_flag = active_pps->pps_loop_filter_across_slices_enabled_flag;
    pp->deblocking_filter_control_present_flag = active_pps->deblocking_filter_control_present_flag;
    pp->deblocking_filter_override_enabled_flag = active_pps->deblocking_filter_override_enabled_flag;
    pp->pps_deblocking_filter_disabled_flag = active_pps->pps_deblocking_filter_disabled_flag;
    pp->lists_modification_present_flag = active_pps->lists_modification_present_flag;
    pp->log2_parallel_merge_level_minus2 = active_pps->log2_parallel_merge_level_minus2;
    pp->slice_segment_header_extension_present_flag = active_pps->slice_segment_header_extension_present_flag;

    pp->num_ref_frames = (uint8_t)active_refs;
    pp->longtermflag = lt_mask;
    memcpy(pp->initreflistidxl0, init_l0, sizeof(init_l0));
    memcpy(pp->initreflistidxl1, init_l1, sizeof(init_l1));
    memcpy(pp->ref_diff_pic_order_cnts, poc_diffs, sizeof(poc_diffs));
    pp->idr_picture_flag = first_sh.is_idr;
    pp->rap_picture_flag = first_sh.is_irap;
    pp->curr_pic_idx = (uint8_t)curr_slot;
    pp->pattern_id = 0u;
    pp->sw_hdr_skip_length = first_sh.sw_hdr_skip_length;
    pp->num_delta_pocs_of_rps_idx = first_sh.num_delta_pocs_of_rps_idx;
    pp->num_bits_short_term_ref_pics_in_slice = first_sh.num_bits_short_term_ref_pics_in_slice;

    /* Pack GIP scaling list buffer (PPS overrides SPS, which falls back to ITU-T H.265 default) */
    if (active_sps->scaling_list_enabled_flag) {
        const struct NvdecHevcScalingData *sc = active_pps->pps_scaling_list_data_present_flag
            ? &active_pps->scaling
            : &active_sps->scaling;
        (void)nvdec_hevc_pack_scaling_list(sc->sl_4x4, sc->sl_8x8, sc->sl_16x16, sc->sl_32x32,
                                           sc->dc_16x16, sc->dc_32x32,
                                           out->scaling_list_blob, sizeof(out->scaling_list_blob));
    }

    /* Pack GIP tile sizes buffer */
    const uint32_t log2_ctb = (uint32_t)active_sps->log2_min_luma_coding_block_size_minus3 + 3u +
                              (uint32_t)active_sps->log2_diff_max_min_luma_coding_block_size;
    const uint32_t ctb_size = 1u << log2_ctb;
    const uint16_t ctb_w = (uint16_t)(((uint32_t)active_sps->pic_width_in_luma_samples + ctb_size - 1u) / ctb_size);
    const uint16_t ctb_h = (uint16_t)(((uint32_t)active_sps->pic_height_in_luma_samples + ctb_size - 1u) / ctb_size);
    (void)nvdec_hevc_pack_tile_sizes(ctb_w, ctb_h,
                                     active_pps->tiles_enabled_flag,
                                     active_pps->uniform_spacing_flag,
                                     (uint8_t)(active_pps->tiles_enabled_flag ? (active_pps->num_tile_columns_minus1 + 1u) : 1u),
                                     (uint8_t)(active_pps->tiles_enabled_flag ? (active_pps->num_tile_rows_minus1 + 1u) : 1u),
                                     active_pps->column_width_minus1,
                                     active_pps->row_height_minus1,
                                     out->tile_sizes_blob,
                                     sizeof(out->tile_sizes_blob));

    /* Insert current decoded picture into DPB slot (ITU-T H.265 8.3.2 & C.5.2.3) */
    struct NvdecHevcDpbSlot *cur = &core->dpb[curr_slot];
    memset(cur, 0, sizeof(*cur));
    cur->used_for_reference = 1u;
    cur->is_long_term = 0u;
    cur->needed_for_output = first_sh.pic_output_flag;
    cur->is_irap = first_sh.is_irap;
    cur->bit_depth = (uint8_t)bit_depth;
    cur->poc = curr_poc;
    cur->width = active_sps->display_width;
    cur->height = active_sps->display_height;
    cur->decode_seq = ++core->decode_seq_counter;

    /* Post-decode bumping when reorder buffer exceeds max_num_reorder_pics */
    const uint32_t max_sub = active_sps->max_sub_layers_minus1;
    const uint32_t max_reorder = active_sps->max_num_reorder_pics[max_sub];
    const uint32_t max_dec_buf = (uint32_t)active_sps->max_dec_pic_buffering_minus1[max_sub] + 1u;
    for (;;) {
        uint32_t in_use = 0u, needed = 0u;
        count_hevc_dpb(core, &in_use, &needed);
        if (needed <= max_reorder && in_use <= max_dec_buf) {
            break;
        }
        struct NvdecHevcDisplayFrame df;
        if (!pop_lowest_hevc_display_frame(core, &df)) {
            break;
        }
        if (out->display_count < NVDEC_HEVC_DPB_SLOTS) {
            out->display_frames[out->display_count++] = df;
        }
    }

    out->slice = first_sh;
    out->packed_bitstream_len = (uint32_t)packed_len;
    out->slice_count = slice_cnt;
    out->curr_pic_idx = curr_slot;
    out->active_ref_count = active_refs;
    out->display_width = active_sps->display_width;
    out->display_height = active_sps->display_height;
    out->bit_depth = bit_depth;
    out->curr_poc = curr_poc;
    core->active_sps_id = (int32_t)active_sps->sps_id;
    core->active_pps_id = (int32_t)active_pps->pps_id;
    return 0;
}

int nvdec_hevc_core_flush(struct NvdecHevcCore *core,
                          struct NvdecHevcDisplayFrame *out_frames,
                          uint32_t max_frames,
                          uint32_t *out_count) {
    if (!core || !out_count || (max_frames > 0u && !out_frames)) {
        return -1;
    }
    uint32_t emitted = 0u;
    struct NvdecHevcDisplayFrame df;
    while (emitted < max_frames && pop_lowest_hevc_display_frame(core, &df)) {
        out_frames[emitted++] = df;
    }
    *out_count = emitted;
    return 0;
}
