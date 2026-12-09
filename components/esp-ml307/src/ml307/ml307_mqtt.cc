#include "ml307_mqtt.h"
#include <algorithm>
#include <esp_log.h>

static const char *TAG = "Ml307Mqtt";
static constexpr size_t kMaxFragmentOffsets = 32;

Ml307Mqtt::Ml307Mqtt(std::shared_ptr<AtUart> at_uart, int mqtt_id) : at_uart_(at_uart), mqtt_id_(mqtt_id) {
    event_group_handle_ = xEventGroupCreate();

    urc_callback_it_ = at_uart_->RegisterUrcCallback([this](const std::string& command, const std::vector<AtArgumentValue>& arguments) {
        HandleUrc(command, arguments);
    });
}

void Ml307Mqtt::HandleUrc(const std::string& command, const std::vector<AtArgumentValue>& arguments) {
        using Type = AtArgumentValue::Type;
        if (command == "FIFO_OVERFLOW") {
            message_payload_.clear();
            return;
        }
        if (command != "MQTTURC" && command != "MQTTSTATE" && command != "MATREADY") return;
        // Callbacks may be installed concurrently with UART reception. Copy
        // them under a separate mutex; invoke outside it. They must not issue
        // AT commands on this receiver (AtUart still holds its callback lock).
        std::function<void()> connected_callback, disconnected_callback;
        FragmentedMessageCallback message_callback;
        std::function<void(const std::string&)> error_callback;
        {
            std::lock_guard<std::mutex> lock(callback_mutex_);
            connected_callback = on_connected_callback_;
            disconnected_callback = on_disconnected_callback_;
            message_callback = on_fragmented_message_callback_;
            error_callback = on_error_callback_;
        }
        if (command == "MATREADY") {
            message_payload_.clear();
            if (connected_.exchange(false) && disconnected_callback) disconnected_callback();
            xEventGroupClearBits(event_group_handle_, MQTT_CONNECTED_EVENT | MQTT_INITIALIZED_EVENT);
            xEventGroupSetBits(event_group_handle_, MQTT_DISCONNECTED_EVENT);
        } else if (command == "MQTTURC" && arguments.size() >= 2 && arguments[1].type == Type::Int) {
            if (arguments[1].int_value == mqtt_id_) {
                auto type = arguments[0].string_value;
                if (type == "conn" && arguments.size() >= 3 && arguments[2].type == Type::Int) {
                    message_payload_.clear();
                    int error_code = arguments[2].int_value;
                    last_error_ = error_code;  // Store error code
                    if (error_code == 0) {
                        if (!connected_.exchange(true)) {
                            if (connected_callback) {
                                connected_callback();
                            }
                        }
                        xEventGroupSetBits(event_group_handle_, MQTT_CONNECTED_EVENT);
                    } else {
                        if (connected_.exchange(false)) {
                            if (disconnected_callback) {
                                disconnected_callback();
                            }
                        }
                        xEventGroupSetBits(event_group_handle_, MQTT_DISCONNECTED_EVENT);
                    }
                    if (error_code == 5 || error_code == 6) {
                        auto error_message = ErrorToString(error_code);
                        ESP_LOGW(TAG, "MQTT error occurred: %s", error_message.c_str());
                        if (error_callback) {
                            error_callback(error_message);
                        }
                    }
                } else if (type == "suback") {
                } else if (type == "drop") {
                    message_payload_.clear();
                } else if (type == "publish") {
                    if (arguments.size() != 7 || arguments[2].type != Type::Int ||
                        arguments[3].type != Type::String || arguments[4].type != Type::Int ||
                        arguments[5].type != Type::Int) {
                        message_payload_.clear();
                        return;
                    }
                    const auto &topic = arguments[3].string_value;
                    const int mid = arguments[2].int_value;
                    const int total = arguments[4].int_value;
                    const int length = arguments[5].int_value;
                    const auto &hex = arguments[6].string_value;
                    if (mid < 0 || mid > 65535 || total < 0 || total > 65536 || length < 0 ||
                        length > total || (length == 0 && total != 0) ||
                        hex.size() != 2 * static_cast<size_t>(length) ||
                        !std::all_of(hex.begin(), hex.end(), [](char c) {
                            return (c >= '0' && c <= '9') || (c >= 'A' && c <= 'F') || (c >= 'a' && c <= 'f');
                        })) {
                        message_payload_.clear();
                        ESP_LOGW(TAG, "Discarded invalid MQTT publish fragment (mid=%d total=%d length=%d)", mid, total, length);
                        return;
                    }
                    if (total == length) {
                        if (message_callback) {
                            message_callback(topic, at_uart_->DecodeHex(hex), {});
                        }
                    } else {
                        if (message_payload_.empty() || message_id_ != mid || message_topic_ != topic ||
                            message_length_ != static_cast<size_t>(total)) {
                            message_payload_.clear();
                            message_fragment_offsets_.clear();
                            message_topic_ = topic;
                            message_id_ = mid;
                            message_length_ = total;
                        }
                        if (message_payload_.size() + length > message_length_) {
                            message_payload_.clear();
                            ESP_LOGW(TAG, "Discarded oversized MQTT publish assembly (mid=%d total=%d)", mid, total);
                            return;
                        }
                        if (message_fragment_offsets_.size() < kMaxFragmentOffsets) {
                            message_fragment_offsets_.push_back(message_payload_.size());
                        }
                        message_payload_.append(at_uart_->DecodeHex(hex));
                        if (message_payload_.size() == message_length_) {
                            // If the boundary limit was reached, pass the body as
                            // usual but do not offer a partial list for recovery.
                            static const FragmentOffsets unknown;
                            if (message_callback) {
                                message_callback(topic, message_payload_, message_fragment_offsets_.size() < kMaxFragmentOffsets
                                    ? message_fragment_offsets_ : unknown);
                            }
                            message_payload_.clear();
                        }
                    }
                } else {
                    ESP_LOGI(TAG, "unhandled MQTT event: %s", type.c_str());
                }
            }
        } else if (command == "MQTTSTATE" && arguments.size() == 1 && arguments[0].type == Type::Int) {
            connected_ = arguments[0].int_value == 2;
            xEventGroupSetBits(event_group_handle_, MQTT_INITIALIZED_EVENT);
        }
}

Ml307Mqtt::~Ml307Mqtt() {
    at_uart_->UnregisterUrcCallback(urc_callback_it_);
    vEventGroupDelete(event_group_handle_);
}

bool Ml307Mqtt::Connect(const std::string broker_address, int broker_port, const std::string client_id, const std::string username, const std::string password) {
    EventBits_t bits;
    if (!QueryConnectionState()) {
        return false;
    }
    if (IsConnected()) {
        // 断开之前的连接
        xEventGroupClearBits(event_group_handle_, MQTT_DISCONNECTED_EVENT);
        Disconnect();
        bits = xEventGroupWaitBits(event_group_handle_, MQTT_DISCONNECTED_EVENT, pdTRUE, pdFALSE, pdMS_TO_TICKS(MQTT_CONNECT_TIMEOUT_MS));
        if (!(bits & MQTT_DISCONNECTED_EVENT)) {
            ESP_LOGE(TAG, "Failed to disconnect from previous connection");
            return false;
        }
    }

    const auto id = std::to_string(mqtt_id_);
    if (!at_uart_->SendCommand("AT+MQTTCFG=\"reconn\"," + id + ",0,20,0")) {
        ESP_LOGW(TAG, "Modem retry configuration not supported");
        if (platform_tls_) return false;
    }
    if (platform_tls_) {
        if (broker_port != 8883 ||
            !at_uart_->SendCommand("AT+MSSLCFG=\"auth\",1,1") ||
            !at_uart_->SendCommand("AT+MSSLCFG=\"cert\",1,\"voice-ca.pem\"") ||
            !at_uart_->SendCommand("AT+MSSLCFG=\"version\",1,3") ||
            !at_uart_->SendCommand("AT+MSSLCFG=\"ignorestamp\",1,0") ||
            !at_uart_->SendCommand("AT+MSSLCFG=\"negotime\",1,10") ||
            !at_uart_->SendCommand("AT+MQTTCFG=\"ssl\"," + id + ",1,1")) {
            ESP_LOGE(TAG, "Managed MQTT TLS configuration failed");
            return false;
        }
    } else if (broker_port == 8883) {
        if (!at_uart_->SendCommand(std::string("AT+MQTTCFG=\"ssl\",") + std::to_string(mqtt_id_) + ",1")) {
            ESP_LOGE(TAG, "Failed to set MQTT to use SSL");
            return false;
        }
    }

    // Set clean session
    if (!at_uart_->SendCommand(std::string("AT+MQTTCFG=\"clean\",") + std::to_string(mqtt_id_) + ",1")) {
        ESP_LOGE(TAG, "Failed to set MQTT clean session");
        return false;
    }

    // Set keep alive and ping interval both to the same value
    if (!at_uart_->SendCommand(std::string("AT+MQTTCFG=\"keepalive\",") + std::to_string(mqtt_id_) + "," + std::to_string(keep_alive_seconds_))) {
        ESP_LOGE(TAG, "Failed to set MQTT keepalive interval");
        return false;
    }
    if (!at_uart_->SendCommand(std::string("AT+MQTTCFG=\"pingreq\",") + std::to_string(mqtt_id_) + "," + std::to_string(keep_alive_seconds_))) {
        ESP_LOGE(TAG, "Failed to set MQTT ping interval");
        return false;
    }

    // Set HEX encoding (ASCII for sending, HEX for receiving)
    if (!at_uart_->SendCommand("AT+MQTTCFG=\"encoding\"," + std::to_string(mqtt_id_) + ",0,1")) {
        ESP_LOGE(TAG, "Failed to set MQTT to use HEX encoding");
        return false;
    }

    xEventGroupClearBits(event_group_handle_, MQTT_CONNECTED_EVENT | MQTT_DISCONNECTED_EVENT);
    // 创建MQTT连接
    std::string command = "AT+MQTTCONN=" + std::to_string(mqtt_id_) + ",\"" + broker_address + "\"," + std::to_string(broker_port) + ",\"" + client_id + "\",\"" + username + "\",\"" + password + "\"";
    if (!at_uart_->SendCommand(command)) {
        ESP_LOGE(TAG, "Failed to create MQTT connection");
        return false;
    }

    // 等待连接完成
    bits = xEventGroupWaitBits(event_group_handle_, MQTT_CONNECTED_EVENT | MQTT_DISCONNECTED_EVENT, pdTRUE, pdFALSE, pdMS_TO_TICKS(MQTT_CONNECT_TIMEOUT_MS));
    if (!(bits & MQTT_CONNECTED_EVENT)) {
        ESP_LOGE(TAG, "Failed to connect to MQTT broker");
        return false;
    }
    return true;
}

bool Ml307Mqtt::IsConnected() {
    // URCs maintain this state. A local readiness check must not occupy the
    // shared media UART or wait ten seconds on every signaling/telemetry call.
    return connected_.load();
}

bool Ml307Mqtt::QueryConnectionState() {
    xEventGroupClearBits(event_group_handle_, MQTT_INITIALIZED_EVENT);
    if (!at_uart_->SendCommand(std::string("AT+MQTTSTATE=") + std::to_string(mqtt_id_))) {
        connected_ = false;
        return false;
    }
    auto bits = xEventGroupWaitBits(event_group_handle_, MQTT_INITIALIZED_EVENT, pdTRUE, pdFALSE, pdMS_TO_TICKS(MQTT_CONNECT_TIMEOUT_MS));
    if (!(bits & MQTT_INITIALIZED_EVENT)) {
        connected_ = false;
        ESP_LOGE(TAG, "Failed to initialize MQTT connection");
        return false;
    }
    return true;
}

void Ml307Mqtt::OnConnected(std::function<void()> callback) {
    std::lock_guard<std::mutex> lock(callback_mutex_);
    on_connected_callback_ = std::move(callback);
}
void Ml307Mqtt::OnDisconnected(std::function<void()> callback) {
    std::lock_guard<std::mutex> lock(callback_mutex_);
    on_disconnected_callback_ = std::move(callback);
}
void Ml307Mqtt::OnMessage(std::function<void(const std::string&, const std::string&)> callback) {
    if (!callback) return OnMessageWithFragments({});
    OnMessageWithFragments([callback = std::move(callback)](const std::string& topic, const std::string& payload,
                                                           const FragmentOffsets&) { callback(topic, payload); });
}
void Ml307Mqtt::OnMessageWithFragments(FragmentedMessageCallback callback) {
    std::lock_guard<std::mutex> lock(callback_mutex_);
    on_fragmented_message_callback_ = std::move(callback);
}
void Ml307Mqtt::OnError(std::function<void(const std::string&)> callback) {
    std::lock_guard<std::mutex> lock(callback_mutex_);
    on_error_callback_ = std::move(callback);
}

void Ml307Mqtt::Disconnect() {
    if (!connected_) {
        return;
    }
    at_uart_->SendCommand(std::string("AT+MQTTDISC=") + std::to_string(mqtt_id_));
}

bool Ml307Mqtt::Publish(const std::string topic, const std::string payload, int qos) {
    if (!connected_) {
        return false;
    }
    // If payload size is larger than 64KB, a CME ERROR 601 will be returned.
    std::string command = "AT+MQTTPUB=" + std::to_string(mqtt_id_) + ",\"" + topic + "\",";
    command += std::to_string(qos) + ",0,0,";
    command += std::to_string(payload.size());
    return at_uart_->SendCommandWithData(command, 1000, true, payload.data(), payload.size());
}

bool Ml307Mqtt::Subscribe(const std::string topic, int qos) {
    if (!connected_) {
        return false;
    }
    std::string command = "AT+MQTTSUB=" + std::to_string(mqtt_id_) + ",\"" + topic + "\"," + std::to_string(qos);
    return at_uart_->SendCommand(command);
}

bool Ml307Mqtt::Unsubscribe(const std::string topic) {
    if (!connected_) {
        return false;
    }
    std::string command = "AT+MQTTUNSUB=" + std::to_string(mqtt_id_) + ",\"" + topic + "\"";
    return at_uart_->SendCommand(command);
}

std::string Ml307Mqtt::ErrorToString(int error_code) {
    switch (error_code) {
        case 0:
            return "Connected";
        case 1:
            return "Reconnecting";
        case 2:
            return "Disconnected: User initiated";
        case 3:
            return "Disconnected: Rejected (protocol version, identifier, username or password error)";
        case 4:
            return "Disconnected: Server disconnected";
        case 5:
            return "Disconnected: Ping timeout";
        case 6:
            return "Disconnected: Network error";
        case 255:
            return "Disconnected: Unknown error";
        default:
            return "Unknown error";
    }
}

int Ml307Mqtt::GetLastError() {
    return last_error_;
}
