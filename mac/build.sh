#!/bin/bash
# Builds "build/Webcam Viewer.app". Needs Xcode or its Command Line Tools.
set -euo pipefail
cd "$(dirname "$0")"

app="build/Webcam Viewer.app"
rm -rf "$app"
mkdir -p "$app/Contents/MacOS"
swiftc -O -swift-version 5 -target "$(uname -m)-apple-macos13.0" \
  -framework AppKit -framework AVFoundation \
  Sources/*.swift -o "$app/Contents/MacOS/WebcamViewer"
cp Info.plist "$app/Contents/Info.plist"
codesign --force --sign - "$app"
echo "Built $app"
