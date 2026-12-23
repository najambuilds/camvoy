package main

import (
	"encoding/json"
	"net/http"
	"regexp"
	"strings"
	"sync"
	"time"
)

// Hub introduces the phone and the PC window to each other.
type client struct {
	id, role, addr string
	out            chan []byte
	quit           chan struct{}
	once           sync.Once
}

func (c *client) close() { c.once.Do(func() { close(c.quit) }) }

func (c *client) push(v any) {
	b, err := json.Marshal(v)
	if err != nil {
		return
	}
	select {
	case c.out <- b:
	case <-c.quit:
	default:
		c.close() // hopelessly behind: let it reconnect
	}
}

type Hub struct {
	mu      sync.Mutex
	clients map[string]*client
}

type M map[string]any

func newHub() *Hub { return &Hub{clients: map[string]*client{}} }

func (h *Hub) cam() *client {
	for _, c := range h.clients {
		if c.role == "cam" {
			return c
		}
	}
	return nil
}

func (h *Hub) toViewers(v any) {
	h.mu.Lock()
	defer h.mu.Unlock()
	h.viewers(v)
}

func (h *Hub) viewers(v any) {
	for _, c := range h.clients {
		if c.role == "viewer" {
			c.push(v)
		}
	}
}

func (h *Hub) serve(w http.ResponseWriter, r *http.Request, id, role, addr string, hello M) {
	fl, ok := w.(http.Flusher)
	if !ok {
		http.Error(w, "no stream", 500)
		return
	}
	c := &client{id: id, role: role, addr: addr, out: make(chan []byte, 256), quit: make(chan struct{})}
	h.mu.Lock()
	if old := h.clients[id]; old != nil {
		old.close()
	}
	if role == "cam" {
		if prev := h.cam(); prev != nil && prev.id != id {
			prev.push(M{"type": "replaced"})
			delete(h.clients, prev.id)
			p := prev
			time.AfterFunc(500*time.Millisecond, p.close)
			h.viewers(M{"type": "cam-leave"})
		}
	}
	h.clients[id] = c
	if role == "cam" {
		ids := []string{}
		for _, v := range h.clients {
			if v.role == "viewer" {
				ids = append(ids, v.id)
			}
		}
		hello["viewers"] = ids
		c.push(hello)
		h.viewers(M{"type": "cam-join"})
	} else {
		cam := h.cam()
		hello["cam"] = cam != nil
		c.push(hello)
		if cam != nil {
			cam.push(M{"type": "viewer-join", "id": id})
		}
	}
	h.mu.Unlock()

	hd := w.Header()
	hd.Set("Content-Type", "text/event-stream; charset=utf-8")
	hd.Set("Cache-Control", "no-store, no-transform")
	w.WriteHeader(200)
	w.Write([]byte("retry: 1000\n\n"))
	fl.Flush()
	tick := time.NewTicker(10 * time.Second)
	defer tick.Stop()
loop:
	for {
		var err error
		select {
		case b := <-c.out:
			_, err = w.Write(append(append([]byte("data: "), b...), '\n', '\n'))
		case <-tick.C:
			_, err = w.Write([]byte(": ping\n\n"))
		case <-c.quit:
			break loop
		case <-r.Context().Done():
			break loop
		}
		if err != nil {
			break
		}
		fl.Flush()
	}
	c.close()
	h.mu.Lock()
	defer h.mu.Unlock()
	if h.clients[id] != c {
		return // a newer connection took this place
	}
	delete(h.clients, id)
	if role == "cam" {
		h.viewers(M{"type": "cam-leave"})
	} else if cam := h.cam(); cam != nil {
		cam.push(M{"type": "viewer-leave", "id": id})
	}
}

var mdnsName = regexp.MustCompile(`[0-9a-fA-F-]{36}\.local`)

// send forwards one message. Returns false when the sender is not connected.
func (h *Hub) send(raw []byte, role string) bool {
	h.mu.Lock()
	defer h.mu.Unlock()
	cam := h.cam()
	if role == "viewer" && cam != nil && cam.addr != "" {
		// The window hides this PC's address behind a random name. Give the phone the
		// real WiFi address it already uses, so connecting never waits for a name lookup.
		raw = mdnsName.ReplaceAll(raw, []byte(cam.addr))
	}
	var m map[string]json.RawMessage
	if json.Unmarshal(raw, &m) != nil {
		return false
	}
	str := func(k string) string { var s string; json.Unmarshal(m[k], &s); return s }
	from := h.clients[str("from")]
	if from == nil || from.role != role {
		return false
	}
	to := str("to")
	delete(m, "to")
	if role == "viewer" {
		if cam != nil {
			cam.push(m)
		}
	} else if to == "viewers" {
		h.viewers(m)
	} else if v := h.clients[to]; v != nil && v.role == "viewer" {
		v.push(m)
	}
	return true
}

// dropPhone ends the phone's connection, so an old link stops working at once.
func (h *Hub) dropPhone() {
	h.mu.Lock()
	defer h.mu.Unlock()
	if c := h.cam(); c != nil {
		c.push(M{"type": "reset"})
		time.AfterFunc(500*time.Millisecond, c.close)
	}
}

func (h *Hub) phoneLive() bool { h.mu.Lock(); defer h.mu.Unlock(); return h.cam() != nil }

func cleanID(s string) bool {
	if len(s) < 4 || len(s) > 40 {
		return false
	}
	return strings.Trim(s, "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-") == ""
}
