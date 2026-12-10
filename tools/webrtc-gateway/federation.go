package main

import (
	"bytes"
	"crypto/ed25519"
	"encoding/json"
	"errors"
	"fmt"
	"log"
	"strings"
	"sync"
	"time"
)

// Federation: the master keeps the one server list and the one table of
// serverId key bindings. A regional gateway verifies a registration itself,
// then claims the ID from the master before activating it, forwards its
// metadata and releases it when the server leaves. The master pushes the
// merged list back, so every gateway serves the same one.

const (
	federationClaimTimeout = 5 * time.Second
	federationPushInterval = 2 * time.Second
	// peerLinkReadLimit covers a whole server list; peers are authenticated.
	peerLinkReadLimit = 8 << 20
)

var errMasterUnreachable = errors.New("the master gateway can't be reached")

// remoteServer is a server registered at a regional gateway, on the master.
type remoteServer struct {
	link       *peerLink
	key        ed25519.PublicKey
	transports []string
	metadata   *serverMetadata
}

type federationState struct {
	mu sync.Mutex

	// Master side.
	remote map[string]*remoteServer

	// Regional side.
	master  *peerLink
	seq     uint64
	waiting map[uint64]chan peerMessage
	// list is the master's last pushed /server-list body, homes where its
	// servers are joined.
	list    []byte
	homes   map[string]string
	remotes map[string]remoteServerInfo
}

// remoteServerInfo is where a server is held, for chaining a join to it.
type remoteServerInfo struct {
	Key        string   `json:"key"` // the holding gateway's key, base64
	Transports []string `json:"transports"`
}

var federation = &federationState{remote: map[string]*remoteServer{}, waiting: map[uint64]chan peerMessage{}}

func isRegional() bool {
	masterLink.mu.Lock()
	defer masterLink.mu.Unlock()
	return masterLink.url != ""
}

// Regional side -------------------------------------------------------------

// claim asks the master for id under key; nil means it is bound and listed.
func (f *federationState) claim(id string, key ed25519.PublicKey, transports []string) error {
	f.mu.Lock()
	link := f.master
	if link == nil {
		f.mu.Unlock()
		return errMasterUnreachable
	}
	f.seq++
	seq := f.seq
	reply := make(chan peerMessage, 1)
	f.waiting[seq] = reply
	f.mu.Unlock()
	defer func() {
		f.mu.Lock()
		delete(f.waiting, seq)
		f.mu.Unlock()
	}()

	if err := link.send(peerMessage{
		Type: "peer-claim", Seq: seq, ServerID: id,
		PublicKey: encodePeerKey(key), Transports: transports,
	}); err != nil {
		return errMasterUnreachable
	}
	select {
	case m := <-reply:
		if m.Type != "peer-claim-ok" {
			return fmt.Errorf("refused by the master gateway: %s", m.Reason)
		}
		return nil
	case <-time.After(federationClaimTimeout):
		return errMasterUnreachable
	}
}

// tell sends to the master if the link is up; the master drops what a
// regional gateway had when its link goes, so nothing is lost by skipping.
func (f *federationState) tell(m peerMessage) {
	f.mu.Lock()
	link := f.master
	f.mu.Unlock()
	if link != nil {
		link.send(m)
	}
}

func (f *federationState) metadataChanged(id string, raw []byte) {
	if isRegional() {
		f.tell(peerMessage{Type: "peer-metadata", ServerID: id, Data: string(raw)})
	}
}

func (f *federationState) released(id string) {
	if isRegional() {
		f.tell(peerMessage{Type: "peer-release", ServerID: id})
	}
}

// masterUp claims every server that went active while the master was away
// or before it restarted. One the master refuses is dropped.
func (f *federationState) masterUp(link *peerLink) {
	f.mu.Lock()
	f.master = link
	f.mu.Unlock()
	link.send(peerMessage{Type: "peer-info", ProbePort: settings.punchPortToAdvertise, ProbeHost: settings.publicIP})
	for id, srv := range activeLocalServers() {
		if err := f.claim(id, srv.publicKey, srv.transports); err != nil {
			if errors.Is(err, errMasterUnreachable) {
				return
			}
			log.Printf("%s %q dropped on reconnecting to the master: %v", srv.tag(), id, err)
			journalServerEvent(srv, id, "federation", "rejected", err.Error())
			srv.conn.Close()
			continue
		}
		srv.mu.Lock()
		meta := srv.metadata
		srv.mu.Unlock()
		if meta != nil {
			f.tell(peerMessage{Type: "peer-metadata", ServerID: id, Data: string(meta.raw)})
		}
	}
}

func (f *federationState) masterDown(link *peerLink) {
	f.mu.Lock()
	defer f.mu.Unlock()
	if f.master == link {
		f.master, f.list, f.homes, f.remotes = nil, nil, nil, nil
		mesh.setRoster(nil)
	}
}

func (f *federationState) fromMaster(m peerMessage) {
	switch m.Type {
	case "peer-claim-ok", "peer-claim-refused":
		f.mu.Lock()
		reply := f.waiting[m.Seq]
		f.mu.Unlock()
		if reply != nil {
			reply <- m
		}
	case "peer-servers":
		f.mu.Lock()
		f.list, f.homes, f.remotes = append([]byte(nil), m.Servers...), m.Homes, m.Remotes
		f.mu.Unlock()
	case "peer-roster":
		mesh.setRoster(m.Roster)
	case "chain-open", "chain-ready", "chain-refused", "chain-close":
		from := m.From
		if from == "" {
			f.mu.Lock()
			if f.master != nil {
				from = encodePeerKey(f.master.key)
			}
			f.mu.Unlock()
		}
		chainMessage(from, m)
	}
}

// masterList is the master's list while the link is up.
func (f *federationState) masterList() []byte {
	f.mu.Lock()
	defer f.mu.Unlock()
	return f.list
}

func activeLocalServers() map[string]*registeredServer {
	out := map[string]*registeredServer{}
	workingSet.servers.RLock()
	defer workingSet.servers.RUnlock()
	for id, srv := range workingSet.servers.registry {
		srv.mu.Lock()
		if srv.active {
			out[id] = srv
		}
		srv.mu.Unlock()
	}
	return out
}

// Master side ---------------------------------------------------------------

func (f *federationState) fromRegional(link *peerLink, m peerMessage) {
	switch m.Type {
	case "peer-claim":
		reply := peerMessage{Type: "peer-claim-ok", Seq: m.Seq}
		if err := f.acceptClaim(link, m); err != nil {
			reply = peerMessage{Type: "peer-claim-refused", Seq: m.Seq, Reason: err.Error()}
			log.Printf("gateway peer %q: claim for %q refused: %v", link.name, m.ServerID, err)
		} else {
			log.Printf("gateway peer %q: %q registered there", link.name, m.ServerID)
		}
		link.send(reply)
	case "peer-metadata":
		f.mu.Lock()
		srv := f.remote[m.ServerID]
		f.mu.Unlock()
		if srv == nil || srv.link != link || len(m.Data) > maxMetadataBytes {
			return
		}
		if err := verifyMetadataSignature([]byte(m.Data), srv.key); err != nil {
			log.Printf("gateway peer %q: metadata for %q rejected: %v", link.name, m.ServerID, err)
			return
		}
		meta := newServerMetadata([]byte(m.Data), "gateway peer "+link.name+": "+m.ServerID+":")
		f.mu.Lock()
		srv.metadata = meta
		f.mu.Unlock()
	case "peer-release":
		f.mu.Lock()
		if srv := f.remote[m.ServerID]; srv != nil && srv.link == link {
			delete(f.remote, m.ServerID)
		}
		f.mu.Unlock()
		serverIDOwners.touch(m.ServerID, time.Now())
	case "peer-info":
		mesh.regionalInfo(link, m)
	case "peer-rtt":
		mesh.report(link, m.RTTs)
	case "peer-forward":
		forward(link, m)
	case "chain-open", "chain-ready", "chain-refused", "chain-close":
		chainMessage(encodePeerKey(link.key), m)
	}
}

func (f *federationState) acceptClaim(link *peerLink, m peerMessage) error {
	key, err := parseServerPublicKey(m.PublicKey)
	if err != nil {
		return err
	}
	if m.ServerID == "" || len(m.ServerID) > maxServerIDLength || len(m.Transports) == 0 {
		return errors.New("malformed claim")
	}
	workingSet.servers.RLock()
	_, local := workingSet.servers.registry[m.ServerID]
	workingSet.servers.RUnlock()
	if local {
		return fmt.Errorf("serverId %q is already registered", m.ServerID)
	}
	now := time.Now()
	f.mu.Lock()
	defer f.mu.Unlock()
	if srv := f.remote[m.ServerID]; srv != nil && (srv.link != link || !bytes.Equal(srv.key, key)) {
		return fmt.Errorf("serverId %q is already registered", m.ServerID)
	}
	if err := serverIDOwners.check(m.ServerID, key, now); err != nil {
		return err
	}
	serverIDOwners.claim(m.ServerID, key, now)
	f.remote[m.ServerID] = &remoteServer{link: link, key: key, transports: m.Transports}
	return nil
}

// takenElsewhere reports a serverId a regional gateway holds, for the
// master's own registrations.
func (f *federationState) takenElsewhere(id string) bool {
	f.mu.Lock()
	defer f.mu.Unlock()
	_, ok := f.remote[id]
	return ok
}

func (f *federationState) regionalDown(link *peerLink) {
	f.mu.Lock()
	var gone []string
	for id, srv := range f.remote {
		if srv.link == link {
			gone = append(gone, id)
			delete(f.remote, id)
		}
	}
	f.mu.Unlock()
	for _, id := range gone {
		serverIDOwners.touch(id, time.Now())
	}
}

func (f *federationState) remoteListings() []ServerListing {
	f.mu.Lock()
	defer f.mu.Unlock()
	out := make([]ServerListing, 0, len(f.remote))
	for id, srv := range f.remote {
		out = append(out, makeListing(id, srv.key, srv.metadata))
	}
	return out
}

func (f *federationState) remoteMetadata(id string) (*serverMetadata, bool) {
	f.mu.Lock()
	defer f.mu.Unlock()
	srv, ok := f.remote[id]
	if !ok {
		return nil, false
	}
	return srv.metadata, true
}

// pushServerLists sends the merged list to each regional gateway whenever
// it differs from what that gateway last got.
func pushServerLists() {
	sent := map[*peerLink][]byte{}
	for range time.Tick(federationPushInterval) {
		list, err := json.Marshal(buildServerList())
		if err != nil {
			continue
		}
		msg := peerMessage{Type: "peer-servers", Servers: list, Homes: federation.remoteHomes(), Remotes: federation.allRemotes()}
		body, _ := json.Marshal(msg)
		live := map[*peerLink][]byte{}
		for _, link := range peerGateways.snapshot() {
			if link.role != peerRoleRegional {
				continue
			}
			if last, ok := sent[link]; ok && bytes.Equal(last, body) {
				live[link] = last
				continue
			}
			if link.send(msg) == nil {
				live[link] = body
			}
		}
		sent = live
	}
}

// Shared ------------------------------------------------------------------

// allRemotes says which gateway holds every server the master lists.
func (f *federationState) allRemotes() map[string]remoteServerInfo {
	self := encodePeerKey(peering.key.Public().(ed25519.PublicKey))
	out := map[string]remoteServerInfo{}
	for id, srv := range activeLocalServers() {
		out[id] = remoteServerInfo{Key: self, Transports: srv.transports}
	}
	f.mu.Lock()
	defer f.mu.Unlock()
	for id, srv := range f.remote {
		out[id] = remoteServerInfo{Key: encodePeerKey(srv.link.key), Transports: srv.transports}
	}
	return out
}

// remoteInfo is where a server not registered here is held.
func (f *federationState) remoteInfo(id string) (remoteServerInfo, bool) {
	f.mu.Lock()
	defer f.mu.Unlock()
	if srv, ok := f.remote[id]; ok {
		return remoteServerInfo{Key: encodePeerKey(srv.link.key), Transports: srv.transports}, true
	}
	info, ok := f.remotes[id]
	return info, ok
}

// remoteHomes maps each regional gateway's servers to its address for
// players, where the operator gave one.
func (f *federationState) remoteHomes() map[string]string {
	f.mu.Lock()
	defer f.mu.Unlock()
	homes := map[string]string{}
	for id, srv := range f.remote {
		homes[id] = peering.urls[string(srv.link.key)]
	}
	return homes
}

// homeGateway is where a server listed here but registered elsewhere is
// joined; url is empty when that gateway has no address for players.
func homeGateway(id string) (url string, listed bool) {
	if federation.takenElsewhere(id) {
		return federation.remoteHomes()[id], true
	}
	federation.mu.Lock()
	home, ok := federation.homes[id]
	federation.mu.Unlock()
	if ok {
		if home == "" {
			masterLink.mu.Lock()
			home = strings.TrimSuffix(masterLink.url, "/gateway-signal")
			masterLink.mu.Unlock()
		}
		return home, true
	}
	return "", false
}

// listedMetadata finds a server's metadata in what the master pushed.
func listedMetadata(id string) (json.RawMessage, bool) {
	list := federation.masterList()
	if list == nil {
		return nil, false
	}
	var parsed ServerList
	if json.Unmarshal(list, &parsed) != nil {
		return nil, false
	}
	for _, s := range parsed.Servers {
		if s.Name == id {
			return s.Metadata, true
		}
	}
	return nil, false
}
