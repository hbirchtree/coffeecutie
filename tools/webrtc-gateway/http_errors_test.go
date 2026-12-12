package main

import (
	"encoding/json"
	"net/http"
	"net/http/httptest"
	"strings"
	"testing"

	"github.com/gorilla/websocket"
)

func TestErrorsAreJSON(t *testing.T) {
	workingSet.servers.Lock()
	saved := workingSet.servers.registry
	workingSet.servers.registry = map[string]*registeredServer{
		"pending": {trackingID: "S-1", transports: []string{transportRelay}},
	}
	workingSet.servers.Unlock()
	t.Cleanup(func() {
		workingSet.servers.Lock()
		workingSet.servers.registry = saved
		workingSet.servers.Unlock()
	})

	signal := func(w http.ResponseWriter, r *http.Request) { handleSignal(w, r, 0, 0) }
	cases := []struct {
		name    string
		handler http.HandlerFunc
		method  string
		target  string
		status  int
	}{
		{"no server named", signal, "GET", "/signal", 400},
		{"unknown server", signal, "GET", "/signal?server=nope", 404},
		{"server not active", signal, "GET", "/signal?server=pending", 503},
		{"host without session", signal, "GET", "/signal?role=host", 400},
		{"host with unknown session", signal, "GET", "/signal?role=host&session=x", 404},
		{"not a websocket", handleServerSignal, "GET", "/server-signal", 400},
		{"peering off", handleGatewaySignal, "GET", "/gateway-signal", 404},
		{"metadata of unknown server", handleMetadataQuery, "GET", "/metadata?server=nope", 404},
		{"metadata of inactive server", handleMetadataQuery, "GET", "/metadata?server=pending", 503},
		{"list by POST", handleServerList, "POST", "/server-list", 405},
		{"unknown path", handleNotFound, "GET", "/nope", 404},
	}
	for _, c := range cases {
		rec := httptest.NewRecorder()
		c.handler(rec, httptest.NewRequest(c.method, c.target, nil))
		var body struct {
			Message string `json:"message"`
		}
		err := json.Unmarshal(rec.Body.Bytes(), &body)
		if rec.Code != c.status || err != nil || body.Message == "" ||
			rec.Header().Get("Content-Type") != "application/json" {
			t.Errorf("%s: %d %q %q, want %d", c.name, rec.Code, rec.Header().Get("Content-Type"), rec.Body, c.status)
		}
	}
}

func TestUnknownServerRefusedBeforeUpgrade(t *testing.T) {
	srv := httptest.NewServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) { handleSignal(w, r, 0, 0) }))
	t.Cleanup(srv.Close)
	_, resp, err := websocket.DefaultDialer.Dial("ws"+strings.TrimPrefix(srv.URL, "http")+"/signal?server=nope", nil)
	if err == nil || resp == nil || resp.StatusCode != http.StatusNotFound {
		t.Fatalf("dial: %v %v", resp, err)
	}
}

func TestPublicReadEndpointsAllowAnyOrigin(t *testing.T) {
	for _, h := range []http.HandlerFunc{publicRead(handleServerList), publicRead(handleGateways)} {
		get := httptest.NewRequest("GET", "/x", nil)
		get.Header.Set("Origin", "https://example.org")
		rec := httptest.NewRecorder()
		h(rec, get)
		if rec.Code != http.StatusOK || rec.Header().Get("Access-Control-Allow-Origin") != "*" {
			t.Errorf("GET: %d, allow-origin %q", rec.Code, rec.Header().Get("Access-Control-Allow-Origin"))
		}

		pre := httptest.NewRequest("OPTIONS", "/x", nil)
		pre.Header.Set("Origin", "https://example.org")
		pre.Header.Set("Access-Control-Request-Method", "GET")
		rec = httptest.NewRecorder()
		h(rec, pre)
		if rec.Code != http.StatusNoContent || rec.Header().Get("Access-Control-Allow-Methods") != "GET, OPTIONS" {
			t.Errorf("preflight: %d %v", rec.Code, rec.Header())
		}
	}

	// Errors are readable too, so a page can say why.
	rec := httptest.NewRecorder()
	publicRead(handleMetadataQuery)(rec, httptest.NewRequest("GET", "/metadata?server=nope", nil))
	if rec.Code != http.StatusNotFound || rec.Header().Get("Access-Control-Allow-Origin") != "*" {
		t.Errorf("metadata error: %d %v", rec.Code, rec.Header())
	}
}

func TestRefusalReadableByAllowedOrigins(t *testing.T) {
	saved, savedAll := settings.allowedOrigins, settings.allowAllOrigins
	t.Cleanup(func() { settings.allowedOrigins, settings.allowAllOrigins = saved, savedAll })
	var err error
	if settings.allowedOrigins, settings.allowAllOrigins, err = parseAllowedOrigins("https://game.example"); err != nil {
		t.Fatal(err)
	}
	h := refusalReadable(func(w http.ResponseWriter, r *http.Request) { handleSignal(w, r, 0, 0) })
	for origin, want := range map[string]string{"https://game.example": "https://game.example", "https://evil.example": "", "": ""} {
		r := httptest.NewRequest("GET", "/signal?server=nope", nil)
		if origin != "" {
			r.Header.Set("Origin", origin)
		}
		rec := httptest.NewRecorder()
		h(rec, r)
		if got := rec.Header().Get("Access-Control-Allow-Origin"); rec.Code != http.StatusNotFound || got != want {
			t.Errorf("origin %q: %d, allow-origin %q, want %q", origin, rec.Code, got, want)
		}
		if rec.Header().Get("Vary") != "Origin" {
			t.Errorf("origin %q: no Vary: Origin", origin)
		}
	}
}
