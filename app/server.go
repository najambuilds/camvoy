package main

import (
	"bytes"
	"crypto/rand"
	"crypto/subtle"
	"embed"
	"encoding/hex"
	"encoding/json"
	"errors"
	"fmt"
	"image"
	"image/draw"
	"image/png"
	"io"
	"io/fs"
	"net"
	"net/http"
	"net/url"
	"os"
	"path/filepath"
	"regexp"
	"sort"
	"strconv"
	"strings"
	"sync"
	"time"
)

//go:embed public
var publicFS embed.FS

type Config struct {
	Token    string `json:"token"`
	View     View   `json:"view"`
	Prefs    Prefs  `json:"prefs"`
	Captures string `json:"captures,omitempty"`
}

// Prefs are the settings that belong to this PC.
type Prefs struct {
	Theme     string `json:"theme"` // Auto, Light or Dark
	OnTop     bool   `json:"onTop"`
	Awake     bool   `json:"awake"`
	Sounds    bool   `json:"sounds"`
	HideBlack bool   `json:"hideBlack"`
	Grid      bool   `json:"grid"`
	RecOn     string `json:"recOn"` // phone or pc
	RecSound  bool   `json:"recSound"`
	Photo     string `json:"photo"` // jpg or png
	Timer     int    `json:"timer"`
	Months    bool   `json:"months"`
}

var defaultView = View{Fill: true}
var defaultPrefs = Prefs{Theme: "Auto", Awake: true, Sounds: true, RecOn: "phone", RecSound: true, Photo: "jpg"}

func (p Prefs) valid() bool {
	return (p.Theme == "Auto" || p.Theme == "Light" || p.Theme == "Dark") && (p.RecOn == "phone" || p.RecOn == "pc") &&
		(p.Photo == "jpg" || p.Photo == "png") && (p.Timer == 0 || p.Timer == 3 || p.Timer == 10)
}

type App struct {
	mu        sync.Mutex
	cfgMu     sync.Mutex // guards captures and cfg; may be taken while mu is held, never the other way round
	dataDir   string
	captures  string
	cfg       Config
	hub       *Hub
	feed      *Feed
	cam       Camera
	httpPort  int
	httpsPort int
	recs      map[string]*recording
	cover     chan struct{} // running while the test picture or the hidden card is shown
	testOn    bool
	hideOn    bool
	cardOnce  sync.Once
	card      *Frame
	black     *Frame
	pool      sync.Pool
	lastFrame int
	logMu     sync.Mutex
}

// Camera is the Windows webcam side; other systems get a stand-in for testing.
type Camera interface {
	Status() CamStatus
	Install() error
	Remove() error
	Close()
}

type CamStatus struct {
	Supported bool     `json:"supported"` // Windows 10 or 11
	Installed bool     `json:"installed"` // approved once by the user
	Running   bool     `json:"running"`   // visible to call apps now
	Error     string   `json:"error"`
	Uses      []string `json:"uses"` // sizes being read right now
}

type recording struct {
	name  string
	f     *os.File
	n     int64
	timer *time.Timer
	mu    sync.Mutex
}

func (a *App) loadConfig() {
	b, _ := os.ReadFile(filepath.Join(a.dataDir, "config.json"))
	a.cfg.Prefs, a.cfg.View = defaultPrefs, defaultView
	json.Unmarshal(b, &a.cfg)
	if !a.cfg.Prefs.valid() {
		a.cfg.Prefs = defaultPrefs
	}
	if !a.cfg.View.valid() {
		a.cfg.View = defaultView
	}
	if st, err := os.Stat(a.cfg.Captures); a.cfg.Captures != "" && err == nil && st.IsDir() {
		a.captures = a.cfg.Captures
	}
	if len(a.cfg.Token) < 32 {
		a.newToken()
	}
}

func (a *App) newToken() {
	k := make([]byte, 16)
	if _, err := rand.Read(k); err != nil {
		panic(err)
	}
	a.cfg.Token = hex.EncodeToString(k)
	a.saveConfig()
}

func (a *App) token() string  { a.cfgMu.Lock(); defer a.cfgMu.Unlock(); return a.cfg.Token }
func (a *App) prefs() Prefs   { a.cfgMu.Lock(); defer a.cfgMu.Unlock(); return a.cfg.Prefs }
func (a *App) folder() string { a.cfgMu.Lock(); defer a.cfgMu.Unlock(); return a.captures }

func (a *App) saveConfig() {
	b, _ := json.MarshalIndent(a.cfg, "", "  ")
	os.WriteFile(filepath.Join(a.dataDir, "config.json"), b, 0o600)
}

func (a *App) view() View { a.cfgMu.Lock(); defer a.cfgMu.Unlock(); return a.cfg.View }

func (a *App) logf(format string, v ...any) {
	a.logMu.Lock()
	defer a.logMu.Unlock()
	p := filepath.Join(a.dataDir, "camvoy.log")
	if st, err := os.Stat(p); err == nil && st.Size() > 1<<20 {
		os.Rename(p, p+".old")
	}
	f, err := os.OpenFile(p, os.O_APPEND|os.O_CREATE|os.O_WRONLY, 0o600)
	if err != nil {
		return
	}
	defer f.Close()
	fmt.Fprintf(f, time.Now().Format("2006-01-02 15:04:05 ")+format+"\n", v...)
}

func (a *App) cameraChanged() { a.hub.toViewers(M{"type": "camera", "camera": a.cam.Status()}) }

/* ---------------------------------------------------------------- addresses */

type address struct {
	Name    string `json:"name"`
	Address string `json:"address"`
	URL     string `json:"url"`
}

func (a *App) addresses() []address {
	primary := ""
	if c, err := net.Dial("udp4", "8.8.8.8:53"); err == nil { // sends nothing; asks which network is in use
		primary = c.LocalAddr().(*net.UDPAddr).IP.String()
		c.Close()
	}
	out := []address{}
	ifs, _ := net.Interfaces()
	for _, i := range ifs {
		if i.Flags&net.FlagUp == 0 || i.Flags&net.FlagLoopback != 0 {
			continue
		}
		as, _ := i.Addrs()
		for _, x := range as {
			n, ok := x.(*net.IPNet)
			if !ok || n.IP.To4() == nil || n.IP.IsLinkLocalUnicast() {
				continue
			}
			ip := n.IP.String()
			out = append(out, address{i.Name, ip, fmt.Sprintf("https://%s:%d/cam?k=%s", ip, a.httpsPort, a.token())})
		}
	}
	rank := func(x address) int {
		if x.Address == primary {
			return 0
		}
		if ip := net.ParseIP(x.Address); ip.IsPrivate() {
			return 1
		}
		return 2
	}
	sort.SliceStable(out, func(i, j int) bool { return rank(out[i]) < rank(out[j]) })
	return out
}

/* -------------------------------------------------------------------- helpers */

func reply(w http.ResponseWriter, v any) {
	w.Header().Set("Content-Type", "application/json")
	w.Header().Set("Cache-Control", "no-store")
	json.NewEncoder(w).Encode(v)
}
func refuse(w http.ResponseWriter, code int, text string) { http.Error(w, text, code) }

func sameOrigin(r *http.Request) bool {
	o := r.Header.Get("Origin")
	if o == "" {
		return true
	}
	u, err := url.Parse(o)
	return err == nil && u.Host == r.Host
}

func readAll(w http.ResponseWriter, r *http.Request, limit int64) ([]byte, bool) {
	b, err := io.ReadAll(http.MaxBytesReader(w, r.Body, limit))
	if err != nil {
		refuse(w, 413, "Too large")
		return nil, false
	}
	return b, true
}

func (a *App) freeName(prefix, ext string) string {
	base := prefix + "-" + time.Now().Format("2006-01-02_15-04-05")
	if a.prefs().Months {
		month := time.Now().Format("2006-01")
		if os.MkdirAll(filepath.Join(a.folder(), month), 0o755) == nil {
			base = month + "/" + base
		}
	}
	name := base + "." + ext
	for i := 2; ; i++ {
		if _, err := os.Stat(filepath.Join(a.folder(), name)); errors.Is(err, fs.ErrNotExist) {
			return name
		}
		name = fmt.Sprintf("%s-%d.%s", base, i, ext)
	}
}

var mediaExt = map[string]string{".jpg": "photo", ".png": "photo", ".mp4": "video", ".webm": "video"}

// A plain file name, or one inside a month folder such as 2026-12.
var monthDir = regexp.MustCompile(`^\d{4}-\d{2}$`)
var captureName = regexp.MustCompile(`^(\d{4}-\d{2}/)?[^/\\:*?"<>|]{1,120}$`)

func (a *App) capturePath(name string) string {
	if !captureName.MatchString(name) || strings.Contains(name, "..") || mediaExt[strings.ToLower(filepath.Ext(name))] == "" {
		return ""
	}
	return filepath.Join(a.folder(), filepath.FromSlash(name))
}

/* ------------------------------------------------------------------ the server */

func (a *App) handler(local bool) http.Handler {
	return http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		p, q := r.URL.Path, r.URL.Query()
		w.Header().Set("X-Content-Type-Options", "nosniff")
		w.Header().Set("Referrer-Policy", "no-referrer")
		if local { // only pages opened on this PC itself
			host, _, err := net.SplitHostPort(r.Host)
			if err != nil {
				host = r.Host
			}
			if host != "localhost" && host != "127.0.0.1" {
				refuse(w, 403, "Forbidden")
				return
			}
		}
		get := r.Method == "GET" || r.Method == "HEAD"
		if !get && (r.Method != "POST" || !sameOrigin(r)) {
			refuse(w, 403, "Forbidden")
			return
		}
		if strings.HasPrefix(p, "/api/") {
			if !local && subtle.ConstantTimeCompare([]byte(q.Get("k")), []byte(a.token())) != 1 {
				refuse(w, 401, "Wrong or missing key. Scan the QR code on the PC again.")
				return
			}
			if a.sharedAPI(w, r, p, q, local) {
				return
			}
			if !local {
				refuse(w, 403, "Forbidden")
				return
			}
			a.localAPI(w, r, p, q)
			return
		}
		if !get {
			refuse(w, 405, "Method not allowed")
			return
		}
		if strings.HasPrefix(p, "/captures/") {
			f := a.capturePath(strings.TrimPrefix(p, "/captures/"))
			if !local || f == "" {
				refuse(w, 404, "Not found")
				return
			}
			http.ServeFile(w, r, f)
			return
		}
		name := strings.TrimPrefix(p, "/")
		if name == "" {
			name = "index.html"
		}
		if !local && (name == "index.html" || name == "cam") {
			name = "cam.html"
		}
		if !local && !phoneFiles[name] {
			refuse(w, 404, "Not found")
			return
		}
		b, err := publicFS.ReadFile("public/" + name)
		if err != nil {
			refuse(w, 404, "Not found")
			return
		}
		w.Header().Set("Cache-Control", "no-store")
		http.ServeContent(w, r, name, time.Time{}, bytes.NewReader(b))
	})
}

// The phone may fetch only these.
var phoneFiles = map[string]bool{"cam.html": true, "cam.js": true, "common.js": true, "onest.woff2": true, "najam.jpg": true, "icon-180.png": true}

// sharedAPI is what the phone may use too.
func (a *App) sharedAPI(w http.ResponseWriter, r *http.Request, p string, q url.Values, local bool) bool {
	role := "cam"
	if local {
		role = "viewer"
	}
	switch {
	case p == "/api/events" && r.Method == "GET":
		id := q.Get("id")
		if !cleanID(id) {
			refuse(w, 400, "Bad id")
			return true
		}
		addr := ""
		if la, ok := r.Context().Value(http.LocalAddrContextKey).(net.Addr); ok {
			addr, _, _ = net.SplitHostPort(la.String())
		}
		host, _ := os.Hostname()
		hello := M{"type": "hello", "settings": a.view(), "pc": host}
		if local {
			a.mu.Lock()
			hello["test"], hello["hide"], hello["prefs"], hello["folder"] = a.testOn, a.hideOn, a.prefs(), a.folder()
			a.mu.Unlock()
			hello["camera"] = a.cam.Status()
		}
		a.hub.serve(w, r, id, role, addr, hello)
	case p == "/api/send" && r.Method == "POST":
		if b, ok := readAll(w, r, 512<<10); ok {
			if a.hub.send(b, role) {
				reply(w, M{"ok": true})
			} else {
				refuse(w, 409, "Not connected")
			}
		}
	case p == "/api/pc": // the name shown on the phone's first screen
		host, _ := os.Hostname()
		reply(w, M{"name": host})
	case p == "/api/photo" && r.Method == "POST":
		b, ok := readAll(w, r, 64<<20)
		if !ok {
			return true
		}
		ext := ""
		if bytes.HasPrefix(b, []byte{0xff, 0xd8}) {
			ext = "jpg"
		} else if bytes.HasPrefix(b, []byte("\x89PNG")) {
			ext = "png"
		} else {
			refuse(w, 400, "Not an image")
			return true
		}
		name := a.freeName("photo", ext)
		if err := os.WriteFile(filepath.Join(a.folder(), name), b, 0o644); err != nil {
			refuse(w, 500, "Could not save")
			return true
		}
		a.hub.toViewers(M{"type": "capture", "kind": "photo", "name": name, "size": len(b)})
		reply(w, M{"ok": true, "name": name})
	case p == "/api/rec" && r.Method == "POST":
		a.record(w, r, q)
	default:
		return false
	}
	return true
}

func (a *App) record(w http.ResponseWriter, r *http.Request, q url.Values) {
	id, ext, last := q.Get("id"), q.Get("ext"), q.Get("last") == "1"
	if !cleanID(id) || ext != "mp4" && ext != "webm" {
		refuse(w, 400, "Bad request")
		return
	}
	b, ok := readAll(w, r, 256<<20)
	if !ok {
		return
	}
	a.mu.Lock()
	rec := a.recs[id]
	if rec == nil {
		if last && len(b) == 0 || len(a.recs) >= 4 {
			a.mu.Unlock()
			reply(w, M{"ok": true})
			return
		}
		name := a.freeName("video", ext)
		f, err := os.Create(filepath.Join(a.folder(), name))
		if err != nil {
			a.mu.Unlock()
			refuse(w, 500, "Could not save")
			return
		}
		rec = &recording{name: name, f: f}
		rec.timer = time.AfterFunc(time.Minute, func() { a.finish(id) })
		a.recs[id] = rec
	}
	a.mu.Unlock()
	rec.mu.Lock()
	n, err := rec.f.Write(b)
	rec.n += int64(n)
	rec.mu.Unlock()
	if err != nil {
		refuse(w, 500, "Could not save")
		return
	}
	if last {
		a.finish(id)
	} else {
		rec.timer.Reset(time.Minute) // if the phone vanishes, the file still gets closed
	}
	reply(w, M{"ok": true, "name": rec.name})
}

func (a *App) finish(id string) {
	a.mu.Lock()
	rec := a.recs[id]
	delete(a.recs, id)
	a.mu.Unlock()
	if rec == nil {
		return
	}
	rec.timer.Stop()
	rec.mu.Lock()
	rec.f.Close()
	n := rec.n
	rec.mu.Unlock()
	if n == 0 {
		os.Remove(rec.f.Name())
		return
	}
	a.hub.toViewers(M{"type": "capture", "kind": "video", "name": rec.name, "size": n})
}

var okLinks = map[string]string{
	"website":  "https://www.najamulsaqib.com/",
	"linkedin": "https://www.linkedin.com/in/najamulsaqibawan/",
	"email":    "mailto:najamulsaqibawan@gmail.com?subject=Hello%20from%20Camvoy",
	"project":  "mailto:najamulsaqibawan@gmail.com?subject=Project%20enquiry%20(from%20Camvoy)",
	"privacy":  "https://www.najamulsaqib.com/camvoy/privacy.html",
	"camera":   "ms-settings:privacy-webcam",
}

func (a *App) localAPI(w http.ResponseWriter, r *http.Request, p string, q url.Values) {
	post := r.Method == "POST"
	switch {
	case p == "/api/frame" && post:
		a.frame(w, r, q)
	case p == "/api/info":
		reply(w, M{"urls": a.addresses(), "dir": a.folder(), "version": appVersion})
	case p == "/api/captures":
		a.mu.Lock()
		busy := map[string]bool{}
		for _, x := range a.recs {
			busy[x.name] = true
		}
		a.mu.Unlock()
		type item struct {
			Name string `json:"name"`
			Size int64  `json:"size"`
			Time int64  `json:"time"`
			Kind string `json:"kind"`
		}
		items := []item{}
		dir := a.folder()
		add := func(sub string) {
			es, _ := os.ReadDir(filepath.Join(dir, sub))
			for _, e := range es {
				name := sub + e.Name()
				if sub == "" && e.IsDir() && monthDir.MatchString(e.Name()) {
					continue
				}
				kind := mediaExt[strings.ToLower(filepath.Ext(e.Name()))]
				if in, err := e.Info(); err == nil && kind != "" && !busy[name] && in.Mode().IsRegular() {
					items = append(items, item{name, in.Size(), in.ModTime().UnixMilli(), kind})
				}
			}
		}
		add("")
		es, _ := os.ReadDir(dir)
		for _, e := range es {
			if e.IsDir() && monthDir.MatchString(e.Name()) {
				add(e.Name() + "/")
			}
		}
		sort.Slice(items, func(i, j int) bool { return items[i].Time > items[j].Time })
		reply(w, M{"items": items[:min(len(items), 200)]})
	case p == "/api/settings" && post:
		b, ok := readAll(w, r, 4096)
		if !ok {
			return
		}
		a.cfgMu.Lock()
		v := a.cfg.View
		if json.Unmarshal(b, &v) == nil && v.valid() {
			a.cfg.View = v
			a.saveConfig()
		}
		v = a.cfg.View
		a.cfgMu.Unlock()
		a.hub.toViewers(M{"type": "settings", "settings": v})
		reply(w, v)
	case p == "/api/prefs" && post:
		b, ok := readAll(w, r, 4096)
		if !ok {
			return
		}
		a.cfgMu.Lock()
		v := a.cfg.Prefs
		if json.Unmarshal(b, &v) == nil && v.valid() {
			a.cfg.Prefs = v
			a.saveConfig()
		}
		v = a.cfg.Prefs
		a.cfgMu.Unlock()
		applyWindow(v, q.Get("dark") == "1")
		reply(w, v)
	case p == "/api/hide" && post:
		a.setCover("hide", q.Get("on") == "1")
		reply(w, M{"ok": true})
	case p == "/api/reset-settings" && post:
		a.cfgMu.Lock()
		a.cfg.Prefs, a.cfg.View = defaultPrefs, defaultView
		a.saveConfig()
		a.cfgMu.Unlock()
		reply(w, M{"prefs": defaultPrefs, "settings": defaultView})
	case p == "/api/new-link" && post:
		a.cfgMu.Lock()
		a.newToken()
		a.cfgMu.Unlock()
		a.hub.dropPhone()
		reply(w, M{"urls": a.addresses()})
	case p == "/api/pick-folder" && post:
		dir, err := pickFolder(a.folder())
		if err != nil {
			reply(w, M{"error": err.Error()})
			return
		}
		if dir != "" {
			probe := filepath.Join(dir, ".camvoy-test")
			if err := os.WriteFile(probe, nil, 0o600); err != nil {
				reply(w, M{"error": "Camvoy cannot save in that folder. Choose another one."})
				return
			}
			os.Remove(probe)
			a.cfgMu.Lock()
			a.captures, a.cfg.Captures = dir, dir
			a.saveConfig()
			a.cfgMu.Unlock()
		}
		reply(w, M{"folder": a.folder()})
	case p == "/api/camera":
		reply(w, a.cam.Status())
	case (p == "/api/camera/install" || p == "/api/camera/remove") && post:
		var err error
		if strings.HasSuffix(p, "install") {
			err = a.cam.Install()
		} else {
			err = a.cam.Remove()
		}
		out := M{"camera": a.cam.Status()}
		if err != nil {
			a.logf("webcam %s: %v", filepath.Base(p), err)
			out["error"] = err.Error()
		}
		a.cameraChanged()
		reply(w, out)
	case p == "/api/webcam-picture" && post:
		name, err := a.saveWebcamPicture()
		if err != nil {
			a.logf("webcam picture: %v", err)
			reply(w, M{"error": err.Error()})
			return
		}
		a.logf("webcam picture saved")
		reply(w, M{"name": name})
	case p == "/api/test-picture" && post:
		a.setCover("test", q.Get("on") == "1")
		reply(w, M{"ok": true})
	case p == "/api/log" && post:
		if b, ok := readAll(w, r, 4096); ok {
			line := strings.Map(func(c rune) rune {
				if c < 32 {
					return ' '
				}
				return c
			}, string(b))
			a.logf("quality %s", line)
			reply(w, M{"ok": true})
		}
	case p == "/api/report":
		b, _ := os.ReadFile(filepath.Join(a.dataDir, "camvoy.log"))
		if len(b) > 60000 {
			b = b[len(b)-60000:]
		}
		s, _ := json.Marshal(a.cam.Status())
		reply(w, M{"text": fmt.Sprintf("%s %s\nWebcam: %s\n\n%s", appName, appVersion, s, b)})
	case p == "/api/open" && post:
		target := okLinks[q.Get("link")]
		if q.Get("link") == "folder" {
			target = a.folder()
		} else if q.Get("link") == "log" {
			target = filepath.Join(a.dataDir, "camvoy.log")
		} else if n := q.Get("file"); n != "" {
			target = a.capturePath(n)
			if _, err := os.Stat(target); err != nil {
				target = ""
			}
		}
		if target == "" {
			refuse(w, 404, "Not found")
			return
		}
		openTarget(target)
		reply(w, M{"ok": true})
	default:
		refuse(w, 404, "Not found")
	}
}

// frame receives one raw picture from the app window while a call app is watching.
func (a *App) frame(w http.ResponseWriter, r *http.Request, q url.Values) {
	n := r.ContentLength
	if n <= 0 || n > 64<<20 {
		refuse(w, 400, "Bad size")
		return
	}
	buf, _ := a.pool.Get().([]byte)
	if int64(cap(buf)) < n {
		buf = make([]byte, n)
	}
	buf = buf[:n]
	defer a.pool.Put(buf)
	if _, err := io.ReadFull(r.Body, buf); err != nil {
		return
	}
	num := func(s string) int {
		v, err := strconv.Atoi(s)
		if err != nil {
			return -1
		}
		return v
	}
	var pl []plane
	l := strings.Split(q.Get("l"), ",")
	for i := 0; i+1 < len(l) && i < 8; i += 2 {
		pl = append(pl, plane{num(l[i]), num(l[i+1])})
	}
	f, err := decodeFrame(buf, q.Get("f"), num(q.Get("w")), num(q.Get("h")), pl, q.Get("full") == "1")
	if err != nil {
		refuse(w, 400, "Bad picture")
		return
	}
	n64 := num(q.Get("n"))
	a.mu.Lock()
	// Two pictures can arrive at once; never show an older one after a newer one.
	ok := a.cover == nil && (n64 > a.lastFrame || a.lastFrame-n64 > 100)
	if ok {
		a.lastFrame = n64
		a.feed.Publish(f)
	}
	a.mu.Unlock()
	w.WriteHeader(204)
}

// saveWebcamPicture stores the very picture the call app is given, made by the same code.
func (a *App) saveWebcamPicture() (string, error) {
	uses := a.cam.Status().Uses
	f := a.feed.Latest()
	a.mu.Lock()
	covered := a.cover != nil
	a.mu.Unlock()
	if covered {
		return "", errors.New("Turn off the test picture and Hide me first.")
	}
	if len(uses) == 0 || f == nil {
		return "", errors.New("Open the webcam in a call app first.")
	}
	wd, ht := 0, 0
	if _, err := fmt.Sscanf(uses[0], "%dx%d", &wd, &ht); err != nil {
		return "", err
	}
	out := make([]byte, wd*ht*3/2)
	render(f, a.view(), wd, ht, out)
	name := "webcam-" + time.Now().Format("2006-01-02_15-04-05") + ".png"
	file, err := os.Create(filepath.Join(a.folder(), name))
	if err != nil {
		return "", err
	}
	defer file.Close()
	return name, png.Encode(file, nv12Image(out, wd, ht))
}

// setCover puts the test picture or the "hidden" card in the call instead of the phone picture.
func (a *App) setCover(what string, on bool) {
	a.mu.Lock()
	if what == "test" {
		a.testOn = on
	} else {
		a.hideOn = on
	}
	need := a.testOn || a.hideOn
	start := need && a.cover == nil
	if start {
		a.cover = make(chan struct{})
	} else if !need && a.cover != nil {
		close(a.cover)
		a.cover = nil
	}
	stop, test, hide := a.cover, a.testOn, a.hideOn
	a.mu.Unlock()
	a.hub.toViewers(M{"type": "cover", "test": test, "hide": hide})
	if !start {
		return
	}
	go func() {
		t := time.NewTicker(time.Second / 30)
		defer t.Stop()
		tests := 0
		for n := 0; ; n++ {
			select {
			case <-stop:
				return
			case <-t.C:
			}
			a.mu.Lock()
			test, hide := a.testOn, a.hideOn
			black := a.prefs().HideBlack
			a.mu.Unlock()
			if hide {
				if n%8 == 0 {
					a.feed.Publish(a.hiddenPicture(black))
				}
			} else if test {
				if tests++; tests > 60*30 { // never leave a call stuck on the colour bars
					a.setCover("test", false)
					continue
				}
				if len(a.cam.Status().Uses) > 0 || n%30 == 0 {
					a.feed.Publish(testPicture(n))
				}
			}
		}
	}()
}

func (a *App) hiddenPicture(black bool) *Frame {
	a.cardOnce.Do(func() {
		b, _ := publicFS.ReadFile("public/hidden.png")
		im, err := png.Decode(bytes.NewReader(b))
		f := newFrame(1280, 720)
		if err == nil && im.Bounds().Dx() == 1280 && im.Bounds().Dy() == 720 {
			m := image.NewRGBA(im.Bounds())
			draw.Draw(m, m.Bounds(), im, im.Bounds().Min, draw.Src)
			if x, err := decodeFrame(m.Pix, "RGBA", 1280, 720, []plane{{0, m.Stride}}, true); err == nil {
				f = x
			}
		}
		f.Ready = true
		a.card = f
		k := newFrame(1280, 720)
		for i := range k.Y {
			k.Y[i] = 16
		}
		for i := range k.UV {
			k.UV[i] = 128
		}
		k.Ready = true
		a.black = k
	})
	if black {
		return a.black
	}
	return a.card
}

func listenFrom(host string, port int) (net.Listener, int, error) {
	var err error
	for p := port; p < port+20; p++ {
		var l net.Listener
		if l, err = net.Listen("tcp4", fmt.Sprintf("%s:%d", host, p)); err == nil {
			return l, p, nil
		}
	}
	return nil, 0, err
}
