#ifndef MQTT_INTERFACE_H
#define MQTT_INTERFACE_H

#include <cstddef>
#include <string>
#include <functional>
#include <vector>

class Mqtt {
public:
    using FragmentOffsets = std::vector<std::size_t>;
    using FragmentedMessageCallback = std::function<void(const std::string&, const std::string&, const FragmentOffsets&)>;
    virtual ~Mqtt() {}

    void SetKeepAlive(int keep_alive_seconds) { keep_alive_seconds_ = keep_alive_seconds; }
    virtual bool Connect(const std::string broker_address, int broker_port, const std::string client_id, const std::string username, const std::string password) = 0;
    virtual void Disconnect() = 0;
    virtual bool Publish(const std::string topic, const std::string payload, int qos = 0) = 0;
    virtual bool Subscribe(const std::string topic, int qos = 0) = 0;
    virtual bool Unsubscribe(const std::string topic) = 0;
    virtual bool IsConnected() = 0;
    virtual void RequirePlatformTls() {}

    virtual void OnConnected(std::function<void()> callback) { on_connected_callback_ = std::move(callback); }
    virtual void OnDisconnected(std::function<void()> callback) { on_disconnected_callback_ = std::move(callback); }
    virtual void OnMessage(std::function<void(const std::string& topic, const std::string& payload)> callback) { on_message_callback_ = std::move(callback); }
    // Offsets in arrival order, including zero. An empty list means there is
    // no complete set of fragment boundaries for this publication.
    virtual void OnMessageWithFragments(FragmentedMessageCallback callback) {
        if (!callback) return OnMessage({});
        OnMessage([callback = std::move(callback)](const std::string& topic, const std::string& payload) {
            callback(topic, payload, {});
        });
    }
    virtual void OnError(std::function<void(const std::string& error)> callback) { on_error_callback_ = std::move(callback); }

    // 获取最后一次错误码
    virtual int GetLastError() = 0;

protected:
    int keep_alive_seconds_ = 120;
    std::function<void(const std::string& topic, const std::string& payload)> on_message_callback_;
    std::function<void()> on_connected_callback_;
    std::function<void()> on_disconnected_callback_;
    std::function<void(const std::string& error)> on_error_callback_;
};

#endif // MQTT_INTERFACE_H
