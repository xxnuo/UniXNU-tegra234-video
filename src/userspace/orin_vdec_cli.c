#include "tegra234_video.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static uint8_t *read_file(const char *path, size_t *out_len) {
    FILE *fp = fopen(path, "rb");
    if (!fp) return NULL;
    fseek(fp, 0, SEEK_END);
    long sz = ftell(fp);
    if (sz <= 0) {
        fclose(fp);
        return NULL;
    }
    fseek(fp, 0, SEEK_SET);
    uint8_t *buf = (uint8_t *)malloc((size_t)sz);
    if (!buf) {
        fclose(fp);
        return NULL;
    }
    size_t n = fread(buf, 1, (size_t)sz, fp);
    fclose(fp);
    if (n != (size_t)sz) {
        free(buf);
        return NULL;
    }
    *out_len = n;
    return buf;
}

int main(int argc, char **argv) {
    uint32_t backend = T234_BACKEND_AUTO;
    int status_only = 0;
    int repeat = 1;
    const char *input = NULL;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--mock") == 0) {
            backend = T234_BACKEND_MOCK;
        } else if (strcmp(argv[i], "--hw") == 0) {
            backend = T234_BACKEND_HW;
        } else if (strcmp(argv[i], "--status") == 0) {
            status_only = 1;
        } else if (strcmp(argv[i], "--repeat") == 0 && i + 1 < argc) {
            repeat = atoi(argv[++i]);
            if (repeat < 1) repeat = 1;
        } else {
            input = argv[i];
        }
    }

    struct OrinVideoCaps caps;
    if (tegra234_video_query_caps(backend, &caps) != 0) {
        fprintf(stderr, "ERROR: failed to query Tegra234 NVDEC caps (backend=%u)\n", backend);
        return 1;
    }
    printf("NVDEC caps: abi=%u class=0x%x host1x_class=0x%x codecs=0x%x max=%ux%u %u-bit clk=%u kHz carveout=0x%llx syncpt=%u sid=0x%x ready=%u\n",
           caps.abi_version, caps.engine_class, caps.host1x_class, caps.codecs_mask,
           caps.max_width, caps.max_height, caps.max_bit_depth, caps.clock_khz,
           (unsigned long long)caps.carveout_base, caps.syncpt_id,
           caps.stream_id, caps.engine_ready);

    struct OrinVideoStatusResp st;
    if (tegra234_video_query_status(backend, &st) == 0) {
        printf("NVDEC status: booted=%u active=%u syncpt=%u debuginfo=0x%08x cpuctl=0x%08x br_retcode=0x%08x submitted=%llu completed=%llu\n",
               st.booted, st.active, st.syncpt_value,
               st.falcon_debuginfo, st.riscv_cpuctl, st.riscv_br_retcode,
               (unsigned long long)st.frames_submitted,
               (unsigned long long)st.frames_completed);
    }

    if (status_only || !input) {
        if (!status_only) {
            printf("Usage: %s [--mock|--hw] [--status] [h264_annexb_file]\n", argv[0]);
        }
        return 0;
    }

    size_t len = 0u;
    uint8_t *buf = read_file(input, &len);
    if (!buf) {
        fprintf(stderr, "ERROR: cannot read %s\n", input);
        return 2;
    }

    struct Tegra234DecodeConfig cfg = { ORIN_VIDEO_CODEC_H264, 0u, 0u, backend, 1u };
    Tegra234DecoderCtx *dec = tegra234_decoder_create(&cfg);
    if (!dec) {
        free(buf);
        fprintf(stderr, "ERROR: decoder create failed\n");
        return 3;
    }

    int rc = 0;
    for (int r = 0; r < repeat; r++) {
        struct Tegra234DecodedFrame frame;
        rc = tegra234_decoder_submit_annexb(dec, buf, len, 0u, &frame);
        if (rc != 0) {
            fprintf(stderr, "ERROR: submit failed (frame %d/%d) rc=%d\n", r + 1, repeat, rc);
            break;
        }
        printf("Decoded AU[%d]: %ux%u pitch=(%u,%u) gather_words=%u pic_setup=%llu fence=%u mbs_ok=%u mbs_err=%u cycles=%u err=0x%x y_stats(nz=%u min=%u max=%u avg=%u)\n",
               r, frame.width, frame.height, frame.y_pitch, frame.uv_pitch,
               frame.gather_words, (unsigned long long)frame.pic_setup_bytes,
               frame.syncpt_fence, frame.mbs_ok, frame.mbs_err,
               frame.cycle_count, frame.error_status,
               frame.y_nonzero, frame.y_min, frame.y_max, frame.y_avg);
    }
    tegra234_decoder_destroy(dec);
    free(buf);
    return (rc == 0) ? 0 : 4;
}
