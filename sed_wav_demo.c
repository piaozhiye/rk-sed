/*
 * Rockchip SED (Sound Event Detection / Baby Cry Detection) 离线 WAV 测试 Demo（纯 C，无 ALSA 依赖）
 *
 * 功能：
 *   1. 自带轻量 WAV 解析器（兼容含 LIST/JUNK 等扩展 chunk 的标准 16kHz 16-bit PCM WAV）
 *   2. 严格按 SDK 推荐顺序调用 rkaudio_sed_bcd_model_set -> rkaudio_sed_param_init ->
 *      rkaudio_sed_init -> rkaudio_sed_init_res 校验 -> rkaudio_jump_frame_set -> rkaudio_sed_process
 *   3. 统计 CPU 耗时、RTF、SNR/LSD/BCD 触发帧数与所有哭声时间段
 *   4. 可选导出 3 声道调试 WAV（ch0=SNR, ch1=LSD, ch2=BCD），便于在 Audacity 中与原音频对齐分析
 *
 * 交叉编译示例（Linux aarch64）：
 *   aarch64-linux-gnu-gcc -O2 -Wall -Wextra sed_wav_demo.c \
 *       -I./include -L./lib \
 *       -lrkaudio_detect -lrkaudio_common -lrkaudio_nn \
 *       -lstdc++ -lpthread -lm -ldl -Wl,-rpath,'$ORIGIN' \
 *       -o rkaudio_sed_wav_demo
 *
 * 运行示例：
 *   ./rkaudio_sed_wav_demo samples/babycry_30s.wav DscFc_babycry.mnn
 *   ./rkaudio_sed_wav_demo samples/babycry_30s.wav DscFc_babycry.mnn out_3ch.wav 5 1 0.75
 */

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "rkaudio_sed.h"

/* 部分版本 rkaudio_sed.h 未声明该函数，显式前向声明避免 -Wimplicit-function-declaration */
extern int rkaudio_jump_frame_set(void *st_, int tmp_jump_frame);

#define FRAME_SAMPLES 256 /* 固定 256 点/帧 @ 16kHz = 16ms */
#define MAX_SEGS      512

typedef struct {
    char     riff[4];
    uint32_t chunk_size;
    char     wave[4];
    char     fmt[4];
    uint32_t fmt_size;
    uint16_t audio_format;
    uint16_t num_channels;
    uint32_t sample_rate;
    uint32_t byte_rate;
    uint16_t block_align;
    uint16_t bits_per_sample;
    char     data[4];
    uint32_t data_size;
} __attribute__((packed)) WavHeader;

static int parse_wav_header(FILE *fp, int *sr, int *bits, int *ch, uint32_t *data_bytes)
{
    char id[4];
    uint32_t sz = 0;

    if (fread(id, 1, 4, fp) != 4 || memcmp(id, "RIFF", 4) != 0)
        return -1;
    if (fread(&sz, 4, 1, fp) != 1)
        return -1;
    if (fread(id, 1, 4, fp) != 4 || memcmp(id, "WAVE", 4) != 0)
        return -1;

    int got_fmt = 0;
    while (fread(id, 1, 4, fp) == 4 && fread(&sz, 4, 1, fp) == 1) {
        if (memcmp(id, "fmt ", 4) == 0) {
            uint16_t audio_fmt = 0, num_ch = 0, block_align = 0, bps = 0;
            uint32_t sample_rate = 0, byte_rate = 0;
            if (sz < 16)
                return -1;
            if (fread(&audio_fmt, 2, 1, fp) != 1 ||
                fread(&num_ch, 2, 1, fp) != 1 ||
                fread(&sample_rate, 4, 1, fp) != 1 ||
                fread(&byte_rate, 4, 1, fp) != 1 ||
                fread(&block_align, 2, 1, fp) != 1 ||
                fread(&bps, 2, 1, fp) != 1)
                return -1;
            if (audio_fmt != 1) {
                fprintf(stderr, "ERROR: Unsupported WAV format=%u (only PCM=1 supported)\n", audio_fmt);
                return -1;
            }
            if (sz > 16)
                fseek(fp, (long)((sz - 16) + (sz & 1U)), SEEK_CUR);
            *sr = (int)sample_rate;
            *bits = (int)bps;
            *ch = (int)num_ch;
            got_fmt = 1;
        } else if (memcmp(id, "data", 4) == 0) {
            if (!got_fmt)
                return -1;
            *data_bytes = sz;
            return 0;
        } else {
            fseek(fp, (long)(sz + (sz & 1U)), SEEK_CUR);
        }
    }
    return -1;
}

static void init_wav_header(WavHeader *hdr, int sr, int ch, uint32_t data_bytes)
{
    memcpy(hdr->riff, "RIFF", 4);
    hdr->chunk_size = 36 + data_bytes;
    memcpy(hdr->wave, "WAVE", 4);
    memcpy(hdr->fmt, "fmt ", 4);
    hdr->fmt_size = 16;
    hdr->audio_format = 1;
    hdr->num_channels = (uint16_t)ch;
    hdr->sample_rate = (uint32_t)sr;
    hdr->bits_per_sample = 16;
    hdr->block_align = (uint16_t)(ch * 2);
    hdr->byte_rate = (uint32_t)(sr * ch * 2);
    memcpy(hdr->data, "data", 4);
    hdr->data_size = data_bytes;
}

static double now_monotonic_sec(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

int main(int argc, char *argv[])
{
    if (argc < 3) {
        fprintf(stderr,
                "Usage: %s <in.wav> <model.mnn> [out_3ch.wav|-] [jump=20] [agc=1] [prob=0.75]\n"
                "  in.wav       : 16kHz 16-bit PCM WAV (mono or multi-ch, ch0 used)\n"
                "  model.mnn    : path to DscFc_babycry.mnn (or .rknn for NPU build)\n"
                "  out_3ch.wav  : optional 3-ch debug WAV (ch0=SNR, ch1=LSD, ch2=BCD); '-' to skip\n"
                "  jump         : rkaudio_jump_frame_set step (default 20; use 5 for lower latency)\n"
                "  agc          : 1=enable EN_AGC (default), 0=disable EN_AGC\n"
                "  prob         : babycry_confirm_prob in (0, 1) (default 0.75)\n",
                argv[0]);
        return 1;
    }

    const char *wav_path   = argv[1];
    const char *model_path = argv[2];
    const char *out_path   = (argc > 3 && strcmp(argv[3], "-") != 0) ? argv[3] : NULL;
    int   jump_frame       = (argc > 4) ? atoi(argv[4]) : JUMP_FRAME;
    int   enable_agc       = (argc > 5) ? atoi(argv[5]) : 1;
    float confirm_prob     = (argc > 6) ? (float)atof(argv[6]) : 0.75f;

    FILE *fin = fopen(wav_path, "rb");
    if (!fin) {
        perror("fopen in.wav");
        return 1;
    }

    int sr = 0, bits = 0, ch = 0;
    uint32_t data_bytes = 0;
    if (parse_wav_header(fin, &sr, &bits, &ch, &data_bytes) != 0) {
        fprintf(stderr, "ERROR: Invalid WAV header: %s\n", wav_path);
        fclose(fin);
        return 1;
    }
    if (sr != 16000 || bits != 16 || ch < 1) {
        fprintf(stderr, "ERROR: Expected 16000Hz 16-bit WAV, got %dHz %d-bit %dch\n", sr, bits, ch);
        fclose(fin);
        return 1;
    }

    /* 1. 设置模型路径（必须在 rkaudio_sed_init 之前调用） */
    if (rkaudio_sed_bcd_model_set((char *)model_path) != 0) {
        fprintf(stderr, "ERROR: rkaudio_sed_bcd_model_set(%s) failed\n", model_path);
        fclose(fin);
        return 1;
    }

    /* 2. 初始化默认参数并按需调整 */
    RKAudioSedParam *sed_param = rkaudio_sed_param_init();
    if (!sed_param) {
        fprintf(stderr, "ERROR: rkaudio_sed_param_init failed\n");
        fclose(fin);
        return 1;
    }
    if (enable_agc) {
        sed_param->model_en |= EN_AGC;
        sed_param->agc_param->max_gain = 15.0f;
    } else {
        sed_param->model_en &= ~EN_AGC;
    }
    sed_param->sed_param->babycry_confirm_prob = confirm_prob;

    /* 3. 创建 SED 实例（统一送入 16kHz 16-bit 单声道） */
    void *st_sed = rkaudio_sed_init(sr, bits, 1, sed_param);
    rkaudio_sed_param_destroy(sed_param);
    if (!st_sed) {
        fprintf(stderr, "ERROR: rkaudio_sed_init failed\n");
        fclose(fin);
        return 1;
    }

    /* 4. 校验初始化状态位（bit2=0x04 表示 SED 模型初始化成功） */
    unsigned char init_res = (unsigned char)rkaudio_sed_init_res(st_sed);
    rkaudio_jump_frame_set(st_sed, jump_frame);
    printf("[INIT] wav=%s (%dHz/%dbit/%dch) | init_res=0x%02x | jump=%d | agc=%d | prob=%.2f\n",
           wav_path, sr, bits, ch, init_res, jump_frame, enable_agc ? 1 : 0, confirm_prob);
    if ((init_res & 0x04) == 0) {
        fprintf(stderr, "ERROR: SED model init failed (init_res=0x%02x)\n", init_res);
        rkaudio_sed_destroy(st_sed);
        fclose(fin);
        return 1;
    }

    FILE *fout = NULL;
    if (out_path) {
        fout = fopen(out_path, "wb");
        if (!fout) {
            perror("fopen out_3ch.wav");
            rkaudio_sed_destroy(st_sed);
            fclose(fin);
            return 1;
        }
        WavHeader placeholder;
        memset(&placeholder, 0, sizeof(placeholder));
        fwrite(&placeholder, sizeof(placeholder), 1, fout);
    }

    short *raw_buf = (short *)malloc((size_t)FRAME_SAMPLES * (size_t)ch * sizeof(short));
    short mono_buf[FRAME_SAMPLES];
    short out_buf[FRAME_SAMPLES * 3];
    if (!raw_buf) {
        fprintf(stderr, "ERROR: Out of memory\n");
        if (fout) fclose(fout);
        rkaudio_sed_destroy(st_sed);
        fclose(fin);
        return 1;
    }

    RKAudioSedRes sed_res;
    memset(&sed_res, 0, sizeof(sed_res));

    int seg_start[MAX_SEGS], seg_end[MAX_SEGS], seg_cnt = 0;
    int frame_idx = 0, snr_cnt = 0, lsd_cnt = 0, bcd_cnt = 0;
    uint32_t out_data_bytes = 0;
    uint32_t bytes_left = data_bytes;
    const uint32_t frame_bytes = (uint32_t)(FRAME_SAMPLES * ch * (int)sizeof(short));

    double t0 = now_monotonic_sec();

    while (bytes_left >= frame_bytes) {
        size_t got = fread(raw_buf, sizeof(short), (size_t)(FRAME_SAMPLES * ch), fin);
        if (got < (size_t)(FRAME_SAMPLES * ch))
            break;
        bytes_left -= frame_bytes;

        if (ch == 1) {
            memcpy(mono_buf, raw_buf, FRAME_SAMPLES * sizeof(short));
        } else {
            for (int i = 0; i < FRAME_SAMPLES; i++)
                mono_buf[i] = raw_buf[i * ch];
        }

        rkaudio_sed_process(st_sed, mono_buf, FRAME_SAMPLES, &sed_res);

        if (sed_res.snr_res) snr_cnt++;
        if (sed_res.lsd_res) lsd_cnt++;
        if (sed_res.bcd_res == 1) {
            bcd_cnt++;
            if (seg_cnt == 0 || frame_idx - seg_end[seg_cnt - 1] > 5) {
                if (seg_cnt < MAX_SEGS) {
                    seg_start[seg_cnt] = frame_idx;
                    seg_end[seg_cnt] = frame_idx;
                    seg_cnt++;
                }
            } else {
                seg_end[seg_cnt - 1] = frame_idx;
            }
        }

        if (fout) {
            short s_val = sed_res.snr_res ? 10000 : 0;
            short l_val = sed_res.lsd_res ? 10000 : 0;
            short b_val = sed_res.bcd_res ? 10000 : 0;
            for (int i = 0; i < FRAME_SAMPLES; i++) {
                out_buf[i * 3 + 0] = s_val;
                out_buf[i * 3 + 1] = l_val;
                out_buf[i * 3 + 2] = b_val;
            }
            fwrite(out_buf, sizeof(short), FRAME_SAMPLES * 3, fout);
            out_data_bytes += FRAME_SAMPLES * 3 * (uint32_t)sizeof(short);
        }

        frame_idx++;
    }

    double dt = now_monotonic_sec() - t0;
    double audio_sec = (double)frame_idx * FRAME_SAMPLES / (double)sr;
    double rtf = (audio_sec > 0.0) ? (dt / audio_sec) : 0.0;

    if (fout) {
        WavHeader hdr;
        init_wav_header(&hdr, sr, 3, out_data_bytes);
        fseek(fout, 0, SEEK_SET);
        fwrite(&hdr, sizeof(hdr), 1, fout);
        fclose(fout);
    }

    free(raw_buf);
    rkaudio_sed_destroy(st_sed);
    fclose(fin);

    printf("[DONE] frames=%d (%.2fs) | wall=%.2fs (RTF=%.3f) | snr_cnt=%d | lsd_cnt=%d | bcd_cnt=%d\n",
           frame_idx, audio_sec, dt, rtf, snr_cnt, lsd_cnt, bcd_cnt);
    printf("[BCD ] %d segment(s)", seg_cnt);
    if (seg_cnt > 0) {
        printf(": ");
        for (int i = 0; i < seg_cnt; i++) {
            printf("%s%.2fs-%.2fs",
                   i ? ", " : "",
                   (double)seg_start[i] * FRAME_SAMPLES / (double)sr,
                   (double)seg_end[i] * FRAME_SAMPLES / (double)sr);
        }
    }
    printf("\n");

    return 0;
}
