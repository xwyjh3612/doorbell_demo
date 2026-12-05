#pragma once

#include "ice_udp_inbox.h"
#include "turn_channel_retry.h"
#include "turn_channel_route.h"

// One pending ChannelBind per connected relay socket. Retry the exact
// datagram so the peer library can still match the response itself.
class UsbTurnBind {
public:
    void sent(const std::string& packet, uint32_t now) {
        if (packet.size() < 20 || packet.size() > 512 || packet[0] != 0 || packet[1] != 9 ||
            IceUdpInbox::stun_type(packet) != 0x0009) return;
        if (!request_.empty() && packet.compare(8, 12, request_, 8, 12) == 0) return;
        pending_ = TurnChannelRoute::from_bind(reinterpret_cast<const uint8_t*>(packet.data()), packet.size());
        request_ = packet;
        retry_.sent(now);
    }

    bool observe(const std::string& packet, uint32_t now) {
        if (request_.empty()) return false;
        const auto type = IceUdpInbox::stun_type(packet);
        if ((type != 0x0109 && type != 0x0119) || packet.compare(8, 12, request_, 8, 12) != 0) return false;
        if (type == 0x0109 && pending_.number) {
            confirmed_ = pending_;
            confirmed_at_ = now;
            fallback_ = false;
        } else if (confirmed_.same_peer(pending_)) {
            fallback_ = true;
        }
        request_.clear();
        retry_.response();
        return true;
    }

    const std::string* retry(uint32_t now) {
        // Keep the bounded request after timeout so a late acknowledgment
        // can restore ChannelData. It is no longer scheduled for retry.
        if (retry_.timed_out(now) && confirmed_.same_peer(pending_)) fallback_ = true;
        return retry_.retry_due(now) ? &request_ : nullptr;
    }

    uint32_t wait_ms(uint32_t now) const { return retry_.wait_ms(now); }

    const TurnChannelRoute* indication_route(std::string_view packet, uint32_t now) const {
        if (!confirmed_.number || packet.size() < 4 ||
            confirmed_.number != TurnChannelRoute::read(reinterpret_cast<const uint8_t*>(packet.data()))) return nullptr;
        return (fallback_ || TurnChannelRoute::nearing_expiry(now, confirmed_at_)) ? &confirmed_ : nullptr;
    }

private:
    std::string request_;
    TurnChannelRetry retry_;
    TurnChannelRoute pending_;
    TurnChannelRoute confirmed_;
    uint32_t confirmed_at_ = 0;
    bool fallback_ = false;
};
