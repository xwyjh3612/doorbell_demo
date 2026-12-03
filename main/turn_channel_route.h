#pragma once

#include <array>
#include <cstdint>
#include <cstring>
#include <string_view>

// Preserve the confirmed TURN channel and IPv4 peer together. IPv4's
// XOR-PEER-ADDRESS is independent of the STUN transaction ID.
struct TurnChannelRoute {
    uint16_t number = 0;
    std::array<uint8_t, 12> peer{};

    static uint16_t read(const uint8_t *p) { return uint16_t(p[0]) << 8 | p[1]; }
    static void put(uint8_t *p, uint16_t n) { p[0] = n >> 8; p[1] = n & 0xff; }

    static TurnChannelRoute from_bind(const uint8_t *packet, size_t size) {
        TurnChannelRoute route;
        bool has_peer = false;
        for (size_t at = 20; at + 4 <= size;) {
            const auto *attr = packet + at;
            const size_t n = read(attr + 2), next = at + 4 + ((n + 3) & ~size_t(3));
            if (next > size) return {};
            if (read(attr) == 0x000c && n == 4) route.number = read(attr + 4);
            if (read(attr) == 0x0012 && n == 8 && attr[5] == 0x01) {
                memcpy(route.peer.data(), attr, route.peer.size());
                has_peer = true;
            }
            at = next;
        }
        return has_peer && route.number >= 0x4000 && route.number <= 0x7fff ? route : TurnChannelRoute{};
    }

    bool same_peer(const TurnChannelRoute &other) const {
        return number && number == other.number && peer == other.peer;
    }

    static bool nearing_expiry(uint32_t now, uint32_t confirmed_at) {
        // ChannelBind lasts 600 s. Leave 30 s for clock and delivery jitter.
        return now - confirmed_at >= 570000;
    }

    static constexpr size_t max_wire = 1432;
    size_t encode_indication(const uint8_t *packet, size_t size, const uint8_t *transaction,
                             std::array<uint8_t, max_wire> &out) const {
        if (size < 4 || !number || read(packet) != number) return 0;
        const size_t payload = read(packet + 2), padded = (payload + 3) & ~size_t(3);
        if (!payload || (size != payload + 4 && size != padded + 4) || 36 + padded > out.size()) return 0;
        put(out.data(), 0x0016); // TURN Send Indication
        put(out.data() + 2, 16 + padded);
        memcpy(out.data() + 4, "\x21\x12\xa4\x42", 4);
        memcpy(out.data() + 8, transaction, 12);
        memcpy(out.data() + 20, peer.data(), peer.size());
        put(out.data() + 32, 0x0013); // DATA
        put(out.data() + 34, payload);
        memcpy(out.data() + 36, packet + 4, payload);
        memset(out.data() + 36 + payload, 0, padded - payload);
        return 36 + padded;
    }

    static unsigned error_code(std::string_view packet) {
        const auto *p = reinterpret_cast<const uint8_t *>(packet.data());
        for (size_t at = 20; at + 4 <= packet.size();) {
            const auto *attr = p + at;
            const size_t n = read(attr + 2), next = at + 4 + ((n + 3) & ~size_t(3));
            if (next > packet.size()) break;
            if (read(attr) == 0x0009 && n >= 4) return (attr[6] & 7) * 100u + attr[7];
            at = next;
        }
        return 0;
    }
};
