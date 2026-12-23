//go:build !windows

package main

// Stand-in used only to test the app away from Windows.

import (
	"fmt"
	"os"
	"os/signal"
	"sync"
	"time"
)

func handleArgs([]string) bool              { return false }
func singleInstance() (func(), bool)        { return func() {}, true }
func showError(s string)                    { fmt.Fprintln(os.Stderr, s) }
func defaultDataDir() string                { return "data" }
func defaultCaptures() string               { return "captures" }
func applyWindow(p Prefs, dark bool)        { fmt.Println("window", p.OnTop, p.Awake, dark) }
func pickFolder(now string) (string, error) { return os.Getenv("CAMVOY_PICK"), nil }
func openTarget(s string)                   { fmt.Println("open:", s) }
func stayAwake(func() bool)                 {}
func showWindow(url, _, _ string) {
	fmt.Println("ready", url)
	c := make(chan os.Signal, 1)
	signal.Notify(c, os.Interrupt)
	<-c
}

type fakeCam struct {
	a    *App
	mu   sync.Mutex
	on   bool
	uses []string
}

func newCamera(a *App) Camera    { return &fakeCam{a: a} }
func (c *fakeCam) Close()        {}
func (c *fakeCam) Remove() error { c.mu.Lock(); c.on, c.uses = false, nil; c.mu.Unlock(); return nil }
func (c *fakeCam) Install() error {
	c.mu.Lock()
	c.on = true
	c.mu.Unlock()
	go func() { // plays the part of a call app that opens the webcam at 720p
		time.Sleep(time.Second)
		c.mu.Lock()
		c.uses = []string{"1280x720"}
		c.mu.Unlock()
		c.a.cameraChanged()
		out := make([]byte, 1280*720*3/2)
		var seq uint64
		n, t := 0, time.Now()
		for i := 0; ; i++ {
			f, s := c.a.feed.Next(seq)
			seq = s
			if f != nil {
				render(f, c.a.view(), 1280, 720, out)
				n++
				os.WriteFile("/tmp/cb_last.nv12.tmp", out, 0o600)
				os.Rename("/tmp/cb_last.nv12.tmp", "/tmp/cb_last.nv12")
			}
			if time.Since(t) > 2*time.Second {
				fmt.Printf("call app: %.1f pictures a second\n", float64(n)/time.Since(t).Seconds())
				n, t = 0, time.Now()
			}
		}
	}()
	return nil
}
func (c *fakeCam) Status() CamStatus {
	c.mu.Lock()
	defer c.mu.Unlock()
	return CamStatus{Supported: true, Installed: c.on, Running: c.on, Uses: append([]string{}, c.uses...)}
}
