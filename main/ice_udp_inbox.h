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

// Browsers can split the initial DTLS ClientHello across several TURN
// datagrams. The ESP32 Wi-Fi peer library accepts the complete record only.
// Join that one plaintext handshake record before it reaches the vendor STUN
// parser. Later handshake and SRTP datagrams pass through untouched.
class IceClientHelloJoiner {
public:
    enum class Result { passthrough, pending, ready };

    Result join(std::string_view packet, uint32_t now, std::string& output) {
        constexpr size_t record_header = 13;
        constexpr size_t hello_header = 25;

        Wrapper wrapper;
        if (!parse_wrapper(packet, wrapper) || wrapper.size < hello_header) {
            return Result::passthrough;
        }
        const auto record = packet.substr(wrapper.start, wrapper.size);
        if (uint8_t(record[0]) != 22 || uint8_t(record[1]) != 0xfe ||
            (uint8_t(record[2]) != 0xfd && uint8_t(record[2]) != 0xff) ||
            u16(record, 3) != 0 || uint16_t(record[13]) != 1) {
            return Result::passthrough;
        }
        const size_t total = u24(record, 14);
        const size_t offset = u24(record, 19);
        const size_t length = u24(record, 22);
        if (total == length || total > max_body || length != wrapper.size - hello_header ||
            length == 0 || offset + length > total || u16(record, 11) != wrapper.size - record_header) {
            return Result::passthrough;
        }

        wrapper.route.seq = u16(record, 17);
        expire(now);
        auto *part = find(wrapper.route);
        if (!part) {
            part = allocate();
            if (!part) return Result::pending;
            part->active = true;
            part->expires = now + lifetime_ms;
            part->route = wrapper.route;
            part->total = total;
        }
        if (part->total != total) {
            reset(*part);
            return Result::pending;
        }

        for (size_t i = 0; i < length; ++i) {
            const size_t at = offset + i;
            const uint8_t value = uint8_t(record[hello_header + i]);
            if (seen(*part, at)) {
                if (part->body[at] != value) {
                    reset(*part);
                    return Result::pending;
                }
                continue;
            }
            part->body[at] = value;
            part->seen[at / 8] |= uint8_t(1u << (at % 8));
            ++part->count;
        }
        if (offset == 0) {
            part->header_size = hello_header;
            for (size_t i = 0; i < hello_header; ++i) part->header[i] = uint8_t(record[i]);
            part->prefix_size = wrapper.start;
            for (size_t i = 0; i < wrapper.start; ++i) part->prefix[i] = uint8_t(packet[i]);
        }
        if (part->count != total || !part->header_size || !part->prefix_size) return Result::pending;

        auto completed = *part;
        reset(*part);
        completed.header[11] = uint8_t((total + 12) >> 8);
        completed.header[12] = uint8_t(total + 12);
        put_u24(completed.header, 22, total);

        output.assign(reinterpret_cast<const char *>(completed.prefix.data()), completed.prefix_size);
        output.append(reinterpret_cast<const char *>(completed.header.data()), completed.header_size);
        output.append(reinterpret_cast<const char *>(completed.body.data()), total);
        if (!completed.route.indication) {
            set_u16(output, 2, total + hello_header);
            return Result::ready;
        }

        set_u16(output, wrapper.data_length_at, total + hello_header);
        output.append((4 - ((output.size() - 20) & 3u)) & 3u, '\0');
        if (completed.route.has_fingerprint) {
            output.append("\x80\x28\x00\x04\x00\x00\x00\x00", 8);
            set_u16(output, 2, output.size() - 20);
            const uint32_t fingerprint = crc32(output.data(), output.size() - 8) ^ fingerprint_xor;
            output[output.size() - 4] = char(fingerprint >> 24);
            output[output.size() - 3] = char(fingerprint >> 16);
            output[output.size() - 2] = char(fingerprint >> 8);
            output[output.size() - 1] = char(fingerprint);
        } else {
            set_u16(output, 2, output.size() - 20);
        }
        return Result::ready;
    }

    void clear() {
        for (auto &part : parts_) part = {};
    }

private:
    static constexpr uint32_t lifetime_ms = 2000;
    static constexpr size_t max_groups = 4;
    static constexpr size_t max_body = 1475;
    static constexpr uint32_t fingerprint_xor = 0x5354554e;

    struct Route {
        bool indication = false;
        bool has_fingerprint = false;
        uint16_t channel = 0;
        std::array<uint8_t, 8> peer{};
        uint16_t seq = 0;

        bool operator==(const Route &other) const {
            return indication == other.indication && channel == other.channel &&
                   has_fingerprint == other.has_fingerprint && peer == other.peer && seq == other.seq;
        }
    };

    struct Wrapper {
        size_t start = 0;
        size_t size = 0;
        size_t data_length_at = 0;
        Route route;
    };

    struct Partial {
        bool active = false;
        uint32_t expires = 0;
        Route route;
        size_t total = 0;
        size_t count = 0;
        size_t header_size = 0;
        size_t prefix_size = 0;
        std::array<uint8_t, 25> header{};
        std::array<uint8_t, 64> prefix{};
        std::array<uint8_t, max_body> body{};
        std::array<uint8_t, (max_body + 7) / 8> seen{};
    };

    static bool parse_wrapper(std::string_view packet, Wrapper &out) {
        if (packet.size() >= 4 && u16(packet, 0) >= 0x4000 && u16(packet, 0) <= 0x7fff) {
            const size_t length = u16(packet, 2);
            if (packet.size() != 4 + length && packet.size() != 4 + ((length + 3) & ~size_t(3))) return false;
            out.start = 4;
            out.size = length;
            out.route.channel = u16(packet, 0);
            return true;
        }
        if (packet.size() < 20 || u16(packet, 0) != 0x0017 ||
            u16(packet, 2) != packet.size() - 20 || (u16(packet, 2) & 3) != 0 ||
            (uint32_t(u16(packet, 4)) << 16 | u16(packet, 6)) != 0x2112a442) return false;

        bool has_peer = false, has_data = false;
        for (size_t at = 20; at + 4 <= packet.size();) {
            const uint16_t attr = u16(packet, at), length = u16(packet, at + 2);
            const size_t next = at + 4 + ((length + 3u) & ~3u);
            if (next > packet.size()) return false;
            if (attr == 0x0012) {
                if (has_peer || has_data || length != 8 || uint8_t(packet[at + 5]) != 1) return false;
                for (size_t i = 0; i < out.route.peer.size(); ++i) out.route.peer[i] = uint8_t(packet[at + 4 + i]);
                has_peer = true;
            } else if (attr == 0x0013) {
                if (!has_peer || has_data || !length) return false;
                out.start = at + 4;
                out.size = length;
                out.data_length_at = at + 2;
                has_data = true;
            } else if (attr == 0x8028) {
                if (length != 4 || next != packet.size() || !has_data ||
                    (u32(packet, at + 4) ^ fingerprint_xor) != crc32(packet.data(), at)) return false;
                out.route.has_fingerprint = true;
            } else {
                return false;
            }
            at = next;
        }
        if (!has_peer || !has_data) return false;
        out.route.indication = true;
        return true;
    }

    static uint16_t u16(std::string_view b, size_t i) {
        return (uint16_t(uint8_t(b[i])) << 8) | uint8_t(b[i + 1]);
    }
    static uint32_t u32(std::string_view b, size_t i) {
        return (uint32_t(uint8_t(b[i])) << 24) | (uint32_t(uint8_t(b[i + 1])) << 16) |
               (uint32_t(uint8_t(b[i + 2])) << 8) | uint8_t(b[i + 3]);
    }
    static size_t u24(std::string_view b, size_t i) {
        return (size_t(uint8_t(b[i])) << 16) | (size_t(uint8_t(b[i + 1])) << 8) | uint8_t(b[i + 2]);
    }
    static void put_u24(std::array<uint8_t, 25> &b, size_t i, size_t value) {
        b[i] = uint8_t(value >> 16);
        b[i + 1] = uint8_t(value >> 8);
        b[i + 2] = uint8_t(value);
    }
    static void set_u16(std::string &b, size_t i, size_t value) {
        b[i] = char(value >> 8);
        b[i + 1] = char(value);
    }
    static bool seen(const Partial &part, size_t at) {
        return (part.seen[at / 8] & uint8_t(1u << (at % 8))) != 0;
    }
    static uint32_t crc32(const char *data, size_t size) {
        uint32_t crc = 0xffffffff;
        for (size_t i = 0; i < size; ++i) {
            crc ^= uint8_t(data[i]);
            for (int bit = 0; bit < 8; ++bit) crc = (crc >> 1) ^ (0xedb88320u & (0u - (crc & 1u)));
        }
        return ~crc;
    }
    void expire(uint32_t now) {
        for (auto &part : parts_) {
            if (part.active && int32_t(now - part.expires) >= 0) reset(part);
        }
    }
    Partial *find(const Route &route) {
        for (auto &part : parts_) {
            if (part.active && part.route == route) return &part;
        }
        return nullptr;
    }
    Partial *allocate() {
        for (auto &part : parts_) {
            if (!part.active) return &part;
        }
        return nullptr;
    }
    static void reset(Partial &part) { part = {}; }

    std::array<Partial, max_groups> parts_{};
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
