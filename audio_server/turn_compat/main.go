package main

import (
	"flag"
	"log"
	"net"
	"net/netip"
	"sync"
	"time"
)

const (
	idleTimeout   = 45 * time.Second
	maxSessions   = 256
	maxPerAddress = 48
	maxDatagram   = 2048
	helloGrace    = 175 * time.Millisecond
)

type relaySession struct {
	conn         *net.UDPConn
	hello        helloJoiner
	pendingHello chan struct{}
}

type relay struct {
	public, upstream *net.UDPAddr
	front            *net.UDPConn
	mu               sync.Mutex
	sessions         map[netip.AddrPort]*relaySession
	byAddr           map[netip.Addr]int
}

func main() {
	listen := flag.String("listen", "0.0.0.0:3478", "public UDP listener")
	upstream := flag.String("upstream", "", "existing TURN server (host:port)")
	flag.Parse()
	if *upstream == "" {
		log.Fatal("-upstream is required")
	}
	resolve := func(addr string) *net.UDPAddr {
		resolved, err := net.ResolveUDPAddr("udp4", addr)
		if err != nil {
			log.Fatal(err)
		}
		return resolved
	}
	r := &relay{public: resolve(*listen), upstream: resolve(*upstream),
		sessions: make(map[netip.AddrPort]*relaySession), byAddr: make(map[netip.Addr]int)}
	log.Fatal(r.serve())
}

func (r *relay) serve() error {
	var err error
	r.front, err = net.ListenUDP("udp4", r.public)
	if err != nil {
		return err
	}
	defer r.front.Close()
	log.Printf("TURN compatibility listener %s -> %s", r.front.LocalAddr(), r.upstream)
	buf := make([]byte, maxDatagram+1)
	for {
		n, source, err := r.front.ReadFromUDPAddrPort(buf)
		if err != nil {
			return err
		}
		if n > maxDatagram {
			continue
		}
		source = netip.AddrPortFrom(source.Addr().Unmap(), source.Port())
		session := r.session(source, buf[:n])
		if session == nil {
			continue
		}
		session.conn.SetReadDeadline(time.Now().Add(idleTimeout))
		if packet := session.hello.packet(buf[:n], time.Now()); packet != nil {
			session.send(packet)
		}
	}
}

func (s *relaySession) send(packet []byte) {
	if !isInitialHello(packet) {
		s.conn.Write(packet)
		return
	}
	// ICE success responses from the browser can follow its first DTLS packet.
	// Give the modem time to complete ICE before sending the large ClientHello;
	// later handshake flights and all audio packets bypass this timer.
	select {
	case s.pendingHello <- struct{}{}:
		copyOfPacket := append([]byte(nil), packet...)
		time.AfterFunc(helloGrace, func() {
			s.conn.Write(copyOfPacket)
			<-s.pendingHello
		})
	default: // A copy is already scheduled; the browser will retry if needed.
	}
}

func (r *relay) session(source netip.AddrPort, packet []byte) *relaySession {
	r.mu.Lock()
	defer r.mu.Unlock()
	if existing := r.sessions[source]; existing != nil {
		return existing
	}
	// Only an initial TURN Allocate may open a route. The existing TURN
	// server still handles all authentication and permission checks.
	if len(packet) < 28 || be.Uint16(packet) != 0x0003 || int(be.Uint16(packet[2:])) != len(packet)-20 ||
		be.Uint32(packet[4:]) != stunMagic || len(r.sessions) >= maxSessions || r.byAddr[source.Addr()] >= maxPerAddress {
		return nil
	}
	conn, err := net.DialUDP("udp4", nil, r.upstream)
	if err != nil {
		return nil
	}
	conn.SetReadDeadline(time.Now().Add(idleTimeout))
	s := &relaySession{conn: conn, hello: make(helloJoiner), pendingHello: make(chan struct{}, 1)}
	r.sessions[source] = s
	r.byAddr[source.Addr()]++
	go r.readUpstream(source, s)
	return s
}

func (r *relay) readUpstream(source netip.AddrPort, session *relaySession) {
	defer func() {
		r.mu.Lock()
		defer r.mu.Unlock()
		session.conn.Close()
		delete(r.sessions, source)
		r.byAddr[source.Addr()]--
		if r.byAddr[source.Addr()] == 0 {
			delete(r.byAddr, source.Addr())
		}
	}()
	buf := make([]byte, maxDatagram+1)
	for {
		n, err := session.conn.Read(buf)
		if err != nil {
			return
		}
		if n <= maxDatagram {
			r.front.WriteToUDPAddrPort(buf[:n], source)
			if allocationReleased(buf[:n]) {
				return
			}
		}
	}
}

// A zero-lifetime Refresh success from the connected upstream confirms that
// the browser has released its allocation. A mere request is not enough.
func allocationReleased(packet []byte) bool {
	if len(packet) < 20 || be.Uint16(packet) != 0x0104 || be.Uint32(packet[4:]) != stunMagic ||
		int(be.Uint16(packet[2:])) != len(packet)-20 {
		return false
	}
	for i := 20; i+4 <= len(packet); {
		n := int(be.Uint16(packet[i+2:]))
		next := i + 4 + ((n + 3) &^ 3)
		if next > len(packet) {
			return false
		}
		if be.Uint16(packet[i:]) == 0x000d {
			return n == 4 && be.Uint32(packet[i+4:]) == 0
		}
		i = next
	}
	return false
}
