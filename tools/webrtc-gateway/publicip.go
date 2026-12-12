package main

import (
	"errors"
	"fmt"
	"log"
	"net"
	"strings"
	"sync/atomic"
	"time"

	"github.com/pion/stun/v3"
)

// The public IP is the host candidate in every ICE pair, so it has to be the
// address UDP actually arrives at. -public-ip takes a literal IP, "auto" (ask
// STUN servers what address traffic leaves from) or "dns:<host>" (re-resolve
// a name that points straight at this host); the last two are refreshed, and
// each new session takes the current value. Sessions already paired keep the
// old one: ICE-lite has no restart, so they drop when the address moves.

const stunQueryTimeout = 3 * time.Second

var currentPublicIP atomic.Pointer[string]

func publicIP() string {
	if ip := currentPublicIP.Load(); ip != nil {
		return *ip
	}
	return ""
}

// setPublicIP reports whether the address changed.
func setPublicIP(ip string) bool {
	old := currentPublicIP.Swap(&ip)
	return old == nil || *old != ip
}

type publicIPSource func() (string, error)

// publicIPSourceFor turns the flag into a lookup; nil means a fixed value.
func publicIPSourceFor(flagValue string, stunServers []string) (publicIPSource, error) {
	switch {
	case flagValue == "auto":
		if len(stunServers) == 0 {
			return nil, errors.New("-public-ip auto needs -stun-servers")
		}
		return func() (string, error) { return publicIPFromSTUN(stunServers) }, nil
	case strings.HasPrefix(flagValue, "dns:"):
		host := strings.TrimPrefix(flagValue, "dns:")
		if host == "" {
			return nil, errors.New("-public-ip dns: needs a host name")
		}
		return func() (string, error) { return publicIPFromDNS(host) }, nil
	case flagValue == "":
		return nil, nil
	default:
		if ip := net.ParseIP(flagValue); ip == nil || ip.To4() == nil {
			return nil, fmt.Errorf("-public-ip %q is not an IPv4 address, auto or dns:<host>", flagValue)
		}
		return nil, nil
	}
}

// publicIPFromSTUN asks each server what address it sees; they must agree.
func publicIPFromSTUN(servers []string) (string, error) {
	seen := map[string]bool{}
	var lastErr error
	for _, server := range servers {
		ip, err := stunMappedIPv4(server)
		if err != nil {
			lastErr = err
			continue
		}
		seen[ip] = true
	}
	switch len(seen) {
	case 0:
		return "", fmt.Errorf("no STUN server answered: %w", lastErr)
	case 1:
		for ip := range seen {
			return ip, nil
		}
	}
	return "", fmt.Errorf("STUN servers disagree: %v", seen)
}

func stunMappedIPv4(server string) (string, error) {
	conn, err := net.DialTimeout("udp4", server, stunQueryTimeout)
	if err != nil {
		return "", err
	}
	defer conn.Close()
	conn.SetDeadline(time.Now().Add(stunQueryTimeout))
	req := stun.MustBuild(stun.TransactionID, stun.BindingRequest)
	if _, err := conn.Write(req.Raw); err != nil {
		return "", err
	}
	buf := make([]byte, 1500)
	for {
		n, err := conn.Read(buf)
		if err != nil {
			return "", fmt.Errorf("%s: %w", server, err)
		}
		resp := &stun.Message{Raw: append([]byte(nil), buf[:n]...)}
		if resp.Decode() != nil || resp.TransactionID != req.TransactionID {
			continue
		}
		var mapped stun.XORMappedAddress
		if err := mapped.GetFrom(resp); err != nil {
			return "", fmt.Errorf("%s: %w", server, err)
		}
		if v4 := mapped.IP.To4(); v4 != nil {
			return v4.String(), nil
		}
		return "", fmt.Errorf("%s: answered with %s, not IPv4", server, mapped.IP)
	}
}

func publicIPFromDNS(host string) (string, error) {
	addrs, err := net.LookupIP(host)
	if err != nil {
		return "", err
	}
	for _, a := range addrs {
		if v4 := a.To4(); v4 != nil {
			return v4.String(), nil
		}
	}
	return "", fmt.Errorf("%s has no IPv4 address", host)
}

// refreshPublicIP looks the address up once, keeping the last good one on a
// failure, and calls changed when it moves.
func refreshPublicIP(source publicIPSource, changed func(old, now string)) {
	ip, err := source()
	if err != nil {
		log.Printf("public IP not refreshed, keeping %q: %v", publicIP(), err)
		return
	}
	old := publicIP()
	if setPublicIP(ip) {
		changed(old, ip)
	}
}

// publicIPChanged logs a new address and tells the master, whose roster
// gives it to the other gateways as this one's probe address.
func publicIPChanged(old, now string) {
	if old == "" {
		log.Printf("advertising %s in ICE candidates", now)
	} else {
		log.Printf("public IP changed from %s to %s; new sessions use it, paired ones drop", old, now)
	}
	federation.mu.Lock()
	master := federation.master
	federation.mu.Unlock()
	if master != nil {
		master.send(peerMessage{Type: "peer-info", ProbePort: settings.punchPortToAdvertise, ProbeHost: now})
	}
}

func keepPublicIPFresh(source publicIPSource, every time.Duration) {
	for range time.Tick(every) {
		refreshPublicIP(source, publicIPChanged)
	}
}
