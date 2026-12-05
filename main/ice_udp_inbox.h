#pragma once

#include <array>
#include <atomic>
#include <cstdint>
#include <string>
#include <string_view>

// Distinct STUN transactions can arrive back to back on the same modem UDP
// connection. Preserve a small burst of control packets; media still goes to
// the existing newest-only mailbox. This does not rewrite any received bytes.
class IceUdpInbox {
public:
    static constexpr size_t capacity = 4;

    static bool is_control(std::string_view bytes) {
        const auto type = stun_type(bytes);
        return (type != 0 && type != 0x0017) || peer_stun_type(bytes) != 0;
    }

    static uint16_t stun_type(std::string_view bytes) {
        return is_stun(bytes) ? u16(bytes, 0) : 0;
    }

    // The vendor agent copies STUN messages to a 1400 byte scratch buffer.
    // Before TURN channel binding, a reassembled browser ClientHello can
    // arrive in a Data Indication whose wrapper pushes it over that limit.
    // Deliver the complete DTLS record directly in that case. Its bytes are
    // identical to what the agent normally extracts from the wrapper.
    static std::string_view for_peer(std::string_view bytes, size_t receiver_capacity) {
        constexpr size_t agent_stun_capacity = 1400;
        if (bytes.size() <= agent_stun_capacity) {
            return bytes.size() <= receiver_capacity ? bytes : std::string_view{};
        }
        std::string_view data = bytes;
        if (stun_type(bytes) == 0x0017) {
            data = {};
            bool has_peer = false;
            for (size_t at = 20; at + 4 <= bytes.size();) {
                const auto attr = u16(bytes, at), n = u16(bytes, at + 2);
                const size_t next = at + 4 + ((n + 3u) & ~3u);
                if (next > bytes.size()) return {};
                if (attr == 0x0012) {
                    if (has_peer || n != 8 || uint8_t(bytes[at + 5]) != 1) return {};
                    has_peer = true;
                } else if (attr == 0x0013) {
                    if (!data.empty() || n == 0) return {};
                    data = bytes.substr(at + 4, n);
                }
                at = next;
            }
            if (!has_peer) return {};
        } else if ((uint8_t(bytes[0]) & 0xc0) == 0x40) { // TURN ChannelData
            const size_t n = u16(bytes, 2);
            if (bytes.size() != 4 + n && bytes.size() != 4 + ((n + 3) & ~size_t(3))) return {};
            data = bytes.substr(4, n);
        }
        constexpr size_t header = 13;
        if (data.size() < header || data.size() > receiver_capacity ||
            data.size() > 1500 || uint8_t(data[0]) != 22 || uint8_t(data[1]) != 0xfe ||
            (uint8_t(data[2]) != 0xfd && uint8_t(data[2]) != 0xff) ||
            u16(data, 11) != data.size() - header) return {};
        return data;
    }

    static uint16_t peer_stun_type(std::string_view bytes) {
        return stun_type(turn_data(bytes));
    }

    static bool is_peer_binding_probe(std::string_view bytes) {
        return stun_type(bytes) == 0x0016 && stun_type(turn_data(bytes, true)) == 0x0001;
    }

    // Keep DTLS handshake flights away from the latest-only RTP mailbox.
    // These records may be direct, or carried in TURN Data/ChannelData.
    static bool is_dtls_control(std::string_view bytes) {
        if (stun_type(bytes) == 0x0017 ||
            (bytes.size() >= 4 && (uint8_t(bytes[0]) & 0xc0) == 0x40)) {
            bytes = turn_data(bytes);
        }
        if (bytes.empty()) return false;
        do {
            constexpr size_t header = 13;
            if (bytes.size() < header || uint8_t(bytes[0]) < 20 || uint8_t(bytes[0]) > 22 ||
                uint8_t(bytes[1]) != 0xfe || (uint8_t(bytes[2]) != 0xfd && uint8_t(bytes[2]) != 0xff)) return false;
            const size_t record = header + u16(bytes, 11);
            if (record > bytes.size()) return false;
            bytes.remove_prefix(record);
        } while (!bytes.empty());
        return true;
    }

private:
    static std::string_view turn_data(std::string_view bytes, bool outgoing = false) {
        if (stun_type(bytes) == (outgoing ? 0x0016 : 0x0017)) { // TURN Send/Data Indication wraps a peer packet.
            for (size_t at = 20; at + 4 <= bytes.size();) {
                const auto attr = u16(bytes, at), n = u16(bytes, at + 2);
                const size_t next = at + 4 + ((n + 3u) & ~3u);
                if (next > bytes.size()) return {};
                if (attr == 0x0013) return bytes.substr(at + 4, n);
                at = next;
            }
            return {};
        }
        if (bytes.size() >= 4 && (uint8_t(bytes[0]) & 0xc0) == 0x40) {
            const size_t n = u16(bytes, 2);
            if (bytes.size() == 4 + n || bytes.size() == 4 + ((n + 3) & ~size_t(3)))
                return bytes.substr(4, n);
        }
        return {};
    }

public:
    // The modem dispatch thread is the sole writer and the WebRTC task the
    // sole reader. No waiting or heap work while holding a shared lock.
    bool enqueue(const std::string& packet) {
        const auto head = head_.load(std::memory_order_relaxed);
        const auto next = increment(head);
        if (next == tail_.load(std::memory_order_acquire)) return false;
        packets_[head] = packet;
        head_.store(next, std::memory_order_release);
        return true;
    }

    bool take(std::string& packet) {
        const auto tail = tail_.load(std::memory_order_relaxed);
        if (tail == head_.load(std::memory_order_acquire)) return false;
        packet.swap(packets_[tail]);
        packets_[tail].clear();
        tail_.store(increment(tail), std::memory_order_release);
        return true;
    }

private:
    static size_t increment(size_t n) { return (n + 1) % (capacity + 1); }
    static uint16_t u16(std::string_view b, size_t i) {
        return (uint16_t(uint8_t(b[i])) << 8) | uint8_t(b[i + 1]);
    }
    static bool is_stun(std::string_view b) {
        return b.size() >= 20 && (uint8_t(b[0]) & 0xc0) == 0 &&
               u16(b, 2) == b.size() - 20 && (u16(b, 2) & 3) == 0 &&
               u16(b, 4) == 0x2112 && u16(b, 6) == 0xa442;
    }

    std::array<std::string, capacity + 1> packets_;
    std::atomic<size_t> head_{0}, tail_{0};
};

// Some peers reply to an ICE check after TURN confirms its local channel.
// The device library can end ICE if it sees ChannelBind success first.
// Hold all confirmations for the same initial window, on the receive task.
// A second TURN transaction can finish before the peer check has succeeded.
class IceChannelBindGate {
public:
    static constexpr uint32_t grace_ms = 350;
    static constexpr size_t max_pending = 8;

    explicit IceChannelBindGate(uint32_t grace = grace_ms) : grace_(grace) {}

    bool hold(std::string& packet, uint32_t now) {
        if (IceUdpInbox::peer_stun_type(packet) == 0x0101) peer_confirmed_ = true;
        if (IceUdpInbox::stun_type(packet) != 0x0109) return false;
        if (!started_ && !peer_confirmed_) {
            started_ = true;
            deferred_at_ = now;
        }
        if (remaining(now) == 0 && size_ == 0) return false;

        // Keep the newest confirmations if the bounded queue fills, since
        // older transactions may already have been superseded by the agent.
        if (size_ == max_pending) {
            pending_[head_].clear();
            head_ = (head_ + 1) % max_pending;
            --size_;
        }
        pending_[(head_ + size_) % max_pending].swap(packet);
        ++size_;
        return true;
    }

    bool take_ready(std::string& packet, uint32_t now) {
        if (size_ == 0 || remaining(now) != 0) return false;
        pending_[head_].swap(packet);
        pending_[head_].clear();
        head_ = (head_ + 1) % max_pending;
        --size_;
        return true;
    }

    uint32_t remaining(uint32_t now) const {
        if (!started_ || peer_confirmed_) return 0;
        const uint32_t elapsed = now - deferred_at_;
        return elapsed < grace_ ? grace_ - elapsed : 0;
    }

private:
    const uint32_t grace_;
    bool started_ = false;
    bool peer_confirmed_ = false;
    uint32_t deferred_at_ = 0;
    std::array<std::string, max_pending> pending_;
    size_t head_ = 0;
    size_t size_ = 0;
};
