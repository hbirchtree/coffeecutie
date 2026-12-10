package main

import (
	"encoding/json"
	"errors"
	"log"
	"time"
	"unicode"
	"unicode/utf8"

	goaway "github.com/TwiN/go-away"
	"golang.org/x/text/secure/precis"
)

// Names players see in the server list: server IDs, and the server_name a
// server puts in its metadata. The metadata is signed, so a name the gateway
// won't show is left out of display_name rather than changed in place.

const (
	maxDisplayNameLength = 32
	maxCombiningRun      = 2
)

var (
	errNameUnusable  = errors.New("the name has characters that can't be shown")
	errNameOffensive = errors.New("the name is offensive")
	nameProfanity    = goaway.NewProfanityDetector()
)

// washName normalises a name for display (RFC 8266 nickname rules: no
// control or invisible characters, NFKC, collapsed spaces) and refuses one
// that is offensive or piles up combining marks.
func washName(raw string) (string, error) {
	name, err := precis.Nickname.String(raw)
	if err != nil || name == "" {
		return "", errNameUnusable
	}
	run := 0
	for _, r := range name {
		if !unicode.Is(unicode.Mn, r) {
			run = 0
		} else if run++; run > maxCombiningRun {
			return "", errNameUnusable
		}
	}
	if nameProfanity.IsProfane(name) {
		return "", errNameOffensive
	}
	if utf8.RuneCountInString(name) > maxDisplayNameLength {
		name = string([]rune(name)[:maxDisplayNameLength])
	}
	return name, nil
}

// displayNameOf is the washed server_name of a metadata payload, or "".
func displayNameOf(raw []byte) (string, error) {
	var fields struct {
		ServerName string `json:"server_name"`
	}
	if json.Unmarshal(raw, &fields) != nil || fields.ServerName == "" {
		return "", nil
	}
	return washName(fields.ServerName)
}

// newServerMetadata keeps a payload with its washed display name.
func newServerMetadata(raw []byte, tag string) *serverMetadata {
	name, err := displayNameOf(raw)
	if err != nil {
		log.Printf("%s server_name not shown: %v", tag, err)
	}
	return &serverMetadata{raw: raw, receivedAt: time.Now(), displayName: name}
}
