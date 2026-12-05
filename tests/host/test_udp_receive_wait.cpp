#include "udp_receive_wait.h"
#include <cassert>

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
}
