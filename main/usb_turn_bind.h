#pragma once

#include "ice_udp_inbox.h"
#include "turn_channel_retry.h"

// One pending ChannelBind per connected relay socket. Retry the exact
// datagram so the peer library can still match the response itself.
class UsbTurnBind {
public:
    void sent(const std::string& packet, uint32_t now) {
        if (packet.size() < 20 || packet.size() > 512 || packet[0] != 0 || packet[1] != 9 ||
            IceUdpInbox::stun_type(packet) != 0x0009) return;
        if (!request_.empty() && packet.compare(8, 12, request_, 8, 12) == 0) return;
        request_ = packet;
        retry_.sent(now);
    }

    bool observe(const std::string& packet) {
        if (request_.empty()) return false;
        const auto type = IceUdpInbox::stun_type(packet);
        if ((type != 0x0109 && type != 0x0119) || packet.compare(8, 12, request_, 8, 12) != 0) return false;
        request_.clear();
        retry_.response();
        return true;
    }

    const std::string* retry(uint32_t now) {
        if (retry_.timed_out(now)) request_.clear();
        return retry_.retry_due(now) ? &request_ : nullptr;
    }

    uint32_t wait_ms(uint32_t now) const { return retry_.wait_ms(now); }

private:
    std::string request_;
    TurnChannelRetry retry_;
};
