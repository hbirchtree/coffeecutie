package main

import (
	"errors"
	"os"
	"path/filepath"
	"strings"
	"sync"
	"unicode"
)

// maxAnnouncementLength is in characters; the game's join screen shows two
// lines of about 48.
const maxAnnouncementLength = 500

// announcementText goes out with the server list. It is kept in a file so it
// survives a restart.
type announcementText struct {
	mu   sync.Mutex
	path string
	text string
}

var announcement announcementText

// cleanAnnouncement keeps line breaks and drops other control characters.
func cleanAnnouncement(text string) string {
	text = strings.Map(func(r rune) rune {
		if r != '\n' && unicode.IsControl(r) {
			return -1
		}
		return r
	}, strings.ToValidUTF8(text, ""))
	text = strings.TrimSpace(text)
	if runes := []rune(text); len(runes) > maxAnnouncementLength {
		text = string(runes[:maxAnnouncementLength])
	}
	return text
}

func (a *announcementText) load(path string) error {
	raw, err := os.ReadFile(path)
	if err != nil && !errors.Is(err, os.ErrNotExist) {
		return err
	}
	a.mu.Lock()
	defer a.mu.Unlock()
	a.path, a.text = path, cleanAnnouncement(string(raw))
	return nil
}

func (a *announcementText) get() string {
	a.mu.Lock()
	defer a.mu.Unlock()
	return a.text
}

// set publishes text only once it is on disk.
func (a *announcementText) set(text string) error {
	text = cleanAnnouncement(text)
	a.mu.Lock()
	defer a.mu.Unlock()
	tmp, err := os.CreateTemp(filepath.Dir(a.path), ".announcement-*")
	if err != nil {
		return err
	}
	defer os.Remove(tmp.Name())
	_, err = tmp.WriteString(text + "\n")
	if err = errors.Join(err, tmp.Close()); err != nil {
		return err
	}
	if err := os.Rename(tmp.Name(), a.path); err != nil {
		return err
	}
	a.text = text
	return nil
}
