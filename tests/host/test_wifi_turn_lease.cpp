#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <deque>
#include <vector>

static uint32_t tick;
static int64_t esp_timer_get_time() { return int64_t(tick) * 1000; }
static void esp_fill_random(void *p, size_t size) { memset(p, 0x17, size); }
using TaskHandle_t = void *;
static TaskHandle_t xTaskGetCurrentTaskHandle() { return nullptr; }
constexpr int AF_INET = 2;
#define ESP_LOGI(tag, ...) do { (void)(tag); } while (0)
#define ESP_LOGW(tag, ...) do { (void)(tag); } while (0)
#include "wifi_ice_under_test.inc"

static std::vector<std::vector<uint8_t>> packets;
static std::deque<std::vector<uint8_t>> incoming;
static esp_peer_addr_t relay;

extern "C" int __real_udp_socket_sendto(udp_socket_t *, esp_peer_addr_t *, const uint8_t *buf, int n)
{
    packets.emplace_back(buf, buf + n);
    return n;
}

extern "C" int __real_udp_socket_recvfrom_nowait(udp_socket_t *, esp_peer_addr_t *from, uint8_t *buf, int cap, bool)
{
    if (incoming.empty()) return 0;
    int n = incoming.front().size();
    assert(cap >= n);
    *from = relay;
    memcpy(buf, incoming.front().data(), n);
    incoming.pop_front();
    return n;
}

extern "C" void __real_udp_socket_close(udp_socket_t *) {}

static void bind(udp_socket_t &sock, uint8_t transaction, uint8_t peer = 0xbd)
{
    const uint8_t request[] = {0,9,0,20,0x21,0x12,0xa4,0x42,transaction,0,0,0,0,0,0,0,0,0,0,0,
        0,0x0c,0,4,0x40,2,0,0, 0,0x12,0,8,0,1,0xef,peer,0xea,0x12,0xd5,0x42};
    assert(__wrap_udp_socket_sendto(&sock, &relay, request, sizeof(request)) == sizeof(request));
}

static void poll(udp_socket_t &sock, uint32_t at)
{
    tick = at;
    std::array<uint8_t, 1560> buf;
    esp_peer_addr_t source{};
    __wrap_udp_socket_recvfrom_nowait(&sock, &source, buf.data(), buf.size(), true);
}

static void acknowledge(udp_socket_t &sock, uint8_t transaction)
{
    incoming.push_back({1,9,0,0,0x21,0x12,0xa4,0x42,transaction,0,0,0,0,0,0,0,0,0,0,0});
    poll(sock, tick);
}

static bool media_uses_indication(udp_socket_t &sock, esp_peer_addr_t &destination)
{
    const uint8_t audio[] = {0x40,2,0,3,0x80,2,3};
    const auto count = packets.size();
    assert(__wrap_udp_socket_sendto(&sock, &destination, audio, sizeof(audio)) == sizeof(audio));
    assert(packets.size() == count + 1); // Exactly one outbound datagram, no queue or duplicate.
    const auto &wire = packets.back();
    if (wire[0] == 0x40) return false;
    assert(wire.size() == 40 && wire[0] == 0 && wire[1] == 0x16);
    assert(wire[27] == 0xbd && memcmp(wire.data() + 36, audio + 4, 3) == 0);
    return true;
}

static void test_unseen_renewal_is_retried()
{
    udp_socket_t sock{};
    tick = 0;
    bind(sock, 7);
    acknowledge(sock, 7);

    // The peer agent normally renews at 540 s. If that request never reaches
    // the socket wrapper, replay the last authenticated transaction instead
    // of waiting until the relay channel is almost expired.
    const auto before = packets.size();
    poll(sock, 540499);
    assert(packets.size() == before);
    poll(sock, 540500);
    assert(packets.size() == before + 1);
    assert(packets.back().size() == 40 && packets.back()[1] == 9);

    // A missing acknowledgement before the relay lease is near expiry must
    // not force an early switch away from ChannelData.
    poll(sock, 543500);
    assert(!media_uses_indication(sock, relay));
    acknowledge(sock, 7);
    assert(!media_uses_indication(sock, relay));
    __wrap_udp_socket_close(&sock);
}

int main()
{
    relay.family = AF_INET;
    relay.port = 3478;
    auto another_relay = relay;
    another_relay.port++;
    udp_socket_t sock{}, other{};
    bind(sock, 1);
    acknowledge(sock, 1);

    // A failed bind for a different peer may replace the pending transaction.
    // It must never erase the original channel's lease or move its audio.
    tick = 1000;
    bind(sock, 2, 0xad);
    poll(sock, 4000);
    assert(!media_uses_indication(sock, relay));

    // A 540 s renewal never reaches the wrapper. Switch ahead of the relay's
    // 600 s expiry regardless of whether any receive poll sees a timeout.
    tick = 569999;
    assert(!media_uses_indication(sock, relay));
    tick = 570000;
    assert(media_uses_indication(sock, relay));
    assert(!media_uses_indication(sock, another_relay));
    assert(!media_uses_indication(other, relay));
    tick = 600000;
    assert(media_uses_indication(sock, relay));

    // A matched fresh success restores the normal channel and starts a new
    // lease even when an earlier renewal failure was invisible.
    bind(sock, 3);
    acknowledge(sock, 3);
    assert(!media_uses_indication(sock, relay));
    tick = 1169999;
    assert(!media_uses_indication(sock, relay));
    tick = 1170000;
    assert(media_uses_indication(sock, relay));
    __wrap_udp_socket_close(&sock);
    assert(!media_uses_indication(sock, relay));

    test_unseen_renewal_is_retried();
    puts("PASS: Wi-Fi preserves RTP on an expired channel with an unseen renewal, without duplicating or moving audio");
}
