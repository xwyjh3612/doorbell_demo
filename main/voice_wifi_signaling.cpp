#include "voice_wifi.h"
#include "voice_signaling_transport.h"
#include "app_config.h"
#include "mqtt_signaling.h"
#include "otaupgrade.h"
#include "server_provisioning.h"
#include "server_switch_policy.h"
#include "webrtc_mqtt.h"
#include "esp_crt_bundle.h"
#include "esp_log.h"
#include "esp_netif_sntp.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/task.h"
#include "mqtt_client.h"
#include <atomic>
#include <mutex>

namespace {
constexpr char tag[] = "WIFI_MQTT";
constexpr EventBits_t online = BIT0, failed = BIT1;

class WifiMqtt final : public Mqtt {
    std::mutex handle_guard;
    std::atomic<bool> connected{false};
    std::atomic<int> last_error{0};
    EventGroupHandle_t events = nullptr;
    esp_mqtt_client_handle_t client = nullptr;
    std::string topic, payload;

    void clear_locked() {
        if (connected.exchange(false) && on_disconnected_callback_) on_disconnected_callback_();
        if (client) { esp_mqtt_client_destroy(client); client = nullptr; }
        topic.clear(); payload.clear();
        xEventGroupClearBits(events,online|failed);
    }

    static void handler(void *arg, esp_event_base_t, int32_t id, void *data) {
        auto &self = *static_cast<WifiMqtt*>(arg);
        const auto &e = *static_cast<esp_mqtt_event_t*>(data);
        switch (id) {
        case MQTT_EVENT_CONNECTED:
            self.connected.store(true);
            xEventGroupSetBits(self.events,online);
            if (self.on_connected_callback_) self.on_connected_callback_();
            break;
        case MQTT_EVENT_ERROR:
            self.last_error.store(e.error_handle ? e.error_handle->esp_tls_last_esp_err : ESP_FAIL);
            xEventGroupSetBits(self.events,failed);
            break;
        case MQTT_EVENT_DISCONNECTED:
            self.topic.clear(); self.payload.clear();
            if (self.connected.exchange(false) && self.on_disconnected_callback_) self.on_disconnected_callback_();
            xEventGroupSetBits(self.events,failed);
            break;
        case MQTT_EVENT_DATA:
            if (e.current_data_offset==0) {
                self.topic.clear(); self.payload.clear();
                if (e.topic && e.topic_len>0 && e.topic_len<=256 && e.total_data_len>=0 && e.total_data_len<=16384)
                    self.topic.assign(e.topic,e.topic_len);
            }
            if (self.topic.empty() || e.current_data_offset!=static_cast<int>(self.payload.size()) ||
                e.data_len<0 || e.data_len>e.total_data_len-e.current_data_offset) {
                self.topic.clear(); self.payload.clear(); break;
            }
            if (e.data_len) self.payload.append(e.data,e.data_len);
            if (static_cast<int>(self.payload.size())==e.total_data_len) {
                if (self.on_message_callback_) self.on_message_callback_(self.topic,self.payload);
                self.topic.clear(); self.payload.clear();
            }
            break;
        }
    }

public:
    bool prepare() { if (!events) events=xEventGroupCreate(); return events!=nullptr; }
    bool Connect(std::string broker,int port,std::string id,std::string user,std::string password) override {
        std::unique_lock<std::mutex> lock(handle_guard);
        clear_locked();
        if (!voice_wifi_ready()) return false;
        esp_mqtt_client_config_t c{};
        c.broker.address.hostname=broker.c_str(); c.broker.address.port=port;
        c.broker.address.transport=port==8883?MQTT_TRANSPORT_OVER_SSL:MQTT_TRANSPORT_OVER_TCP;
        if (port==8883) c.broker.verification.crt_bundle_attach=esp_crt_bundle_attach;
        c.credentials.client_id=id.c_str();
        c.credentials.username=user.empty()?nullptr:user.c_str();
        c.credentials.authentication.password=user.empty()?nullptr:password.c_str();
        c.session.keepalive=keep_alive_seconds_;
        c.network.disable_auto_reconnect=true; c.network.timeout_ms=5000;
        c.task.stack_size=6144; c.outbox.limit=32768;
        client=esp_mqtt_client_init(&c);
        if (!client || esp_mqtt_client_register_event(client,MQTT_EVENT_ANY,handler,this)!=ESP_OK ||
            esp_mqtt_client_start(client)!=ESP_OK) { clear_locked(); return false; }
        lock.unlock(); // The signaling worker may publish or subscribe as soon as CONNACK arrives.
        const auto result=xEventGroupWaitBits(events,online|failed,pdFALSE,pdFALSE,pdMS_TO_TICKS(10000));
        if ((result&online) && IsConnected()) return true;
        Disconnect(); return false;
    }
    void Disconnect() override { const std::lock_guard<std::mutex> lock(handle_guard); if (events) clear_locked(); }
    bool Publish(std::string name,std::string data,int qos) override {
        const std::lock_guard<std::mutex> lock(handle_guard);
        return client && IsConnected() && esp_mqtt_client_enqueue(client,name.c_str(),data.data(),data.size(),qos,0,true)>=0;
    }
    bool Subscribe(std::string name,int qos) override {
        const std::lock_guard<std::mutex> lock(handle_guard);
        return client && IsConnected() && esp_mqtt_client_subscribe_single(client,name.c_str(),qos)>0;
    }
    bool Unsubscribe(std::string name) override {
        const std::lock_guard<std::mutex> lock(handle_guard);
        return client && IsConnected() && esp_mqtt_client_unsubscribe(client,name.c_str())>0;
    }
    bool IsConnected() override { return voice_wifi_ready() && connected.load(); }
    int GetLastError() override { return last_error.load(); }
};

WifiMqtt mqtt;
std::atomic<bool> managed_ready{false};

static bool connect_session(const std::string &target, bool managed, bool new_session,
                            std::string &connected_host)
{
    if (!new_session) return true;
    const auto *cfg=app_config_get();
    // Legacy AT login sends mqtt_password as username and no password.
    // Preserve that broker login with a device-specific MQTT client ID.
    bool ok=mqtt.Connect(target,managed?8883:cfg->mqtt_port,cfg->device_id,
                         managed?cfg->mqtt_user:cfg->mqtt_password,
                         managed?cfg->mqtt_password:"");
    connected_host=ok?target:"";
    if (managed && ok) {
        const std::string path=std::string(cfg->base_topic)+"/"+cfg->device_id;
        ok=mqtt.Subscribe(path+"/manage/down",1)&&mqtt.Subscribe(path+"/down",1);
        if (!ok) {
            mqtt.Disconnect();
            connected_host.clear();
        }
    }
    return ok;
}

void worker(void *)
{
    const bool managed=voice_server_managed();
    using Policy=VoiceServerSwitchPolicy;
    Policy policy(*voice_server_records().previous);
    std::string candidate, connected_host;
    uint64_t next_health=0, next_active_reconnect=0;
    unsigned missed=0;
    unsigned active_reconnect_failures=0;
    unsigned link_epoch=0;
    bool restored=false, clock_started=false;
    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(1000));
        const auto current_epoch=voice_wifi_link_epoch();
        if (link_epoch!=current_epoch) {
            mqtt.Disconnect(); connected_host.clear(); managed_ready.store(false);
            next_active_reconnect=0; active_reconnect_failures=0;
            link_epoch=current_epoch;
        }
        const auto call_state=webrtc_get_call_state();
        const bool call_busy=call_state!=CALL_STATE_IDLE;
        if (managed && !call_busy && !ota_is_in_progress())
            voice_server_ble_tick(policy.recovery_requested());
        if (!voice_wifi_ready()) continue;
        if (!clock_started) {
            esp_sntp_config_t sntp=ESP_NETIF_SNTP_DEFAULT_CONFIG("pool.ntp.org");
            clock_started=esp_netif_sntp_init(&sntp)==ESP_OK;
        }
        if (ota_is_in_progress()) continue;
        const auto now=esp_timer_get_time()/1000;
        if (call_busy) {
            // Losing MQTT during an active call used to strand the device:
            // RTP continued while incoming bye/offers could no longer arrive.
            // Recover the broker transport and subscriptions without touching
            // the established WebRTC peer or switching signaling servers.
            if (mqtt.IsConnected()) {
                if (managed && !managed_ready.load()) {
                    const auto *cfg=app_config_get();
                    const std::string path=std::string(cfg->base_topic)+"/"+cfg->device_id;
                    if (mqtt.Subscribe(path+"/manage/down",1)&&mqtt.Subscribe(path+"/down",1)) {
                        managed_ready.store(true);
                        mqtt_sig_transport_ready();
                    } else {
                        mqtt.Disconnect(); connected_host.clear();
                    }
                }
                continue;
            }
            if (now<next_active_reconnect) continue;
            const auto *cfg=app_config_get();
            std::string target;
            if (!managed) {
                target=cfg->mqtt_host;
            } else {
                const auto records=voice_server_records();
                target=connected_host.empty()?records.active:connected_host;
            }
            managed_ready.store(false);
            const bool ok=connect_session(target,managed,true,connected_host);
            if (managed && ok) {
                managed_ready.store(true);
                mqtt_sig_transport_ready();
            }
            if (ok) {
                active_reconnect_failures=0;
                next_active_reconnect=0;
                ESP_LOGI(tag,"通话中 MQTT 已重连，信令订阅已恢复");
            } else {
                constexpr uint64_t delays[]={5000,10000,20000,40000,60000};
                const auto index=active_reconnect_failures<5?active_reconnect_failures:4;
                next_active_reconnect=now+delays[index];
                if (active_reconnect_failures<5) ++active_reconnect_failures;
                ESP_LOGW(tag,"通话中 MQTT 重连失败，将退避重试");
            }
            continue;
        }
        active_reconnect_failures=0;
        next_active_reconnect=0;
        if (managed) {
            if (candidate.empty()) {
                auto incoming=voice_server_take_candidate();
                if (!incoming.empty() && policy.stage_candidate(false)) {
                    candidate=std::move(incoming); restored=false; managed_ready.store(false);
                }
            }
        }
        if (mqtt.IsConnected()) {
            if (!managed) continue;
            if (managed_ready.load()) {
                if (now<next_health) continue;
                next_health=now+300000;
                if (voice_server_verify(mqtt,connected_host)) { missed=0; voice_server_publish_result(mqtt); continue; }
                if (++missed<2) continue;
            }
        }
        managed_ready.store(false);
        const auto probe=policy.begin_probe(now,false);
        if (!probe.ticket) continue;
        const auto records=voice_server_records();
        const auto *cfg=app_config_get();
        const std::string target=!managed ? cfg->mqtt_host : probe.target==Policy::Target::Candidate ? candidate :
                                 probe.target==Policy::Target::Previous ? records.previous : records.active;
        const bool new_session=!mqtt.IsConnected() || connected_host!=target;
        bool ok=connect_session(target,managed,new_session,connected_host);
        if (managed && ok) {
            ok=ok&&voice_server_verify(mqtt,target);
        }
        auto result=policy.finish_probe(esp_timer_get_time()/1000,probe.ticket,
                                       ok?Policy::Outcome::Verified:Policy::Outcome::Failed,esp_random());
        if (result==Policy::Result::SaveCandidate) {
            const bool saved=voice_server_save(candidate);
            result=policy.finish_probe(esp_timer_get_time()/1000,probe.ticket,
                                       saved?Policy::Outcome::Saved:Policy::Outcome::SaveFailed);
            candidate.clear(); voice_server_status(saved?"saved":"storage_error");
        }
        if (result==Policy::Result::RolledBack) { candidate.clear(); restored=true; voice_server_status("rollback"); }
        if (result==Policy::Result::Online) {
            ESP_LOGI(tag,"语音对讲服务已连接");
            if (managed) {
                if (restored) { voice_server_status("restored"); restored=false; }
                managed_ready.store(true); missed=0; next_health=now+300000;
                voice_server_ble_finish(); mqtt_sig_transport_ready(); voice_server_publish_result(mqtt);
            }
        } else if (!ok) ESP_LOGW(tag,"连接服务失败，将退避重试（%u）",policy.consecutive_failures());
    }
}
}

Mqtt *VoiceSignaling::GetMqttInstance() { return &mqtt; }
bool VoiceSignaling::SignalingAvailable() { return voice_wifi_ready() && mqtt.IsConnected() && (!voice_server_managed() || managed_ready.load()); }
bool VoiceSignaling::Start() {
    static TaskHandle_t task=nullptr;
    return task || (mqtt.prepare() && xTaskCreate(worker,"wifi_mqtt",8192,nullptr,5,&task)==pdPASS);
}
