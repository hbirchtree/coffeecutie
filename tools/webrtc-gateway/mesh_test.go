package main

import (
	"net"
	"testing"
	"time"

	"github.com/pion/stun/v3"
)

func useMesh(t *testing.T) {
	t.Helper()
	saved, savedPeers := mesh, peerGateways
	mesh = newMeshState()
	peerGateways = &peerRegistry{links: map[string]*peerLink{}}
	t.Cleanup(func() { mesh, peerGateways = saved, savedPeers })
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
	if len(*euRoster) != 0 {
		t.Fatalf("alone, got %+v", *euRoster)
	}
	mesh.regionalInfo(asia, peerMessage{ProbePort: 3478, ProbeHost: "203.0.113.9"})
	mesh.regionalInfo(us, peerMessage{ProbePort: 99999})
	if len(*usRoster) != 0 {
		t.Fatal("a gateway with no usable address got a roster")
	}
	if len(*euRoster) != 1 || len(*asiaRoster) != 1 {
		t.Fatalf("eu %+v asia %+v", *euRoster, *asiaRoster)
	}
	e, a := (*euRoster)[0], (*asiaRoster)[0]
	if e.Name != "asia" || e.Addr != "203.0.113.9:3478" || a.Addr != "198.51.100.1:3478" {
		t.Fatalf("eu sees %+v, asia sees %+v", e, a)
	}
	if e.PairKey == "" || e.PairKey != a.PairKey {
		t.Fatal("the two ends of a pair hold different keys")
	}

	mesh.regionalInfo(eu, peerMessage{ProbePort: 3479})
	if (*asiaRoster)[0].PairKey != e.PairKey {
		t.Fatal("pair key changed while both stayed up")
	}
	mesh.regionalDown(asia)
	if len(*euRoster) != 0 || len(mesh.pairKeys) != 0 {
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
