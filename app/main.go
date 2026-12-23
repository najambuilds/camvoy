package main

import (
	"crypto/tls"
	"fmt"
	"io"
	"log"
	"net/http"
	"os"
	"path/filepath"
)

func envOr(k, d string) string {
	if v := os.Getenv(k); v != "" {
		return v
	}
	return d
}

func main() {
	if handleArgs(os.Args[1:]) {
		return
	}
	release, first := singleInstance()
	if !first {
		return
	}
	defer release()
	if err := run(); err != nil {
		showError(err.Error())
	}
}

func run() error {
	a := &App{hub: newHub(), feed: newFeed(), recs: map[string]*recording{}}
	a.dataDir = envOr("CAMVOY_DATA", defaultDataDir())
	a.captures = envOr("CAMVOY_CAPTURES", defaultCaptures())
	for _, d := range []string{a.dataDir, a.captures} {
		if err := os.MkdirAll(d, 0o755); err != nil {
			return fmt.Errorf("Could not make the folder %s: %w", d, err)
		}
	}
	a.loadConfig()
	a.logf("start %s %s", appName, appVersion)

	hl, hp, err := listenFrom("127.0.0.1", 8080)
	if err != nil {
		return fmt.Errorf("Could not start: %w", err)
	}
	sl, sp, err := listenFrom("0.0.0.0", 8443)
	if err != nil {
		return fmt.Errorf("Could not open the phone connection: %w", err)
	}
	a.httpPort, a.httpsPort = hp, sp
	ips := []string{}
	for _, x := range a.addresses() {
		ips = append(ips, x.Address)
	}
	cert, err := ensureCert(a.dataDir, ips)
	if err != nil {
		return fmt.Errorf("Could not make the secure link: %w", err)
	}
	quiet := log.New(io.Discard, "", 0)
	a.cam = newCamera(a)
	defer a.cam.Close()
	go (&http.Server{Handler: a.handler(true), ErrorLog: quiet}).Serve(hl)
	go (&http.Server{Handler: a.handler(false), ErrorLog: quiet, TLSNextProto: map[string]func(*http.Server, *tls.Conn, http.Handler){}}).
		Serve(tls.NewListener(sl, &tls.Config{Certificates: []tls.Certificate{cert}, MinVersion: tls.VersionTLS12}))
	applyWindow(a.prefs(), false)
	stayAwake(a.hub.phoneLive)
	showWindow(fmt.Sprintf("http://localhost:%d/", hp), filepath.Join(a.dataDir, "window"), a.prefs().Theme)
	return nil
}
