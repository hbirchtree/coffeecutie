package main

import (
	"crypto/ed25519"
	"fmt"
	"sort"
	"strings"
	"time"

	"charm.land/bubbles/v2/table"
	tea "charm.land/bubbletea/v2"
	"charm.land/lipgloss/v2"
)

// Gateways tab: this gateway's peering identity, the master link (on a
// regional gateway) and every peer with its RTT history.

const peerSparkWidth = 40

type peersTab struct {
	table table.Model
	keys  []string // raw key per table row
	width int
	// maxRows is the most table rows that fit above the graph.
	maxRows int
}

func newPeersTab() peersTab {
	t := table.New(
		table.WithColumns([]table.Column{
			{Title: "", Width: 4},
			{Title: "Role", Width: 8},
			{Title: "Name", Width: 16},
			{Title: "Key", Width: 20},
			{Title: "Address", Width: 22},
			{Title: "Up for", Width: 10},
			{Title: "Last", Width: 8},
			{Title: "Min", Width: 8},
			{Title: "Avg", Width: 8},
			{Title: "RTT history (oldest to newest)", Width: peerSparkWidth},
		}),
		table.WithRows([]table.Row{}),
		table.WithFocused(true),
	)
	return peersTab{table: t}
}

// The table gets what is left once the header and the graph are placed.
func (t *peersTab) setSize(width, height int) {
	t.width = width
	t.table.SetWidth(width)
	t.maxRows = max(2, height-peerHeaderLines-peerGraphLines-1)
	t.table.SetHeight(min(len(t.keys), t.maxRows) + 1)
}

func (t *peersTab) refresh() {
	rows, keys := peerRows(peerGateways.snapshot(), peering.allowed, time.Now())
	t.keys = keys
	t.table.SetRows(rows)
	if t.maxRows > 0 {
		t.table.SetHeight(min(len(keys), t.maxRows) + 1)
	}
}

func (t peersTab) selectedLink() *peerLink {
	i := t.table.Cursor()
	if i < 0 || i >= len(t.keys) {
		return nil
	}
	for _, l := range peerGateways.snapshot() {
		if string(l.key) == t.keys[i] {
			return l
		}
	}
	return nil
}

func (t peersTab) Update(msg tea.Msg) (peersTab, tea.Cmd) {
	var cmd tea.Cmd
	t.table, cmd = t.table.Update(msg)
	return t, cmd
}

func (t peersTab) View() string {
	view := peerHeader(time.Now()) + "\n" + t.table.View() + "\n" + t.graphView()
	if rows := meshRows(time.Now()); len(rows) > 0 {
		view += "\n\nGateway mesh (avg RTT, as measured by the first gateway)\n" + strings.Join(rows, "\n")
	}
	return view
}

// peerGraphLines is the rows graphView takes: title, plot, x axis.
const peerGraphLines = 1 + peerGraphHeight + 1

const peerGraphHeight = 10

func (t peersTab) graphView() string {
	faint := lipgloss.NewStyle().Faint(true)
	l := t.selectedLink()
	if l == nil {
		return faint.Render("Select a connected peer to graph its RTT.") + strings.Repeat("\n", peerGraphLines-1)
	}
	s := l.stats()
	title := fmt.Sprintf("RTT to %s %q, ping every %s: last %s, min %s, avg %s",
		l.role, l.name, peerPingInterval, formatRTT(s.Last), formatRTT(s.Min), formatRTT(s.Avg))
	return title + "\n" + rttGraph(s.History, max(10, t.width-rttAxisWidth-2), peerGraphHeight)
}

// peerHeaderLines is how many rows peerHeader renders, blank line included.
const peerHeaderLines = 4

func peerHeader(now time.Time) string {
	faint := lipgloss.NewStyle().Faint(true)
	if peering.key == nil {
		return "Peering is off.\n" +
			faint.Render("Start with -master-gateway (regional) or -peer-gateway-keys (master).") + "\n\n"
	}
	self := "This gateway: " + peerFingerprint(peering.key.Public().(ed25519.PublicKey))
	accepting := "Not accepting regional gateways (no -peer-gateway-keys)"
	if peering.allowed != nil {
		accepting = fmt.Sprintf("Accepting %d regional gateway keys at /gateway-signal", len(peering.allowed))
	}
	return self + "\n" + accepting + "\n" + masterLink.describe(now) + "\n"
}

// peerRows lists connected peers first, then allowed keys with no link, each
// group sorted by name.
func peerRows(links []*peerLink, allowed peerKeyList, now time.Time) ([]table.Row, []string) {
	sort.Slice(links, func(i, j int) bool {
		if links[i].role != links[j].role {
			return links[i].role == peerRoleMaster
		}
		return links[i].name < links[j].name
	})
	rows := make([]table.Row, 0, len(links)+len(allowed))
	keys := make([]string, 0, cap(rows))
	connected := map[string]bool{}
	for _, l := range links {
		connected[string(l.key)] = true
		keys = append(keys, string(l.key))
		s := l.stats()
		rows = append(rows, table.Row{
			"up", l.role, l.name, peerFingerprint(l.key), l.remoteAddr,
			now.Sub(l.connectedAt).Truncate(time.Second).String(),
			formatRTT(s.Last), formatRTT(s.Min), formatRTT(s.Avg),
			sparkline(s.History, peerSparkWidth),
		})
	}
	var offline []string
	for raw := range allowed {
		if !connected[raw] {
			offline = append(offline, raw)
		}
	}
	sort.Slice(offline, func(i, j int) bool { return allowed[offline[i]] < allowed[offline[j]] })
	for _, raw := range offline {
		rows = append(rows, table.Row{
			"down", peerRoleRegional, allowed[raw], peerFingerprint(ed25519.PublicKey(raw)), "", "", "", "", "", "",
		})
		keys = append(keys, raw)
	}
	return rows, keys
}

func formatRTT(d time.Duration) string {
	if d == 0 {
		return "-"
	}
	if d < time.Millisecond {
		return d.Round(time.Microsecond).String()
	}
	if d < 10*time.Millisecond {
		return fmt.Sprintf("%.1fms", float64(d)/float64(time.Millisecond))
	}
	return d.Round(time.Millisecond).String()
}

var sparkBlocks = []rune("▁▂▃▄▅▆▇█")

// sparkline scales the newest width samples between their own min and max.
func sparkline(history []time.Duration, width int) string {
	if len(history) > width {
		history = history[len(history)-width:]
	}
	if len(history) == 0 {
		return ""
	}
	lo, hi := history[0], history[0]
	for _, d := range history {
		lo, hi = min(lo, d), max(hi, d)
	}
	var b strings.Builder
	for _, d := range history {
		i := 0
		if hi > lo {
			i = int(int64(d-lo) * int64(len(sparkBlocks)-1) / int64(hi-lo))
		}
		b.WriteRune(sparkBlocks[i])
	}
	return b.String()
}

// rttAxisWidth is the y-axis label column rttGraph prepends.
const rttAxisWidth = 8

var graphCells = []rune(" ▁▂▃▄▅▆▇█")

// rttGraph plots the newest width samples as columns from 0 up to the
// window's maximum, in eighth-row steps.
func rttGraph(history []time.Duration, width, height int) string {
	if len(history) > width {
		history = history[len(history)-width:]
	}
	var top time.Duration
	for _, d := range history {
		top = max(top, d)
	}
	if top == 0 {
		top = time.Millisecond
	}
	steps := height * 8
	var b strings.Builder
	for row := 0; row < height; row++ {
		label := ""
		switch row {
		case 0:
			label = formatRTT(top)
		case height / 2:
			label = formatRTT(top / 2)
		case height - 1:
			label = "0"
		}
		fmt.Fprintf(&b, "%*s |", rttAxisWidth-2, label)
		level := (height - 1 - row) * 8
		for _, d := range history {
			fill := int(int64(d)*int64(steps)/int64(top)) - level
			b.WriteRune(graphCells[min(max(fill, 0), 8)])
		}
		b.WriteByte('\n')
	}
	span := time.Duration(len(history)) * peerPingInterval
	axis := fmt.Sprintf("-%s", span)
	fmt.Fprintf(&b, "%*s +%s%*s", rttAxisWidth-2, "", axis, max(4, len(history)-len(axis)), "now")
	return b.String()
}
