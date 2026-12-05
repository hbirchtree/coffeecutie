package main

import (
	"crypto/ed25519"
	"crypto/rand"
	"encoding/hex"
	"encoding/json"
	"io"
	"net/http"
	"net/http/httptest"
	"os"
	"path/filepath"
	"strings"
	"testing"
	"time"

	"github.com/gorilla/websocket"
	"golang.org/x/crypto/ssh"
)

type pipeConn struct {
	in  <-chan []byte
	out chan<- []byte
}

func (p pipeConn) WriteJSON(v any) error {
	b, err := json.Marshal(v)
	if err != nil {
		return err
	}
	p.out <- b
	return nil
}

func (p pipeConn) ReadJSON(v any) error {
	b, ok := <-p.in
	if !ok {
		return io.EOF
	}
	return json.Unmarshal(b, v)
}

func newPipe() (pipeConn, pipeConn) {
	a, b := make(chan []byte, 16), make(chan []byte, 16)
	return pipeConn{in: a, out: b}, pipeConn{in: b, out: a}
}

func newTestKey(t *testing.T) ed25519.PrivateKey {
	t.Helper()
	_, k, err := ed25519.GenerateKey(rand.Reader)
	if err != nil {
		t.Fatal(err)
	}
	return k
}

func pubOf(k ed25519.PrivateKey) ed25519.PublicKey { return k.Public().(ed25519.PublicKey) }

type masterResult struct {
	name string
	pub  ed25519.PublicKey
	err  error
}

func runMaster(c peerConn, key ed25519.PrivateKey, allowed peerKeyList) <-chan masterResult {
	res := make(chan masterResult, 1)
	go func() {
		name, pub, err := masterHandshake(c, key, allowed)
		res <- masterResult{name, pub, err}
	}()
	return res
}

func TestPeerHandshakeSucceeds(t *testing.T) {
	master, regional := newTestKey(t), newTestKey(t)
	mc, rc := newPipe()
	res := runMaster(mc, master, peerKeyList{string(pubOf(regional)): "eu-west"})

	got, err := regionalHandshake(rc, regional, "claimed-name", pubOf(master))
	if err != nil {
		t.Fatalf("regional: %v", err)
	}
	if !got.Equal(pubOf(master)) {
		t.Fatal("regional saw the wrong master key")
	}
	r := <-res
	if r.err != nil {
		t.Fatalf("master: %v", r.err)
	}
	if r.name != "eu-west" || !r.pub.Equal(pubOf(regional)) {
		t.Fatalf("master got name %q", r.name)
	}
}

func TestPeerHandshakeNameFallsBackToClaimed(t *testing.T) {
	master, regional := newTestKey(t), newTestKey(t)
	mc, rc := newPipe()
	res := runMaster(mc, master, peerKeyList{string(pubOf(regional)): ""})
	if _, err := regionalHandshake(rc, regional, "claimed-name", nil); err != nil {
		t.Fatal(err)
	}
	if r := <-res; r.err != nil || r.name != "claimed-name" {
		t.Fatalf("got %q, %v", r.name, r.err)
	}
}

func TestPeerHandshakeRefusesUnknownKeyWithoutSigning(t *testing.T) {
	master, regional := newTestKey(t), newTestKey(t)
	mc, rc := newPipe()
	res := runMaster(mc, master, peerKeyList{string(pubOf(newTestKey(t))): "other"})

	nonce, _ := newPeerNonce()
	rc.WriteJSON(peerMessage{Type: "peer-hello", PublicKey: encodePeerKey(pubOf(regional)), Nonce: hex.EncodeToString(nonce)})
	var m peerMessage
	if err := rc.ReadJSON(&m); err != nil {
		t.Fatal(err)
	}
	if m.Type != "peer-refused" || m.Signature != "" {
		t.Fatalf("got %+v, want an unsigned refusal", m)
	}
	if r := <-res; r.err == nil {
		t.Fatal("master accepted an unlisted key")
	}
}

// fakeRegional runs the hello, then answers the challenge with sign().
func fakeRegional(t *testing.T, rc pipeConn, key ed25519.PrivateKey, sign func(ch peerMessage, rn, mn []byte) string) peerMessage {
	t.Helper()
	rn, _ := newPeerNonce()
	rc.WriteJSON(peerMessage{Type: "peer-hello", PublicKey: encodePeerKey(pubOf(key)), Nonce: hex.EncodeToString(rn)})
	var ch peerMessage
	if err := rc.ReadJSON(&ch); err != nil || ch.Type != "peer-challenge" {
		t.Fatalf("challenge: %+v %v", ch, err)
	}
	mn, _ := hex.DecodeString(ch.Nonce)
	rc.WriteJSON(peerMessage{Type: "peer-auth", Signature: sign(ch, rn, mn)})
	var reply peerMessage
	rc.ReadJSON(&reply)
	return reply
}

func TestPeerHandshakeRefusesWrongSigner(t *testing.T) {
	master, regional, impostor := newTestKey(t), newTestKey(t), newTestKey(t)
	mc, rc := newPipe()
	res := runMaster(mc, master, peerKeyList{string(pubOf(regional)): "eu"})
	reply := fakeRegional(t, rc, regional, func(_ peerMessage, rn, mn []byte) string {
		return signPeer(impostor, peerRoleRegional, rn, mn)
	})
	if reply.Type != "peer-refused" {
		t.Fatalf("got %+v", reply)
	}
	if r := <-res; r.err == nil {
		t.Fatal("master accepted a signature from another key")
	}
}

// A regional holding a listed key must still sign as a regional: handing the
// master's own signature back must fail even if the keys were the same.
func TestPeerHandshakeRefusesReflectedSignature(t *testing.T) {
	master := newTestKey(t)
	mc, rc := newPipe()
	// Listing the master's own key makes reflection the only thing under test.
	res := runMaster(mc, master, peerKeyList{string(pubOf(master)): "self"})
	reply := fakeRegional(t, rc, master, func(ch peerMessage, _, _ []byte) string {
		return ch.Signature
	})
	if reply.Type != "peer-refused" {
		t.Fatalf("got %+v", reply)
	}
	if r := <-res; r.err == nil {
		t.Fatal("master accepted its own signature reflected back")
	}
}

func TestPeerHandshakeRejectsUnpinnedMaster(t *testing.T) {
	master, regional := newTestKey(t), newTestKey(t)
	mc, rc := newPipe()
	runMaster(mc, master, peerKeyList{string(pubOf(regional)): "eu"})
	if _, err := regionalHandshake(rc, regional, "eu", pubOf(newTestKey(t))); err == nil {
		t.Fatal("regional accepted a master other than the pinned one")
	}
}

func TestPeerHandshakeRejectsForgedMasterSignature(t *testing.T) {
	regional := newTestKey(t)
	mc, rc := newPipe()
	go func() {
		var hello peerMessage
		mc.ReadJSON(&hello)
		rn, _ := hex.DecodeString(hello.Nonce)
		mn, _ := newPeerNonce()
		claimed, forger := newTestKey(t), newTestKey(t)
		mc.WriteJSON(peerMessage{
			Type: "peer-challenge", PublicKey: encodePeerKey(pubOf(claimed)), Nonce: hex.EncodeToString(mn),
			Signature: signPeer(forger, peerRoleMaster, rn, mn),
		})
	}()
	if _, err := regionalHandshake(rc, regional, "eu", nil); err == nil {
		t.Fatal("regional accepted a challenge not signed by the key it names")
	}
}

func TestPeerLinkOverWebsocketMeasuresRTT(t *testing.T) {
	master, regional := newTestKey(t), newTestKey(t)
	saved, savedTimeout := peering, settings.offerTimeout
	t.Cleanup(func() { peering, settings.offerTimeout = saved, savedTimeout })
	peering = peeringSettings{key: master, allowed: peerKeyList{string(pubOf(regional)): "eu"}}
	settings.offerTimeout = 5 * time.Second

	srv := httptest.NewServer(http.HandlerFunc(handleGatewaySignal))
	t.Cleanup(srv.Close)

	url, err := masterGatewayURL(srv.URL)
	if err != nil {
		t.Fatal(err)
	}
	conn, _, err := websocket.DefaultDialer.Dial(url, nil)
	if err != nil {
		t.Fatal(err)
	}
	t.Cleanup(func() { awaitLinkGone(t, conn, pubOf(regional)) })
	if _, err := regionalHandshake(conn, regional, "eu", pubOf(master)); err != nil {
		t.Fatal(err)
	}

	// Answer one ping by hand; the master's link should record its RTT.
	conn.SetReadDeadline(time.Now().Add(2 * peerPingInterval))
	var ping peerMessage
	if err := conn.ReadJSON(&ping); err != nil || ping.Type != "peer-ping" {
		t.Fatalf("ping: %+v %v", ping, err)
	}
	conn.WriteJSON(peerMessage{Type: "peer-pong", Seq: ping.Seq})
	deadline := time.Now().Add(2 * time.Second)
	for time.Now().Before(deadline) {
		for _, l := range peerGateways.snapshot() {
			if l.key.Equal(pubOf(regional)) && l.stats().Last > 0 {
				if l.name != "eu" || l.role != peerRoleRegional {
					t.Fatalf("link %q role %q", l.name, l.role)
				}
				return
			}
		}
		time.Sleep(10 * time.Millisecond)
	}
	t.Fatal("master never recorded an RTT for the regional gateway")
}

func TestPeerLinkRefusedWhenPeeringDisabled(t *testing.T) {
	saved := peering
	t.Cleanup(func() { peering = saved })
	peering = peeringSettings{}
	srv := httptest.NewServer(http.HandlerFunc(handleGatewaySignal))
	t.Cleanup(srv.Close)
	url, _ := masterGatewayURL(srv.URL)
	if _, resp, err := websocket.DefaultDialer.Dial(url, nil); err == nil || resp == nil || resp.StatusCode != 404 {
		t.Fatalf("dial without -peer-gateway-keys: %v", err)
	}
}

func TestPeerRTTStats(t *testing.T) {
	var l peerLink
	for _, ms := range []int{40, 20, 60} {
		l.recordRTT(time.Duration(ms) * time.Millisecond)
	}
	s := l.stats()
	if s.Last != 60*time.Millisecond || s.Min != 20*time.Millisecond || len(s.History) != 3 {
		t.Fatalf("%+v", s)
	}
	for i := 0; i < peerRTTHistory+10; i++ {
		l.recordRTT(time.Millisecond)
	}
	if n := len(l.stats().History); n != peerRTTHistory {
		t.Fatalf("history %d, want %d", n, peerRTTHistory)
	}
}

func TestMasterGatewayURL(t *testing.T) {
	cases := map[string]string{
		"gw.example.com":            "wss://gw.example.com/gateway-signal",
		"ws://127.0.0.1:8188":       "ws://127.0.0.1:8188/gateway-signal",
		"https://gw.example.com/":   "wss://gw.example.com/gateway-signal",
		"wss://gw.example.com/base": "wss://gw.example.com/base/gateway-signal",
	}
	for in, want := range cases {
		if got, err := masterGatewayURL(in); err != nil || got != want {
			t.Errorf("%q: got %q, %v; want %q", in, got, err, want)
		}
	}
	for _, bad := range []string{"ftp://gw", "ws://"} {
		if _, err := masterGatewayURL(bad); err == nil {
			t.Errorf("%q: accepted", bad)
		}
	}
}

func TestLoadPeerKeys(t *testing.T) {
	a, b := newTestKey(t), newTestKey(t)
	spk, _ := ssh.NewPublicKey(pubOf(a))
	line := `url="gateway-a.example.com/" ` + strings.TrimSpace(string(ssh.MarshalAuthorizedKey(spk))) + " eu-west"
	path := filepath.Join(t.TempDir(), "peers")
	content := "# regional gateways\n\n" + line + "\n" + encodePeerKey(pubOf(b)) + "\n"
	if err := os.WriteFile(path, []byte(content), 0o600); err != nil {
		t.Fatal(err)
	}
	keys, urls, err := loadPeerKeys(path)
	if err != nil {
		t.Fatal(err)
	}
	if name, ok := keys.lookup(pubOf(a)); !ok || name != "eu-west" {
		t.Fatalf("a: %q %v", name, ok)
	}
	if _, ok := keys.lookup(pubOf(b)); !ok {
		t.Fatal("raw base64 key not loaded")
	}
	if len(urls) != 1 || urls[string(pubOf(a))] != "wss://gateway-a.example.com" {
		t.Fatalf("urls %v", urls)
	}

	os.WriteFile(path, []byte(`url="ftp://x" `+line[len(`url="gateway-a.example.com/" `):]+"\n"), 0o600)
	if _, _, err := loadPeerKeys(path); err == nil {
		t.Fatal("accepted a url players can't join at")
	}

	os.WriteFile(path, []byte("ssh-rsa AAAAnotakey\n"), 0o600)
	if _, _, err := loadPeerKeys(path); err == nil {
		t.Fatal("accepted a malformed line")
	}
}

func TestLoadGatewayKeyMatchesWishHostKey(t *testing.T) {
	path := filepath.Join(t.TempDir(), "id_ed25519")
	created, err := loadGatewayKey(path)
	if err != nil {
		t.Fatal(err)
	}
	reloaded, err := loadGatewayKey(path)
	if err != nil {
		t.Fatal(err)
	}
	if !created.Equal(reloaded) {
		t.Fatal("reloading the key file gave a different key")
	}
	raw, _ := os.ReadFile(path)
	signer, err := ssh.ParsePrivateKey(raw)
	if err != nil {
		t.Fatal(err)
	}
	spk, _ := ssh.NewPublicKey(pubOf(created))
	if string(signer.PublicKey().Marshal()) != string(spk.Marshal()) {
		t.Fatal("peer identity differs from the SSH host key")
	}
}

func TestPeerLinkSeesForwardedAddress(t *testing.T) {
	master, regional := newTestKey(t), newTestKey(t)
	saved, savedTimeout, savedProxies := peering, settings.offerTimeout, settings.trustedProxies
	t.Cleanup(func() { peering, settings.offerTimeout, settings.trustedProxies = saved, savedTimeout, savedProxies })
	peering = peeringSettings{key: master, allowed: peerKeyList{string(pubOf(regional)): "eu"}}
	settings.offerTimeout = 5 * time.Second
	settings.trustedProxies, _ = parseAddrList("127.0.0.1")

	srv := httptest.NewServer(http.HandlerFunc(handleGatewaySignal))
	t.Cleanup(srv.Close)
	url, _ := masterGatewayURL(srv.URL)
	conn, _, err := websocket.DefaultDialer.Dial(url, http.Header{"X-Forwarded-For": {"203.0.113.7"}})
	if err != nil {
		t.Fatal(err)
	}
	t.Cleanup(func() { awaitLinkGone(t, conn, pubOf(regional)) })
	if _, err := regionalHandshake(conn, regional, "eu", pubOf(master)); err != nil {
		t.Fatal(err)
	}
	deadline := time.Now().Add(2 * time.Second)
	for time.Now().Before(deadline) {
		for _, l := range peerGateways.snapshot() {
			if l.key.Equal(pubOf(regional)) {
				if l.remoteAddr != "203.0.113.7" {
					t.Fatalf("remoteAddr %q, want the forwarded address", l.remoteAddr)
				}
				return
			}
		}
		time.Sleep(10 * time.Millisecond)
	}
	t.Fatal("link never registered")
}

// awaitLinkGone closes a test's peer link and waits for the gateway to let
// go of it, so the globals it reads aren't restored under it.
func awaitLinkGone(t *testing.T, conn *websocket.Conn, key ed25519.PublicKey) {
	conn.Close()
	deadline := time.Now().Add(5 * time.Second)
	for time.Now().Before(deadline) {
		gone := true
		for _, l := range peerGateways.snapshot() {
			if l.key.Equal(key) {
				gone = false
			}
		}
		if gone {
			return
		}
		time.Sleep(10 * time.Millisecond)
	}
	t.Error("peer link never released")
}
