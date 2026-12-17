# Webcam Viewer

A small, native webcam viewer for macOS and Windows. It shows your webcam in a window, full screen
or (on Mac) Picture in Picture, lets you choose the resolution and frame rate, and recovers by itself
when a webcam is unplugged or stops sending frames.

|  | Mac | Windows |
|---|---|---|
| Built with | AppKit, AVFoundation (Swift) | Win32, Media Foundation, Direct3D 11 (C++) |
| Needs | macOS 13 or newer, Apple silicon* | 64-bit Windows 10 or 11** |
| Source | [`mac/`](mac) | [`windows/`](windows) |

\* The release build is for Apple silicon only. To run it on an Intel Mac, build it from source.<br>
\** "N" editions of Windows also need the free Media Feature Pack.

## Download

Get the latest zip for your system from [Releases](../../releases).

- **Mac**: unzip and move **Webcam Viewer.app** to Applications. The app isn't notarized, so
  the first time, right-click it and choose **Open**, then **Open** again. If macOS says the app is
  damaged, run `xattr -cr "/Applications/Webcam Viewer.app"` in Terminal.
- **Windows**: unzip and run **WebcamViewer.exe**, keeping `WebcamViewer.exe.manifest` next to it.
  There's nothing to install. If SmartScreen warns you, choose **More info**, then **Run anyway**.

## Use

- **Camera menu**: webcams, then resolutions. 4K60, 4K30, and 720p, 1080p, 1200p and 1440p at
  30 fps or faster are listed directly; the rest are under More Resolutions.
- **Full screen**: double-click (or F11 on Windows). Click or press Esc to go back.
- **Keep on Top** (Mac: right-click or Cmd+T; Windows: "Always on Top" in the View menu or Ctrl+T):
  keeps the window above other apps. Remembered.
- **Scale Video to Window / Lock Window to Video Size (1:1)** (right-click or View menu on Mac; View
  menu on Windows): at 1:1, one video pixel is one screen pixel, so on a Retina screen 1080p takes up
  960 × 540 points. A video too big for the screen is shown as large as fits. Full screen and Picture
  in Picture always scale.
- **Picture in Picture** (Mac only; right-click or Shift+Cmd+P): a small window that stays above
  other apps on every desktop. Drag it anywhere, resize it from its edges, and double-click to go back.
- **Reconnect** (Cmd+R / Ctrl+R): start again after the app has given up on a webcam.

On Windows, settings are stored in the registry under `HKEY_CURRENT_USER\Software\WebcamViewer`.

## When something goes wrong

| Event | What happens |
|---|---|
| Webcam unplugged | Next webcam opens. Your chosen one returns when plugged back in. |
| Saved webcam missing at start | Next webcam opens; your choice stays saved. |
| Stream stops, or no frames for 4 s | 5 retries with growing gaps (about 15 s of waiting). The last ones let the webcam pick its own resolution (on Windows they first stop using the graphics card to decode). Then the next webcam is tried. |
| Webcam never finishes opening (15 s) | Skipped. |
| Every webcam has failed | Stops and shows a Try Again button. |

The limits are at the top of [`mac/Sources/CameraController.swift`](mac/Sources/CameraController.swift)
and [`windows/controller.h`](windows/controller.h).

## Build from source

### Mac

Needs Xcode, or its Command Line Tools, version 15 or newer.

    cd mac
    ./build.sh
    open "build/Webcam Viewer.app"

Open it as an app, as above. Running the program inside it from Terminal makes macOS ask for camera
permission on Terminal's behalf instead.

The app is signed for this Mac only, so macOS may ask for camera permission again after each
rebuild. To reset it: `tccutil reset Camera local.webcam-viewer.native`

### Windows

Needs Visual Studio, or its Build Tools, with the "Desktop development with C++" workload.

    cd windows
    build.bat
    build\WebcamViewer.exe

The result is a single .exe (plus its manifest) with nothing to install.

### Tests

[`windows/test/controller_test.cpp`](windows/test/controller_test.cpp) tests the webcam switching and
retry rules in `controller.h` with pretend webcams and a pretend clock. It runs on any system:

    cd windows
    # Windows
    cl /std:c++17 /EHsc /utf-8 /I. test\controller_test.cpp && controller_test
    # macOS / Linux
    c++ -std=c++17 -I. test/controller_test.cpp -o controller_test && ./controller_test

## Code layout

**Mac** (`mac/Sources/`)

- `main.swift`: app, windows, menus, Picture in Picture
- `CameraController.swift`: which webcam to show, retries
- `Capture.swift`: reading frames from a webcam
- `VideoView.swift`: drawing them
- `Modes.swift`: naming and choosing resolutions

**Windows** (`windows/`)

- `main.cpp`: window, menu, settings, background threads
- `controller.h`: which webcam to show, retries
- `capture.h`: reading frames from a webcam
- `renderer.h`: drawing them
- `modes.h`: naming and choosing resolutions
