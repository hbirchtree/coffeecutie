package main

import (
	"crypto/ed25519"
	"crypto/rand"
	"encoding/base64"
	"log"
	"net"
	"net/url"
	"sort"
	"strconv"
	"strings"
	"sync"
	"time"

	"github.com/pion/stun/v3"
)

// Gateway mesh: regional gateways measure each other with STUN probes on
// their challenge ports. The master hands each pair a key over the peer
// links; probes and their replies carry MESSAGE-INTEGRITY under it, so an
// outsider can neither be measured as a gateway nor forge an answer. Each
// regional gateway reports its averages to the master, which keeps the
// matrix for routing.

const (
	meshProbeInterval = 5 * time.Second
	meshSampleMaxAge  = 30 * time.Second
	meshPairKeySize   = 32
)

// meshPeer is one entry of the roster the master sends a regional gateway.
type meshPeer struct {
	Key     string `json:"key"` // base64 Ed25519, also the STUN USERNAME
	Name    string `json:"name"`
	Addr    string `json:"addr"`
	PairKey string `json:"pairKey"`
	// URL is where players reach it, as the master's peer key file says.
	URL string `json:"url,omitempty"`
}

type meshSample struct {
	rtt time.Duration
	at  time.Time
}

type meshState struct {
	mu sync.Mutex

	// Master side.
	probeAddrs map[*peerLink]string
	pairKeys   map[[2]string]string
	matrix     map[string]map[string]meshSample // reporter key -> peer key

	// Regional side.
	roster map[string]meshPeer
	rtts   map[string]*rttStats
}

var mesh = newMeshState()

func newMeshState() *meshState {
	return &meshState{
		probeAddrs: map[*peerLink]string{},
		pairKeys:   map[[2]string]string{},
		matrix:     map[string]map[string]meshSample{},
		roster:     map[string]meshPeer{},
		rtts:       map[string]*rttStats{},
	}
}

func pairID(a, b string) [2]string {
	if a > b {
		a, b = b, a
	}
	return [2]string{a, b}
}

// Master side ---------------------------------------------------------------

func (s *meshState) regionalInfo(link *peerLink, m peerMessage) {
	host := m.ProbeHost
	if host == "" {
		host, _, _ = net.SplitHostPort(link.remoteAddr)
		if host == "" {
			host = link.remoteAddr
		}
	}
	if m.ProbePort <= 0 || m.ProbePort > 65535 || net.ParseIP(host) == nil {
		log.Printf("gateway peer %q: unusable probe address %q:%d", link.name, host, m.ProbePort)
		return
	}
	s.mu.Lock()
	s.probeAddrs[link] = net.JoinHostPort(host, strconv.Itoa(m.ProbePort))
	s.mu.Unlock()
	s.sendRosters()
}

func (s *meshState) regionalDown(link *peerLink) {
	gone := encodePeerKey(link.key)
	s.mu.Lock()
	delete(s.probeAddrs, link)
	for id := range s.pairKeys {
		if id[0] == gone || id[1] == gone {
			delete(s.pairKeys, id)
		}
	}
	delete(s.matrix, gone)
	s.mu.Unlock()
	s.sendRosters()
}

// sendRosters tells every regional gateway about the others it can probe.
func (s *meshState) sendRosters() {
	s.mu.Lock()
	type member struct {
		link *peerLink
		key  string
		addr string
	}
	var members []member
	for link, addr := range s.probeAddrs {
		members = append(members, member{link, encodePeerKey(link.key), addr})
	}
	// The master pairs up too; regional gateways know its host from the
	// address they dial, so only the port goes out.
	self := member{nil, encodePeerKey(peering.key.Public().(ed25519.PublicKey)), ":" + strconv.Itoa(settings.punchPortToAdvertise)}
	if len(members) > 0 {
		members = append(members, self)
	}
	rosters := map[*peerLink][]meshPeer{}
	if len(members) == 0 {
		s.mu.Unlock()
		s.setRoster(nil)
		return
	}
	for _, a := range members {
		roster := []meshPeer{}
		for _, b := range members {
			if a.key == b.key {
				continue
			}
			id := pairID(a.key, b.key)
			pk, ok := s.pairKeys[id]
			if !ok {
				raw := make([]byte, meshPairKeySize)
				rand.Read(raw)
				pk = base64.StdEncoding.EncodeToString(raw)
				s.pairKeys[id] = pk
			}
			name := "master"
			if b.link != nil {
				name = b.link.name
			}
			url := ""
			if b.link != nil {
				url = peering.urls[string(b.link.key)]
			}
			roster = append(roster, meshPeer{Key: b.key, Name: name, Addr: b.addr, PairKey: pk, URL: url})
		}
		rosters[a.link] = roster
	}
	s.mu.Unlock()
	s.setRoster(nil)
	for link, roster := range rosters {
		if link == nil {
			s.setRoster(roster)
			continue
		}
		link.send(peerMessage{Type: "peer-roster", Roster: roster})
	}
}

func (s *meshState) report(link *peerLink, rtts map[string]float64) {
	from := encodePeerKey(link.key)
	now := time.Now()
	row := map[string]meshSample{}
	for to, ms := range rtts {
		if ms > 0 && ms < 60000 {
			row[to] = meshSample{time.Duration(ms * float64(time.Millisecond)), now}
		}
	}
	s.mu.Lock()
	s.matrix[from] = row
	s.mu.Unlock()
}

// links is the current matrix in the route planner's form, with names
// standing in for keys; stale rows are left out.
func (s *meshState) links(now time.Time) map[[2]string]time.Duration {
	names := map[string]string{}
	for _, l := range peerGateways.snapshot() {
		names[encodePeerKey(l.key)] = l.name
	}
	s.mu.Lock()
	defer s.mu.Unlock()
	out := map[[2]string]time.Duration{}
	for from, row := range s.matrix {
		for to, sample := range row {
			if now.Sub(sample.at) > meshSampleMaxAge || names[from] == "" || names[to] == "" {
				continue
			}
			id := [2]string{names[from], names[to]}
			if cur, ok := out[id]; !ok || sample.rtt < cur {
				out[id] = sample.rtt
			}
		}
	}
	return out
}

// Regional side -------------------------------------------------------------

func (s *meshState) setRoster(roster []meshPeer) {
	s.mu.Lock()
	defer s.mu.Unlock()
	s.roster = map[string]meshPeer{}
	for _, p := range roster {
		s.roster[p.Key] = p
		if s.rtts[p.Key] == nil {
			s.rtts[p.Key] = &rttStats{}
		}
	}
	for key := range s.rtts {
		if _, ok := s.roster[key]; !ok {
			delete(s.rtts, key)
		}
	}
}

// peerAddr is where a roster gateway takes probes and chained packets; the
// master's host is the one dialled for the peer link.
func (s *meshState) peerAddr(peerKey string) *net.UDPAddr {
	s.mu.Lock()
	defer s.mu.Unlock()
	p, ok := s.roster[peerKey]
	if !ok {
		return nil
	}
	return s.peerAddrLocked(p)
}

func (s *meshState) peerAddrLocked(p meshPeer) *net.UDPAddr {
	addr := p.Addr
	if strings.HasPrefix(addr, ":") {
		masterLink.mu.Lock()
		u, err := url.Parse(masterLink.url)
		masterLink.mu.Unlock()
		if err != nil || u.Hostname() == "" {
			return nil
		}
		addr = net.JoinHostPort(u.Hostname(), addr[1:])
	}
	resolved, err := net.ResolveUDPAddr("udp", addr)
	if err != nil {
		return nil
	}
	return resolved
}

func (s *meshState) pairKey(peerKey string) (string, bool) {
	s.mu.Lock()
	defer s.mu.Unlock()
	p, ok := s.roster[peerKey]
	return p.PairKey, ok
}

// answer signs the reply to a probe from a roster peer; nil leaves it to
// the public responder.
func (s *meshState) answer(req *stun.Message, addr *net.UDPAddr) []byte {
	var user stun.Username
	if user.GetFrom(req) != nil {
		return nil
	}
	pk, ok := s.pairKey(user.String())
	if !ok || stun.NewShortTermIntegrity(pk).Check(req) != nil {
		return nil
	}
	resp, err := stun.Build(
		stun.NewTransactionIDSetter(req.TransactionID),
		stun.BindingSuccess,
		&stun.XORMappedAddress{IP: addr.IP, Port: addr.Port},
		stun.NewShortTermIntegrity(pk),
	)
	if err != nil {
		return nil
	}
	return resp.Raw
}

// runMeshProbes probes the roster from its own socket and reports to the
// master each round.
func runMeshProbes(self ed25519.PublicKey) {
	sock, err := net.ListenUDP("udp", &net.UDPAddr{})
	if err != nil {
		log.Printf("gateway mesh: no probe socket: %v", err)
		return
	}
	username := encodePeerKey(self)
	type outstanding struct {
		peer, pairKey string
		sent          time.Time
	}
	var mu sync.Mutex
	pending := map[[stun.TransactionIDSize]byte]outstanding{}

	go func() {
		buf := make([]byte, 512)
		for {
			n, _, err := sock.ReadFromUDP(buf)
			if err != nil {
				return
			}
			resp := &stun.Message{Raw: append([]byte(nil), buf[:n]...)}
			if resp.Decode() != nil || resp.Type != stun.BindingSuccess {
				continue
			}
			mu.Lock()
			probe, ok := pending[resp.TransactionID]
			delete(pending, resp.TransactionID)
			mu.Unlock()
			if !ok || stun.NewShortTermIntegrity(probe.pairKey).Check(resp) != nil {
				continue
			}
			mesh.mu.Lock()
			stats := mesh.rtts[probe.peer]
			mesh.mu.Unlock()
			if stats != nil {
				stats.recordRTT(time.Since(probe.sent))
			}
		}
	}()

	for range time.Tick(meshProbeInterval) {
		mesh.mu.Lock()
		roster := make([]meshPeer, 0, len(mesh.roster))
		for _, p := range mesh.roster {
			roster = append(roster, p)
		}
		report := map[string]float64{}
		for key, stats := range mesh.rtts {
			if avg := stats.stats().Avg; avg > 0 {
				report[key] = float64(avg) / float64(time.Millisecond)
			}
		}
		mesh.mu.Unlock()

		mu.Lock()
		pending = map[[stun.TransactionIDSize]byte]outstanding{}
		mu.Unlock()
		for _, p := range roster {
			addr := mesh.peerAddr(p.Key)
			if addr == nil {
				continue
			}
			req, err := stun.Build(stun.TransactionID, stun.BindingRequest,
				stun.NewUsername(username), stun.NewShortTermIntegrity(p.PairKey))
			if err != nil {
				continue
			}
			mu.Lock()
			pending[req.TransactionID] = outstanding{p.Key, p.PairKey, time.Now()}
			mu.Unlock()
			sock.WriteToUDP(req.Raw, addr)
		}
		if len(report) > 0 {
			federation.tell(peerMessage{Type: "peer-rtt", RTTs: report})
		}
	}
}

// meshRows is the matrix for the admin interface, by name.
func meshRows(now time.Time) []string {
	links := mesh.links(now)
	rows := make([]string, 0, len(links))
	for id, rtt := range links {
		rows = append(rows, id[0]+" -> "+id[1]+": "+formatRTT(rtt))
	}
	sort.Strings(rows)
	return rows
}
