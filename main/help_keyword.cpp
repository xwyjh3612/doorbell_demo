#include "help_keyword.h"

#include <atomic>
#include <cstring>
#include <memory>
#include <new>
#include "codec_init.h"
#include "common.h"
#include "esp_codec_dev.h"
#include "esp_console.h"
#include "esp_log.h"
#include "esp_mn_models.h"
#include "esp_mn_speech_commands.h"
#include "esp_partition.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "model_path.h"
#include "voice_signaling_transport.h"
#include "otaupgrade.h"
#include "webrtc_mqtt.h"

namespace {
constexpr char TAG[] = "VOICE_SOS";
enum Command { Wake = 1, Help, Confirm, Cancel };
enum class Prompt { Pending, Played, Failed };
enum class Phase { Idle, Prompt, Confirm };
constexpr int SampleRate = 16000;
constexpr int ConfirmMs = 8000;
constexpr int PromptMaxMs = 6500;
constexpr char ModelPartition[] = "sos_model";
extern const uint8_t prompt_start[] asm("_binary_help_confirm_aac_start");
extern const uint8_t prompt_end[] asm("_binary_help_confirm_aac_end");
SemaphoreHandle_t mic_gate = nullptr;
std::atomic<bool> call_mic{false}, tone{false}, armed{false}, listening{false};
std::atomic<Prompt> prompt{Prompt::Failed};
std::atomic<Phase> phase{Phase::Idle};
std::atomic<unsigned> matches{0}, confirmations{0}, queued{0};

int64_t now_ms() { return esp_timer_get_time() / 1000; }

bool available()
{
    return !call_mic.load() && !ota_is_in_progress() &&
           webrtc_get_call_state() == CALL_STATE_IDLE;
}
bool idle() { return available() && !tone.load(); }

// The call AFE can use ESP-SR's single global mapping when a "model"
// partition exists. In that layout release the recognizer before each call.
// Without that partition the recognizer can retain its own model in idle RAM.
struct Session {
    srmodel_list_t *models = nullptr;
    const esp_mn_iface_t *mn = nullptr;
    model_iface_data_t *model = nullptr;
    esp_codec_dev_handle_t mic = nullptr;
    bool mic_open = false;
    bool configured = false;
    bool confirm_vocabulary = false;
    ~Session()
    {
        reset();
    }

    void close_mic()
    {
        if (mic_open) {
            (void)esp_codec_dev_close(mic);
            mic_open = false;
        }
    }

    void reset()
    {
        close_mic();
        if (model) mn->destroy(model);
        if (models) esp_srmodel_deinit(models);
        model = nullptr;
        models = nullptr;
        mn = nullptr;
        pcm.reset();
        configured = false;
    }

    bool setup(bool confirm)
    {
        if (!model) {
            models = esp_srmodel_init(ModelPartition);
            if (!models) return false;
            char *name = esp_srmodel_filter(models, ESP_MN_PREFIX, ESP_MN_CHINESE);
            if (!name) return false;
            mn = esp_mn_handle_from_name(name);
            if (!mn || !available()) return false;
            model = mn->create(name, 5000);
            if (!model || mn->get_samp_rate(model) != SampleRate) return false;
            const int samples = mn->get_samp_chunksize(model);
            if (samples <= 0 || samples > 2048) return false;
            pcm.reset(new (std::nothrow) int16_t[samples]);
            if (!pcm) return false;
            chunk_bytes = samples * sizeof(int16_t);
        }
        if (!available()) return false;
        if (configured && confirm_vocabulary == confirm) return true;
        configured = false;
        // MultiNet 7 owns its command list; replace only the command entries.
        // Keep short confirmation words out of the initial vocabulary.
        if (esp_mn_commands_clear() != ESP_OK) return false;
        if (confirm) {
            if (esp_mn_commands_add(Help, "jiu ming") != ESP_OK ||
                esp_mn_commands_add(Confirm, "que ren") != ESP_OK ||
                esp_mn_commands_add(Cancel, "qu xiao") != ESP_OK) return false;
        } else if (esp_mn_commands_add(Wake, "jiu ming jiu ming") != ESP_OK) return false;
        auto *errors = esp_mn_commands_update();
        if ((errors && errors->num) || !available()) return false;
        confirm_vocabulary = confirm;
        configured = true;
        return true;
    }

    bool open_mic()
    {
        if (!idle()) return false;
        esp_codec_dev_sample_info_t info{};
        // Same mono slot as the existing INMP441 capture source.
        info.sample_rate = SampleRate;
        info.bits_per_sample = 16;
        info.channel = 2;
        info.channel_mask = 1;
        mic = get_record_handle();
        mic_open = mic && esp_codec_dev_open(mic, &info) == ESP_CODEC_DEV_OK;
        return mic_open;
    }

    std::unique_ptr<int16_t[]> pcm;
    int chunk_bytes = 0;
};

struct Detection {
    int command = 0;
    float probability = 0;
    bool fault = false;
};

Detection listen(Session &s, bool retain_model, bool confirming, int64_t prompt_deadline = 0)
{
    if (!available() || xSemaphoreTake(mic_gate, 0) != pdTRUE) return {};
    Detection result;
    {
        if (available() && s.setup(confirming)) {
            if (confirming) {
                // Load the confirmation model during playback, but don't sample
                // anything until our own prompt has drained and the echo settles.
                while (available() && now_ms() < prompt_deadline &&
                       (prompt.load() == Prompt::Pending ||
                        (prompt.load() == Prompt::Played && tone.load()))) {
                    vTaskDelay(pdMS_TO_TICKS(20));
                }
                if (idle() && prompt.load() == Prompt::Played && now_ms() < prompt_deadline) {
                    vTaskDelay(pdMS_TO_TICKS(220));
                }
            }
            const bool can_listen = idle() && (!confirming ||
                (prompt.load() == Prompt::Played && now_ms() < prompt_deadline));
            if (can_listen && s.open_mic()) {
                s.mn->clean(s.model);
                listening.store(true);
                if (confirming) {
                    phase.store(Phase::Confirm);
                    ESP_LOGI(TAG, "Awaiting spoken confirmation for %d ms", ConfirmMs);
                }
                const int64_t deadline = confirming ? now_ms() + ConfirmMs : INT64_MAX;
                while (idle() && now_ms() < deadline) {
                    if (esp_codec_dev_read(s.mic, s.pcm.get(), s.chunk_bytes) != ESP_CODEC_DEV_OK) {
                        result.fault = idle();
                        break;
                    }
                    if (!idle() || now_ms() >= deadline) break;
                    const auto status = s.mn->detect(s.model, s.pcm.get());
                    if (status == ESP_MN_STATE_DETECTED && idle() && now_ms() < deadline) {
                        auto *r = s.mn->get_results(s.model);
                        if (r && r->num > 0) {
                            const int cmd = r->command_id[0];
                            if (confirming ? (cmd == Help || cmd == Confirm || cmd == Cancel) : cmd == Wake) {
                                result = {cmd, r->prob[0], false};
                                break;
                            }
                        }
                    }
                    if (status != ESP_MN_STATE_DETECTING) s.mn->clean(s.model);
                    vTaskDelay(1);
                }
                listening.store(false);
            } else if (can_listen && idle()) {
                result.fault = true;
            }
        } else if (available()) {
            result.fault = true;
        }
    }
    s.close_mic();
    if (!retain_model || !s.configured || result.fault) {
        s.reset();
    }
    xSemaphoreGive(mic_gate);
    return result;
}

void recognition_task(void *)
{
    ESP_LOGI(TAG, "Listening locally for 救命救命 (log-only until armed)");
    const bool retain_model = esp_partition_find_first(ESP_PARTITION_TYPE_DATA,
        ESP_PARTITION_SUBTYPE_ANY, "model") == nullptr;
    Session session;
    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(600));
        if (!idle()) continue;
        const auto wake = listen(session, retain_model, false);
        if (wake.fault) {
            ESP_LOGW(TAG, "Recognition unavailable; retrying in 5s. Normal calls remain available.");
            vTaskDelay(pdMS_TO_TICKS(5000));
        }
        if (wake.command != Wake) continue;
        const unsigned hits = ++matches;
        const bool live_at_wake = armed.load();

        // Serialize with incoming call/prompt changes without holding the mic lease.
        voice_call_lock();
        if (!idle()) {
            voice_call_unlock();
            continue;
        }
        phase.store(Phase::Prompt);
        prompt.store(Prompt::Pending);
        const int64_t prompt_deadline = now_ms() + PromptMaxMs;
        const int prompted = play_music(prompt_start, prompt_end - prompt_start, 0);
        voice_call_unlock();
        ESP_LOGI(TAG, "Matched 救命救命 score=%.3f (hit %u); confirmation required",
                 (double)wake.probability, hits);
        if (prompted != 0) {
            prompt.store(Prompt::Failed);
            phase.store(Phase::Idle);
            ESP_LOGW(TAG, "Confirmation prompt could not start; no call queued");
            continue;
        }

        const auto reply = listen(session, retain_model, true, prompt_deadline);
        phase.store(Phase::Idle);
        if (reply.command != Help && reply.command != Confirm) {
            ESP_LOGI(TAG, "No call queued: %s", reply.command == Cancel ? "cancelled by voice" :
                     reply.fault ? "recognizer unavailable" : "not confirmed or interrupted");
            continue;
        }
        ++confirmations;
        Mqtt *mqtt = VoiceSignaling::GetMqttInstance();
        if (!live_at_wake || !armed.load() || !idle()) {
            ESP_LOGI(TAG, "Confirmed score=%.3f; call skipped: log-only, disarmed or busy", (double)reply.probability);
        } else if (!mqtt || !mqtt->IsConnected()) {
            ESP_LOGW(TAG, "Confirmed; offline, no call queued");
        } else if (voice_call_offer(nullptr) == 0) {
            ESP_LOGI(TAG, "Confirmed score=%.3f; call queued (%u)", (double)reply.probability, ++queued);
        } else {
            ESP_LOGW(TAG, "Confirmed; call queue rejected the request");
        }
    }
}

int console(int argc, char **argv)
{
    if (!mic_gate) {
        ESP_LOGW(TAG, "Preview did not start; see boot log");
        return 1;
    }
    if (argc == 2 && strcmp(argv[1], "arm") == 0) armed.store(true);
    else if (argc == 2 && strcmp(argv[1], "disarm") == 0) armed.store(false);
    else if (argc != 1 && !(argc == 2 && strcmp(argv[1], "status") == 0)) return 1;
    const auto current = phase.load();
    ESP_LOGI(TAG, "mode=%s phase=%s listening=%d hits=%u confirmations=%u calls_queued=%u",
             armed.load() ? "live" : "log-only",
             current == Phase::Prompt ? "prompt" : current == Phase::Confirm ? "confirm" : "idle",
             listening.load(), matches.load(), confirmations.load(), queued.load());
    return 0;
}
} // namespace

extern "C" esp_err_t voice_help_start(void)
{
    if (mic_gate) return ESP_ERR_INVALID_STATE;
    const auto *part = esp_partition_find_first(ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_ANY, ModelPartition);
    uint32_t count = 0;
    // The matching esp-sr pack has two entries: the command FST and mn7_cn.
    if (!part || esp_partition_read(part, 0, &count, sizeof(count)) != ESP_OK || count != 2) {
        ESP_LOGW(TAG, "Preview model and command table missing; flash the complete preview image");
        return ESP_ERR_INVALID_STATE;
    }
    mic_gate = xSemaphoreCreateBinary();
    if (!mic_gate) return ESP_ERR_NO_MEM;
    xSemaphoreGive(mic_gate);
    if (xTaskCreatePinnedToCore(recognition_task, "voice_sos", 12288, nullptr, 4, nullptr, 1) != pdPASS) {
        vSemaphoreDelete(mic_gate);
        mic_gate = nullptr;
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

extern "C" bool voice_help_capture_begin(void)
{
    if (!mic_gate) return true;
    call_mic.store(true);
    if (xSemaphoreTake(mic_gate, pdMS_TO_TICKS(1500)) != pdTRUE) {
        ESP_LOGE(TAG, "Idle recognizer did not release the mic; capture aborted to avoid concurrent access");
        call_mic.store(false);
        return false;
    }
    xSemaphoreGive(mic_gate);
    return true;
}

extern "C" void voice_help_capture_end(void) { call_mic.store(false); }
extern "C" void voice_help_tone_active(bool active) { tone.store(active); }
extern "C" void voice_help_tone_done(const uint8_t *data, bool completed)
{
    if (data == prompt_start) prompt.store(completed ? Prompt::Played : Prompt::Failed);
}

extern "C" esp_err_t voice_help_register_console(void)
{
    esp_console_cmd_t cmd{};
    cmd.command = "sos";
    cmd.help = "Mandarin help phrase preview: sos status|arm|disarm (arm lasts until reboot)";
    cmd.func = console;
    return esp_console_cmd_register(&cmd);
}
