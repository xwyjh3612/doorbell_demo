package main

import (
	"bytes"
	"encoding/binary"
	"hash/crc32"
	"time"
)

const (
	stunMagic       = 0x2112a442
	fingerprintXor  = 0x5354554e
	dtlsHelloHeader = 25 // DTLS record header (13) + handshake header (12)
	maxHello        = 1500 - dtlsHelloHeader
)

var be = binary.BigEndian

func uint24(b []byte) int { return int(b[0])<<16 | int(b[1])<<8 | int(b[2]) }

type helloRoute struct {
	channel uint16
	peer    string // TURN XOR-PEER-ADDRESS, encoded with the constant IPv4 STUN mask
	seq     uint16
}

type partialHello struct {
	until  time.Time
	header []byte
	prefix []byte
	body   []byte
	seen   []bool
	count  int
}

type helloJoiner map[helloRoute]*partialHello

func isInitialHello(packet []byte) bool {
	start, size, _ := helloPayload(packet)
	if size < dtlsHelloHeader {
		return false
	}
	record := packet[start : start+size]
	return record[0] == 22 && record[1] == 0xfe && record[13] == 1 &&
		be.Uint16(record[3:5]) == 0 && be.Uint16(record[17:19]) == 0
}

// The ESP32 DTLS server expects a single initial ClientHello record even when
// browsers send several fragments. Join that plaintext record only; all later
// handshake and SRTP traffic passes through without inspection or modification.
// A nil result means a valid fragment is waiting for the rest of the message.
func (j helloJoiner) packet(packet []byte, now time.Time) []byte {
	start, size, route := helloPayload(packet)
	if size < dtlsHelloHeader {
		return packet
	}
	record := packet[start : start+size]
	if record[0] != 22 || record[1] != 0xfe || (record[2] != 0xfd && record[2] != 0xff) ||
		be.Uint16(record[3:5]) != 0 || int(be.Uint16(record[11:13])) != size-13 || record[13] != 1 {
		return packet
	}
	total, offset, length := uint24(record[14:17]), uint24(record[19:22]), uint24(record[22:25])
	if total == length || total > maxHello || length != size-dtlsHelloHeader || length == 0 || offset+length > total {
		return packet
	}
	route.seq = be.Uint16(record[17:19])
	for key, part := range j {
		if !now.Before(part.until) {
			delete(j, key)
		}
	}
	part := j[route]
	if part == nil || len(part.body) != total {
		if part == nil && len(j) >= 4 {
			return packet
		}
		part = &partialHello{until: now.Add(2 * time.Second), body: make([]byte, total), seen: make([]bool, total)}
		j[route] = part
	}
	for i, value := range record[dtlsHelloHeader:] {
		pos := offset + i
		if part.seen[pos] {
			if part.body[pos] != value {
				delete(j, route)
				return nil // Leave retransmission to the browser if fragments conflict.
			}
			continue
		}
		part.body[pos], part.seen[pos] = value, true
		part.count++
	}
	if offset == 0 {
		part.header = bytes.Clone(record[:dtlsHelloHeader])
		part.prefix = bytes.Clone(packet[:start])
	}
	if part.count != total || part.header == nil {
		return nil
	}
	delete(j, route)
	be.PutUint16(part.header[11:13], uint16(total+12))
	part.header[22], part.header[23], part.header[24] = 0, byte(total>>8), byte(total)
	result := append(append(part.prefix, part.header...), part.body...)
	if route.channel != 0 {
		be.PutUint16(result[2:4], uint16(total+dtlsHelloHeader))
	} else {
		// TURN Send indications need no MESSAGE-INTEGRITY. Only handle the
		// expected DATA, XOR-PEER-ADDRESS and optional FINGERPRINT attributes.
		be.PutUint16(result[start-2:start], uint16(total+dtlsHelloHeader))
		result = append(result, make([]byte, (-len(result))&3)...)
		if route.peer[0] == 1 { // Original Send indication carried a fingerprint.
			result = append(result, 0x80, 0x28, 0, 4, 0, 0, 0, 0)
			be.PutUint16(result[2:4], uint16(len(result)-20))
			be.PutUint32(result[len(result)-4:], crc32.ChecksumIEEE(result[:len(result)-8])^fingerprintXor)
		} else {
			be.PutUint16(result[2:4], uint16(len(result)-20))
		}
	}
	return result
}

func helloPayload(packet []byte) (start, size int, route helloRoute) {
	if len(packet) < 4 {
		return
	}
	typ, length := be.Uint16(packet), int(be.Uint16(packet[2:]))
	if typ >= 0x4000 && typ <= 0x7fff && (len(packet) == 4+length || len(packet) == 4+((length+3)&^3)) {
		return 4, length, helloRoute{channel: typ}
	}
	if typ != 0x0016 || len(packet) < 20 || len(packet) != 20+length || be.Uint32(packet[4:8]) != stunMagic {
		return
	}
	var peerAddr []byte
	var dataStart, dataLen int
	var hasFingerprint byte
	for i := 20; i < len(packet); {
		if len(packet)-i < 4 {
			return
		}
		attr, n := be.Uint16(packet[i:]), int(be.Uint16(packet[i+2:]))
		next := i + 4 + ((n + 3) &^ 3)
		if next > len(packet) {
			return
		}
		switch attr {
		case 0x0012: // XOR-PEER-ADDRESS (IPv4). Must precede DATA.
			if peerAddr != nil || dataStart != 0 || n != 8 || packet[i+5] != 1 {
				return
			}
			peerAddr = packet[i+4 : i+4+n]
		case 0x0013:
			if peerAddr == nil || dataStart != 0 {
				return
			}
			dataStart, dataLen = i+4, n
		case 0x8028:
			if n != 4 || next != len(packet) || be.Uint32(packet[i+4:]) != crc32.ChecksumIEEE(packet[:i])^fingerprintXor {
				return
			}
			hasFingerprint = 1
		default:
			return
		}
		i = next
	}
	if dataStart != 0 {
		return dataStart, dataLen, helloRoute{peer: string([]byte{hasFingerprint}) + string(peerAddr)}
	}
	return
}
