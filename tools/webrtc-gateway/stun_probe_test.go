package main

import (
	"fmt"
	"net"
	"testing"
	"time"

	"github.com/pion/stun/v3"
)

func TestSTUNBindingOverUDP(t *testing.T) {
	sock, err := net.ListenUDP("udp", &net.UDPAddr{IP: net.IPv4(127, 0, 0, 1)})
	if err != nil {
		t.Fatal(err)
	}
	defer sock.Close()
	responder := &stunResponder{perAddr: 10}
	go func() {
		buf := make([]byte, 256)
		for {
			n, addr, err := sock.ReadFromUDP(buf)
			if err != nil {
				return
			}
			responder.answer(sock, buf[:n], addr)
		}
	}()

	conn, err := net.DialUDP("udp", nil, sock.LocalAddr().(*net.UDPAddr))
	if err != nil {
		t.Fatal(err)
	}
	defer conn.Close()
	client, err := stun.NewClient(conn)
	if err != nil {
		t.Fatal(err)
	}
	defer client.Close()

	var mapped stun.XORMappedAddress
	var callErr error
	start := time.Now()
	if err := client.Do(stun.MustBuild(stun.TransactionID, stun.BindingRequest), func(ev stun.Event) {
		if callErr = ev.Error; callErr == nil {
			callErr = mapped.GetFrom(ev.Message)
		}
	}); err != nil {
		t.Fatal(err)
	}
	if callErr != nil {
		t.Fatal(callErr)
	}
	local := conn.LocalAddr().(*net.UDPAddr)
	if !mapped.IP.Equal(local.IP) || mapped.Port != local.Port {
		t.Fatalf("mapped %s, want %s", mapped.String(), local)
	}
	t.Logf("probe RTT %s", time.Since(start))
}

func TestSTUNReplyIgnoresOtherMessages(t *testing.T) {
	r := &stunResponder{perAddr: 10}
	addr := &net.UDPAddr{IP: net.IPv4(192, 0, 2, 1), Port: 5000}
	now := time.Now()
	indication := stun.MustBuild(stun.TransactionID, stun.NewType(stun.MethodBinding, stun.ClassIndication))
	if r.reply(indication.Raw, addr, now) != nil {
		t.Fatal("answered a Binding indication")
	}
	if r.reply([]byte("coffee-register-punch:x"), addr, now) != nil {
		t.Fatal("answered a non-STUN packet")
	}
	req := stun.MustBuild(stun.TransactionID, stun.BindingRequest)
	resp := r.reply(req.Raw, addr, now)
	if resp == nil {
		t.Fatal("no reply to a Binding request")
	}
	if len(resp) > len(req.Raw)*8/5 {
		t.Fatalf("reply %d bytes for a %d-byte request", len(resp), len(req.Raw))
	}
	if (&stunResponder{}).reply(req.Raw, addr, now) != nil {
		t.Fatal("disabled responder replied")
	}
}

func TestSTUNRateLimits(t *testing.T) {
	r := &stunResponder{perAddr: 3}
	now := time.Now()
	for i := 0; i < 3; i++ {
		if !r.allow("192.0.2.1", now) {
			t.Fatalf("reply %d refused", i)
		}
	}
	if r.allow("192.0.2.1", now) {
		t.Fatal("over the per-address budget")
	}
	if !r.allow("192.0.2.2", now) {
		t.Fatal("another address shares the budget")
	}
	if !r.allow("192.0.2.1", now.Add(time.Second)) {
		t.Fatal("budget did not refill")
	}

	r = &stunResponder{perAddr: 1}
	for i := 0; i < stunTrackedAddrs; i++ {
		r.allow(net.IPv4(10, byte(i>>16), byte(i>>8), byte(i)).String(), now)
	}
	if r.allow("192.0.2.9", now) {
		t.Fatal("tracked a new address past the cap")
	}
}

func TestSTUNRateKeyGroupsIPv6ByPrefix(t *testing.T) {
	cases := map[string]string{
		"203.0.113.7":                   "203.0.113.7",
		"::ffff:203.0.113.7":            "203.0.113.7",
		"2001:db8:1:2:aaaa:bbbb:cccc:1": "2001:db8:1:2::/64",
		"2001:db8:1:2::ffff":            "2001:db8:1:2::/64",
		"2001:db8:1:3::1":               "2001:db8:1:3::/64",
	}
	for in, want := range cases {
		if got := stunRateKey(net.ParseIP(in)); got != want {
			t.Errorf("%s: got %q, want %q", in, got, want)
		}
	}

	// Rotating through a /64 must not escape the per-address budget.
	r := &stunResponder{perAddr: 2}
	req := stun.MustBuild(stun.TransactionID, stun.BindingRequest)
	now := time.Now()
	answered := 0
	for i := 1; i <= 5; i++ {
		ip := net.ParseIP(fmt.Sprintf("2001:db8:1:2::%x", i))
		if r.reply(req.Raw, &net.UDPAddr{IP: ip, Port: 4000 + i}, now) != nil {
			answered++
		}
	}
	if answered != 2 {
		t.Fatalf("%d replies across one /64, want 2", answered)
	}
}
