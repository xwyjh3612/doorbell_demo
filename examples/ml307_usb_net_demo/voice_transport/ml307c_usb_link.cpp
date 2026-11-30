#include <atomic>
#include <cerrno>
#include <cstring>
#include <arpa/inet.h>
#include <sys/socket.h>

#include "esp_event.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/task.h"
#include "iot_eth.h"
#include "iot_eth_netif_glue.h"
#include "iot_usbh_cdc.h"
#include "iot_usbh_rndis.h"
#include "network_4g.h"

namespace {
constexpr char TAG[] = "VOICE_USB_LINK";
constexpr EventBits_t USB_IP = BIT0;
constexpr EventBits_t MODEM_DIALED = BIT1;
constexpr EventBits_t MEDIA_READY = USB_IP | MODEM_DIALED;
EventGroupHandle_t events = nullptr; // Created before the modem or peer starts.
esp_netif_t *usb_netif = nullptr;
bool host_started = false;

bool check(esp_err_t result, const char *operation)
{
    if (result == ESP_OK) return true;
    ESP_LOGE(TAG, "%s: %s", operation, esp_err_to_name(result));
    return false;
}

void set_ready_bit(EventBits_t bit)
{
    if ((xEventGroupSetBits(events, bit) & MEDIA_READY) == MEDIA_READY) {
        ESP_LOGI(TAG, "USB media ready (RNDIS IP and modem dial up)");
    }
}

void link_event(void *, esp_event_base_t base, int32_t id, void *data)
{
    if (base == IP_EVENT && id == IP_EVENT_ETH_GOT_IP) {
        auto *info = static_cast<ip_event_got_ip_t *>(data);
        if (!info || info->esp_netif != usb_netif) return;
        if (!check(esp_netif_set_default_netif(usb_netif), "select USB route")) return;
        ESP_LOGI(TAG, "USB local DHCP address: " IPSTR, IP2STR(&info->ip_info.ip));
        set_ready_bit(USB_IP);
    } else if ((base == IOT_ETH_EVENT && id == IOT_ETH_EVENT_DISCONNECTED) ||
               (base == IP_EVENT && id == IP_EVENT_ETH_LOST_IP)) {
        xEventGroupClearBits(events, USB_IP);
        ESP_LOGW(TAG, "USB interface lost IP/link");
    }
}

bool dial_online(AtUart &uart, std::atomic<bool> &online)
{
    online.store(false);
    return uart.SendCommand("AT+MDIALUP?", 1200) && online.load();
}
} // namespace

void voice_usb_host_start()
{
    if (!check(esp_netif_init(), "init IP stack")) return;
    const auto loop = esp_event_loop_create_default();
    if (loop != ESP_ERR_INVALID_STATE && !check(loop, "init event loop")) return;
    events = xEventGroupCreate();
    if (!events) { ESP_LOGE(TAG, "cannot allocate USB events"); return; }

    usbh_cdc_driver_config_t cdc{};
    cdc.task_stack_size = 4096;
    cdc.task_priority = 20;
    cdc.task_coreid = 0;
    if (!check(usbh_cdc_driver_install(&cdc), "install USB host")) return;
    static const usb_device_match_id_t match[] = {
        {.match_flags = USB_DEVICE_ID_MATCH_VID_PID, .idVendor = 0x2ecc, .idProduct = 0x3012}, {},
    };
    iot_usbh_rndis_config_t rndis{};
    rndis.match_id_list = match;
    iot_eth_driver_t *driver = nullptr;
    if (!check(iot_eth_new_usb_rndis(&rndis, &driver), "create RNDIS driver")) return;
    iot_eth_config_t eth_cfg{};
    eth_cfg.driver = driver;
    iot_eth_handle_t eth = nullptr;
    if (!check(iot_eth_install(&eth_cfg, &eth), "install RNDIS driver")) return;

    esp_netif_inherent_config_t base = ESP_NETIF_INHERENT_DEFAULT_ETH();
    base.if_key = "VOICE_USB";
    base.if_desc = "Voice USB media";
    esp_netif_config_t cfg{};
    cfg.base = &base;
    cfg.stack = ESP_NETIF_NETSTACK_DEFAULT_ETH;
    usb_netif = esp_netif_new(&cfg);
    if (!usb_netif) { ESP_LOGE(TAG, "cannot allocate RNDIS network interface"); return; }
    const auto glue = iot_eth_new_netif_glue(eth);
    if (!glue) { ESP_LOGE(TAG, "cannot allocate RNDIS network glue"); return; }
    if (!check(esp_netif_attach(usb_netif, glue), "attach USB interface") ||
        !check(esp_event_handler_register(IOT_ETH_EVENT, IOT_ETH_EVENT_DISCONNECTED, link_event, nullptr), "register USB disconnect") ||
        !check(esp_event_handler_register(IP_EVENT, IP_EVENT_ETH_GOT_IP, link_event, nullptr), "register USB IP") ||
        !check(esp_event_handler_register(IP_EVENT, IP_EVENT_ETH_LOST_IP, link_event, nullptr), "register USB IP loss")) return;
    host_started = check(iot_eth_start(eth), "start RNDIS driver");
    if (host_started) ESP_LOGI(TAG, "RNDIS host started; MQTT uses AT, media uses USB");
}

void voice_usb_network_down()
{
    if (events) xEventGroupClearBits(events, MODEM_DIALED);
}

// Called only from the initial network task and the existing MQTT recovery worker.
// The UART parser dispatches +MDIALUP/+MDIALUPCFG to response callbacks.
void voice_usb_dial()
{
    auto *modem = Network4g::GetModemInstance();
    if (!modem || !host_started) return;
    auto uart = modem->GetAtUart();
    xEventGroupClearBits(events, MODEM_DIALED);
    std::atomic<int> mode{-1};
    std::atomic<bool> online{false};
    const auto callback = uart->RegisterUrcCallback([&](const std::string &name, const std::vector<AtArgumentValue> &args) {
        using Type = AtArgumentValue::Type;
        if (name == "MDIALUPCFG" && args.size() >= 2 && args[0].string_value == "mode" && args[1].type == Type::Int) {
            mode.store(args[1].int_value);
        } else if (name == "MDIALUP" && args.size() >= 3 && args[0].type == Type::Int &&
                   args[0].int_value == 1 && args[1].type == Type::Int && args[1].int_value == 1) {
            in_addr ip{};
            if (inet_pton(AF_INET, args[2].string_value.c_str(), &ip) == 1 && ip.s_addr) online.store(true);
        }
    });
    const bool mode_ok = uart->SendCommand("AT+MDIALUPCFG=\"mode\"", 1000) && mode.load() == 0;
    bool active = false;
    if (mode_ok) {
        active = dial_online(*uart, online);
        if (!active) {
            const bool accepted = uart->SendCommand("AT+MDIALUP=1,1", 3000);
            ESP_LOGI(TAG, "RNDIS dial command accepted=%d", accepted);
            for (unsigned attempt = 0; attempt < 4 && !active; ++attempt) {
                vTaskDelay(pdMS_TO_TICKS(500));
                active = dial_online(*uart, online);
            }
        }
    }
    uart->UnregisterUrcCallback(callback);
    if (!mode_ok) {
        ESP_LOGW(TAG, "modem USB mode=%d, RNDIS required; settings preserved", mode.load());
    } else if (!active) {
        ESP_LOGW(TAG, "RNDIS dial did not confirm an IPv4 bearer; MQTT remains on AT");
    } else {
        ESP_LOGI(TAG, "RNDIS IPv4 bearer confirmed");
        set_ready_bit(MODEM_DIALED);
    }
}

bool voice_usb_local_address(unsigned char *bytes)
{
    if (!events || (xEventGroupGetBits(events) & MEDIA_READY) != MEDIA_READY) return false;
    esp_netif_ip_info_t info{};
    if (esp_netif_get_ip_info(usb_netif, &info) != ESP_OK || !info.ip.addr) return false;
    memcpy(bytes, &info.ip.addr, sizeof(info.ip.addr));
    return true;
}

int voice_usb_bind_socket(int fd)
{
    // A socket never uses the UART transport in this experiment. Pin its local
    // address to the USB interface so stale interface state fails visibly.
    sockaddr_in local{};
    local.sin_family = AF_INET;
    if (!voice_usb_local_address(reinterpret_cast<unsigned char *>(&local.sin_addr))) {
        errno = ENETDOWN;
        return -1;
    }
    return bind(fd, reinterpret_cast<const sockaddr *>(&local), sizeof(local));
}
