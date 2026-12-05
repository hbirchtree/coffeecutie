package main

import (
	"crypto/ed25519"
	"crypto/sha256"
	"encoding/base64"
	"encoding/json"
	"net/http"
	"strconv"
	"strings"
	"time"
)

// Routing a join for a server held at another gateway. The player probes
// the gateways /gateways lists and sends the round trips with its /signal
// (rtt=id:ms,...). A candidate costs its round trip to the player plus its
// round trip to the server's gateway; the server's own gateway costs only
// the first. Without numbers, or unless another candidate wins by the
// margin, the player is sent to the server's gateway as before. Only
// relay-only servers are chained; the others always go to their gateway.

const (
	routeMarginMin   = 10 * time.Millisecond
	routeMarginShare = 10 // percent
	maxRTTHints      = 16
)

// gatewayID is a short, stable name for a gateway's key, for /gateways and
// the hints that come back.
func gatewayID(key string) string {
	sum := sha256.Sum256([]byte(key))
	return base64.RawURLEncoding.EncodeToString(sum[:])[:11]
}

func selfKey() string {
	if peering.key == nil {
		return ""
	}
	return encodePeerKey(peering.key.Public().(ed25519.PublicKey))
}

// routeGateway is a gateway a player can be routed through.
type routeGateway struct {
	ID    string `json:"id"`
	URL   string `json:"url"`   // empty: the one the player asked
	Probe string `json:"probe"` // host:port, or :port on the host asked
	key   string
}

// knownGateways is this gateway and the ones its roster has.
func knownGateways() []routeGateway {
	self := selfKey()
	if self == "" {
		return nil
	}
	out := []routeGateway{{ID: gatewayID(self), Probe: ":" + strconv.Itoa(settings.punchPortToAdvertise), key: self}}
	mesh.mu.Lock()
	defer mesh.mu.Unlock()
	for _, p := range mesh.roster {
		url := p.URL
		if url == "" && p.Name == "master" {
			masterLink.mu.Lock()
			url = strings.TrimSuffix(masterLink.url, "/gateway-signal")
			masterLink.mu.Unlock()
		}
		if url == "" {
			continue
		}
		probe := p.Addr
		if strings.HasPrefix(probe, ":") {
			if a := mesh.peerAddrLocked(p); a != nil {
				probe = a.String()
			}
		}
		out = append(out, routeGateway{ID: gatewayID(p.Key), URL: url, Probe: probe, key: p.Key})
	}
	return out
}

func handleGateways(w http.ResponseWriter, r *http.Request) {
	if r.Method != http.MethodGet {
		writeError(w, http.StatusMethodNotAllowed, "method not allowed")
		return
	}
	body, _ := json.Marshal(struct {
		Gateways []routeGateway `json:"gateways"`
	}{append([]routeGateway{}, knownGateways()...)})
	w.Header().Set("Content-Type", "application/json")
	w.Write(body)
}

// parseRTTHints reads rtt=id:ms,id:ms; anything malformed is skipped.
func parseRTTHints(raw string) map[string]time.Duration {
	out := map[string]time.Duration{}
	for _, part := range strings.Split(raw, ",") {
		id, ms, ok := strings.Cut(part, ":")
		v, err := strconv.ParseFloat(ms, 64)
		if !ok || err != nil || v < 0 || v > 10000 || len(id) != 11 {
			continue
		}
		out[id] = time.Duration(v * float64(time.Millisecond))
		if len(out) == maxRTTHints {
			break
		}
	}
	return out
}

// gatewayRTT is the measured round trip between two gateways, from this
// gateway's own links and probes, or the master's matrix.
func gatewayRTT(a, b string) (time.Duration, bool) {
	if a == b {
		return 0, true
	}
	self := selfKey()
	if b == self {
		a, b = b, a
	}
	if a == self {
		for _, l := range peerGateways.snapshot() {
			if encodePeerKey(l.key) == b {
				if avg := l.stats().Avg; avg > 0 {
					return avg, true
				}
			}
		}
		mesh.mu.Lock()
		stats := mesh.rtts[b]
		mesh.mu.Unlock()
		if stats != nil {
			if avg := stats.stats().Avg; avg > 0 {
				return avg, true
			}
		}
	}
	now := time.Now()
	mesh.mu.Lock()
	defer mesh.mu.Unlock()
	for _, pair := range [][2]string{{a, b}, {b, a}} {
		if s, ok := mesh.matrix[pair[0]][pair[1]]; ok && now.Sub(s.at) <= meshSampleMaxAge {
			return s.rtt, true
		}
	}
	return 0, false
}

// routeDecision is what to do with a join for a server held elsewhere:
// chain it here, or send the player to handoff.
type routeDecision struct {
	chain   *chainTarget
	handoff string
}

func decideRoute(serverID string, hints map[string]time.Duration) routeDecision {
	home, listed := homeGateway(serverID)
	info, held := federation.remoteInfo(serverID)
	if !listed || !held {
		return routeDecision{handoff: home}
	}
	direct := routeDecision{handoff: home}
	relayOnly := hasTransport(info.Transports, transportRelay) &&
		!hasTransport(info.Transports, transportDirect) && !hasTransport(info.Transports, transportWebRTC)
	homeRTT, ok := hints[gatewayID(info.Key)]
	if !relayOnly || !ok || len(hints) < 2 {
		return direct
	}

	// A chain is one hop, so only links into the server's gateway count.
	known := map[string]routeGateway{}
	in := routeInputs{clientRTT: map[string]time.Duration{}, links: map[[2]string]time.Duration{}, home: info.Key, serverRTT: 1}
	for _, g := range knownGateways() {
		c, ok := hints[g.ID]
		if !ok {
			continue
		}
		known[g.key] = g
		in.clientRTT[g.key] = c
		if d, ok := gatewayRTT(g.key, info.Key); ok && g.key != info.Key {
			in.links[[2]string{g.key, info.Key}] = d
		}
	}
	in.clientRTT[info.Key] = homeRTT
	plan, ok := planRoute(in)
	margin := max(routeMarginMin, homeRTT*routeMarginShare/100)
	if !ok || len(plan.Gateways) < 2 || plan.RTT-in.serverRTT-routeHopCost > homeRTT-margin {
		return direct
	}
	best := known[plan.Gateways[0]]
	if best.key == selfKey() {
		if t := findChainTarget(serverID); t != nil {
			return routeDecision{chain: t}
		}
		return direct
	}
	return routeDecision{handoff: best.URL}
}
