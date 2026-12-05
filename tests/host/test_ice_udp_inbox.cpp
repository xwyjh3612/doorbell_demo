#include "ice_udp_inbox.h"
#include "latest_udp_packet.h"
#include "usb_ice_peer_probe.h"

#include <cassert>
#include <cstdio>

static std::string bytes(std::initializer_list<uint8_t> values) {
    return std::string(reinterpret_cast<const char*>(values.begin()), values.size());
}

int main() {
    const auto binding_ok = bytes({1, 1, 0, 0, 0x21, 0x12, 0xa4, 0x42, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1});
    auto turn_bind_ok = binding_ok;
    turn_bind_ok[1] = 9;
    const auto turn_channel = bytes({0x40, 1, 0, 20}) + binding_ok;
    auto second_bind_ok = turn_bind_ok;
    second_bind_ok.back() = 2;
    const auto turn_indication = bytes({0, 0x17, 0, 24, 0x21, 0x12, 0xa4, 0x42, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
                                        0, 0x13, 0, 20}) + binding_ok;
    const auto rtp_old = bytes({0x80, 111, 0, 72, 0, 0, 0, 72, 1, 2, 3, 4});
    const auto rtp_new = bytes({0x80, 111, 0, 73, 0, 0, 0, 73, 1, 2, 3, 4});
    const auto turn_audio = bytes({0x40, 1, 0, 12}) + rtp_new;
    assert(IceUdpInbox::is_control(binding_ok) && IceUdpInbox::is_control(turn_bind_ok));
    assert(IceUdpInbox::is_control(turn_channel) && IceUdpInbox::is_control(turn_indication));
    assert(!IceUdpInbox::is_control(turn_audio) && !IceUdpInbox::is_control(rtp_old));
    assert(!IceUdpInbox::is_control(turn_indication.substr(0, turn_indication.size() - 1)));
    IceUdpInbox ice;
    LatestUdpPacket media;
    for (const auto& packet : {binding_ok, turn_bind_ok, rtp_old, turn_channel, rtp_new, turn_indication}) {
        if (IceUdpInbox::is_control(packet)) assert(ice.enqueue(packet));
        else media.publish(packet);
    }
    assert(!ice.enqueue(turn_channel));
    std::string result;
    for (const auto& expected : {binding_ok, turn_bind_ok, turn_channel, turn_indication})
        assert(ice.take(result) && result == expected);
    assert(!ice.take(result));
    assert(media.take(result) && result == rtp_new);
    assert(!media.take(result));
    assert(ice.enqueue(binding_ok) && ice.take(result) && result == binding_ok);

    IceChannelBindGate gate;
    result = turn_bind_ok;
    assert(gate.hold(result, 1000) && !gate.take_ready(result, 1001));
    result = binding_ok; // a bare STUN reply does not confirm the relayed peer
    assert(!gate.hold(result, 1010) && !gate.take_ready(result, 1010));
    result = second_bind_ok;
    assert(gate.hold(result, 1040) && !gate.take_ready(result, 1041));
    result = turn_indication;
    assert(!gate.hold(result, 1060) && result == turn_indication);
    assert(gate.take_ready(result, 1060) && result == turn_bind_ok);
    assert(gate.take_ready(result, 1061) && result == second_bind_ok);
    assert(!gate.hold(result, 1061));

    IceChannelBindGate no_peer_reply;
    assert(no_peer_reply.hold(result, 2000));
    result = turn_bind_ok;
    assert(no_peer_reply.hold(result, 2300));
    assert(!no_peer_reply.take_ready(result, 2349));
    assert(no_peer_reply.take_ready(result, 2350) && result == second_bind_ok);
    assert(no_peer_reply.take_ready(result, 2350) && result == turn_bind_ok);
    assert(!no_peer_reply.hold(result, 2350));

    // Batch 27: relay confirmation arrived first; the prior gate released it
    // at 350 ms and the agent failed immediately without starting DTLS.
    auto probe = turn_indication;
    probe[1] = 0x16;
    probe[turn_indication.size() - 20] = 0;
    auto newer_probe = probe;
    newer_probe.back() = 2;
    assert(IceUdpInbox::is_peer_binding_probe(probe));
    assert(!IceUdpInbox::is_peer_binding_probe(turn_indication));
    UsbIcePeerProbe retry;
    retry.sent(probe);
    IceChannelBindGate usb(UsbIcePeerProbe::grace_ms);
    result = turn_bind_ok;
    assert(usb.hold(result, 1000));
    retry.sent(newer_probe);
    retry.sent(turn_audio);
    assert(retry.wait_ms(usb.remaining(1249)) == 1);
    assert(retry.retry(usb.remaining(1249)).empty());
    assert(retry.retry(usb.remaining(1250)) == newer_probe);
    assert(retry.retry(usb.remaining(1350)).empty());
    assert(!usb.take_ready(result, 1350));
    result = turn_indication;
    assert(!usb.hold(result, 1720)); // deliver the peer response first
    assert(usb.take_ready(result, 1720) && result == turn_bind_ok);

    IceChannelBindGate no_usb_reply(UsbIcePeerProbe::grace_ms);
    assert(no_usb_reply.hold(result, 1000));
    assert(!no_usb_reply.take_ready(result, 2099));
    assert(no_usb_reply.take_ready(result, 2100) && result == turn_bind_ok);
    UsbIcePeerProbe already_connected;
    already_connected.sent(probe);
    already_connected.stop();
    assert(already_connected.retry(850).empty());

    // The same complete record with a TURN wrapper exceeds the vendor's
    // scratch capacity. It is passed through without a truncated wrapper.
    std::string hello(1401, '\0');
    hello.replace(0, 3, bytes({22, 0xfe, 0xfd}));
    hello.replace(11, 2, bytes({5, 108})); // 1401 - 13 = 1388
    auto wrapped = turn_indication.substr(0, 20);
    wrapped.replace(2, 2, bytes({5, 140})); // 12 + 4 + 1404, including padding
    wrapped += bytes({0, 0x12, 0, 8, 0, 1, 0, 0, 0, 0, 0, 0});
    wrapped += bytes({0, 0x13, 5, 121}) + hello + std::string(3, '\0');
    assert(IceUdpInbox::for_peer(wrapped, 16717) == hello);
    assert(IceUdpInbox::for_peer(wrapped, 1400).empty());
    assert(IceUdpInbox::for_peer(wrapped.substr(0, wrapped.size() - 1), 16717).empty());
    auto on_channel = bytes({0x40, 1, 5, 121}) + hello;
    assert(IceUdpInbox::is_dtls_control(hello));
    assert(IceUdpInbox::is_dtls_control(wrapped));
    assert(IceUdpInbox::is_dtls_control(on_channel));
    assert(!IceUdpInbox::is_dtls_control(wrapped.substr(0, wrapped.size() - 1)));
    assert(!IceUdpInbox::is_dtls_control(turn_audio));
    IceUdpInbox handshake;
    for (const auto& packet : {wrapped, rtp_old, on_channel, turn_audio}) {
        if (IceUdpInbox::is_dtls_control(packet)) assert(handshake.enqueue(packet));
        else media.publish(packet);
    }
    assert(handshake.take(result) && result == wrapped);
    assert(handshake.take(result) && result == on_channel);
    assert(media.take(result) && result == turn_audio);
    assert(!media.take(result) && !handshake.take(result));
    assert(IceUdpInbox::for_peer(on_channel, 16717) == hello);
    assert(IceUdpInbox::for_peer(on_channel, 1400).empty());
    assert(IceUdpInbox::for_peer(hello, 16717) == hello);
    on_channel[5] = '\0';
    assert(IceUdpInbox::for_peer(on_channel, 16717).empty());
    const std::string at_limit(1400, '\0');
    assert(IceUdpInbox::for_peer(at_limit, 1400) == at_limit);
    assert(IceUdpInbox::for_peer(at_limit, 1399).empty());
    std::puts("PASS: bounded TURN confirmation ordering; media keeps only the newest packet");
}
