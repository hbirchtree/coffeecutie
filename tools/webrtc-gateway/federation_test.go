package main

import (
	"crypto/ed25519"
	"encoding/base64"
	"encoding/json"
	"errors"
	"net/http"
	"net/http/httptest"
	"strings"
	"testing"
	"time"
)

// signedMetadata signs body the way a server does.
func signedMetadata(t *testing.T, key ed25519.PrivateKey, body string) []byte {
	t.Helper()
	var doc map[string]any
	dec := json.NewDecoder(strings.NewReader(body))
	dec.UseNumber()
	if err := dec.Decode(&doc); err != nil {
		t.Fatal(err)
	}
	canonical, err := canonicalJSON(doc)
	if err != nil {
		t.Fatal(err)
	}
	doc["auth"] = map[string]any{
		"type": "ed25519", "public_key": encodePeerKey(pubOf(key)),
		"signature": base64.StdEncoding.EncodeToString(ed25519.Sign(key, canonical)),
	}
	raw, _ := json.Marshal(doc)
	return raw
}

func useFederation(t *testing.T) {
	t.Helper()
	savedFed, savedOwners := federation, serverIDOwners
	federation = &federationState{remote: map[string]*remoteServer{}, waiting: map[uint64]chan peerMessage{}}
	serverIDOwners = newIDOwnerTable(time.Hour)
	workingSet.servers.Lock()
	savedReg := workingSet.servers.registry
	workingSet.servers.registry = map[string]*registeredServer{}
	workingSet.servers.Unlock()
	t.Cleanup(func() {
		federation, serverIDOwners = savedFed, savedOwners
		workingSet.servers.Lock()
		workingSet.servers.registry = savedReg
		workingSet.servers.Unlock()
	})
}

func claimMsg(id string, key []byte) peerMessage {
	return peerMessage{Type: "peer-claim", ServerID: id, PublicKey: encodePeerKey(key), Transports: []string{transportRelay}}
}

func TestMasterClaims(t *testing.T) {
	useFederation(t)
	eu, asia := &peerLink{name: "eu"}, &peerLink{name: "asia"}
	k1, k2 := pubOf(newTestKey(t)), pubOf(newTestKey(t))

	if err := federation.acceptClaim(eu, claimMsg("a", k1)); err != nil {
		t.Fatal(err)
	}
	if err := federation.acceptClaim(eu, claimMsg("a", k1)); err != nil {
		t.Fatalf("reclaim after reconnect: %v", err)
	}
	if federation.acceptClaim(asia, claimMsg("a", k1)) == nil {
		t.Error("two gateways hold one serverId")
	}
	if federation.acceptClaim(eu, claimMsg("a", k2)) == nil {
		t.Error("serverId rebound to another key")
	}
	workingSet.servers.Lock()
	workingSet.servers.registry["local"] = &registeredServer{}
	workingSet.servers.Unlock()
	if federation.acceptClaim(eu, claimMsg("local", k1)) == nil {
		t.Error("claimed a serverId registered at the master")
	}
	if !federation.takenElsewhere("a") {
		t.Error("master would accept its own registration of a")
	}
	if got := buildServerList().Servers; len(got) != 1 || got[0].Name != "a" {
		t.Fatalf("list %+v", got)
	}

	// The binding outlives the link: another key still can't take it.
	federation.regionalDown(eu)
	if federation.takenElsewhere("a") || len(buildServerList().Servers) != 0 {
		t.Fatal("servers of a dropped link stay listed")
	}
	if federation.acceptClaim(asia, claimMsg("a", k2)) == nil {
		t.Error("binding lost with the link")
	}
	if err := federation.acceptClaim(asia, claimMsg("a", k1)); err != nil {
		t.Errorf("same key through another gateway: %v", err)
	}
}

func TestMasterMetadataAndRelease(t *testing.T) {
	useFederation(t)
	eu, asia := &peerLink{name: "eu"}, &peerLink{name: "asia"}
	key := newTestKey(t)
	federation.acceptClaim(eu, claimMsg("a", pubOf(key)))

	signed := signedMetadata(t, key, `{"map":"bloodgulch"}`)
	federation.fromRegional(asia, peerMessage{Type: "peer-metadata", ServerID: "a", Data: string(signed)})
	if meta, _ := federation.remoteMetadata("a"); meta != nil {
		t.Fatal("metadata accepted from a gateway that doesn't hold the server")
	}
	federation.fromRegional(eu, peerMessage{Type: "peer-metadata", ServerID: "a", Data: `{"map":"forged"}`})
	if meta, _ := federation.remoteMetadata("a"); meta != nil {
		t.Fatal("unsigned metadata accepted")
	}
	federation.fromRegional(eu, peerMessage{Type: "peer-metadata", ServerID: "a", Data: string(signed)})
	if meta, _ := federation.remoteMetadata("a"); meta == nil || string(meta.raw) != string(signed) {
		t.Fatal("signed metadata dropped")
	}

	federation.fromRegional(asia, peerMessage{Type: "peer-release", ServerID: "a"})
	if !federation.takenElsewhere("a") {
		t.Fatal("released by a gateway that doesn't hold it")
	}
	federation.fromRegional(eu, peerMessage{Type: "peer-release", ServerID: "a"})
	if federation.takenElsewhere("a") {
		t.Fatal("release ignored")
	}
}

// answeringMaster replies to every claim the way reply says.
func answeringMaster(reply func(peerMessage) peerMessage) *peerLink {
	link := &peerLink{name: "master", role: peerRoleMaster}
	link.writer = func(m peerMessage) error {
		if m.Type == "peer-claim" {
			go federation.fromMaster(reply(m))
		}
		return nil
	}
	return link
}

func TestRegionalClaim(t *testing.T) {
	useFederation(t)
	key := pubOf(newTestKey(t))
	if err := federation.claim("a", key, []string{transportRelay}); !errors.Is(err, errMasterUnreachable) {
		t.Fatalf("no master: %v", err)
	}

	federation.master = answeringMaster(func(m peerMessage) peerMessage {
		if m.ServerID == "taken" {
			return peerMessage{Type: "peer-claim-refused", Seq: m.Seq, Reason: "already registered"}
		}
		return peerMessage{Type: "peer-claim-ok", Seq: m.Seq}
	})
	if err := federation.claim("a", key, []string{transportRelay}); err != nil {
		t.Fatal(err)
	}
	if err := federation.claim("taken", key, []string{transportRelay}); err == nil || errors.Is(err, errMasterUnreachable) {
		t.Fatalf("refusal: %v", err)
	}

	federation.fromMaster(peerMessage{Type: "peer-servers", Servers: []byte(`{"servers":[{"name":"far","key":"k","private":false,"metadata":{"map":"x"}}],"announcement":"hi"}`),
		Homes: map[string]string{"far": "wss://far.example.com"}})
	if home, listed := homeGateway("far"); !listed || home != "wss://far.example.com" {
		t.Fatalf("master's list not consulted: %q", home)
	}
	if _, listed := homeGateway("nope"); listed {
		t.Fatal("unlisted server has a home")
	}
	if raw, ok := listedMetadata("far"); !ok || string(raw) != `{"map":"x"}` {
		t.Fatalf("metadata %s", raw)
	}
	federation.masterDown(federation.master)
	if federation.masterList() != nil {
		t.Fatal("kept serving the master's list with the link down")
	}
}

func TestJoinsGoToTheHomeGateway(t *testing.T) {
	useFederation(t)
	savedPeering := peering
	t.Cleanup(func() { peering = savedPeering })
	eu, asia := &peerLink{name: "eu", key: pubOf(newTestKey(t))}, &peerLink{name: "asia", key: pubOf(newTestKey(t))}
	peering.urls = map[string]string{string(eu.key): "wss://gateway-a.example.com"}
	federation.acceptClaim(eu, claimMsg("at-eu", pubOf(newTestKey(t))))
	federation.acceptClaim(asia, claimMsg("at-asia", pubOf(newTestKey(t))))

	signal := func(id string) (int, map[string]string) {
		rec := httptest.NewRecorder()
		handleSignal(rec, httptest.NewRequest("GET", "/signal?server="+id, nil), 0, 0)
		var body map[string]string
		json.Unmarshal(rec.Body.Bytes(), &body)
		return rec.Code, body
	}
	if code, body := signal("at-eu"); code != http.StatusMisdirectedRequest || body["gateway"] != "wss://gateway-a.example.com" {
		t.Errorf("master: %d %v", code, body)
	}
	if code, body := signal("at-asia"); code != http.StatusServiceUnavailable || body["gateway"] != "" {
		t.Errorf("gateway with no url: %d %v", code, body)
	}

	// A regional gateway sends joins for the master's servers to the master.
	useFederation(t)
	masterLink.mu.Lock()
	savedURL := masterLink.url
	masterLink.url = "wss://master.example.com/gateway-signal"
	masterLink.mu.Unlock()
	t.Cleanup(func() { masterLink.mu.Lock(); masterLink.url = savedURL; masterLink.mu.Unlock() })
	federation.fromMaster(peerMessage{Type: "peer-servers", Servers: []byte(`{"servers":[]}`),
		Homes: map[string]string{"at-master": "", "at-eu": "wss://gateway-a.example.com"}})
	for id, want := range map[string]string{"at-master": "wss://master.example.com", "at-eu": "wss://gateway-a.example.com"} {
		if code, body := signal(id); code != http.StatusMisdirectedRequest || body["gateway"] != want {
			t.Errorf("regional, %s: %d %v", id, code, body)
		}
	}
	if code, _ := signal("nowhere"); code != http.StatusNotFound {
		t.Errorf("unknown: %d", code)
	}
}
