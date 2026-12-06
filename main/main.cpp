/* Door Bell Demo - C++ Version (Fully Fixed)

   This example code is in the Public Domain (or CC0 licensed, at your option.)

   Unless required by applicable law or agreed to in writing, this
   software is distributed on an "AS IS" BASIS, WITHOUT WARRANTIES OR
   CONDITIONS OF ANY KIND, either express or implied.
*/

// C++ includes
#include <cstdio>
#include <cstring>
#include <string>

#include "sdkconfig.h"
#if CONFIG_VOICE_WIFI_TRANSPORT
#include "voice_wifi.h"
#include "voice_signaling_transport.h"
#include "esp_mac.h"
#else
#include "at_modem.h"
#include "network_4g.h"
#include "ml307_udp_socket.h"
#endif
#include "otaupgrade.h"
#include "server_provisioning.h"
#include "webrtc_mqtt.h"


// C includes wrapped for C++
extern "C" {
#include <esp_wifi.h>
#include <esp_event.h>
#include <esp_log.h>
#include <esp_system.h>
#include <nvs_flash.h>
#include <sys/param.h>
#include "argtable3/argtable3.h"
#include "esp_console.h"
#include "esp_webrtc.h"
#include "media_lib_adapter.h"
#include "media_lib_os.h"
#include "esp_timer.h"
#include "webrtc_utils_time.h"
#include "esp_cpu.h"
#include "settings.h"
#include "app_config.h"
#include "common.h"
#include "esp_capture.h"
#include "latest_pcm_audio_src.h"
#if CONFIG_VOICE_HELP_KEYWORD_PREVIEW
#include "help_keyword.h"
#endif
#if CONFIG_VOICE_ML307_USB_OBSERVER
#include "ml307_usb_observer.h"
#endif
#if CONFIG_VOICE_RADAR_ENABLE
#include "radar_presence.h"
#endif
#if CONFIG_VOICE_POWER_MONITOR_ENABLE
#include "power_monitor.h"
#endif
#if CONFIG_VOICE_STATUS_INDICATOR_ENABLE
#include "status_indicator.h"
#endif
}

static const char *TAG = "Webrtc_Test";

namespace DoorbellApp {

static struct {
    struct arg_str *room_id;
    struct arg_end *end;
} room_args;

static char room_url[128];
char server_url[64] = "https://webrtc.espressif.com";
#if CONFIG_VOICE_WIFI_TRANSPORT
static bool wifi_started = false;
#endif

// ------------------ Async Task Functions (Must be at namespace scope) ------------------

static void run_async_leave(void *arg) {
    stop_webrtc();
    media_lib_thread_destroy(nullptr);
}

static char* gen_room_id_use_mac() {
    static char room_mac[16];
    uint8_t mac[6]{};
#if CONFIG_VOICE_WIFI_TRANSPORT
    esp_read_mac(mac, ESP_MAC_WIFI_STA);
#else
    network_get_mac(mac);
#endif
    std::snprintf(room_mac, sizeof(room_mac) - 1, "esp_%02x%02x%02x", mac[3], mac[4], mac[5]);
    return room_mac;
}

static void run_async_start(void *arg) {
    char *room = gen_room_id_use_mac();
    std::snprintf(room_url, sizeof(room_url), "%s/join/%s", server_url, room);
    ESP_LOGI(TAG, "Start to join in room %s", room);
    if (start_webrtc(room_url) == 0) {
#if CONFIG_VOICE_WIFI_TRANSPORT
        if (wifi_started && !VoiceSignaling::Start()) ESP_LOGE(TAG, "Wi-Fi MQTT worker unavailable");
#else
        ESP_LOGW(TAG, "Please use browser to join in %s on %s/doorbell", room, server_url);
#endif
    }
    media_lib_thread_destroy(nullptr);
}

// ------------------ Command Handlers ------------------

static int join_room(int argc, char **argv) {
    int nerrors = arg_parse(argc, argv, (void **)&room_args);
    if (nerrors != 0) {
        arg_print_errors(stderr, room_args.end, argv[0]);
        return 1;
    }

    static bool sntp_synced = false;
    if (!sntp_synced) {
        if (webrtc_utils_time_sync_init() == 0) {
            sntp_synced = true;
        }
    }

    const char *room_id = room_args.room_id->sval[0];
    std::snprintf(room_url, sizeof(room_url), "%s/join/%s", server_url, room_id);
    ESP_LOGI(TAG, "Start to join in room %s", room_id);
    start_webrtc(room_url);
    return 0;
}

static int leave_room(int argc, char **argv) {
    media_lib_thread_create_from_scheduler(nullptr, "leave", run_async_leave, nullptr);
    return 0;
}

static int cmd_cli(int argc, char **argv) {
    send_cmd((argc > 1) ? argv[1] : "ring");
    return 0;
}

#if !CONFIG_VOICE_WIFI_TRANSPORT
#if CONFIG_VOICE_TEMP_SMS_CONSOLE
static int sms_cli(int argc, char **) {
    if (argc != 1) return 1;
    std::vector<std::string> pdus;
    voice_call_lock();
    auto* modem = Network4g::GetModemInstance();
    const bool idle = webrtc_get_call_state() == CALL_STATE_IDLE && !ota_is_in_progress();
    const bool read = idle && modem && modem->GetAtUart()->ReadSms(pdus);
    voice_call_unlock();
    if (read) for (const auto& pdu : pdus) printf("VOICE_SMS_PDU %s\n", pdu.c_str());
    puts(read ? "VOICE_SMS_END" : idle ? "VOICE_SMS_ERROR" : "VOICE_SMS_BUSY");
    fflush(stdout);
    return read ? 0 : 1;
}
#endif
static int modem_cli(int argc, char **argv) {
    if (argc != 2 || std::strcmp(argv[1], "restart") != 0) {
        ESP_LOGI("MODEM_RECOVERY", "Usage: modem restart (idle only)");
        return 1;
    }
    // Explicit operator/supervisor action only. Never restart from a URC or
    // silently during a call. The call lock excludes a new call while this
    // command is being submitted. GPIO4/EN is not a verified hardware reset.
    voice_call_lock();
    static int64_t last_restart_us = -120000000;
    const int64_t now_us = esp_timer_get_time();
    if (webrtc_get_call_state() != CALL_STATE_IDLE || now_us - last_restart_us < 120000000) {
        ESP_LOGW("MODEM_RECOVERY", "Restart rejected: call active or 120s cooldown");
        voice_call_unlock();
        return 1;
    }
    AtModem *modem = Network4g::GetModemInstance();
    if (!modem) {
        voice_call_unlock();
        return 1;
    }
    last_restart_us = now_us;
    ESP_LOGW("MODEM_RECOVERY", "Explicit ML307 soft restart requested; previous call remains failed");
    modem->Reboot();
    ESP_LOGI("MODEM_RECOVERY", "Reboot command returned; MATREADY/network recovery still required");
    voice_call_unlock();
    return 0;
}
#endif

[[noreturn]] static int assert_cli(int argc, char **argv) {
    *(volatile int *)0 = 0;
    while (1);
}

static int sys_cli(int argc, char **argv) {
    if (webrtc_get_call_state() != CALL_STATE_IDLE) {
        // uxTaskGetSystemState scans large audio stacks while scheduling is
        // suspended. At 921600 baud this can overflow the modem UART FIFO.
        ESP_LOGI("SYS_STATE", "正在呼叫或通话，任务统计请在挂断后查询");
        return 0;
    }
    sys_state_show();
    return 0;
}

static int wifi_cli(int argc, char **argv) {
#if CONFIG_VOICE_WIFI_TRANSPORT
    if (argc != 2 || std::strcmp(argv[1], "setup") != 0) return 1;
    if (webrtc_get_call_state() != CALL_STATE_IDLE || ota_is_in_progress()) return 1;
    voice_wifi_request_setup();
    return 0;
#else
    if (argc < 2) return -1;
    char *ssid = argv[1];
    char *password = (argc > 2) ? argv[2] : nullptr;
    return network_connect_wifi(ssid, password);
#endif
}

static int server_cli(int argc, char **argv) {
    int server_sel = (argc > 1) ? std::atoi(argv[1]) : 0;
    if (server_sel == 0) {
        std::strcpy(server_url, "https://webrtc.espressif.com");
    } else {
        std::strcpy(server_url, "https://webrtc.espressif.cn");
    }
    ESP_LOGI(TAG, "Select server %s", server_url);
    return 0;
}

static int capture_to_player_cli(int argc, char **argv) {
    return test_capture_to_player();
}

 extern "C" int measure_cli(int argc, char **argv) {
    extern void measure_enable(bool enable);
    extern void show_measure(void);
    measure_enable(true);
    media_lib_thread_sleep(1500);
    measure_enable(false);
    return 0;
}

// ------------------ Console Initialization ------------------

 extern "C" int init_console()
{
    esp_console_repl_t *repl = NULL;
    esp_console_repl_config_t repl_config = ESP_CONSOLE_REPL_CONFIG_DEFAULT();
    repl_config.prompt = "esp>";
    repl_config.task_stack_size = 15 * 1024;
    repl_config.task_priority = 22;
    repl_config.max_cmdline_length = 1024;
    // install console REPL environment
#if CONFIG_ESP_CONSOLE_UART
    esp_console_dev_uart_config_t uart_config = ESP_CONSOLE_DEV_UART_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_console_new_repl_uart(&uart_config, &repl_config, &repl));
#elif CONFIG_ESP_CONSOLE_USB_CDC
    esp_console_dev_usb_cdc_config_t cdc_config = ESP_CONSOLE_DEV_CDC_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_console_new_repl_usb_cdc(&cdc_config, &repl_config, &repl));
#elif CONFIG_ESP_CONSOLE_USB_SERIAL_JTAG
    esp_console_dev_usb_serial_jtag_config_t usbjtag_config = ESP_CONSOLE_DEV_USB_SERIAL_JTAG_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_console_new_repl_usb_serial_jtag(&usbjtag_config, &repl_config, &repl));
#endif

    room_args.room_id = arg_str1(NULL, NULL, "<w123456>", "room name");
    room_args.end = arg_end(2);
    esp_console_cmd_t cmds[] = {
        {
            .command = "join",
            .help = "Please enter a room name.\r\n",
            .func = join_room,
            .argtable = &room_args,
        },
        {
            .command = "leave",
            .help = "Leave from room\n",
            .func = leave_room,
        },
        {
            .command = "cmd",
            .help = "Send command (ring etc)\n",
            .func = cmd_cli,
        },
#if !CONFIG_VOICE_WIFI_TRANSPORT
#if CONFIG_VOICE_TEMP_SMS_CONSOLE
        {.command = "sms", .help = "Read locally stored SMS while idle", .func = sms_cli},
#endif
        {
            .command = "modem",
            .help = "Restart ML307 after failed call: modem restart (idle only)\n",
            .func = modem_cli,
        },
#endif
        {
            .command = "i",
            .help = "Show system status\r\n",
            .func = sys_cli,
        },
        {
            .command = "assert",
            .help = "Assert system\r\n",
            .func = assert_cli,
        },
        {
            .command = "rec2play",
            .help = "Play capture content\n",
            .func = capture_to_player_cli,
        },
        {
            .command = "wifi",
#if CONFIG_VOICE_WIFI_TRANSPORT
            .help = "wifi setup: open the local Wi-Fi setup hotspot when idle",
#else
            .help = "wifi ssid psw\r\n",
#endif
            .func = wifi_cli,
        },
        {
            .command = "m",
            .help = "measure system loading\r\n",
            .func = measure_cli,
        },
         {
            .command = "server",
            .help = "Select server\r\n",
            .func = server_cli,
        },
    };
    for (int i = 0; i < sizeof(cmds) / sizeof(cmds[0]); i++) {
        ESP_ERROR_CHECK(esp_console_cmd_register(&cmds[i]));
    }
#if CONFIG_VOICE_HELP_KEYWORD_PREVIEW
    esp_err_t help_console_ret = voice_help_register_console();
    if (help_console_ret != ESP_OK) {
        ESP_LOGW(TAG, "Voice help console unavailable: %s", esp_err_to_name(help_console_ret));
    }
#endif
#if CONFIG_VOICE_RADAR_ENABLE
    esp_err_t radar_console_ret = radar_presence_register_console();
    if (radar_console_ret != ESP_OK) {
        ESP_LOGW(TAG, "Radar console unavailable: %s", esp_err_to_name(radar_console_ret));
    }
#endif
#if CONFIG_VOICE_POWER_MONITOR_ENABLE
    esp_err_t power_console_ret = power_monitor_register_console();
    if (power_console_ret != ESP_OK) {
        ESP_LOGW(TAG, "Power console unavailable: %s", esp_err_to_name(power_console_ret));
    }
#endif
    ESP_ERROR_CHECK(esp_console_start_repl(repl));
    return 0;
}

// ------------------ Thread Schedulers ------------------

static void thread_scheduler(const char *thread_name, media_lib_thread_cfg_t *schedule_cfg) {
    // Set defaults
    schedule_cfg->stack_size = 8 * 1024;
    schedule_cfg->priority = 5;
    schedule_cfg->core_id = 0; // warning unavoidable, but safe

    if (std::strcmp(thread_name, "buffer_in") == 0) {
        schedule_cfg->stack_size = 6 * 1024;
        schedule_cfg->priority = 10;
        schedule_cfg->core_id = 0;
    }
    else if (std::strcmp(thread_name, "venc_0") == 0) {
#if CONFIG_IDF_TARGET_ESP32S3
        schedule_cfg->stack_size = 20 * 1024;
#endif
        schedule_cfg->priority = 10;
    }
#ifdef WEBRTC_SUPPORT_OPUS
    else if (std::strcmp(thread_name, "aenc_0") == 0) {
        schedule_cfg->stack_size = 40 * 1024;
        schedule_cfg->priority = 10;
        schedule_cfg->core_id = 1;
    }
    else if (std::strcmp(thread_name, "Adec") == 0 || std::strcmp(thread_name, "adec_0") == 0) {
        schedule_cfg->stack_size = 40 * 1024;
        schedule_cfg->priority = 10;
        schedule_cfg->core_id = 1;
    }
#endif
    else if (std::strcmp(thread_name, "AUD_SRC") == 0) {
#ifdef WEBRTC_SUPPORT_OPUS
        schedule_cfg->stack_size = 40 * 1024;
#endif
        schedule_cfg->priority = 15;
    }
    else if (std::strcmp(thread_name, "pc_task") == 0) {
        schedule_cfg->stack_size = 25 * 1024;
        schedule_cfg->priority = 18;
        schedule_cfg->core_id = 1;
    }
    else if (std::strcmp(thread_name, "start") == 0) {
        schedule_cfg->stack_size = 6 * 1024;
    }
    else if (std::strcmp(thread_name, "leave") == 0) {
        schedule_cfg->stack_size = 20 * 1024;
        schedule_cfg->priority = 10;
        schedule_cfg->core_id = 0;
    }
}

static void capture_scheduler(const char *name, esp_capture_thread_schedule_cfg_t *schedule_cfg) {
    // Initialize cfg with current values (avoid partial init warning)
    media_lib_thread_cfg_t cfg = {0};
    cfg.stack_size = schedule_cfg->stack_size;
    cfg.priority = schedule_cfg->priority;
    cfg.core_id = schedule_cfg->core_id;

    schedule_cfg->stack_in_ext = true;
#if CONFIG_VOICE_WIFI_TRANSPORT
    // The persistent Wi-Fi AFE control task already runs on an internal stack.
    if (std::strcmp(name, "voice_afe_ram") == 0) schedule_cfg->stack_in_ext = false;
#endif
    thread_scheduler(name, &cfg);

    schedule_cfg->stack_size = cfg.stack_size;
    schedule_cfg->priority = cfg.priority;
    schedule_cfg->core_id = cfg.core_id;
}

// ------------------ Network Event Handler ------------------

extern "C" int network_event_handler(bool connected) {
    if (connected) {
        media_lib_thread_create_from_scheduler(nullptr, "start", run_async_start, nullptr);
    } else {
        stop_webrtc();
    }
    return 0;
}

#if !CONFIG_VOICE_WIFI_TRANSPORT
void new_4g(){
        ESP_LOGI(TAG, "开始检测4G网络");
    // 自动检测并初始化模组
    
    ESP_LOGI(TAG, "Initializing 4G module...");
    Network4g::init();

    ESP_LOGI("TEST", "Testing UDP socket...");
    udp_socket_t test_socket;
    memset(&test_socket, 0, sizeof(test_socket));
    test_socket.fd = -1;
    test_socket.ipv6_fd = -1;
    test_socket.timeout_sec = 5;
    test_socket.timeout_usec = 0;
    
    int result = udp_socket_open(&test_socket, false);
    ESP_LOGI("TEST", "UDP socket result: %d, fd: %d", result, test_socket.fd);
    
    AtModem* modem = Network4g::GetModemInstance();
    if (!modem) {
        ESP_LOGE(TAG, "4G module initialization failed");
    } else {
        ESP_LOGI(TAG, "4G module initialized successfully");
        ESP_LOGI(TAG, "IMEI: %s", modem->GetImei().c_str());
        ESP_LOGI(TAG, "ICCID: %s", modem->GetIccid().c_str());
        ESP_LOGI(TAG, "Signal: %d", modem->GetCsq());
        
        Network4g::initMqtt();
    }
    
}
#endif

// ------------------ Main Entry ------------------

void app_main() {
    esp_log_level_set("*", ESP_LOG_INFO);
#if CONFIG_VOICE_WIFI_TRANSPORT
    voice_prepare_capture_control();
#endif
#if CONFIG_BT_NIMBLE_ENABLED || CONFIG_VOICE_WIFI_TRANSPORT
    // Preserve existing settings even if NVS initialization fails.
    const auto nvs_status = nvs_flash_init();
    if (nvs_status != ESP_OK) ESP_LOGW(TAG, "NVS not initialized: %s", esp_err_to_name(nvs_status));
#endif
    app_config_init();
    voice_server_setup();
    voice_server_ble_prepare();
#if CONFIG_VOICE_WIFI_TRANSPORT
    const auto wifi_status = voice_wifi_start();
    wifi_started = wifi_status == ESP_OK;
    if (wifi_status != ESP_OK) ESP_LOGE(TAG, "Wi-Fi startup failed: %s", esp_err_to_name(wifi_status));
#endif
    media_lib_add_default_adapter();
    esp_capture_set_thread_scheduler(capture_scheduler);
    media_lib_thread_set_schedule_cb(thread_scheduler);
    init_board();
    //显示当前软件版本
    ESP_LOGI(TAG, "当前软件版本: %d", FIRMWARE_VERSION);
    
#if CONFIG_VOICE_STATUS_INDICATOR_ENABLE
    esp_err_t indicator_ret = status_indicator_start();
    if (indicator_ret != ESP_OK) {
        ESP_LOGW(TAG, "Status indicator unavailable: %s; continuing voice startup",
                 esp_err_to_name(indicator_ret));
    }
#endif

#if CONFIG_VOICE_POWER_MONITOR_ENABLE
    esp_err_t power_ret = power_monitor_start();
    if (power_ret != ESP_OK) {
        ESP_LOGW(TAG, "Power monitor unavailable: %s; continuing voice startup",
                 esp_err_to_name(power_ret));
    }
#endif

#if CONFIG_VOICE_RADAR_ENABLE
    // Independent, receive-only radar observation. Failure must not stop voice.
    esp_err_t radar_ret = radar_presence_start();
    if (radar_ret != ESP_OK) {
        ESP_LOGW(TAG, "Radar receiver unavailable: %s; continuing voice startup",
                 esp_err_to_name(radar_ret));
    } else if (radar_telemetry_start() != ESP_OK) {
        ESP_LOGW(TAG, "Radar telemetry task unavailable; receiver and voice continue");
    }
#endif
    
#if CONFIG_VOICE_ML307_USB_OBSERVER
    if (ml307_usb_observer_start() != ESP_OK) {
        ESP_LOGW(TAG, "USB observer task unavailable; continuing UART voice startup");
    }
#endif
#if !CONFIG_VOICE_WIFI_TRANSPORT
    new_4g();
#endif



    // Log I2S config
    ESP_LOGI("I2S_CHECK", "INMP441 I2S0配置: bclk=%d, ws=%d, din=%d", 14, 13, 12);
    ESP_LOGI("I2S_CHECK", "MAX98357 I2S1配置: bclk=%d, ws=%d, dout=%d", 20, 19, 21);

    media_sys_buildup();
#if CONFIG_VOICE_HELP_KEYWORD_PREVIEW
    esp_err_t help_ret = voice_help_start();
    if (help_ret != ESP_OK) {
        ESP_LOGW(TAG, "Voice help preview unavailable: %s", esp_err_to_name(help_ret));
    }
#endif
    init_console();
#if CONFIG_VOICE_WIFI_TRANSPORT
    voice_wifi_setup_key_init();
#endif
    //network_init(WIFI_SSID, WIFI_PASSWORD, network_event_handler);

    
    media_lib_thread_create_from_scheduler(nullptr, "start", run_async_start, nullptr);

    while (true) {
        media_lib_thread_sleep(2000);
        query_webrtc();
    }
}

} // namespace DoorbellApp

// Global C-compatible entry point
extern "C" void app_main(void) {
    DoorbellApp::app_main();
}
