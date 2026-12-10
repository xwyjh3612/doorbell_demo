/* Media system

   This example code is in the Public Domain (or CC0 licensed, at your option.)

   Unless required by applicable law or agreed to in writing, this
   software is distributed on an "AS IS" BASIS, WITHOUT WARRANTIES OR
   CONDITIONS OF ANY KIND, either express or implied.
*/

#include "codec_init.h"
#include "codec_board.h"
#include "av_render.h"
#include "av_render_default.h"
#include "common.h"
#include "esp_log.h"
#include "settings.h"
#include "media_lib_os.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/portmacro.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "esp_audio_enc_default.h"
#include "esp_capture_defaults.h"
#include "esp_capture_sink.h"
#include "esp_audio_dec_default.h"
#include "latest_pcm_audio_src.h"
#include "media_sys.h"
#include "nvs.h"
#include <stdatomic.h>
#include <string.h>
#if CONFIG_VOICE_HELP_KEYWORD_PREVIEW
#include "help_keyword.h"
#endif

#define TAG "MEDIA_SYS"

#define RET_ON_NULL(ptr, v) do {                                \
    if (ptr == NULL) {                                          \
        ESP_LOGE(TAG, "Memory allocate fail on %d", __LINE__);  \
        return v;                                               \
    }                                                           \
} while (0)

// 简化capture_system，移除video_src
typedef struct {
    esp_capture_sink_handle_t   capture_handle;
    esp_capture_audio_src_if_t *aud_src;
} capture_system_t;

// 简化player_system，移除video_render
typedef struct {
    audio_render_handle_t audio_render;
    av_render_handle_t    player;
    av_render_handle_t    prompt_player;
} player_system_t;

static capture_system_t capture_sys;
static player_system_t  player_sys;
static atomic_bool speaker_muted;
static bool speaker_setting_saved;
static const char speaker_namespace[] = "voice_audio";
static const char speaker_key[] = "speaker_muted";

static void load_speaker_setting(void)
{
    bool muted = false;
#if CONFIG_VOICE_SPEAKER_DEFAULT_MUTED
    muted = true;
#endif
    nvs_handle_t nvs;
    uint8_t saved = 0;
    esp_err_t err = nvs_open(speaker_namespace, NVS_READONLY, &nvs);
    if (err == ESP_OK) {
        err = nvs_get_u8(nvs, speaker_key, &saved);
        nvs_close(nvs);
    }
    speaker_setting_saved = err == ESP_OK && saved <= 1;
    if (speaker_setting_saved) {
        muted = saved != 0;
    } else if (err == ESP_OK) {
        ESP_LOGW(TAG, "Invalid speaker setting; using default");
    } else if (err != ESP_ERR_NVS_NOT_FOUND) {
        ESP_LOGW(TAG, "Speaker setting unavailable; using default: %s", esp_err_to_name(err));
    }
    atomic_store_explicit(&speaker_muted, muted, memory_order_relaxed);
    ESP_LOGI(TAG, "Speaker setting: %s (%s)", muted ? "muted" : "unmuted",
             speaker_setting_saved ? "restored" : "default");
}

#if !CONFIG_VOICE_TEST_SILENT_PLAYBACK
typedef struct {
    bool muted;
    SemaphoreHandle_t done;
    esp_err_t result;
} speaker_save_t;

static void save_speaker_setting(void *arg)
{
    speaker_save_t *save = arg;
    const bool muted = save->muted;
    const SemaphoreHandle_t done = save->done;
    nvs_handle_t nvs;
    esp_err_t err = nvs_open(speaker_namespace, NVS_READWRITE, &nvs);
    if (err == ESP_OK) {
        err = nvs_set_u8(nvs, speaker_key, muted ? 1 : 0);
        if (err == ESP_OK) err = nvs_commit(nvs);
        nvs_close(nvs);
    }
    save->result = err;
    xSemaphoreGive(done);
    vTaskDelete(NULL);
}
#endif

void media_sys_set_speaker_muted(bool muted)
{
#if CONFIG_VOICE_TEST_SILENT_PLAYBACK
    // The explicit test profile forces silence independently of the saved setting.
    (void)muted;
#else
    if (speaker_setting_saved && media_sys_speaker_muted() == muted) return;
    speaker_save_t save = {.muted = muted, .done = xSemaphoreCreateBinary(), .result = ESP_FAIL};
    if (save.done == NULL) {
        ESP_LOGW(TAG, "Unable to allocate speaker save signal");
        return;
    }
    // Wi-Fi dispatches MQTT messages on a PSRAM stack. NVS can disable
    // the cache, so put the write on an internal stack from xTaskCreate.
    if (xTaskCreate(save_speaker_setting, "speaker_save", 4096, &save, 5, NULL) != pdPASS) {
        vSemaphoreDelete(save.done);
        ESP_LOGW(TAG, "Unable to start speaker save task");
        return;
    }
    xSemaphoreTake(save.done, portMAX_DELAY);
    vSemaphoreDelete(save.done);
    if (save.result != ESP_OK) {
        ESP_LOGW(TAG, "Failed to save speaker setting: %s", esp_err_to_name(save.result));
        return;
    }
    // The existing speaker_state reply reports the effective value. Do not
    // change that value until the setting has been committed to flash.
    speaker_setting_saved = true;
    atomic_store_explicit(&speaker_muted, muted, memory_order_relaxed);
    ESP_LOGI(TAG, "Speaker setting: %s (saved)", muted ? "muted" : "unmuted");
#endif
}

bool media_sys_speaker_muted(void)
{
#if CONFIG_VOICE_TEST_SILENT_PLAYBACK
    return true;
#else
    return atomic_load_explicit(&speaker_muted, memory_order_relaxed);
#endif
}

enum { MUSIC_IDLE, MUSIC_PLAYING, MUSIC_STOPPING };
static atomic_int     music_state;
static const uint8_t *music_to_play;
static int            music_size;
static int            music_duration;
static const uint8_t *music_intro;
static int            music_intro_size;

extern const uint8_t connected_tone_start[] asm("_binary_connected_tone_pcm_start");
extern const uint8_t connected_tone_end[] asm("_binary_connected_tone_pcm_end");

#define CONNECTED_RATE 8000
static portMUX_TYPE connected_lock = portMUX_INITIALIZER_UNLOCKED;
static int64_t connected_deadline_us;
static uint32_t connected_cursor;

void media_sys_play_call_connected(void)
{
    int64_t deadline = esp_timer_get_time() + 1500000;
    portENTER_CRITICAL(&connected_lock);
    connected_deadline_us = deadline;
    connected_cursor = 0;
    portEXIT_CRITICAL(&connected_lock);
}

void media_sys_cancel_call_connected(void)
{
    portENTER_CRITICAL(&connected_lock);
    connected_deadline_us = 0;
    portEXIT_CRITICAL(&connected_lock);
}

static void mix_connected_tone(av_render_audio_frame_t *frame, const av_render_audio_frame_info_t *info, void *ctx)
{
    (void)ctx;
    if (info->bits_per_sample != 16 || !info->sample_rate || !info->channel) return;
    const size_t count = frame->size / (sizeof(int16_t) * info->channel);
    const size_t tone_count = (connected_tone_end - connected_tone_start) / 2;
    const int64_t now = esp_timer_get_time();
    portENTER_CRITICAL(&connected_lock);
    if (connected_deadline_us <= now) {
        portEXIT_CRITICAL(&connected_lock);
        return;
    }
    const uint32_t first = connected_cursor;
    connected_cursor += count;
    if (connected_cursor * CONNECTED_RATE >= tone_count * info->sample_rate) connected_deadline_us = 0;
    portEXIT_CRITICAL(&connected_lock);

    if (!first) ESP_LOGI(TAG, "Playing call connected tone");
    int16_t *pcm = (int16_t *)frame->data;
    for (size_t i = 0; i < count; ++i) {
        size_t tone_index = (first + i) * CONNECTED_RATE / info->sample_rate;
        if (tone_index >= tone_count) break;
        const uint8_t *sample = connected_tone_start + 2 * tone_index;
        const int16_t tone = (int16_t)(sample[0] | ((uint16_t)sample[1] << 8));
        for (unsigned ch = 0; ch < info->channel; ++ch, ++pcm) {
            int32_t value = *pcm + tone;
            *pcm = value > INT16_MAX ? INT16_MAX : value < INT16_MIN ? INT16_MIN : value;
        }
    }
}

static void quiet_playback(av_render_audio_frame_t *frame, const av_render_audio_frame_info_t *info, void *ctx)
{
    (void)info;
    (void)ctx;
    if (frame->size && media_sys_speaker_muted()) {
        memset(frame->data, 0, frame->size);
    }
}

static void prepare_call_playback(av_render_audio_frame_t *frame, const av_render_audio_frame_info_t *info, void *ctx)
{
    mix_connected_tone(frame, info, ctx);
    quiet_playback(frame, info, ctx);
}


static int build_capture_system(void)
{
    //先设置声音采集参数

   esp_capture_audio_aec_src_cfg_t codec_cfg = {
        .record_handle = get_record_handle(),
#if CONFIG_IDF_TARGET_ESP32S3
         .channel = 2,
         .channel_mask = 0x1,
         .data_on_vad = true,
         .mic_layout = "M"
 #endif
    };
    esp_capture_audio_src_if_t *aec_src = esp_capture_new_audio_aec_src(&codec_cfg);
    RET_ON_NULL(aec_src, -1);
    capture_sys.aud_src = voice_new_latest_pcm_src(aec_src);
    RET_ON_NULL(capture_sys.aud_src, -1);
    

/*    esp_capture_audio_dev_src_cfg_t codec_cfg = {
        .record_handle = get_record_handle(),
    };
    capture_sys.aud_src = esp_capture_new_audio_dev_src(&codec_cfg);*/

    esp_capture_cfg_t cfg = {
        .sync_mode = ESP_CAPTURE_SYNC_MODE_AUDIO,
        .audio_src = capture_sys.aud_src,
        .video_src = NULL  // 禁用视频
    };
    esp_capture_open(&cfg, &capture_sys.capture_handle);

    // 强制启动采集，防止通路被默认禁用（兼容芯片必需）
    esp_capture_start(capture_sys.capture_handle);
    
    //设置麦克风增益
    int assda = esp_codec_dev_set_in_gain(get_playback_handle(), 20.0f);
    ESP_LOGE(TAG, "设置麦克风增益效果结果:%d", assda);
    ESP_LOGE(TAG, "ESP_CODEC_DEV_OK:%d", ESP_CODEC_DEV_OK);
    ESP_LOGE(TAG, "ESP_CODEC_DEV_INVALID_ARG:%d", ESP_CODEC_DEV_INVALID_ARG);
    ESP_LOGE(TAG, "ESP_CODEC_DEV_NOT_SUPPORT:%d", ESP_CODEC_DEV_NOT_SUPPORT);
    ESP_LOGE(TAG, "ESP_CODEC_DEV_WRONG_STATE:%d", ESP_CODEC_DEV_WRONG_STATE);
    
    ESP_LOGI(TAG, "兼容版INMP441采集系统启动成功");
    return 0;
}

static void handoff_to_call_audio(void *ctx)
{
    (void)ctx;
    stop_music();
}

static int build_player_system()
{
    // 初始化音频渲染（MAX98357）
    i2s_render_cfg_t i2s_cfg = {
        .fixed_clock = true,
        .play_handle = get_playback_handle(),
        .before_open = handoff_to_call_audio,
        .prepare_pcm = prepare_call_playback,
    };
    // Calls, incoming/outgoing rings and prompts share this playback device.
    // Its software volume is reapplied by esp_codec_dev_open on every stream.
    esp_codec_dev_set_out_vol(i2s_cfg.play_handle, 95);
    int speaker_volume = 0;
    if (esp_codec_dev_get_out_vol(i2s_cfg.play_handle, &speaker_volume) == ESP_CODEC_DEV_OK) {
        ESP_LOGI(TAG, "Speaker volume (calls and tones): %d/100", speaker_volume);
    }
    player_sys.audio_render = av_render_alloc_i2s_render(&i2s_cfg);
    
    if (player_sys.audio_render == NULL) {
        ESP_LOGE(TAG, "Fail to create audio render");
        return -1;
    }

    // 配置音频播放器，禁用视频
    av_render_cfg_t render_cfg = {
        .audio_render = player_sys.audio_render,
        .video_render = NULL,  // 禁用视频渲染
        .audio_raw_fifo_size = 4096,
        .audio_render_fifo_size = 6 * 1024,
        .video_raw_fifo_size = 0,  // 视频FIFO置0
        .boost_voice_playback = true,
        .allow_drop_data = false,
    };
    player_sys.player = av_render_open(&render_cfg);
    if (player_sys.player == NULL) {
        ESP_LOGE(TAG, "Fail to create player");
        return -1;
    }
    // SDP can configure the call decoder while the device is still ringing.
    // The two decoders are independent; only one opens the physical output.
    i2s_cfg.before_open = NULL;
    i2s_cfg.prepare_pcm = quiet_playback;
    render_cfg.audio_render = av_render_alloc_i2s_render(&i2s_cfg);
    if (!render_cfg.audio_render) return -1;
    render_cfg.boost_voice_playback = false;
    player_sys.prompt_player = av_render_open(&render_cfg);
    if (!player_sys.prompt_player) {
        audio_render_free_handle(render_cfg.audio_render);
        return -1;
    }
    return 0;
}

int media_sys_buildup(void)
{
    load_speaker_setting();
    // 仅注册音频编解码器
    esp_audio_enc_register_default();
    esp_audio_dec_register_default();
    
    // 构建音频采集/播放系统
    build_capture_system();
    build_player_system();
    return 0;
}

int media_sys_get_provider(esp_webrtc_media_provider_t *provide)
{
    provide->capture = capture_sys.capture_handle;
    provide->player = player_sys.player;
    return 0;
}


int test_capture_to_player(void)
{
    esp_capture_sink_cfg_t sink_cfg = {
        .audio_info = {
            .format_id = ESP_CAPTURE_FMT_ID_PCM,
            .sample_rate = 16000,
            .channel = 1,
            .bits_per_sample = 16,
        },
        .video_info = { .format_id = ESP_CAPTURE_FMT_ID_NONE }
    };

    esp_capture_sink_handle_t capture_path = NULL;
    esp_capture_sink_setup(capture_sys.capture_handle, 0, &sink_cfg, &capture_path);
    esp_capture_sink_enable(capture_path, ESP_CAPTURE_RUN_MODE_ALWAYS);

    av_render_audio_info_t render_aud_info = {
        .codec = AV_RENDER_AUDIO_CODEC_PCM,
        .sample_rate = 16000,
        .channel = 1,
        .bits_per_sample = 16,
    };
    av_render_add_audio_stream(player_sys.player, &render_aud_info);

    uint32_t start_time = (uint32_t)(esp_timer_get_time() / 1000);
    esp_capture_start(capture_sys.capture_handle);

    int frame_count = 0;
    while ((uint32_t)(esp_timer_get_time() / 1000) < start_time + 100000) {
        media_lib_thread_sleep(30);
        esp_capture_stream_frame_t frame = {
            .stream_type = ESP_CAPTURE_STREAM_TYPE_AUDIO,
        };
        while (esp_capture_sink_acquire_frame(capture_path, &frame, true) == ESP_CAPTURE_ERR_OK) {
            frame_count++;
            // 直接播放所有采集数据，不做任何过滤
            av_render_audio_data_t audio_data = {
                .data = frame.data,
                .size = frame.size,
                .pts = frame.pts,
            };
            av_render_add_audio_data(player_sys.player, &audio_data);
            esp_capture_sink_release_frame(capture_path, &frame);
        }
    }

    ESP_LOGI(TAG, "采集完成，共获取 %d 帧音频数据", frame_count);

    esp_capture_stop(capture_sys.capture_handle);
    av_render_reset(player_sys.player);
    return 0;
}

/*
int test_capture_to_player(void)
{
    // 创建G711A转换上下文
    pcm2g711a_ctx_t *g711a_ctx = pcm2g711a_create(16000, 1);
    if (g711a_ctx == NULL) {
        ESP_LOGE(TAG, "Failed to create G711A converter");
        return -1;
    }

    esp_capture_sink_cfg_t sink_cfg = {
        .audio_info = {
            .format_id = ESP_CAPTURE_FMT_ID_PCM,
            .sample_rate = 16000,
            .channel = 1,
            .bits_per_sample = 16,
        },
        .video_info = { .format_id = ESP_CAPTURE_FMT_ID_NONE }
    };

    esp_capture_sink_handle_t capture_path = NULL;
    esp_err_t ret = esp_capture_sink_setup(capture_sys.capture_handle, 0, &sink_cfg, &capture_path);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Failed to setup capture sink: %d", ret);
        pcm2g711a_destroy(g711a_ctx);
        return ret;
    }
    esp_capture_sink_enable(capture_path, ESP_CAPTURE_RUN_MODE_ALWAYS);

    // PCM播放配置（回环测试）
    av_render_audio_info_t render_aud_info = {
        .codec = AV_RENDER_AUDIO_CODEC_PCM,
        .sample_rate = 16000,
        .channel = 1,
        .bits_per_sample = 16,
    };
    ret = av_render_add_audio_stream(player_sys.player, &render_aud_info);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Failed to add PCM audio stream: %d", ret);
        pcm2g711a_destroy(g711a_ctx);
        return ret;
    }

    uint32_t start_time = (uint32_t)(esp_timer_get_time() / 1000);
    esp_capture_start(capture_sys.capture_handle);

    int frame_count = 0;
    int g711a_frame_count = 0;
    uint8_t *g711a_buffer = NULL;

    while ((uint32_t)(esp_timer_get_time() / 1000) < start_time + 30000) {
        media_lib_thread_sleep(30);
        esp_capture_stream_frame_t frame = {
            .stream_type = ESP_CAPTURE_STREAM_TYPE_AUDIO,
        };
        
        while (esp_capture_sink_acquire_frame(capture_path, &frame, true) == ESP_CAPTURE_ERR_OK) {
            frame_count++;
            
            // 分配G711A缓冲区
            size_t required_g711a_size = frame.size / 2;
            if (g711a_buffer) free(g711a_buffer);
            g711a_buffer = (uint8_t *)malloc(required_g711a_size);
            if (!g711a_buffer) {
                esp_capture_sink_release_frame(capture_path, &frame);
                continue;
            }
            
            // PCM转G711A（标准算法）
            size_t g711a_len = 0;
            esp_err_t conv_ret = pcm2g711a((const int16_t *)frame.data, frame.size, 
                                         g711a_buffer, &g711a_len);
            
            if (conv_ret == ESP_OK && g711a_len > 0) {
                g711a_frame_count++;
                
                // G711A转回PCM（标准算法）
                int16_t *pcm_back = (int16_t *)malloc(g711a_len * 2);
                if (pcm_back) {
                    for (size_t i = 0; i < g711a_len; i++) {
                        pcm_back[i] = g711a_to_pcm16(g711a_buffer[i]);
                    }
                    
                    // 播放转回的PCM
                    av_render_audio_data_t audio_data = {
                        .data = (void *)pcm_back,
                        .size = g711a_len * 2,
                        .pts = frame.pts,
                    };
                    av_render_add_audio_data(player_sys.player, &audio_data);
                    
                    free(pcm_back);
                }
            }
            
            esp_capture_sink_release_frame(capture_path, &frame);
        }
    }

    ESP_LOGI(TAG, "采集完成，共获取 %d 帧PCM数据，转换为 %d 帧G711A数据", 
             frame_count, g711a_frame_count);

    // 清理资源
    if (g711a_buffer) free(g711a_buffer);
    esp_capture_stop(capture_sys.capture_handle);
    av_render_reset(player_sys.player);
    pcm2g711a_destroy(g711a_ctx);

    return 0;
}*/

static void music_play_thread(void *arg)
{
    const av_render_handle_t player = player_sys.prompt_player;
#if CONFIG_VOICE_HELP_KEYWORD_PREVIEW
    bool completed = false;
#endif
    // 播放AAC格式音乐
    av_render_audio_info_t render_aud_info = {
        .codec = AV_RENDER_AUDIO_CODEC_AAC,
    };
    const bool stream_added = av_render_add_audio_stream(player, &render_aud_info) == 0;
    
    const int64_t deadline_us = esp_timer_get_time() + (int64_t)music_duration * 1000;
    const uint8_t *clip = music_intro ? music_intro : music_to_play;
    int clip_size = music_intro ? music_intro_size : music_size;
    int music_pos = 0;
    bool loop_logged = false;
    while (stream_added && atomic_load(&music_state) == MUSIC_PLAYING &&
           (music_duration == 0 || esp_timer_get_time() < deadline_us)) {
        int remaining = clip_size - music_pos;
        const uint8_t *adts_header = clip + music_pos;
        if (remaining < 7 || adts_header[0] != 0xff || (adts_header[1] & 0xf6) != 0xf0) {
            break;
        }
        int frame_size = ((adts_header[3] & 0x03) << 11) | (adts_header[4] << 3) | (adts_header[5] >> 5);
        if (frame_size < ((adts_header[1] & 1) ? 7 : 9) || frame_size > remaining) {
            break;
        }
        av_render_audio_data_t audio_data = {
            .data = (uint8_t *)adts_header,
            .size = frame_size,
        };
        if (av_render_add_audio_data(player, &audio_data) != 0) {
            break;
        }
        music_pos += frame_size;

        // EMBED_TXTFILES appends a NUL byte to some legacy AAC prompts.
        if (music_pos == clip_size || (music_pos == clip_size - 1 && clip[music_pos] == 0)) {
            music_pos = 0;
            if (clip != music_to_play) {
                ESP_LOGI(TAG, "Starting outgoing waiting music");
                clip = music_to_play;
                clip_size = music_size;
                continue;
            }
            if (music_duration == 0) {
                // 播放完后等待FIFO排空
                av_render_fifo_stat_t stat = { 0 };
                while (atomic_load(&music_state) == MUSIC_PLAYING) {
                    av_render_get_audio_fifo_level(player, &stat);
                    if (stat.data_size > 0 || stat.render_data_size > 0) {
                        media_lib_thread_sleep(50);
                        continue;
                    }
                    break;
                }
#if CONFIG_VOICE_HELP_KEYWORD_PREVIEW
                completed = true;
#endif
                break;
            }
            if (!loop_logged) {
                ESP_LOGI(TAG, "Repeating call audio");
                loop_logged = true;
            }
        }
    }
    
    av_render_reset(player);
#if CONFIG_VOICE_HELP_KEYWORD_PREVIEW
    voice_help_tone_done(music_to_play, completed && atomic_load(&music_state) == MUSIC_PLAYING);
    voice_help_tone_active(false);
#endif
    atomic_store(&music_state, MUSIC_IDLE);
    media_lib_thread_destroy(NULL);
}

int play_music_with_intro(const uint8_t *intro, int intro_size, const uint8_t *data, int size, int duration)
{
    if (!player_sys.prompt_player || !data || size < 7 || duration < 0) return -1;
    stop_music();
    
#if CONFIG_VOICE_HELP_KEYWORD_PREVIEW
    voice_help_tone_active(true);
#endif
    music_to_play = data;
    music_size = size;
    music_duration = duration;
    music_intro = intro;
    music_intro_size = intro_size;
    atomic_store(&music_state, MUSIC_PLAYING);
    
    media_lib_thread_handle_t thread;
    int ret = media_lib_thread_create_from_scheduler(&thread, "music_player", music_play_thread, NULL);
    if (ret != 0) {
#if CONFIG_VOICE_HELP_KEYWORD_PREVIEW
        voice_help_tone_active(false);
#endif
        atomic_store(&music_state, MUSIC_IDLE);
        ESP_LOGE(TAG, "Fail to create music_player thread");
        return ret;
    }
    
    return 0;
}

int play_music(const uint8_t *data, int size, int duration)
{
    return play_music_with_intro(NULL, 0, data, size, duration);
}

int stop_music()
{
    int state = MUSIC_PLAYING;
    if (atomic_compare_exchange_strong(&music_state, &state, MUSIC_STOPPING) || state == MUSIC_STOPPING) {
        while (atomic_load(&music_state) == MUSIC_STOPPING) {
            media_lib_thread_sleep(20);
        }
    }
    return 0;
}
