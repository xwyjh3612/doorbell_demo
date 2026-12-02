/**
 * @file otaupgrade.cpp
 * @brief ESP32 OTA 升级实现，使用 ML307 4G 模块通过 HTTP 下载固件
 *
 * 实现原理：
 * 1. 使用 ML307 的 HTTP AT 命令创建 HTTP 客户端实例
 * 2. 发送 GET 请求下载固件文件
 * 3. 通过 URC 回调接收 HTTP 响应数据
 * 4. 边接收边写入 ESP32 的 OTA 分区（无需在 ML307 文件系统中缓存）
 * 5. 下载完成后设置新的启动分区并重启
 *
 * 优点：
 * - 不占用 ML307 的文件系统空间
 * - 实时流式传输，内存占用小
 * - 支持大文件 OTA 升级
 */

#include "otaupgrade.h"
#include "sdkconfig.h"
#if CONFIG_VOICE_WIFI_TRANSPORT
#include "esp_crt_bundle.h"
#include "esp_http_client.h"
#include "voice_wifi.h"
#else
#include "network_4g.h"
#endif
#include <esp_log.h>
#include <esp_ota_ops.h>
#include <esp_system.h>
#include <esp_task_wdt.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <freertos/semphr.h>
#include <string.h>
#include <string>
#include <list>
#include <vector>
#include <atomic>
#include <ctype.h>
#include <new>
#include "mbedtls/md5.h"
#include "common.h"
#include "webrtc_mqtt.h"

static const char* TAG = "OTA";

// OTA 升级状态标志
static std::atomic_bool s_ota_in_progress{false};
static char s_ota_url[256];
static char s_ota_md5[33];

#if CONFIG_VOICE_WIFI_TRANSPORT
static bool download_wifi_update()
{
    if (!voice_wifi_ready()) return false;
    const auto* partition = esp_ota_get_next_update_partition(nullptr);
    if (!partition) return false;
    esp_http_client_config_t cfg{};
    cfg.url=s_ota_url; cfg.crt_bundle_attach=esp_crt_bundle_attach;
    cfg.timeout_ms=15000; cfg.disable_auto_redirect=true;
    auto client=esp_http_client_init(&cfg);
    if (!client) return false;
    esp_ota_handle_t upgrade{};
    bool open=false, ok=false;
    mbedtls_md5_context md5;
    mbedtls_md5_init(&md5);
    do {
        if (esp_http_client_open(client,0)!=ESP_OK) break;
        const auto len=esp_http_client_fetch_headers(client);
        if (len<0 || len>partition->size || esp_http_client_get_status_code(client)!=200) break;
        if (esp_ota_begin(partition,OTA_WITH_SEQUENTIAL_WRITES,&upgrade)!=ESP_OK) break;
        open=true;
        if (s_ota_md5[0] && mbedtls_md5_starts(&md5)!=0) break;
        char bytes[2048];
        size_t written=0;
        bool stream_ok=true;
        for (;;) {
            const int n=esp_http_client_read(client,bytes,sizeof(bytes));
            if (n<=0) { stream_ok=n==0 && esp_http_client_is_complete_data_received(client); break; }
            if (written+n>partition->size || esp_ota_write(upgrade,bytes,n)!=ESP_OK ||
                (s_ota_md5[0] && mbedtls_md5_update(&md5,reinterpret_cast<const unsigned char*>(bytes),n)!=0)) {
                stream_ok=false; break;
            }
            written+=n;
        }
        if (!stream_ok || !written || (len>0 && written!=static_cast<uint64_t>(len))) break;
        if (s_ota_md5[0]) {
            unsigned char digest[16]; char hex[33];
            if (mbedtls_md5_finish(&md5,digest)!=0) break;
            for (int i=0;i<16;++i) snprintf(hex+2*i,3,"%02x",digest[i]);
            if (strcmp(hex,s_ota_md5)!=0) break;
        }
        const auto err=esp_ota_end(upgrade);
        open=false;
        if (err!=ESP_OK) break;
        esp_app_desc_t desc{};
        if (esp_ota_get_partition_description(partition,&desc)!=ESP_OK || strncmp(desc.version,"wifi-",5)!=0) {
            ESP_LOGW(TAG,"拒绝安装非 Wi-Fi 版 OTA 固件"); break;
        }
        ok=esp_ota_set_boot_partition(partition)==ESP_OK;
    } while (false);
    if (open) esp_ota_abort(upgrade);
    mbedtls_md5_free(&md5);
    esp_http_client_cleanup(client);
    return ok;
}

static void ota_task(void *)
{
    if (download_wifi_update()) {
        ESP_LOGI(TAG,"Wi-Fi OTA 校验通过，准备重启");
        vTaskDelay(pdMS_TO_TICKS(1000));
        esp_restart();
    }
    ESP_LOGE(TAG,"Wi-Fi OTA 升级失败，保留当前固件");
    s_ota_in_progress=false;
    vTaskDelete(nullptr);
}
#else
// OTA 上下文结构
struct OtaContext {
    esp_ota_handle_t ota_handle;
    const esp_partition_t* update_partition;
    int http_id = -1;
    int total_received;
    int packet_count;
    int last_progress;
    int content_length;
    bool header_received;
    bool download_complete;
    bool download_error;
    bool http_created;  // HTTP 实例是否创建成功
    bool ota_open;
    mbedtls_md5_context md5_context;
    SemaphoreHandle_t data_semaphore;
    EventGroupHandle_t event_group;  // 用于等待 HTTP 创建完成
    std::list<UrcCallback>::iterator urc_iterator;
    std::shared_ptr<AtUart> at_uart;  // AtUart 实例指针，用于 HEX 解码
    ~OtaContext() { mbedtls_md5_free(&md5_context); }
};

#define OTA_EVENT_HTTP_CREATED  BIT0
#define OTA_EVENT_HEADER_RECEIVED BIT1
#define OTA_EVENT_DOWNLOAD_COMPLETE BIT2
#define OTA_EVENT_ERROR BIT3

static OtaContext* s_ota_context = nullptr;

// HTTP URC 回调处理函数
static void http_urc_callback(const std::string& command, const std::vector<AtArgumentValue>& arguments)
{
    if (!s_ota_context) {
        return;
    }

    // 处理 MHTTPCREATE 响应（注意：command 不包含前导的 +）
    if (command == "MHTTPCREATE" && arguments.size() >= 1) {
        s_ota_context->http_id = arguments[0].int_value;
        s_ota_context->http_created = true;
        ESP_LOGI(TAG, "URC: HTTP 实例创建成功，ID: %d", s_ota_context->http_id);
        xEventGroupSetBits(s_ota_context->event_group, OTA_EVENT_HTTP_CREATED);
        return;
    }

    // 处理 MHTTPURC（注意：command 不包含前导的 +）
    if (command == "MHTTPURC" && arguments.size() >= 4) {
        if (arguments[0].type == AtArgumentValue::Type::String &&
            arguments[0].string_value == "header") {

            // +MHTTPURC: "header",<httpid>,<code>,<header_len>,<data>
            int httpid = arguments[1].int_value;
            int code = arguments[2].int_value;
            // int header_len = arguments[3].int_value;  // 暂未使用

            if (httpid == s_ota_context->http_id) {
                ESP_LOGI(TAG, "收到 HTTP 响应头，状态码: %d", code);

                if (code == 200) {
                    s_ota_context->header_received = true;

                    // 尝试从 header 中解析 Content-Length
                    if (arguments.size() >= 5 && arguments[4].type == AtArgumentValue::Type::String) {
                        std::string header_data = arguments[4].string_value;
                        size_t pos = header_data.find("Content-Length:");
                        if (pos != std::string::npos) {
                            size_t start = pos + 15;
                            while (start < header_data.length() && header_data[start] == ' ') start++;
                            size_t end = start;
                            while (end < header_data.length() && isdigit(header_data[end])) end++;
                            if (end > start) {
                                s_ota_context->content_length = atoi(header_data.substr(start, end - start).c_str());
                                ESP_LOGI(TAG, "固件大小: %d 字节", s_ota_context->content_length);
                            }
                        }
                    }

                    xEventGroupSetBits(s_ota_context->event_group, OTA_EVENT_HEADER_RECEIVED);
                } else {
                    ESP_LOGE(TAG, "HTTP 请求失败，状态码: %d", code);
                    s_ota_context->download_error = true;
                    xEventGroupSetBits(s_ota_context->event_group, OTA_EVENT_ERROR);
                }
            }
        }
        // 处理 +MHTTPURC: "content"
        else if (arguments[0].type == AtArgumentValue::Type::String &&
                 arguments[0].string_value == "content") {

            // +MHTTPURC: "content",<httpid>,<content_len>,<sum_len>,<cur_len>,<data>
            if (arguments.size() >= 6) {
                int httpid = arguments[1].int_value;
                int content_len = arguments[2].int_value;
                int sum_len = arguments[3].int_value;
                int cur_len = arguments[4].int_value;

                if (httpid == s_ota_context->http_id) {
                    int packet_count = ++s_ota_context->packet_count;

                    // 提取数据
                    if (arguments[5].type == AtArgumentValue::Type::String) {
                        const std::string& hex_data = arguments[5].string_value;

                        if (!hex_data.empty() && cur_len > 0) {
                            // 解码 HEX 数据为二进制数据
                            // ML307 使用 HEX 编码传输数据以避免二进制数据中的特殊字符干扰 AT 命令解析
                            std::string binary_data;
                            s_ota_context->at_uart->DecodeHexAppend(binary_data, hex_data.c_str(), hex_data.length());

                            // 验证解码后的数据长度
                            if (binary_data.length() != (size_t)cur_len) {
                                ESP_LOGE(TAG, "数据包 #%d: 解码后长度不匹配！期望 %d，实际 %d",
                                        packet_count, cur_len, binary_data.length());
                                s_ota_context->download_error = true;
                                xEventGroupSetBits(s_ota_context->event_group, OTA_EVENT_ERROR);
                                return;
                            }

                            // 写入 OTA 分区
                            esp_err_t err = esp_ota_write(s_ota_context->ota_handle,
                                                          binary_data.data(),
                                                          binary_data.length());
                            if (err != ESP_OK) {
                                ESP_LOGE(TAG, "esp_ota_write 失败: %s", esp_err_to_name(err));
                                s_ota_context->download_error = true;
                                xEventGroupSetBits(s_ota_context->event_group, OTA_EVENT_ERROR);
                            } else {
                                if (s_ota_md5[0] && mbedtls_md5_update(&s_ota_context->md5_context,
                                        (const unsigned char *)binary_data.data(), binary_data.length()) != 0) {
                                    ESP_LOGE(TAG, "MD5 计算失败");
                                    s_ota_context->download_error = true;
                                    xEventGroupSetBits(s_ota_context->event_group, OTA_EVENT_ERROR);
                                    return;
                                }
                                s_ota_context->total_received += binary_data.length();

                                // 每接收 100KB 打印一次进度
                                int current_progress = s_ota_context->total_received / (100 * 1024);
                                if (current_progress > s_ota_context->last_progress) {
                                    s_ota_context->last_progress = current_progress;
                                    if (s_ota_context->content_length > 0) {
                                        ESP_LOGI(TAG, "OTA 进度: %d/%d 字节 (%.1f%%)",
                                                s_ota_context->total_received,
                                                s_ota_context->content_length,
                                                (float)s_ota_context->total_received * 100 / s_ota_context->content_length);
                                    } else {
                                        ESP_LOGI(TAG, "OTA 进度: %d 字节", s_ota_context->total_received);
                                    }
                                }
                            }
                        }

                        // 改进的下载完成判断逻辑
                        // 1. cur_len == 0 表示这是最后一个数据包（chunked 模式或普通模式的结束标志）
                        // 2. 如果知道 content_length，则验证 sum_len 是否达到预期大小
                        bool is_complete = false;

                        if (cur_len == 0) {
                            // cur_len == 0 是明确的结束信号
                            ESP_LOGI(TAG, "收到结束信号 (cur_len=0), packet_count=%d", packet_count);
                            is_complete = true;
                        } else if (content_len > 0 && sum_len >= content_len) {
                            // sum_len 达到了 content_len，也认为完成
                            ESP_LOGI(TAG, "sum_len (%d) 达到 content_len (%d), packet_count=%d",
                                    sum_len, content_len, packet_count);
                            is_complete = true;
                        }

                        if (is_complete) {
                            ESP_LOGI(TAG, "固件下载完成！");
                            ESP_LOGI(TAG, "  - 数据包总数: %d", packet_count);
                            ESP_LOGI(TAG, "  - 总共接收: %d 字节", s_ota_context->total_received);
                            ESP_LOGI(TAG, "  - Content-Length: %d 字节", s_ota_context->content_length);
                            ESP_LOGI(TAG, "  - sum_len: %d, content_len: %d", sum_len, content_len);

                            // 验证下载完整性
                            if (s_ota_context->content_length > 0) {
                                if (s_ota_context->total_received < s_ota_context->content_length) {
                                    ESP_LOGW(TAG, "警告：接收字节数 (%d) 小于 Content-Length (%d)，可能数据不完整！",
                                            s_ota_context->total_received, s_ota_context->content_length);
                                }
                            }

                            s_ota_context->download_complete = true;
                            xEventGroupSetBits(s_ota_context->event_group, OTA_EVENT_DOWNLOAD_COMPLETE);
                        }
                    }
                }
            }
        }
        // 处理 +MHTTPURC: "err"
        else if (arguments[0].type == AtArgumentValue::Type::String &&
                 arguments[0].string_value == "err") {

            // +MHTTPURC: "err",<httpid>,<error_code>
            if (arguments.size() >= 3) {
                int httpid = arguments[1].int_value;
                int error_code = arguments[2].int_value;

                if (httpid == s_ota_context->http_id) {
                    ESP_LOGE(TAG, "HTTP 下载错误，错误码: %d", error_code);
                    s_ota_context->download_error = true;
                    xEventGroupSetBits(s_ota_context->event_group, OTA_EVENT_ERROR);
                }
            }
        }
    }
}

// OTA 任务：边下载边写入 OTA 分区
static void ota_task(void *param)
{
    AtModem* modem = Network4g::GetModemInstance();
    if (!modem) {
        ESP_LOGW(TAG, "Modem 实例未找到");
        s_ota_in_progress = false;
        vTaskDelete(NULL);
        return;
    }

    // 检查网络状态
    if (!modem->network_ready()) {
        ESP_LOGE(TAG, "网络未就绪，无法进行 OTA 升级");
        s_ota_in_progress = false;
        vTaskDelete(NULL);
        return;
    }

    ESP_LOGI(TAG, "开始 OTA 升级，URL: %s", s_ota_url);
    ESP_LOGI(TAG, "当前固件版本: %d", FIRMWARE_VERSION);

    // 获取 AtUart 实例
    auto at_uart = modem->GetAtUart();
    if (!at_uart) {
        ESP_LOGE(TAG, "无法获取 AtUart 实例");
        s_ota_in_progress = false;
        vTaskDelete(NULL);
        return;
    }

    char at_cmd[512];
    bool success = false;

    // 创建 OTA 上下文
    s_ota_context = new (std::nothrow) OtaContext{};
    if (!s_ota_context) {
        ESP_LOGE(TAG, "内存分配失败");
        s_ota_in_progress = false;
        vTaskDelete(NULL);
        return;
    }

    mbedtls_md5_init(&s_ota_context->md5_context);
    s_ota_context->at_uart = at_uart;  // 保存 AtUart 指针用于 HEX 解码
    s_ota_context->data_semaphore = xSemaphoreCreateBinary();
    s_ota_context->event_group = xEventGroupCreate();

    if (!s_ota_context->data_semaphore || !s_ota_context->event_group) {
        ESP_LOGE(TAG, "创建同步对象失败");
        if (s_ota_context->data_semaphore) {
            vSemaphoreDelete(s_ota_context->data_semaphore);
        }
        if (s_ota_context->event_group) {
            vEventGroupDelete(s_ota_context->event_group);
        }
        delete s_ota_context;
        s_ota_context = nullptr;
        s_ota_in_progress = false;
        vTaskDelete(NULL);
        return;
    }

    // 注册 URC 回调
    s_ota_context->urc_iterator = at_uart->RegisterUrcCallback(http_urc_callback);

    // 步骤 1: 创建 HTTP 实例
    ESP_LOGI(TAG, "步骤 1: 创建 HTTP 实例");

    // 解析 URL，提取 host 和 port
    std::string url_str(s_ota_url);
    std::string host_with_port;

    // 查找协议结束位置
    size_t protocol_end = url_str.find("://");
    if (protocol_end != std::string::npos) {
        // 查找路径开始位置
        size_t path_start = url_str.find('/', protocol_end + 3);
        if (path_start != std::string::npos) {
            // 提取 host:port 部分
            host_with_port = url_str.substr(0, path_start);
        } else {
            // 没有路径，整个 URL 就是 host
            host_with_port = url_str;
        }
    } else {
        ESP_LOGE(TAG, "URL 格式错误: %s", s_ota_url);
        goto cleanup;
    }

    ESP_LOGI(TAG, "HTTP Host: %s", host_with_port.c_str());

    snprintf(at_cmd, sizeof(at_cmd), "AT+MHTTPCREATE=\"%s\"", host_with_port.c_str());
    ESP_LOGI(TAG, "发送命令: %s", at_cmd);

    // 发送命令
    if (!at_uart->SendCommand(at_cmd, 10000)) {
        ESP_LOGE(TAG, "发送 AT 命令失败");
        goto cleanup;
    }

    // 等待 URC 回调设置 HTTP 创建完成事件
    ESP_LOGI(TAG, "等待 HTTP 实例创建完成...");
    {
        auto bits = xEventGroupWaitBits(s_ota_context->event_group,
                                        OTA_EVENT_HTTP_CREATED,
                                        pdTRUE,
                                        pdFALSE,
                                        pdMS_TO_TICKS(10000));  // 10 秒超时

        if (!(bits & OTA_EVENT_HTTP_CREATED)) {
            ESP_LOGE(TAG, "等待 HTTP 实例创建超时");
            goto cleanup;
        }

        if (!s_ota_context->http_created) {
            ESP_LOGE(TAG, "HTTP 实例创建失败");
            goto cleanup;
        }

        ESP_LOGI(TAG, "HTTP 实例创建成功，ID: %d", s_ota_context->http_id);
    }

    // 步骤 2: 配置 HTTP 参数
    ESP_LOGI(TAG, "步骤 2: 配置 HTTP 参数");

    // ML307C returns CME 655 on an HTTPS request unless SSL is enabled on
    // this HTTP instance. Use the same SSL context as the regular HTTP client.
    if (url_str.compare(0, 8, "https://") == 0) {
        snprintf(at_cmd, sizeof(at_cmd), "AT+MHTTPCFG=\"ssl\",%d,1,0", s_ota_context->http_id);
        if (!at_uart->SendCommand(at_cmd, 1000)) {
            ESP_LOGE(TAG, "无法为 OTA 下载启用 HTTPS");
            goto cleanup;
        }
    }

    // 设置为非缓存模式（实时接收数据）
    snprintf(at_cmd, sizeof(at_cmd), "AT+MHTTPCFG=\"cached\",%d,0", s_ota_context->http_id);
    at_uart->SendCommand(at_cmd, 1000);
    vTaskDelay(pdMS_TO_TICKS(200));

    // 设置编码模式为原始数据（0=ASCII原始数据，1=HEX，2=转义字符）
    // input_format=0, output_format=0 表示输入输出都是原始数据
    snprintf(at_cmd, sizeof(at_cmd), "AT+MHTTPCFG=\"encoding\",%d,0,0", s_ota_context->http_id);
    at_uart->SendCommand(at_cmd, 1000);
    vTaskDelay(pdMS_TO_TICKS(200));
    ESP_LOGI(TAG, "设置编码模式为原始数据（临时）");

    // ML307C documents 0..1024 bytes. HEX doubles UART traffic; leave time between
    // reports for the receive task to decode and write flash. This HTTP instance is OTA-only.
    snprintf(at_cmd, sizeof(at_cmd), "AT+MHTTPCFG=\"fragment\",%d,512,25", s_ota_context->http_id);
    if (!at_uart->SendCommand(at_cmd, 1000)) {
        ESP_LOGE(TAG, "模组未接受 OTA 分包流控，停止本次升级");
        goto cleanup;
    }
    ESP_LOGI(TAG, "OTA 分包上限 512 字节，间隔 25ms");

    // 设置超时时间
    snprintf(at_cmd, sizeof(at_cmd), "AT+MHTTPCFG=\"timeout\",%d,60,0", s_ota_context->http_id);
    at_uart->SendCommand(at_cmd, 1000);
    vTaskDelay(pdMS_TO_TICKS(200));

    // 重新设置为 HEX 编码模式（用于接收数据）
    // 这样可以避免二进制数据中的特殊字符干扰 AT 命令解析
    snprintf(at_cmd, sizeof(at_cmd), "AT+MHTTPCFG=\"encoding\",%d,1,1", s_ota_context->http_id);
    at_uart->SendCommand(at_cmd, 1000);
    vTaskDelay(pdMS_TO_TICKS(200));
    ESP_LOGI(TAG, "设置编码模式为 HEX（用于接收数据） ");

    // 步骤 3: 初始化 OTA 分区
    ESP_LOGI(TAG, "步骤 3: 初始化 OTA 分区");

    s_ota_context->update_partition = esp_ota_get_next_update_partition(NULL);
    if (!s_ota_context->update_partition) {
        ESP_LOGE(TAG, "无法获取 OTA 更新分区");
        goto cleanup;
    }

    ESP_LOGI(TAG, "OTA 更新分区: %s, 偏移: 0x%lx, 大小: %lu",
             s_ota_context->update_partition->label,
             s_ota_context->update_partition->address,
             s_ota_context->update_partition->size);

    {
        esp_err_t err = esp_ota_begin(s_ota_context->update_partition, OTA_SIZE_UNKNOWN,
                                       &s_ota_context->ota_handle);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "esp_ota_begin 失败: %s", esp_err_to_name(err));
            goto cleanup;
        }
        s_ota_context->ota_open = true;
        if (s_ota_md5[0] && mbedtls_md5_starts(&s_ota_context->md5_context) != 0) {
            ESP_LOGE(TAG, "无法初始化 MD5 校验");
            goto cleanup;
        }
    }

    // 步骤 4: 发送 GET 请求开始下载
    ESP_LOGI(TAG, "步骤 4: 发送 GET 请求");

    // 解析 URL 获取 path
    {
        std::string url_str(s_ota_url);
        std::string path = "/";

        // 查找第三个斜杠后的内容作为 path
        size_t protocol_end = url_str.find("://");
        if (protocol_end != std::string::npos) {
            size_t path_start = url_str.find('/', protocol_end + 3);
            if (path_start != std::string::npos) {
                path = url_str.substr(path_start);
            }
        }

        ESP_LOGI(TAG, "请求路径: %s", path.c_str());

        // 由于设置了 encoding=1,1，path 需要进行 HEX 编码
        std::string hex_path = at_uart->EncodeHex(path);

        // 发送 GET 请求（method=1 表示 GET）
        snprintf(at_cmd, sizeof(at_cmd), "AT+MHTTPREQUEST=%d,1,0,%s",
                 s_ota_context->http_id, hex_path.c_str());
        if (!at_uart->SendCommand(at_cmd, 10000)) {
            ESP_LOGE(TAG, "模组未接受固件下载请求");
            goto cleanup;
        }
    }

    // 步骤 5: 等待下载完成
    ESP_LOGI(TAG, "步骤 5: 等待固件下载完成");

    // 等待 header
    {
        auto bits = xEventGroupWaitBits(s_ota_context->event_group,
                                        OTA_EVENT_HEADER_RECEIVED | OTA_EVENT_ERROR,
                                        pdTRUE,
                                        pdFALSE,
                                        pdMS_TO_TICKS(30000));  // 30 秒超时

        if (bits & OTA_EVENT_ERROR) {
            ESP_LOGE(TAG, "HTTP 请求出错");
            goto cleanup;
        }

        if (!(bits & OTA_EVENT_HEADER_RECEIVED)) {
            ESP_LOGE(TAG, "等待 HTTP 响应头超时");
            goto cleanup;
        }

        if (!s_ota_context->header_received) {
            ESP_LOGE(TAG, "HTTP 请求失败");
            goto cleanup;
        }
    }

    // 等待下载完成（最多 20 分钟），允许低速传输
    {
        auto bits = xEventGroupWaitBits(s_ota_context->event_group,
                                        OTA_EVENT_DOWNLOAD_COMPLETE | OTA_EVENT_ERROR,
                                        pdTRUE,
                                        pdFALSE,
                                        pdMS_TO_TICKS(1200000));

        if (bits & OTA_EVENT_ERROR) {
            ESP_LOGE(TAG, "固件下载出错");
            goto cleanup;
        }

        if (!(bits & OTA_EVENT_DOWNLOAD_COMPLETE)) {
            ESP_LOGE(TAG, "固件下载超时");
            goto cleanup;
        }

        if (!s_ota_context->download_complete) {
            ESP_LOGE(TAG, "固件下载失败");
            goto cleanup;
        }
    }

    ESP_LOGI(TAG, "固件下载完成，总共接收: %d 字节", s_ota_context->total_received);

    // 检查下载大小是否与 Content-Length 匹配
    if (s_ota_context->content_length > 0) {
        if (s_ota_context->total_received != s_ota_context->content_length) {
            ESP_LOGE(TAG, "错误：下载大小不匹配！");
            ESP_LOGE(TAG, "期望: %d 字节, 实际: %d 字节",
                     s_ota_context->content_length, s_ota_context->total_received);
            ESP_LOGE(TAG, "固件可能不完整，终止 OTA 升级");
            goto cleanup;
        } else {
            ESP_LOGI(TAG, "下载大小验证通过：%d 字节", s_ota_context->total_received);
        }
    } else {
        ESP_LOGW(TAG, "警告：无法获取 Content-Length，跳过大小验证");
    }

    // 步骤 6: 验证固件
    ESP_LOGI(TAG, "步骤 6: 验证固件");

    if (s_ota_md5[0]) {
        unsigned char digest[16];
        char actual_md5[33];
        if (mbedtls_md5_finish(&s_ota_context->md5_context, digest) != 0) {
            ESP_LOGE(TAG, "MD5 计算失败，终止升级");
            goto cleanup;
        }
        for (size_t i = 0; i < sizeof(digest); i++) {
            snprintf(actual_md5 + i * 2, 3, "%02x", digest[i]);
        }
        if (strcmp(actual_md5, s_ota_md5) != 0) {
            ESP_LOGE(TAG, "固件 MD5 不匹配，终止升级");
            goto cleanup;
        }
        ESP_LOGI(TAG, "固件 MD5 校验通过");
    }

    // 获取当前运行分区信息
    {
        const esp_partition_t* running = esp_ota_get_running_partition();
        esp_app_desc_t running_app_info;
        if (esp_ota_get_partition_description(running, &running_app_info) == ESP_OK) {
            ESP_LOGI(TAG, "当前固件版本: %s", running_app_info.version);
            ESP_LOGI(TAG, "当前固件项目: %s", running_app_info.project_name);
            ESP_LOGI(TAG, "当前固件编译时间: %s %s", running_app_info.date, running_app_info.time);
        }
    }

    // 步骤 7: 完成 OTA 写入
    ESP_LOGI(TAG, "步骤 7: 完成 OTA 写入");
    ESP_LOGI(TAG, "正在验证固件，这可能需要几十秒时间...");

    {
        // 在固件验证期间，临时从看门狗中删除当前任务
        // 因为 SHA256 计算可能需要很长时间（对于 2.64MB 固件可能需要 30-60 秒）
        TaskHandle_t current_task = xTaskGetCurrentTaskHandle();
        esp_err_t wdt_err = esp_task_wdt_delete(current_task);
        if (wdt_err == ESP_OK) {
            ESP_LOGI(TAG, "已临时禁用看门狗");
        } else {
            ESP_LOGW(TAG, "无法禁用看门狗: %s (任务可能未注册)", esp_err_to_name(wdt_err));
        }

        esp_err_t err = esp_ota_end(s_ota_context->ota_handle);
        // esp_ota_end releases the OTA handle even when validation fails.
        s_ota_context->ota_open = false;

        // 验证完成后，重新添加到看门狗（如果之前成功删除）
        if (wdt_err == ESP_OK) {
            esp_task_wdt_add(current_task);
            ESP_LOGI(TAG, "已重新启用看门狗");
        }

        if (err != ESP_OK) {
            if (err == ESP_ERR_OTA_VALIDATE_FAILED) {
                ESP_LOGE(TAG, "固件验证失败！");
                ESP_LOGE(TAG, "可能的原因：");
                ESP_LOGE(TAG, "1. 固件文件损坏");
                ESP_LOGE(TAG, "2. 固件与硬件版本不匹配");
                ESP_LOGE(TAG, "3. 固件不是为当前芯片编译的");

                // 尝试获取新固件的信息
                esp_app_desc_t new_app_info;
                if (esp_ota_get_partition_description(s_ota_context->update_partition, &new_app_info) == ESP_OK) {
                    ESP_LOGI(TAG, "新固件版本: %s", new_app_info.version);
                    ESP_LOGI(TAG, "新固件项目: %s", new_app_info.project_name);
                    ESP_LOGI(TAG, "新固件编译时间: %s %s", new_app_info.date, new_app_info.time);
                } else {
                    ESP_LOGE(TAG, "无法读取新固件信息，固件可能已损坏");
                }
            } else {
                ESP_LOGE(TAG, "esp_ota_end 失败: %s", esp_err_to_name(err));
            }
            goto cleanup;
        }
    }

    // 步骤 8: 设置启动分区
    ESP_LOGI(TAG, "步骤 8: 设置启动分区");

    {
        esp_err_t err = esp_ota_set_boot_partition(s_ota_context->update_partition);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "esp_ota_set_boot_partition 失败: %s", esp_err_to_name(err));
            goto cleanup;
        }
    }

    success = true;
    ESP_LOGI(TAG, "OTA 升级成功！");

cleanup:
    // 清理资源
    if (s_ota_context) {
        // 删除 HTTP 实例
        if (s_ota_context->http_id >= 0) {
            snprintf(at_cmd, sizeof(at_cmd), "AT+MHTTPDEL=%d", s_ota_context->http_id);
            at_uart->SendCommand(at_cmd, 1000);
        }

        // 注销 URC 回调
        at_uart->UnregisterUrcCallback(s_ota_context->urc_iterator);

        if (s_ota_context->ota_open) {
            esp_ota_abort(s_ota_context->ota_handle);
        }

        // 删除同步对象
        if (s_ota_context->data_semaphore) {
            vSemaphoreDelete(s_ota_context->data_semaphore);
        }
        if (s_ota_context->event_group) {
            vEventGroupDelete(s_ota_context->event_group);
        }

        delete s_ota_context;
        s_ota_context = nullptr;
    }

    if (success) {
        ESP_LOGI(TAG, "准备重启系统...");
        vTaskDelay(pdMS_TO_TICKS(2000));
        esp_restart();
    } else {
        s_ota_in_progress = false;
        ESP_LOGE(TAG, "OTA 升级失败");
    }

    vTaskDelete(NULL);
}

#endif

void ota_start_upgrade(const char* url, const char* md5)
{
    if (!url || strlen(url) >= sizeof(s_ota_url) ||
        (strncmp(url, "http://", 7) != 0 && strncmp(url, "https://", 8) != 0) ||
        strpbrk(url, "\"\r\n")) {
        ESP_LOGW(TAG, "OTA URL 无效");
        return;
    }
    if (md5 && md5[0]) {
        if (strlen(md5) != 32) {
            ESP_LOGW(TAG, "MD5 应为 32 位十六进制字符串");
            return;
        }
        for (size_t i = 0; i < 32; i++) {
            if (!isxdigit((unsigned char)md5[i])) {
                ESP_LOGW(TAG, "MD5 包含无效字符");
                return;
            }
        }
    }
    voice_call_lock();
    if (webrtc_get_call_state() != CALL_STATE_IDLE) {
        ESP_LOGW(TAG, "通话尚未结束，忽略 OTA 升级");
        voice_call_unlock();
        return;
    }
    bool expected = false;
    if (!s_ota_in_progress.compare_exchange_strong(expected, true)) {
        ESP_LOGW(TAG, "OTA already in progress");
        voice_call_unlock();
        return;
    }

    strncpy(s_ota_url, url, sizeof(s_ota_url) - 1);
    s_ota_url[sizeof(s_ota_url) - 1] = '\0';

    s_ota_md5[0] = '\0';
    if (md5 && md5[0]) {
        for (size_t i = 0; i < 32; i++) {
            s_ota_md5[i] = (char)tolower((unsigned char)md5[i]);
        }
        s_ota_md5[32] = '\0';
    }

    if (xTaskCreate(ota_task, "ota_task", 8192, NULL, 5, NULL) != pdPASS) {
        s_ota_in_progress = false;
        ESP_LOGE(TAG, "无法创建 OTA 任务");
    }
    voice_call_unlock();
}

bool ota_is_in_progress(void)
{
    return s_ota_in_progress.load();
}
