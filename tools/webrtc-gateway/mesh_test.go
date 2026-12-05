package main

import (
	"net"
	"strings"
	"testing"
	"time"

	"github.com/pion/stun/v3"
)

func useMesh(t *testing.T) {
	t.Helper()
	saved, savedPeers, savedPeering := mesh, peerGateways, peering
	mesh = newMeshState()
	peerGateways = &peerRegistry{links: map[string]*peerLink{}}
	peering.key = newTestKey(t)
	t.Cleanup(func() { mesh, peerGateways, peering = saved, savedPeers, savedPeering })
}

// rosterLink records the rosters the master sends it.
func rosterLink(t *testing.T, name string) (*peerLink, *[]meshPeer) {
	got := &[]meshPeer{}
	link := &peerLink{name: name, key: pubOf(newTestKey(t)), role: peerRoleRegional, remoteAddr: "198.51.100.1:443"}
	link.writer = func(m peerMessage) error {
		if m.Type == "peer-roster" {
			*got = m.Roster
		}
		return nil
	}
	peerGateways.add(link)
	return link, got
}

func TestMeshRosters(t *testing.T) {
	useMesh(t)
	eu, euRoster := rosterLink(t, "eu")
	asia, asiaRoster := rosterLink(t, "asia")
	us, usRoster := rosterLink(t, "us")

	mesh.regionalInfo(eu, peerMessage{ProbePort: 3478})
	if len(*euRoster) != 1 || (*euRoster)[0].Name != "master" || !strings.HasPrefix((*euRoster)[0].Addr, ":") {
		t.Fatalf("alone, got %+v", *euRoster)
	}
	mesh.regionalInfo(asia, peerMessage{ProbePort: 3478, ProbeHost: "203.0.113.9"})
	mesh.regionalInfo(us, peerMessage{ProbePort: 99999})
	if len(*usRoster) != 0 {
		t.Fatal("a gateway with no usable address got a roster")
	}
	if len(*euRoster) != 2 || len(*asiaRoster) != 2 {
		t.Fatalf("eu %+v asia %+v", *euRoster, *asiaRoster)
	}
	byName := func(r []meshPeer, name string) meshPeer {
		for _, p := range r {
			if p.Name == name {
				return p
			}
		}
		t.Fatalf("%s missing from %+v", name, r)
		return meshPeer{}
	}
	e, a := byName(*euRoster, "asia"), byName(*asiaRoster, "eu")
	if _, ok := mesh.pairKey(encodePeerKey(eu.key)); !ok {
		t.Fatal("the master holds no pair key for eu")
	}
	if e.Name != "asia" || e.Addr != "203.0.113.9:3478" || a.Addr != "198.51.100.1:3478" {
		t.Fatalf("eu sees %+v, asia sees %+v", e, a)
	}
	if e.PairKey == "" || e.PairKey != a.PairKey {
		t.Fatal("the two ends of a pair hold different keys")
	}

	mesh.regionalInfo(eu, peerMessage{ProbePort: 3479})
	if byName(*asiaRoster, "eu").PairKey != e.PairKey {
		t.Fatal("pair key changed while both stayed up")
	}
	mesh.regionalDown(asia)
	if len(*euRoster) != 1 || len(mesh.pairKeys) != 1 {
		t.Fatal("a dropped gateway's pair keys stay")
	}
}

func TestMeshProbeAnswers(t *testing.T) {
	useMesh(t)
	peer := encodePeerKey(pubOf(newTestKey(t)))
	mesh.setRoster([]meshPeer{{Key: peer, Name: "asia", PairKey: "secret"}})
	r := &stunResponder{perAddr: 10}
	addr := &net.UDPAddr{IP: net.IPv4(203, 0, 113, 9), Port: 3478}
	now := time.Now()

	probe := func(user, key string) *stun.Message {
		req := stun.MustBuild(stun.TransactionID, stun.BindingRequest, stun.NewUsername(user), stun.NewShortTermIntegrity(key))
		resp := &stun.Message{Raw: r.reply(req.Raw, addr, now)}
		if err := resp.Decode(); err != nil {
			t.Fatal(err)
		}
		return resp
	}
	if err := stun.NewShortTermIntegrity("secret").Check(probe(peer, "secret")); err != nil {
		t.Fatalf("roster peer's probe not answered signed: %v", err)
	}
	for _, c := range []struct{ user, key string }{{peer, "wrong"}, {"stranger", "secret"}} {
		if probe(c.user, c.key).Contains(stun.AttrMessageIntegrity) {
			t.Errorf("signed an answer for %+v", c)
		}
	}
}

func TestMeshMatrix(t *testing.T) {
	useMesh(t)
	eu, _ := rosterLink(t, "eu")
	asia, _ := rosterLink(t, "asia")
	mesh.report(eu, map[string]float64{encodePeerKey(asia.key): 180, "unknown": 5, encodePeerKey(eu.key): -1})
	mesh.report(asia, map[string]float64{encodePeerKey(eu.key): 175})

	links := mesh.links(time.Now())
	if len(links) != 2 || links[[2]string{"eu", "asia"}] != 180*time.Millisecond {
		t.Fatalf("%v", links)
	}
	if rows := meshRows(time.Now()); len(rows) != 2 || rows[0] != "asia -> eu: 175ms" {
		t.Fatalf("%q", rows)
	}
	if stale := mesh.links(time.Now().Add(meshSampleMaxAge + time.Second)); len(stale) != 0 {
		t.Fatalf("stale rows kept: %v", stale)
	}
}
