// SPDX-License-Identifier: MIT
// macOS CoreAudio (AudioQueue) + deterministic headless PCM capture sink for Glass7.
#ifndef G7_CONSOLE_AUDIO_HOST_H_
#define G7_CONSOLE_AUDIO_HOST_H_

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum g7_audio_host_mode {
    G7_AUDIO_MODE_LIVE     = 0,  // CoreAudio AudioQueue output (+ optional capture)
    G7_AUDIO_MODE_HEADLESS = 1,  // Deterministic RAM/WAV capture only (never opens audio HW)
};

struct g7_audio_host_config {
    uint32_t    mode;                // enum g7_audio_host_mode
    uint32_t    sample_rate_hz;      // Initial sample rate (0 -> 48000)
    uint32_t    channels;            // Initial channels (0 -> 2)
    uint32_t    ring_frames;         // Live SPSC ring capacity in frames (0 -> 16384; rounded to pow2)
    uint32_t    max_capture_frames;  // Headless/RAM capture limit in frames (0 -> disabled in live, 240000 in headless)
    uint32_t    gain_q16;            // Output linear gain in Q16 (0 -> 65536 = unity 0 dB)
    const char *wav_out_path;        // Optional RIFF/WAVE output file flushed on shutdown
};

struct g7_audio_host_stats {
    uint64_t frames_submitted;
    uint64_t frames_played;
    uint64_t frames_captured;
    uint64_t underruns;
    uint64_t overruns;
    uint64_t clipped_samples;
    uint64_t format_reconfigs;
    uint32_t active_sample_rate;
    uint32_t active_channels;
    int32_t  peak_abs;
    uint32_t live_active;
};

// Initialize the host audio sink. Returns 0 on success, negative errno-like code on fatal error.
// In G7_AUDIO_MODE_LIVE, if macOS AudioQueue cannot open (e.g. headless runner), fails soft:
// returns 0 with stats.live_active == 0 while still tracking telemetry/capture.
int  g7_audio_host_init(const struct g7_audio_host_config *cfg);

// Signature-compatible with CSM_AUDIO_HOST_OPS.AudioOutPcm.
// Strictly non-blocking; safe to invoke under AuroraCsm's CsmDevLock.
void g7_audio_host_submit_pcm(void *ctx, const int16_t *samples, uint32_t frame_count,
                              uint32_t sample_rate_hz, uint32_t channels);

// Read snapshot of current audio statistics.
void g7_audio_host_get_stats(struct g7_audio_host_stats *out);

// Access captured PCM buffer (interleaved signed 16-bit LE). Returns NULL if capture is empty/disabled.
const int16_t *g7_audio_host_capture_data(uint32_t *frames_out, uint32_t *sample_rate_out,
                                          uint32_t *channels_out);

// Clear captured PCM frames and reset peak/clip counters without tearing down the sink.
void g7_audio_host_reset_capture(void);

// Write captured PCM frames as a standard 16-bit PCM RIFF/WAVE file. Returns 0 on success.
int  g7_audio_host_write_wav(const char *path);

// Print concise stderr summary line ([G7AUDIO-HOST] ...).
void g7_audio_host_report(void);

// Flush optional WAV output, stop/dispose AudioQueue, and free buffers.
void g7_audio_host_shutdown(void);

#ifdef __cplusplus
}
#endif

#endif  // G7_CONSOLE_AUDIO_HOST_H_
