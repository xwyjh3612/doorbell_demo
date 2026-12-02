#include <assert.h>
#include "voice_audio_clock.h"

int main(void)
{
    voice_audio_clock_t clock = {0};
    // Recreate the captured 8% timestamp lead at 50 packets a second.
    for (uint32_t frame = 0; frame < 30 * 60 * 50; ++frame) {
        const uint32_t elapsed = frame * 20;
        const uint32_t capture = 2030 + elapsed * UINT64_C(1083) / 1000;
        assert(voice_audio_clock_next(&clock, 10000 + elapsed + frame % 4, capture) == 2030 + elapsed);
    }
    assert(voice_audio_clock_next(&clock, 10000 + 30 * 60000 + 260, 3000000) == 2030 + 30 * 60000 + 260);
    // Two frames drained together still occupy two distinct packet times.
    assert(voice_audio_clock_next(&clock, 10000 + 30 * 60000 + 260, 3000020) == 2030 + 30 * 60000 + 280);
    // Reinitializing for the next call also permits the RTP timestamp to wrap.
    clock = (voice_audio_clock_t){0};
    assert(voice_audio_clock_next(&clock, 500, UINT32_MAX - 9) == UINT32_MAX - 9);
    assert(voice_audio_clock_next(&clock, 520, 14) == 10);
    return 0;
}
