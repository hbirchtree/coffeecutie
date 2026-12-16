// webrtc-gateway brings players to the game servers registered with it. A
// player opens a WebRTC DataChannel to the gateway (ICE/DTLS/SCTP), and what
// it sends reaches the server one of three ways, as the server offers:
//
//	relay:  re-emitted as plain UDP datagrams to the server's own socket
//	webrtc: copied to a second DataChannel the server opens for the session
//	direct: not through here -- only the rendezvous is, and the relay that
//	        stood in is retired once the two have a route of their own
//
// The gateway never looks inside what it carries (GameNetworkingSockets, in
// this project's case): it is a transport bridge, not a game-aware proxy.
//
// A server registers over /server-signal under an Ed25519 public key and
// proves it holds that key by signing a challenge nonce. A UDP server proves
// it is routable too: its nonce only reaches it through its own punch at
// this gateway's challenge socket. A serverId stays bound to the key that
// claimed it (-server-id-memory), so no other key can register the same
// name, and the gateway never sends to an address it hasn't first observed
// as a packet source.
//
// /server-list gives each server's id, metadata and key. A player joining
// from that list pins the key listed here, so for that join this gateway is
// what vouches for the server; one given the server's own join string pins
// the key in it, whatever this gateway says.
//
// Gateways peer (gateway_peering.go, federation.go): a master lists the
// servers of its regional gateways, and a join for a server held elsewhere
// is handed to that gateway or chained through it (route.go, chain.go).
//
// What an unauthenticated peer may cost this process is bounded in
// access.go: browser origins (-allowed-origins), per-address session and
// registration caps keyed on the client behind the TLS-terminating proxy
// (-trusted-proxy), message size limits and a deadline for the first
// message on every signaling socket.
//
// Each relayed client gets its own relay socket, whose local port is
// ephemeral by default (-relay-port-min/-relay-port-max bound it to a range
// for hosting behind a firewall). Nothing ever dials *into* it: the server
// punches it first with the session's nonce, and the source of that punch
// becomes the relay destination.
//
// Signaling is a minimal non-trickle-ICE WebSocket protocol: the client
// posts a complete offer (after its own ICE gathering finishes), the
// gateway answers once its own (ICE-lite) gathering finishes. There are no
// separate candidate messages.
//
// The gateway also relays GameNetworkingSockets' own rendezvous signaling
// (the ConnectRequest/ConnectOK handshake GNS does through its
// ISteamNetworkingConnectionSignaling) without parsing it: each server keeps
// a persistent /server-signal connection, each client's /signal connection
// is given an opaque session ID with the SDP answer, and "gns-rendezvous"
// messages tagged with that ID are routed between the two by ID alone.
//
// Either side may follow up with "gns-connected" once that handshake lands
// a direct connection between client and server: the relay was only
// standing in until then, so the gateway retires it (DataChannel closed,
// relay socket and port freed) and keeps the session only to show it.
//
// With -journal-db set, every lifecycle step above (registration,
// challenge, session, ICE, DataChannel, relay punch, teardown) is also
// written to a SQLite file, tagged with the tracking IDs from the logs,
// and searchable from the admin interface's Search tab. See journal.go.
package main

import (
	"bytes"
	"crypto/ed25519"
	"crypto/rand"
	"crypto/subtle"
	"encoding/base64"
	"encoding/hex"
	"encoding/json"
	"flag"
	"fmt"
	"log"
	"net"
	"net/http"
	"os"
	"path/filepath"
	"sort"
	"strconv"
	"strings"
	"sync"
	"sync/atomic"
	"time"

	"github.com/gorilla/websocket"
	"github.com/pion/webrtc/v4"
)

type signalMessage struct {
	Type string `json:"type"`
	SDP  string `json:"sdp,omitempty"`

	// SessionID identifies a /signal client for gns-rendezvous routing.
	// Gateway-assigned, returned to the client on its "answer" message.
	SessionID string `json:"sessionId,omitempty"`
	// Data is an opaque (base64, by convention on the C++ side) blob for
	// "gns-rendezvous" messages — the gateway never inspects it.
	Data string `json:"data,omitempty"`

	ServerID string `json:"serverId,omitempty"`
	// ServerTransports says how this server can be reached, most-preferred
	// first. Routes, not protocols: "relay" and "direct" are the same server on
	// the same UDP socket, and differ only in whether this gateway sits in
	// the middle.
	//
	// A list rather than one value because they are not exclusive: a server
	// with a real UDP socket offers both, and only
	// the client knows which of those it can use (a browser can do neither
	// half of ICE). Most-preferred first.
	//
	// Sent by the server on "register" and reported back on "answer".
	ServerTransports []string `json:"serverTransports,omitempty"`
	Nonce            string   `json:"nonce,omitempty"`
	RelayPort        int      `json:"relayPort,omitempty"`
	RelayNonce       string   `json:"relayNonce,omitempty"`
	// MetadataPayload is the server's most recent signed metadata JSON,
	// forwarded verbatim so clients can verify the server's identity
	// independently of the gateway.
	MetadataPayload string `json:"metadata,omitempty"`
	// PunchPort is sent in the "register-pending" reply: the UDP port the
	// registering server must punch its return-routability probe at. Told
	// explicitly rather than guessed from the WS URL, since behind a TLS
	// reverse proxy or docker port mapping the URL's port has nothing to
	// do with the gateway's actual UDP port.
	PunchPort        int    `json:"punchPort,omitempty"`
	TrackingID       string `json:"trackingId,omitempty"`
	ServerTrackingID string `json:"serverTrackingId,omitempty"`
	// PublicKey (base64, raw 32-byte Ed25519) comes with "register" and names
	// the key the serverId is bound to; Signature (base64) comes with
	// "challenge-response" and is that key's signature over
	// registrationChallenge(serverId, nonce).
	PublicKey string `json:"publicKey,omitempty"`
	Signature string `json:"signature,omitempty"`
	// HostToken rides on every gns-rendezvous relayed to a WebRTC-hosted
	// server: the credential its host-side DataChannel dial must present
	// (/signal?role=host&session=<id>&token=<hostToken>). The client never
	// sees it, so it cannot occupy its own session's host slot.
	HostToken string `json:"hostToken,omitempty"`
	// ServerRTTMs comes with a client's "answer": this gateway's round trip
	// to the server, over its signaling socket, when one has been measured.
	ServerRTTMs float64 `json:"serverRttMs,omitempty"`
}

const registerPunchPrefix = "COFFEE-REG-PUNCH:"

// These name the ways a client can reach a server. They are about the route,
// not the protocol: "relay" and "direct" describe the same server with the
// same UDP socket, differing only in whether the gateway sits in the middle.
//
//	relay:  client --DataChannel--> gateway --UDP--> server's socket
//	direct: client --------------ICE--------------> server's socket
//	webrtc: client --DataChannel--> gateway --DataChannel--> server
const (
	// transportRelay: the gateway relays between the client's DataChannel and
	// the server's real GNS UDP socket, through a punched mapping. Named for
	// the route rather than for UDP, because "direct" reaches that same
	// socket.
	transportRelay = "relay"
	// transportWebRTC: the server is a DataChannel peer itself (browser host,
	// or anywhere UDP is unusable), so the gateway splices the client's
	// DataChannel to a second one the server opens for that session -- no UDP,
	// no punch, no relay port. Still a relay, but a differently shaped one,
	// and the client has to do something different to use it.
	transportWebRTC = "webrtc"
	// transportDirect: the server's socket reached with no relay in the
	// middle -- GNS's P2P rendezvous still runs through this gateway, but ICE
	// finds the path and the data plane never touches it. Advertised
	// alongside "relay", never instead of it, since a browser client can do
	// neither half of ICE and must still go through the gateway.
	transportDirect = "direct"
)

// knownTransports is the set a server may advertise. Unknown entries are
// dropped rather than rejected: a newer peer naming a transport this build
// has never heard of should fall back to the ones it shares with us, not
// fail to register.
var knownTransports = map[string]bool{
	transportRelay:  true,
	transportWebRTC: true,
	transportDirect: true,
}

// parseTransports normalizes what a server sent into a non-empty, de-duplicated
// list of transports this gateway understands, preserving the sender's order
// because it expresses preference.
func parseTransports(m signalMessage) ([]string, error) {
	raw := m.ServerTransports
	if len(raw) == 0 {
		return []string{transportRelay}, nil
	}
	var out []string
	seen := map[string]bool{}
	for _, t := range raw {
		if !knownTransports[t] || seen[t] {
			continue
		}
		seen[t] = true
		out = append(out, t)
	}
	if len(out) == 0 {
		return nil, fmt.Errorf("register: no usable transport in %v", raw)
	}
	return out, nil
}

func hasTransport(transports []string, want string) bool {
	for _, t := range transports {
		if t == want {
			return true
		}
	}
	return false
}

// firstTransport is the preferred entry, for callers that want one value and
// understand the whole vocabulary.
func firstTransport(transports []string) string {
	if len(transports) == 0 {
		return transportRelay
	}
	return transports[0]
}

func (s *registeredServer) supports(transport string) bool {
	if s == nil {
		return false
	}
	return hasTransport(s.transports, transport)
}

var relayPunchMarker = []byte("COFFEE-NAT-PUNCH")

var upgrader = websocket.Upgrader{
	// See checkOrigin (access.go) and -allowed-origins.
	CheckOrigin: checkOrigin,
	Error:       upgradeError,
}

// clientSession is a registered /signal connection, keyed by session ID
// so a server's gns-rendezvous reply can be routed back to the right
// browser client without the gateway understanding GNS's protocol.
type clientSession struct {
	conn *websocket.Conn
	// gorilla/websocket connections support one concurrent writer; the
	// initial answer and later server->client relay writes can race
	// without this.
	writeMu          sync.Mutex
	serverID         string
	relayPort        int
	trackingID       string
	serverTrackingID string
	// clientIP is what the per-address session cap was charged to.
	clientIP string
	// hostToken is the credential a WebRTC-hosted server presents to attach
	// its half of this session's DataChannel bridge (see signalMessage).
	hostToken string

	mu sync.Mutex
	// serverAddr is the resolved UDP address this session's relay socket
	// is talking to. Nil until the server's NAT punch arrives.
	serverAddr *net.UDPAddr
	// peerLocalPort/peerRemoteAddr are the selected ICE candidate pair
	// for the browser<->gateway WebRTC leg itself -- distinct from both
	// serverAddr (gateway<->game-server UDP leg) and conn.RemoteAddr()
	// (the signaling websocket's TCP address, not the media path). Zero
	// value / nil until ICE has connected and picked a pair.
	peerLocalPort  int
	peerRemoteAddr *net.UDPAddr
	// dataChannel is the relay DataChannel, set once OnDataChannel fires.
	// Closing it tears down the relay (see each branch's OnClose) -- this
	// is how a "gns-connected" signal (see closeSessionRelay) retires a
	// session once GNS's own direct P2P connection has made the relay
	// redundant.
	dataChannel *webrtc.DataChannel
	// protocol is "WebRTC" (the default -- traffic still flows through
	// the relayed DataChannel) or "UDP" once closeSessionRelay has
	// retired the relay in favor of GNS's own direct P2P connection.
	// Surfaced in the admin panel's Protocol column.
	protocol string

	// hostDC is the other half of a DataChannel<->DataChannel bridge: the
	// channel a transportWebRTC server opened for THIS session (see
	// handleHostSignal). Nil for transportRelay servers, and until the host
	// dials in. hostClose tears that side down.
	hostDC    *webrtc.DataChannel
	hostClose func()

	// Bridged message counts, for the admin panel and teardown logging.
	clientToHost atomic.Uint64
	hostToClient atomic.Uint64

	// signalRTT is the round trip over the signaling websocket.
	signalRTT rttStats
}

func (s *registeredServer) tag() string {
	if s == nil {
		return "[S-?]"
	}
	return "[" + s.trackingID + "]"
}

func (s *clientSession) tag() string {
	return "[" + s.serverTrackingID + "/" + s.trackingID + "]"
}

// peerOf returns the far side of a DataChannel bridge for one direction.
func (s *clientSession) peerOf(from *webrtc.DataChannel) *webrtc.DataChannel {
	s.mu.Lock()
	defer s.mu.Unlock()
	if from == s.hostDC {
		return s.dataChannel
	}
	return s.hostDC
}

// bridgeSend forwards one DataChannel message to the paired channel.
// Dropping while the far side isn't open yet is deliberate and safe: it
// mirrors the UDP relay dropping traffic before the server's punch lands,
// and GNS re-sends its handshake until it gets through.
func bridgeSend(tag string, to *webrtc.DataChannel, data []byte) {
	if to == nil {
		log.Printf("%s datachannel bridge: dropping %d bytes, no peer channel yet", tag, len(data))
		return
	}
	if to.ReadyState() != webrtc.DataChannelStateOpen {
		log.Printf("%s datachannel bridge: dropping %d bytes, peer channel is %s",
			tag, len(data), to.ReadyState())
		return
	}
	if err := to.Send(data); err != nil {
		log.Printf("%s datachannel bridge send failed: %v", tag, err)
	}
}

type PortPool struct {
	mu        sync.RWMutex
	minPort   int
	maxPort   int
	usedPorts map[int]struct{}
	// next is where the search for a free port starts. Handing ports out
	// round-robin keeps a just-freed one idle for as long as possible: a
	// server can still hold a connection to the old session behind it,
	// which would swallow the next client's handshake.
	next int
}

const maxMetadataBytes = 4096

// Bounds on what a signaling peer may send: the largest legitimate message
// is an SDP offer of a few kilobytes, and a GNS rendezvous blob is under two.
const (
	maxSignalMessageBytes  = 64 << 10
	maxRendezvousDataBytes = 16 << 10
	maxServerIDLength      = 64
)

var (
	sessionLimiter      = newIPCounter()
	registrationLimiter = newIPCounter()
	serverIDOwners      = newIDOwnerTable(24 * time.Hour)
)

type serverMetadata struct {
	// raw is the JSON payload exactly as the server sent it. The gateway
	// does not interpret the contents beyond enforcing the size cap.
	raw []byte
	// receivedAt is when the payload arrived, for HTTP cache headers /
	// admin display.
	receivedAt time.Time
	// displayName is the server_name it carries, washed (names.go).
	displayName string
}

type registeredServer struct {
	conn    *websocket.Conn
	writeMu sync.Mutex

	// What this server can speak, most-preferred first; fixed at
	// registration and never empty. Use supports() rather than indexing:
	// which entry a given client ends up on is the client's choice.
	transports []string

	trackingID string
	// publicKey is the Ed25519 key this registration proved it holds; the
	// serverId is bound to it (see serverIDOwners).
	publicKey ed25519.PublicKey
	// originIP is what the per-address registration cap was charged to.
	originIP string

	mu           sync.Mutex
	active       bool
	expiresAt    time.Time
	pendingNonce []byte
	// challengeAddr is where the registration punch came from -- the
	// server's separate challenge socket, not its game socket.
	challengeAddr *net.UDPAddr
	// gameAddr is the most recent address a per-client relay punch came
	// from, i.e. the real GNS listen socket's mapping. Only learned once
	// a client connects, and under symmetric NAT the port differs per
	// client, so this is "last observed", not a stable identity.
	gameAddr *net.UDPAddr
	metadata *serverMetadata
	// signalRTT is shared by every registration on one websocket.
	signalRTT *rttStats
}

type serverSettings struct {
	registrationTTL   time.Duration
	challengeTimeout  time.Duration
	relayPunchTimeout time.Duration
	// punchPortToAdvertise is what "register-pending" tells servers to
	// punch at -- the challenge socket's bound port unless
	// -advertise-punch-port overrides it (docker port mappings etc.).
	punchPortToAdvertise int

	websocketAddr   net.Addr
	challengeAddr   net.Addr
	datachannelAddr net.Addr

	// Access policy; see access.go.
	trustedProxies  []*net.IPNet
	allowedOrigins  []originRule
	allowAllOrigins bool
	// offerTimeout bounds how long a freshly upgraded signaling socket may
	// stay silent before its first message (the offer, or the register).
	offerTimeout          time.Duration
	maxSessionsPerIP      int
	maxSessions           int
	maxRegistrationsPerIP int
	maxRegistrations      int
}

type serverRegistry struct {
	sync.RWMutex
	registry map[string]*registeredServer
}

type clientSessionRegistry struct {
	sync.RWMutex
	sessions map[string]*clientSession
}

type serverWorkingSet struct {
	servers       serverRegistry
	clients       clientSessionRegistry
	relayPortPool PortPool
}

var challengeSock *net.UDPConn

// journal is nil unless -journal-db is set; every Journal method is
// nil-safe, so the call sites don't branch on it.
var journal *Journal

var settings serverSettings = serverSettings{}

var workingSet serverWorkingSet = serverWorkingSet{
	servers: serverRegistry{
		registry: make(map[string]*registeredServer),
	},
	clients: clientSessionRegistry{
		sessions: make(map[string]*clientSession),
	},
	relayPortPool: PortPool{
		minPort:   0,
		maxPort:   0,
		usedPorts: make(map[int]struct{}),
	},
}

func mustAtoi(s string) int {
	n, err := strconv.Atoi(s)
	if err != nil {
		log.Fatalf("expected a numeric port, got %q: %v", s, err)
	}
	return n
}

func newTrackingID(prefix string) string {
	b := make([]byte, 3)
	if _, err := rand.Read(b); err != nil {
		return prefix + "-" + fmt.Sprintf("%06x", time.Now().UnixNano()&0xffffff)
	}
	return prefix + "-" + strings.ToUpper(hex.EncodeToString(b))
}

func newSessionID() string {
	b := make([]byte, 16)
	if _, err := rand.Read(b); err != nil {
		// OS CSPRNG failure is not expected in practice; fall back to
		// something still unique enough for a dev-scale single-process
		// gateway rather than refusing the connection outright.
		return fmt.Sprintf("%x", time.Now().UnixNano())
	}
	return hex.EncodeToString(b)
}

func newPortFromPool(portPool *PortPool) *int {
	portPool.mu.Lock()
	defer portPool.mu.Unlock()
	if portPool.minPort == 0 {
		p := 0
		return &p
	}
	span := portPool.maxPort - portPool.minPort + 1
	start := portPool.next - portPool.minPort
	if start < 0 || start >= span {
		start = 0
	}
	for i := 0; i < span; i++ {
		p := portPool.minPort + (start+i)%span
		if _, exists := portPool.usedPorts[p]; !exists {
			portPool.usedPorts[p] = struct{}{}
			portPool.next = p + 1
			return &p
		}
	}
	return nil
}

func freePortFromPool(port int, portPool *PortPool) {
	portPool.mu.Lock()
	defer portPool.mu.Unlock()
	delete(portPool.usedPorts, port)
}

func main() {
	listenAddr := flag.String("listen", ":8088", "HTTP/WebSocket signaling listen address")
	iceUDPPortMin := flag.Int("ice-udp-port-min", 0, "low end of the local UDP port range for ICE candidates (0 = fully ephemeral). Set both -min/-max to a small range for hosting behind a firewall that only opens a fixed set of ports -- avoids the single-port-mux throughput/isolation cost of forcing every connection onto one exact port.")
	iceUDPPortMax := flag.Int("ice-udp-port-max", 0, "high end of the local UDP port range for ICE candidates (0 = fully ephemeral)")
	relayPortMin := flag.Int("relay-port-min", 0, "low end of the local UDP port range for DataChannel<->UDP relay sockets (0 = fully ephemeral)")
	relayPortMax := flag.Int("relay-port-max", 0, "high end of the local UDP port range for DataChannel<->UDP relay sockets (0 = fully ephemeral)")
	registrationTTLFlag := flag.Duration("registration-ttl", 30*time.Second, "how long a fleet registration stays active without a heartbeat")
	challengeTimeoutFlag := flag.Duration("challenge-timeout", 5*time.Second, "how long a fleet registration waits for its return-routability punch before being dropped")
	relayPunchTimeoutFlag := flag.Duration("relay-punch-timeout", 5*time.Second, "how long a new per-client relay socket waits for the registered server's NAT punch before giving up on that client")
	challengeUDPPort := flag.Int("challenge-udp-port", 0, "UDP port to bind the registration challenge socket on (0 = same port number as -listen)")
	publicIPFlag := flag.String("public-ip", "", "public IP to advertise in ICE candidates (SetNAT1To1IPs): an IPv4 address, auto (asked of -stun-servers, refreshed) or dns:<host> (resolved, refreshed). REQUIRED when the gateway runs behind NAT or in a container: ICE-lite gathers host candidates only, so without this it advertises its own private/docker addresses and no outside browser can reach it. Pair with -ice-udp-port-min/-max and publish that range.")
	stunServers := flag.String("stun-servers", "stun.cloudflare.com:3478,stun.l.google.com:19302", "comma-separated STUN servers -public-ip auto asks; they must agree")
	publicIPRefresh := flag.Duration("public-ip-refresh", time.Minute, "how often -public-ip auto or dns:<host> is looked up again")
	advertisePunchPort := flag.Int("advertise-punch-port", 0, "punch port to tell registering servers (register-pending's punchPort) when the externally reachable UDP port differs from the bound one, e.g. behind a docker port mapping (0 = advertise the bound port)")

	journalDB := flag.String("journal-db", "", "SQLite file to journal server registrations and client sessions to, searchable from the admin interface's Search tab (empty = no journaling)")
	journalRetention := flag.Duration("journal-retention", 30*24*time.Hour, "how long journal rows are kept (0 = forever)")

	adminAddr := flag.String("admin-port", ":2222", "SSH port for admin interface")
	adminPrivateKey := flag.String("admin-private-key", "id_ed25519", "Private key to use as host key for admin server")
	adminAuthorizedKeys := flag.String("admin-authorized-keys", "", "authorized_keys file of who may log in to the admin interface (empty = anyone who can reach -admin-port, who then can't change anything)")
	announcementFile := flag.String("announcement-file", "", "file the server list announcement is kept in (empty = announcement.txt next to -admin-private-key)")
	masterGateway := flag.String("master-gateway", "", "address of the master gateway to peer with as a regional gateway (ws[s]://host[:port], or a bare host for wss); identifies with -admin-private-key")
	masterGatewayKey := flag.String("master-gateway-key", "", "the master gateway's public key (authorized_keys line or base64 Ed25519); without it any key answering at -master-gateway is accepted")
	peerGatewayKeys := flag.String("peer-gateway-keys", "", "authorized_keys-format file of regional gateway keys allowed to peer with this gateway at /gateway-signal (empty = peering refused)")
	stunProbeRate := flag.Int("stun-probe-rate", 30, "STUN Binding replies per public address (IPv6: per /64) per second on the challenge UDP port, for clients timing this gateway before connecting (0 = no STUN replies)")
	gatewayName := flag.String("gateway-name", "", "name this gateway gives itself when peering (empty = hostname)")

	allowedOrigins := flag.String("allowed-origins", "", "comma-separated browser origins (scheme://host[:port]; no port = any port on that host) allowed to open signaling sockets. Empty = only pages served from the host this gateway is reached as; * = any origin")
	trustedProxy := flag.String("trusted-proxy", "", "comma-separated addresses/CIDRs of the TLS-terminating proxy in front of this gateway. Only connections from these have X-Forwarded-For/X-Forwarded-Host believed; without it, per-address limits and logs see the proxy as the client")
	offerTimeout := flag.Duration("offer-timeout", 15*time.Second, "how long a new signaling socket may stay silent before its first message (offer, or register) before it is dropped")
	maxSessionsPerIP := flag.Int("max-sessions-per-ip", 8, "concurrent /signal sessions one client address may hold (0 = unlimited)")
	maxSessions := flag.Int("max-sessions", 1024, "concurrent /signal sessions in total (0 = unlimited)")
	maxRegistrationsPerIP := flag.Int("max-registrations-per-ip", 16, "concurrent server registrations one address may hold (0 = unlimited)")
	maxRegistrations := flag.Int("max-registrations", 4096, "concurrent server registrations in total (0 = unlimited)")
	serverIDMemory := flag.Duration("server-id-memory", 24*time.Hour, "how long a serverId stays bound to the key that last registered it after that registration ends (0 = for the life of the process)")
	flag.Parse()

	settings.registrationTTL = *registrationTTLFlag
	settings.challengeTimeout = *challengeTimeoutFlag
	settings.relayPunchTimeout = *relayPunchTimeoutFlag
	settings.offerTimeout = *offerTimeout
	settings.maxSessionsPerIP = *maxSessionsPerIP
	settings.maxSessions = *maxSessions
	settings.maxRegistrationsPerIP = *maxRegistrationsPerIP
	settings.maxRegistrations = *maxRegistrations
	serverIDOwners = newIDOwnerTable(*serverIDMemory)
	var err error
	if settings.trustedProxies, err = parseAddrList(*trustedProxy); err != nil {
		log.Fatalf("-trusted-proxy: %v", err)
	}
	if settings.allowedOrigins, settings.allowAllOrigins, err = parseAllowedOrigins(*allowedOrigins); err != nil {
		log.Fatalf("-allowed-origins: %v", err)
	}
	if len(settings.allowedOrigins) == 0 && !settings.allowAllOrigins {
		log.Printf("no -allowed-origins: browser pages are accepted only from the host this gateway is reached as")
	}

	if (*iceUDPPortMin == 0) != (*iceUDPPortMax == 0) {
		log.Fatalf("-ice-udp-port-min and -ice-udp-port-max must be set together")
	}
	if *iceUDPPortMin != 0 && *iceUDPPortMin > *iceUDPPortMax {
		log.Fatalf("-ice-udp-port-min (%d) must be <= -ice-udp-port-max (%d)", *iceUDPPortMin, *iceUDPPortMax)
	}
	if (*relayPortMin == 0) != (*relayPortMax == 0) {
		log.Fatalf("-relay-port-min and -relay-port-max must be set together")
	}
	if *relayPortMin != 0 && *relayPortMin > *relayPortMax {
		log.Fatalf("-relay-port-min (%d) must be <= -relay-port-max (%d)", *relayPortMin, *relayPortMax)
	}

	bindPunchPort := *challengeUDPPort
	if bindPunchPort == 0 {
		_, listenPortStr, err := net.SplitHostPort(*listenAddr)
		if err != nil {
			log.Fatalf("bad -listen %q: %v", *listenAddr, err)
		}
		bindPunchPort = mustAtoi(listenPortStr)
	}
	probeSock, err := net.ListenUDP("udp", &net.UDPAddr{Port: bindPunchPort})
	if err != nil {
		log.Fatalf("failed to open challenge probe socket: %v", err)
	}
	settings.challengeAddr = probeSock.LocalAddr()
	challengeSock = probeSock
	var stunList []string
	for _, s := range strings.Split(*stunServers, ",") {
		if s = strings.TrimSpace(s); s != "" {
			stunList = append(stunList, s)
		}
	}
	ipSource, err := publicIPSourceFor(*publicIPFlag, stunList)
	if err != nil {
		log.Fatal(err)
	}
	switch {
	case ipSource != nil:
		refreshPublicIP(ipSource, publicIPChanged)
		if publicIP() == "" {
			log.Printf("WARNING: no public IP yet for -public-ip %s; retrying every %s", *publicIPFlag, *publicIPRefresh)
		}
		go keepPublicIPFresh(ipSource, *publicIPRefresh)
	case *publicIPFlag != "":
		setPublicIP(*publicIPFlag)
		log.Printf("advertising %s in ICE candidates", *publicIPFlag)
	default:
		log.Printf("WARNING: -public-ip not set; ICE candidates will advertise this host's own addresses only. " +
			"Browsers outside this machine's network will fail to connect.")
	}
	settings.punchPortToAdvertise = *advertisePunchPort
	if settings.punchPortToAdvertise == 0 {
		settings.punchPortToAdvertise = probeSock.LocalAddr().(*net.UDPAddr).Port
	}
	log.Printf("registration challenge socket on udp :%d (advertising punch port %d)",
		probeSock.LocalAddr().(*net.UDPAddr).Port, settings.punchPortToAdvertise)

	if *journalDB != "" {
		j, err := openJournal(*journalDB, *journalRetention)
		if err != nil {
			// Non-fatal: the journal is an observability aid, and losing
			// it must not take a working relay down with it.
			log.Printf("WARNING: failed to open journal %q, continuing without it: %v", *journalDB, err)
		} else {
			journal = j
			defer journal.Close()
			log.Printf("journaling connections to %s (retention %s)", *journalDB, *journalRetention)
		}
	}

	workingSet.relayPortPool.minPort = *relayPortMin
	workingSet.relayPortPool.maxPort = *relayPortMax

	if *masterGateway != "" || *peerGatewayKeys != "" {
		startPeering(*adminPrivateKey, *masterGateway, *masterGatewayKey, *peerGatewayKeys, *gatewayName)
	}
	if peering.allowed != nil {
		go pushServerLists()
	}

	stunProbe.perAddr = *stunProbeRate

	if *announcementFile == "" {
		*announcementFile = filepath.Join(filepath.Dir(*adminPrivateKey), "announcement.txt")
	}
	if err := announcement.load(*announcementFile); err != nil {
		log.Fatalf("-announcement-file: %v", err)
	}
	if *adminAuthorizedKeys == "" {
		log.Printf("WARNING: no -admin-authorized-keys, the admin interface on %s lets anyone in to look", *adminAddr)
	} else if _, err := os.ReadFile(*adminAuthorizedKeys); err != nil {
		log.Fatalf("-admin-authorized-keys: %v", err)
	}

	go sweepExpiredRegistrations()
	go challengeListener()
	go sweepChains()
	adminHost, adminPort, err := net.SplitHostPort(*adminAddr)
	go startAdminInterface(
		adminInterfaceOpts{
			host:       adminHost,
			port:       adminPort,
			privateKey: *adminPrivateKey,

			authorizedKeys: *adminAuthorizedKeys,
		},
		adminInterfaceModel{
			workingSet: &workingSet,
			settings:   &settings,
			journal:    journal,
		},
	)

	http.HandleFunc("/signal", refusalReadable(func(w http.ResponseWriter, r *http.Request) {
		handleSignal(w, r, *iceUDPPortMin, *iceUDPPortMax)
	}))
	http.HandleFunc("/server-signal", handleServerSignal)
	http.HandleFunc("/gateway-signal", handleGatewaySignal)

	// Server browsing functions
	http.HandleFunc("/server-list", publicRead(handleServerList))
	http.HandleFunc("/metadata", publicRead(handleMetadataQuery))
	http.HandleFunc("/gateways", publicRead(handleGateways))
	http.HandleFunc("/", handleNotFound)

	log.Printf("webrtc-gateway listening on %s", *listenAddr)
	httpServer := &http.Server{
		Addr: *listenAddr,
		// Signaling sockets are hijacked past these; they bound the plain
		// HTTP side (headers, /metadata, /server-list) against slow peers.
		ReadHeaderTimeout: 10 * time.Second,
		ReadTimeout:       30 * time.Second,
		IdleTimeout:       2 * time.Minute,
	}
	if err := httpServer.ListenAndServe(); err != nil {
		log.Fatal(err)
	}
}

// ServerListing is what anyone may know of a server: what it published as
// its metadata, and the key a client pins when it joins.
type ServerListing struct {
	Name string `json:"name"`
	// Private servers want a password to join.
	Private bool `json:"private"`
	// Key is the server's Ed25519 public key, base64, for auth=ed25519:<key>.
	Key      string          `json:"key"`
	Metadata json.RawMessage `json:"metadata,omitempty"`
	// DisplayName is the metadata's server_name as the gateway would show
	// it; absent when there is none or it was refused.
	DisplayName string `json:"display_name,omitempty"`
}

type ServerList struct {
	Servers      []ServerListing `json:"servers"`
	Announcement string          `json:"announcement"`
}

func makeListing(id string, key ed25519.PublicKey, meta *serverMetadata) ServerListing {
	listing := ServerListing{
		Name: id,
		Key:  base64.StdEncoding.EncodeToString(key),
	}
	if meta != nil && json.Valid(meta.raw) {
		listing.Metadata = meta.raw
		listing.DisplayName = meta.displayName
		var flags struct {
			Password bool `json:"password"`
		}
		if json.Unmarshal(meta.raw, &flags) == nil {
			listing.Private = flags.Password
		}
	}
	return listing
}

// buildServerList is this gateway's servers, and on a master those
// registered at its regional gateways too.
func buildServerList() ServerList {
	servers := ServerList{
		Servers:      make([]ServerListing, 0),
		Announcement: announcement.get(),
	}
	for id, srv := range activeLocalServers() {
		srv.mu.Lock()
		meta := srv.metadata
		srv.mu.Unlock()
		servers.Servers = append(servers.Servers, makeListing(id, srv.publicKey, meta))
	}
	servers.Servers = append(servers.Servers, federation.remoteListings()...)
	sort.Slice(servers.Servers, func(i, j int) bool { return servers.Servers[i].Name < servers.Servers[j].Name })
	return servers
}

func handleServerList(w http.ResponseWriter, r *http.Request) {
	if r.Method != http.MethodGet {
		writeError(w, http.StatusMethodNotAllowed, "method not allowed")
		return
	}
	// A regional gateway serves the master's, its own only while cut off.
	serialized := federation.masterList()
	if serialized == nil {
		var err error
		if serialized, err = json.Marshal(buildServerList()); err != nil {
			writeError(w, http.StatusInternalServerError, "failed to serialize the server list")
			return
		}
	}
	w.Header().Set("Content-Type", "application/json")
	w.Header().Set("Content-Length", strconv.Itoa(len(serialized)))
	w.WriteHeader(http.StatusOK)
	if _, err := w.Write(serialized); err != nil {
		log.Printf("failed to write server list response: %v", err)
	}
}

// handleMetadataQuery returns the most recent metadata payload a registered
// server has published over its /server-signal websocket. Only the server
// may publish metadata; clients read it via this endpoint. The payload is
// capped at maxMetadataBytes on ingest.
func handleMetadataQuery(w http.ResponseWriter, r *http.Request) {
	if r.Method != http.MethodGet {
		writeError(w, http.StatusMethodNotAllowed, "method not allowed")
		return
	}
	serverID := r.URL.Query().Get("server")
	if serverID == "" {
		writeError(w, http.StatusBadRequest, "missing ?server=<id>")
		return
	}
	workingSet.servers.RLock()
	srv, ok := workingSet.servers.registry[serverID]
	workingSet.servers.RUnlock()
	var meta *serverMetadata
	if ok {
		srv.mu.Lock()
		meta = srv.metadata
		active := srv.active
		srv.mu.Unlock()
		if !active {
			writeError(w, http.StatusServiceUnavailable, "the server is not ready yet")
			return
		}
	} else if remote, found := federation.remoteMetadata(serverID); found {
		meta = remote
	} else if raw, found := listedMetadata(serverID); found {
		if len(raw) > 0 {
			meta = &serverMetadata{raw: raw}
		}
	} else {
		writeError(w, http.StatusNotFound, "the server does not exist or has gone offline")
		return
	}
	if meta == nil || len(meta.raw) == 0 {
		w.WriteHeader(http.StatusNoContent)
		return
	}

	w.Header().Set("Content-Type", "application/json")
	w.Header().Set("Content-Length", strconv.Itoa(len(meta.raw)))
	w.Header().Set("X-Metadata-Received-At", meta.receivedAt.UTC().Format(time.RFC3339))
	w.WriteHeader(http.StatusOK)
	if _, err := w.Write(meta.raw); err != nil {
		log.Printf("failed to write metadata response for %q: %v", serverID, err)
	}
}

func sweepExpiredRegistrations() {
	ticker := time.NewTicker(5 * time.Second)
	defer ticker.Stop()
	for range ticker.C {
		now := time.Now()
		type stale struct {
			id  string
			srv *registeredServer
		}
		var expired []stale
		workingSet.servers.RLock()
		for id, srv := range workingSet.servers.registry {
			srv.mu.Lock()
			dead := srv.active && now.After(srv.expiresAt)
			srv.mu.Unlock()
			if dead {
				expired = append(expired, stale{id, srv})
			}
		}
		workingSet.servers.RUnlock()
		for _, e := range expired {
			if !removeRegistration(e.id, e.srv) {
				continue
			}
			log.Printf("%s registry entry %q expired (no heartbeat within TTL)", e.srv.tag(), e.id)
			journalServerEvent(e.srv, e.id, "register-expired", "timeout", "no heartbeat within TTL")
			e.srv.conn.Close()
		}
	}
}

func handleSignal(w http.ResponseWriter, r *http.Request, iceUDPPortMin, iceUDPPortMax int) {
	// A transportWebRTC server dials the same endpoint to supply the far
	// half of one session's DataChannel bridge (see handleHostSignal).
	if r.URL.Query().Get("role") == "host" {
		handleHostSignal(w, r, r.URL.Query().Get("session"), r.URL.Query().Get("token"), iceUDPPortMin, iceUDPPortMax)
		return
	}

	serverID := r.URL.Query().Get("server")
	if serverID == "" {
		log.Printf("rejecting /signal: missing ?server=<id>")
		writeError(w, http.StatusBadRequest, "missing ?server=<id>")
		return
	}
	workingSet.servers.RLock()
	srv, ok := workingSet.servers.registry[serverID]
	workingSet.servers.RUnlock()
	if !ok {
		if _, listed := homeGateway(serverID); listed {
			hints := parseRTTHints(r.URL.Query().Get("rtt"))
			route := decideRoute(serverID, hints)
			if len(hints) > 0 {
				where := "to " + route.handoff
				if route.chain != nil {
					where = "chained here"
				}
				log.Printf("routing a join for %q from %s with %d round trips: %s", serverID, signalOrigin(r), len(hints), where)
			}
			if route.chain != nil {
				handleChainedSignal(w, r, route.chain, iceUDPPortMin, iceUDPPortMax)
				return
			}
			home := route.handoff
			if home == "" {
				log.Printf("rejecting /signal: server %q is on a gateway with no address for players", serverID)
				writeError(w, http.StatusServiceUnavailable, "the server is on another gateway, which can't be joined through this one")
				return
			}
			log.Printf("sending /signal for %q to %s", serverID, home)
			writeElsewhere(w, home)
			return
		}
		log.Printf("rejecting /signal: unknown server %q", serverID)
		writeError(w, http.StatusNotFound, "the server does not exist or has gone offline")
		return
	}
	srv.mu.Lock()
	active := srv.active
	srv.mu.Unlock()
	transports := append([]string(nil), srv.transports...)
	if !active {
		log.Printf("%s rejecting /signal: server %q not active (challenge pending/failed)", srv.tag(), serverID)
		writeError(w, http.StatusServiceUnavailable, "the server is not ready yet")
		return
	}

	clientIP := clientAddr(r)
	if !sessionLimiter.tryAcquire(clientIP, settings.maxSessionsPerIP, settings.maxSessions) {
		log.Printf("%s rejecting /signal from %s: session cap reached", srv.tag(), signalOrigin(r))
		writeError(w, http.StatusTooManyRequests, "too many players are connecting through the gateway")
		return
	}
	defer sessionLimiter.release(clientIP)

	conn, err := upgrader.Upgrade(w, r, nil)
	if err != nil {
		log.Printf("websocket upgrade failed: %v", err)
		return
	}
	defer conn.Close()
	conn.SetReadLimit(maxSignalMessageBytes)

	sessionID := newSessionID()
	session := &clientSession{
		conn:             conn,
		serverID:         serverID,
		protocol:         "WebRTC",
		trackingID:       newTrackingID("C"),
		serverTrackingID: srv.trackingID,
		clientIP:         clientIP,
		hostToken:        newSessionID(),
	}
	defer startWSPing(conn, &session.signalRTT)()
	log.Printf("[%s/%s] client session opened for server %q from %s",
		session.serverTrackingID, session.trackingID, serverID, signalOrigin(r))
	journal.Record(journalEvent{
		scope: "client", event: "session-open", outcome: "ok",
		serverID: serverID, serverTrackingID: session.serverTrackingID,
		clientTrackingID: session.trackingID,
		origin:           signalOrigin(r), transport: strings.Join(transports, ","),
	})
	workingSet.clients.Lock()
	workingSet.clients.sessions[sessionID] = session
	workingSet.clients.Unlock()
	defer func() {
		workingSet.clients.Lock()
		delete(workingSet.clients.sessions, sessionID)
		workingSet.clients.Unlock()
		session.mu.Lock()
		protocol := session.protocol
		session.mu.Unlock()
		journalClientEvent(session, "session-close", "closed", "last protocol "+protocol)
	}()

	var msg signalMessage
	conn.SetReadDeadline(time.Now().Add(settings.offerTimeout))
	if err := conn.ReadJSON(&msg); err != nil {
		log.Printf("%s signal read failed: %v", session.tag(), err)
		return
	}
	conn.SetReadDeadline(time.Time{})
	if msg.Type != "offer" {
		log.Printf("%s expected offer, got %q", session.tag(), msg.Type)
		return
	}

	pc, err := newPeerConnection(iceUDPPortMin, iceUDPPortMax)
	if err != nil {
		log.Printf("%s failed to create peer connection: %v", session.tag(), err)
		journalClientEvent(session, "peer-connection", "error", err.Error())
		return
	}
	defer pc.Close()

	pc.OnConnectionStateChange(func(s webrtc.PeerConnectionState) {
		log.Printf("%s peer connection state: %s", session.tag(), s)
		// failed/closed are the states worth an outcome of their own: a
		// journal search for a connection that never worked should land
		// on the row that says so.
		outcome := "pending"
		switch s {
		case webrtc.PeerConnectionStateConnected:
			outcome = "ok"
		case webrtc.PeerConnectionStateFailed, webrtc.PeerConnectionStateDisconnected:
			outcome = "error"
		case webrtc.PeerConnectionStateClosed:
			outcome = "closed"
		}
		journalClientEvent(session, "peer-state", outcome, s.String())
		if s != webrtc.PeerConnectionStateConnected {
			return
		}
		pair, err := pc.SCTP().Transport().ICETransport().GetSelectedCandidatePair()
		if err != nil || pair == nil {
			log.Printf("%s failed to read selected ICE candidate pair: %v", session.tag(), err)
			journalClientEvent(session, "ice-pair", "error", fmt.Sprintf("%v", err))
			return
		}
		journalClientEvent(session, "ice-pair", "ok",
			fmt.Sprintf("local :%d <- remote %s:%d",
				pair.Local.Port, pair.Remote.Address, pair.Remote.Port))
		session.mu.Lock()
		session.peerLocalPort = int(pair.Local.Port)
		session.peerRemoteAddr = &net.UDPAddr{
			IP:   net.ParseIP(pair.Remote.Address),
			Port: int(pair.Remote.Port),
		}
		session.mu.Unlock()
	})

	relayDone := make(chan struct{})
	pc.OnDataChannel(func(dc *webrtc.DataChannel) {
		log.Printf("%s data channel %q open request (id=%v)", session.tag(), dc.Label(), dc.ID())
		// dc.ID() is a *uint16 and is nil until the channel is negotiated.
		dcID := "unassigned"
		if id := dc.ID(); id != nil {
			dcID = fmt.Sprintf("%d", *id)
		}
		journalClientEvent(session, "datachannel-request", "pending",
			fmt.Sprintf("label %q id %s", dc.Label(), dcID))

		session.mu.Lock()
		session.dataChannel = dc
		session.mu.Unlock()

		// dc.OnMessage must be registered synchronously here, not inside
		// the OnOpen callback (let alone a goroutine spawned from it):
		// the remote peer's own "open" can fire, and it can send,
		// before a handler registered asynchronously on this side gets
		// attached — Pion doesn't buffer messages for a callback that
		// isn't registered yet, so the first message(s) were silently
		// dropped.

		if hasTransport(transports, transportWebRTC) {
			// No UDP anywhere in this path: the server dials
			// /signal?role=host&session=<id> with its own DataChannel for
			// this session, and the two get spliced together.
			log.Printf("[%s/%s] awaiting host datachannel (webrtc-hosted server %q)", session.serverTrackingID, session.trackingID, serverID)
			journalClientEvent(session, "await-host-datachannel", "pending", "webrtc-hosted server")
			dc.OnMessage(func(msg webrtc.DataChannelMessage) {
				session.clientToHost.Add(1)
				bridgeSend(session.tag(), session.peerOf(dc), msg.Data)
			})
			var closeOnce sync.Once
			dc.OnClose(func() {
				log.Printf("%s data channel %q closed", session.tag(), dc.Label())
				journalClientEvent(session, "datachannel-close", "closed",
					fmt.Sprintf("bridged %d client->host, %d host->client",
						session.clientToHost.Load(), session.hostToClient.Load()))
				session.mu.Lock()
				hostClose := session.hostClose
				session.mu.Unlock()
				if hostClose != nil {
					hostClose()
				}
				closeOnce.Do(func() { close(relayDone) })
			})
			return
		}

		// Pooled port when -relay-port-min/-max bound the range, else 0 =
		// let the kernel pick. freePort is idempotent: several teardown
		// paths can run (punch timeout, then OnClose), and a second real
		// release could hand a still-live port to another session.
		pooledPort := newPortFromPool(&workingSet.relayPortPool)
		if pooledPort == nil {
			log.Printf("[%s/%s] relay port pool exhausted, refusing session", session.serverTrackingID, session.trackingID)
			journalClientEvent(session, "relay-socket", "error", "relay port pool exhausted")
			return
		}
		var releasePort sync.Once
		freePort := func() {
			releasePort.Do(func() {
				freePortFromPool(*pooledPort, &workingSet.relayPortPool)
			})
		}

		sock, err := net.ListenUDP("udp", &net.UDPAddr{Port: *pooledPort})
		if err != nil {
			log.Printf("%s failed to open relay socket: %v", session.tag(), err)
			journalClientEvent(session, "relay-socket", "error", err.Error())
			freePort()
			return
		}
		relayPort := sock.LocalAddr().(*net.UDPAddr).Port
		session.mu.Lock()
		session.relayPort = relayPort
		session.mu.Unlock()

		relayNonce := make([]byte, 16)
		if _, err := rand.Read(relayNonce); err != nil {
			log.Printf("%s failed to generate relay punch nonce: %v", session.tag(), err)
			freePort()
			sock.Close()
			return
		}

		var resolvedDest atomic.Pointer[net.UDPAddr]
		dc.OnMessage(func(msg webrtc.DataChannelMessage) {
			d := resolvedDest.Load()
			if d == nil {
				return
			}
			if _, err := sock.WriteToUDP(msg.Data, d); err != nil {
				log.Printf("%s udp write failed: %v", session.tag(), err)
			}
		})
		dc.OnClose(func() {
			log.Printf("%s data channel %q closed", session.tag(), dc.Label())
			journalClientEvent(session, "datachannel-close", "closed",
				fmt.Sprintf("relay port %d", relayPort))
			sock.Close()
			srv.writeMu.Lock()
			srv.conn.WriteJSON(signalMessage{
				Type:       "client-relay-closed",
				SessionID:  sessionID,
				TrackingID: session.trackingID,
			})
			srv.writeMu.Unlock()
			freePort()
		})

		srv.writeMu.Lock()
		sendErr := srv.conn.WriteJSON(signalMessage{
			Type:       "client-relay",
			SessionID:  sessionID,
			TrackingID: session.trackingID,
			RelayPort:  relayPort,
			RelayNonce: hex.EncodeToString(relayNonce),
		})
		srv.writeMu.Unlock()
		if sendErr != nil {
			log.Printf("%s failed to send client-relay to server: %v", session.tag(), sendErr)
			journalClientEvent(session, "client-relay", "error", sendErr.Error())
			freePort()
			sock.Close()
			return
		}

		dc.OnOpen(func() {
			journalClientEvent(session, "datachannel-open", "ok",
				fmt.Sprintf("relay port %d, awaiting server punch", relayPort))
			go func() {
				deadline := time.Now().Add(settings.relayPunchTimeout)
				buf := make([]byte, 64)
				for {
					sock.SetReadDeadline(deadline)
					n, addr, err := sock.ReadFromUDP(buf)
					if err != nil {
						log.Printf(
							"[%s/%s] no authentic punch received from server within %s, closing: %v",
							session.serverTrackingID, session.trackingID, settings.relayPunchTimeout, err)
						journalClientEvent(session, "relay-punch", "timeout",
							"no authentic punch within "+settings.relayPunchTimeout.String())
						sock.Close()
						freePort()
						close(relayDone)
						return
					}
					// Only trust a punch carrying this session's exact
					// nonce -- otherwise whichever UDP packet reaches this
					// ephemeral port first (from anyone who guesses it)
					// would get adopted as "the server."
					if !bytes.Equal(buf[:n], relayNonce) {
						continue
					}
					sock.SetReadDeadline(time.Time{})
					log.Printf("[%s/%s] authentic punch received from %s, relaying to it", session.serverTrackingID, session.trackingID, addr)
					journalClientEvent(session, "relay-punch", "ok",
						fmt.Sprintf("punch from %s -> relay port %d", addr, relayPort))
					resolvedDest.Store(addr)
					session.mu.Lock()
					session.serverAddr = addr
					session.mu.Unlock()
					srv.mu.Lock()
					srv.gameAddr = addr
					srv.mu.Unlock()
					go runRelayUnconnected(session.tag(), dc, sock, addr, relayNonce, relayDone)
					return
				}
			}()
		})
	})

	if err := pc.SetRemoteDescription(webrtc.SessionDescription{
		Type: webrtc.SDPTypeOffer,
		SDP:  msg.SDP,
	}); err != nil {
		log.Printf("%s SetRemoteDescription failed: %v", session.tag(), err)
		return
	}

	answer, err := pc.CreateAnswer(nil)
	if err != nil {
		log.Printf("%s CreateAnswer failed: %v", session.tag(), err)
		return
	}

	gatherComplete := webrtc.GatheringCompletePromise(pc)
	if err := pc.SetLocalDescription(answer); err != nil {
		log.Printf("%s SetLocalDescription failed: %v", session.tag(), err)
		return
	}
	<-gatherComplete

	srv.mu.Lock()
	meta := srv.metadata
	srv.mu.Unlock()
	var serverRTT float64
	if srv.signalRTT != nil {
		serverRTT = float64(srv.signalRTT.stats().Avg) / float64(time.Millisecond)
	}
	metadataPayload := ""
	if meta != nil && len(meta.raw) > 0 {
		metadataPayload = string(meta.raw)
	}

	session.writeMu.Lock()
	err = conn.WriteJSON(signalMessage{
		Type:             "answer",
		SDP:              pc.LocalDescription().SDP,
		SessionID:        sessionID,
		TrackingID:       session.trackingID,
		ServerTrackingID: session.serverTrackingID,
		// What this client may choose between.
		ServerTransports: transports,
		MetadataPayload:  metadataPayload,
		ServerRTTMs:      serverRTT,
	})
	session.writeMu.Unlock()
	if err != nil {
		log.Printf("%s failed to send answer: %v", session.tag(), err)
		return
	}

	// SDP/ICE exchange is done (non-trickle ICE, no candidate messages),
	// but the WebSocket stays open and keeps being read:
	// GNS's own rendezvous signaling (ConnectRequest/ConnectOK, etc.)
	// still needs to flow over it, tagged with this session's ID, for as
	// long as the DataChannel relay is alive. Force this loop to end once
	// the relay does -- unless it ended because closeSessionRelay retired
	// it in favor of GNS's own direct P2P connection (session.protocol ==
	// "UDP"), in which case the session and its signaling socket stay up:
	// nothing more needs relaying, but the admin panel still wants to
	// show this session (now tagged "UDP") until it actually disconnects.
	go func() {
		<-relayDone
		session.mu.Lock()
		retiredForDirectP2P := session.protocol == "UDP"
		session.mu.Unlock()
		if !retiredForDirectP2P {
			conn.Close()
		}
	}()
	for {
		var m signalMessage
		if err := conn.ReadJSON(&m); err != nil {
			return
		}
		switch m.Type {
		case "gns-rendezvous":
			if len(m.Data) > maxRendezvousDataBytes {
				log.Printf("%s dropping oversized gns-rendezvous (%d bytes)", session.tag(), len(m.Data))
				continue
			}
			relayRendezvousToServer(serverID, sessionID, session.hostToken, m.Data)
		case "gns-connected":
			log.Printf("[%s/%s] GNS reports direct connection, retiring relay", session.serverTrackingID, session.trackingID)
			journalClientEvent(session, "relay-retired", "ok", "GNS reports a direct connection")
			closeSessionRelay(session)
		default:
			log.Printf("%s unexpected signal message type %q", session.tag(), m.Type)
		}
	}
}

// handleHostSignal serves the server half of a DataChannel<->DataChannel
// bridge. A transportWebRTC server has no UDP socket to relay to, so once
// GNS's rendezvous tells it a client wants in, it dials this endpoint --
// /signal?role=host&session=<id> -- and offers a DataChannel of its own
// for that one session. The gateway answers it exactly like a client's,
// then splices the two channels together and copies messages across.
//
// The host token is the capability here: 16 bytes of CSPRNG output the
// gateway tells only the server, on every gns-rendezvous it relays for the
// session. The client knows its session ID but never the token, so it
// cannot take its own session's host slot; and a session accepts exactly
// one host.
func handleHostSignal(w http.ResponseWriter, r *http.Request, sessionID, token string, iceUDPPortMin, iceUDPPortMax int) {
	if sessionID == "" {
		log.Printf("rejecting host /signal: missing ?session=<id>")
		writeError(w, http.StatusBadRequest, "missing ?session=<id>")
		return
	}
	workingSet.clients.RLock()
	session, ok := workingSet.clients.sessions[sessionID]
	workingSet.clients.RUnlock()
	if !ok {
		log.Printf("rejecting host /signal: unknown session %s", sessionID)
		writeError(w, http.StatusNotFound, "unknown session")
		return
	}
	if !hostTokenMatches(session, token) {
		log.Printf("%s rejecting host /signal: bad host token", session.tag())
		journalHostEvent(session, "host-attach", "rejected", "bad host token")
		writeError(w, http.StatusForbidden, "bad host token")
		return
	}

	workingSet.servers.RLock()
	srv, srvOK := workingSet.servers.registry[session.serverID]
	workingSet.servers.RUnlock()
	if !srvOK || !srv.supports(transportWebRTC) {
		log.Printf("%s rejecting host /signal: server %q is not webrtc-hosted",
			session.tag(), session.serverID)
		writeError(w, http.StatusConflict, "server is not webrtc-hosted")
		return
	}

	session.mu.Lock()
	taken := session.hostDC != nil || session.hostClose != nil
	session.mu.Unlock()
	if taken {
		log.Printf("%s rejecting host /signal: session already has a host", session.tag())
		journalHostEvent(session, "host-attach", "rejected", "session already has a host")
		writeError(w, http.StatusConflict, "session already has a host")
		return
	}
	journalHostEvent(session, "host-attach", "pending", "from "+signalOrigin(r))

	conn, err := upgrader.Upgrade(w, r, nil)
	if err != nil {
		log.Printf("%s host websocket upgrade failed: %v", session.tag(), err)
		return
	}
	defer conn.Close()
	conn.SetReadLimit(maxSignalMessageBytes)

	var msg signalMessage
	conn.SetReadDeadline(time.Now().Add(settings.offerTimeout))
	if err := conn.ReadJSON(&msg); err != nil {
		log.Printf("%s host signal read failed: %v", session.tag(), err)
		return
	}
	conn.SetReadDeadline(time.Time{})
	if msg.Type != "offer" {
		log.Printf("%s host signal: expected offer, got %q", session.tag(), msg.Type)
		return
	}

	pc, err := newPeerConnection(iceUDPPortMin, iceUDPPortMax)
	if err != nil {
		log.Printf("%s failed to create host peer connection: %v", session.tag(), err)
		journalHostEvent(session, "peer-connection", "error", err.Error())
		return
	}
	defer pc.Close()

	hostDone := make(chan struct{})
	var hostCloseOnce sync.Once
	closeHost := func() {
		hostCloseOnce.Do(func() { close(hostDone) })
	}
	session.mu.Lock()
	session.hostClose = closeHost
	session.mu.Unlock()
	defer func() {
		session.mu.Lock()
		session.hostDC = nil
		session.hostClose = nil
		session.mu.Unlock()
	}()

	var hostDCOpen atomic.Bool
	// hostDCOpen goes false again on close, so it can't tell "never
	// arrived" from "arrived and finished" -- which is the difference
	// between a failed attach and an ordinary teardown.
	var hostDCEverOpened atomic.Bool
	pc.OnDataChannel(func(dc *webrtc.DataChannel) {
		log.Printf("%s host data channel %q open request", session.tag(), dc.Label())
		hostDCOpen.Store(true)
		hostDCEverOpened.Store(true)
		session.mu.Lock()
		session.hostDC = dc
		session.mu.Unlock()
		// Registered synchronously, for the same reason the client side
		// does it here rather than in OnOpen: Pion drops messages that
		// arrive before a handler exists.
		dc.OnMessage(func(m webrtc.DataChannelMessage) {
			session.hostToClient.Add(1)
			bridgeSend(session.tag(), session.peerOf(dc), m.Data)
		})
		dc.OnClose(func() {
			log.Printf("%s host data channel closed", session.tag())
			journalHostEvent(session, "datachannel-close", "closed", "")
			hostDCOpen.Store(false)
			closeHost()
		})
		dc.OnOpen(func() {
			log.Printf("[%s/%s] datachannel bridge established", session.serverTrackingID, session.trackingID)
			journalHostEvent(session, "bridge-established", "ok", "datachannel bridge established")
		})
	})

	if err := pc.SetRemoteDescription(webrtc.SessionDescription{
		Type: webrtc.SDPTypeOffer,
		SDP:  msg.SDP,
	}); err != nil {
		log.Printf("%s host SetRemoteDescription failed: %v", session.tag(), err)
		return
	}
	answer, err := pc.CreateAnswer(nil)
	if err != nil {
		log.Printf("%s host CreateAnswer failed: %v", session.tag(), err)
		return
	}
	gatherComplete := webrtc.GatheringCompletePromise(pc)
	if err := pc.SetLocalDescription(answer); err != nil {
		log.Printf("%s host SetLocalDescription failed: %v", session.tag(), err)
		return
	}
	<-gatherComplete

	if err := conn.WriteJSON(signalMessage{
		Type:      "answer",
		SDP:       pc.LocalDescription().SDP,
		SessionID: sessionID,
	}); err != nil {
		log.Printf("%s failed to send host answer: %v", session.tag(), err)
		return
	}

	// Nothing else flows over this socket -- the server's gns-rendezvous
	// goes over /server-signal, not here -- so the server is free to drop
	// it as soon as the SDP exchange is done, and does. The bridge's
	// lifetime is the DataChannel's, NOT this socket's; only treat the
	// socket closing as a teardown if no DataChannel ever arrived, which
	// is the "host gave up mid-handshake" case.
	go func() {
		for {
			var m signalMessage
			if err := conn.ReadJSON(&m); err != nil {
				if !hostDCOpen.Load() {
					if !hostDCEverOpened.Load() {
						log.Printf("%s host signaling closed before its datachannel opened", session.tag())
						journalHostEvent(session, "host-attach", "error", "signaling closed before the datachannel opened")
					}
					closeHost()
				}
				return
			}
			log.Printf("%s unexpected host signal message %q", session.tag(), m.Type)
		}
	}()
	<-hostDone
	log.Printf("%s host side torn down (bridged %d client->host, %d host->client messages)",
		session.tag(), session.clientToHost.Load(), session.hostToClient.Load())
	journalHostEvent(session, "host-close", "closed",
		fmt.Sprintf("bridged %d client->host, %d host->client",
			session.clientToHost.Load(), session.hostToClient.Load()))
}

func handleServerSignal(w http.ResponseWriter, r *http.Request) {
	conn, err := upgrader.Upgrade(w, r, nil)
	if err != nil {
		log.Printf("websocket upgrade failed: %v", err)
		return
	}
	defer conn.Close()
	conn.SetReadLimit(maxSignalMessageBytes)
	originIP := clientAddr(r)
	signalRTT := &rttStats{}
	defer startWSPing(conn, signalRTT)()

	var (
		myID    string
		myEntry *registeredServer
	)

	defer func() {
		if myEntry == nil {
			return
		}
		removeRegistration(myID, myEntry)
		log.Printf("%s server %q signaling connection closed", myEntry.tag(), myID)
		journalServerEvent(myEntry, myID, "signaling-closed", "closed", "")
	}()

	// The register has to come first, and promptly: an idle socket here
	// would otherwise cost nothing to hold open forever.
	conn.SetReadDeadline(time.Now().Add(settings.offerTimeout))
	for {
		var m signalMessage
		if err := conn.ReadJSON(&m); err != nil {
			return
		}
		switch m.Type {
		case "register":
			if myEntry != nil {
				myEntry.mu.Lock()
				alreadyActive := myEntry.active
				myEntry.mu.Unlock()
				if alreadyActive {
					log.Printf("%s server signal: duplicate register ignored", myEntry.tag())
					continue
				}
				// A retry while the challenge is still pending, or after it
				// timed out: start over with a fresh nonce.
				removeRegistration(myID, myEntry)
				myID, myEntry = "", nil
			}
			if !registrationLimiter.tryAcquire(originIP, settings.maxRegistrationsPerIP, settings.maxRegistrations) {
				log.Printf("rejecting registration for %q from %s: registration cap reached", m.ServerID, signalOrigin(r))
				journalServerEvent(nil, m.ServerID, "register", "rejected", "registration cap reached")
				conn.WriteJSON(signalMessage{Type: "error", Data: "registration cap reached"})
				return
			}
			id, entry, err := beginRegistration(conn, m, signalOrigin(r), originIP)
			if err != nil {
				registrationLimiter.release(originIP)
				log.Printf("rejecting registration for %q: %v", m.ServerID, err)
				// No entry exists yet, so this row has no tracking ID to
				// attribute -- searchable by serverID only.
				journalServerEvent(nil, m.ServerID, "register", "rejected", err.Error())
				conn.WriteJSON(signalMessage{Type: "error", Data: err.Error()})
				return
			}
			myID, myEntry = id, entry
			entry.mu.Lock()
			entry.signalRTT = signalRTT
			entry.mu.Unlock()
			conn.SetReadDeadline(time.Time{})
			// Every server signs the nonce to prove it holds the key behind
			// the ID. A UDP server's nonce only ever reaches it through the
			// punch it sends to punchPort (told explicitly, never guessed
			// from URLs), which is also its proof of routability; a
			// WebRTC-hosted server has no UDP presence to prove and gets the
			// nonce here.
			reply := signalMessage{
				Type:             "register-pending",
				ServerID:         id,
				ServerTrackingID: entry.trackingID,
			}
			if entry.supports(transportWebRTC) {
				reply.Nonce = hex.EncodeToString(entry.pendingNonce)
			} else {
				reply.PunchPort = settings.punchPortToAdvertise
			}
			myEntry.writeMu.Lock()
			err = conn.WriteJSON(reply)
			myEntry.writeMu.Unlock()
			if err != nil {
				log.Printf("%s failed to send register-pending to %q: %v", myEntry.tag(), myID, err)
				return
			}
		case "heartbeat":
			if myEntry == nil {
				log.Printf("server signal: heartbeat before a successful register")
				continue
			}
			myEntry.mu.Lock()
			if myEntry.active {
				myEntry.expiresAt = time.Now().Add(settings.registrationTTL)
			}
			myEntry.mu.Unlock()
			serverIDOwners.touch(myID, time.Now())
		case "challenge-response":
			if myEntry == nil {
				log.Printf("server signal: challenge-response before a successful register")
				continue
			}
			completeChallenge(myID, myEntry, m.Nonce, m.Signature)
		case "metadata":
			if myEntry == nil {
				log.Printf("server signal: metadata before a successful register")
				continue
			}
			// The payload rides in "data" as an opaque string, so the bytes
			// the server signed reach the client unchanged -- but it has to
			// be signed by the key this registration proved, or a server
			// could publish a description of itself under some other key.
			if len(m.Data) > 0 {
				acceptServerMetadata(myID, myEntry, []byte(m.Data))
			}
		case "gns-rendezvous":
			if len(m.Data) > maxRendezvousDataBytes {
				log.Printf("%s dropping oversized gns-rendezvous (%d bytes)", myEntry.tag(), len(m.Data))
				continue
			}
			// myID, not anything in the message: the session has to belong
			// to the server that sent this, like every other case here.
			relayRendezvousToClient(myID, m.SessionID, m.Data)
		case "gns-connected":
			log.Printf("%s server signal: GNS reports a direct connection, retiring relay", myEntry.tag())
			relayGNSConnected(myID, m.SessionID)
		default:
			log.Printf("server signal: unexpected message type %q", m.Type)
		}
	}
}

func beginRegistration(conn *websocket.Conn, m signalMessage, origin, originIP string) (string, *registeredServer, error) {
	publicKey, err := parseServerPublicKey(m.PublicKey)
	if err != nil {
		return "", nil, fmt.Errorf("register: %w", err)
	}
	// Without one, the server is named after its key and told the name in
	// register-pending.
	if m.ServerID == "" {
		m.ServerID = assignedServerID(publicKey)
	} else if _, err := washName(m.ServerID); err != nil {
		return "", nil, fmt.Errorf("register: serverId: %w", err)
	}
	if len(m.ServerID) > maxServerIDLength {
		return "", nil, fmt.Errorf("register: serverId longer than %d characters", maxServerIDLength)
	}
	transports, err := parseTransports(m)
	if err != nil {
		return "", nil, err
	}
	// The ID belongs to whichever key last proved it. A different key is
	// refused before any challenge, so a squatter learns nothing about the
	// real server beyond that the name is taken.
	if err := serverIDOwners.check(m.ServerID, publicKey, time.Now()); err != nil {
		return "", nil, fmt.Errorf("register: %w", err)
	}
	if federation.takenElsewhere(m.ServerID) {
		return "", nil, fmt.Errorf("serverId %q already registered by another connection", m.ServerID)
	}

	nonce := make([]byte, 16)
	if _, err := rand.Read(nonce); err != nil {
		return "", nil, fmt.Errorf("register: failed to generate challenge nonce: %w", err)
	}

	entry := &registeredServer{
		conn:         conn,
		transports:   transports,
		trackingID:   newTrackingID("S"),
		publicKey:    publicKey,
		originIP:     originIP,
		active:       false,
		pendingNonce: nonce,
		expiresAt:    time.Now().Add(settings.challengeTimeout),
	}

	workingSet.servers.Lock()
	if existing, ok := workingSet.servers.registry[m.ServerID]; ok && existing.conn != conn {
		workingSet.servers.Unlock()
		return "", nil, fmt.Errorf("serverId %q already registered by another connection", m.ServerID)
	}
	workingSet.servers.registry[m.ServerID] = entry
	workingSet.servers.Unlock()

	// Every server signs the nonce to prove it holds the key behind the ID.
	// A UDP server additionally proves it is routable, since the nonce only
	// reaches it through the punch it sends; a WebRTC-hosted server has no
	// UDP presence to prove -- the gateway only ever reaches it back down
	// this websocket -- so it is told the nonce directly.
	detail := "awaiting return-routability punch and signature"
	if entry.supports(transportWebRTC) {
		detail = "awaiting signature (webrtc-hosted, no UDP challenge)"
	}
	log.Printf("[%s] register %q from %s: %s", entry.trackingID, m.ServerID, origin, detail)
	journal.Record(journalEvent{
		scope: "server", event: "register", outcome: "pending",
		serverID: m.ServerID, serverTrackingID: entry.trackingID,
		origin: origin, transport: strings.Join(entry.transports, ","),
		detail: detail,
	})

	go func(id string, srv *registeredServer) {
		time.Sleep(settings.challengeTimeout)
		srv.mu.Lock()
		expired := !srv.active
		srv.mu.Unlock()
		if !expired {
			return
		}
		if removeRegistration(id, srv) {
			log.Printf("%s register %q: challenge not completed in time, dropping registration", srv.tag(), id)
			journalServerEvent(srv, id, "register", "timeout",
				"challenge not completed within "+settings.challengeTimeout.String())
		}
	}(m.ServerID, entry)

	return m.ServerID, entry, nil
}

// removeRegistration drops a registry entry if it is still the current one
// for its ID, and gives back what it was charged. Returns whether this call
// removed it: the websocket closing, the challenge timing out and the TTL
// sweep can all race to do so, and only one may.
func removeRegistration(id string, srv *registeredServer) bool {
	workingSet.servers.Lock()
	removed := workingSet.servers.registry[id] == srv
	if removed {
		delete(workingSet.servers.registry, id)
	}
	workingSet.servers.Unlock()
	if removed {
		registrationLimiter.release(srv.originIP)
		serverIDOwners.touch(id, time.Now())
		srv.mu.Lock()
		wasActive := srv.active
		srv.mu.Unlock()
		if wasActive {
			federation.released(id)
		}
	}
	return removed
}

func challengeListener() {
	buf := make([]byte, 65535)
	for {
		n, addr, err := challengeSock.ReadFromUDP(buf)
		if err != nil {
			log.Printf("challenge listener read failed: %v", err)
			continue
		}
		if stunProbe.answer(challengeSock, buf[:n], addr) || receiveChainPacket(buf[:n], addr) {
			continue
		}
		msg := string(buf[:n])
		if !strings.HasPrefix(msg, registerPunchPrefix) {
			continue
		}
		id := strings.TrimPrefix(msg, registerPunchPrefix)

		workingSet.servers.RLock()
		srv, ok := workingSet.servers.registry[id]
		workingSet.servers.RUnlock()
		if !ok {
			continue
		}

		srv.mu.Lock()
		alreadyActive := srv.active
		nonce := srv.pendingNonce
		srv.challengeAddr = addr
		srv.mu.Unlock()
		if alreadyActive {
			continue
		}

		journalServerEvent(srv, id, "registration-punch", "ok", "punch from "+addr.String())
		if _, err := challengeSock.WriteToUDP(nonce, addr); err != nil {
			log.Printf("%s register %q: failed to reply to punch from %s: %v", srv.tag(), id, addr, err)
			journalServerEvent(srv, id, "registration-punch", "error", err.Error())
		}
	}
}

func completeChallenge(id string, srv *registeredServer, nonceHex, signature string) {
	nonce, err := hex.DecodeString(nonceHex)
	if err != nil {
		log.Printf("%s challenge-response for %q: bad hex nonce: %v", srv.tag(), id, err)
		journalServerEvent(srv, id, "challenge-response", "error", "bad hex nonce: "+err.Error())
		return
	}
	srv.mu.Lock()
	if srv.active {
		srv.mu.Unlock()
		return
	}
	if subtle.ConstantTimeCompare(nonce, srv.pendingNonce) != 1 {
		srv.mu.Unlock()
		// Neither nonce is logged: the pending one stays valid until the
		// challenge times out.
		log.Printf("%s challenge-response for %q: nonce mismatch (%d bytes, want %d)",
			srv.tag(), id, len(nonce), len(srv.pendingNonce))
		journalServerEvent(srv, id, "challenge-response", "error", "nonce mismatch")
		return
	}
	if err := verifyRegistrationSignature(srv.publicKey, id, nonce, signature); err != nil {
		srv.mu.Unlock()
		log.Printf("%s challenge-response for %q: %v", srv.tag(), id, err)
		journalServerEvent(srv, id, "challenge-response", "error", err.Error())
		return
	}
	if isRegional() {
		// The master holds the binding; the challenge is ours.
		transports := append([]string(nil), srv.transports...)
		srv.mu.Unlock()
		if err := federation.claim(id, srv.publicKey, transports); err != nil {
			log.Printf("%s register %q: %v", srv.tag(), id, err)
			journalServerEvent(srv, id, "register", "rejected", err.Error())
			srv.writeMu.Lock()
			srv.conn.WriteJSON(signalMessage{Type: "error", Data: "register: " + err.Error()})
			srv.writeMu.Unlock()
			srv.conn.Close()
			return
		}
		workingSet.servers.RLock()
		current := workingSet.servers.registry[id] == srv
		workingSet.servers.RUnlock()
		srv.mu.Lock()
		if !current || srv.active {
			srv.mu.Unlock()
			if !current {
				federation.released(id)
			}
			return
		}
	}
	srv.active = true
	srv.pendingNonce = nil
	srv.expiresAt = time.Now().Add(settings.registrationTTL)
	proof := "signature verified"
	if srv.challengeAddr != nil {
		proof += ", punch from " + srv.challengeAddr.String()
	}
	transports := append([]string(nil), srv.transports...)
	srv.mu.Unlock()

	serverIDOwners.claim(id, srv.publicKey, time.Now())
	log.Printf("%s server %q registration active (challenge passed: %s)", srv.tag(), id, proof)
	journalServerEvent(srv, id, "register-active", "ok", proof)

	srv.writeMu.Lock()
	err = srv.conn.WriteJSON(signalMessage{
		Type:             "register-active",
		ServerID:         id,
		ServerTransports: transports,
		ServerTrackingID: srv.trackingID,
	})
	srv.writeMu.Unlock()
	if err != nil {
		log.Printf("%s failed to send register-active to %q: %v", srv.tag(), id, err)
	}
}

// acceptServerMetadata verifies a payload against the key the registration
// proved before storing it. One that fails is dropped and the previous one
// stays, so clients keep seeing a description that key signed rather than
// none, and the server's log line says why.
func acceptServerMetadata(id string, srv *registeredServer, raw []byte) {
	if len(raw) > maxMetadataBytes {
		log.Printf("%s server metadata from %s rejected: %d bytes exceeds %d byte cap",
			srv.tag(), id, len(raw), maxMetadataBytes)
		return
	}
	if err := verifyMetadataSignature(raw, srv.publicKey); err != nil {
		log.Printf("%s server metadata from %s rejected: %v", srv.tag(), id, err)
		journalServerEvent(srv, id, "metadata", "rejected", err.Error())
		return
	}
	log.Printf("%s server metadata verified for %s (%d bytes)", srv.tag(), id, len(raw))
	stashServerMetadata(id, srv, raw)
	federation.metadataChanged(id, raw)
}

func stashServerMetadata(id string, srv *registeredServer, raw []byte) {
	if len(raw) > maxMetadataBytes {
		log.Printf("%s server metadata from %s rejected: %d bytes exceeds %d byte cap",
			srv.tag(), id, len(raw), maxMetadataBytes)
		return
	}
	log.Printf("%s server metadata received from %s (%d bytes)", srv.tag(), id, len(raw))
	meta := newServerMetadata(raw, srv.tag())
	srv.mu.Lock()
	srv.metadata = meta
	srv.mu.Unlock()
}

func relayRendezvousToServer(serverID, sessionID, hostToken, data string) {
	workingSet.servers.RLock()
	srv, ok := workingSet.servers.registry[serverID]
	var conn *websocket.Conn
	if ok {
		// Read conn under the same lock that mutates it.
		conn = srv.conn
	}
	workingSet.servers.RUnlock()
	if !ok {
		log.Printf("dropping gns-rendezvous from session %s: server %q no longer registered", sessionID, serverID)
		return
	}
	if conn == nil {
		log.Printf("%s dropping gns-rendezvous: server %q has no signaling connection", srv.tag(), serverID)
		return
	}
	srv.writeMu.Lock()
	defer srv.writeMu.Unlock()
	if err := conn.WriteJSON(signalMessage{Type: "gns-rendezvous", SessionID: sessionID, HostToken: hostToken, Data: data}); err != nil {
		log.Printf("%s failed to relay rendezvous to server %q: %v", srv.tag(), serverID, err)
	}
}

// lookupOwnedSession resolves a session ID supplied by a server, and returns
// it only if that server is the one the session was opened against.
//
// The session ID arrives in the server's own message, so without this check a
// registered server could name any session in the global map and act on
// another server's clients -- injecting into their GNS key exchange, or just
// tearing their relay down. What has kept that shut is that session IDs are
// 16 bytes of crypto/rand kept off the logs, journal and admin panel, which is
// secrecy of an identifier rather than an ownership check: anything that ever
// surfaced an ID would turn it into a live hole silently. The opposite
// direction never had the problem, because handleSignal takes both IDs from
// its own closure and lets the client supply only the opaque payload.
//
// Mismatches are logged with tracking IDs rather than the session ID, so
// diagnosing one does not widen the very surface this is guarding.
func lookupOwnedSession(serverID, sessionID, msgType string) (*clientSession, bool) {
	if serverID == "" {
		log.Printf("dropping %s: sending server is not registered", msgType)
		return nil, false
	}
	workingSet.clients.RLock()
	session, ok := workingSet.clients.sessions[sessionID]
	workingSet.clients.RUnlock()
	if !ok {
		log.Printf("dropping %s for unknown session (from server %q)", msgType, serverID)
		return nil, false
	}
	if session.serverID != serverID {
		log.Printf("%s dropping %s: session belongs to server %q, not %q",
			session.tag(), msgType, session.serverID, serverID)
		journalClientEvent(session, msgType, "rejected",
			"sending server "+serverID+" does not own this session")
		return nil, false
	}
	return session, true
}

func relayRendezvousToClient(serverID, sessionID, data string) {
	session, ok := lookupOwnedSession(serverID, sessionID, "gns-rendezvous")
	if !ok {
		return
	}
	session.writeMu.Lock()
	defer session.writeMu.Unlock()
	if err := session.conn.WriteJSON(signalMessage{Type: "gns-rendezvous", SessionID: sessionID, Data: data}); err != nil {
		log.Printf("%s failed to relay rendezvous to client: %v", session.tag(), err)
	}
}

// closeSessionRelay tears down a session's WebRTC relay because GNS's own
// rendezvous handshake (relayed opaquely above) has completed a direct
// P2P connection between client and server, making the relay redundant.
// Closing the DataChannel cascades through each branch's existing
// OnClose (socket close, port release, server notification). The
// session itself (and its signaling websocket) stays registered --
// tagged protocol "UDP" -- so the admin panel keeps showing it rather
// than the session just vanishing (see handleSignal's relayDone
// goroutine, which checks this flag before closing the socket).
func closeSessionRelay(session *clientSession) {
	session.mu.Lock()
	dc := session.dataChannel
	session.protocol = "UDP"
	session.mu.Unlock()
	if dc == nil {
		return
	}
	if err := dc.Close(); err != nil {
		log.Printf("failed to close relay data channel: %v", err)
	}
}

// relayGNSConnected looks up a session by ID for closeSessionRelay, for
// callers (the server's /server-signal connection) that don't already
// have the session in scope the way handleSignal's own read loop does.
func relayGNSConnected(serverID, sessionID string) {
	session, ok := lookupOwnedSession(serverID, sessionID, "gns-connected")
	if !ok {
		return
	}
	// Senders only signal this once GNS has switched to a transport that
	// ISN'T the relayed DataChannel (see GatewayServerRegistration's
	// PollPendingAccepts), so the relay really is redundant by now.
	closeSessionRelay(session)
}

// newPeerConnection builds an ICE-lite PeerConnection: the gateway has a
// stable, reachable address, so it never needs to gather srflx/relay
// candidates itself — the browser peer does full ICE against it. This is
// the standard "media/data server" ICE pattern, and specifically avoids
// needing any TURN infrastructure for this topology.
func newPeerConnection(udpPortMin, udpPortMax int) (*webrtc.PeerConnection, error) {
	settingEngine := webrtc.SettingEngine{}
	settingEngine.SetLite(true)
	settingEngine.SetNetworkTypes([]webrtc.NetworkType{webrtc.NetworkTypeUDP4})
	if ip := publicIP(); ip != "" {
		settingEngine.SetNAT1To1IPs([]string{ip}, webrtc.ICECandidateTypeHost)
	}
	if udpPortMin != 0 {
		if err := settingEngine.SetEphemeralUDPPortRange(uint16(udpPortMin), uint16(udpPortMax)); err != nil {
			return nil, err
		}
	}

	api := webrtc.NewAPI(webrtc.WithSettingEngine(settingEngine))
	return api.NewPeerConnection(webrtc.Configuration{
		// ICE-lite: no STUN/TURN servers needed on this side.
		ICEServers: nil,
	})
}

// runRelayUnconnected pumps the UDP->DataChannel direction for an open
// channel; the DataChannel->UDP direction is already wired via
// dc.OnMessage at registration time (see OnDataChannel above —
// deliberately not here, to avoid the message-drop race). dc.Send
// delivers one DataChannel message per call, matching one UDP datagram
// per call here — GNS's own datagrams are already sized well under
// DataChannel's practical per-message limits, so no extra
// fragmentation/reassembly belongs in this relay. The socket is
// unconnected: dest is the punch-learned server address, and anything
// from another source is dropped.
//
// punchNonce is this session's relay nonce: the server keeps re-punching
// with it for the whole connection (NAT keepalive), so it keeps arriving
// on this socket long after the relay started and must never be
// forwarded as game data. Dropping it also stops a stale keepalive from
// an earlier session bleeding into this one when a pooled relay port is
// recycled.
func runRelayUnconnected(tag string, dc *webrtc.DataChannel, sock *net.UDPConn, dest *net.UDPAddr, punchNonce []byte, done chan<- struct{}) {
	defer close(done)

	buf := make([]byte, 65535)
	for {
		sock.SetReadDeadline(time.Now().Add(30 * time.Second))
		n, addr, err := sock.ReadFromUDP(buf)
		if err != nil {
			if netErr, ok := err.(net.Error); ok && netErr.Timeout() {
				if dc.ReadyState() != webrtc.DataChannelStateOpen {
					log.Printf("%s data channel no longer open, ending relay", tag)
					return
				}
				continue
			}
			log.Printf("%s udp read failed, ending relay: %v", tag, err)
			return
		}
		if !addr.IP.Equal(dest.IP) || addr.Port != dest.Port {
			continue // stray packet, not from the learned peer
		}
		if bytes.Equal(buf[:n], punchNonce) ||
			(n == len(relayPunchMarker) && bytes.Equal(buf[:n], relayPunchMarker)) {
			continue // NAT keepalive punch, not game data
		}
		if err := dc.Send(buf[:n]); err != nil {
			log.Printf("%s data channel send failed: %v", tag, err)
			return
		}
	}
}
