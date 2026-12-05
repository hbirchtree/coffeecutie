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

// upgradeError is the websocket upgrader's refusal, e.g. a plain GET or a
// disallowed origin.
func upgradeError(w http.ResponseWriter, _ *http.Request, status int, reason error) {
	w.Header().Set("Sec-Websocket-Version", "13")
	writeError(w, status, reason.Error())
}

func handleNotFound(w http.ResponseWriter, _ *http.Request) {
	writeError(w, http.StatusNotFound, "not found")
}
