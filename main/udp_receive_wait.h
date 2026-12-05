#pragma once

#include <cstdint>

// A wake is only a prompt to check the socket. Another read may already
// have consumed the packet, or a control retry timer may have fired.
template <typename Clock, typename Receive, typename Wait>
int udp_receive_with_deadline(uint32_t budget_ms, bool nowait, Clock clock, Receive receive, Wait wait)
{
    const uint32_t started = clock();
    for (;;) {
        const int received = receive();
        if (received != 0 || nowait) return received;
        const uint32_t elapsed = clock() - started;
        if (elapsed >= budget_ms) return 0;
        wait(budget_ms - elapsed);
    }
}
