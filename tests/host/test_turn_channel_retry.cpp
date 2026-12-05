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
    assert(!bind.observe(message(0x0109, 'a')));
    assert(bind.wait_ms(140) == 446);
    assert(!bind.retry(585));
    const auto* retry = bind.retry(586);
    assert(retry && *retry == latest);
    bind.sent(latest, 800); // a repeat must not indefinitely extend the window
    assert(!bind.retry(1585));
    retry = bind.retry(1586);
    assert(retry && *retry == latest);
    assert(bind.observe(message(0x0109, 'b')));
    assert(!bind.retry(3086) && bind.wait_ms(3086) == 0);

    bind.sent(first, 5000);
    assert(bind.observe(message(0x0119, 'a'))); // the library handles rejection
    assert(!bind.retry(5500));
    bind.sent(latest, 6000);
    assert(!bind.retry(9000) && bind.wait_ms(9000) == 0);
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
}
