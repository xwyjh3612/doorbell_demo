#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <time.h>
#include <string>
#include <new>
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "sdkconfig.h"
#if CONFIG_VOICE_WIFI_TRANSPORT && CONFIG_SPIRAM_ALLOW_STACK_EXTERNAL_MEMORY
#include "freertos/idf_additions.h"
#include "esp_heap_caps.h"
#endif
#include "cJSON.h"
#if !CONFIG_VOICE_WIFI_TRANSPORT
#include "mqtt_offer_recovery.h"
#endif
#include "esp_log.h"
#include "media_lib_os.h"
#include "esp_peer_signaling.h"
#include <esp_event.h>
#include <esp_log.h>
#include <esp_system.h>
#include <sys/param.h>
#include "esp_netif.h"

#include "mqtt_signaling.h"
#include "app_config.h"
#include "esp_webrtc.h"
#include "esp_peer.h"
#include "voice_signaling_transport.h"
#include "server_provisioning.h"
#include "door_bell_audio.h"
#include "otaupgrade.h"
#include "common.h"
#include "media_sys.h"
#include "webrtc_mqtt.h"

class CallControlGuard {
public:
    CallControlGuard() { voice_call_lock(); }
    ~CallControlGuard() { voice_call_unlock(); }
};

extern "C" {
    const esp_peer_signaling_impl_t *esp_signaling_get_mqtt_impl(void);
    void mqtt_sig_set_device_id(const char *device_id);
    void mqtt_sig_send_ring(const char *target);
    void mqtt_sig_restart(void);
}

static void *g_webrtc_handle = NULL;
static mqtt_sig_event_cb_t g_sig_event_cb = NULL;
static void *g_sig_event_ctx = NULL;

#define TAG "MQTT_SIG"

static void mqtt_sig_emit_event(mqtt_sig_event_t event, const char *peer_id)
{
    if (g_sig_event_cb) {
        g_sig_event_cb(event, peer_id, g_sig_event_ctx);
    }
}

// 动态获取主题
static inline void get_up_topic(char* buf, size_t len) {
    app_config_t* cfg = app_config_get();
    snprintf(buf, len, "%s/%s/up", cfg->base_topic, cfg->device_id);
}

static inline void get_down_topic(char* buf, size_t len) {
    app_config_t* cfg = app_config_get();
    snprintf(buf, len, "%s/%s/down", cfg->base_topic, cfg->device_id);
}

static bool g_mqtt_initialized = false;
static bool g_mqtt_connected = false;
static QueueHandle_t mqtt_messages;

struct MqttMessage {
    std::string topic;
    std::string payload;
    Mqtt::FragmentOffsets fragments;
    enum class Kind { Message, Connected, Disconnected } kind = Kind::Message;
};

static void mqtt_message_handler(const std::string& topic, const std::string& payload, const Mqtt::FragmentOffsets& fragments);
static void mqtt_connection_handler(bool connected);

static void mqtt_message_task(void *param)
{
    (void)param;
    for (;;) {
        MqttMessage *message = NULL;
        if (xQueueReceive(mqtt_messages, &message, portMAX_DELAY) == pdPASS) {
            if (message->kind == MqttMessage::Kind::Message) {
                mqtt_message_handler(message->topic, message->payload, message->fragments);
            } else {
                mqtt_connection_handler(message->kind == MqttMessage::Kind::Connected);
            }
            delete message;
        }
    }
}

static bool init_mqtt_message_queue(void)
{
    if (mqtt_messages) {
        return true;
    }
    mqtt_messages = xQueueCreate(16, sizeof(MqttMessage *));
    if (!mqtt_messages) {
        return false;
    }
#if CONFIG_VOICE_WIFI_TRANSPORT && CONFIG_SPIRAM_ALLOW_STACK_EXTERNAL_MEMORY
    // Dispatch only; flash updates run in the separate internal OTA task.
    const auto created = xTaskCreateWithCaps(mqtt_message_task, "mqtt_messages", 8192, NULL, 5, NULL,
                                             MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
#else
    const auto created = xTaskCreate(mqtt_message_task, "mqtt_messages", 8192, NULL, 5, NULL);
#endif
    if (created != pdPASS) {
        vQueueDelete(mqtt_messages);
        mqtt_messages = NULL;
        return false;
    }
    return true;
}

static void dispatch_mqtt_message(const std::string& topic, const std::string& payload, const Mqtt::FragmentOffsets& fragments)
{
    MqttMessage *message = new (std::nothrow) MqttMessage{topic, payload, fragments};
    if (!message || !mqtt_messages || xQueueSend(mqtt_messages, &message, 0) != pdPASS) {
        delete message;
        ESP_LOGE(TAG, "MQTT 消息队列不可用或已满");
    }
}

static void dispatch_mqtt_connection(bool connected)
{
    MqttMessage *message = new (std::nothrow) MqttMessage{
        {}, {}, {}, connected ? MqttMessage::Kind::Connected : MqttMessage::Kind::Disconnected};
    if (!message || !mqtt_messages || xQueueSend(mqtt_messages, &message, 0) != pdPASS) {
        delete message;
        ESP_LOGE(TAG, "MQTT连接事件队列不可用或已满");
    }
}

extern "C" void mqtt_sig_transport_ready(void) { dispatch_mqtt_connection(true); }

enum class SdpDirection { Disabled, Offer, Answer };

typedef struct {
    char *device_id;
    char *peer_id;
    char *ice_url;
    char *ice_user;
    char *ice_psw;
    bool signaling_ready;
    bool is_initiator;
    SdpDirection sdp_direction; // Accessed by the WebRTC task as well as call control.
    bool ice_reload_started;
    esp_peer_signaling_cfg_t cfg;
    TaskHandle_t ice_timer;
    bool ice_reload_stop;
    char *pending_sdp;
    char incoming_offer_from[32];
    bool pending_offer_waiting;
    char *pending_candidates[10];
    int pending_candidate_count;
#if CONFIG_VOICE_WIFI_TRANSPORT
    time_t pending_bye_at;
#endif
} mqtt_sig_t;

static void set_sdp_direction(mqtt_sig_t *sg, SdpDirection direction)
{
    __atomic_store_n(&sg->sdp_direction, direction, __ATOMIC_RELEASE);
}

static void clear_pending_offer(mqtt_sig_t *sg)
{
    free(sg->pending_sdp);
    sg->pending_sdp = NULL;
    for (int i = 0; i < sg->pending_candidate_count; ++i) {
        free(sg->pending_candidates[i]);
        sg->pending_candidates[i] = NULL;
    }
    sg->pending_candidate_count = 0;
    sg->pending_offer_waiting = false;
    sg->incoming_offer_from[0] = '\0';
}

void mqtt_sig_cancel_negotiation(void)
{
    extern esp_peer_signaling_handle_t g_mqtt_sig_handle;
    if (auto *sg = static_cast<mqtt_sig_t *>(g_mqtt_sig_handle)) {
        set_sdp_direction(sg, SdpDirection::Disabled);
        clear_pending_offer(sg);
    }
}

static void mqtt_sig_apply_ice(mqtt_sig_t *sg, const char *url, const char *user, const char *password)
{
    // The official on_ice_info callback restarts an existing peer. A routine
    // MQTT recovery/config refresh must not renegotiate a connected call.
    // Keep the current strings alive too: the peer retains their pointers.
    if (webrtc_get_call_state() == CALL_STATE_CONNECTED && sg->ice_url && sg->ice_user && sg->ice_psw) {
        ESP_LOGI(TAG, "ICE refresh ignored during connected call; current peer/config retained");
        return;
    }
    char *next_url = strdup(url), *next_user = strdup(user), *next_password = strdup(password);
    if (!next_url || !next_user || !next_password) {
        free(next_url); free(next_user); free(next_password);
        ESP_LOGE(TAG, "Could not store ICE configuration; previous config retained");
        return;
    }
    free(sg->ice_url); free(sg->ice_user); free(sg->ice_psw);
    sg->ice_url = next_url; sg->ice_user = next_user; sg->ice_psw = next_password;
    ESP_LOGI(TAG, "ICE configuration saved");
    esp_peer_signaling_ice_info_t ice_info = {
        .server_info = {.stun_url = sg->ice_url, .user = sg->ice_user, .psw = sg->ice_psw},
        .is_initiator = sg->is_initiator,
    };
    if (sg->cfg.on_ice_info) sg->cfg.on_ice_info(&ice_info, sg->cfg.ctx);
}

void mqtt_sig_set_device_id(const char *device_id)
{
    if (device_id) {
        app_config_set_device_id(device_id);
    }
}

void mqtt_sig_set_event_handler(mqtt_sig_event_cb_t cb, void *ctx)
{
    g_sig_event_cb = cb;
    g_sig_event_ctx = ctx;
}

void mqtt_sig_answer_call(void)
{
    extern esp_peer_signaling_handle_t g_mqtt_sig_handle;
    
    if (g_mqtt_sig_handle == NULL) {
        ESP_LOGE(TAG, "MQTT signaling not initialized");
        return;
    }
    
    mqtt_sig_t *sg = (mqtt_sig_t *)g_mqtt_sig_handle;
    
    if (sg->pending_sdp) {
        static int answer_count = 0;
        answer_count++;
        ESP_LOGI(TAG, "==== Answer call #%d, from %s ====", answer_count, sg->incoming_offer_from);
        
        sg->is_initiator = false;
        
        // 必须先关闭旧的 peer connection！
        if (g_webrtc_handle) {
            ESP_LOGI(TAG, "First disable peer connection before re-enable");
            set_sdp_direction(sg, SdpDirection::Disabled);
            esp_webrtc_enable_peer_connection(g_webrtc_handle, false);
            vTaskDelay(pdMS_TO_TICKS(200));
            ESP_LOGI(TAG, "Peer connection disabled, now re-enable");
        }
        
        ESP_LOGI(TAG, "g_webrtc_handle=%p, ice_url=%p, ice_user=%p, ice_psw=%p", 
                 g_webrtc_handle, sg->ice_url, sg->ice_user, sg->ice_psw);
        
        if (g_webrtc_handle && sg->ice_url && sg->ice_user && sg->ice_psw) {
            ESP_LOGI(TAG, "ICE URL: %s, User: %s, PSW: %s", sg->ice_url, sg->ice_user, sg->ice_psw);
            ESP_LOGI(TAG, "Re-sending ICE info with is_initiator=false");
            esp_peer_signaling_ice_info_t ice_info = {
                .server_info = {
                    .stun_url = sg->ice_url,
                    .user = sg->ice_user,
                    .psw = sg->ice_psw,
                },
                .is_initiator = false,
            };
            if (sg->cfg.on_ice_info) {
                ESP_LOGI(TAG, "Calling on_ice_info callback...");
                sg->cfg.on_ice_info(&ice_info, sg->cfg.ctx);
            }
        }
        
        if (g_webrtc_handle) {
            ESP_LOGI(TAG, "Enabling peer connection before sending SDP");
            set_sdp_direction(sg, SdpDirection::Answer);
            esp_webrtc_enable_peer_connection(g_webrtc_handle, true);
        }
        
        if (sg->cfg.on_msg) {
            esp_peer_signaling_msg_t msg = {
                .type = ESP_PEER_SIGNALING_MSG_SDP,
                .data = (uint8_t *)strdup(sg->pending_sdp),
                .size = (int)strlen(sg->pending_sdp),
            };
            sg->cfg.on_msg(&msg, sg->cfg.ctx);
            free(msg.data);
        }
        ESP_LOGI(TAG, "wait press candidates %d", sg->pending_candidate_count);
        
        for (int i = 0; i < sg->pending_candidate_count; i++) {
            if (sg->pending_candidates[i] && sg->cfg.on_msg) {
            ESP_LOGI(TAG, "press candidates %s", sg->pending_candidates[i]);
                esp_peer_signaling_msg_t cand_msg = {
                    .type = ESP_PEER_SIGNALING_MSG_CANDIDATE,
                    .data = (uint8_t *)strdup(sg->pending_candidates[i]),
                    .size = (int)strlen(sg->pending_candidates[i]),
                };
                sg->cfg.on_msg(&cand_msg, sg->cfg.ctx);
                free(cand_msg.data);
                free(sg->pending_candidates[i]);
                sg->pending_candidates[i] = NULL;
            }
        }
        sg->pending_candidate_count = 0;
        
        
        if (sg->cfg.on_connected) {
            sg->cfg.on_connected(sg->cfg.ctx);
        }
        
        free(sg->pending_sdp);
        sg->pending_sdp = NULL;
        sg->pending_offer_waiting = false;
    } else {
        ESP_LOGW(TAG, "No pending offer to answer");
    }
}

static void mqtt_sig_reject_call_impl(bool crossed)
{
    extern esp_peer_signaling_handle_t g_mqtt_sig_handle;
    
    if (g_mqtt_sig_handle == NULL) {
        ESP_LOGE(TAG, "MQTT signaling not initialized");
        return;
    }
    
    mqtt_sig_t *sg = (mqtt_sig_t *)g_mqtt_sig_handle;
    
    ESP_LOGI(TAG, "Rejecting call from %s", sg->incoming_offer_from);
    
    mqtt_sig_cancel_negotiation();
    
    Mqtt* mqtt = VoiceSignaling::GetMqttInstance();
    if (!mqtt || !mqtt->IsConnected()) {
        ESP_LOGE(TAG, "MQTT not connected");
        return;
    }
    
    char topic[128];
    char payload[160];
    get_up_topic(topic, sizeof(topic));
    snprintf(payload, sizeof(payload), 
             "{\"type\":\"reject\",\"from\":\"%s\",\"timestamp\":%ld%s}",
             sg->device_id, (long)time(NULL), crossed ? ",\"data\":\"crossed\"" : "");
    
    mqtt->Publish(topic, payload, 1);
    ESP_LOGI(TAG, "Reject sent: %s", payload);
    
    sg->incoming_offer_from[0] = '\0';
}

void mqtt_sig_reject_call(void)
{
    mqtt_sig_reject_call_impl(false);
}

void mqtt_sig_reject_crossed_call(void)
{
    mqtt_sig_reject_call_impl(true);
}

static bool publish_bye(mqtt_sig_t *sg, Mqtt *mqtt, time_t ended_at)
{
    if (!mqtt || !mqtt->IsConnected()) return false;
    char topic[128];
    char payload[128];
    get_up_topic(topic, sizeof(topic));
    snprintf(payload, sizeof(payload),
             "{\"type\":\"bye\",\"from\":\"%s\",\"timestamp\":%ld}",
             sg->device_id, (long)ended_at);
    if (!mqtt->Publish(topic, payload, 1)) return false;
    ESP_LOGI(TAG, "Bye sent: %s", payload);
    return true;
}

#if CONFIG_VOICE_WIFI_TRANSPORT
static void flush_pending_bye(mqtt_sig_t *sg, Mqtt *mqtt)
{
    if (sg->pending_bye_at && publish_bye(sg, mqtt, sg->pending_bye_at)) {
        sg->pending_bye_at = 0;
        ESP_LOGI(TAG, "Replayed hangup after Wi-Fi reconnect");
    }
}
#endif

void mqtt_sig_close_call(void)
{
    extern esp_peer_signaling_handle_t g_mqtt_sig_handle;
    
    if (g_mqtt_sig_handle == NULL) {
        ESP_LOGE(TAG, "MQTT signaling not initialized");
        return;
    }
    
    mqtt_sig_t *sg = (mqtt_sig_t *)g_mqtt_sig_handle;
    
    ESP_LOGI(TAG, "Closing call");
    mqtt_sig_cancel_negotiation();
    
    Mqtt *mqtt = VoiceSignaling::GetMqttInstance();
    const time_t ended_at = time(NULL);
    const bool sent = publish_bye(sg, mqtt, ended_at);
#if CONFIG_VOICE_WIFI_TRANSPORT
    sg->pending_bye_at = sent ? 0 : ended_at;
    if (!sent) ESP_LOGW(TAG, "Hangup pending until Wi-Fi MQTT reconnects");
#else
    if (!sent) ESP_LOGW(TAG, "MQTT hangup publish failed");
#endif
    sg->incoming_offer_from[0] = '\0';
}

void mqtt_sig_set_peer_id(const char *peer_id)
{
}

void mqtt_sig_send_ring(const char *target)
{
    extern esp_peer_signaling_handle_t g_mqtt_sig_handle;
    
    if (g_mqtt_sig_handle == NULL) {
        ESP_LOGE(TAG, "MQTT signaling not initialized");
        return;
    }
    
    mqtt_sig_t *sg = (mqtt_sig_t *)g_mqtt_sig_handle;
    
    sg->is_initiator = true;
    set_sdp_direction(sg, SdpDirection::Offer);

    // The previous call may have been answered as a callee. Its cached ICE
    // role survives closing the media connection, so refresh that local role
    // before ACCEPT_CALL enables a new outgoing peer. Wire protocol unchanged.
    if (sg->cfg.on_ice_info && sg->ice_url && sg->ice_user && sg->ice_psw) {
        esp_peer_signaling_ice_info_t ice_info = {
            .server_info = {
                .stun_url = sg->ice_url,
                .user = sg->ice_user,
                .psw = sg->ice_psw,
            },
            .is_initiator = true,
        };
        sg->cfg.on_ice_info(&ice_info, sg->cfg.ctx);
    }
    
    if (sg->cfg.on_msg) {
        const char *cmd = "ACCEPT_CALL";
        esp_peer_signaling_msg_t msg = {
            .type = ESP_PEER_SIGNALING_MSG_CUSTOMIZED,
            .data = (uint8_t *)strdup(cmd),
            .size = (int)strlen(cmd),
        };
        ESP_LOGI(TAG, "Triggering offer via on_msg callback");
        sg->cfg.on_msg(&msg, sg->cfg.ctx);
        free(msg.data);
    }
}


void mqtt_sig_trigger_offer(void)
{
    extern esp_peer_signaling_handle_t g_mqtt_sig_handle;
    
    if (g_mqtt_sig_handle == NULL) {
        ESP_LOGE(TAG, "MQTT signaling not initialized");
        return;
    }
    
    mqtt_sig_t *sg = (mqtt_sig_t *)g_mqtt_sig_handle;
    sg->is_initiator = true;
    set_sdp_direction(sg, SdpDirection::Offer);
    
    if (sg->cfg.on_connected) {
        ESP_LOGI(TAG, "mqtt_sig_trigger_offer: triggering peer connection");
        sg->cfg.on_connected(sg->cfg.ctx);
    }
}

static int mqtt_send_up(mqtt_sig_t *sg, const char *type, const char *data)
{
    char topic[128];
    get_up_topic(topic, sizeof(topic));

    cJSON *json = cJSON_CreateObject();
    cJSON_AddStringToObject(json, "type", type);
    if (data) {
        cJSON_AddStringToObject(json, "data", data);
    }
    cJSON_AddStringToObject(json, "from", sg->device_id);
    cJSON_AddNumberToObject(json, "timestamp", time(NULL));

    char *payload = cJSON_PrintUnformatted(json);
    cJSON_Delete(json);

    if (payload) {
        ESP_LOGI(TAG, "MQTT UP [%s]: %s", topic, payload);
        
        Mqtt* mqtt = VoiceSignaling::GetMqttInstance();
        if (mqtt && mqtt->IsConnected()) {
            mqtt->Publish(topic, payload, 1);
        }
        
        free(payload);
        return 0;
    }
    return -1;
}

void mqtt_sig_send_timeout(const char *target)
{
    extern esp_peer_signaling_handle_t g_mqtt_sig_handle;
    
    if (g_mqtt_sig_handle == NULL) {
        ESP_LOGE(TAG, "MQTT signaling not initialized");
        return;
    }
    
    mqtt_sig_t *sg = (mqtt_sig_t *)g_mqtt_sig_handle;
    
    ESP_LOGI(TAG, "Sending timeout to %s", target);
    
    mqtt_sig_cancel_negotiation();
    
    Mqtt* mqtt = VoiceSignaling::GetMqttInstance();
    if (!mqtt || !mqtt->IsConnected()) {
        ESP_LOGE(TAG, "MQTT not connected");
        return;
    }
    
    char topic[128];
    char payload[128];
    get_up_topic(topic, sizeof(topic));
    snprintf(payload, sizeof(payload), 
             "{\"type\":\"timeout\",\"from\":\"%s\",\"timestamp\":%ld}",
             sg->device_id, (long)time(NULL));
    
    mqtt->Publish(topic, payload, 1);
    ESP_LOGI(TAG, "Timeout sent: %s", payload);
}

static void send_ice_request(void)
{
    cJSON *ice_req = cJSON_CreateObject();
    cJSON_AddStringToObject(ice_req, "type", "ice_request");
    cJSON_AddNumberToObject(ice_req, "timestamp", time(NULL));
    
    char *req_payload = cJSON_PrintUnformatted(ice_req);
    if (req_payload) {
        char topic[128];
        get_up_topic(topic, sizeof(topic));
        
        Mqtt* mqtt = VoiceSignaling::GetMqttInstance();
        if (mqtt && mqtt->IsConnected()) {
            mqtt->Publish(topic, req_payload, 1);
            ESP_LOGI(TAG, "Sent ice_request");
        }
        free(req_payload);
    }
    cJSON_Delete(ice_req);
}

static void __attribute__((unused)) ice_refresh_task(void *param)
{
    mqtt_sig_t *sg = (mqtt_sig_t *)param;
    while (!sg->ice_reload_stop) {
        vTaskDelay(pdMS_TO_TICKS(30 * 60 * 1000));
        if (sg->ice_reload_stop) break;
        ESP_LOGI(TAG, "Refreshing ICE servers...");
        send_ice_request();
    }
    vTaskDelete(NULL);
}

static bool speaker_id_valid(const char *id)
{
    const size_t size = strlen(id);
    return size > 0 && size <= 64 &&
        strspn(id, "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789_-") == size;
}

// Runs on the MQTT message task, outside both the AT reader and the call lock.
static void handle_speaker_control(const cJSON *json)
{
    const cJSON *from = cJSON_GetObjectItemCaseSensitive(json, "from");
    const cJSON *target = cJSON_GetObjectItemCaseSensitive(json, "target");
    const cJSON *data = cJSON_GetObjectItemCaseSensitive(json, "data");
    const cJSON *request = cJSON_GetObjectItemCaseSensitive(data, "request");
    const cJSON *muted = cJSON_GetObjectItemCaseSensitive(data, "muted");
    const app_config_t *cfg = app_config_get();
    if (!cJSON_IsString(from) || !speaker_id_valid(from->valuestring) ||
        !cJSON_IsString(target) || strcmp(target->valuestring, cfg->device_id) != 0 ||
        !cJSON_IsObject(data) || !cJSON_IsString(request) || !speaker_id_valid(request->valuestring) ||
        (muted && !cJSON_IsBool(muted))) {
        return;
    }
    if (muted) media_sys_set_speaker_muted(cJSON_IsTrue(muted));

    Mqtt *mqtt = VoiceSignaling::GetMqttInstance();
    if (!mqtt || !mqtt->IsConnected()) return;
    char topic[128], response[420];
    get_up_topic(topic, sizeof(topic));
    snprintf(response, sizeof(response),
             "{\"type\":\"speaker_state\",\"from\":\"%s\",\"target\":\"%s\",\"timestamp\":%ld,"
             "\"data\":{\"request\":\"%s\",\"muted\":%s}}",
             target->valuestring, from->valuestring, (long)time(NULL), request->valuestring,
             media_sys_speaker_muted() ? "true" : "false");
    mqtt->Publish(topic, response, 1);
}

static void mqtt_message_handler(const std::string& topic, const std::string& payload, const Mqtt::FragmentOffsets& fragments)
{
    // Only handle messages from device topic
    char expected_topic[128];
    get_down_topic(expected_topic, sizeof(expected_topic));
    
    if (topic != expected_topic) {
        return;
    }

#if CONFIG_VOICE_WIFI_TRANSPORT
    (void)fragments;
    cJSON *json = cJSON_Parse(payload.c_str());
    ESP_LOGI(TAG, "MQTT SUB [%s]: %s", topic.c_str(), payload.c_str());
#else
    cJSON *json = parse_complete_mqtt_json(payload);
    std::string ordered;
    if (!json) {
        json = recover_ml307_offer(payload, fragments, app_config_get()->device_id, ordered);
        if (json) ESP_LOGW(TAG, "Recovered reordered ML307 MQTT offer (%u bytes)", (unsigned)payload.size());
    }
    ESP_LOGI(TAG, "MQTT SUB [%s]: %s", topic.c_str(), (json && !ordered.empty() ? ordered : payload).c_str());
#endif
    if (!json) {
        ESP_LOGE(TAG, "Failed to parse JSON");
        return;
    }

    cJSON *type = cJSON_GetObjectItem(json, "type");
    if (!cJSON_IsString(type) || !type->valuestring[0]) {
        cJSON_Delete(json);
        return;
    }

    const char *msg_type = type->valuestring;
    if (strcmp(msg_type, "speaker_control") == 0) {
        handle_speaker_control(json);
        cJSON_Delete(json);
        return;
    }
    CallControlGuard guard;
    ESP_LOGI(TAG, "Received message type: %s", msg_type);

    if (strcmp(msg_type, "ice_response") == 0) {
        cJSON *iceServers = cJSON_GetObjectItem(json, "iceServers");
        if (iceServers && cJSON_IsArray(iceServers)) {
            cJSON *firstServer = cJSON_GetArrayItem(iceServers, 0);
            if (firstServer) {
                cJSON *urls = cJSON_GetObjectItem(firstServer, "urls");
                cJSON *username = cJSON_GetObjectItem(firstServer, "username");
                cJSON *credential = cJSON_GetObjectItem(firstServer, "credential");
                
                const char *ice_url = NULL;
                if (urls && cJSON_IsArray(urls)) {
                    cJSON *firstUrl = cJSON_GetArrayItem(urls, 0);
                    if (firstUrl) {
                        ice_url = firstUrl->valuestring;
                    }
                }
                
                if (ice_url && username && credential) {
                    ESP_LOGI(TAG, "Got ICE: %s user=%s", ice_url, username->valuestring);
                    
                    extern esp_peer_signaling_handle_t g_mqtt_sig_handle;
                    if (g_mqtt_sig_handle) {
                        mqtt_sig_t *sg = (mqtt_sig_t *)g_mqtt_sig_handle;
                        
                        mqtt_sig_apply_ice(sg, ice_url, username->valuestring, credential->valuestring);
                    }
                }
            }
        }
    } else if (strcmp(msg_type, "offer") == 0) {
        cJSON *sdp = cJSON_GetObjectItem(json, "data");
        cJSON *from = cJSON_GetObjectItem(json, "from");
        const auto state = webrtc_get_call_state();
        const bool crossed = state == CALL_STATE_OUTGOING || state == CALL_STATE_OUTGOING_CONNECTING;
        if (cJSON_IsString(sdp) && (crossed || state == CALL_STATE_IDLE || state == CALL_STATE_RECONNECTING)) {
            ESP_LOGI(TAG, "Received offer SDP from %s, waiting for user to answer", from ? from->valuestring : "unknown");
            
            extern esp_peer_signaling_handle_t g_mqtt_sig_handle;
            if (g_mqtt_sig_handle) {
                mqtt_sig_t *sg = (mqtt_sig_t *)g_mqtt_sig_handle;
                if (crossed) set_sdp_direction(sg, SdpDirection::Disabled);
                if (sg->pending_offer_waiting) {
                    cJSON_Delete(json);
                    return;
                }
                if (cJSON_IsString(from)) {
                    snprintf(sg->incoming_offer_from, sizeof(sg->incoming_offer_from), "%s", from->valuestring);
                }
                sg->pending_sdp = strdup(sdp->valuestring);
                if (!sg->pending_sdp) {
                    cJSON_Delete(json);
                    return;
                }
                sg->pending_offer_waiting = true;

                mqtt_sig_emit_event(MQTT_SIG_EVENT_REMOTE_OFFER, sg->incoming_offer_from);
                ESP_LOGI(TAG, "Offer cached, waiting for user to answer/reject");
            }
        }
    } else if (strcmp(msg_type, "answer") == 0) {
        cJSON *sdp = cJSON_GetObjectItem(json, "data");
        const auto state = webrtc_get_call_state();
        if (cJSON_IsString(sdp) && (state == CALL_STATE_OUTGOING || state == CALL_STATE_OUTGOING_CONNECTING)) {
            ESP_LOGI(TAG, "Received answer SDP");
            
            extern esp_peer_signaling_handle_t g_mqtt_sig_handle;
            if (g_mqtt_sig_handle) {
                mqtt_sig_t *sg = (mqtt_sig_t *)g_mqtt_sig_handle;
                mqtt_sig_emit_event(MQTT_SIG_EVENT_REMOTE_ANSWER, sg->incoming_offer_from);
                if (sg->cfg.on_msg) {
                    esp_peer_signaling_msg_t msg = {
                        .type = ESP_PEER_SIGNALING_MSG_SDP,
                        .data = (uint8_t *)strdup(sdp->valuestring),
                        .size = (int)strlen(sdp->valuestring),
                    };
                    sg->cfg.on_msg(&msg, sg->cfg.ctx);
                    free(msg.data);
                }
            }
        }
    } else if (strcmp(msg_type, "candidate") == 0) {
        cJSON *candidate = cJSON_GetObjectItem(json, "candidate");
        if (candidate) {
            ESP_LOGI(TAG, "Received ICE candidate");
            
            extern esp_peer_signaling_handle_t g_mqtt_sig_handle;
            if (g_mqtt_sig_handle) {
                mqtt_sig_t *sg = (mqtt_sig_t *)g_mqtt_sig_handle;
                
                if (sg->pending_offer_waiting && sg->pending_candidate_count < 10) {
                    sg->pending_candidates[sg->pending_candidate_count] = strdup(candidate->valuestring);
                    sg->pending_candidate_count++;
                    ESP_LOGI(TAG, "Cached candidate, count=%d", sg->pending_candidate_count);
                } else if (sg->cfg.on_msg) {
                    esp_peer_signaling_msg_t msg = {
                        .type = ESP_PEER_SIGNALING_MSG_CANDIDATE,
                        .data = (uint8_t *)strdup(candidate->valuestring),
                        .size = (int)strlen(candidate->valuestring),
                    };
                    sg->cfg.on_msg(&msg, sg->cfg.ctx);
                    free(msg.data);
                }
            }
        }
    } else if (strcmp(msg_type, "customized") == 0) {
        cJSON *data = cJSON_GetObjectItem(json, "data");
        if (data && data->valuestring) {
            ESP_LOGI(TAG, "Received customized command: %s", data->valuestring);
            
            // data = "ACCEPT_CALL"时候可以触发offer
            extern esp_peer_signaling_handle_t g_mqtt_sig_handle;
            if (g_mqtt_sig_handle) {
                mqtt_sig_t *sg = (mqtt_sig_t *)g_mqtt_sig_handle;
                
                if (sg->cfg.on_msg) {
                    esp_peer_signaling_msg_t msg = {
                        .type = ESP_PEER_SIGNALING_MSG_CUSTOMIZED,
                        .data = (uint8_t *)strdup(data->valuestring),
                        .size = (int)strlen(data->valuestring),
                    };
                    sg->cfg.on_msg(&msg, sg->cfg.ctx);
                    free(msg.data);
                }
            }
        }
    } else if (strcmp(msg_type, "bye") == 0 || strcmp(msg_type, "reject") == 0) {
        const bool rejected = strcmp(msg_type, "reject") == 0;
        ESP_LOGI(TAG, "Received %s, closing connection", msg_type);
        extern esp_peer_signaling_handle_t g_mqtt_sig_handle;
        if (g_mqtt_sig_handle) {
            mqtt_sig_t *sg = (mqtt_sig_t *)g_mqtt_sig_handle;
            set_sdp_direction(sg, SdpDirection::Disabled);
            // The call-control task owns teardown. Calling the SDK BYE hook
            // here duplicates that operation and can wait on the peer task
            // while holding the call-control lock.
            mqtt_sig_emit_event(rejected ? MQTT_SIG_EVENT_REMOTE_REJECT : MQTT_SIG_EVENT_REMOTE_CLOSE,
                               sg->incoming_offer_from);
        }
    } else if (strcmp(msg_type, "ota") == 0) {
        // OTA 升级消息
        ESP_LOGI(TAG, "Received OTA upgrade command");
        cJSON *ota_url = cJSON_GetObjectItem(json, "url");
        cJSON *ota_version = cJSON_GetObjectItem(json, "version");
        cJSON *md5 = cJSON_GetObjectItem(json, "md5");
        
        if (cJSON_IsString(ota_url) && ota_url->valuestring[0] &&
            cJSON_IsNumber(ota_version) && ota_version->valuedouble == ota_version->valueint &&
            (!md5 || cJSON_IsString(md5))) {
            const char *url = ota_url->valuestring;
            int target_version = ota_version->valueint;
            int current_version = FIRMWARE_VERSION;
            
            ESP_LOGI(TAG, "OTA URL: %s, Target version: %d, Current version: %d", url, target_version, current_version);
            
            if (target_version <= current_version) {
                ESP_LOGW(TAG, "Target version %d <= current version %d, skip upgrade", target_version, current_version);
            } else {
                // 触发 OTA 升级
                ota_start_upgrade(url, md5 ? md5->valuestring : NULL);
            }
        } else {
            ESP_LOGW(TAG, "OTA 参数无效，忽略升级指令");
        }
    } else if (strcmp(msg_type, "version_query") == 0) {
        // 版本查询请求，回复当前版本
        ESP_LOGI(TAG, "Received version query request");
        
        int fw_version = FIRMWARE_VERSION;
        
        app_config_t* cfg = app_config_get();
        
        // 发送版本信息
        char topic[128];
        get_up_topic(topic, sizeof(topic));
        
        char payload[256];
        snprintf(payload, sizeof(payload),
                 "{\"type\":\"version_report\",\"version\":\"%d\",\"from\":\"%s\"}",
                 fw_version, cfg->device_id);
        
        Mqtt* mqtt = VoiceSignaling::GetMqttInstance();
        if (mqtt && mqtt->IsConnected()) {
            mqtt->Publish(topic, payload, 1);
            ESP_LOGI(TAG, "Version reported: %s", payload);
        }
    }

    cJSON_Delete(json);
}


void mqtt_sig_restart(void)
{
    CallControlGuard guard;
    extern esp_peer_signaling_handle_t g_mqtt_sig_handle;
    
    ESP_LOGI(TAG, "Restarting MQTT signaling...");
    
    Mqtt* mqtt = VoiceSignaling::GetMqttInstance();
    if (mqtt == NULL) {
        ESP_LOGE(TAG, "MQTT not available");
        return;
    }
    
    if (!mqtt->IsConnected()) {
        
        ESP_LOGW(TAG, "MQTT not connected, waiting...");
        return;
    }
    
#if !CONFIG_VOICE_WIFI_TRANSPORT
    // 重新请求 ICE 服务器信息
    ESP_LOGI(TAG, "Requesting ICE servers after restart...");
    send_ice_request();
#endif
    
    // The MQTT client and callbacks now survive network recovery.
    
    if (g_mqtt_sig_handle != NULL) {
        mqtt_sig_t *sg = (mqtt_sig_t *)g_mqtt_sig_handle;
#if CONFIG_VOICE_WIFI_TRANSPORT
        // Clear the old server route before accepting signaling for a new call.
        flush_pending_bye(sg, mqtt);
#endif
        char topic[128];
        get_down_topic(topic, sizeof(topic));
        mqtt->Subscribe(topic, 1);

#if CONFIG_VOICE_WIFI_TRANSPORT
        const bool notify_webrtc = !sg->signaling_ready && sg->cfg.on_connected;
#endif
        sg->signaling_ready = true;
#if CONFIG_VOICE_WIFI_TRANSPORT
        // Wi-Fi MQTT can connect after signaling startup. Notify WebRTC once
        // per signaling instance; repeated notifications can restart a peer.
        if (notify_webrtc) {
            ESP_LOGI(TAG, "Notifying WebRTC of first Wi-Fi MQTT connection");
            sg->cfg.on_connected(sg->cfg.ctx);
        }
#endif
        ESP_LOGI(TAG, "MQTT signaling restarted, subscribed to %s", topic);
    }
#if CONFIG_VOICE_WIFI_TRANSPORT
    // Send the request after subscribing so a fast Wi-Fi broker cannot reply
    // before the new session starts receiving messages.
    send_ice_request();
#endif
}

static void mqtt_connection_handler(bool connected)
{
    CallControlGuard guard;
    Mqtt *mqtt = VoiceSignaling::GetMqttInstance();
    // Ignore queued state changes superseded by a later URC.
    if (!mqtt || mqtt->IsConnected() != connected || (connected&&!VoiceSignaling::SignalingAvailable())) return;
    g_mqtt_connected = connected;
    if (!connected) {
        ESP_LOGI(TAG, "MQTT disconnected");
        return;
    }
    ESP_LOGI(TAG, "MQTT connected; restoring signaling on worker");
    mqtt_sig_restart();
    extern esp_peer_signaling_handle_t g_mqtt_sig_handle;
    if (g_mqtt_sig_handle) mqtt_sig_emit_event(MQTT_SIG_EVENT_NETWORK_READY, NULL);
}

static void setup_mqtt_callbacks(void)
{
    if (g_mqtt_initialized) {
        return;
    }
    
    Mqtt* mqtt = VoiceSignaling::GetMqttInstance();
    if (!mqtt) {
        ESP_LOGE(TAG, "MQTT not available");
        return;
    }

    mqtt->OnConnected([](void) {
        dispatch_mqtt_connection(true);
    });

    mqtt->OnDisconnected([](void) {
        dispatch_mqtt_connection(false);
    });

    mqtt->OnMessageWithFragments([](const std::string& topic, const std::string& payload, const Mqtt::FragmentOffsets& fragments) {
        if (!voice_server_management_message(topic, payload) && VoiceSignaling::SignalingAvailable()) {
            dispatch_mqtt_message(topic, payload, fragments);
        }
    });

    
    g_mqtt_initialized = true;
    ESP_LOGI(TAG, "MQTT callbacks configured");
}

esp_peer_signaling_handle_t g_mqtt_sig_handle = NULL;

void mqtt_sig_set_webrtc_handle(void *handle)
{
    g_webrtc_handle = handle;
    ESP_LOGI(TAG, "WebRTC handle set: %p", handle);
}

static int mqtt_signal_start(esp_peer_signaling_cfg_t *cfg, esp_peer_signaling_handle_t *h)
{
    if (cfg == NULL || h == NULL) {
        return -1;
    }
    if (!init_mqtt_message_queue()) {
        ESP_LOGE(TAG, "无法创建 MQTT 消息处理任务");
        return -1;
    }

    mqtt_sig_t *sg = (mqtt_sig_t *)calloc(1, sizeof(mqtt_sig_t));
    if (sg == NULL) {
        return -1;
    }

    sg->cfg = *cfg;
    sg->device_id = strdup(app_config_get()->device_id);
    sg->signaling_ready = false;
    sg->is_initiator = true;
    sg->ice_reload_started = false;
    sg->pending_sdp = NULL;
    sg->pending_offer_waiting = false;
    sg->pending_candidate_count = 0;

    ESP_LOGI(TAG, "Starting MQTT signaling for device %s", sg->device_id);

    // Setup MQTT callbacks
    setup_mqtt_callbacks();
    
    // Check if MQTT already connected
    Mqtt* mqtt = VoiceSignaling::GetMqttInstance();
    if (mqtt && mqtt->IsConnected() && VoiceSignaling::SignalingAvailable()) {
        ESP_LOGI(TAG, "MQTT already connected");
        sg->signaling_ready = true;
        
        // Subscribe to topic
        char topic[128];
        get_down_topic(topic, sizeof(topic));
        mqtt->Subscribe(topic, 1);
        
        // Send initial ICE request
        send_ice_request();
        
        if (sg->cfg.on_connected) {
            sg->cfg.on_connected(sg->cfg.ctx);
        }
        mqtt_sig_emit_event(MQTT_SIG_EVENT_NETWORK_READY, NULL);
    }

    g_mqtt_sig_handle = sg;
    *h = sg;
    return 0;
}

static int mqtt_signal_send_msg(esp_peer_signaling_handle_t h, esp_peer_signaling_msg_t *msg)
{
    mqtt_sig_t *sg = (mqtt_sig_t *)h;
    if (sg == NULL || msg == NULL) {
        return -1;
    }

    const auto direction = __atomic_load_n(&sg->sdp_direction, __ATOMIC_ACQUIRE);
    if (msg->type == ESP_PEER_SIGNALING_MSG_SDP || msg->type == ESP_PEER_SIGNALING_MSG_CANDIDATE) {
        if (direction == SdpDirection::Disabled) return 0;
    }
    if (msg->type == ESP_PEER_SIGNALING_MSG_SDP) {
        if (direction == SdpDirection::Offer) {
            ESP_LOGI(TAG, "Sending offer SDP");
            return mqtt_send_up(sg, "offer", (char *)msg->data);
        } else {
            ESP_LOGI(TAG, "Sending answer SDP");
            return mqtt_send_up(sg, "answer", (char *)msg->data);
        }
    } else if (msg->type == ESP_PEER_SIGNALING_MSG_CANDIDATE) {
        ESP_LOGI(TAG, "Sending ICE candidate");
        return mqtt_send_up(sg, "candidate", (char *)msg->data);
    } else if (msg->type == ESP_PEER_SIGNALING_MSG_BYE) {
        return mqtt_send_up(sg, "bye", NULL);
    }

    return 0;
}

static int mqtt_signal_stop(esp_peer_signaling_handle_t h)
{
    mqtt_sig_t *sg = (mqtt_sig_t *)h;
    if (sg == NULL) {
        return -1;
    }

    sg->ice_reload_stop = true;
    
    if (g_mqtt_sig_handle == sg) {
        g_mqtt_sig_handle = NULL;
    }

    if (sg->device_id) free(sg->device_id);
    if (sg->peer_id) free(sg->peer_id);
    if (sg->ice_url) free(sg->ice_url);
    if (sg->ice_user) free(sg->ice_user);
    if (sg->ice_psw) free(sg->ice_psw);
    if (sg->pending_sdp) free(sg->pending_sdp);
    for (int i = 0; i < sg->pending_candidate_count; i++) {
        free(sg->pending_candidates[i]);
    }

    free(sg);
    return 0;
}

const esp_peer_signaling_impl_t *esp_signaling_get_mqtt_impl(void)
{
    static const esp_peer_signaling_impl_t impl = {
        .start = mqtt_signal_start,
        .send_msg = mqtt_signal_send_msg,
        .stop = mqtt_signal_stop,
    };
    return &impl;
}

//mqtt_signaling.cpp
