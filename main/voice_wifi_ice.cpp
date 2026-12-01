#include "ml307_udp_socket.h"
#include "ice_udp_inbox.h"
#include "esp_log.h"
#include "esp_timer.h"

#include <array>
#include <cstring>
#include <mutex>

namespace {
constexpr char tag[] = "WIFI_ICE";
constexpr uint32_t grace_ms = 500;
constexpr size_t wire_capacity = 1560;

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

// The intercom allows one active peer. Associate the window and each saved
// datagram with its native socket, and clear them when the agent closes it.
std::mutex guard;
udp_socket_t *owner;
bool peer_replied, window_started;
uint32_t start_ms;
std::array<Confirmation, 4> pending;
size_t first, count;
DeferredHello hello;
unsigned oversized_dropped;

uint32_t now_ms() { return esp_timer_get_time() / 1000; }
} // namespace

extern "C" int __real_udp_socket_recvfrom_nowait(udp_socket_t *, esp_peer_addr_t *, uint8_t *, int, bool);
extern "C" void __real_udp_socket_close(udp_socket_t *);

extern "C" int __wrap_udp_socket_recvfrom_nowait(udp_socket_t *sock, esp_peer_addr_t *addr,
                                                uint8_t *buf, int capacity, bool nowait)
{
    if (!buf || capacity <= 0) return __real_udp_socket_recvfrom_nowait(sock, addr, buf, capacity, nowait);
    bool waiting = false;
    {
        std::lock_guard<std::mutex> lock(guard);
        if (owner == sock && count) {
            waiting = !peer_replied && now_ms() - start_ms < grace_ms;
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
    const int n = __real_udp_socket_recvfrom_nowait(sock, &from, wire, wire_capacity, nowait || waiting);
    if (n <= 0) return waiting ? 0 : n;
    if (size_t(n) >= wire_capacity) return 0; // Can be a truncated datagram.
    if (addr) *addr = from;
    const std::string_view bytes{reinterpret_cast<const char *>(wire), size_t(n)};
    const auto payload = IceUdpInbox::for_peer(bytes, hello.bytes.size());
    if (payload.empty()) {
        std::lock_guard<std::mutex> lock(guard);
        if (oversized_dropped++ == 0) ESP_LOGW(tag, "Discarded oversized UDP datagram: %d bytes", n);
        return 0;
    }
    if (payload.size() > size_t(capacity)) {
        if (n > 1400) {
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
    if (payload.size() != size_t(n)) {
        ESP_LOGI(tag, "Delivered complete DTLS record: %d -> %u bytes", n, (unsigned)payload.size());
        return payload.size();
    }
    const bool peer_reply = IceUdpInbox::peer_stun_type(bytes) == 0x0101;
    const bool channel_confirmation = n <= int(pending[0].bytes.size()) && IceUdpInbox::stun_type(bytes) == 0x0109;
    if (!peer_reply && !channel_confirmation) return n;

    // A ChannelBind response only proves the relay is ready. If the vendor
    // agent consumes it before its peer check, it can end ICE prematurely.
    // Hold the initial confirmations for one window; no audio is buffered.
    std::lock_guard<std::mutex> lock(guard);
    const auto now = now_ms();
    if (!owner) owner = sock;
    if (owner != sock) return n;
    if (peer_reply) {
        peer_replied = true;
        return n; // Give the agent the ICE reply before any deferred confirmation.
    }
    if (peer_replied && !count) return n;
    if (!window_started) {
        window_started = true;
        start_ms = now;
        ESP_LOGI(tag, "TURN confirmation arrived before peer ICE reply; waiting up to %lu ms", (unsigned long)grace_ms);
    }
    if (now - start_ms >= grace_ms) return n;
    if (count == pending.size()) {
        first = (first + 1) % pending.size();
        --count;
    }
    auto &packet = pending[(first + count++) % pending.size()];
    packet.from = from;
    packet.size = n;
    memcpy(packet.bytes.data(), buf, n);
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
        if (hello.socket == sock) hello.size = 0;
    }
    __real_udp_socket_close(sock);
}
