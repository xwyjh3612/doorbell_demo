#include "udp_receive_wait.h"
#include "usb_turn_allocate.h"
#include <cassert>

static std::string stun(uint16_t type, char transaction)
{
    std::string packet(20, '\0');
    packet[0] = char(type >> 8);
    packet[1] = char(type);
    packet.replace(4, 4, "\x21\x12\xa4\x42", 4);
    packet[8] = transaction;
    return packet;
}

int main()
{
    uint32_t now = 100, waits = 0;
    const auto clock = [&] { return now; };
    const auto receive = [&] { return now >= 240 ? 48 : 0; };

    assert(udp_receive_with_deadline(500, false, clock, receive, [&](uint32_t left) {
        switch (waits++) {
            case 0: assert(left == 500); break; // stale notification, no data
            case 1: assert(left == 500); now += 50; break; // control timer
            case 2: assert(left == 450); now += 90; break; // Allocate response
            default: assert(false);
        }
    }) == 48 && waits == 3);

    now = UINT32_MAX - 99; // the same real wait budget across clock wrap
    waits = 0;
    assert(udp_receive_with_deadline(500, false, clock, [] { return 0; }, [&](uint32_t left) {
        assert(left == (waits++ == 0 ? 500 : 300));
        now += (left > 300 ? 200 : left);
    }) == 0 && waits == 2);
    assert(udp_receive_with_deadline(500, true, clock, [] { return 0; }, [](uint32_t) { assert(false); }) == 0);

    // Replay a relay response on the time scale observed in batch 91.
    // Using the previous budget, the first transaction times out twice
    // before the response can reach the reader.
    const auto delayed_allocation = [&](uint32_t response_at, bool extend) {
        UsbTurnAllocate allocate;
        now = 0;
        assert(allocate.sent(stun(0x0003, 'a'), now));
        auto next = [&] {
            if (now < response_at) return 0;
            return allocate.observe(stun(0x0113, 'a'), now) ? 20 : 0;
        };
        const auto budget = extend ? allocate.receive_budget(500, now) : 500;
        const auto result = udp_receive_with_deadline(budget, false, clock, next, [&](uint32_t left) {
            now += std::min(left, response_at - now);
        });
        if (result) assert(allocate.receive_budget(500, now) == 500);
        return result;
    };
    assert(delayed_allocation(1154, false) == 0 && now == 500);
    for (auto delay : {501u, 1154u, 1499u}) {
        assert(delayed_allocation(delay, true) == 20 && now == delay);
    }
    assert(delayed_allocation(1501, true) == 0 && now == 1500);

    UsbTurnAllocate allocate;
    assert(!allocate.sent(stun(0x0009, 'a'), 0));
    assert(allocate.receive_budget(500, 0) == 500);
    assert(allocate.sent(stun(0x0003, 'a'), UINT32_MAX - 50));
    assert(!allocate.sent(stun(0x0003, 'a'), 49));
    assert(!allocate.observe(stun(0x0103, 'b'), 49));
    assert(allocate.receive_budget(0, 49) == 0);
    assert(allocate.receive_budget(500, 49) == 1400);
    assert(allocate.observe(stun(0x0103, 'a'), 49) == 100);
    assert(allocate.receive_budget(500, 49) == 500);
}
