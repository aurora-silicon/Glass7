// SPDX-License-Identifier: MIT
// macOS CoreAudio (AudioQueue) + deterministic headless PCM capture sink for Glass7.
#import <AudioToolbox/AudioToolbox.h>
#import <Foundation/Foundation.h>

#include "audio_host.h"

#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum {
    G7_AQ_NUM_BUFFERS       = 3,
    G7_AQ_BUFFER_MS         = 20,
    G7_DEFAULT_RATE_HZ      = 48000,
    G7_DEFAULT_CHANNELS     = 2,
    G7_DEFAULT_RING_FRAMES  = 16384,
    G7_DEFAULT_CAP_FRAMES   = 240000,
    G7_MAX_CHANNELS         = 8,
};

typedef struct {
    int                   initialized;
    uint32_t              mode;
    uint32_t              gain_q16;
    uint32_t              sample_rate;
    uint32_t              channels;

    // Lock-free SPSC ring buffer for real-time CoreAudio callback (frames)
    int16_t              *ring_pcm;
    uint32_t              ring_cap_frames;   // Always power of 2
    uint32_t              ring_mask;
    _Atomic uint64_t      ring_write_frames;
    _Atomic uint64_t      ring_read_frames;

    // Deterministic RAM capture buffer (optional / headless E2E)
    int16_t              *cap_pcm;
    uint32_t              cap_max_frames;
    uint32_t              cap_frames;
    uint32_t              cap_channels;
    uint32_t              cap_sample_rate;
    char                  wav_out_path[512];

    // CoreAudio AudioQueue state (live mode only)
    AudioQueueRef         aq;
    AudioQueueBufferRef   aq_bufs[G7_AQ_NUM_BUFFERS];
    uint32_t              aq_buf_frames;
    int                   aq_running;

    // Telemetry (atomics for callback-updated counters)
    _Atomic uint64_t      frames_submitted;
    _Atomic uint64_t      frames_played;
    _Atomic uint64_t      underruns;
    _Atomic uint64_t      overruns;
    _Atomic uint64_t      clipped_samples;
    _Atomic uint64_t      format_reconfigs;
    _Atomic int32_t       peak_abs;
} G7AudioHostState;

static G7AudioHostState g_au;

static uint32_t next_pow2_u32(uint32_t v)
{
    if (v <= 1024u)
        return 1024u;
    if (v > (1u << 20))
        return (1u << 20);
    v--;
    v |= v >> 1;
    v |= v >> 2;
    v |= v >> 4;
    v |= v >> 8;
    v |= v >> 16;
    return v + 1u;
}

static void write_le16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
}

static void write_le32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
    p[2] = (uint8_t)((v >> 16) & 0xFFu);
    p[3] = (uint8_t)((v >> 24) & 0xFFu);
}

// Strictly lock-free, allocation-free CoreAudio AudioQueue render callback.
static void aq_output_callback(void *user_data, AudioQueueRef aq, AudioQueueBufferRef buf)
{
    G7AudioHostState *s = (G7AudioHostState *)user_data;
    if (!s || !buf || !buf->mAudioData)
        return;

    uint32_t ch = s->channels ? s->channels : G7_DEFAULT_CHANNELS;
    uint32_t frame_bytes = ch * (uint32_t)sizeof(int16_t);
    uint32_t want_frames = buf->mAudioDataBytesCapacity / frame_bytes;
    int16_t *dst = (int16_t *)buf->mAudioData;

    uint64_t r = atomic_load_explicit(&s->ring_read_frames, memory_order_relaxed);
    uint64_t w = atomic_load_explicit(&s->ring_write_frames, memory_order_acquire);
    uint64_t avail = (w >= r) ? (w - r) : 0ULL;
    uint32_t take = (avail < want_frames) ? (uint32_t)avail : want_frames;

    if (take > 0u && s->ring_pcm != NULL) {
        uint32_t idx = (uint32_t)(r & s->ring_mask);
        uint32_t first = s->ring_cap_frames - idx;
        if (first > take)
            first = take;
        memcpy(dst, s->ring_pcm + (size_t)idx * ch, (size_t)first * frame_bytes);
        if (take > first) {
            memcpy(dst + (size_t)first * ch, s->ring_pcm, (size_t)(take - first) * frame_bytes);
        }
        atomic_store_explicit(&s->ring_read_frames, r + take, memory_order_release);
        atomic_fetch_add_explicit(&s->frames_played, take, memory_order_relaxed);
    }

    if (take < want_frames) {
        memset(dst + (size_t)take * ch, 0, (size_t)(want_frames - take) * frame_bytes);
        if (w > 0ULL) {
            atomic_fetch_add_explicit(&s->underruns, 1ULL, memory_order_relaxed);
        }
    }

    buf->mAudioDataByteSize = want_frames * frame_bytes;
    if (s->aq_running) {
        (void)AudioQueueEnqueueBuffer(aq, buf, 0, NULL);
    }
}

static void aq_stop_and_dispose(G7AudioHostState *s)
{
    if (!s->aq)
        return;
    s->aq_running = 0;
    (void)AudioQueueStop(s->aq, true);
    (void)AudioQueueDispose(s->aq, true);
    s->aq = NULL;
    for (int i = 0; i < G7_AQ_NUM_BUFFERS; i++) {
        s->aq_bufs[i] = NULL;
    }
}

static int aq_start(G7AudioHostState *s, uint32_t rate, uint32_t ch)
{
    AudioStreamBasicDescription fmt;
    memset(&fmt, 0, sizeof(fmt));
    fmt.mSampleRate       = (Float64)rate;
    fmt.mFormatID         = kAudioFormatLinearPCM;
    fmt.mFormatFlags      = kLinearPCMFormatFlagIsSignedInteger | kLinearPCMFormatFlagIsPacked;
    fmt.mBytesPerPacket   = ch * (uint32_t)sizeof(int16_t);
    fmt.mFramesPerPacket  = 1;
    fmt.mBytesPerFrame    = ch * (uint32_t)sizeof(int16_t);
    fmt.mChannelsPerFrame = ch;
    fmt.mBitsPerChannel   = 16;

    OSStatus st = AudioQueueNewOutput(&fmt, aq_output_callback, s, NULL, NULL, 0, &s->aq);
    if (st != noErr || !s->aq) {
        s->aq = NULL;
        return -1;
    }

    uint32_t buf_frames = (rate * G7_AQ_BUFFER_MS) / 1000u;
    if (buf_frames < 256u)
        buf_frames = 256u;
    s->aq_buf_frames = buf_frames;
    uint32_t buf_bytes = buf_frames * fmt.mBytesPerFrame;

    for (int i = 0; i < G7_AQ_NUM_BUFFERS; i++) {
        st = AudioQueueAllocateBuffer(s->aq, buf_bytes, &s->aq_bufs[i]);
        if (st != noErr || !s->aq_bufs[i]) {
            aq_stop_and_dispose(s);
            return -1;
        }
        memset(s->aq_bufs[i]->mAudioData, 0, buf_bytes);
        s->aq_bufs[i]->mAudioDataByteSize = buf_bytes;
    }

    s->aq_running = 1;
    for (int i = 0; i < G7_AQ_NUM_BUFFERS; i++) {
        st = AudioQueueEnqueueBuffer(s->aq, s->aq_bufs[i], 0, NULL);
        if (st != noErr) {
            aq_stop_and_dispose(s);
            return -1;
        }
    }

    st = AudioQueueStart(s->aq, NULL);
    if (st != noErr) {
        aq_stop_and_dispose(s);
        return -1;
    }
    return 0;
}

static int ring_alloc(G7AudioHostState *s, uint32_t ring_frames, uint32_t ch)
{
    free(s->ring_pcm);
    s->ring_pcm = NULL;
    uint32_t cap = next_pow2_u32(ring_frames);
    s->ring_pcm = (int16_t *)calloc((size_t)cap * ch, sizeof(int16_t));
    if (!s->ring_pcm)
        return -1;
    s->ring_cap_frames = cap;
    s->ring_mask = cap - 1u;
    atomic_store_explicit(&s->ring_write_frames, 0ULL, memory_order_relaxed);
    atomic_store_explicit(&s->ring_read_frames, 0ULL, memory_order_relaxed);
    return 0;
}

int g7_audio_host_init(const struct g7_audio_host_config *cfg)
{
    if (g_au.initialized) {
        g7_audio_host_shutdown();
    }
    memset(&g_au, 0, sizeof(g_au));

    uint32_t mode = cfg ? cfg->mode : G7_AUDIO_MODE_LIVE;
    uint32_t rate = (cfg && cfg->sample_rate_hz >= 8000u && cfg->sample_rate_hz <= 192000u)
                        ? cfg->sample_rate_hz : G7_DEFAULT_RATE_HZ;
    uint32_t ch   = (cfg && cfg->channels >= 1u && cfg->channels <= G7_MAX_CHANNELS)
                        ? cfg->channels : G7_DEFAULT_CHANNELS;
    uint32_t rcap = (cfg && cfg->ring_frames > 0u) ? cfg->ring_frames : G7_DEFAULT_RING_FRAMES;
    uint32_t ccap = (cfg && cfg->max_capture_frames > 0u)
                        ? cfg->max_capture_frames
                        : ((mode == G7_AUDIO_MODE_HEADLESS) ? G7_DEFAULT_CAP_FRAMES : 0u);

    g_au.mode        = mode;
    g_au.sample_rate = rate;
    g_au.channels    = ch;
    g_au.gain_q16    = (cfg && cfg->gain_q16 > 0u) ? cfg->gain_q16 : 65536u;

    if (cfg && cfg->wav_out_path && cfg->wav_out_path[0] != '\0') {
        snprintf(g_au.wav_out_path, sizeof(g_au.wav_out_path), "%s", cfg->wav_out_path);
        if (ccap == 0u)
            ccap = G7_DEFAULT_CAP_FRAMES;
    }

    if (ccap > 0u) {
        g_au.cap_pcm = (int16_t *)calloc((size_t)ccap * ch, sizeof(int16_t));
        if (!g_au.cap_pcm)
            return -2;
        g_au.cap_max_frames  = ccap;
        g_au.cap_frames      = 0u;
        g_au.cap_channels    = ch;
        g_au.cap_sample_rate = rate;
    }

    if (mode == G7_AUDIO_MODE_LIVE) {
        if (ring_alloc(&g_au, rcap, ch) != 0) {
            free(g_au.cap_pcm);
            g_au.cap_pcm = NULL;
            return -3;
        }
        if (aq_start(&g_au, rate, ch) != 0) {
            // Fail soft in headless/SSH sessions without physical audio output hardware.
            fprintf(stderr, "[G7AUDIO-HOST] CoreAudio AudioQueue unavailable; running silent accounting sink\n");
        }
    }

    g_au.initialized = 1;
    return 0;
}

static void reconfigure_format(G7AudioHostState *s, uint32_t rate, uint32_t ch)
{
    if (s->mode == G7_AUDIO_MODE_LIVE) {
        aq_stop_and_dispose(s);
        uint32_t rcap = s->ring_cap_frames ? s->ring_cap_frames : G7_DEFAULT_RING_FRAMES;
        if (ring_alloc(s, rcap, ch) == 0) {
            (void)aq_start(s, rate, ch);
        }
    }
    if (s->cap_max_frames > 0u && ch != s->cap_channels) {
        int16_t *ncap = (int16_t *)calloc((size_t)s->cap_max_frames * ch, sizeof(int16_t));
        if (ncap) {
            free(s->cap_pcm);
            s->cap_pcm = ncap;
            s->cap_frames = 0u;
            s->cap_channels = ch;
        }
    }
    s->sample_rate = rate;
    s->channels = ch;
    s->cap_sample_rate = rate;
    atomic_fetch_add_explicit(&s->format_reconfigs, 1ULL, memory_order_relaxed);
}

static inline int16_t apply_gain_and_track(G7AudioHostState *s, int16_t raw,
                                           int32_t *local_peak, uint64_t *local_clips)
{
    int32_t v = (int32_t)raw;
    if (s->gain_q16 != 65536u) {
        v = (int32_t)(((int64_t)v * (int64_t)s->gain_q16) >> 16);
    }
    if (v >= 32767) {
        v = 32767;
        (*local_clips)++;
    } else if (v <= -32768) {
        v = -32768;
        (*local_clips)++;
    }
    int32_t av = (v < 0) ? -v : v;
    if (av > *local_peak)
        *local_peak = av;
    return (int16_t)v;
}

void g7_audio_host_submit_pcm(void *ctx, const int16_t *samples, uint32_t frame_count,
                              uint32_t sample_rate_hz, uint32_t channels)
{
    (void)ctx;
    G7AudioHostState *s = &g_au;
    if (!s->initialized || !samples || frame_count == 0u)
        return;
    if (sample_rate_hz < 8000u || sample_rate_hz > 192000u ||
        channels < 1u || channels > G7_MAX_CHANNELS)
        return;

    if (sample_rate_hz != s->sample_rate || channels != s->channels) {
        reconfigure_format(s, sample_rate_hz, channels);
    }

    atomic_fetch_add_explicit(&s->frames_submitted, frame_count, memory_order_relaxed);

    int32_t local_peak = 0;
    uint64_t local_clips = 0;

    // 1. Append to deterministic capture buffer when enabled
    if (s->cap_pcm != NULL && s->cap_channels == channels) {
        uint32_t avail_cap = (s->cap_frames < s->cap_max_frames)
                                 ? (s->cap_max_frames - s->cap_frames) : 0u;
        uint32_t take_cap = (frame_count < avail_cap) ? frame_count : avail_cap;
        if (take_cap > 0u) {
            int16_t *dst = s->cap_pcm + (size_t)s->cap_frames * channels;
            uint32_t nsamp = take_cap * channels;
            for (uint32_t i = 0; i < nsamp; i++) {
                dst[i] = apply_gain_and_track(s, samples[i], &local_peak, &local_clips);
            }
            s->cap_frames += take_cap;
        }
        // Account telemetry on any remaining samples past cap_max_frames
        if (take_cap < frame_count) {
            uint32_t start = take_cap * channels;
            uint32_t end = frame_count * channels;
            for (uint32_t i = start; i < end; i++) {
                (void)apply_gain_and_track(s, samples[i], &local_peak, &local_clips);
            }
            if (s->mode == G7_AUDIO_MODE_HEADLESS) {
                atomic_fetch_add_explicit(&s->overruns, (uint64_t)(frame_count - take_cap),
                                          memory_order_relaxed);
            }
        }
    } else {
        uint32_t nsamp = frame_count * channels;
        for (uint32_t i = 0; i < nsamp; i++) {
            (void)apply_gain_and_track(s, samples[i], &local_peak, &local_clips);
        }
    }

    if (local_clips > 0ULL) {
        atomic_fetch_add_explicit(&s->clipped_samples, local_clips, memory_order_relaxed);
    }
    int32_t cur_peak = atomic_load_explicit(&s->peak_abs, memory_order_relaxed);
    while (local_peak > cur_peak &&
           !atomic_compare_exchange_weak_explicit(&s->peak_abs, &cur_peak, local_peak,
                                                  memory_order_relaxed, memory_order_relaxed)) {
    }

    // 2. Enqueue into lock-free SPSC ring when live CoreAudio output is active
    if (s->mode == G7_AUDIO_MODE_LIVE && s->aq_running && s->ring_pcm != NULL) {
        uint64_t w = atomic_load_explicit(&s->ring_write_frames, memory_order_relaxed);
        uint64_t r = atomic_load_explicit(&s->ring_read_frames, memory_order_acquire);
        uint64_t used = (w >= r) ? (w - r) : 0ULL;
        uint64_t free_frames = (used < s->ring_cap_frames) ? (s->ring_cap_frames - used) : 0ULL;
        uint32_t put = (frame_count < free_frames) ? frame_count : (uint32_t)free_frames;

        if (put < frame_count) {
            atomic_fetch_add_explicit(&s->overruns, (uint64_t)(frame_count - put),
                                      memory_order_relaxed);
        }
        if (put > 0u) {
            int32_t dummy_peak = 0;
            uint64_t dummy_clips = 0;
            for (uint32_t f = 0; f < put; f++) {
                uint32_t slot = (uint32_t)((w + f) & s->ring_mask);
                int16_t *dst = s->ring_pcm + (size_t)slot * channels;
                const int16_t *src = samples + (size_t)f * channels;
                for (uint32_t c = 0; c < channels; c++) {
                    dst[c] = apply_gain_and_track(s, src[c], &dummy_peak, &dummy_clips);
                }
            }
            atomic_store_explicit(&s->ring_write_frames, w + put, memory_order_release);
        }
    }
}

void g7_audio_host_get_stats(struct g7_audio_host_stats *out)
{
    if (!out)
        return;
    memset(out, 0, sizeof(*out));
    if (!g_au.initialized)
        return;
    out->frames_submitted   = atomic_load_explicit(&g_au.frames_submitted, memory_order_relaxed);
    out->frames_played      = atomic_load_explicit(&g_au.frames_played, memory_order_relaxed);
    out->frames_captured    = g_au.cap_frames;
    out->underruns          = atomic_load_explicit(&g_au.underruns, memory_order_relaxed);
    out->overruns           = atomic_load_explicit(&g_au.overruns, memory_order_relaxed);
    out->clipped_samples    = atomic_load_explicit(&g_au.clipped_samples, memory_order_relaxed);
    out->format_reconfigs   = atomic_load_explicit(&g_au.format_reconfigs, memory_order_relaxed);
    out->active_sample_rate = g_au.sample_rate;
    out->active_channels    = g_au.channels;
    out->peak_abs           = atomic_load_explicit(&g_au.peak_abs, memory_order_relaxed);
    out->live_active        = g_au.aq_running ? 1u : 0u;
}

const int16_t *g7_audio_host_capture_data(uint32_t *frames_out, uint32_t *sample_rate_out,
                                          uint32_t *channels_out)
{
    if (frames_out)
        *frames_out = g_au.cap_frames;
    if (sample_rate_out)
        *sample_rate_out = g_au.cap_sample_rate;
    if (channels_out)
        *channels_out = g_au.cap_channels;
    if (!g_au.initialized || !g_au.cap_pcm || g_au.cap_frames == 0u)
        return NULL;
    return g_au.cap_pcm;
}

void g7_audio_host_reset_capture(void)
{
    if (!g_au.initialized)
        return;
    g_au.cap_frames = 0u;
    atomic_store_explicit(&g_au.frames_submitted, 0ULL, memory_order_relaxed);
    atomic_store_explicit(&g_au.clipped_samples, 0ULL, memory_order_relaxed);
    atomic_store_explicit(&g_au.overruns, 0ULL, memory_order_relaxed);
    atomic_store_explicit(&g_au.peak_abs, 0, memory_order_relaxed);
}

int g7_audio_host_write_wav(const char *path)
{
    if (!path || path[0] == '\0' || !g_au.initialized || !g_au.cap_pcm)
        return -1;

    uint32_t frames = g_au.cap_frames;
    uint32_t ch = g_au.cap_channels ? g_au.cap_channels : G7_DEFAULT_CHANNELS;
    uint32_t rate = g_au.cap_sample_rate ? g_au.cap_sample_rate : G7_DEFAULT_RATE_HZ;
    uint64_t data_bytes64 = (uint64_t)frames * ch * 2ULL;
    if (data_bytes64 > 0x7FFFFFF0ULL)
        return -2;
    uint32_t data_bytes = (uint32_t)data_bytes64;

    uint8_t hdr[44];
    memcpy(hdr + 0, "RIFF", 4);
    write_le32(hdr + 4, 36u + data_bytes);
    memcpy(hdr + 8, "WAVE", 4);
    memcpy(hdr + 12, "fmt ", 4);
    write_le32(hdr + 16, 16u);
    write_le16(hdr + 20, 1u);                // PCM
    write_le16(hdr + 22, (uint16_t)ch);
    write_le32(hdr + 24, rate);
    write_le32(hdr + 28, rate * ch * 2u);    // ByteRate
    write_le16(hdr + 32, (uint16_t)(ch * 2u)); // BlockAlign
    write_le16(hdr + 34, 16u);               // BitsPerSample
    memcpy(hdr + 36, "data", 4);
    write_le32(hdr + 40, data_bytes);

    FILE *fp = fopen(path, "wb");
    if (!fp)
        return -3;
    if (fwrite(hdr, 1, sizeof(hdr), fp) != sizeof(hdr)) {
        fclose(fp);
        return -4;
    }
    if (data_bytes > 0u) {
        if (fwrite(g_au.cap_pcm, 1, data_bytes, fp) != data_bytes) {
            fclose(fp);
            return -5;
        }
    }
    if (fclose(fp) != 0)
        return -6;
    return 0;
}

void g7_audio_host_report(void)
{
    struct g7_audio_host_stats st;
    g7_audio_host_get_stats(&st);
    fprintf(stderr,
            "[G7AUDIO-HOST] mode=%s live=%u rate=%u ch=%u submitted=%llu played=%llu "
            "captured=%llu peak=%d clips=%llu underruns=%llu overruns=%llu reconfigs=%llu\n",
            g_au.mode == G7_AUDIO_MODE_HEADLESS ? "headless" : "live",
            st.live_active, st.active_sample_rate, st.active_channels,
            (unsigned long long)st.frames_submitted,
            (unsigned long long)st.frames_played,
            (unsigned long long)st.frames_captured,
            st.peak_abs,
            (unsigned long long)st.clipped_samples,
            (unsigned long long)st.underruns,
            (unsigned long long)st.overruns,
            (unsigned long long)st.format_reconfigs);
}

void g7_audio_host_shutdown(void)
{
    if (!g_au.initialized)
        return;
    if (g_au.wav_out_path[0] != '\0' && g_au.cap_pcm != NULL && g_au.cap_frames > 0u) {
        (void)g7_audio_host_write_wav(g_au.wav_out_path);
    }
    aq_stop_and_dispose(&g_au);
    free(g_au.ring_pcm);
    free(g_au.cap_pcm);
    memset(&g_au, 0, sizeof(g_au));
}
