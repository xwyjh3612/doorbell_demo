#pragma once

#include "ice_udp_inbox.h"

#include <cstdint>
#include <string>

// A relay can confirm ChannelBind before the peer ICE reply arrives. Retry the
// most recent original TURN Send Indication once, without rewriting its bytes.
class IcePeerProbeRetry {
public:
    static constexpr uint32_t grace_ms = 1100;

    void sent(const std::string& packet) {
        if (!done_ && packet.size() <= 512 && IceUdpInbox::is_peer_binding_probe(packet)) wire_ = packet;
    }

    uint32_t wait_ms(uint32_t left) const {
        if (!left || done_ || wire_.empty()) return left;
        const uint32_t retry_at = grace_ms - 250;
        return left > retry_at ? left - retry_at : 1;
    }

    std::string retry(uint32_t left) {
        if (done_ || !left || left > grace_ms - 250 || wire_.empty()) return {};
        done_ = true;
        std::string packet;
        packet.swap(wire_);
        return packet;
    }

    void stop() {
        done_ = true;
        wire_.clear();
    }

private:
    std::string wire_;
    bool done_ = false;
};
