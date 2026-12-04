package main

import (
	"fmt"
	"log"

	"charm.land/bubbles/v2/textarea"
	tea "charm.land/bubbletea/v2"
	"charm.land/lipgloss/v2"
)

// Announcement tab: the text players see with the server list. Read-only
// unless admins have to log in, as it reaches every player.
type announcementTab struct {
	input    textarea.Model
	editable bool
	// loaded is the published text the input started from.
	loaded string
	status string
}

func newAnnouncementTab(editable bool) announcementTab {
	input := textarea.New()
	input.Placeholder = "No announcement"
	input.ShowLineNumbers = false
	input.CharLimit = maxAnnouncementLength
	if editable {
		input.Focus()
	}
	t := announcementTab{input: input, editable: editable}
	t.reload()
	return t
}

func (t *announcementTab) reload() {
	t.loaded = announcement.get()
	t.input.SetValue(t.loaded)
}

// refresh follows changes from other sessions, unless there are edits here.
func (t *announcementTab) refresh() {
	if announcement.get() != t.loaded && t.input.Value() == t.loaded {
		t.reload()
	}
}

func (t *announcementTab) setSize(width, height int) {
	t.input.SetWidth(min(width, 100))
	t.input.SetHeight(max(3, min(10, height-6)))
}

func (t announcementTab) Update(msg tea.Msg) (announcementTab, tea.Cmd) {
	if !t.editable {
		return t, nil
	}
	if key, ok := msg.(tea.KeyPressMsg); ok {
		switch key.String() {
		case "ctrl+s":
			if err := announcement.set(t.input.Value()); err != nil {
				t.status = "not saved: " + err.Error()
				return t, nil
			}
			t.reload()
			t.status = "saved"
			log.Printf("announcement set from the admin panel: %q", t.loaded)
			return t, nil
		case "esc":
			t.reload()
			t.status = "changes discarded"
			return t, nil
		}
		t.status = ""
	}
	var cmd tea.Cmd
	t.input, cmd = t.input.Update(msg)
	return t, cmd
}

func (t announcementTab) View() string {
	faint := lipgloss.NewStyle().Faint(true)
	help := "ctrl+s: save and publish  esc: discard changes  (the game shows two lines of about 48 characters)"
	if !t.editable {
		help = "Read-only: start the gateway with -admin-authorized-keys to edit"
	}
	return fmt.Sprintf("Shown to players with the server list\n\n%s\n\n%s\n%s", t.input.View(), t.status, faint.Render(help))
}
