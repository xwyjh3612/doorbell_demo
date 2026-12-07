#include "ml307_udp_socket.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "network_4g.h"
#include "at_modem.h"
#include "latest_udp_packet.h"
#include "ice_udp_inbox.h"
#ifdef VOICE_USB_MEDIA_RNDIS
#include "usb_turn_allocate.h"
#include "usb_turn_bind.h"
#include "usb_ice_peer_probe.h"
#include "udp_receive_wait.h"
#include "esp_random.h"
#endif

#include <atomic>
#include <string>
#include <map>
#include <memory>
#include <cstring>

#include <arpa/inet.h>
#include <netdb.h>
#include <freertos/FreeRTOS.h>
#include <freertos/event_groups.h>

static const char *TAG = "udp_socket";

#ifdef __cplusplus
extern "C" {
#endif

int ml307_linked = 0xDEADBEEF;

// 事件组定义
EventGroupHandle_t udp_event = NULL;
#define UDP_EVT_RX  (1 << 0)  // UDP接收事件

/* ======================= 核心结构 ======================= */

struct UdpConnection {
    LatestUdpPacket latest_packet;
    IceUdpInbox ice_packets;
#ifdef VOICE_USB_MEDIA_RNDIS
    IceUdpInbox dtls_packets;
    std::atomic<unsigned> dtls_drops{0};
    UsbTurnAllocate usb_turn_allocate;
    const udp_socket_t* usb_allocate_socket = nullptr;
    UsbTurnBind usb_turn_bind;
    UsbIcePeerProbe usb_peer_probe;
    bool usb_using_indications = false;
    IceChannelBindGate channel_bind{UsbIcePeerProbe::grace_ms};
#else
    IceChannelBindGate channel_bind;
#endif
    std::atomic<unsigned> ice_drops{0};
    unsigned oversized_rx = 0;
    unsigned unwrapped_dtls = 0;
    std::string pending_dtls;
    uint32_t pending_dtls_at = 0;

    std::string remote_ip;
    uint16_t remote_port = 0;

    std::atomic<uint32_t> last_used{0};

    // Members are destroyed in reverse order. Destroy the modem UDP first:
    // its destructor unregisters/waits for URC callbacks before latest_packet
    // and the other callback-accessed fields are destroyed.
    std::unique_ptr<Udp> udp;
};

#ifdef VOICE_USB_MEDIA_RNDIS
[[gnu::noinline]] static int send_usb_indication(Udp &udp, const std::string &data, int timeout,
                                               const TurnChannelRoute &route) {
    std::array<uint8_t, TurnChannelRoute::max_wire> wire;
    uint8_t txn[12];
    esp_fill_random(txn, sizeof(txn));
    const auto length = route.encode_indication(reinterpret_cast<const uint8_t*>(data.data()), data.size(), txn, wire);
    if (!length) return udp.Send(data, timeout);
    const int sent = udp.Send(std::string(reinterpret_cast<const char*>(wire.data()), length), timeout);
    return sent == int(length) ? int(data.size()) : -1;
}
#endif

/* ======================= UDP Manager ======================= */

class UdpManager {
public:
    static constexpr int MAX_CONN = 3;

    UdpManager() {
        // 创建事件组
        udp_event = xEventGroupCreate();
    }

    ~UdpManager() {
        if (udp_event) {
            vEventGroupDelete(udp_event);
            udp_event = NULL;
        }
    }

    UdpConnection* get(const std::string& ip, uint16_t port) {
        std::string key = ip + ":" + std::to_string(port);
        //ESP_LOGI(TAG, "get %s", key.c_str());

        auto it = conns.find(key);
        if (it != conns.end()) {
        //ESP_LOGI(TAG, "get 666");
            it->second->last_used = xTaskGetTickCount();
            return it->second.get();
        }
        //ESP_LOGI(TAG, "get 1");

        if (conns.size() >= MAX_CONN) {
        //ESP_LOGI(TAG, "get 666");
            evict_oldest();
        }
        //ESP_LOGI(TAG, "get 2");

        auto conn = std::make_unique<UdpConnection>();
        conn->remote_ip = ip;
        conn->remote_port = port;
        conn->last_used = xTaskGetTickCount();
        //ESP_LOGI(TAG, "get 3");

        AtModem *modem = Network4g::GetModemInstance();
        if (!modem) {
            ESP_LOGE(TAG, "no modem");
            return nullptr;
        }
        //ESP_LOGI(TAG, "get 4");

        int id = next_id++ % MAX_CONN;

        //ESP_LOGI(TAG, "get 4 id=%d", id);
        conn->udp = modem->CreateUdp(id);
        if (!conn->udp) {
            ESP_LOGE(TAG, "CreateUdp failed");
            return nullptr;
        }
        //ESP_LOGI(TAG, "get 5");

        /* 接收回调：设置事件标志 */
        conn->udp->OnMessage([c = conn.get()](const std::string& data) {
            if (data.empty()) return;
            if (IceUdpInbox::is_control(data)) {
                if (!c->ice_packets.enqueue(data)) {
                    c->ice_drops.fetch_add(1, std::memory_order_relaxed);
                }
#ifdef VOICE_USB_MEDIA_RNDIS
            } else if (IceUdpInbox::is_dtls_control(data)) {
                if (!c->dtls_packets.enqueue(data)) c->dtls_drops.fetch_add(1, std::memory_order_relaxed);
#endif
            } else {
                c->latest_packet.publish(data); // 语音仍然只留最新包
            }
            c->last_used = xTaskGetTickCount();

            // 设置接收事件
            if (udp_event) {
                xEventGroupSetBits(udp_event, UDP_EVT_RX);
            }
        });
        //ESP_LOGI(TAG, "get 6");

        if (!conn->udp->Connect(ip, port)) {
            ESP_LOGE(TAG, "connect %s:%u failed", ip.c_str(), port);
            return nullptr;
        }
        //ESP_LOGI(TAG, "get 7");

        auto *ret = conn.get();
        conns[key] = std::move(conn);

        //ESP_LOGI(TAG, "UDP connect %s:%u", ip.c_str(), port);
        return ret;
    }

    int send(const std::string& ip, uint16_t port, const uint8_t *buf, int len, udp_socket_t *sock) {
        auto *c = get(ip, port);
        if (!c || !c->udp) return -1;

        std::string data((const char*)buf, len);
#ifdef VOICE_USB_MEDIA_RNDIS
        const uint32_t now = esp_timer_get_time() / 1000;
        if (const auto *route = c->usb_turn_bind.indication_route(data, now)) {
            if (!c->usb_using_indications) {
                c->usb_using_indications = true;
                ESP_LOGW(TAG, "USB TURN using Send Indication: ChannelBind renewal unconfirmed");
            }
            return send_usb_indication(*c->udp, data, sock->timeout_sec, *route);
        }
#endif
        //ESP_LOGI(TAG, "send %s:%u, len=%d ,timeout=%lld", ip.c_str(), port, len, sock->timeout_sec);
        int r = c->udp->Send(data, sock->timeout_sec);
#ifdef VOICE_USB_MEDIA_RNDIS
        c->usb_turn_bind.sent(data, now); // also retry when the first UDP write failed
        if (r == len) {
            if (c->usb_turn_allocate.sent(data, now)) c->usb_allocate_socket = sock;
            c->usb_peer_probe.sent(data);
        }
#endif
        //ESP_LOGI(TAG, "send %s:%u, len=%d, ret=%d", ip.c_str(), port, len, r);
        return r;
    }

    int recv_any(esp_peer_addr_t *addr, uint8_t *buf, int len) {
        if (!buf || len <= 0) return -1;
        const uint32_t now = esp_timer_get_time() / 1000;
        for (auto &kv : conns) {
            auto *c = kv.second.get();
            std::string packet;
            bool ready = false;
            while (!ready && c->ice_packets.take(packet)) {
#ifdef VOICE_USB_MEDIA_RNDIS
                const uint32_t allocate_ms = c->usb_turn_allocate.observe(packet, now);
                if (allocate_ms > 500) ESP_LOGI(TAG, "USB TURN Allocate reply after %u ms", (unsigned)allocate_ms);
                if (c->usb_turn_bind.observe(packet, now)) {
                    if (IceUdpInbox::stun_type(packet) == 0x0109 && c->usb_using_indications) {
                        c->usb_using_indications = false;
                        ESP_LOGI(TAG, "USB TURN ChannelBind renewed; resuming ChannelData");
                    }
                    ESP_LOGI(TAG, "USB TURN ChannelBind response matched");
                }
                if (IceUdpInbox::peer_stun_type(packet) == 0x0101) c->usb_peer_probe.stop();
#endif
                ready = !c->channel_bind.hold(packet, now);
                if (!ready) ESP_LOGI(TAG, "等待对端 ICE 应答后交付 TURN 通道确认");
            }
            if (!ready && c->channel_bind.take_ready(packet, now)) {
                ready = true;
#ifdef VOICE_USB_MEDIA_RNDIS
                c->usb_peer_probe.stop();
#endif
            }
            if (!c->pending_dtls.empty()) {
                if (now - c->pending_dtls_at >= 3500) c->pending_dtls.clear();
                else if (!ready && !IceUdpInbox::for_peer(c->pending_dtls, len).empty()) {
                    packet.swap(c->pending_dtls);
                    c->pending_dtls.clear();
                    ready = true;
                }
            }
#ifdef VOICE_USB_MEDIA_RNDIS
            auto probe = c->usb_peer_probe.retry(c->channel_bind.remaining(now));
            if (!probe.empty()) {
                const auto sent = c->udp->Send(probe, 0);
                ESP_LOGI(TAG, "USB ICE peer probe retry: %s", sent == int(probe.size()) ? "sent" : "send failed");
            }
            if (const auto *request = c->usb_turn_bind.retry(now)) {
                const auto sent = c->udp->Send(*request, 0);
                ESP_LOGI(TAG, "USB TURN ChannelBind retry: %s", sent == int(request->size()) ? "sent" : "send failed");
            }
            if (!ready) ready = c->dtls_packets.take(packet);
#endif
            if (ready || c->latest_packet.take(packet)) {
                const auto payload = IceUdpInbox::for_peer(packet, len);
                if (payload.empty()) {
                    // ICE polling can read before the DTLS task supplies its
                    // larger buffer. Save one validated record for that read.
                    if (packet.size() > 1400 && !IceUdpInbox::for_peer(packet, 1500).empty()) {
                        c->pending_dtls.swap(packet);
                        c->pending_dtls_at = now;
                        continue;
                    }
                    if (c->oversized_rx++ == 0) {
                        ESP_LOGW(TAG, "丢弃接收缓冲区装不下的包: %u bytes", (unsigned)packet.size());
                    }
                    continue;
                }
                if (payload.size() != packet.size() && c->unwrapped_dtls++ == 0) {
                    ESP_LOGI(TAG, "交付完整 DTLS 记录: %u -> %u bytes",
                             (unsigned)packet.size(), (unsigned)payload.size());
                }
                memcpy(buf, payload.data(), payload.size());

                if (addr) {
                    addr->family = AF_INET;
                    addr->port = c->remote_port;
                    in_addr_t ip = inet_addr(c->remote_ip.c_str());
                    memcpy(addr->ipv4, &ip, 4);
                }
                return payload.size();
            }
        }
        return 0;   // ⭐ 非阻塞：没数据
    }

#ifdef VOICE_USB_MEDIA_RNDIS
    uint32_t receive_budget(const udp_socket_t* sock, uint32_t budget_ms) const {
        const uint32_t now = esp_timer_get_time() / 1000;
        for (const auto &kv : conns) {
            if (kv.second->usb_allocate_socket == sock) {
                budget_ms = kv.second->usb_turn_allocate.receive_budget(budget_ms, now);
            }
        }
        return budget_ms;
    }
#endif

    uint32_t next_control_wait(uint32_t wait_ms) const {
        const uint32_t now = esp_timer_get_time() / 1000;
        for (const auto &kv : conns) {
            uint32_t remaining = kv.second->channel_bind.remaining(now);
#ifdef VOICE_USB_MEDIA_RNDIS
            remaining = kv.second->usb_peer_probe.wait_ms(remaining);
            const uint32_t retry = kv.second->usb_turn_bind.wait_ms(now);
            if (retry != 0 && retry < wait_ms) wait_ms = retry;
#endif
            if (remaining != 0 && remaining < wait_ms) wait_ms = remaining;
        }
        return wait_ms;
    }

    void close_all() {
        for (auto &kv : conns) {
            const unsigned drops = kv.second->ice_drops.load(std::memory_order_relaxed);
            if (drops) ESP_LOGW(TAG, "ICE 控制包接收队列满: %u", drops);
#ifdef VOICE_USB_MEDIA_RNDIS
            const unsigned dtls_drops = kv.second->dtls_drops.load(std::memory_order_relaxed);
            if (dtls_drops) ESP_LOGW(TAG, "DTLS 控制包接收队列满: %u", dtls_drops);
#endif
            if (kv.second->udp) {
                kv.second->udp->Disconnect();
            }
        }
        conns.clear();

        // 清除所有事件标志
        if (udp_event) {
            xEventGroupClearBits(udp_event, UDP_EVT_RX);
        }
    }

private:
    void evict_oldest() {
        uint32_t oldest = UINT32_MAX;
        std::string key;

        for (auto &kv : conns) {
            uint32_t last_used = kv.second->last_used.load(std::memory_order_relaxed);
            if (last_used < oldest) {
                oldest = last_used;
                key = kv.first;
            }
        }
        if (!key.empty()) {
            conns.erase(key);
        }
    }

    std::map<std::string, std::unique_ptr<UdpConnection>> conns;
    int next_id = 2;
};

static UdpManager g_udp;

#define UDP_SEND_DEADLINE_US  300000   // 3ms，够 4G 正常情况

/* ======================= socket API ======================= */

int udp_socket_open(udp_socket_t *sock, bool) {
    ESP_LOGW(TAG, "使用4G通信，调用了udp_socket_open打开了");
    sock->fd = 1;
    sock->timeout_sec = 5;
    // 注意：这里不调用 close_all()，因为 g_udp 构造函数已经初始化
    return 0;
}

int udp_socket_sendto(udp_socket_t *sock, esp_peer_addr_t *addr,
                      const uint8_t *buf, int len) {
    if (!buf || len <= 0 || !addr) {
        return -1;
    }
    char ip[16];
    snprintf(ip, sizeof(ip), "%u.%u.%u.%u",
             addr->ipv4[0], addr->ipv4[1],
             addr->ipv4[2], addr->ipv4[3]);


    //ESP_LOGW(TAG, "发送udp包到:%s, port=%u, len=%d", ip, addr->port, len);
    int sent = g_udp.send(ip, addr->port, buf, len, sock);
    //ESP_LOGW(TAG, "发送udp包到:%s 完成", ip);

    if (sent <= 0) {
        return -1;
    }

    return sent;
}

int udp_socket_recvfrom_nowait(udp_socket_t *sock,
                               esp_peer_addr_t *addr,
                               uint8_t *buf,
                               int len,
                               bool nowait)
{
#ifdef VOICE_USB_MEDIA_RNDIS
    const uint32_t timeout_ms = (sock && sock->timeout_sec > 0) ? sock->timeout_sec : 0;
    return udp_receive_with_deadline(nowait ? 0 : g_udp.receive_budget(sock, timeout_ms), nowait,
        [] { return uint32_t(esp_timer_get_time() / 1000); },
        [&] { return g_udp.recv_any(addr, buf, len); },
        [](uint32_t remaining) {
            const auto ticks = pdMS_TO_TICKS(g_udp.next_control_wait(remaining));
            xEventGroupWaitBits(udp_event, UDP_EVT_RX, pdTRUE, pdFALSE, ticks ? ticks : 1);
        });
#else
    // A second buffered STUN packet may already be ready with no new event.
    int ready = g_udp.recv_any(addr, buf, len);
    if (nowait || ready != 0) return ready;

    // 阻塞模式：获取超时时间
    uint32_t timeout_ms = (sock && sock->timeout_sec > 0)
                       ? sock->timeout_sec : 0;

    // 等待接收事件
    xEventGroupWaitBits(
        udp_event,
        UDP_EVT_RX,
        pdTRUE,        // 读一次就清除事件标志
        pdFALSE,       // 不等待所有位
        pdMS_TO_TICKS(g_udp.next_control_wait(timeout_ms))
    );

    // A deferred control packet can also become ready when the wait expires.
    int r = g_udp.recv_any(addr, buf, len);
    return (r > 0) ? r : 0;  // 返回实际读取的数据长度
#endif
}

void udp_socket_close(udp_socket_t *) {
    g_udp.close_all();
}

int udp_socket_bind(udp_socket_t *, esp_peer_addr_t *) {
    return 0;
}

void udp_blocking_timeout(udp_socket_t *sock, long long int ms)
{
    if (!sock) return;

    if (ms < 0) {
        sock->timeout_sec = 0;
    } else {
        sock->timeout_sec = ms;   // ⭐ 直接存 ms
    }

    //ESP_LOGI(TAG, "udp blocking timeout = %lld ms", ms);
}

int udp_get_local_address(udp_socket_t *, bool, esp_peer_addr_t *addr) {
    memset(addr, 0, sizeof(*addr));
    addr->family = AF_INET;

    AtModem *m = Network4g::GetModemInstance();
    if (m) {
        std::string ip = m->GetLocalIp();
        if (!ip.empty()) {
            in_addr_t a = inet_addr(ip.c_str());
            memcpy(addr->ipv4, &a, 4);
        }
    }
    return 0;
}

int ports_resolve_addr(const char *host, esp_peer_addr_t *addr) {
    std::string ip_addr = Network4g::resolveDomain(host);
    if (ip_addr.empty()) {
        ESP_LOGE(TAG, "Failed to resolve IP address for host: %s", host);
        return -1;
    }

    addr->family = AF_INET;
    addr->port = 0;
    struct in_addr in;
    inet_pton(AF_INET, ip_addr.c_str(), &in);
    memcpy(addr->ipv4, &in, 4);

    return 0;
}

int ports_get_host_addr(esp_peer_addr_t *addr) {
    return udp_get_local_address(nullptr, false, addr);
}

#ifdef __cplusplus
}
#endif
