#include <algorithm>
#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

#define CONFIG_VOICE_WIFI_TRANSPORT 1
#define ESP_LOGI(...) ((void)0)
#define ESP_LOGW(...) ((void)0)
#define ESP_LOGE(...) ((void)0)

// Compile the actual startup and transport-event handlers with a Wi-Fi MQTT
// stub. Both orders can happen on a real boot, so the test does not use sleeps.
enum Event { ReplayHangup, Subscribed, RequestIce, WebRtcConnected, NetworkReady };
static std::vector<Event> events;

struct Mqtt {
    bool connected{};
    bool IsConnected() const { return connected; }
    bool Subscribe(const char *, int) { events.push_back(Subscribed); return true; }
};
static Mqtt transport;
static bool available;
namespace VoiceSignaling {
Mqtt *GetMqttInstance() { return &transport; }
bool SignalingAvailable() { return available; }
}

struct esp_peer_signaling_cfg_t {
    int (*on_connected)(void *);
    void *ctx;
};
using esp_peer_signaling_handle_t = void *;
static esp_peer_signaling_handle_t g_mqtt_sig_handle;
struct mqtt_sig_t {
    esp_peer_signaling_cfg_t cfg;
    char *device_id;
    bool signaling_ready, is_initiator, ice_reload_started;
    char *pending_sdp;
    bool pending_offer_waiting;
    int pending_candidate_count;
};
struct CallControlGuard {};
static bool g_mqtt_connected;
static bool init_mqtt_message_queue() { return true; }
static void setup_mqtt_callbacks() {}
static void flush_pending_bye(mqtt_sig_t *, Mqtt *) { events.push_back(ReplayHangup); }
static void get_down_topic(char *out, size_t size) { std::snprintf(out,size,"test/down"); }
static void send_ice_request() { events.push_back(RequestIce); }
constexpr int MQTT_SIG_EVENT_NETWORK_READY = 1;
static void mqtt_sig_emit_event(int event, const char *) {
    assert(event == MQTT_SIG_EVENT_NETWORK_READY);
    events.push_back(NetworkReady);
}
static struct { const char *device_id; } config{"test-board"};
static auto *app_config_get() { return &config; }

#include "wifi_mqtt_signaling_under_test.inc"

static int web_rtc_connected(void *ctx)
{
    auto &ready = *static_cast<bool *>(ctx);
    assert(!ready && "Duplicate readiness notification could restart an active peer");
    ready = true;
    events.push_back(WebRtcConnected);
    return 0;
}

static void check_boot(bool mqtt_ready_at_start)
{
    bool webrtc_ready = false;
    esp_peer_signaling_cfg_t cfg{web_rtc_connected, &webrtc_ready};
    esp_peer_signaling_handle_t handle = nullptr;
    events.clear();
    transport.connected = available = mqtt_ready_at_start;
    assert(mqtt_signal_start(&cfg, &handle) == 0);
    assert(webrtc_ready == mqtt_ready_at_start);
    if (!mqtt_ready_at_start) {
        // An early stale readiness event must not start the peer while offline.
        mqtt_connection_handler(true);
        assert(events.empty());
        transport.connected = available = true;
        mqtt_connection_handler(true);
        assert(webrtc_ready && "First outgoing call cannot send an offer after a late Wi-Fi MQTT connection");
        assert((events == std::vector<Event>{ReplayHangup, Subscribed, WebRtcConnected, RequestIce, NetworkReady}));
    } else {
        assert((events == std::vector<Event>{Subscribed, RequestIce, WebRtcConnected, NetworkReady}));
    }
    // Duplicate ready events and reconnects still restore subscriptions/ICE,
    // but must not call the peer's new-connection path again.
    mqtt_connection_handler(true);
    transport.connected = available = false;
    mqtt_connection_handler(false);
    transport.connected = available = true;
    mqtt_connection_handler(true);
    assert(std::count(events.begin(),events.end(),WebRtcConnected) == 1);
    assert(std::count(events.begin(),events.end(),Subscribed) == 3);
    std::free(static_cast<mqtt_sig_t *>(handle)->device_id);
    std::free(handle);
    g_mqtt_sig_handle = nullptr;
}

int main()
{
    check_boot(false);
    check_boot(true);
    std::puts("PASS: Wi-Fi MQTT readiness reaches WebRTC in either boot order, once per signaling instance");
}
