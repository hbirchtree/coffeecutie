package main

import (
	"container/heap"
	"time"
)

// planRoute picks the fastest gateway path from a client to a server's home
// gateway: Dijkstra over measured round trips, where the client reaches any
// gateway it probed and gateways reach each other over measured links. Sums
// of leg RTTs approximate the path RTT; each gateway costs routeHopCost on
// top, so a detour has to win by more than noise.

const routeHopCost = time.Millisecond

type routeInputs struct {
	// clientRTT is the client's measured RTT to each gateway it probed.
	clientRTT map[string]time.Duration
	// links holds measured gateway-to-gateway RTTs; one direction is enough.
	links map[[2]string]time.Duration
	// home is the gateway the server is registered at, serverRTT its RTT
	// to the server.
	home      string
	serverRTT time.Duration
}

type routePlan struct {
	Gateways []string // in order, client side first
	RTT      time.Duration
}

func (in routeInputs) neighbours() map[string]map[string]time.Duration {
	adj := map[string]map[string]time.Duration{}
	add := func(a, b string, d time.Duration) {
		if adj[a] == nil {
			adj[a] = map[string]time.Duration{}
		}
		if cur, ok := adj[a][b]; !ok || d < cur {
			adj[a][b] = d
		}
	}
	for k, d := range in.links {
		if k[0] != k[1] && d > 0 {
			add(k[0], k[1], d)
			add(k[1], k[0], d)
		}
	}
	return adj
}

// planRoute reports false when no measured path reaches the home gateway.
func planRoute(in routeInputs) (routePlan, bool) {
	if in.home == "" || in.serverRTT <= 0 {
		return routePlan{}, false
	}
	adj := in.neighbours()
	dist := map[string]time.Duration{}
	prev := map[string]string{}
	q := &routeQueue{}
	for g, d := range in.clientRTT {
		if d <= 0 {
			continue
		}
		d += routeHopCost
		if cur, ok := dist[g]; !ok || d < cur {
			dist[g] = d
			heap.Push(q, routeItem{g, d})
		}
	}
	done := map[string]bool{}
	for q.Len() > 0 {
		it := heap.Pop(q).(routeItem)
		if done[it.node] || it.cost != dist[it.node] {
			continue
		}
		done[it.node] = true
		if it.node == in.home {
			break
		}
		for next, d := range adj[it.node] {
			cost := it.cost + d + routeHopCost
			if cur, ok := dist[next]; !ok || cost < cur {
				dist[next] = cost
				prev[next] = it.node
				heap.Push(q, routeItem{next, cost})
			}
		}
	}
	total, ok := dist[in.home]
	if !ok {
		return routePlan{}, false
	}
	var path []string
	for g := in.home; ; g = prev[g] {
		path = append([]string{g}, path...)
		if _, more := prev[g]; !more {
			break
		}
	}
	return routePlan{Gateways: path, RTT: total + in.serverRTT}, true
}

type routeItem struct {
	node string
	cost time.Duration
}

type routeQueue []routeItem

func (q routeQueue) Len() int           { return len(q) }
func (q routeQueue) Less(i, j int) bool { return q[i].cost < q[j].cost }
func (q routeQueue) Swap(i, j int)      { q[i], q[j] = q[j], q[i] }
func (q *routeQueue) Push(x any)        { *q = append(*q, x.(routeItem)) }
func (q *routeQueue) Pop() any          { old := *q; it := old[len(old)-1]; *q = old[:len(old)-1]; return it }
