#include <atomic>
#include <cassert>
#include <cstdio>
#include <ctime>
#include <deque>
#include <functional>
#include <list>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#define ESP_LOGI(...) ((void)0)
#define ESP_LOGE(...) ((void)0)
#define ESP_LOGW(...) ((void)0)
#define BIT0 1
#define BIT1 2
#define BIT2 4
#define pdTRUE true
#define pdFALSE false
#define pdPASS 1
#define pdMS_TO_TICKS(x) (x)
using EventBits_t = unsigned;
using EventGroupHandle_t = unsigned*;
static unsigned deleted_events;
EventGroupHandle_t xEventGroupCreate() { return new unsigned(0); }
void vEventGroupDelete(EventGroupHandle_t group) { ++deleted_events; delete group; }
void xEventGroupSetBits(EventGroupHandle_t group, unsigned bits) { *group |= bits; }
void xEventGroupClearBits(EventGroupHandle_t group, unsigned bits) { *group &= ~bits; }
unsigned xEventGroupWaitBits(EventGroupHandle_t group, unsigned mask, bool clear, bool, unsigned) {
    unsigned bits = *group;
    if (clear) *group &= ~mask;
    return bits & mask;
}
struct AtArgumentValue {
    enum class Type { String, Int, Double };
    int int_value = 0;
    std::string string_value;
    Type type = string_value.empty() ? Type::Int : Type::String;
};
using UrcCallback = std::function<void(const std::string&, const std::vector<AtArgumentValue>&)>;
struct AtUart {
    std::list<UrcCallback> callbacks;
    bool receiving = false, query_fails = false, query_missing = false;
    int state = 3;
    unsigned commands = 0;
    std::string last_publish;
    std::list<UrcCallback>::iterator RegisterUrcCallback(UrcCallback callback) {
        return callbacks.insert(callbacks.end(), std::move(callback));
    }
    void UnregisterUrcCallback(std::list<UrcCallback>::iterator it) { callbacks.erase(it); }
    void emit(const std::string& name, const std::vector<AtArgumentValue>& values) {
        receiving = true;
        for (auto& callback : callbacks) callback(name, values);
        receiving = false;
    }
    bool SendCommand(const std::string& command, unsigned = 1000) {
        if (receiving) throw std::logic_error("AT command on locked UART receiver");
        ++commands;
        if (command.starts_with("AT+MQTTSTATE=")) {
            if (query_fails) return false;
            if (!query_missing) emit("MQTTSTATE", {{state, {}}});
        } else if (command.starts_with("AT+MQTTCONN=")) {
            state = 2; emit("MQTTURC", {{0,"conn"},{0,{}},{0,{}}});
        } else if (command.starts_with("AT+MQTTDISC=")) {
            state = 3; emit("MQTTURC", {{0,"conn"},{0,{}},{2,{}}});
        }
        return true;
    }
    bool SendCommandWithData(const std::string& command, unsigned timeout, bool,
                             const char* data, size_t size) {
        if (command.starts_with("AT+MQTTPUB")) last_publish.assign(data, size);
        return SendCommand(command, timeout);
    }
    std::string DecodeHex(const std::string& data) {
        std::string decoded;
        for (size_t i = 0; i < data.size(); i += 2) {
            decoded += static_cast<char>(std::stoi(data.substr(i, 2), nullptr, 16));
        }
        return decoded;
    }
};
#include "mqtt_interface_under_test.inc"
#include "mqtt_client_header_under_test.inc"
#include "mqtt_client_under_test.inc"
#include "mqtt_offer_recovery.h"
#include "webrtc_mqtt.h"

static call_state_t test_call_state = CALL_STATE_CONNECTED;
extern "C" call_state_t webrtc_get_call_state(void) { return test_call_state; }

struct app_config_t {
    std::string mqtt_host = "broker.invalid", mqtt_user = "test-client", mqtt_password = "test-user";
    const char *device_id = "test-device";
    int mqtt_port = 1883;
};
app_config_t* app_config_get() { static app_config_t config; return &config; }
struct TestModem {
    std::shared_ptr<AtUart> uart = std::make_shared<AtUart>();
    unsigned clients_created = 0;
    std::unique_ptr<Mqtt> CreateMqtt(int id) {
        ++clients_created; return std::make_unique<Ml307Mqtt>(uart, id);
    }
};
namespace Network4g {
    static std::unique_ptr<TestModem> modem = std::make_unique<TestModem>();
    static std::unique_ptr<Mqtt> mqtt;
    static std::atomic<Mqtt*> published_mqtt{nullptr};
    static std::atomic<bool> bearer_ready{true};
    static std::mutex mqtt_init_mutex;
    bool SignalingAvailable(){return true;}
    #include "mqtt_network_init_under_test.inc"
    #include "mqtt_network_get_under_test.inc"
}

struct MqttMessage {
    std::string topic, payload;
    Mqtt::FragmentOffsets fragments;
    enum class Kind { Message, Connected, Disconnected } kind = Kind::Message;
};
static std::deque<MqttMessage*> queued;
static void* mqtt_messages = &queued;
int xQueueSend(void*, MqttMessage** message, int) {
    if (queued.size() >= 16) return 0;
    queued.push_back(*message); return pdPASS;
}
static bool g_mqtt_initialized = false, g_mqtt_connected = false;
static unsigned restarts, network_ready_events;
struct CallControlGuard {};
using esp_peer_signaling_handle_t = void*;
esp_peer_signaling_handle_t g_mqtt_sig_handle = &queued;
enum {
    ESP_PEER_SIGNALING_MSG_SDP,
    ESP_PEER_SIGNALING_MSG_CANDIDATE,
    ESP_PEER_SIGNALING_MSG_CUSTOMIZED
};
struct esp_peer_signaling_msg_t {
    int type;
    uint8_t *data;
    int size;
};
enum {
    MQTT_SIG_EVENT_NETWORK_READY = 1,
    MQTT_SIG_EVENT_REMOTE_OFFER,
    MQTT_SIG_EVENT_REMOTE_ANSWER,
    MQTT_SIG_EVENT_REMOTE_REJECT,
    MQTT_SIG_EVENT_REMOTE_CLOSE
};
static std::vector<int> signaling_events;
void mqtt_sig_emit_event(int event, void*) {
    signaling_events.push_back(event);
    if (event == MQTT_SIG_EVENT_NETWORK_READY) ++network_ready_events;
}
void mqtt_sig_restart() {
    assert(!Network4g::modem->uart->receiving);
    ++restarts;
    assert(Network4g::GetMqttInstance()->Subscribe("down", 1));
}
void dispatch_mqtt_message(const std::string&, const std::string&, const Mqtt::FragmentOffsets&) {}
bool voice_server_management_message(const std::string&,const std::string&){return false;}
#include "mqtt_connection_dispatch_under_test.inc"
namespace VoiceSignaling = Network4g;
#include "mqtt_connection_handler_under_test.inc"
#include "mqtt_setup_callbacks_under_test.inc"

struct mqtt_sig_t {
    const char *device_id = "test-device";
    time_t pending_bye_at = 0;
    char incoming_offer_from[32] = "caller";
    char *pending_sdp = nullptr;
    bool pending_offer_waiting = false;
    char *pending_candidates[10]{};
    int pending_candidate_count = 0;
    struct {
        int (*on_msg)(esp_peer_signaling_msg_t *, void *) = nullptr;
        void *ctx = nullptr;
    } cfg;
};
enum class SdpDirection { Disabled, Offer, Answer };
static void set_sdp_direction(mqtt_sig_t *, SdpDirection) {}
static void mqtt_sig_apply_ice(mqtt_sig_t *, const char *, const char *, const char *) {}
void get_up_topic(char *topic, size_t size) { snprintf(topic, size, "up"); }
void get_down_topic(char *topic, size_t size) { snprintf(topic, size, "test/voice/test-device/down"); }
void mqtt_sig_cancel_negotiation() {}
#define CONFIG_VOICE_WIFI_TRANSPORT 1
#include "mqtt_publish_bye_under_test.inc"
#include "mqtt_flush_bye_under_test.inc"
#include "mqtt_close_call_under_test.inc"
#define FIRMWARE_VERSION 1
static void media_sys_set_speaker_muted(bool) {}
static bool media_sys_speaker_muted() { return false; }
static void ota_start_upgrade(const char *, const char *) {}
#include "mqtt_handle_speaker_under_test.inc"
#include "mqtt_message_handler_under_test.inc"

static void drain() {
    while (!queued.empty()) {
        std::unique_ptr<MqttMessage> message(queued.front()); queued.pop_front();
        mqtt_connection_handler(message->kind == MqttMessage::Kind::Connected);
    }
}

static void verify_mqtt_offers(Mqtt *client, AtUart &uart) {
    const std::string device = "123456789012";
    const std::string topic = "test/voice/" + device + "/down";
    const std::string head = R"({"data":")";
    const std::string middle = R"(","from":"test-app","sdp":")";
    const std::string tail = R"(","target":"123456789012","timestamp":1796753682,"type":"offer","valid":true})";
    const size_t padding = (2987 - head.size() - middle.size() - tail.size()) / 2;
    const std::string line = R"(v=0\r\nm=audio 9 UDP/TLS/RTP/SAVPF 111\r\na=x-test:\"fixture\":)";
    const std::string sdp = line + std::string(padding - line.size(), 'x');
    std::string offer = head + sdp + middle + sdp + tail;
    if (offer.size() < 2987) offer.insert(offer.size() - 1, " ");
    const auto prefix_size = size_t{470};
    assert(offer.size() == 2987);

    struct Publication {
        std::string topic, body;
        Mqtt::FragmentOffsets fragments;
    };
    std::vector<Publication> delivered;
    client->OnMessageWithFragments([&](const std::string& t, const std::string& body, const Mqtt::FragmentOffsets& parts) {
        delivered.push_back({t, body, parts});
    });
    const auto fragment = [&](std::string_view data, int total, int mid = 1, const std::string *other_topic = nullptr,
                              int length_adjustment = 0) {
        std::string hex;
        for (unsigned char byte : data) {
            hex += "0123456789ABCDEF"[byte >> 4];
            hex += "0123456789ABCDEF"[byte & 15];
        }
        uart.emit("MQTTURC", {{0,"publish"},{0,{}},{mid,{}},{0,other_topic ? *other_topic : topic},
            {total,{}},{static_cast<int>(data.size()) + length_adjustment,{}},{0,hex}});
    };
    const auto transmit = [&](const std::string &body, size_t delayed = std::string::npos) {
        std::string_view late;
        for (size_t offset = 0; offset < body.size();) {
            const auto chunk = std::string_view(body).substr(offset, offset ? 512 : prefix_size);
            if (offset == delayed) late = chunk;
            else fragment(chunk, static_cast<int>(body.size()));
            offset += chunk.size();
        }
        if (!late.empty()) fragment(late, static_cast<int>(body.size()));
    };
    transmit(offer);
    assert(delivered.size() == 1 && delivered.back().topic == topic && delivered.back().body == offer);
    const auto normal = delivered.back();
    assert(normal.fragments == (Mqtt::FragmentOffsets{0, 470, 982, 1494, 2006, 2518}));
    cJSON *json = parse_complete_mqtt_json(normal.body);
    assert(cJSON_IsObject(json));
    cJSON_Delete(json);
    std::string ordered;
    assert(!recover_ml307_offer(offer, normal.fragments, device.c_str(), ordered));

    transmit(offer, 0);
    assert(delivered.size() == 2);
    const auto rotated = delivered.back().body;
    const auto rotated_parts = delivered.back().fragments;
    assert(rotated == offer.substr(prefix_size) + offer.substr(0, prefix_size));
    assert(rotated_parts == (Mqtt::FragmentOffsets{0, 512, 1024, 1536, 2048, 2517}));
    assert(!cJSON_Parse(rotated.c_str())); // The parser used by the failing firmware.
    json = recover_ml307_offer(rotated, rotated_parts, device.c_str(), ordered);
    assert(json && ordered == offer);
    assert(strcmp(cJSON_GetObjectItemCaseSensitive(json, "from")->valuestring, "test-app") == 0);
    cJSON_Delete(json);

    auto damaged = rotated;
    damaged[0] = 'z';
    assert(!recover_ml307_offer(damaged, rotated_parts, device.c_str(), ordered)); // SDP copies disagree.
    assert(!recover_ml307_offer(rotated.substr(0, rotated.size() - 40), rotated_parts, device.c_str(), ordered));
    assert(!recover_ml307_offer(rotated, rotated_parts, "other-device", ordered));
    assert(!recover_ml307_offer(rotated, {}, device.c_str(), ordered));
    assert(!parse_complete_mqtt_json(offer + R"({"type":"bye"})"));
    assert(!parse_complete_mqtt_json(offer + std::string("\0junk", 5)));

    // The delayed fragment can be inside either copy or span the JSON fields
    // between the two copies, leaving an apparently valid but incomplete object.
    for (const auto offset : {prefix_size, prefix_size + 512, prefix_size + 3 * 512}) {
        transmit(offer, offset);
        const auto shifted = delivered.back().body;
        const auto parts = delivered.back().fragments;
        const auto incomplete = offer.substr(0, offset) + offer.substr(offset + 512);
        assert(shifted == incomplete + offer.substr(offset, 512));
        assert(!parse_complete_mqtt_json(shifted));
        json = cJSON_Parse(shifted.c_str());
        assert(json && !is_ml307_recovered_offer(json, device.c_str()));
        if (offset == prefix_size + 512) {
            assert(!cJSON_GetObjectItem(json, "sdp"));
            auto wrong_parts = parts;
            ++wrong_parts[2];
            assert(!recover_ml307_offer(shifted, wrong_parts, device.c_str(), ordered));
        }
        cJSON_Delete(json);
        json = recover_ml307_offer(shifted, parts, device.c_str(), ordered);
        assert(json && ordered == offer);
        cJSON_Delete(json);

        auto corrupt_tail = shifted;
        corrupt_tail.back() = 'z';
        assert(!recover_ml307_offer(corrupt_tail, parts, device.c_str(), ordered));
        assert(!recover_ml307_offer(incomplete, parts, device.c_str(), ordered));
        auto extra_parts = normal.fragments;
        extra_parts.push_back(offer.size());
        assert(!recover_ml307_offer(offer + offer.substr(offset, 512), extra_parts, device.c_str(), ordered));
        assert(!recover_ml307_offer(shifted, parts, "other-device", ordered));
    }

    // Never complete a message with fragments from another publication or a damaged line.
    const auto other_topic = topic + "-other";
    fragment("first", 10, 2);
    fragment("other", 10, 3);
    fragment("topic", 10, 3, &other_topic);
    fragment("length", 11, 3, &other_topic);
    fragment("wrong", 11, 3, &other_topic, 1);
    fragment("extra", 11, 3, &other_topic);
    fragment("overflow", 11, 3, &other_topic);
    assert(delivered.size() == 5);
    fragment("first", 10);
    uart.emit("FIFO_OVERFLOW", {});
    fragment("other", 10);
    assert(delivered.size() == 5);
    // A complete short message and the next full publish still arrive intact.
    fragment("bye", 3);
    transmit(offer);
    assert(delivered.size() == 7 && delivered[5].body == "bye" && delivered[5].fragments.empty() && delivered.back().body == offer);
    client->OnMessage({});
    puts("PASS: ML307 offer fragments recovered at recorded boundaries, including across SDP fields; invalid messages rejected");
}

int main() {
    Network4g::connect_mqtt({},false);
    auto* client = Network4g::GetMqttInstance();
    auto uart = Network4g::modem->uart;
    assert(client && client->IsConnected());
    unsigned before = uart->commands;
    for (unsigned i=0; i<10000; ++i) assert(client->IsConnected());
    assert(before == uart->commands);
    setup_mqtt_callbacks();
    // Malformed/foreign URCs cannot read a missing state or change readiness.
    uart->emit("MQTTURC", {{0,"conn"},{0,{}}});
    uart->emit("MQTTURC", {{0,"conn"},{1,{}},{6,{}}});
    assert(client->IsConnected());
    // Reboot invalidates local state without issuing AT from the receiver.
    uart->emit("MATREADY", {}); assert(!client->IsConnected());
    assert(!client->Publish("telemetry", "latest", 0));
    assert(before == uart->commands); drain(); assert(!g_mqtt_connected);
    // The query command still runs during explicit Connect, and state 1 must
    // mean reconnecting rather than connected. Missing replies cannot reuse
    // a previously signaled event bit.
    uart->query_fails = true;
    assert(!client->Connect("host",1883,"id","user",""));
    uart->query_fails = false; uart->query_missing = true;
    assert(!client->Connect("host",1883,"id","user",""));
    uart->query_missing = false; uart->state = 1;
    assert(client->Connect("host",1883,"id","user",""));
    assert(!queued.empty()); drain(); assert(g_mqtt_connected && restarts == 1);
    // Readers hold the original address while two callers repeatedly request
    // recovery. Real production init is serialized and creates exactly once.
    std::atomic<bool> stop{false};
    std::thread reader([&] {
        while (!stop.load()) {
            assert(Network4g::GetMqttInstance() == client);
            (void)client->IsConnected();
        }
    });
    auto recover = [] { for (unsigned i=0; i<100; ++i) Network4g::connect_mqtt({},true); };
    std::thread first(recover), second(recover);
    first.join(); second.join(); stop = true; reader.join();
    drain();
    assert(Network4g::modem->clients_created == 1 && deleted_events == 0);
    assert(client == Network4g::GetMqttInstance() && client->IsConnected());
    assert(network_ready_events > 0);
    // The retained message callback still receives a subsequent incoming call.
    std::string payload;
    client->OnMessage([&](const std::string&, const std::string& body) { payload = body; });
    uart->emit("MQTTURC", {{0,"publish"},{0,{}},{0,{}},{0,"down"},{5,{}},{5,{}},{0,"6F66666572"}});
    assert(payload == "offer");
    puts("PASS: MQTT lifetime across 200 recoveries, concurrent readers, URC-only state, deferred callbacks and next offer");
    verify_mqtt_offers(client, *uart);

    mqtt_sig_t wifi_signaling;
    g_mqtt_sig_handle = &wifi_signaling;
    client->Disconnect();
    mqtt_sig_close_call();
    const auto hangup_at = wifi_signaling.pending_bye_at;
    assert(hangup_at && !wifi_signaling.incoming_offer_from[0]);
    flush_pending_bye(&wifi_signaling, client);
    assert(wifi_signaling.pending_bye_at == hangup_at && uart->last_publish.empty());
    assert(client->Connect("host",1883,"id","user",""));
    flush_pending_bye(&wifi_signaling, client);
    assert(wifi_signaling.pending_bye_at == 0);
    assert(uart->last_publish == "{\"type\":\"bye\",\"from\":\"test-device\",\"timestamp\":" + std::to_string(hangup_at) + "}");
    const auto commands_after_replay = uart->commands;
    flush_pending_bye(&wifi_signaling, client);
    assert(commands_after_replay == uart->commands);
    puts("PASS: Wi-Fi offline hangup survives reconnect and replays once with its original timestamp");

    client->Disconnect();
    assert(client->Connect("host",1883,"id","user",""));
    drain();
    signaling_events.clear();
    mqtt_message_handler("test/voice/test-device/down", R"({"type":"bye","from":"caller"})", {});
    assert(signaling_events == std::vector<int>{MQTT_SIG_EVENT_REMOTE_CLOSE});
    puts("PASS: an inbound bye received after the post-disconnect reconnect reaches call control");
}
