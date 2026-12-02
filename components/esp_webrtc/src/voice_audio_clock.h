#pragma once

#include <stdbool.h>
#include <stdint.h>

// The ESP capture Opus encoder produces one 20 ms frame per packet.
#define VOICE_OPUS_FRAME_MS 20u

typedef struct {
    bool started;
    uint64_t start_ms;
    uint64_t next_ms;
    uint32_t base_pts;
} voice_audio_clock_t;

static inline uint32_t voice_audio_clock_next(voice_audio_clock_t *clock, uint64_t now_ms, uint32_t capture_pts)
{
    if (!clock->started) {
        clock->started = true;
        clock->start_ms = now_ms;
        clock->base_pts = capture_pts;
    }
    const uint64_t elapsed = now_ms - clock->start_ms;
    // Preserve genuine gaps, while short scheduling delays and bursts keep
    // their frame cadence. Empty capture reads must not speed up RTP time.
    if (elapsed > clock->next_ms + 3 * VOICE_OPUS_FRAME_MS) {
        clock->next_ms = elapsed;
    }
    const uint32_t pts = clock->base_pts + (uint32_t)clock->next_ms;
    clock->next_ms += VOICE_OPUS_FRAME_MS;
    return pts;
}
