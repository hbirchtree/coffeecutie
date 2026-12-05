package main

import (
	"bufio"
	"bytes"
	"crypto/ed25519"
	"crypto/rand"
	"encoding/base64"
	"encoding/hex"
	"encoding/json"
	"errors"
	"fmt"
	"log"
	"net"
	"net/http"
	"net/url"
	"os"
	"strings"
	"sync"
	"time"

	"github.com/charmbracelet/keygen"
	"github.com/gorilla/websocket"
	"golang.org/x/crypto/ssh"
)

// A regional gateway started with -master-gateway keeps one websocket to the
// master. Both ends prove their Ed25519 identity (the admin host key), then
// trade pings so each knows the round trip between them.

const peerSignaturePrefix = "coffee-gateway-peer-v1\n"

const (
	peerRoleMaster   = "master"
	peerRoleRegional = "regional"

	peerNonceSize       = 32
	peerPingInterval    = 5 * time.Second
	peerRTTHistory      = 120
	peerMaxPendingPings = 8
)

type peerMessage struct {
	Type      string `json:"type"`
	Name      string `json:"name,omitempty"`
	PublicKey string `json:"publicKey,omitempty"`
	Nonce     string `json:"nonce,omitempty"`
	Signature string `json:"signature,omitempty"`
	Seq       uint64 `json:"seq,omitempty"`
	Reason    string `json:"reason,omitempty"`

	// Federation, see federation.go.
	ServerID   string          `json:"serverId,omitempty"`
	Transports []string        `json:"transports,omitempty"`
	Data       string          `json:"data,omitempty"`
	Servers    json.RawMessage `json:"servers,omitempty"`
	// Homes is the gateway each listed server is joined at; "" is the master.
	Homes map[string]string `json:"homes,omitempty"`
	// Remotes says, for each listed server, which gateway holds it.
	Remotes map[string]remoteServerInfo `json:"remotes,omitempty"`

	// Chains, see chain.go. From is stamped by whoever forwards.
	To    string          `json:"to,omitempty"`
	From  string          `json:"from,omitempty"`
	Inner json.RawMessage `json:"inner,omitempty"`
	Chain uint64          `json:"chain,omitempty"`

	// Mesh, see mesh.go.
	ProbePort int                `json:"probePort,omitempty"`
	ProbeHost string             `json:"probeHost,omitempty"`
	Roster    []meshPeer         `json:"roster,omitempty"`
	RTTs      map[string]float64 `json:"rtts,omitempty"`
}

type peerConn interface {
	WriteJSON(v any) error
	ReadJSON(v any) error
}

// peerChallenge binds the signer's role and both nonces, so a signature can
// neither be reflected back at its sender nor replayed in another handshake.
func peerChallenge(role string, regionalNonce, masterNonce []byte) []byte {
	msg := make([]byte, 0, len(peerSignaturePrefix)+len(role)+1+2*peerNonceSize)
	msg = append(msg, peerSignaturePrefix...)
	msg = append(msg, role...)
	msg = append(msg, '\n')
	msg = append(msg, regionalNonce...)
	return append(msg, masterNonce...)
}

func signPeer(key ed25519.PrivateKey, role string, regionalNonce, masterNonce []byte) string {
	return base64.StdEncoding.EncodeToString(ed25519.Sign(key, peerChallenge(role, regionalNonce, masterNonce)))
}

func verifyPeer(pub ed25519.PublicKey, role string, regionalNonce, masterNonce []byte, sigB64 string) error {
	sig, err := base64.StdEncoding.DecodeString(sigB64)
	if err != nil || len(sig) != ed25519.SignatureSize {
		return errors.New("malformed signature")
	}
	if !ed25519.Verify(pub, peerChallenge(role, regionalNonce, masterNonce), sig) {
		return errors.New("signature does not verify")
	}
	return nil
}

func newPeerNonce() ([]byte, error) {
	n := make([]byte, peerNonceSize)
	_, err := rand.Read(n)
	return n, err
}

func decodePeerNonce(s string) ([]byte, error) {
	n, err := hex.DecodeString(s)
	if err != nil || len(n) != peerNonceSize {
		return nil, fmt.Errorf("nonce must be %d hex-encoded bytes", peerNonceSize)
	}
	return n, nil
}

func encodePeerKey(pub ed25519.PublicKey) string {
	return base64.StdEncoding.EncodeToString(pub)
}

// parsePeerKey takes an authorized_keys line ("ssh-ed25519 AAAA... name") or a
// raw base64 Ed25519 key.
func parsePeerKey(s string) (ed25519.PublicKey, string, error) {
	s = strings.TrimSpace(s)
	if pk, comment, _, _, err := ssh.ParseAuthorizedKey([]byte(s)); err == nil {
		cpk, ok := pk.(ssh.CryptoPublicKey)
		if !ok {
			return nil, "", errors.New("unsupported key")
		}
		ed, ok := cpk.CryptoPublicKey().(ed25519.PublicKey)
		if !ok {
			return nil, "", fmt.Errorf("key type %s, want ssh-ed25519", pk.Type())
		}
		return ed, comment, nil
	}
	pub, err := parseServerPublicKey(s)
	return pub, "", err
}

func peerFingerprint(pub ed25519.PublicKey) string {
	spk, err := ssh.NewPublicKey(pub)
	if err != nil {
		return "?"
	}
	return ssh.FingerprintSHA256(spk)
}

// peerKeyList maps an allowed regional key to the name the master's operator
// gave it.
type peerKeyList map[string]string

func (l peerKeyList) lookup(pub ed25519.PublicKey) (string, bool) {
	name, ok := l[string(pub)]
	return name, ok
}

// loadPeerKeys also returns each key's url="..." option: the address the
// operator gave that gateway's players.
func loadPeerKeys(path string) (peerKeyList, map[string]string, error) {
	f, err := os.Open(path)
	if err != nil {
		return nil, nil, err
	}
	defer f.Close()
	keys, urls := peerKeyList{}, map[string]string{}
	sc := bufio.NewScanner(f)
	for line := 1; sc.Scan(); line++ {
		text := strings.TrimSpace(sc.Text())
		if text == "" || strings.HasPrefix(text, "#") {
			continue
		}
		pub, comment, err := parsePeerKey(text)
		if err != nil {
			return nil, nil, fmt.Errorf("%s:%d: %w", path, line, err)
		}
		keys[string(pub)] = comment
		if _, _, options, _, err := ssh.ParseAuthorizedKey([]byte(text)); err == nil {
			for _, opt := range options {
				if raw, ok := strings.CutPrefix(opt, "url="); ok {
					u, err := gatewayBaseURL(strings.Trim(raw, `"`))
					if err != nil {
						return nil, nil, fmt.Errorf("%s:%d: url: %w", path, line, err)
					}
					urls[string(pub)] = u
				}
			}
		}
	}
	return keys, urls, sc.Err()
}

// gatewayBaseURL is the ws(s):// address players reach a gateway at, without
// a trailing slash; a bare host means wss.
func gatewayBaseURL(raw string) (string, error) {
	signal, err := masterGatewayURL(raw)
	if err != nil {
		return "", err
	}
	return strings.TrimSuffix(signal, "/gateway-signal"), nil
}

// loadGatewayKey reads the admin host key, creating it the way wish would if
// it does not exist yet.
func loadGatewayKey(path string) (ed25519.PrivateKey, error) {
	kp, err := keygen.New(path, keygen.WithKeyType(keygen.Ed25519), keygen.WithWrite())
	if err != nil {
		return nil, err
	}
	switch k := kp.PrivateKey().(type) {
	case ed25519.PrivateKey:
		return k, nil
	case *ed25519.PrivateKey:
		return *k, nil
	}
	return nil, fmt.Errorf("%s is not an ed25519 key", path)
}

// Handshake --------------------------------------------------------------

func readPeerMessage(c peerConn, want string) (peerMessage, error) {
	var m peerMessage
	if err := c.ReadJSON(&m); err != nil {
		return m, err
	}
	if m.Type == "peer-refused" {
		return m, fmt.Errorf("refused: %s", m.Reason)
	}
	if m.Type != want {
		return m, fmt.Errorf("got %q, want %q", m.Type, want)
	}
	return m, nil
}

// masterHandshake authenticates a dialing regional gateway. The key is checked
// against the allow list before the master signs anything for it.
func masterHandshake(c peerConn, self ed25519.PrivateKey, allowed peerKeyList) (name string, pub ed25519.PublicKey, err error) {
	refuse := func(reason string, cause error) (string, ed25519.PublicKey, error) {
		c.WriteJSON(peerMessage{Type: "peer-refused", Reason: reason})
		return "", nil, cause
	}
	hello, err := readPeerMessage(c, "peer-hello")
	if err != nil {
		return "", nil, err
	}
	pub, err = parseServerPublicKey(hello.PublicKey)
	if err != nil {
		return refuse("bad hello", err)
	}
	listed, ok := allowed.lookup(pub)
	if !ok {
		return refuse("not authorized", fmt.Errorf("key %s is not in the peer list", peerFingerprint(pub)))
	}
	regionalNonce, err := decodePeerNonce(hello.Nonce)
	if err != nil {
		return refuse("bad hello", err)
	}
	masterNonce, err := newPeerNonce()
	if err != nil {
		return "", nil, err
	}
	if err := c.WriteJSON(peerMessage{
		Type:      "peer-challenge",
		PublicKey: encodePeerKey(self.Public().(ed25519.PublicKey)),
		Nonce:     hex.EncodeToString(masterNonce),
		Signature: signPeer(self, peerRoleMaster, regionalNonce, masterNonce),
	}); err != nil {
		return "", nil, err
	}
	auth, err := readPeerMessage(c, "peer-auth")
	if err != nil {
		return "", nil, err
	}
	if err := verifyPeer(pub, peerRoleRegional, regionalNonce, masterNonce, auth.Signature); err != nil {
		return refuse("not authorized", fmt.Errorf("key %s: %w", peerFingerprint(pub), err))
	}
	if err := c.WriteJSON(peerMessage{Type: "peer-ok"}); err != nil {
		return "", nil, err
	}
	// The operator's name for the key wins over what the peer calls itself.
	name = listed
	if name == "" {
		name = hello.Name
	}
	return name, pub, nil
}

// regionalHandshake authenticates against the master; pin, when set, is the
// only master key accepted.
func regionalHandshake(c peerConn, self ed25519.PrivateKey, name string, pin ed25519.PublicKey) (ed25519.PublicKey, error) {
	regionalNonce, err := newPeerNonce()
	if err != nil {
		return nil, err
	}
	if err := c.WriteJSON(peerMessage{
		Type:      "peer-hello",
		Name:      name,
		PublicKey: encodePeerKey(self.Public().(ed25519.PublicKey)),
		Nonce:     hex.EncodeToString(regionalNonce),
	}); err != nil {
		return nil, err
	}
	ch, err := readPeerMessage(c, "peer-challenge")
	if err != nil {
		return nil, err
	}
	masterKey, err := parseServerPublicKey(ch.PublicKey)
	if err != nil {
		return nil, err
	}
	if pin != nil && !bytes.Equal(pin, masterKey) {
		return nil, fmt.Errorf("master key %s does not match -master-gateway-key", peerFingerprint(masterKey))
	}
	masterNonce, err := decodePeerNonce(ch.Nonce)
	if err != nil {
		return nil, err
	}
	if err := verifyPeer(masterKey, peerRoleMaster, regionalNonce, masterNonce, ch.Signature); err != nil {
		return nil, fmt.Errorf("master: %w", err)
	}
	if err := c.WriteJSON(peerMessage{
		Type:      "peer-auth",
		Signature: signPeer(self, peerRoleRegional, regionalNonce, masterNonce),
	}); err != nil {
		return nil, err
	}
	if _, err := readPeerMessage(c, "peer-ok"); err != nil {
		return nil, err
	}
	return masterKey, nil
}

// Link state -------------------------------------------------------------

type peerLink struct {
	name        string
	key         ed25519.PublicKey
	role        string // the far side's role
	remoteAddr  string
	connectedAt time.Time
	close       func()

	writerMu sync.Mutex
	writer   func(peerMessage) error

	rttStats
}

func (l *peerLink) send(m peerMessage) error {
	l.writerMu.Lock()
	w := l.writer
	l.writerMu.Unlock()
	if w == nil {
		return errors.New("peer link not up")
	}
	return w(m)
}

// rttStats keeps round-trip samples for one link: peers, signaling sockets.
type rttStats struct {
	mu      sync.Mutex
	history []time.Duration // oldest first
	lastRTT time.Duration
	minRTT  time.Duration
	avgRTT  time.Duration
}

type peerRTTStats struct {
	Last, Min, Avg time.Duration
	History        []time.Duration
}

func (l *rttStats) recordRTT(d time.Duration) {
	l.mu.Lock()
	defer l.mu.Unlock()
	l.lastRTT = d
	if l.minRTT == 0 || d < l.minRTT {
		l.minRTT = d
	}
	if l.avgRTT == 0 {
		l.avgRTT = d
	} else {
		l.avgRTT += (d - l.avgRTT) / 8
	}
	l.history = append(l.history, d)
	if len(l.history) > peerRTTHistory {
		l.history = l.history[len(l.history)-peerRTTHistory:]
	}
}

func (l *rttStats) stats() peerRTTStats {
	l.mu.Lock()
	defer l.mu.Unlock()
	return peerRTTStats{Last: l.lastRTT, Min: l.minRTT, Avg: l.avgRTT, History: append([]time.Duration(nil), l.history...)}
}

type peerRegistry struct {
	mu    sync.Mutex
	links map[string]*peerLink // by raw key
}

var peerGateways = &peerRegistry{links: map[string]*peerLink{}}

// add replaces a stale link for the same key, so a reconnecting peer is not
// held off by its own half-dead socket.
func (r *peerRegistry) add(l *peerLink) {
	r.mu.Lock()
	old := r.links[string(l.key)]
	r.links[string(l.key)] = l
	r.mu.Unlock()
	if old != nil && old.close != nil {
		old.close()
	}
}

func (r *peerRegistry) remove(l *peerLink) {
	r.mu.Lock()
	defer r.mu.Unlock()
	if r.links[string(l.key)] == l {
		delete(r.links, string(l.key))
	}
}

func (r *peerRegistry) snapshot() []*peerLink {
	r.mu.Lock()
	defer r.mu.Unlock()
	out := make([]*peerLink, 0, len(r.links))
	for _, l := range r.links {
		out = append(out, l)
	}
	return out
}

// runPeerLink pings the far side, answers its pings and hands everything
// else to federation until the socket dies. up runs once link.send works.
func runPeerLink(conn *websocket.Conn, link *peerLink, up func()) error {
	var writeMu sync.Mutex
	write := func(m peerMessage) error {
		writeMu.Lock()
		defer writeMu.Unlock()
		conn.SetWriteDeadline(time.Now().Add(peerPingInterval))
		return conn.WriteJSON(m)
	}
	link.writerMu.Lock()
	link.writer = write
	link.writerMu.Unlock()
	if up != nil {
		up()
	}

	var pendingMu sync.Mutex
	pending := map[uint64]time.Time{}

	done := make(chan struct{})
	defer close(done)
	go func() {
		t := time.NewTicker(peerPingInterval)
		defer t.Stop()
		var seq uint64
		for {
			select {
			case <-done:
				return
			case <-t.C:
			}
			seq++
			pendingMu.Lock()
			if len(pending) >= peerMaxPendingPings {
				pending = map[uint64]time.Time{}
			}
			pending[seq] = time.Now()
			pendingMu.Unlock()
			if err := write(peerMessage{Type: "peer-ping", Seq: seq}); err != nil {
				conn.Close()
				return
			}
		}
	}()

	for {
		conn.SetReadDeadline(time.Now().Add(3 * peerPingInterval))
		var m peerMessage
		if err := conn.ReadJSON(&m); err != nil {
			return err
		}
		switch m.Type {
		case "peer-ping":
			if err := write(peerMessage{Type: "peer-pong", Seq: m.Seq}); err != nil {
				return err
			}
		case "peer-pong":
			// Only our own outstanding pings count; anything else is dropped.
			pendingMu.Lock()
			sent, ok := pending[m.Seq]
			delete(pending, m.Seq)
			pendingMu.Unlock()
			if ok {
				link.recordRTT(time.Since(sent))
			}
		default:
			if link.role == peerRoleRegional {
				federation.fromRegional(link, m)
			} else {
				federation.fromMaster(m)
			}
		}
	}
}

// startPeering loads the gateway key and the peer list, then dials the master
// when this is a regional gateway. Misconfiguration is fatal.
func startPeering(keyPath, master, masterKey, peerKeys, name string) {
	key, err := loadGatewayKey(keyPath)
	if err != nil {
		log.Fatalf("gateway peering: %v", err)
	}
	peering.key = key
	if spk, err := ssh.NewPublicKey(key.Public()); err == nil {
		log.Printf("gateway peer key: %s", strings.TrimSpace(string(ssh.MarshalAuthorizedKey(spk))))
	}
	if peerKeys != "" {
		allowed, urls, err := loadPeerKeys(peerKeys)
		if err != nil {
			log.Fatalf("gateway peering: %v", err)
		}
		peering.allowed, peering.urls = allowed, urls
		log.Printf("accepting %d regional gateway keys at /gateway-signal", len(allowed))
	}
	if master == "" {
		return
	}
	signalURL, err := masterGatewayURL(master)
	if err != nil {
		log.Fatalf("-master-gateway %q: %v", master, err)
	}
	var pin ed25519.PublicKey
	if masterKey != "" {
		if pin, _, err = parsePeerKey(masterKey); err != nil {
			log.Fatalf("-master-gateway-key: %v", err)
		}
	}
	if name == "" {
		name, _ = os.Hostname()
	}
	go runRegionalPeering(signalURL, name, key, pin)
	go runMeshProbes(key.Public().(ed25519.PublicKey))
}

// Master side ------------------------------------------------------------

type peeringSettings struct {
	key     ed25519.PrivateKey
	allowed peerKeyList // nil = this gateway accepts no regional gateways
	// urls is each regional gateway's address for players, by raw key.
	urls map[string]string
}

var peering peeringSettings

func handleGatewaySignal(w http.ResponseWriter, r *http.Request) {
	if peering.allowed == nil {
		writeError(w, http.StatusNotFound, "this gateway does not accept peers")
		return
	}
	conn, err := upgrader.Upgrade(w, r, nil)
	if err != nil {
		log.Printf("gateway peer: websocket upgrade failed: %v", err)
		return
	}
	defer conn.Close()
	conn.SetReadLimit(maxSignalMessageBytes)
	addr, origin := clientAddr(r), signalOrigin(r)

	conn.SetReadDeadline(time.Now().Add(settings.offerTimeout))
	name, pub, err := masterHandshake(conn, peering.key, peering.allowed)
	if err != nil {
		log.Printf("gateway peer %s: handshake failed: %v", origin, err)
		return
	}
	conn.SetReadLimit(peerLinkReadLimit)
	link := &peerLink{
		name: name, key: pub, role: peerRoleRegional, remoteAddr: addr,
		connectedAt: time.Now(), close: func() { conn.Close() },
	}
	peerGateways.add(link)
	defer peerGateways.remove(link)
	defer federation.regionalDown(link)
	defer mesh.regionalDown(link)
	log.Printf("gateway peer %q (%s) connected from %s", name, peerFingerprint(pub), origin)
	err = runPeerLink(conn, link, nil)
	log.Printf("gateway peer %q disconnected: %v", name, err)
}

// Regional side ----------------------------------------------------------

// masterGatewayURL turns -master-gateway into the /gateway-signal URL; a bare
// host or domain means wss.
func masterGatewayURL(master string) (string, error) {
	if !strings.Contains(master, "://") {
		master = "wss://" + master
	}
	u, err := url.Parse(master)
	if err != nil {
		return "", err
	}
	switch u.Scheme {
	case "ws", "wss":
	case "http":
		u.Scheme = "ws"
	case "https":
		u.Scheme = "wss"
	default:
		return "", fmt.Errorf("unsupported scheme %q", u.Scheme)
	}
	if u.Host == "" {
		return "", errors.New("missing host")
	}
	u.Path = strings.TrimSuffix(u.Path, "/") + "/gateway-signal"
	return u.String(), nil
}

func isLoopbackHost(host string) bool {
	if host == "localhost" {
		return true
	}
	ip := net.ParseIP(host)
	return ip != nil && ip.IsLoopback()
}

// masterLinkStatus is the regional side's view of its master link, for the
// admin interface.
type masterLinkStatus struct {
	mu        sync.Mutex
	url       string
	up        bool
	since     time.Time
	lastErr   string
	nextRetry time.Time
}

var masterLink masterLinkStatus

func (s *masterLinkStatus) setUp(now time.Time) {
	s.mu.Lock()
	defer s.mu.Unlock()
	s.up, s.since, s.lastErr = true, now, ""
}

func (s *masterLinkStatus) setDown(err error, retry time.Time) {
	s.mu.Lock()
	defer s.mu.Unlock()
	s.up, s.lastErr, s.nextRetry = false, err.Error(), retry
}

func (s *masterLinkStatus) describe(now time.Time) string {
	s.mu.Lock()
	defer s.mu.Unlock()
	switch {
	case s.url == "":
		return "No -master-gateway: this gateway is a master or standalone"
	case s.up:
		return fmt.Sprintf("Master link: up to %s for %s", s.url, now.Sub(s.since).Truncate(time.Second))
	case s.lastErr == "":
		return fmt.Sprintf("Master link: connecting to %s", s.url)
	}
	return fmt.Sprintf("Master link: DOWN to %s: %s (retry in %s)",
		s.url, s.lastErr, max(0, s.nextRetry.Sub(now)).Truncate(time.Second))
}

func runRegionalPeering(signalURL, name string, self ed25519.PrivateKey, pin ed25519.PublicKey) {
	masterLink.mu.Lock()
	masterLink.url = signalURL
	masterLink.mu.Unlock()
	if u, _ := url.Parse(signalURL); u != nil && u.Scheme == "ws" && !isLoopbackHost(u.Hostname()) {
		log.Printf("WARNING: master gateway link %s is not TLS; the handshake holds but the link after it can be taken over", signalURL)
	}
	if pin == nil {
		log.Printf("WARNING: no -master-gateway-key, any key answering at %s is accepted as the master", signalURL)
	}
	backoff := time.Second
	for {
		started := time.Now()
		err := dialMasterOnce(signalURL, name, self, pin)
		log.Printf("master gateway link: %v (retrying in %s)", err, backoff)
		masterLink.setDown(err, time.Now().Add(backoff))
		time.Sleep(backoff)
		if time.Since(started) > time.Minute {
			backoff = time.Second
		} else if backoff < time.Minute {
			backoff *= 2
		}
	}
}

func dialMasterOnce(signalURL, name string, self ed25519.PrivateKey, pin ed25519.PublicKey) error {
	dialer := websocket.Dialer{HandshakeTimeout: 10 * time.Second, Proxy: http.ProxyFromEnvironment}
	conn, _, err := dialer.Dial(signalURL, nil)
	if err != nil {
		return err
	}
	defer conn.Close()
	conn.SetReadLimit(maxSignalMessageBytes)
	conn.SetReadDeadline(time.Now().Add(10 * time.Second))
	masterKey, err := regionalHandshake(conn, self, name, pin)
	if err != nil {
		return fmt.Errorf("handshake: %w", err)
	}
	conn.SetReadLimit(peerLinkReadLimit)
	link := &peerLink{
		name: "master", key: masterKey, role: peerRoleMaster, remoteAddr: conn.RemoteAddr().String(),
		connectedAt: time.Now(), close: func() { conn.Close() },
	}
	peerGateways.add(link)
	defer peerGateways.remove(link)
	masterLink.setUp(link.connectedAt)
	log.Printf("master gateway link up (%s, key %s)", signalURL, peerFingerprint(masterKey))
	defer federation.masterDown(link)
	return runPeerLink(conn, link, func() { go federation.masterUp(link) })
}
