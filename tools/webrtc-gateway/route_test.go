package main

import (
	"testing"
	"time"
)

func TestParseRTTHints(t *testing.T) {
	got := parseRTTHints("abcdefghijk:12.5,short:3,abcdefghijz:x,abcdefghijy:-1,abcdefghijw:20,abcdefghijv:0")
	if len(got) != 3 || got["abcdefghijv"] != 0 || got["abcdefghijk"] != 12500*time.Microsecond || got["abcdefghijw"] != 20*time.Millisecond {
		t.Fatalf("%v", got)
	}
}

// routeWorld is a regional gateway (self) that lists a server held at home,
// and knows a third gateway far.
type routeWorld struct {
	self, home, far string
}

func newRouteWorld(t *testing.T, transports ...string) routeWorld {
	useMesh(t)
	useFederation(t)
	w := routeWorld{selfKey(), encodePeerKey(pubOf(newTestKey(t))), encodePeerKey(pubOf(newTestKey(t)))}
	mesh.setRoster([]meshPeer{
		{Key: w.home, Name: "home", Addr: "198.51.100.1:3478", PairKey: "k1", URL: "wss://home.example.com"},
		{Key: w.far, Name: "far", Addr: "198.51.100.2:3478", PairKey: "k2", URL: "wss://far.example.com"},
	})
	federation.remotes = map[string]remoteServerInfo{"s": {Key: w.home, Transports: transports}}
	federation.homes = map[string]string{"s": "wss://home.example.com"}
	return w
}

func (w routeWorld) measure(peer string, rtt time.Duration) {
	mesh.mu.Lock()
	mesh.rtts[peer] = &rttStats{}
	mesh.mu.Unlock()
	mesh.rtts[peer].recordRTT(rtt)
}

func hints(pairs map[string]time.Duration) map[string]time.Duration {
	out := map[string]time.Duration{}
	for key, d := range pairs {
		out[gatewayID(key)] = d
	}
	return out
}

func TestRouteChainsRelayOnlyServerWhenFaster(t *testing.T) {
	w := newRouteWorld(t, transportRelay)
	w.measure(w.home, 190*time.Millisecond)

	if d := decideRoute("s", nil); d.chain != nil || d.handoff != "wss://home.example.com" {
		t.Fatalf("no numbers: %+v", d)
	}
	if d := decideRoute("s", hints(map[string]time.Duration{w.self: 15 * time.Millisecond, w.home: 280 * time.Millisecond})); d.chain == nil {
		t.Fatalf("15+190 against 280 not chained: %+v", d)
	}
	// 50+50 against 100 is inside the margin.
	w.measure(w.home, 50*time.Millisecond)
	if d := decideRoute("s", hints(map[string]time.Duration{w.self: 50 * time.Millisecond, w.home: 100 * time.Millisecond})); d.chain != nil {
		t.Fatal("chained for a win inside the margin")
	}
}

func TestRouteSendsDirectServersHome(t *testing.T) {
	w := newRouteWorld(t, transportRelay, transportDirect)
	w.measure(w.home, 190*time.Millisecond)
	d := decideRoute("s", hints(map[string]time.Duration{w.self: 15 * time.Millisecond, w.home: 280 * time.Millisecond}))
	if d.chain != nil || d.handoff != "wss://home.example.com" {
		t.Fatalf("a server players can reach directly was chained: %+v", d)
	}
}

func TestRouteHandsOffToANearerGateway(t *testing.T) {
	w := newRouteWorld(t, transportRelay)
	w.measure(w.home, 190*time.Millisecond)
	mesh.mu.Lock()
	mesh.matrix[w.far] = map[string]meshSample{w.home: {100 * time.Millisecond, time.Now()}}
	mesh.mu.Unlock()
	d := decideRoute("s", hints(map[string]time.Duration{
		w.self: 200 * time.Millisecond, w.home: 280 * time.Millisecond, w.far: 10 * time.Millisecond,
	}))
	if d.chain != nil || d.handoff != "wss://far.example.com" {
		t.Fatalf("got %+v", d)
	}
}
