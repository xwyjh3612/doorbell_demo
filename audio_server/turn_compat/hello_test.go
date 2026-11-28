package main

import (
	"bytes"
	"hash/crc32"
	"testing"
	"time"
)

func fragment(body []byte, total, offset int) []byte {
	header := make([]byte, dtlsHelloHeader)
	header[0], header[1], header[2], header[13] = 22, 0xfe, 0xfd, 1
	be.PutUint16(header[11:13], uint16(len(body)+12))
	be.PutUint16(header[15:17], uint16(total))
	be.PutUint16(header[20:22], uint16(offset))
	be.PutUint16(header[23:25], uint16(len(body)))
	return append(header, body...)
}

func channel(number uint16, record []byte) []byte {
	packet := make([]byte, 4, len(record)+4)
	be.PutUint16(packet, number)
	be.PutUint16(packet[2:], uint16(len(record)))
	return append(packet, record...)
}

func indication(record []byte) []byte {
	packet := make([]byte, 20)
	be.PutUint16(packet, 0x0016)
	be.PutUint32(packet[4:], stunMagic)
	packet = append(packet, 0, 0x12, 0, 8, 0, 1, 0x42, 0, 0, 0, 0, 0, 0, 0x13, 0, 0)
	be.PutUint16(packet[34:], uint16(len(record)))
	packet = append(packet, record...)
	packet = append(packet, make([]byte, (-len(packet))&3)...)
	packet = append(packet, 0x80, 0x28, 0, 4, 0, 0, 0, 0)
	be.PutUint16(packet[2:], uint16(len(packet)-20))
	be.PutUint32(packet[len(packet)-4:], crc32.ChecksumIEEE(packet[:len(packet)-8])^fingerprintXor)
	return packet
}

func TestJoinClientHello(t *testing.T) {
	body := bytes.Repeat([]byte{0x33, 0xa1, 0xf0, 0x92, 0x10}, 289)
	for name, wrap := range map[string]func([]byte) []byte{
		"ChannelData":     func(record []byte) []byte { return channel(0x4001, record) },
		"Send indication": indication,
	} {
		t.Run(name, func(t *testing.T) {
			j := make(helloJoiner)
			now := time.Now()
			second := wrap(fragment(body[1175:], len(body), 1175))
			if j.packet(second, now) != nil || j.packet(second, now) != nil {
				t.Fatal("unexpected forwarding before the first fragment")
			}
			got := j.packet(wrap(fragment(body[:1175], len(body), 0)), now)
			if want := wrap(fragment(body, len(body), 0)); !bytes.Equal(got, want) {
				t.Fatalf("reassembled record differs: got %d bytes, want %d", len(got), len(want))
			}
		})
	}
}

func TestPassThroughAndIsolateFragments(t *testing.T) {
	j := make(helloJoiner)
	now := time.Now()
	first := channel(0x4001, fragment([]byte{1, 2}, 4, 0))
	second := channel(0x4002, fragment([]byte{3, 4}, 4, 2))
	if j.packet(first, now) != nil || j.packet(second, now) != nil {
		t.Fatal("fragments from different channels were joined")
	}
	if j.packet(channel(0x4001, fragment([]byte{3, 4}, 4, 2)), now.Add(3*time.Second)) != nil {
		t.Fatal("joined expired fragments")
	}
	srtp := channel(0x4001, bytes.Repeat([]byte{0x80}, 96))
	whole := channel(0x4001, fragment([]byte{1, 2, 3, 4}, 4, 0))
	bad := indication(fragment([]byte{3, 4}, 4, 2))
	bad[len(bad)-1] ^= 1 // Must not rewrite an invalid fingerprint.
	for _, packet := range [][]byte{srtp, whole, bad} {
		if got := j.packet(packet, now); !bytes.Equal(got, packet) {
			t.Fatal("modified an ordinary or invalid packet")
		}
	}
}

func TestReleasedAllocation(t *testing.T) {
	packet := make([]byte, 28)
	be.PutUint16(packet, 0x0104)
	be.PutUint16(packet[2:], 8)
	be.PutUint32(packet[4:], stunMagic)
	be.PutUint16(packet[20:], 0x000d)
	be.PutUint16(packet[22:], 4)
	if !allocationReleased(packet) || allocationReleased(packet[:25]) {
		t.Fatal("zero lifetime was not distinguished from a truncated packet")
	}
	packet[27] = 1
	if allocationReleased(packet) {
		t.Fatal("released a still active TURN allocation")
	}
	packet[27], packet[0] = 0, 0
	if allocationReleased(packet) {
		t.Fatal("released a route before the upstream confirmed it")
	}
}
