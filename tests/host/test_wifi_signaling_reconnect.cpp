#include "server_switch_policy.h"
#include <atomic>
#include <cassert>
#include <cstdio>
#include <cstdint>
#include <cstring>
#include <string>
#include <utility>
#include <vector>

#define ESP_LOGI(...) ((void)0)
#define ESP_LOGW(...) ((void)0)
#define pdMS_TO_TICKS(ms) (ms)
static const char *tag = "test";

static uint64_t now_ms, finish_at, mqtt_failures;
static bool wifi_ready, managed, ota_busy;
static int call_state;
static unsigned link_epoch, signaling_restarts, peer_generations, remote_close_events;
static std::atomic<bool> managed_ready{false};
static std::vector<uint64_t> connect_times;
static std::vector<std::string> connect_hosts;
static constexpr int ESP_OK = 0;

struct Stop {};
void vTaskDelay(uint64_t ms) {
    now_ms += ms;
    if (now_ms > finish_at) throw Stop{};
}
int64_t esp_timer_get_time() { return now_ms * 1000; }
unsigned esp_random() { return 0; }

enum { CALL_STATE_IDLE = 0, CALL_STATE_CONNECTED = 5 };
int webrtc_get_call_state() { return call_state; }
bool ota_is_in_progress() { return ota_busy; }
bool voice_wifi_ready() { return wifi_ready; }
unsigned voice_wifi_link_epoch() { return link_epoch; }

struct esp_sntp_config_t {};
static esp_sntp_config_t sntp_config;
#define ESP_NETIF_SNTP_DEFAULT_CONFIG(name) sntp_config
int esp_netif_sntp_init(esp_sntp_config_t *) { return 0; }

struct app_config_t {
    const char *mqtt_host = "active.example.test";
    int mqtt_port = 1883;
    const char *mqtt_user = "managed-user";
    const char *mqtt_password = "legacy-user";
    const char *device_id = "test-device";
    const char *base_topic = "voice/test";
};
static app_config_t config;
const app_config_t *app_config_get() { return &config; }

struct Mqtt {
    bool connected = false;
    bool IsConnected() const { return connected; }
    bool Connect(std::string host, int, std::string, std::string, std::string) {
        connect_times.push_back(now_ms);
        connect_hosts.push_back(std::move(host));
        if (connect_times.size() <= mqtt_failures) {
            connected = false;
            return false;
        }
        connected = true;
        ++peer_generations;
        if (!managed) {
            ++signaling_restarts;
            assert(peer_generations == 1);
        }
        return true;
    }
    bool Subscribe(const std::string &, int) { return connected; }
    void Disconnect() { connected = false; }
};
static Mqtt mqtt;

bool voice_server_managed() { return managed; }
struct VoiceServerRecord { char active[64]; char previous[64]; };
VoiceServerRecord voice_server_records() {
    VoiceServerRecord records{};
    std::strcpy(records.active, "active.example.test");
    return records;
}
std::string voice_server_take_candidate() { return {}; }
bool voice_server_save(const std::string &) { return true; }
bool voice_server_verify(const Mqtt &, const std::string &) { return true; }
void voice_server_status(const char *) {}
void voice_server_publish_result(Mqtt &) {}
void voice_server_ble_tick(bool) {}
void voice_server_ble_finish() {}
void mqtt_sig_transport_ready() {
    ++signaling_restarts;
    assert(peer_generations == 1 && "MQTT recovery must preserve the active peer");
}

#include "wifi_signaling_reconnect_under_test.inc"

static void reset(bool managed_transport, uint64_t end_ms) {
    now_ms = 0;
    finish_at = end_ms;
    mqtt_failures = 0;
    wifi_ready = true;
    managed = managed_transport;
    ota_busy = false;
    call_state = CALL_STATE_CONNECTED;
    link_epoch = 1;
    signaling_restarts = 0;
    peer_generations = 0;
    remote_close_events = 0;
    managed_ready.store(false);
    connect_times.clear();
    connect_hosts.clear();
    mqtt.connected = false;
}

static void run() {
    try {
        worker(nullptr);
    } catch (const Stop &) {
    }
}

static void receive_remote_bye() {
    assert(mqtt.IsConnected());
    assert(signaling_restarts > 0);
    ++remote_close_events;
}

int main() {
    // A legacy broker disconnect during an established call reconnects promptly,
    // restores signaling, and leaves the one active peer in place.
    reset(false, 4500);
    run();
    assert(connect_times == std::vector<uint64_t>{1000});
    assert(connect_hosts == std::vector<std::string>{"active.example.test"});
    assert(mqtt.IsConnected() && signaling_restarts == 1 && peer_generations == 1);
    receive_remote_bye();
    assert(remote_close_events == 1);

    // Managed mode reconnects to the current broker, never a candidate/previous
    // server, and restores both management and call subscriptions.
    reset(true, 4500);
    run();
    assert(connect_times == std::vector<uint64_t>{1000});
    assert(connect_hosts == std::vector<std::string>{"active.example.test"});
    assert(mqtt.IsConnected() && managed_ready.load());
    assert(signaling_restarts == 1 && peer_generations == 1);

    // Failed recovery is bounded and retries while the call stays connected.
    reset(false, 8000);
    mqtt_failures = 1;
    run();
    assert(connect_times == (std::vector<uint64_t>{1000, 6000}));
    assert(mqtt.IsConnected() && signaling_restarts == 1 && peer_generations == 1);

    // OTA remains exclusive and cannot race call recovery.
    reset(false, 3000);
    ota_busy = true;
    run();
    assert(connect_times.empty());

    puts("PASS: Wi-Fi MQTT recovers during an active call without rebuilding WebRTC");
}
