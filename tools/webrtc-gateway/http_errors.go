package main

import (
	"encoding/json"
	"net/http"
)

// writeError answers a request with {"message": ...}. http.Error would label
// the body text/plain.
func writeError(w http.ResponseWriter, status int, message string) {
	body, _ := json.Marshal(struct {
		Message string `json:"message"`
	}{message})
	w.Header().Set("Content-Type", "application/json")
	w.Header().Set("X-Content-Type-Options", "nosniff")
	w.WriteHeader(status)
	w.Write(body)
}

// writeElsewhere sends a join to the gateway the server is registered at.
func writeElsewhere(w http.ResponseWriter, gateway string) {
	body, _ := json.Marshal(struct {
		Message string `json:"message"`
		Gateway string `json:"gateway"`
	}{"the server is on another gateway", gateway})
	w.Header().Set("Content-Type", "application/json")
	w.Header().Set("X-Content-Type-Options", "nosniff")
	w.WriteHeader(http.StatusMisdirectedRequest)
	w.Write(body)
}

// publicRead lets pages on any origin read a public, read-only endpoint. No
// credentials are involved, so * is safe; the websockets keep their own
// origin check.
func publicRead(h http.HandlerFunc) http.HandlerFunc {
	return func(w http.ResponseWriter, r *http.Request) {
		w.Header().Set("Access-Control-Allow-Origin", "*")
		w.Header().Set("Access-Control-Expose-Headers", "X-Metadata-Received-At")
		if r.Method == http.MethodOptions {
			w.Header().Set("Access-Control-Allow-Methods", "GET, OPTIONS")
			w.Header().Set("Access-Control-Max-Age", "86400")
			w.WriteHeader(http.StatusNoContent)
			return
		}
		h(w, r)
	}
}

// refusalReadable lets a page that may open the websocket read why it was
// refused: browsers hide that from the socket, so the page asks again over
// plain HTTP.
func refusalReadable(h http.HandlerFunc) http.HandlerFunc {
	return func(w http.ResponseWriter, r *http.Request) {
		w.Header().Add("Vary", "Origin")
		if origin := r.Header.Get("Origin"); origin != "" && checkOrigin(r) {
			w.Header().Set("Access-Control-Allow-Origin", origin)
		}
		h(w, r)
	}
}

// upgradeError is the websocket upgrader's refusal, e.g. a plain GET or a
// disallowed origin.
func upgradeError(w http.ResponseWriter, _ *http.Request, status int, reason error) {
	w.Header().Set("Sec-Websocket-Version", "13")
	writeError(w, status, reason.Error())
}

func handleNotFound(w http.ResponseWriter, _ *http.Request) {
	writeError(w, http.StatusNotFound, "not found")
}
