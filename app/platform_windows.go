//go:build windows

package main

import (
	"bytes"
	"encoding/binary"
	"errors"
	"fmt"
	"os"
	"path/filepath"
	"runtime"
	"strings"
	"sync"
	"sync/atomic"
	"syscall"
	"time"
	"unsafe"

	webview "github.com/jchv/go-webview2"
	"github.com/jchv/go-webview2/webviewloader"
	"golang.org/x/sys/windows"
	"golang.org/x/sys/windows/registry"
)

const (
	cameraCLSID = "{7BCB582B-DD48-4AB8-9030-FE5692EE6010}"
	cameraKey   = `Software\Classes\CLSID\` + cameraCLSID + `\InprocServer32`
	cameraDLL   = "CamvoyCamera.dll"

	// Windows 10: an older webcam system, which each call app loads by itself (64-bit and 32-bit).
	oldCLSID = "{2F0B5C1E-6D43-4B0A-9C57-3A81E46B90D2}"
	oldKey   = `Software\Classes\CLSID\` + oldCLSID + `\InprocServer32`
	oldDLL   = "CamvoyCamera10.dll"
	oldDLL32 = "CamvoyCamera10x86.dll"

	pipeName   = `\\.\pipe\Camvoy.Camera.v1`
	reqMagic   = 0x51524243
	frameMagic = 0x52464243
)

var (
	user32   = windows.NewLazySystemDLL("user32.dll")
	shell32  = windows.NewLazySystemDLL("shell32.dll")
	kernel32 = windows.NewLazySystemDLL("kernel32.dll")
	dwmapi   = windows.NewLazySystemDLL("dwmapi.dll")
	mfplat   = windows.NewLazySystemDLL("mfplat.dll")
	mfsensor = windows.NewLazySystemDLL("mfsensorgroup.dll")

	procCreateVirtualCamera = mfsensor.NewProc("MFCreateVirtualCamera")
)

func w(s string) *uint16 { p, _ := windows.UTF16PtrFromString(s); return p }

/* ------------------------------------------------------------- program basics */

func knownFolder(id *windows.KNOWNFOLDERID, fallback string) string {
	if p, err := windows.KnownFolderPath(id, windows.KF_FLAG_DEFAULT); err == nil {
		return p
	}
	return filepath.Join(os.Getenv("USERPROFILE"), fallback)
}
func defaultDataDir() string {
	return filepath.Join(knownFolder(windows.FOLDERID_LocalAppData, `AppData\Local`), appName)
}
func defaultCaptures() string {
	return filepath.Join(knownFolder(windows.FOLDERID_Pictures, "Pictures"), appName)
}

func singleInstance() (func(), bool) {
	h, err := windows.CreateMutex(nil, false, w(`Local\Camvoy.App`))
	if errors.Is(err, windows.ERROR_ALREADY_EXISTS) {
		hwnd, _, _ := user32.NewProc("FindWindowW").Call(uintptr(unsafe.Pointer(w("webview"))), uintptr(unsafe.Pointer(w(appName))))
		if hwnd != 0 {
			user32.NewProc("ShowWindow").Call(hwnd, 9) // restore
			user32.NewProc("SetForegroundWindow").Call(hwnd)
		}
		return nil, false
	}
	return func() { windows.CloseHandle(h) }, true
}

func showError(text string) {
	user32.NewProc("MessageBoxW").Call(0, uintptr(unsafe.Pointer(w(text))), uintptr(unsafe.Pointer(w(appName))), 0x10)
}

func openTarget(target string) {
	windows.ShellExecute(0, w("open"), w(target), nil, nil, windows.SW_SHOWNORMAL)
}

var (
	mainWindow atomic.Uintptr
	keepAwake  atomic.Bool
	awakeOnce  sync.Once
)

func systemDark() bool {
	k, err := registry.OpenKey(registry.CURRENT_USER, `Software\Microsoft\Windows\CurrentVersion\Themes\Personalize`, registry.QUERY_VALUE)
	if err != nil {
		return false
	}
	defer k.Close()
	n, _, err := k.GetIntegerValue("AppsUseLightTheme")
	return err == nil && n == 0
}

func titleBar(hwnd uintptr, dark bool) {
	on := int32(0)
	if dark {
		on = 1
	}
	set := dwmapi.NewProc("DwmSetWindowAttribute")
	if hr, _, _ := set.Call(hwnd, 20, uintptr(unsafe.Pointer(&on)), 4); int32(hr) < 0 {
		set.Call(hwnd, 19, uintptr(unsafe.Pointer(&on)), 4) // its number before Windows 10 version 2004
	}
}

// applyWindow puts the settings that belong to Windows into effect.
func applyWindow(p Prefs, dark bool) {
	keepAwake.Store(p.Awake)
	hwnd := mainWindow.Load()
	if hwnd == 0 {
		return
	}
	titleBar(hwnd, dark)
	after := ^uintptr(1) // not on top
	if p.OnTop {
		after = ^uintptr(0)
	}
	user32.NewProc("SetWindowPos").Call(hwnd, after, 0, 0, 0, 0, 0x1|0x2|0x10) // keep size, place and focus
}

// stayAwake tells Windows every half minute that the PC is in use, only while a phone is live.
func stayAwake(live func() bool) {
	awakeOnce.Do(func() {
		go func() {
			for range time.Tick(30 * time.Second) {
				if keepAwake.Load() && live() {
					kernel32.NewProc("SetThreadExecutionState").Call(0x1 | 0x2)
				}
			}
		}()
	})
}

// pickFolder shows Windows' own "Select folder" window. An empty answer means the user cancelled.
func pickFolder(now string) (string, error) {
	runtime.LockOSThread()
	defer runtime.UnlockOSThread()
	windows.CoInitializeEx(0, windows.COINIT_APARTMENTTHREADED)
	defer windows.CoUninitialize()
	ole32 := windows.NewLazySystemDLL("ole32.dll")
	class, _ := windows.GUIDFromString("{DC1C5A9C-E88A-4DDE-A5A1-60F82A20AEF7}")
	iface, _ := windows.GUIDFromString("{D57C7288-D4AD-4768-BE02-9D969532D960}")
	itemID, _ := windows.GUIDFromString("{43826D1E-E718-42EE-BC55-A1E261C37BFE}")
	var dlg uintptr
	if r, _, _ := ole32.NewProc("CoCreateInstance").Call(uintptr(unsafe.Pointer(&class)), 0, 1, uintptr(unsafe.Pointer(&iface)), uintptr(unsafe.Pointer(&dlg))); int32(r) < 0 || dlg == 0 {
		return "", errors.New("Windows could not open the folder window.")
	}
	defer method(dlg, 2)
	var opt uint32
	method(dlg, 10, uintptr(unsafe.Pointer(&opt)))
	method(dlg, 9, uintptr(opt|0x20|0x40|0x800)) // folders only, real folders, must exist
	var start uintptr
	shell32.NewProc("SHCreateItemFromParsingName").Call(uintptr(unsafe.Pointer(w(now))), 0, uintptr(unsafe.Pointer(&itemID)), uintptr(unsafe.Pointer(&start)))
	if start != 0 {
		method(dlg, 12, start)
		defer method(start, 2)
	}
	if hr := method(dlg, 3, mainWindow.Load()); int32(hr) < 0 {
		return "", nil // cancelled
	}
	var item uintptr
	if hr := method(dlg, 20, uintptr(unsafe.Pointer(&item))); int32(hr) < 0 || item == 0 {
		return "", errors.New("Windows did not return a folder.")
	}
	defer method(item, 2)
	var name *uint16
	if hr := method(item, 5, 0x80058000, uintptr(unsafe.Pointer(&name))); int32(hr) < 0 || name == nil {
		return "", errors.New("That place cannot be used. Choose a normal folder.")
	}
	defer windows.CoTaskMemFree(unsafe.Pointer(name))
	return windows.UTF16PtrToString(name), nil
}

func showWindow(url, dataPath, theme string) {
	if os.Getenv("CAMVOY_NO_WINDOW") == "1" { // used by the automatic tests
		select {}
	}
	if v, err := webviewloader.GetInstalledVersion(); err != nil || v == "" {
		showError("Camvoy needs a free part of Windows called Microsoft Edge WebView2, and this PC does not have it yet.\n\nClick OK to open Microsoft's download page. Under \"Evergreen Bootstrapper\" click Download, run the file, then start Camvoy again.")
		openTarget("https://developer.microsoft.com/microsoft-edge/webview2/#download")
		return
	}
	runtime.LockOSThread()
	user32.NewProc("SetProcessDpiAwarenessContext").Call(^uintptr(3)) // per monitor v2
	// Keep the picture running at full speed when the window is minimised or covered by the call.
	os.Setenv("WEBVIEW2_ADDITIONAL_BROWSER_ARGUMENTS", "--disable-background-timer-throttling --disable-renderer-backgrounding --disable-backgrounding-occluded-windows --autoplay-policy=no-user-gesture-required")
	dpi, _, _ := user32.NewProc("GetDpiForSystem").Call()
	if dpi == 0 {
		dpi = 96
	}
	scale := func(v uint) uint { return v * uint(dpi) / 96 }
	v := webview.NewWithOptions(webview.WebViewOptions{
		AutoFocus: true, DataPath: dataPath,
		WindowOptions: webview.WindowOptions{Title: appName, Width: scale(1280), Height: scale(840), IconId: 1, Center: true},
	})
	if v == nil {
		showError("Camvoy could not open its window. Please restart your PC and try again.")
		return
	}
	mainWindow.Store(uintptr(v.Window()))
	titleBar(uintptr(v.Window()), theme == "Dark" || theme != "Light" && systemDark())
	v.SetSize(int(scale(1280)), int(scale(840)), webview.HintNone)
	v.SetSize(int(scale(900)), int(scale(620)), webview.HintMin)
	v.Navigate(url)
	v.Run()
}

/* ------------------------------------------------------------------ setup step */

func isPackaged() bool {
	var n uint32
	r, _, _ := kernel32.NewProc("GetCurrentPackageFullName").Call(uintptr(unsafe.Pointer(&n)), 0)
	return r == uintptr(windows.ERROR_INSUFFICIENT_BUFFER)
}

func exeDir() string {
	p, err := os.Executable()
	if err != nil {
		return "."
	}
	return filepath.Dir(p)
}

// cameraPath is where Windows' camera service will load the component from. The Store
// version uses its own protected install folder; the plain version a copy in Program Files.
func cameraPath() string {
	if isPackaged() {
		return filepath.Join(exeDir(), cameraDLL)
	}
	return filepath.Join(knownFolder(windows.FOLDERID_ProgramFiles, "."), appName, cameraDLL)
}

// oldWindows is true on Windows 10, which has no MFCreateVirtualCamera.
func oldWindows() bool {
	return windows.RtlGetVersion().BuildNumber < 22000 || procCreateVirtualCamera.Find() != nil
}

func registeredPath() string { return registryPath(cameraKey, registry.WOW64_64KEY) }

func registryPath(key string, view uint32) string {
	k, err := registry.OpenKey(registry.LOCAL_MACHINE, key, registry.QUERY_VALUE|view)
	if err != nil {
		return ""
	}
	defer k.Close()
	s, _, _ := k.GetStringValue("")
	return s
}

func sameFile(a, b string) bool {
	x, e1 := os.ReadFile(a)
	y, e2 := os.ReadFile(b)
	return e1 == nil && e2 == nil && bytes.Equal(x, y)
}

// oldInstalled checks the Windows 10 webcam. Call apps load it into themselves, and the Store
// folder is closed to them, so both files always live in Program Files.
func oldInstalled() bool {
	dir := filepath.Join(knownFolder(windows.FOLDERID_ProgramFiles, "."), appName)
	a, b := filepath.Join(dir, oldDLL), filepath.Join(dir, oldDLL32)
	return strings.EqualFold(registryPath(oldKey, registry.WOW64_64KEY), a) && strings.EqualFold(registryPath(oldKey, registry.WOW64_32KEY), b) &&
		sameFile(a, filepath.Join(exeDir(), oldDLL)) && sameFile(b, filepath.Join(exeDir(), oldDLL32))
}

func cameraInstalled() bool {
	if oldWindows() {
		return oldInstalled()
	}
	want := cameraPath()
	if !strings.EqualFold(registeredPath(), want) {
		return false
	}
	if isPackaged() {
		return true
	}
	return sameFile(want, filepath.Join(exeDir(), cameraDLL))
}

type shellExecuteInfo struct {
	size                    uint32
	mask                    uint32
	hwnd                    uintptr
	verb, file, params, dir *uint16
	show                    int32
	inst, idList            uintptr
	class                   *uint16
	keyClass                uintptr
	hotKey                  uint32
	icon                    uintptr
	process                 windows.Handle
}

// runAsAdmin shows Windows' own permission question and waits for the program to finish.
func runAsAdmin(file, params string) (uint32, error) {
	runtime.LockOSThread()
	defer runtime.UnlockOSThread()
	windows.CoInitializeEx(0, windows.COINIT_APARTMENTTHREADED)
	defer windows.CoUninitialize()
	fg, _, _ := user32.NewProc("GetForegroundWindow").Call()
	i := shellExecuteInfo{mask: 0x40 | 0x100, hwnd: fg, verb: w("runas"), file: w(file), params: w(params)} // keep process, wait for start
	i.size = uint32(unsafe.Sizeof(i))
	if r, _, err := shell32.NewProc("ShellExecuteExW").Call(uintptr(unsafe.Pointer(&i))); r == 0 {
		if errors.Is(err, windows.ERROR_CANCELLED) {
			return 0, errors.New("You chose No. The webcam needs that one permission from Windows.")
		}
		return 0, fmt.Errorf("Windows did not start the setup step: %v", err)
	}
	if i.process == 0 {
		return 0, errors.New("Windows did not start the setup step.")
	}
	defer windows.CloseHandle(i.process)
	if s, _ := windows.WaitForSingleObject(i.process, 60000); s != windows.WAIT_OBJECT_0 {
		return 0, errors.New("The setup step took too long. Please try again.")
	}
	var code uint32
	err := windows.GetExitCodeProcess(i.process, &code)
	return code, err
}

func regsvr(args string) (uint32, error) {
	sys, err := windows.GetSystemDirectory()
	if err != nil {
		return 0, err
	}
	return runAsAdmin(filepath.Join(sys, "regsvr32.exe"), args)
}

// handleArgs runs the admin half of setup for the plain (not Store) version.
func handleArgs(args []string) bool {
	if len(args) != 1 || args[0] != "--setup-camera" && args[0] != "--remove-camera" {
		return false
	}
	dst := cameraPath()
	do := func(proc string) error {
		dll, err := windows.LoadLibraryEx(dst, 0, windows.LOAD_WITH_ALTERED_SEARCH_PATH)
		if err != nil {
			return err
		}
		p, err := windows.GetProcAddress(dll, proc)
		if err != nil {
			return err
		}
		if hr, _, _ := syscall.SyscallN(p); int32(hr) < 0 {
			return fmt.Errorf("0x%08X", uint32(hr))
		}
		return nil
	}
	err := error(nil)
	if args[0] == "--setup-camera" {
		var b []byte
		if b, err = os.ReadFile(filepath.Join(exeDir(), cameraDLL)); err == nil {
			os.MkdirAll(filepath.Dir(dst), 0o755)
			if old, e := os.ReadFile(dst); e != nil || !bytes.Equal(old, b) {
				os.Remove(dst + ".old")
				os.Rename(dst, dst+".old") // works even while the camera service holds the old one
				err = os.WriteFile(dst, b, 0o755)
			}
			if err == nil {
				err = do("DllRegisterServer")
			}
		}
	} else {
		err = do("DllUnregisterServer")
		os.Rename(dst, dst+".old")
		if p, e := windows.UTF16PtrFromString(dst + ".old"); e == nil && os.Remove(dst+".old") != nil {
			windows.MoveFileEx(p, nil, windows.MOVEFILE_DELAY_UNTIL_REBOOT)
		}
		os.Remove(filepath.Dir(dst))
	}
	if err != nil {
		os.Exit(1)
	}
	return true
}

/* ------------------------------------------------------------------ the webcam */

type winCam struct {
	app       *App
	mu        sync.Mutex
	obj       uintptr // IMFVirtualCamera
	err       string
	uses      map[int]string
	next      int
	installed bool // refreshed whenever setup changes; reading it is cheap
	jobs      chan func()
}

func newCamera(a *App) Camera {
	c := &winCam{app: a, uses: map[int]string{}, jobs: make(chan func())}
	ready := make(chan struct{})
	go func() { // every camera call happens on this one thread, never on the window's
		runtime.LockOSThread()
		windows.CoInitializeEx(0, windows.COINIT_MULTITHREADED)
		if mfplat.Load() == nil {
			mfplat.NewProc("MFStartup").Call(0x00020070, 0)
		}
		close(ready)
		for f := range c.jobs {
			f()
		}
	}()
	<-ready
	go c.pipes()
	c.refresh()
	if c.supported() && c.installed {
		go func() { c.do(c.start); a.cameraChanged() }()
	}
	return c
}

func (c *winCam) refresh() {
	ok, old := cameraInstalled(), registeredPath() != "" && !oldWindows() || registryPath(oldKey, registry.WOW64_64KEY) != "" && oldWindows()
	c.mu.Lock()
	c.installed = ok
	if !ok && old {
		c.err = "Camvoy was updated or moved. Windows needs your OK once more."
	} else if !ok {
		c.err = ""
	}
	c.mu.Unlock()
}

func (c *winCam) do(f func()) {
	done := make(chan struct{})
	c.jobs <- func() { defer close(done); f() }
	<-done
}

func (c *winCam) supported() bool {
	return windows.RtlGetVersion().MajorVersion >= 10
}

// method calls a COM method by its position in the interface.
func method(obj uintptr, index int, args ...uintptr) uint32 {
	vt := *(*uintptr)(unsafe.Pointer(obj))
	fn := *(*uintptr)(unsafe.Pointer(vt + uintptr(index)*unsafe.Sizeof(uintptr(0))))
	r, _, _ := syscall.SyscallN(fn, append([]uintptr{obj}, args...)...)
	return uint32(r)
}

// IMFVirtualCamera: 3 IUnknown + 30 IMFAttributes methods come first.
const (
	vcRelease  = 2
	vcStart    = 36
	vcRemove   = 38
	vcShutdown = 43
)

func startCameraService() { // best effort; Windows normally starts it by itself
	m, err := windows.OpenSCManager(nil, nil, windows.SC_MANAGER_CONNECT)
	if err != nil {
		return
	}
	defer windows.CloseServiceHandle(m)
	if s, err := windows.OpenService(m, w("FrameServer"), windows.SERVICE_START); err == nil {
		windows.StartService(s, 0, nil)
		windows.CloseServiceHandle(s)
	}
}

func (c *winCam) start() {
	c.stop(false)
	if oldWindows() { // nothing to switch on: call apps find it by themselves
		c.mu.Lock()
		c.err = ""
		c.mu.Unlock()
		c.app.logf("webcam ready the Windows 10 way, from %s", registryPath(oldKey, registry.WOW64_64KEY))
		return
	}
	startCameraService()
	var obj uintptr
	// software camera, lives while the app runs, for this user only
	r, _, _ := procCreateVirtualCamera.Call(0, 0, 0, uintptr(unsafe.Pointer(w(cameraName))), uintptr(unsafe.Pointer(w(cameraCLSID))), 0, 0, uintptr(unsafe.Pointer(&obj)))
	hr := uint32(r)
	if int32(hr) >= 0 && obj != 0 {
		if hr = method(obj, vcStart, 0); int32(hr) < 0 {
			method(obj, vcShutdown)
			method(obj, vcRelease)
			obj = 0
		}
	}
	msg := ""
	switch {
	case int32(hr) >= 0:
	case hr == 0x80070005:
		msg = "Windows is blocking camera access. Click Camera permission, switch on \"Let desktop apps access your camera\", then try again."
	case hr == 0x80070003 || hr == 0x80070422:
		msg = "The Windows camera service is not running. Restart your PC, then try again."
	default:
		msg = fmt.Sprintf("Windows could not start the webcam (code %08X). Restart your PC and try again.", hr)
	}
	c.mu.Lock()
	c.obj, c.err = obj, msg
	c.mu.Unlock()
	c.app.logf("webcam start: %08X, from %s", hr, registeredPath())
}

func (c *winCam) stop(remove bool) {
	c.mu.Lock()
	obj := c.obj
	c.obj = 0
	c.mu.Unlock()
	if obj == 0 {
		return
	}
	if remove {
		method(obj, vcRemove)
	}
	method(obj, vcShutdown)
	method(obj, vcRelease)
}

func (c *winCam) Install() error {
	if !c.supported() {
		return errors.New("The webcam needs Windows 10 or 11.")
	}
	if !cameraInstalled() {
		var code uint32
		var err error
		if oldWindows() {
			code, err = regsvr(`/s "` + filepath.Join(exeDir(), oldDLL) + `"`)
		} else if isPackaged() {
			code, err = regsvr(`/s "` + cameraPath() + `"`)
		} else {
			exe, _ := os.Executable()
			code, err = runAsAdmin(exe, "--setup-camera")
		}
		if err != nil {
			return err
		}
		c.refresh()
		if code != 0 || !cameraInstalled() {
			return fmt.Errorf("Windows did not finish the webcam setup (code %d). Please try again.", code)
		}
	}
	c.do(c.start)
	if s := c.Status(); s.Error != "" {
		return errors.New(s.Error)
	}
	return nil
}

func (c *winCam) Remove() error {
	c.do(func() { c.stop(true) })
	var code uint32
	var err error
	if registryPath(oldKey, registry.WOW64_64KEY) != "" { // also after an upgrade from Windows 10 to 11
		code, err = regsvr(`/s /u "` + filepath.Join(exeDir(), oldDLL) + `"`)
		if err == nil && registryPath(oldKey, registry.WOW64_64KEY) != "" {
			err = fmt.Errorf("Windows did not remove the webcam (code %d). Please try again.", code)
		}
		if err != nil {
			c.refresh()
			return err
		}
	}
	if registeredPath() == "" {
		c.refresh()
		return nil
	}
	if isPackaged() {
		code, err = regsvr(`/s /u "` + cameraPath() + `"`)
	} else {
		exe, _ := os.Executable()
		code, err = runAsAdmin(exe, "--remove-camera")
	}
	if err == nil && (code != 0 || registeredPath() != "") {
		err = fmt.Errorf("Windows did not remove the webcam (code %d). Please try again.", code)
	}
	c.refresh()
	if err != nil && cameraInstalled() {
		c.do(c.start) // still there, so keep it working
	}
	return err
}

func (c *winCam) Close() { c.do(func() { c.stop(true) }) }

func (c *winCam) Status() CamStatus {
	c.mu.Lock()
	defer c.mu.Unlock()
	s := CamStatus{Supported: c.supported(), Installed: c.installed, Running: c.obj != 0 || c.installed && oldWindows(), Error: c.err, Uses: []string{}}
	for _, u := range c.uses {
		s.Uses = append(s.Uses, u)
	}
	return s
}

/* ------------------------------------------- the private pipe to the component */

// Only this user, the Windows camera service (Local Service) and the system may open it.
func pipeSecurity() (*windows.SecurityAttributes, error) {
	u, err := windows.GetCurrentProcessToken().GetTokenUser()
	if err != nil {
		return nil, err
	}
	sd, err := windows.SecurityDescriptorFromString("D:P(A;;GA;;;" + u.User.Sid.String() + ")(A;;GRGW;;;LS)(A;;GA;;;SY)")
	if err != nil {
		return nil, err
	}
	return &windows.SecurityAttributes{Length: uint32(unsafe.Sizeof(windows.SecurityAttributes{})), SecurityDescriptor: sd}, nil
}

func (c *winCam) pipes() {
	sa, err := pipeSecurity()
	if err != nil {
		c.app.logf("pipe security: %v", err)
		return
	}
	first := uint32(windows.FILE_FLAG_FIRST_PIPE_INSTANCE) // refuse to share the name with another program
	for logged := false; ; {
		h, err := windows.CreateNamedPipe(w(pipeName), windows.PIPE_ACCESS_DUPLEX|first,
			windows.PIPE_TYPE_BYTE|windows.PIPE_READMODE_BYTE|windows.PIPE_WAIT|windows.PIPE_REJECT_REMOTE_CLIENTS, 8, 1<<20, 4096, 0, sa)
		if err != nil {
			if !logged {
				c.app.logf("pipe: %v", err)
				logged = true
			}
			time.Sleep(time.Second)
			continue
		}
		first = 0
		if err := windows.ConnectNamedPipe(h, nil); err != nil && !errors.Is(err, windows.ERROR_PIPE_CONNECTED) {
			windows.CloseHandle(h)
			continue
		}
		go c.serve(h)
	}
}

func readFull(h windows.Handle, b []byte) error {
	for len(b) > 0 {
		var n uint32
		if err := windows.ReadFile(h, b, &n, nil); err != nil {
			return err
		}
		if n == 0 {
			return errors.New("closed")
		}
		b = b[n:]
	}
	return nil
}
func writeFull(h windows.Handle, b []byte) error {
	for len(b) > 0 {
		var n uint32
		if err := windows.WriteFile(h, b, &n, nil); err != nil {
			return err
		}
		b = b[n:]
	}
	return nil
}

var peekPipe = kernel32.NewProc("PeekNamedPipe")

func (c *winCam) serve(h windows.Handle) {
	defer windows.CloseHandle(h)
	defer windows.DisconnectNamedPipe(h)
	req := make([]byte, 16)
	if readFull(h, req) != nil {
		return
	}
	u := binary.LittleEndian.Uint32
	wd, ht := int(u(req[4:])), int(u(req[8:]))
	known := map[[2]int]bool{{1920, 1080}: true, {1280, 720}: true, {960, 540}: true, {640, 360}: true}
	if u(req) != reqMagic || !known[[2]int{wd, ht}] {
		return
	}
	c.mu.Lock()
	id := c.next
	c.next++
	c.uses[id] = fmt.Sprintf("%dx%d", wd, ht)
	c.mu.Unlock()
	c.app.cameraChanged()
	defer func() {
		c.mu.Lock()
		delete(c.uses, id)
		c.mu.Unlock()
		c.app.cameraChanged()
	}()

	out := make([]byte, 16+wd*ht*3/2)
	binary.LittleEndian.PutUint32(out, frameMagic)
	binary.LittleEndian.PutUint32(out[4:], uint32(wd))
	binary.LittleEndian.PutUint32(out[8:], uint32(ht))
	binary.LittleEndian.PutUint32(out[12:], uint32(wd*ht*3/2))
	var seq uint64
	last := time.Time{}
	for {
		f, s := c.app.feed.Next(seq)
		seq = s
		if f == nil { // nothing new: check that the call app is still there
			if r, _, _ := peekPipe.Call(uintptr(h), 0, 0, 0, 0, 0); r == 0 {
				return
			}
			continue
		}
		if time.Since(last) < 20*time.Millisecond { // webcams run at 30 a second
			continue
		}
		last = time.Now()
		render(f, c.app.view(), wd, ht, out[16:])
		if writeFull(h, out) != nil {
			return
		}
	}
}
