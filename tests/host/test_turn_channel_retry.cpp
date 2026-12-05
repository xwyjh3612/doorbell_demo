#include <cassert>
#include "turn_channel_retry.h"
#include "turn_channel_route.h"
#include "usb_turn_bind.h"

static void test_usb_late_response()
{
    auto message = [](uint16_t type, char transaction) {
        std::string bytes(20, '\0');
        bytes[0] = type >> 8;
        bytes[1] = type & 255;
        bytes.replace(4, 4, "\x21\x12\xa4\x42", 4);
        bytes[19] = transaction;
        return bytes;
    };
    const auto first = message(0x0009, 'a'), latest = message(0x0009, 'b');
    UsbTurnBind bind;
    bind.sent(first, 0);
    bind.sent(latest, 86);
    assert(!bind.observe(message(0x0109, 'a'), 140));
    assert(bind.wait_ms(140) == 446);
    assert(!bind.retry(585));
    const auto* retry = bind.retry(586);
    assert(retry && *retry == latest);
    bind.sent(latest, 800); // a repeat must not indefinitely extend the window
    assert(!bind.retry(1585));
    retry = bind.retry(1586);
    assert(retry && *retry == latest);
    assert(bind.observe(message(0x0109, 'b'), 1600));
    assert(!bind.retry(3086) && bind.wait_ms(3086) == 0);

    bind.sent(first, 5000);
    assert(bind.observe(message(0x0119, 'a'), 5100)); // the library handles rejection
    assert(!bind.retry(5500));
    bind.sent(latest, 6000);
    assert(!bind.retry(9000) && bind.wait_ms(9000) == 0);
}

static void test_usb_channel_expiry()
{
    auto request = [](char txn) {
        const uint8_t wire[] = {0,9,0,20,0x21,0x12,0xa4,0x42,0,0,0,0,0,0,0,0,0,0,0,0,
            0,0x0c,0,4,0x40,2,0,0, 0,0x12,0,8,0,1,0xef,0xbd,0xea,0x12,0xd5,0x42};
        std::string packet(reinterpret_cast<const char*>(wire), sizeof(wire));
        packet[19] = txn;
        return packet;
    };
    auto response = [&](char txn, uint8_t type) {
        auto packet = request(txn).substr(0, 20);
        packet[0] = 1;
        packet[1] = type;
        packet[3] = 0;
        return packet;
    };
    const auto media = std::string("\x40\x02\x00\x03\x80\x02\x03", 7);
    const auto other = std::string("\x40\x03\x00\x03\x80\x02\x03", 7);
    UsbTurnBind bind;
    bind.sent(request('a'), 0);
    assert(bind.observe(response('a', 9), 40));
    bind.sent(request('b'), 540000);
    assert(bind.observe(response('b', 9), 540040));
    assert(!bind.indication_route(media, 1080000));
    bind.sent(request('c'), 1080000);
    assert(bind.retry(1080500) && bind.retry(1081500));
    assert(!bind.retry(1083000));
    assert(!bind.observe(response('b', 9), 1083020));
    const auto *route = bind.indication_route(media, 1140041);
    assert(route && route->number == 0x4002);
    assert(!bind.indication_route(other, 1140041));
    assert(bind.observe(response('c', 9), 1150000));
    assert(!bind.indication_route(media, 1150000));

    // A rejection and a renewal the agent never actually sent both need
    // the fallback, but neither should bypass the active peer check.
    bind.sent(request('d'), 1690000);
    assert(bind.observe(response('d', 0x19), 1690040));
    assert(bind.indication_route(media, 1690040));
    UsbTurnBind missing;
    missing.sent(request('a'), 0);
    assert(missing.observe(response('a', 9), 40));
    assert(!missing.indication_route(media, 570039));
    assert(missing.indication_route(media, 570040));
}

static void test_send_indication()
{
    const uint8_t bind[] = {0,9,0,20,0x21,0x12,0xa4,0x42,1,0,0,0,0,0,0,0,0,0,0,0,
        0,0x0c,0,4,0x40,2,0,0, 0,0x12,0,8,0,1,0xef,0xbd,0xea,0x12,0xd5,0x42};
    auto route = TurnChannelRoute::from_bind(bind, sizeof(bind));
    assert(route.number == 0x4002);
    assert(TurnChannelRoute::from_bind(bind, sizeof(bind)-1).number == 0);
    const uint8_t audio[] = {0x40,2,0,3,0x80,2,3};
    const uint8_t unexpected_channel[] = {0x40,3,0,3,0x80,2,3};
    const uint8_t nonce[12] = {2,3,4};
    std::array<uint8_t, TurnChannelRoute::max_wire> wire;
    const uint8_t expected[] = {0,0x16,0,20,0x21,0x12,0xa4,0x42,2,3,4,0,0,0,0,0,0,0,0,0,
        0,0x12,0,8,0,1,0xef,0xbd,0xea,0x12,0xd5,0x42, 0,0x13,0,3,0x80,2,3,0};
    assert(route.encode_indication(audio, sizeof(audio), nonce, wire) == sizeof(expected));
    assert(memcmp(wire.data(), expected, sizeof(expected)) == 0);
    assert(route.encode_indication(audio, sizeof(audio)-1, nonce, wire) == 0);
    assert(route.encode_indication(unexpected_channel, sizeof(unexpected_channel), nonce, wire) == 0);
}

int main()
{
    TurnChannelRetry retry;
    // With an unanswered first ChannelBind, ICE can pass but the browser
    // never receives the device's DTLS reply. Recover the same transaction.
    retry.sent(0);
    assert(!retry.retry_due(499));
    assert(retry.retry_due(500));
    retry.response();
    assert(!retry.retry_due(1500));

    // A successful first send does not generate a retry.
    retry.sent(3000);
    retry.response();
    assert(!retry.retry_due(3500));

    // Recreate a channel whose single refresh at 540 s is lost. Without the
    // retry it expires at 600 s although the TURN allocation is still live.
    constexpr uint32_t refresh = 540000, lifetime = 600000;
    uint32_t expires = lifetime;
    retry.sent(refresh);
    assert(!retry.retry_due(refresh + 499));
    assert(retry.retry_due(refresh + 500));
    expires = refresh + 500 + lifetime;
    retry.response();
    assert(!retry.retry_due(refresh + 1500));
    assert(expires > lifetime + 30000);

    // Lost first send and first retry still get at most two retries.
    retry.sent(refresh);
    assert(retry.retry_due(refresh + 500));
    assert(!retry.retry_due(refresh + 1499));
    assert(retry.retry_due(refresh + 1500));
    assert(!retry.retry_due(refresh + 2999));
    assert(!retry.retry_due(refresh + 3000));
    assert(retry.timed_out(refresh + 3000));
    assert(!retry.timed_out(refresh + 3001));

    // An error response leaves nonce/authentication handling with the agent.
    retry.sent(UINT32_MAX - 249);
    assert(retry.retry_due(250));
    retry.response();
    assert(!retry.retry_due(1250));
    assert(!retry.timed_out(5000));
    test_send_indication();
    test_usb_late_response();
    test_usb_channel_expiry();
}
