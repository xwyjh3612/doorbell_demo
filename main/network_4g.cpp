#include "esp_log.h"
#include "at_modem.h"
#include "network_4g.h"
#include "mqtt_signaling.h"
#include "app_config.h"
#include "server_switch_policy.h"
#include "server_provisioning.h"
#include "webrtc_mqtt.h"
#include "otaupgrade.h"
#include "esp_random.h"
#include "esp_timer.h"
#include <atomic>
#include <mutex>

#include <sys/socket.h>
#include <arpa/inet.h>
#include <netdb.h>

static const char *TAG = "network_4g";
#ifdef VOICE_USB_MEDIA_RNDIS
void voice_usb_host_start();
void voice_usb_dial();
void voice_usb_network_down();
#endif

namespace Network4g {
    // 将 modem 声明为命名空间级别的静态常量指针
    // 使用 nullptr 初始化，在 init() 函数中完成实际赋值

    static std::unique_ptr<AtModem> modem = nullptr;

    static std::unique_ptr<Mqtt> mqtt = nullptr;
    static std::atomic<Mqtt *> published_mqtt{nullptr};
    static std::mutex mqtt_init_mutex;
    static std::atomic<bool> bearer_ready{false};
    static std::atomic<bool> managed_ready{false};
#ifdef VOICE_USB_MEDIA_RNDIS
    static std::atomic<bool> usb_needs_redial{false};
#endif
    static TaskHandle_t recovery_task = nullptr;

    bool SignalingAvailable() {return !voice_server_managed() || managed_ready.load();}

    void init(void) {
#ifdef VOICE_USB_MEDIA_RNDIS
        voice_usb_host_start();
#endif
        ESP_LOGI(TAG, "开始检测4G网络");
        // 自动检测并初始化模组
        modem = AtModem::Detect(GPIO_NUM_17, GPIO_NUM_18, GPIO_NUM_4, 921600);


        if (!modem) {
            ESP_LOGE(TAG, "模组检测失败");
            return;
        }

        // Observe only registration/boot control URCs. Never enable a raw AT
        // dump: media packets and credentials share this UART.
        modem->GetAtUart()->RegisterUrcCallback([](const std::string& command,
                const std::vector<AtArgumentValue>& arguments) {
            if (command == "MATREADY") {
                static unsigned boot_notices = 0;
                ESP_LOGW(TAG, "MODEM_EVT MATREADY boot_notice=%u", ++boot_notices);
            } else if (command == "CEREG" || command == "MIPCALL") {
                int p0 = arguments.size() > 0 && arguments[0].type == AtArgumentValue::Type::Int
                             ? arguments[0].int_value : -1;
                int p1 = arguments.size() > 1 && arguments[1].type == AtArgumentValue::Type::Int
                             ? arguments[1].int_value : -1;
                ESP_LOGI(TAG, "MODEM_EVT %s argc=%u p0=%d p1=%d", command.c_str(),
                         (unsigned)arguments.size(), p0, p1);
#if defined(VOICE_USB_MEDIA_RNDIS) && CONFIG_VOICE_TEST_SILENT_PLAYBACK
                // CEREG reports location as strings, with an optional mode
                // prefix on queries. Log changes without exposing the IDs.
                const size_t cell = p1 >= 0 ? 2 : 1;
                using Type = AtArgumentValue::Type;
                if (command == "CEREG" && arguments.size() > cell + 1 &&
                    arguments[cell].type == Type::String && arguments[cell + 1].type == Type::String &&
                    !arguments[cell].string_value.empty() && !arguments[cell + 1].string_value.empty()) {
                    static std::string last_area, last_cell;
                    const bool area_changed = !last_area.empty() && last_area != arguments[cell].string_value;
                    const bool cell_changed = !last_cell.empty() && (area_changed || last_cell != arguments[cell + 1].string_value);
                    ESP_LOGI(TAG, "USB_CELL_DIAG cell_changed=%d area_changed=%d", cell_changed, area_changed);
                    last_area = arguments[cell].string_value;
                    last_cell = arguments[cell + 1].string_value;
                }
#endif
            }
        });

        modem->OnNetworkStateChanged([](bool ready) {
            ESP_LOGI(TAG, "网络状态: %s", ready ? "已连接" : "已断开");
#ifdef VOICE_USB_MEDIA_RNDIS
            if(!ready){voice_usb_network_down();usb_needs_redial.store(true);}
#endif
            bearer_ready.store(ready, std::memory_order_release);
        });

        // 等待网络就绪
        NetworkStatus status = modem->WaitForNetworkReady(30000);
        if (status != NetworkStatus::Ready) {
            ESP_LOGE(TAG, "网络连接失败");
            return;
        }
        bearer_ready.store(true, std::memory_order_release);
#ifdef VOICE_USB_MEDIA_RNDIS
        voice_usb_dial();
#endif

        // 打印模组信息
        ESP_LOGI(TAG, "模组版本: %s", modem->GetModuleRevision().c_str());
        ESP_LOGI(TAG, "IMEI: %s", modem->GetImei().c_str());
        ESP_LOGI(TAG, "ICCID: %s", modem->GetIccid().c_str());
        ESP_LOGI(TAG, "运营商: %s", modem->GetCarrierName().c_str());
        ESP_LOGI(TAG, "信号强度: %d", modem->GetCsq());
    }

    static bool connect_mqtt(const std::string& host, bool replace) {
        std::lock_guard<std::mutex> lock(mqtt_init_mutex);
        // 先检查 modem 是否初始化成功，避免空指针访问
        if (!modem) {
            ESP_LOGE(TAG, "模组未初始化，无法执行 HTTP 请求");
            return false;
        }

        // Readers retain this address. Recovery reconnects the same client;
        // replacing it can delete an event group while telemetry is using it.
        if (!mqtt) {
            mqtt = modem->CreateMqtt(0);
            if (!mqtt) {
                ESP_LOGE(TAG, "无法创建MQTT客户端");
                return false;
            }

            // 设置回调函数
            mqtt->OnConnected([]() {
                ESP_LOGI(TAG, "MQTT 连接成功");
            });

            mqtt->OnDisconnected([]() {
                ESP_LOGI(TAG, "MQTT 连接断开");
            });
            published_mqtt.store(mqtt.get(), std::memory_order_release);
        }

        if (!bearer_ready.load(std::memory_order_acquire)) return false;
        if (mqtt->IsConnected() && !replace) return true;
        const app_config_t* cfg = app_config_get();
        if(!host.empty())return mqtt->Connect(host,8883,cfg->device_id,cfg->mqtt_user,cfg->mqtt_password);
        // Preserve the installed broker's legacy login layout.
        return mqtt->Connect(cfg->mqtt_host, cfg->mqtt_port, cfg->mqtt_user, cfg->mqtt_password, "");
    }

    static void reconnect_worker(void*) {
        const bool managed=voice_server_managed();
        VoiceServerSwitchPolicy policy(*voice_server_records().previous);
        uint64_t next_cellular_check = 0;
        uint64_t next_health_check = 0;
        unsigned missed_health_checks = 0;
        unsigned cellular_failures = 0;
        bool rolled_back=false;
        std::string candidate, connected_host;
        for (;;) {
            vTaskDelay(pdMS_TO_TICKS(1000));
            if (webrtc_get_call_state() != CALL_STATE_IDLE || ota_is_in_progress()) continue;
            const uint64_t now = esp_timer_get_time() / 1000;
            if(managed)voice_server_ble_tick(policy.recovery_requested()||cellular_failures>=10);
            if (!bearer_ready.load(std::memory_order_acquire)) {
#ifdef VOICE_USB_MEDIA_RNDIS
                usb_needs_redial.store(true);
#endif
                managed_ready.store(false);
                if (now >= next_cellular_check) {
                    const auto status = modem->WaitForNetworkReady(5000);
                    if (status == NetworkStatus::Ready) bearer_ready.store(true, std::memory_order_release);
                    else if(cellular_failures<10)++cellular_failures;
                    next_cellular_check = esp_timer_get_time() / 1000 + 60000;
                }
                continue;
            }
#ifdef VOICE_USB_MEDIA_RNDIS
            if(usb_needs_redial.exchange(false))voice_usb_dial();
#endif
            cellular_failures=0;
            auto* client = GetMqttInstance();
            if(managed && candidate.empty()){
                auto incoming=voice_server_take_candidate();
                if(!incoming.empty()&&policy.stage_candidate(false)){
                    candidate=std::move(incoming);rolled_back=false;managed_ready.store(false);
                }
            }
            if (client && client->IsConnected()) {
                if(!managed)continue;
                if(managed_ready.load()){
                    if(now<next_health_check)continue;
                    next_health_check=now+300000;
                    if(voice_server_verify(*client,connected_host)){missed_health_checks=0;voice_server_publish_result(*client);continue;}
                    if(++missed_health_checks<2)continue;
                }
            }
            managed_ready.store(false);
            const auto probe = policy.begin_probe(now, false);
            if (!probe.ticket) continue;
            const auto records=voice_server_records();
            std::string target;
            if(managed)target=probe.target==VoiceServerSwitchPolicy::Target::Candidate?candidate:
                probe.target==VoiceServerSwitchPolicy::Target::Previous?records.previous:records.active;
            const bool new_session=!client||!client->IsConnected()||target!=connected_host;
            bool connected = connect_mqtt(target,managed&&new_session);
            if(managed&&connected){
                connected_host=target;
                if(new_session){
                    const auto* cfg=app_config_get();
                    const std::string path=std::string(cfg->base_topic)+"/"+cfg->device_id;
                    connected=client&&client->Subscribe(path+"/manage/down",1)&&client->Subscribe(path+"/down",1);
                    if(!connected)connected_host.clear();
                }
                connected=connected&&voice_server_verify(*client,target);
            }
            auto action=policy.finish_probe(esp_timer_get_time() / 1000, probe.ticket,
                connected ? VoiceServerSwitchPolicy::Outcome::Verified : VoiceServerSwitchPolicy::Outcome::Failed,
                esp_random());
            if(action==VoiceServerSwitchPolicy::Result::SaveCandidate){
                const bool saved=voice_server_save(candidate);
                action=policy.finish_probe(esp_timer_get_time()/1000,probe.ticket,
                    saved?VoiceServerSwitchPolicy::Outcome::Saved:VoiceServerSwitchPolicy::Outcome::SaveFailed);
                candidate.clear();voice_server_status(saved?"saved":"storage_error");
            }
            if(action==VoiceServerSwitchPolicy::Result::RolledBack){candidate.clear();rolled_back=true;voice_server_status("rollback");}
            if(managed&&action==VoiceServerSwitchPolicy::Result::Online){
                if(rolled_back){voice_server_status("restored");rolled_back=false;}
                managed_ready.store(true);
                missed_health_checks=0;
                next_health_check=esp_timer_get_time()/1000+300000;
                voice_server_ble_finish();
                mqtt_sig_transport_ready();
                voice_server_publish_result(*client);
            }
            if (!connected) {
                ESP_LOGW(TAG, "MQTT retry failed (%u), target=%d", policy.consecutive_failures(), static_cast<int>(probe.target));
            }
        }
    }

    void initMqtt() {
        if (!modem || recovery_task) return;
        if(!voice_server_managed())connect_mqtt({},false); // Publish the client before signaling installs callbacks.
        else {
            mqtt=modem->CreateMqtt(0);
            if(!mqtt)return;
            mqtt->RequirePlatformTls();
            published_mqtt.store(mqtt.get(),std::memory_order_release);
        }
        if (xTaskCreate(reconnect_worker, "mqtt_recovery", 8192, nullptr, 5, &recovery_task) != pdPASS) {
            ESP_LOGE(TAG, "Unable to start MQTT recovery task");
        }
    }

    // 对外提供智能指针的原始指针（供外部调用）
    AtModem* GetModemInstance() {
        // 只有智能指针有效时才返回原始指针
        return modem ? modem.get() : nullptr;
    }

    // 对外提供智能指针的原始指针（供外部调用）
    Mqtt* GetMqttInstance() {
        return published_mqtt.load(std::memory_order_acquire);
    }


    std::string resolveDomain(const char* domain) {
        if (!modem) {
            ESP_LOGE(TAG, "模组未初始化");
            return "";
        }

        auto at_uart = modem->GetAtUart();
        if (!at_uart) {
            ESP_LOGE(TAG, "AT UART未初始化");
            return "";
        }

        static std::string g_dns_result;
        static bool g_dns_received = false;
        g_dns_result.clear();
        g_dns_received = false;

        auto callback_it = at_uart->RegisterUrcCallback(
            [domain, &g_dns_result, &g_dns_received](const std::string& command, const std::vector<AtArgumentValue>& arguments) {
                if (command == "MDNSGIP" && !arguments.empty()) {
                    std::string result_domain = arguments[0].string_value;
                    ESP_LOGI(TAG, "DNS URC收到: %s", result_domain.c_str());
                    if (arguments.size() >= 2) {
                        g_dns_result = arguments[1].string_value;
                        ESP_LOGI(TAG, "DNS解析结果: %s", g_dns_result.c_str());
                    }
                    g_dns_received = true;
                }
            }
        );

        std::string cmd = "AT+MDNSGIP=\"" + std::string(domain) + "\"";
        bool success = at_uart->SendCommand(cmd, 5000, true);

        if (!success) {
            ESP_LOGE(TAG, "DNS解析命令发送失败");
            at_uart->UnregisterUrcCallback(callback_it);
            return "";
        }

        int wait_count = 0;
        while (!g_dns_received && wait_count < 50) {
            vTaskDelay(pdMS_TO_TICKS(100));
            wait_count++;
        }

        at_uart->UnregisterUrcCallback(callback_it);

        if (g_dns_result.empty()) {
            ESP_LOGE(TAG, "未收到DNS解析结果");
            return "";
        }

        struct in_addr in;
        if (inet_pton(AF_INET, g_dns_result.c_str(), &in) != 1) {
            ESP_LOGE(TAG, "解析结果不是有效IPv4: %s", g_dns_result.c_str());
            return "";
        }

        ESP_LOGI(TAG, "域名 %s 解析结果: %s", domain, g_dns_result.c_str());
        return g_dns_result;
    }
}
