package main

import (
	"net"
	"testing"

	"github.com/pion/stun/v3"
)

// fakeSTUN answers Binding requests claiming the client is at ip.
func fakeSTUN(t *testing.T, ip string) string {
	t.Helper()
	sock, err := net.ListenUDP("udp4", &net.UDPAddr{IP: net.IPv4(127, 0, 0, 1)})
	if err != nil {
		t.Fatal(err)
	}
	t.Cleanup(func() { sock.Close() })
	go func() {
		buf := make([]byte, 1500)
		for {
			n, from, err := sock.ReadFromUDP(buf)
			if err != nil {
				return
			}
			req := &stun.Message{Raw: append([]byte(nil), buf[:n]...)}
			if req.Decode() != nil {
				continue
			}
			resp := stun.MustBuild(stun.NewTransactionIDSetter(req.TransactionID), stun.BindingSuccess,
				&stun.XORMappedAddress{IP: net.ParseIP(ip), Port: from.Port})
			sock.WriteToUDP(resp.Raw, from)
		}
	}()
	return sock.LocalAddr().String()
}

func usePublicIP(t *testing.T) {
	saved := currentPublicIP.Load()
	currentPublicIP.Store(nil)
	t.Cleanup(func() { currentPublicIP.Store(saved) })
}

func TestPublicIPFromAgreeingSTUNServers(t *testing.T) {
	a, b := fakeSTUN(t, "198.51.100.7"), fakeSTUN(t, "198.51.100.7")
	if ip, err := publicIPFromSTUN([]string{a, b}); err != nil || ip != "198.51.100.7" {
		t.Fatalf("%q %v", ip, err)
	}
	if _, err := publicIPFromSTUN([]string{a, fakeSTUN(t, "203.0.113.9")}); err == nil {
		t.Fatal("accepted disagreeing servers")
	}
	dead := "127.0.0.1:1"
	if ip, err := publicIPFromSTUN([]string{dead, a}); err != nil || ip != "198.51.100.7" {
		t.Fatalf("one server down: %q %v", ip, err)
	}
}

func TestRefreshKeepsLastGoodAddress(t *testing.T) {
	usePublicIP(t)
	answer, fail := "198.51.100.7", false
	source := func() (string, error) {
		if fail {
			return "", net.UnknownNetworkError("down")
		}
		return answer, nil
	}
	var changes []string
	changed := func(old, now string) { changes = append(changes, old+">"+now) }

	refreshPublicIP(source, changed)
	refreshPublicIP(source, changed)
	fail = true
	refreshPublicIP(source, changed)
	if publicIP() != "198.51.100.7" {
		t.Fatalf("lost the address on a failed lookup: %q", publicIP())
	}
	fail, answer = false, "203.0.113.9"
	refreshPublicIP(source, changed)
	if publicIP() != "203.0.113.9" || len(changes) != 2 || changes[1] != "198.51.100.7>203.0.113.9" {
		t.Fatalf("%q %v", publicIP(), changes)
	}
}

func TestPublicIPFlag(t *testing.T) {
	stunServers := []string{"stun.example:3478"}
	for value, refreshed := range map[string]bool{"": false, "198.51.100.7": false, "auto": true, "dns:gw.example": true} {
		source, err := publicIPSourceFor(value, stunServers)
		if err != nil || (source != nil) != refreshed {
			t.Errorf("%q: refreshed %v, %v", value, source != nil, err)
		}
	}
	for _, bad := range []string{"gw.example", "2001:db8::1", "dns:"} {
		if _, err := publicIPSourceFor(bad, stunServers); err == nil {
			t.Errorf("%q accepted", bad)
		}
	}
	if _, err := publicIPSourceFor("auto", nil); err == nil {
		t.Error("auto without STUN servers accepted")
	}
}
