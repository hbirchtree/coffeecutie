package main

import (
	"net"
	"sync"
	"time"

	"github.com/pion/stun/v3"
)

// Clients time a gateway before connecting by sending plain STUN Binding
// requests to its challenge port; a browser does it by listing the gateway as
// an ICE server. The reply carries no FINGERPRINT, keeping it within 1.6x of
// the smallest request.

const (
	stunTrackedAddrs    = 8192
	stunGlobalPerSecond = 4096
)

type stunResponder struct {
	perAddr int // replies per address per second; 0 = disabled

	mu     sync.Mutex
	window time.Time
	counts map[string]int
	total  int
}

var stunProbe = &stunResponder{perAddr: 30}

// stunRateKey groups an IPv6 source by its /64, which one host can pick
// addresses from freely; an IPv4 address is already what its NAT shares.
func stunRateKey(ip net.IP) string {
	if v4 := ip.To4(); v4 != nil {
		return v4.String()
	}
	return ip.Mask(net.CIDRMask(64, 128)).String() + "/64"
}

// allow counts one reply against addr's budget for the current second.
func (s *stunResponder) allow(ip string, now time.Time) bool {
	s.mu.Lock()
	defer s.mu.Unlock()
	if now.Sub(s.window) >= time.Second {
		s.window, s.counts, s.total = now, map[string]int{}, 0
	}
	if s.total >= stunGlobalPerSecond {
		return false
	}
	n, seen := s.counts[ip]
	if !seen && len(s.counts) >= stunTrackedAddrs {
		return false
	}
	if n >= s.perAddr {
		return false
	}
	s.counts[ip] = n + 1
	s.total++
	return true
}

// reply builds the Binding success response for packet, or nil when packet
// is not a well-formed Binding request or addr is over budget.
func (s *stunResponder) reply(packet []byte, addr *net.UDPAddr, now time.Time) []byte {
	if s.perAddr <= 0 {
		return nil
	}
	req := &stun.Message{Raw: append([]byte(nil), packet...)}
	if err := req.Decode(); err != nil || req.Type != stun.BindingRequest {
		return nil
	}
	if !s.allow(stunRateKey(addr.IP), now) {
		return nil
	}
	if signed := mesh.answer(req, addr); signed != nil {
		return signed
	}
	resp, err := stun.Build(
		stun.NewTransactionIDSetter(req.TransactionID),
		stun.BindingSuccess,
		&stun.XORMappedAddress{IP: addr.IP, Port: addr.Port},
	)
	if err != nil {
		return nil
	}
	return resp.Raw
}

// answer handles packet if it is STUN, reporting whether it was.
func (s *stunResponder) answer(sock *net.UDPConn, packet []byte, addr *net.UDPAddr) bool {
	if !stun.IsMessage(packet) {
		return false
	}
	if resp := s.reply(packet, addr, time.Now()); resp != nil {
		sock.WriteToUDP(resp, addr)
	}
	return true
}
