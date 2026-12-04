package main

import (
	"encoding/json"
	"net"
	"net/http/httptest"
	"os"
	"path/filepath"
	"strings"
	"testing"
	"time"

	"golang.org/x/crypto/ssh"
)

func useAnnouncement(t *testing.T) string {
	t.Helper()
	path := filepath.Join(t.TempDir(), "announcement.txt")
	if err := announcement.load(path); err != nil {
		t.Fatal(err)
	}
	t.Cleanup(func() { announcement.path, announcement.text = "", "" })
	return path
}

func TestAnnouncementSurvivesRestart(t *testing.T) {
	path := useAnnouncement(t)
	if err := announcement.set("  Servers restart at noon\nBe nice\x1b[31m\x07 \n"); err != nil {
		t.Fatal(err)
	}
	const want = "Servers restart at noon\nBe nice[31m"
	var restarted announcementText
	if err := restarted.load(path); err != nil || restarted.get() != want || announcement.get() != want {
		t.Fatalf("got %q, %v", restarted.get(), err)
	}
	if err := announcement.set(strings.Repeat("ø", maxAnnouncementLength+5)); err != nil {
		t.Fatal(err)
	}
	if n := len([]rune(announcement.get())); n != maxAnnouncementLength {
		t.Fatalf("%d characters", n)
	}
}

func TestAnnouncementKeptWhenNotSaved(t *testing.T) {
	path := useAnnouncement(t)
	announcement.set("old")
	os.RemoveAll(filepath.Dir(path))
	if err := announcement.set("new"); err == nil || announcement.get() != "old" {
		t.Fatalf("%v, %q", err, announcement.get())
	}
}

func TestServerListCarriesAnnouncement(t *testing.T) {
	useAnnouncement(t)
	announcement.set("hello")
	rec := httptest.NewRecorder()
	handleServerList(rec, httptest.NewRequest("GET", "/server-list", nil))
	var list map[string]any
	if err := json.Unmarshal(rec.Body.Bytes(), &list); err != nil || list["announcement"] != "hello" {
		t.Fatalf("%s %v", rec.Body, err)
	}
}

func TestAdminLogin(t *testing.T) {
	dir := t.TempDir()
	admin, stranger := newTestKey(t), newTestKey(t)
	spk, _ := ssh.NewPublicKey(pubOf(admin))
	keys := filepath.Join(dir, "authorized_keys")
	os.WriteFile(keys, ssh.MarshalAuthorizedKey(spk), 0o600)

	serve := func(authorizedKeys string) (string, *app) {
		a := newApp(adminInterfaceOpts{host: "127.0.0.1", port: "0", privateKey: filepath.Join(dir, "host"), authorizedKeys: authorizedKeys}, adminInterfaceModel{})
		l, err := net.Listen("tcp", "127.0.0.1:0")
		if err != nil {
			t.Fatal(err)
		}
		go a.Serve(l)
		t.Cleanup(func() { a.Close() })
		return l.Addr().String(), a
	}
	login := func(addr string, auth ...ssh.AuthMethod) error {
		c, err := ssh.Dial("tcp", addr, &ssh.ClientConfig{
			User: "admin", Auth: auth, HostKeyCallback: ssh.InsecureIgnoreHostKey(), Timeout: 5 * time.Second,
		})
		if err == nil {
			c.Close()
		}
		return err
	}
	adminKey, _ := ssh.NewSignerFromKey(admin)
	strangerKey, _ := ssh.NewSignerFromKey(stranger)

	addr, a := serve(keys)
	if err := login(addr, ssh.PublicKeys(adminKey)); err != nil || !a.canEdit {
		t.Errorf("listed key: %v, can edit %v", err, a.canEdit)
	}
	if login(addr, ssh.PublicKeys(strangerKey)) == nil {
		t.Error("unlisted key got in")
	}
	if login(addr) == nil || login(addr, ssh.Password("x")) == nil {
		t.Error("got in without a key")
	}
	if addr, a := serve(""); login(addr) != nil || a.canEdit {
		t.Error("open interface should let anyone look and nobody edit")
	}
}
