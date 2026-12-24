<p align="center"><img src="docs/images/logo.png" width="112" alt="Camvoy logo"></p>

<h1 align="center">Camvoy</h1>

<p align="center"><b>Your phone is the webcam.</b><br>
Use your phone camera as a wireless webcam on Windows 10 and 11, in Google Meet, Zoom, Teams and other apps that use a webcam.<br>
No cable. No account. Nothing to install on the phone.</p>

<p align="center">
<a href="https://camvoy.najamulsaqib.com/">Website</a> ·
<a href="https://apps.microsoft.com/detail/9PM3J2FH1ZSN">Microsoft Store</a> ·
<a href="../../releases">Download</a> ·
<a href="#how-it-works">How it works</a> ·
<a href="#build-it-yourself">Build it yourself</a> ·
<a href="https://camvoy.najamulsaqib.com/privacy.html">Privacy</a>
</p>

![A phone next to a laptop, both showing the same picture](docs/images/hero.webp)

**[Get Camvoy free from the Microsoft Store](https://apps.microsoft.com/detail/9PM3J2FH1ZSN)**. This is the easiest way: it is signed by Microsoft and updates by itself.

## What it does

- Turns the front or back camera of your phone into a webcam called **Camvoy Camera**
- Hides you in one click. Your call sees a "Camera paused" card until you come back
- Fixes a dark room with brightness, contrast, colour and warmth, live in the call
- Mirrors, turns, fills the frame or sharpens the picture
- Takes photos and records video from the PC, saved to a folder you choose
- Lets the phone work as a remote too: flip, zoom, light, photo, record and hide
- Follows your Windows light or dark theme

The phone can send 720p, 1080p or 4K at 30 or 60 frames a second, if its browser allows it. The webcam itself is up to 1080p at 30 frames a second.

## Pictures

| | |
|---|---|
| ![Camvoy on the PC and the phone](docs/images/phone-is-the-webcam.webp) | ![Scan the code to connect](docs/images/scan-to-connect.webp) |
| ![Camvoy in a video call](docs/images/in-a-video-call.webp) | ![Fixing a dark room](docs/images/dark-room.webp) |
| ![Hide me](docs/images/hide-me.webp) | ![Zoom, lens and light](docs/images/zoom-lens-light.webp) |
| ![Photo and video](docs/images/photo-and-video.webp) | ![The phone as a remote](docs/images/phone-is-the-remote.webp) |
| ![Light or dark](docs/images/light-or-dark.webp) | ![The picture stays on your WiFi](docs/images/stays-on-your-wifi.webp) |

**Watch the 41 second film:**

[![Watch the Camvoy film](docs/images/film.webp)](https://camvoy.najamulsaqib.com/assets/camvoy-film.mp4)

## Start in four steps

You need Windows 10 (version 1809 or later) or Windows 11, and a phone and PC on the same WiFi.

1. Open Camvoy and click **Turn on webcam**. Windows asks for administrator permission once.
2. Open the **Phone** page and scan the code with your phone.
3. The phone browser warns that the connection is not private. This is expected: the page comes from your own PC, not from the internet. Continue, then allow the camera.
4. In Meet, Zoom or Teams, choose **Camvoy Camera**.

No phone near you? Click **Test picture** to see moving colour bars in your call app.

## How it works

```mermaid
flowchart TB
  P["Phone browser<br>cam.html"] -- "encrypted video over WiFi (WebRTC)" --> W["Camvoy window<br>WebView2"]
  P -. "opens the page over HTTPS" .-> S["Camvoy.exe<br>Go"]
  W -- "finished pictures" --> S
  S -- "named pipe" --> D["CamvoyCamera.dll (Windows 11)<br>CamvoyCamera10.dll (Windows 10)"]
  D --> C["Meet, Zoom, Teams"]
```

- **`Camvoy.exe`** is a Go program. It serves the phone page from your own PC and introduces the phone and the PC window to each other.
- **The Camvoy window** receives the video. A background worker (`pump.js`) uses the graphics card to turn, trim, resize and adjust each picture. If the graphics card path is slow on a PC, it tries the other path and keeps the quicker one.
- **`CamvoyCamera.dll`** is a small C++ component for the Windows 11 virtual camera system (`MFCreateVirtualCamera`).
- **`CamvoyCamera10.dll`** and **`CamvoyCamera10x86.dll`** do the same job on Windows 10, for 64-bit and 32-bit apps. They use DirectShow, the older webcam system. Camvoy picks the right one for your PC. None of these is a driver or a service.

## Privacy and safety

- The picture goes from your phone to your PC over your own WiFi. Nothing is uploaded.
- No account, no adverts, no tracking.
- The phone link is encrypted and holds a secret key. You can make a new one at any time.
- The administrator prompt is there because Windows only finds cameras that are registered for the whole PC.
- **Before you delete Camvoy**, click **Remove webcam** in Settings, Webcam.

## Build it yourself

You can build everything on Linux, or in WSL on Windows. You need Go 1.24 and MinGW-w64.

```sh
sudo apt install g++-mingw-w64-x86-64 g++-mingw-w64-i686

# 1. The camera components -> vcam/CamvoyCamera*.dll
sh vcam/build.sh

# 2. The app -> app/Camvoy.exe
cd app
GOOS=windows GOARCH=amd64 go build -trimpath -ldflags "-H windowsgui -s -w" -o Camvoy.exe .

# Tests
go test .
```

Keep these five files in one folder and run `Camvoy.exe`: `Camvoy.exe`, `CamvoyCamera.dll`, `CamvoyCamera10.dll`, `CamvoyCamera10x86.dll`, and `WebView2Loader.dll` (it is in `app/`).

You can also run `go run .` inside `app/` on Linux or macOS. The window and webcam are replaced by a stand-in, so you can work on the pages in a normal browser.

To make a Microsoft Store package, copy the five files and `THIRD-PARTY-NOTICES.txt` into `store/msix/package/` and run `python store/msix/build_msix.py`. It asks for your own Partner Center values.

## What is in each folder

| Folder | What it holds |
|---|---|
| `app/` | The Go program |
| `app/public/` | The PC window and the phone page (HTML, CSS, JavaScript) |
| `app/third_party/` | The two Go libraries it uses, trimmed to what is needed |
| `vcam/` | The webcam for Windows 11 and for Windows 10 (C++), with their test programs |
| `store/` | Icons and the Microsoft Store package builder |
| `site/` | The website, camvoy.najamulsaqib.com |
| `docs/images/` | The pictures on this page |

## Known limits

- Windows 10 version 1809 or later, or Windows 11. Not Windows 7 or 8.
- On Windows 10, desktop apps and browsers see the webcam. Apps from the Microsoft Store that use the newer camera system, such as Windows' own Camera app, do not.
- PCs with an ARM processor are not supported yet.
- Picture only. In calls, use your PC microphone or a headset.
- Zoom, light and focus depend on what your phone browser allows.
- Some guest or office WiFi networks stop devices from seeing each other. Camvoy cannot connect there.

## Help and ideas

Found a problem? [Open an issue](../../issues/new/choose). In Camvoy, open Settings, Help, and copy the problem report into it. Read [CONTRIBUTING.md](CONTRIBUTING.md) if you want to change the code.

## Licence

[MIT](LICENSE). Camvoy also uses open-source parts by other people. See [THIRD-PARTY-NOTICES.txt](THIRD-PARTY-NOTICES.txt).

Made by [Najam Ul Saqib](https://www.najamulsaqib.com/) · [LinkedIn](https://www.linkedin.com/in/najamulsaqibawan/)

Google Meet, Zoom, Microsoft Teams and Windows are trademarks of their owners. Camvoy is not connected to them.
