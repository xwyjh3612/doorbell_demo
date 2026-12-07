#pragma once

#include "ice_udp_inbox.h"

#include <algorithm>
#include <array>
#include <cstring>

// Allow a slow initial TURN allocation on USB cellular links to finish
// without changing the ICE library's other receive timeouts.
class UsbTurnAllocate {
public:
    static constexpr uint32_t wait_ms = 1500;

    bool sent(std::string_view packet, uint32_t now) {
        if (packet.size() < 20 || packet[0] != 0 || packet[1] != 3 ||
            IceUdpInbox::stun_type(packet) != 0x0003) return false;
        if (pending_ && now - sent_at_ < wait_ms &&
            std::memcmp(packet.data() + 8, transaction_.data(), transaction_.size()) == 0) return false;
        std::memcpy(transaction_.data(), packet.data() + 8, transaction_.size());
        sent_at_ = now;
        pending_ = true;
        return true;
    }

    uint32_t observe(std::string_view packet, uint32_t now) {
        if (!pending_) return 0;
        const auto type = IceUdpInbox::stun_type(packet);
        if ((type != 0x0103 && type != 0x0113) ||
            std::memcmp(packet.data() + 8, transaction_.data(), transaction_.size()) != 0) return 0;
        pending_ = false;
        return now - sent_at_;
    }

    uint32_t receive_budget(uint32_t budget, uint32_t now) const {
        if (!pending_ || budget == 0) return budget;
        const uint32_t elapsed = now - sent_at_;
        return elapsed < wait_ms ? std::max(budget, wait_ms - elapsed) : budget;
    }

private:
    std::array<uint8_t, 12> transaction_{};
    uint32_t sent_at_ = 0;
    bool pending_ = false;
};
