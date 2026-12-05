package main

import (
	"encoding/base64"
	"encoding/json"
	"net"
	"testing"
)

func TestChainPackets(t *testing.T) {
	useMesh(t)
	saved := chains
	chains = &chainRegistry{streams: map[uint64]*chainStream{}, waiting: map[uint64]chan peerMessage{}}
	t.Cleanup(func() { chains = saved })

	peer := encodePeerKey(pubOf(newTestKey(t)))
	key := []byte("0123456789abcdef0123456789abcdef")
	mesh.setRoster([]meshPeer{{Key: peer, Name: "eu", PairKey: base64.StdEncoding.EncodeToString(key)}})
	var got [][]byte
	chains.add(&chainStream{id: 7, peer: peer, onData: func(p []byte) { got = append(got, p) }})
	from := &net.UDPAddr{IP: net.IPv4(198, 51, 100, 1), Port: 3478}

	if !receiveChainPacket(chainPacket(key, 7, []byte("game")), from) || len(got) != 1 || string(got[0]) != "game" {
		t.Fatalf("authentic packet: %q", got)
	}
	if s := chains.get(7); s.addr == nil || !s.addr.IP.Equal(from.IP) {
		t.Fatal("replies don't go back where the packet came from")
	}
	forged := chainPacket(key, 7, []byte("game"))
	forged[len(forged)-1] ^= 1
	for name, pkt := range map[string][]byte{
		"tampered":   forged,
		"wrong key":  chainPacket([]byte("another key"), 7, []byte("x")),
		"unknown id": chainPacket(key, 8, []byte("x")),
		"too short":  []byte("CGRL1234"),
	} {
		receiveChainPacket(pkt, from)
		if len(got) != 1 {
			t.Fatalf("%s delivered", name)
		}
	}
	if receiveChainPacket([]byte("COFFEE-REG-PUNCH:x"), from) {
		t.Fatal("claimed a registration punch")
	}
}

func TestForwardStampsSender(t *testing.T) {
	useMesh(t)
	var delivered peerMessage
	eu, _ := rosterLink(t, "eu")
	asia, _ := rosterLink(t, "asia")
	asia.writer = func(m peerMessage) error { delivered = m; return nil }

	inner, _ := json.Marshal(peerMessage{Type: "chain-open", Chain: 3, From: "someone else", ServerID: "s"})
	forward(eu, peerMessage{Type: "peer-forward", To: encodePeerKey(asia.key), Inner: inner})
	if delivered.Type != "chain-open" || delivered.From != encodePeerKey(eu.key) {
		t.Fatalf("got %+v", delivered)
	}
	delivered = peerMessage{}
	nested, _ := json.Marshal(peerMessage{Type: "peer-forward", To: encodePeerKey(asia.key)})
	forward(eu, peerMessage{Type: "peer-forward", To: encodePeerKey(asia.key), Inner: nested})
	if delivered.Type != "" {
		t.Fatal("forwarded a forward")
	}
}

func TestChainTargets(t *testing.T) {
	useMesh(t)
	useFederation(t)
	saved := chainJoins
	t.Cleanup(func() { chainJoins = saved })
	home := encodePeerKey(pubOf(newTestKey(t)))
	federation.remotes = map[string]remoteServerInfo{
		"relay-only": {Key: home, Transports: []string{transportRelay}},
		"direct":     {Key: home, Transports: []string{transportRelay, transportDirect}},
		"hosted":     {Key: home, Transports: []string{transportWebRTC}},
	}
	chainJoins = true
	if findChainTarget("relay-only") != nil {
		t.Fatal("chained without a pair key for the home gateway")
	}
	mesh.setRoster([]meshPeer{{Key: home, PairKey: "k"}})
	if target := findChainTarget("relay-only"); target == nil || target.home != home {
		t.Fatalf("relay-only server not chained: %+v", target)
	}
	for _, id := range []string{"direct", "hosted", "unknown"} {
		if findChainTarget(id) != nil {
			t.Errorf("%s chained", id)
		}
	}
	chainJoins = false
	if findChainTarget("relay-only") != nil {
		t.Fatal("chained with -chain-joins off")
	}
}
