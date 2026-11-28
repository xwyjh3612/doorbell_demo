#include "door_bell_audio.h"
#include "app_config.h"
#include "media_sys.h"
#include "esp_log.h"

#ifdef __cplusplus
extern "C" {
#endif

extern const uint8_t ring_music_start[] asm("_binary_ring_aac_start");
extern const uint8_t ring_music_end[] asm("_binary_ring_aac_end");
extern const uint8_t outgoing_music_start[] asm("_binary_outgoing_aac_start");
extern const uint8_t outgoing_music_end[] asm("_binary_outgoing_aac_end");
extern const uint8_t outgoing_intro_start[] asm("_binary_outgoing_intro_aac_start");
extern const uint8_t outgoing_intro_end[] asm("_binary_outgoing_intro_aac_end");
extern const uint8_t open_music_start[] asm("_binary_open_aac_start");
extern const uint8_t open_music_end[] asm("_binary_open_aac_end");
extern const uint8_t join_music_start[] asm("_binary_join_aac_start");
extern const uint8_t join_music_end[] asm("_binary_join_aac_end");

static const char *TAG = "DOOR_BELL_AUDIO";

typedef struct {
    const uint8_t *start;
    const uint8_t *end;
    int            duration;
    const char    *name;
} door_bell_tone_data_t;

static door_bell_tone_data_t tone_data[] = {
    { ring_music_start, ring_music_end, 0, "incoming" },
    { open_music_start, open_music_end, 0, "open" },
    { join_music_start, join_music_end, 0, "network_success" },
    { outgoing_music_start, outgoing_music_end, 0, "outgoing" },
};

int play_tone(door_bell_tone_type_t type)
{
    if (type >= sizeof(tone_data) / sizeof(tone_data[0])) {
        ESP_LOGE(TAG, "Invalid tone type: %d", type);
        return 0;
    }
    int duration = tone_data[type].duration;
    if (type == DOOR_BELL_TONE_INCOMING || type == DOOR_BELL_TONE_OUTGOING) {
        // Stop on call state changes; cap playback if signaling never returns.
        uint32_t seconds = app_config_get()->call_timeout;
        duration = (seconds > 0 && seconds <= 3600 ? seconds : 120) * 1000;
    }
    ESP_LOGI(TAG, "Playing tone=%s duration_ms=%d", tone_data[type].name, duration);
    if (type == DOOR_BELL_TONE_OUTGOING) {
        return play_music_with_intro(outgoing_intro_start, outgoing_intro_end - outgoing_intro_start,
                                     outgoing_music_start, outgoing_music_end - outgoing_music_start, duration);
    }
    return play_music(tone_data[type].start, (int)(tone_data[type].end - tone_data[type].start), duration);
}

int play_tone_int(int t)
{
    return play_tone((door_bell_tone_type_t)t);
}

#ifdef __cplusplus
}
#endif
