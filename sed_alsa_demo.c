/*
 * Production-style ALSA live capture + multi-consumer dispatch + Rockchip SED demo.
 *
 * Architecture:
 *   [ALSA Capture Thread (libasound, 48kHz/2ch/S16_LE)]
 *          |
 *          +---> [SED Consumer RingBuffer (48k->16k, 256 samples/frame)] ---> [SED Worker Thread]
 *          +---> [Other Consumers: VQE / ASR / Encoder ...]  (extensible hook in dispatch_pcm_frame)
 *
 * Build (aarch64 Linux):
 *   aarch64-none-linux-gnu-gcc -O2 sed_alsa_demo.c \
 *       -I. -I<sysroot>/usr/include \
 *       -L. -L<sysroot>/usr/lib \
 *       -lrkaudio_detect -lrkaudio_common -lrkaudio_nn -lasound \
 *       -lstdc++ -lpthread -lm -ldl -Wl,-rpath,'$ORIGIN' \
 *       -o rkaudio_sed_alsa_demo
 */

#include <alsa/asoundlib.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "rkaudio_sed.h"

#define SED_SAMPLE_RATE    16000
#define SED_FRAME_SAMPLES  256                       /* 16 ms @ 16 kHz */
#define CAP_SAMPLE_RATE    48000
#define DECIM_FACTOR       (CAP_SAMPLE_RATE / SED_SAMPLE_RATE) /* 3 */
#define CAP_PERIOD_FRAMES  (SED_FRAME_SAMPLES * DECIM_FACTOR)  /* 768 frames = 16 ms @ 48 kHz */
#define RB_CAPACITY_FRAMES 128                       /* ~2.0 s buffer for SED consumer */

/* ---------------- Thread-safe RingBuffer for 256-sample 16kHz frames ---------------- */
typedef struct {
    int16_t         slots[RB_CAPACITY_FRAMES][SED_FRAME_SAMPLES];
    size_t          head;
    size_t          tail;
    size_t          count;
    int             stopped;
    uint64_t        dropped;
    pthread_mutex_t mtx;
    pthread_cond_t  cond;
} SedRingBuf;

static void rb_init(SedRingBuf *rb)
{
    memset(rb, 0, sizeof(*rb));
    pthread_mutex_init(&rb->mtx, NULL);
    pthread_cond_init(&rb->cond, NULL);
}

static void rb_destroy(SedRingBuf *rb)
{
    pthread_mutex_destroy(&rb->mtx);
    pthread_cond_destroy(&rb->cond);
}

static void rb_push(SedRingBuf *rb, const int16_t *frame)
{
    pthread_mutex_lock(&rb->mtx);
    if (rb->count == RB_CAPACITY_FRAMES) {
        /* Drop oldest frame so ALSA capture thread is never blocked */
        rb->head = (rb->head + 1) % RB_CAPACITY_FRAMES;
        rb->count--;
        rb->dropped++;
    }
    memcpy(rb->slots[rb->tail], frame, SED_FRAME_SAMPLES * sizeof(int16_t));
    rb->tail = (rb->tail + 1) % RB_CAPACITY_FRAMES;
    rb->count++;
    pthread_cond_signal(&rb->cond);
    pthread_mutex_unlock(&rb->mtx);
}

static int rb_pop(SedRingBuf *rb, int16_t *out_frame)
{
    pthread_mutex_lock(&rb->mtx);
    while (rb->count == 0 && !rb->stopped) {
        pthread_cond_wait(&rb->cond, &rb->mtx);
    }
    if (rb->count == 0 && rb->stopped) {
        pthread_mutex_unlock(&rb->mtx);
        return 0;
    }
    memcpy(out_frame, rb->slots[rb->head], SED_FRAME_SAMPLES * sizeof(int16_t));
    rb->head = (rb->head + 1) % RB_CAPACITY_FRAMES;
    rb->count--;
    pthread_mutex_unlock(&rb->mtx);
    return 1;
}

static void rb_stop(SedRingBuf *rb)
{
    pthread_mutex_lock(&rb->mtx);
    rb->stopped = 1;
    pthread_cond_broadcast(&rb->cond);
    pthread_mutex_unlock(&rb->mtx);
}

/* ---------------- Application Context ---------------- */
typedef struct {
    const char *alsa_dev;
    char       *model_path;
    int         cap_ch;
    int         pick_ch;
    int         duration_sec;
    SedRingBuf  sed_rb;
    void       *st_sed;
    uint64_t    sed_frames;
    int         bcd_frames;
} AppCtx;

static volatile sig_atomic_t g_running = 1;
static void on_signal(int sig) { (void)sig; g_running = 0; }

/*
 * Central PCM fan-out point:
 * Every 16ms (768 frames @ 48kHz), the capture thread delivers raw interleaved PCM here.
 * Add other consumers (VQE / AEC / ASR / Encoder) here by pushing to their own ring buffers.
 */
static void dispatch_pcm_frame(AppCtx *ctx, const int16_t *raw_48k, size_t frames_48k)
{
    /* Consumer 1: Rockchip SED (extract mic channel + 3:1 downsample 48kHz -> 16kHz) */
    if (frames_48k == CAP_PERIOD_FRAMES) {
        int16_t pcm16k[SED_FRAME_SAMPLES];
        const int ch = ctx->cap_ch;
        const int pick = ctx->pick_ch;
        for (int i = 0; i < SED_FRAME_SAMPLES; i++) {
            int32_t s0 = raw_48k[(i * 3 + 0) * ch + pick];
            int32_t s1 = raw_48k[(i * 3 + 1) * ch + pick];
            int32_t s2 = raw_48k[(i * 3 + 2) * ch + pick];
            pcm16k[i] = (int16_t)((s0 + s1 + s2) / 3);
        }
        rb_push(&ctx->sed_rb, pcm16k);
    }

    /* Consumer 2 (example): push raw_48k (Mic + Ref) to VQE / ASR / Encoder ring buffer */
    /* vqe_rb_push(&ctx->vqe_rb, raw_48k, frames_48k); */
}

/* ---------------- ALSA Hardware Setup ---------------- */
static int open_alsa_capture(const char *dev, unsigned int rate, unsigned int channels,
                             snd_pcm_uframes_t period_frames, snd_pcm_t **out_handle)
{
    snd_pcm_t *pcm = NULL;
    snd_pcm_hw_params_t *hw = NULL;
    int err;

    if ((err = snd_pcm_open(&pcm, dev, SND_PCM_STREAM_CAPTURE, 0)) < 0) {
        fprintf(stderr, "snd_pcm_open(%s) failed: %s\n", dev, snd_strerror(err));
        return err;
    }

    snd_pcm_hw_params_alloca(&hw);
    snd_pcm_hw_params_any(pcm, hw);
    snd_pcm_hw_params_set_access(pcm, hw, SND_PCM_ACCESS_RW_INTERLEAVED);
    snd_pcm_hw_params_set_format(pcm, hw, SND_PCM_FORMAT_S16_LE);
    snd_pcm_hw_params_set_channels(pcm, hw, channels);

    unsigned int actual_rate = rate;
    snd_pcm_hw_params_set_rate_near(pcm, hw, &actual_rate, NULL);
    if (actual_rate != rate) {
        fprintf(stderr, "Warning: requested %u Hz, ALSA set %u Hz\n", rate, actual_rate);
    }

    snd_pcm_uframes_t period = period_frames;
    snd_pcm_uframes_t buffer = period_frames * 4;
    snd_pcm_hw_params_set_period_size_near(pcm, hw, &period, NULL);
    snd_pcm_hw_params_set_buffer_size_near(pcm, hw, &buffer);

    if ((err = snd_pcm_hw_params(pcm, hw)) < 0) {
        fprintf(stderr, "snd_pcm_hw_params failed: %s\n", snd_strerror(err));
        snd_pcm_close(pcm);
        return err;
    }

    if ((err = snd_pcm_prepare(pcm)) < 0) {
        fprintf(stderr, "snd_pcm_prepare failed: %s\n", snd_strerror(err));
        snd_pcm_close(pcm);
        return err;
    }

    *out_handle = pcm;
    return 0;
}

/* ---------------- SED Worker Thread ---------------- */
static void *sed_worker_thread(void *arg)
{
    AppCtx *ctx = (AppCtx *)arg;
    int16_t pcm16k[SED_FRAME_SAMPLES];
    RKAudioSedRes res;
    int prev_bcd = 0;

    while (rb_pop(&ctx->sed_rb, pcm16k)) {
        int16_t peak = 0;
        for (int i = 0; i < SED_FRAME_SAMPLES; i++) {
            int16_t v = pcm16k[i] < 0 ? (pcm16k[i] == -32768 ? 32767 : -pcm16k[i]) : pcm16k[i];
            if (v > peak) peak = v;
        }
        int ret = rkaudio_sed_process(ctx->st_sed, pcm16k, SED_FRAME_SAMPLES, &res);
        if (ret < 0) {
            fprintf(stderr, "rkaudio_sed_process error=%d\n", ret);
            continue;
        }
        if (res.bcd_res == 1) {
            ctx->bcd_frames++;
            if (!prev_bcd) {
                printf("[%.2fs] >>> BABY CRY DETECTED! (peak=%d, lsd=%.1f dB)\n",
                       ctx->sed_frames * 0.016, peak, rkaudio_sed_lsd_db(ctx->st_sed));
                fflush(stdout);
            }
        } else if (prev_bcd) {
            printf("[%.2fs] --- baby cry ended\n", ctx->sed_frames * 0.016);
            fflush(stdout);
        }
        if (ctx->sed_frames > 0 && (ctx->sed_frames % 62) == 0) {
            printf("[%.2fs] level: peak=%d, lsd=%.1f dB, bcd=%d (total_bcd=%d)\n",
                   ctx->sed_frames * 0.016, peak, rkaudio_sed_lsd_db(ctx->st_sed),
                   res.bcd_res, ctx->bcd_frames);
            fflush(stdout);
        }
        prev_bcd = (res.bcd_res == 1);
        ctx->sed_frames++;
    }
    return NULL;
}

int main(int argc, char *argv[])
{
    if (argc < 2) {
        printf("Usage: %s <model.mnn> [alsa_dev=hw:0,0] [duration_sec=0] [cap_ch=2] [pick_ch=0] [prob=0.70]\n", argv[0]);
        printf("Example:\n");
        printf("  %s DscFc_babycry.mnn hw:0,0 0 2 0 0.70\n", argv[0]);
        return -1;
    }

    AppCtx ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.model_path   = argv[1];
    ctx.alsa_dev     = (argc >= 3) ? argv[2] : "hw:0,0";
    ctx.duration_sec = (argc >= 4) ? atoi(argv[3]) : 0;
    ctx.cap_ch       = (argc >= 5) ? atoi(argv[4]) : 2;
    ctx.pick_ch      = (argc >= 6) ? atoi(argv[5]) : 0;
    float confirm_prob = (argc >= 7) ? (float)atof(argv[6]) : 0.70f;

    if (ctx.cap_ch < 1 || ctx.cap_ch > 8 || ctx.pick_ch < 0 || ctx.pick_ch >= ctx.cap_ch) {
        fprintf(stderr, "Invalid channel config: cap_ch=%d, pick_ch=%d\n", ctx.cap_ch, ctx.pick_ch);
        return -1;
    }

    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);

    /* 1. Initialize SED (identical to sed_main.c) */
    if (rkaudio_sed_bcd_model_set(ctx.model_path) != 0) {
        fprintf(stderr, "Failed to set model: %s\n", ctx.model_path);
        return -1;
    }
    RKAudioSedParam *sed_param = rkaudio_sed_param_init();
    if (!sed_param) {
        fprintf(stderr, "rkaudio_sed_param_init failed\n");
        return -1;
    }
    sed_param->sed_param->babycry_confirm_prob = confirm_prob;
    sed_param->agc_param->max_gain = 20.0f;
    ctx.st_sed = rkaudio_sed_init(SED_SAMPLE_RATE, 16, 1, sed_param);
    rkaudio_sed_param_destroy(sed_param);
    if (!ctx.st_sed) {
        fprintf(stderr, "rkaudio_sed_init failed\n");
        return -1;
    }
    unsigned char init_res = (unsigned char)rkaudio_sed_init_res(ctx.st_sed);
    if ((init_res & 0x04) == 0) {
        fprintf(stderr, "SED init failed (init_res=0x%02x)\n", init_res);
        rkaudio_sed_destroy(ctx.st_sed);
        return -1;
    }

    /* 2. Open ALSA capture device directly via libasound */
    snd_pcm_t *pcm = NULL;
    if (open_alsa_capture(ctx.alsa_dev, CAP_SAMPLE_RATE, (unsigned int)ctx.cap_ch,
                          CAP_PERIOD_FRAMES, &pcm) < 0) {
        rkaudio_sed_destroy(ctx.st_sed);
        return -1;
    }

    /* 3. Start SED consumer worker thread */
    rb_init(&ctx.sed_rb);
    pthread_t sed_tid;
    if (pthread_create(&sed_tid, NULL, sed_worker_thread, &ctx) != 0) {
        fprintf(stderr, "pthread_create failed\n");
        snd_pcm_close(pcm);
        rb_destroy(&ctx.sed_rb);
        rkaudio_sed_destroy(ctx.st_sed);
        return -1;
    }

    printf("\n[SED ALSA] Capturing %s (%uHz/%dch/S16_LE, pick=ch%d -> 16kHz SED)... Press Ctrl+C to stop.\n",
           ctx.alsa_dev, CAP_SAMPLE_RATE, ctx.cap_ch, ctx.pick_ch);
    fflush(stdout);

    /* 4. Single-point ALSA capture loop */
    int16_t *raw_buf = (int16_t *)calloc(CAP_PERIOD_FRAMES * (size_t)ctx.cap_ch, sizeof(int16_t));
    if (!raw_buf) {
        fprintf(stderr, "Out of memory allocating raw_buf\n");
        rb_stop(&ctx.sed_rb);
        pthread_join(sed_tid, NULL);
        snd_pcm_close(pcm);
        rb_destroy(&ctx.sed_rb);
        rkaudio_sed_destroy(ctx.st_sed);
        return -1;
    }
    uint64_t max_periods = (ctx.duration_sec > 0)
                           ? ((uint64_t)ctx.duration_sec * CAP_SAMPLE_RATE) / CAP_PERIOD_FRAMES
                           : 0;
    uint64_t period_cnt = 0;

    while (g_running && (max_periods == 0 || period_cnt < max_periods)) {
        snd_pcm_sframes_t n = snd_pcm_readi(pcm, raw_buf, CAP_PERIOD_FRAMES);
        if (n == -EPIPE) {
            fprintf(stderr, "[SED ALSA] Overrun (XRUN), recovering...\n");
            snd_pcm_prepare(pcm);
            continue;
        } else if (n < 0) {
            if (!g_running) break;
            fprintf(stderr, "[SED ALSA] snd_pcm_readi error: %s\n", snd_strerror((int)n));
            snd_pcm_prepare(pcm);
            continue;
        }
        if ((size_t)n == CAP_PERIOD_FRAMES) {
            dispatch_pcm_frame(&ctx, raw_buf, (size_t)n);
            period_cnt++;
        }
    }

    /* 5. Clean shutdown */
    rb_stop(&ctx.sed_rb);
    pthread_join(sed_tid, NULL);

    free(raw_buf);
    snd_pcm_close(pcm);
    rb_destroy(&ctx.sed_rb);
    rkaudio_sed_destroy(ctx.st_sed);

    printf("\n[SED ALSA] Stopped. Total=%.2fs, bcd_frames=%d, dropped_frames=%llu\n",
           ctx.sed_frames * 0.016, ctx.bcd_frames, (unsigned long long)ctx.sed_rb.dropped);
    return 0;
}
