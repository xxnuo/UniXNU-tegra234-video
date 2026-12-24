#include "TegraNvencHw.h"

#include <string.h>

static inline uint32_t read_le32(const uint8_t *p) {
    return ((uint32_t)p[0]) |
           ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

int tegra_nvenc_parse_fw_header(const void *fw_data,
                                size_t fw_size,
                                struct TegraFalconFwHeader *out) {
    if (!fw_data || !out || fw_size < sizeof(struct TegraFalconFwHeader)) {
        return -1;
    }
    const uint8_t *b = (const uint8_t *)fw_data;
    out->bin_magic     = read_le32(b + 0);
    out->bin_version   = read_le32(b + 4);
    out->bin_size      = read_le32(b + 8);
    out->header_offset = read_le32(b + 12);
    out->data_offset   = read_le32(b + 16);
    out->data_size     = read_le32(b + 20);
    out->num_apps      = read_le32(b + 24);

    if (out->bin_size == 0u || (size_t)out->bin_size > fw_size) {
        return -2;
    }
    if ((size_t)out->data_offset + (size_t)out->data_size > fw_size) {
        return -3;
    }
    return 0;
}

static inline int emit_method(uint32_t *out, uint32_t max_words, uint32_t *pos,
                              uint32_t method_byte_offset, uint32_t value) {
    if (*pos + 4u > max_words) {
        return -1;
    }
    out[(*pos)++] = host1x_op_nonincr(TEGRA_THI_METHOD_OFFSET, 1u);
    out[(*pos)++] = method_byte_offset >> 2;
    out[(*pos)++] = host1x_op_nonincr(TEGRA_THI_METHOD_DATA, 1u);
    out[(*pos)++] = value;
    return 0;
}

int tegra_nvenc_build_c7b7_gather(const struct TegraNvencJobParams *params,
                                  uint32_t *out_words,
                                  uint32_t max_words,
                                  uint32_t *out_num_words) {
    if (!params || !out_words || !out_num_words) {
        return -1;
    }
    uint32_t pos = 0u;
    if (emit_method(out_words, max_words, &pos,
                    NVC7B7_SET_APPLICATION_ID, params->app_id) != 0) return -1;
    if (emit_method(out_words, max_words, &pos,
                    NVC7B7_SET_WATCHDOG_TIMER, params->watchdog_cycles) != 0) return -1;
    if (params->ref_pic0_luma_iova != 0ULL) {
        if (emit_method(out_words, max_words, &pos,
                        NVC7B7_SET_IN_REF_PIC0_LUMA,
                        (uint32_t)(params->ref_pic0_luma_iova >> 8)) != 0) return -1;
    }
    if (params->semaphore_iova != 0ULL) {
        if (emit_method(out_words, max_words, &pos,
                        NVC7B7_SEMAPHORE_A,
                        (uint32_t)((params->semaphore_iova >> 32) & 0xffu)) != 0) return -1;
        if (emit_method(out_words, max_words, &pos,
                        NVC7B7_SEMAPHORE_B,
                        (uint32_t)(params->semaphore_iova & 0xffffffffULL)) != 0) return -1;
        if (emit_method(out_words, max_words, &pos,
                        NVC7B7_SEMAPHORE_C, params->semaphore_payload) != 0) return -1;
    }
    if (emit_method(out_words, max_words, &pos, NVC7B7_EXECUTE, 1u) != 0) return -1;
    if (params->semaphore_iova != 0ULL) {
        if (emit_method(out_words, max_words, &pos, NVC7B7_SEMAPHORE_D, 0u) != 0) return -1;
    }
    if (pos + 1u > max_words) {
        return -1;
    }
    out_words[pos++] = host1x_op_imm_incr_syncpt(1u, params->syncpt_id);
    *out_num_words = pos;
    return 0;
}
