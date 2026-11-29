package main

import (
	"errors"
	"strings"
	"testing"
	"time"
	"unicode/utf8"
)

func TestPeerRowsConnectedThenOffline(t *testing.T) {
	now := time.Now()
	up, down, master := newTestKey(t), newTestKey(t), newTestKey(t)
	upLink := &peerLink{name: "eu", key: pubOf(up), role: peerRoleRegional, connectedAt: now.Add(-90 * time.Second)}
	upLink.recordRTT(42 * time.Millisecond)
	masterLinkRow := &peerLink{name: "master", key: pubOf(master), role: peerRoleMaster, connectedAt: now}
	allowed := peerKeyList{string(pubOf(up)): "eu", string(pubOf(down)): "asia"}

	rows, keys := peerRows([]*peerLink{upLink, masterLinkRow}, allowed, now)
	if len(rows) != 3 || len(keys) != 3 {
		t.Fatalf("%d rows, %d keys", len(rows), len(keys))
	}
	if rows[0][1] != peerRoleMaster || rows[1][2] != "eu" || rows[2][2] != "asia" {
		t.Fatalf("order: %v / %v / %v", rows[0][:3], rows[1][:3], rows[2][:3])
	}
	if rows[1][0] != "up" || rows[1][5] != "1m30s" || rows[1][6] != "42ms" {
		t.Fatalf("eu row %v", rows[1])
	}
	if rows[2][0] != "down" || keys[2] != string(pubOf(down)) {
		t.Fatalf("offline row %v", rows[2])
	}
}

func TestSparkline(t *testing.T) {
	ms := func(v ...int) []time.Duration {
		out := make([]time.Duration, len(v))
		for i, x := range v {
			out[i] = time.Duration(x) * time.Millisecond
		}
		return out
	}
	if got := sparkline(ms(10, 20, 30), 10); got != "▁▄█" {
		t.Fatalf("got %q", got)
	}
	if got := sparkline(ms(5, 5), 10); got != "▁▁" {
		t.Fatalf("flat: %q", got)
	}
	if got := sparkline(ms(1, 2, 3, 4), 2); utf8.RuneCountInString(got) != 2 {
		t.Fatalf("width: %q", got)
	}
	if sparkline(nil, 10) != "" {
		t.Fatal("empty history drew something")
	}
}

func TestRTTGraph(t *testing.T) {
	history := []time.Duration{0, 50 * time.Millisecond, 100 * time.Millisecond}
	lines := strings.Split(rttGraph(history, 80, 4), "\n")
	if len(lines) != 5 {
		t.Fatalf("%d lines:\n%s", len(lines), strings.Join(lines, "\n"))
	}
	plot := func(row int) []rune { return []rune(lines[row][strings.Index(lines[row], "|")+1:]) }
	// Top row: only the 100 ms sample reaches it; bottom row: both non-zero ones.
	if got := string(plot(0)); got != "  █" {
		t.Fatalf("top row %q", got)
	}
	if got := string(plot(3)); got != " ██" {
		t.Fatalf("bottom row %q", got)
	}
	if !strings.Contains(lines[0], "100ms") || !strings.Contains(lines[4], "now") {
		t.Fatalf("axes:\n%s", strings.Join(lines, "\n"))
	}
}

func TestMasterLinkDescribe(t *testing.T) {
	now := time.Now()
	var s masterLinkStatus
	if !strings.Contains(s.describe(now), "No -master-gateway") {
		t.Fatal(s.describe(now))
	}
	s.url = "wss://m/gateway-signal"
	if !strings.Contains(s.describe(now), "connecting") {
		t.Fatal(s.describe(now))
	}
	s.setDown(errors.New("refused: not authorized"), now.Add(4*time.Second))
	if d := s.describe(now); !strings.Contains(d, "DOWN") || !strings.Contains(d, "not authorized") || !strings.Contains(d, "4s") {
		t.Fatal(d)
	}
	s.setUp(now.Add(-time.Minute))
	if d := s.describe(now); !strings.Contains(d, "up to wss://m/gateway-signal for 1m0s") {
		t.Fatal(d)
	}
}
