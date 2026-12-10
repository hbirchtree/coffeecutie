package main

import (
	"strings"
	"testing"
)

func TestWashName(t *testing.T) {
	good := map[string]string{
		"  Hang 'em  High  ": "Hang 'em High",
		"\uff26\uff55\uff4c\uff4c \uff57\uff49\uff44\uff54\uff48": "Full width",
		"Bloodgulch 24/7 Slayer":                                  "Bloodgulch 24/7 Slayer",
		"\u00fcn\u00efc\u00f6d\u00e9":                             "\u00fcn\u00efc\u00f6d\u00e9",
		"Scunthorpe":                                              "Scunthorpe",
		"assassins only":                                          "assassins only",
	}
	for in, want := range good {
		if got, err := washName(in); err != nil || got != want {
			t.Errorf("%q: %q, %v; want %q", in, got, err, want)
		}
	}
	unusable := []string{
		"", "   ",
		"evil\u202egnp.exe", // right-to-left override
		"zero\u200bwidth",   // zero-width space
		"tab\there", "new\nline", "\x00x",
		"Za\u0301\u0302\u0303\u0304lgo",                   // marks stacked past the limit
		"Z\u0337\u0322\u031ba\u0335l\u0338g\u0337o\u0334", // zalgo
	}
	for _, in := range unusable {
		if _, err := washName(in); err != errNameUnusable {
			t.Errorf("%q: %v, want unusable", in, err)
		}
	}
	for _, in := range []string{"f u c k", "@$$h073", "Sh1t server"} {
		if _, err := washName(in); err != errNameOffensive {
			t.Errorf("%q: %v, want offensive", in, err)
		}
	}
	if got, _ := washName(strings.Repeat("ab", 40)); len([]rune(got)) != maxDisplayNameLength {
		t.Errorf("long name kept %d characters", len([]rune(got)))
	}
}

func TestListingCarriesWashedName(t *testing.T) {
	key := pubOf(newTestKey(t))
	for raw, want := range map[string]string{
		`{"server_name":"  Friday  Night "}`: "Friday Night",
		`{"server_name":"evil\u202egnp"}`:    "",
		`{"server_name":"f u c k"}`:          "",
		`{"map":"bloodgulch"}`:               "",
	} {
		if got := makeListing("s", key, newServerMetadata([]byte(raw), "[test]")).DisplayName; got != want {
			t.Errorf("%s: %q, want %q", raw, got, want)
		}
	}
}

func TestRegistrationRefusesOffensiveServerID(t *testing.T) {
	_, _, keyB64 := testKey(t)
	for _, id := range []string{"f-u-c-k", "evil\u202eid"} {
		if _, _, err := beginRegistration(nil, signalMessage{Type: "register", ServerID: id, PublicKey: keyB64, ServerTransports: []string{transportRelay}}, "test", "127.0.0.1"); err == nil {
			t.Errorf("%q registered", id)
		}
	}
}
