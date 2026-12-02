#pragma once

#include <cstdint>

// The TURN channel stays live for 600 seconds, and the agent sends its
// renewal at 540 seconds. Give a lost renewal a bounded chance to arrive.
class TurnChannelRenewal {
public:
    void sent(uint32_t now) {
        sent_at_ = now;
        remaining_ = confirmed_ ? 2 : 0;
    }

    void response(bool success) {
        confirmed_ = confirmed_ || success;
        remaining_ = 0;
    }

    bool retry_due(uint32_t now) {
        const uint32_t elapsed = now - sent_at_;
        if (elapsed >= 3000) remaining_ = 0;
        if (!remaining_ || elapsed < (remaining_ == 2 ? 500 : 1500)) return false;
        --remaining_;
        return true;
    }

private:
    uint32_t sent_at_ = 0;
    unsigned remaining_ = 0;
    bool confirmed_ = false;
};
