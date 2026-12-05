package main

import (
	"bytes"
	"crypto/ed25519"
	"crypto/hmac"
	"crypto/rand"
	"crypto/sha256"
	"encoding/base64"
	"encoding/binary"
	"encoding/hex"
	"encoding/json"
	"errors"
	"fmt"
	"log"
	"net"
	"net/http"
	"sync"
	"time"

	"github.com/pion/webrtc/v4"
)

// Chained joins: a player stays on the gateway they reached (the entry)
// while the server is registered at another (its home). The entry keeps the
// player's DataChannel; the home opens an ordinary per-client relay socket
// to the server. Game traffic between the two goes over their challenge
// ports, every packet tagged under the mesh pair key; opening and closing
// go over the peer links, through the master when neither end is it.
//
// Only servers that need a relay are chained: they take no rendezvous, so
// nothing but packets crosses once the chain is up.

var chainMagic = []byte("CGRL")

const (
	chainHeaderSize  = 4 + 8 + 8
	chainOpenTimeout = 10 * time.Second
	chainIdleTimeout = 60 * time.Second
)

var chainJoins bool

func peerFingerprintB64(key string) string {
	pub, err := parseServerPublicKey(key)
	if err != nil {
		return "?"
	}
	return peerFingerprint(pub)
}

// chainTag authenticates a packet under the pair key of the two gateways.
func chainTag(pairKey []byte, id uint64, payload []byte) []byte {
	mac := hmac.New(sha256.New, pairKey)
	var idb [8]byte
	binary.BigEndian.PutUint64(idb[:], id)
	mac.Write(idb[:])
	mac.Write(payload)
	return mac.Sum(nil)[:8]
}

func chainPacket(pairKey []byte, id uint64, payload []byte) []byte {
	pkt := make([]byte, 0, chainHeaderSize+len(payload))
	pkt = append(pkt, chainMagic...)
	pkt = binary.BigEndian.AppendUint64(pkt, id)
	pkt = append(pkt, chainTag(pairKey, id, payload)...)
	return append(pkt, payload...)
}

// chainStream is one end of a chained session.
type chainStream struct {
	id     uint64
	peer   string // the other gateway's key, base64
	onData func([]byte)
	close  func()

	mu       sync.Mutex
	addr     *net.UDPAddr // where authentic packets last came from
	lastSeen time.Time
}

type chainRegistry struct {
	mu      sync.Mutex
	streams map[uint64]*chainStream
	// waiting holds entry-side opens until the home answers.
	waiting map[uint64]chan peerMessage
}

var chains = &chainRegistry{streams: map[uint64]*chainStream{}, waiting: map[uint64]chan peerMessage{}}

func (r *chainRegistry) add(s *chainStream) {
	s.lastSeen = time.Now()
	r.mu.Lock()
	r.streams[s.id] = s
	r.mu.Unlock()
}

func (r *chainRegistry) remove(id uint64) *chainStream {
	r.mu.Lock()
	defer r.mu.Unlock()
	s := r.streams[id]
	delete(r.streams, id)
	return s
}

func (r *chainRegistry) get(id uint64) *chainStream {
	r.mu.Lock()
	defer r.mu.Unlock()
	return r.streams[id]
}

func pairKeyBytes(peer string) ([]byte, bool) {
	pk, ok := mesh.pairKey(peer)
	if !ok {
		return nil, false
	}
	raw, err := base64.StdEncoding.DecodeString(pk)
	return raw, err == nil
}

func (s *chainStream) send(payload []byte) error {
	key, ok := pairKeyBytes(s.peer)
	if !ok {
		return errors.New("no pair key for the other gateway")
	}
	s.mu.Lock()
	addr := s.addr
	s.mu.Unlock()
	if addr == nil {
		if addr = mesh.peerAddr(s.peer); addr == nil {
			return errors.New("no address for the other gateway")
		}
	}
	_, err := challengeSock.WriteToUDP(chainPacket(key, s.id, payload), addr)
	return err
}

// receiveChainPacket takes a packet off the challenge socket; it reports
// whether the packet was one.
func receiveChainPacket(pkt []byte, from *net.UDPAddr) bool {
	if len(pkt) < chainHeaderSize || !bytes.Equal(pkt[:4], chainMagic) {
		return false
	}
	id := binary.BigEndian.Uint64(pkt[4:12])
	s := chains.get(id)
	if s == nil {
		return true
	}
	key, ok := pairKeyBytes(s.peer)
	if !ok || !hmac.Equal(pkt[12:20], chainTag(key, id, pkt[chainHeaderSize:])) {
		return true
	}
	s.mu.Lock()
	s.addr, s.lastSeen = from, time.Now()
	s.mu.Unlock()
	s.onData(append([]byte(nil), pkt[chainHeaderSize:]...))
	return true
}

// sweepChains ends chains no packet has come through for a while.
func sweepChains() {
	for range time.Tick(chainIdleTimeout / 2) {
		var idle []*chainStream
		chains.mu.Lock()
		for _, s := range chains.streams {
			s.mu.Lock()
			if time.Since(s.lastSeen) > chainIdleTimeout {
				idle = append(idle, s)
			}
			s.mu.Unlock()
		}
		chains.mu.Unlock()
		for _, s := range idle {
			s.close()
		}
	}
}

// Control ------------------------------------------------------------------

// sendToGateway reaches another gateway over its link, or through the
// master when there is none.
func sendToGateway(key string, m peerMessage) error {
	for _, l := range peerGateways.snapshot() {
		if encodePeerKey(l.key) == key {
			return l.send(m)
		}
	}
	if !isRegional() {
		return errors.New("that gateway isn't connected")
	}
	inner, _ := json.Marshal(m)
	federation.mu.Lock()
	master := federation.master
	federation.mu.Unlock()
	if master == nil {
		return errMasterUnreachable
	}
	return master.send(peerMessage{Type: "peer-forward", To: key, Inner: inner})
}

// forward passes a message between two regional gateways; the sender is
// the link it came in on, whatever it says.
func forward(from *peerLink, m peerMessage) {
	var inner peerMessage
	if json.Unmarshal(m.Inner, &inner) != nil || inner.Type == "peer-forward" {
		return
	}
	inner.From = encodePeerKey(from.key)
	for _, l := range peerGateways.snapshot() {
		if encodePeerKey(l.key) == m.To && l.role == peerRoleRegional {
			l.send(inner)
			return
		}
	}
	if m.To == encodePeerKey(peering.key.Public().(ed25519.PublicKey)) {
		chainMessage(inner.From, inner)
	}
}

// chainMessage handles chain control from the gateway with key from.
func chainMessage(from string, m peerMessage) {
	switch m.Type {
	case "chain-open":
		go openHomeChain(from, m)
	case "chain-ready", "chain-refused":
		chains.mu.Lock()
		reply := chains.waiting[m.Chain]
		chains.mu.Unlock()
		if reply != nil {
			reply <- m
		}
	case "chain-close":
		if s := chains.get(m.Chain); s != nil && s.peer == from {
			s.close()
		}
	}
}

// Home side ----------------------------------------------------------------

// openHomeChain relays a chained player to a server registered here, as if
// they had joined here.
func openHomeChain(from string, m peerMessage) {
	refuse := func(reason string) {
		sendToGateway(from, peerMessage{Type: "chain-refused", Chain: m.Chain, Reason: reason})
	}
	workingSet.servers.RLock()
	srv := workingSet.servers.registry[m.ServerID]
	workingSet.servers.RUnlock()
	if srv == nil || !srv.supports(transportRelay) {
		refuse("the server is not here")
		return
	}
	if chains.get(m.Chain) != nil {
		refuse("chain already open")
		return
	}
	pooledPort := newPortFromPool(&workingSet.relayPortPool)
	if pooledPort == nil {
		refuse("relay port pool exhausted")
		return
	}
	sock, err := net.ListenUDP("udp", &net.UDPAddr{Port: *pooledPort})
	if err != nil {
		freePortFromPool(*pooledPort, &workingSet.relayPortPool)
		refuse("no relay socket")
		return
	}
	nonce := make([]byte, 16)
	rand.Read(nonce)
	sessionID := newSessionID()
	trackingID := newTrackingID("C")
	tag := fmt.Sprintf("[%s/%s chained]", srv.trackingID, trackingID)

	var dest *net.UDPAddr
	var destMu sync.Mutex
	var once sync.Once
	stream := &chainStream{id: m.Chain, peer: from}
	stream.onData = func(payload []byte) {
		destMu.Lock()
		d := dest
		destMu.Unlock()
		if d != nil {
			sock.WriteToUDP(payload, d)
		}
	}
	stream.close = func() {
		once.Do(func() {
			chains.remove(m.Chain)
			sock.Close()
			freePortFromPool(*pooledPort, &workingSet.relayPortPool)
			srv.writeMu.Lock()
			srv.conn.WriteJSON(signalMessage{Type: "client-relay-closed", SessionID: sessionID, TrackingID: trackingID})
			srv.writeMu.Unlock()
			sendToGateway(from, peerMessage{Type: "chain-close", Chain: m.Chain})
			log.Printf("%s chain closed", tag)
		})
	}
	chains.add(stream)

	srv.writeMu.Lock()
	err = srv.conn.WriteJSON(signalMessage{
		Type: "client-relay", SessionID: sessionID, TrackingID: trackingID,
		RelayPort: sock.LocalAddr().(*net.UDPAddr).Port, RelayNonce: hex.EncodeToString(nonce),
	})
	srv.writeMu.Unlock()
	if err != nil {
		stream.close()
		return
	}
	log.Printf("%s chain from gateway %s opened for %q", tag, peerFingerprintB64(from), m.ServerID)
	sendToGateway(from, peerMessage{Type: "chain-ready", Chain: m.Chain})

	// The server punches the relay socket, as for any relayed player.
	buf := make([]byte, 65535)
	sock.SetReadDeadline(time.Now().Add(settings.relayPunchTimeout))
	for {
		n, addr, err := sock.ReadFromUDP(buf)
		if err != nil {
			log.Printf("%s no punch from the server: %v", tag, err)
			stream.close()
			return
		}
		if bytes.Equal(buf[:n], nonce) {
			destMu.Lock()
			dest = addr
			destMu.Unlock()
			break
		}
	}
	sock.SetReadDeadline(time.Time{})
	for {
		n, addr, err := sock.ReadFromUDP(buf)
		if err != nil {
			stream.close()
			return
		}
		destMu.Lock()
		ok := addr.IP.Equal(dest.IP) && addr.Port == dest.Port
		destMu.Unlock()
		if !ok || bytes.Equal(buf[:n], nonce) || bytes.Equal(buf[:n], relayPunchMarker) {
			continue
		}
		stream.send(buf[:n])
	}
}

// Entry side ---------------------------------------------------------------

// chainTarget is a server this gateway would chain a join to.
type chainTarget struct {
	serverID   string
	home       string // home gateway's key
	transports []string
	metadata   []byte
}

func findChainTarget(serverID string) *chainTarget {
	if !chainJoins {
		return nil
	}
	info, ok := federation.remoteInfo(serverID)
	if !ok || !hasTransport(info.Transports, transportRelay) ||
		hasTransport(info.Transports, transportDirect) || hasTransport(info.Transports, transportWebRTC) {
		return nil
	}
	if _, ok := mesh.pairKey(info.Key); !ok {
		return nil
	}
	t := &chainTarget{serverID: serverID, home: info.Key, transports: info.Transports}
	if meta, ok := federation.remoteMetadata(serverID); ok && meta != nil {
		t.metadata = meta.raw
	} else if raw, ok := listedMetadata(serverID); ok {
		t.metadata = raw
	}
	return t
}

// openEntryChain asks the home gateway for a chain and waits for it.
func openEntryChain(t *chainTarget) (uint64, error) {
	var idb [8]byte
	rand.Read(idb[:])
	id := binary.BigEndian.Uint64(idb[:])
	reply := make(chan peerMessage, 1)
	chains.mu.Lock()
	chains.waiting[id] = reply
	chains.mu.Unlock()
	defer func() {
		chains.mu.Lock()
		delete(chains.waiting, id)
		chains.mu.Unlock()
	}()
	if err := sendToGateway(t.home, peerMessage{Type: "chain-open", Chain: id, ServerID: t.serverID}); err != nil {
		return 0, err
	}
	select {
	case m := <-reply:
		if m.Type != "chain-ready" {
			return 0, errors.New(m.Reason)
		}
		return id, nil
	case <-time.After(chainOpenTimeout):
		return 0, errors.New("the server's gateway didn't answer")
	}
}

// handleChainedSignal serves a player's /signal for a server registered at
// another gateway, relaying through that gateway.
func handleChainedSignal(w http.ResponseWriter, r *http.Request, t *chainTarget, iceUDPPortMin, iceUDPPortMax int) {
	clientIP := clientAddr(r)
	if !sessionLimiter.tryAcquire(clientIP, settings.maxSessionsPerIP, settings.maxSessions) {
		writeError(w, http.StatusTooManyRequests, "too many players are connecting through the gateway")
		return
	}
	defer sessionLimiter.release(clientIP)
	conn, err := upgrader.Upgrade(w, r, nil)
	if err != nil {
		return
	}
	defer conn.Close()
	conn.SetReadLimit(maxSignalMessageBytes)
	defer startWSPing(conn, &rttStats{})()
	tag := fmt.Sprintf("[chain %s/%s]", t.serverID, newTrackingID("C"))

	var offer signalMessage
	conn.SetReadDeadline(time.Now().Add(settings.offerTimeout))
	if err := conn.ReadJSON(&offer); err != nil || offer.Type != "offer" {
		return
	}
	conn.SetReadDeadline(time.Time{})

	id, err := openEntryChain(t)
	if err != nil {
		log.Printf("%s chain refused: %v", tag, err)
		conn.WriteJSON(signalMessage{Type: "error", Data: "couldn't reach the server's gateway: " + err.Error()})
		return
	}
	log.Printf("%s chained through gateway %s, from %s", tag, peerFingerprintB64(t.home), signalOrigin(r))

	pc, err := newPeerConnection(iceUDPPortMin, iceUDPPortMax)
	if err != nil {
		sendToGateway(t.home, peerMessage{Type: "chain-close", Chain: id})
		return
	}
	defer pc.Close()

	done := make(chan struct{})
	var once sync.Once
	finish := func() { once.Do(func() { close(done) }) }
	stream := &chainStream{id: id, peer: t.home, onData: func([]byte) {}}
	var dcMu sync.Mutex
	var dc *webrtc.DataChannel
	stream.onData = func(payload []byte) {
		dcMu.Lock()
		d := dc
		dcMu.Unlock()
		if d != nil {
			d.Send(payload)
		}
	}
	stream.close = func() {
		chains.remove(id)
		finish()
	}
	chains.add(stream)
	defer func() {
		if chains.remove(id) != nil {
			sendToGateway(t.home, peerMessage{Type: "chain-close", Chain: id})
		}
	}()

	pc.OnDataChannel(func(channel *webrtc.DataChannel) {
		channel.OnMessage(func(msg webrtc.DataChannelMessage) {
			if err := stream.send(msg.Data); err != nil {
				log.Printf("%s chain send failed: %v", tag, err)
			}
		})
		channel.OnClose(finish)
		dcMu.Lock()
		dc = channel
		dcMu.Unlock()
	})
	if err := pc.SetRemoteDescription(webrtc.SessionDescription{Type: webrtc.SDPTypeOffer, SDP: offer.SDP}); err != nil {
		return
	}
	answer, err := pc.CreateAnswer(nil)
	if err != nil {
		return
	}
	gathered := webrtc.GatheringCompletePromise(pc)
	if pc.SetLocalDescription(answer) != nil {
		return
	}
	<-gathered
	if err := conn.WriteJSON(signalMessage{
		Type: "answer", SDP: pc.LocalDescription().SDP, SessionID: newSessionID(),
		ServerTransports: []string{transportRelay}, MetadataPayload: string(t.metadata),
	}); err != nil {
		return
	}

	go func() {
		<-done
		conn.Close()
	}()
	for {
		var m signalMessage
		if conn.ReadJSON(&m) != nil {
			return
		}
	}
}
