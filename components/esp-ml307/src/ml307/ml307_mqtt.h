#ifndef ML307_MQTT_H
#define ML307_MQTT_H

#include "mqtt.h"

#include "at_uart.h"
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <freertos/event_groups.h>
#include <string>
#include <functional>

#define MQTT_CONNECT_TIMEOUT_MS 10000

#define MQTT_INITIALIZED_EVENT BIT0
#define MQTT_CONNECTED_EVENT BIT1
#define MQTT_DISCONNECTED_EVENT BIT2

class Ml307Mqtt : public Mqtt {
public:
    Ml307Mqtt(std::shared_ptr<AtUart> at_uart, int mqtt_id);
    ~Ml307Mqtt();

    bool Connect(const std::string broker_address, int broker_port, const std::string client_id, const std::string username, const std::string password);
    void Disconnect();
    bool Publish(const std::string topic, const std::string payload, int qos = 0);
    bool Subscribe(const std::string topic, int qos = 0);
    bool Unsubscribe(const std::string topic);
    bool IsConnected();
    void RequirePlatformTls() override { platform_tls_ = true; }
    int GetLastError() override;
    void OnConnected(std::function<void()> callback) override;
    void OnDisconnected(std::function<void()> callback) override;
    void OnMessage(std::function<void(const std::string&, const std::string&)> callback) override;
    void OnMessageWithFragments(FragmentedMessageCallback callback) override;
    void OnError(std::function<void(const std::string&)> callback) override;

private:
    std::shared_ptr<AtUart> at_uart_;
    int mqtt_id_;
    std::atomic<bool> connected_{false};
    EventGroupHandle_t event_group_handle_;
    std::string message_payload_;
    FragmentOffsets message_fragment_offsets_;
    FragmentedMessageCallback on_fragmented_message_callback_;
    std::string message_topic_;
    int message_id_ = 0;
    size_t message_length_ = 0;
    std::atomic<int> last_error_{0};
    bool platform_tls_ = false;
    std::mutex callback_mutex_;

    std::list<UrcCallback>::iterator urc_callback_it_;

    std::string ErrorToString(int error_code);
    bool QueryConnectionState();
    void HandleUrc(const std::string& command, const std::vector<AtArgumentValue>& arguments);
};

#endif
