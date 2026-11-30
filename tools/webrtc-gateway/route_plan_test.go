package main

import (
	"reflect"
	"testing"
	"time"
)

const ms = time.Millisecond

func TestPlanRouteDirectToHome(t *testing.T) {
	p, ok := planRoute(routeInputs{
		clientRTT: map[string]time.Duration{"master": 40 * ms},
		home:      "master", serverRTT: 20 * ms,
	})
	if !ok || !reflect.DeepEqual(p.Gateways, []string{"master"}) || p.RTT != 61*ms {
		t.Fatalf("%+v %v", p, ok)
	}
}

// Asia client, EU server at the master: entering at the Asian regional and
// crossing the backbone beats the client's own long haul.
func TestPlanRouteChainsWhenFaster(t *testing.T) {
	p, ok := planRoute(routeInputs{
		clientRTT: map[string]time.Duration{"master": 280 * ms, "asia": 15 * ms},
		links:     map[[2]string]time.Duration{{"asia", "master"}: 190 * ms},
		home:      "master", serverRTT: 10 * ms,
	})
	if !ok || !reflect.DeepEqual(p.Gateways, []string{"asia", "master"}) || p.RTT != 217*ms {
		t.Fatalf("%+v %v", p, ok)
	}
}

func TestPlanRouteStaysWhenChainOnlyTies(t *testing.T) {
	// Equal leg sums: the extra hop cost keeps the single-gateway route.
	p, _ := planRoute(routeInputs{
		clientRTT: map[string]time.Duration{"master": 100 * ms, "eu": 50 * ms},
		links:     map[[2]string]time.Duration{{"eu", "master"}: 50 * ms},
		home:      "master", serverRTT: 5 * ms,
	})
	if !reflect.DeepEqual(p.Gateways, []string{"master"}) {
		t.Fatalf("%+v", p)
	}
}

// Links are symmetric and may route through a third gateway when the direct
// gateway link is slow.
func TestPlanRouteThroughIntermediateGateway(t *testing.T) {
	p, ok := planRoute(routeInputs{
		clientRTT: map[string]time.Duration{"a": 10 * ms},
		links: map[[2]string]time.Duration{
			{"a", "home"}: 200 * ms,
			{"b", "a"}:    30 * ms,
			{"home", "b"}: 40 * ms,
		},
		home: "home", serverRTT: 10 * ms,
	})
	if !ok || !reflect.DeepEqual(p.Gateways, []string{"a", "b", "home"}) || p.RTT != 93*ms {
		t.Fatalf("%+v %v", p, ok)
	}
}

func TestPlanRouteUnreachable(t *testing.T) {
	cases := []routeInputs{
		{clientRTT: map[string]time.Duration{"a": 10 * ms}, home: "home", serverRTT: ms},
		{clientRTT: map[string]time.Duration{"home": 10 * ms}, home: "home"},
		{clientRTT: map[string]time.Duration{"home": 0}, home: "home", serverRTT: ms},
	}
	for i, in := range cases {
		if p, ok := planRoute(in); ok {
			t.Errorf("case %d: got %+v", i, p)
		}
	}
}
