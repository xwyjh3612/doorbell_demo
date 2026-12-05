#pragma once

#include <cstdint>

// The agent does not reliably retransmit a lost initial ChannelBind or renewal.
// Retry the existing transaction with the same channel, peer and credentials.
class TurnChannelRetry {
public:
    void sent(uint32_t now) {
        sent_at_ = now;
        remaining_ = 2;
        pending_ = true;
    }

    void response() { pending_ = false; remaining_ = 0; }

    bool timed_out(uint32_t now) {
        if (!pending_ || now - sent_at_ < 3000) return false;
        response();
        return true;
    }

    bool retry_due(uint32_t now) {
        const uint32_t elapsed = now - sent_at_;
        if (elapsed >= 3000 || !remaining_ || elapsed < (remaining_ == 2 ? 500 : 1500)) return false;
        --remaining_;
        return true;
    }

    uint32_t wait_ms(uint32_t now) const {
        if (!pending_) return 0;
        const uint32_t deadline = remaining_ == 2 ? 500 : remaining_ == 1 ? 1500 : 3000;
        const uint32_t elapsed = now - sent_at_;
        return elapsed < deadline ? deadline - elapsed : 1;
    }

private:
    uint32_t sent_at_ = 0;
    unsigned remaining_ = 0;
    bool pending_ = false;
};
