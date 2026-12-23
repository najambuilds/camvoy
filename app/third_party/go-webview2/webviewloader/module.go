// Package webviewloader calls Microsoft's WebView2Loader.dll, which ships next
// to the program. (Changed for CamBridge: the original could also load the DLL
// from memory; that path is removed so only the signed file on disk is used.)
package webviewloader

import (
	"fmt"
	"os"
	"path/filepath"
	"unsafe"

	"golang.org/x/sys/windows"
)

var nativeModule = windows.NewLazyDLL(loaderPath())
var nativeCreate = nativeModule.NewProc("CreateCoreWebView2EnvironmentWithOptions")
var nativeVersion = nativeModule.NewProc("GetAvailableCoreWebView2BrowserVersionString")

func loaderPath() string {
	exe, err := os.Executable()
	if err != nil {
		return "WebView2Loader.dll"
	}
	return filepath.Join(filepath.Dir(exe), "WebView2Loader.dll")
}

// GetInstalledVersion returns the installed WebView2 version, or "" when missing.
func GetInstalledVersion() (string, error) {
	if err := nativeVersion.Find(); err != nil {
		return "", err
	}
	var result *uint16
	hr, _, _ := nativeVersion.Call(0, uintptr(unsafe.Pointer(&result)))
	defer windows.CoTaskMemFree(unsafe.Pointer(result))
	if uint32(hr) != 0 {
		if hr&0xFFFF == uintptr(windows.ERROR_FILE_NOT_FOUND) {
			return "", nil
		}
		return "", fmt.Errorf("WebView2 check failed: 0x%X", uint32(hr))
	}
	return windows.UTF16PtrToString(result), nil
}

// CreateCoreWebView2EnvironmentWithOptions starts the WebView2 environment.
func CreateCoreWebView2EnvironmentWithOptions(browserExecutableFolder, userDataFolder *uint16, environmentOptions uintptr, environmentCompletedHandle uintptr) (uintptr, error) {
	if err := nativeCreate.Find(); err != nil {
		return 0, err
	}
	res, _, _ := nativeCreate.Call(
		uintptr(unsafe.Pointer(browserExecutableFolder)),
		uintptr(unsafe.Pointer(userDataFolder)),
		environmentOptions,
		environmentCompletedHandle,
	)
	return res, nil
}
