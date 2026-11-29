package main

import (
	"encoding/binary"
	"sync"
	"time"

	"github.com/gorilla/websocket"
)

// Signaling sockets are pinged with control frames, which browsers and
// libdatachannel answer on their own, so the gateway knows its RTT to every
// client and server without a protocol change.

var wsPingInterval = 5 * time.Second

// startWSPing records into rtt until stop is called or a write fails. The
// pong handler runs on the connection's reader, so pongs only count while
// the handler keeps reading.
func startWSPing(conn *websocket.Conn, rtt *rttStats) (stop func()) {
	var mu sync.Mutex
	pending := map[uint64]time.Time{}
	conn.SetPongHandler(func(data string) error {
		if len(data) != 8 {
			return nil
		}
		seq := binary.BigEndian.Uint64([]byte(data))
		mu.Lock()
		sent, ok := pending[seq]
		delete(pending, seq)
		mu.Unlock()
		if ok {
			rtt.recordRTT(time.Since(sent))
		}
		return nil
	})

	done := make(chan struct{})
	go func() {
		t := time.NewTicker(wsPingInterval)
		defer t.Stop()
		var seq uint64
		payload := make([]byte, 8)
		for {
			select {
			case <-done:
				return
			case <-t.C:
			}
			seq++
			mu.Lock()
			if len(pending) >= peerMaxPendingPings {
				pending = map[uint64]time.Time{}
			}
			pending[seq] = time.Now()
			mu.Unlock()
			binary.BigEndian.PutUint64(payload, seq)
			if err := conn.WriteControl(websocket.PingMessage, payload, time.Now().Add(wsPingInterval)); err != nil {
				return
			}
		}
	}()
	var once sync.Once
	return func() { once.Do(func() { close(done) }) }
}
