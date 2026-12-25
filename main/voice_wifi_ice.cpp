#include "ml307_udp_socket.h"
#include "ice_udp_inbox.h"
#include "ice_peer_probe_retry.h"
#include "turn_channel_retry.h"
#include "turn_channel_route.h"
#include "esp_log.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "lwip/sockets.h"

#include <array>
#include <cstring>
#include <mutex>

namespace {
constexpr char tag[] = "WIFI_ICE";
constexpr uint32_t grace_ms = IcePeerProbeRetry::grace_ms;
constexpr uint32_t channel_refresh_delay_ms = 540500;
constexpr size_t wire_capacity = 1560;
constexpr int turn_response_capacity = 1400;

struct DeferredHello {
    udp_socket_t *socket = nullptr;
    esp_peer_addr_t from{};
    std::array<uint8_t, 1500> bytes{};
    size_t size = 0;
    uint32_t at = 0;
};

struct Confirmation {
    esp_peer_addr_t from{};
    std::array<uint8_t, 256> bytes{};
    int size = 0;
};

struct TurnPermission {
    udp_socket_t *socket = nullptr;
    TaskHandle_t task = nullptr;
    esp_peer_addr_t relay{};
    std::array<uint8_t, 512> request{};
    int size = 0;
    uint32_t sent_at = 0;
};

struct TurnChannelRequest {
    udp_socket_t *socket = nullptr;
    esp_peer_addr_t relay{};
    std::array<uint8_t, 512> request{};
    int size = 0;
    int request_size = 0;
    TurnChannelRetry retry;
    TurnChannelRoute route;
};

struct ConfirmedTurnChannel {
    udp_socket_t *socket = nullptr;
    esp_peer_addr_t relay{};
    TurnChannelRoute route;
    uint32_t at = 0;
    bool use_indication = false;
};

struct PeerProbe {
    udp_socket_t *socket = nullptr;
    esp_peer_addr_t relay{};
    IcePeerProbeRetry retry;
};

// The intercom allows one active peer. Associate the window and each saved
// datagram with its native socket, and clear them when the agent closes it.
std::mutex guard;
udp_socket_t *owner;
bool peer_replied, window_started;
uint32_t start_ms;
std::array<Confirmation, 4> pending;
size_t first, count;
DeferredHello hello;
IceClientHelloJoiner hello_joiner;
TurnPermission permission;
TurnChannelRequest channel;
ConfirmedTurnChannel confirmed;
PeerProbe peer_probe;
unsigned oversized_dropped;

uint32_t now_ms() { return esp_timer_get_time() / 1000; }

bool same_endpoint(const esp_peer_addr_t &a, const esp_peer_addr_t &b) {
    return a.family == b.family && a.port == b.port &&
        (a.family == AF_INET ? memcmp(a.ipv4, b.ipv4, sizeof(a.ipv4)) == 0
                             : memcmp(a.ipv6, b.ipv6, sizeof(a.ipv6)) == 0);
}
} // namespace

extern "C" int __real_udp_socket_recvfrom_nowait(udp_socket_t *, esp_peer_addr_t *, uint8_t *, int, bool);
extern "C" void __real_udp_socket_close(udp_socket_t *);
extern "C" int __real_udp_socket_sendto(udp_socket_t *, esp_peer_addr_t *, const uint8_t *, int);

namespace {
bool renewing_confirmed_channel() {
    return confirmed.socket == channel.socket && same_endpoint(confirmed.relay, channel.relay) &&
        confirmed.route.same_peer(channel.route);
}

void use_send_indications(const char *reason) {
    if (confirmed.use_indication) return;
    confirmed.use_indication = true;
    ESP_LOGW(tag, "TURN using Send Indication: %s", reason);
}

[[gnu::noinline]] int send_channel_indication(udp_socket_t *sock, esp_peer_addr_t *addr,
                                            const uint8_t *buf, int size, const TurnChannelRoute &route) {
    std::array<uint8_t, TurnChannelRoute::max_wire> wire;
    uint8_t transaction[12];
    esp_fill_random(transaction, sizeof(transaction));
    const int length = route.encode_indication(buf, size, transaction, wire);
    if (!length) return __real_udp_socket_sendto(sock, addr, buf, size);
    const int sent = __real_udp_socket_sendto(sock, addr, wire.data(), length);
    return sent == length ? size : sent < 0 ? sent : -1;
}
} // namespace

extern "C" int __wrap_udp_socket_sendto(udp_socket_t *sock, esp_peer_addr_t *addr,
                                      const uint8_t *buf, int size)
{
    if (addr && buf && size >= 4 && (buf[0] & 0xc0) == 0x40) {
        TurnChannelRoute route;
        {
            std::lock_guard<std::mutex> lock(guard);
            if (confirmed.socket == sock && same_endpoint(confirmed.relay, *addr) &&
                confirmed.route.number == TurnChannelRoute::read(buf)) {
                if (!confirmed.use_indication && TurnChannelRoute::nearing_expiry(now_ms(), confirmed.at)) {
                    use_send_indications("last ChannelBind confirmation is 570 s old");
                }
                if (confirmed.use_indication) route = confirmed.route;
            }
        }
        if (route.number) return send_channel_indication(sock, addr, buf, size, route);
    }
    if (addr && buf && size >= 20 && IceUdpInbox::is_peer_binding_probe(
            {reinterpret_cast<const char *>(buf), size_t(size)})) {
        std::lock_guard<std::mutex> lock(guard);
        if (peer_probe.socket != sock) {
            peer_probe.socket = sock;
            peer_probe.retry = {};
        }
        peer_probe.relay = *addr;
        peer_probe.retry.sent(std::string(reinterpret_cast<const char *>(buf), size_t(size)));
    }
    if (!addr || !buf || size < 20 || buf[0] != 0 || (buf[1] != 8 && buf[1] != 9)) {
        return __real_udp_socket_sendto(sock, addr, buf, size);
    }
    const auto type = IceUdpInbox::stun_type({reinterpret_cast<const char *>(buf), size_t(size)});
    if (type == 0x0009 && size_t(size) <= channel.request.size()) {
        std::lock_guard<std::mutex> lock(guard);
        channel.socket = sock;
        channel.relay = *addr;
        channel.route = TurnChannelRoute::from_bind(buf, size);
        channel.size = size;
        channel.request_size = size;
        const auto now = now_ms();
        channel.retry.sent(now);
        memcpy(channel.request.data(), buf, size);
        if (!channel.route.number) ESP_LOGW(tag, "TURN ChannelBind peer is not a supported IPv4 route");
        else if (renewing_confirmed_channel() && now - confirmed.at > 60000) {
            ESP_LOGI(tag, "TURN ChannelBind renewal tracked (last confirmed %lu s ago)",
                     (unsigned long)((now - confirmed.at) / 1000));
        }
    } else if (buf[1] == 9) {
        ESP_LOGW(tag, "TURN ChannelBind request not tracked (valid STUN=%d, bytes=%d)", type == 0x0009, size);
    }
    const int sent = __real_udp_socket_sendto(sock, addr, buf, size);
    if (type != 0x0008 || sent != size || size_t(size) > permission.request.size()) return sent;
    std::lock_guard<std::mutex> lock(guard);
    permission.socket = sock;
    permission.task = xTaskGetCurrentTaskHandle();
    permission.relay = *addr;
    permission.size = size;
    permission.sent_at = now_ms();
    memcpy(permission.request.data(), buf, size);
    return sent;
}

namespace {
// The vendor's synchronous CreatePermission path reads once and gives up on
// UDP timeout. Retry the same transaction once. This never runs on media reads.
[[gnu::noinline]] int recv_turn_response(udp_socket_t *sock, esp_peer_addr_t *from, uint8_t *wire)
{
    bool matching_call = false;
    {
        std::lock_guard<std::mutex> lock(guard);
        matching_call = permission.socket == sock && permission.task == xTaskGetCurrentTaskHandle() &&
                        permission.size && now_ms() - permission.sent_at <= 100;
    }
    const int first_read = __real_udp_socket_recvfrom_nowait(sock, from, wire, wire_capacity, false);
    if (!matching_call) return first_read;
    TurnPermission retry;
    {
        std::lock_guard<std::mutex> lock(guard);
        if (permission.socket != sock || permission.task != xTaskGetCurrentTaskHandle()) return first_read;
        if (first_read <= 0) retry = permission;
        permission.size = 0;
    }
    if (!retry.size || __real_udp_socket_sendto(sock, &retry.relay, retry.request.data(), retry.size) != retry.size) {
        return first_read;
    }
    const int result = __real_udp_socket_recvfrom_nowait(sock, from, wire, wire_capacity, false);
    const auto type = result >= 20 && result <= turn_response_capacity
        ? IceUdpInbox::stun_type({reinterpret_cast<const char *>(wire), size_t(result)}) : 0;
    const bool matched = (type == 0x0108 || type == 0x0118) && same_endpoint(*from, retry.relay) &&
        memcmp(wire + 8, retry.request.data() + 8, 12) == 0;
    ESP_LOGI(tag, "TURN CreatePermission retry: %s", !matched ? "no matching response" :
             (type == 0x0108 ? "permission granted" : "relay rejected request"));
    return matched ? result : first_read;
}
} // namespace

extern "C" int __wrap_udp_socket_recvfrom_nowait(udp_socket_t *sock, esp_peer_addr_t *addr,
                                                uint8_t *buf, int capacity, bool nowait)
{
    if (!buf || capacity <= 0) return __real_udp_socket_recvfrom_nowait(sock, addr, buf, capacity, nowait);
    bool waiting = false;
    {
        std::lock_guard<std::mutex> lock(guard);
        const auto now = now_ms();
        if (!channel.size && channel.request_size && renewing_confirmed_channel() &&
            now - confirmed.at >= channel_refresh_delay_ms) {
            // The vendor normally renews at 540 s, but its request does not
            // always reach this socket wrapper. Replay the last authenticated
            // request so the relay channel and peer permission stay alive.
            const int sent = __real_udp_socket_sendto(
                sock, &channel.relay, channel.request.data(), channel.request_size);
            if (sent == channel.request_size) {
                channel.size = channel.request_size;
                channel.retry.sent(now);
                ESP_LOGI(tag, "TURN ChannelBind proactive refresh sent");
            } else {
                ESP_LOGW(tag, "TURN ChannelBind proactive refresh send failed");
            }
        }
        if (channel.socket == sock && channel.size) {
            if (channel.retry.retry_due(now)) {
                const int sent = __real_udp_socket_sendto(sock, &channel.relay, channel.request.data(), channel.size);
                ESP_LOGI(tag, "TURN ChannelBind retry: %s", sent == channel.size ? "sent" : "send failed");
            } else if (channel.retry.timed_out(now)) {
                const bool renewal = renewing_confirmed_channel();
                ESP_LOGW(tag, "TURN ChannelBind %s: no response", renewal ? "renewal" : "setup");
                if (renewal && TurnChannelRoute::nearing_expiry(now, confirmed.at)) {
                    use_send_indications("ChannelBind renewal timed out");
                }
                // Keep the transaction so a late acknowledgement can restore ChannelData.
            }
        }
        if (owner == sock && count) {
            waiting = !peer_replied && now - start_ms < grace_ms;
            if (waiting && peer_probe.socket == sock) {
                const uint32_t elapsed = now - start_ms;
                const uint32_t left = elapsed < grace_ms ? grace_ms - elapsed : 0;
                auto packet = peer_probe.retry.retry(left);
                if (!packet.empty()) {
                    const int sent = __real_udp_socket_sendto(
                        sock, &peer_probe.relay,
                        reinterpret_cast<const uint8_t *>(packet.data()), int(packet.size()));
                    ESP_LOGW(tag, "Wi-Fi ICE peer probe retry: %s", sent == int(packet.size()) ? "sent" : "send failed");
                }
            }
            if (!waiting) {
                const auto &packet = pending[first];
                const int size = packet.size;
                first = (first + 1) % pending.size();
                --count;
                if (size <= capacity) {
                    memcpy(buf, packet.bytes.data(), size);
                    if (addr) *addr = packet.from;
                    return size;
                }
            }
        }
        if (hello.socket == sock && hello.size) {
            if (now_ms() - hello.at >= 3500) hello.size = 0;
            else if (hello.size <= size_t(capacity)) {
                const int size = hello.size;
                memcpy(buf, hello.bytes.data(), size);
                if (addr) *addr = hello.from;
                hello.size = 0;
                return size;
            }
        }
    }

    // The vendor STUN parser uses a 1400-byte scratch area even when the
    // DTLS caller offers a larger buffer. Inspect the whole datagram first.
    std::array<uint8_t, wire_capacity> scratch;
    auto *wire = size_t(capacity) >= wire_capacity ? buf : scratch.data();
    esp_peer_addr_t from{};
    const int n = !nowait && !waiting && capacity == turn_response_capacity
        ? recv_turn_response(sock, &from, wire)
        : __real_udp_socket_recvfrom_nowait(sock, &from, wire, wire_capacity, nowait || waiting);
    if (n <= 0) return waiting ? 0 : n;
    if (size_t(n) >= wire_capacity) return 0; // Can be a truncated datagram.
    if (addr) *addr = from;
    const std::string_view received{reinterpret_cast<const char *>(wire), size_t(n)};
    std::string joined;
    const auto join_result = hello_joiner.join(received, now_ms(), joined);
    if (join_result == IceClientHelloJoiner::Result::pending) return 0;
    std::string_view delivery = received;
    if (join_result == IceClientHelloJoiner::Result::ready) {
        if (joined.size() > wire_capacity) return 0;
        memcpy(wire, joined.data(), joined.size());
        memcpy(buf, joined.data(), joined.size());
        delivery = {reinterpret_cast<const char *>(buf), joined.size()};
        ESP_LOGI(tag, "Joined fragmented DTLS ClientHello: %d -> %u bytes", n, unsigned(joined.size()));
    }
    const auto payload = IceUdpInbox::for_peer(delivery, hello.bytes.size());
    if (payload.empty()) {
        std::lock_guard<std::mutex> lock(guard);
        if (oversized_dropped++ == 0) ESP_LOGW(tag, "Discarded oversized UDP datagram: %d bytes", n);
        return 0;
    }
    if (payload.size() > size_t(capacity)) {
        if (n > turn_response_capacity) {
            std::lock_guard<std::mutex> lock(guard);
            hello.socket = sock;
            hello.from = from;
            hello.size = payload.size();
            hello.at = now_ms();
            memcpy(hello.bytes.data(), payload.data(), payload.size());
        }
        return 0;
    }
    if (payload.data() != reinterpret_cast<const char *>(buf)) memmove(buf, payload.data(), payload.size());
    if (payload.size() != delivery.size()) {
        ESP_LOGI(tag, "Delivered complete DTLS record: %u -> %u bytes",
                 unsigned(delivery.size()), (unsigned)payload.size());
        return payload.size();
    }
    const auto type = IceUdpInbox::stun_type(delivery);
    if (type == 0x0109 || type == 0x0119) {
        std::lock_guard<std::mutex> lock(guard);
        if (channel.socket == sock && channel.size && same_endpoint(channel.relay, from) &&
            memcmp(buf + 8, channel.request.data() + 8, 12) == 0) {
            channel.retry.response();
            channel.size = 0;
            if (type == 0x0109) {
                const bool renewal = renewing_confirmed_channel();
                if (renewal && confirmed.use_indication) ESP_LOGI(tag, "TURN channel renewed; resuming ChannelData");
                else if (!renewal && channel.route.number) ESP_LOGI(tag, "TURN IPv4 channel confirmed for lease tracking");
                confirmed = channel.route.number
                    ? ConfirmedTurnChannel{sock, from, channel.route, now_ms(), false} : ConfirmedTurnChannel{};
            } else {
                const bool renewal = renewing_confirmed_channel();
                ESP_LOGW(tag, "TURN ChannelBind %s rejected: %u", renewal ? "renewal" : "setup",
                        TurnChannelRoute::error_code(delivery));
                if (renewal) {
                    // The relay rejected the cached request, so replaying it
                    // can only repeat the same rejection. The receive loop
                    // would then resend it on every poll, which is the storm
                    // that dropped media after a 438 stale nonce. Stop the
                    // replay and keep audio on Send Indications instead.
                    channel.request_size = 0;
                    use_send_indications("ChannelBind renewal rejected");
                }
            }
        }
    }
    const bool peer_reply = IceUdpInbox::peer_stun_type(delivery) == 0x0101;
    const bool channel_confirmation = delivery.size() <= pending[0].bytes.size() && type == 0x0109;
    if (!peer_reply && !channel_confirmation) return delivery.size();

    // A ChannelBind response only proves the relay is ready. If the vendor
    // agent consumes it before its peer check, it can end ICE prematurely.
    // Hold the initial confirmations for one window; no audio is buffered.
    std::lock_guard<std::mutex> lock(guard);
    const auto now = now_ms();
    if (!owner) owner = sock;
    if (owner != sock) return delivery.size();
    if (peer_reply) {
        peer_replied = true;
        peer_probe.retry.stop();
        return delivery.size(); // Give the agent the ICE reply before any deferred confirmation.
    }
    if (peer_replied && !count) return delivery.size();
    if (!window_started) {
        window_started = true;
        start_ms = now;
        ESP_LOGI(tag, "TURN confirmation arrived before peer ICE reply; waiting up to %lu ms", (unsigned long)grace_ms);
    }
    if (now - start_ms >= grace_ms) return delivery.size();
    if (count == pending.size()) {
        first = (first + 1) % pending.size();
        --count;
    }
    auto &packet = pending[(first + count++) % pending.size()];
    packet.from = from;
    packet.size = delivery.size();
    memcpy(packet.bytes.data(), buf, delivery.size());
    return 0;
}

extern "C" void __wrap_udp_socket_close(udp_socket_t *sock)
{
    {
        std::lock_guard<std::mutex> lock(guard);
        if (owner == sock) {
            owner = nullptr;
            peer_replied = window_started = false;
            first = count = 0;
        }
        if (peer_probe.socket == sock) peer_probe = {};
        if (hello.socket == sock) hello.size = 0;
        hello_joiner.clear();
        if (permission.socket == sock) permission = {};
        if (channel.socket == sock) channel = {};
        if (confirmed.socket == sock) confirmed = {};
    }
    __real_udp_socket_close(sock);
}
