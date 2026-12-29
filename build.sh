#!/bin/bash
# Builds and packages build/AudioFlow.app (ad-hoc signed)
set -e
cd "$(dirname "$0")"
swift build -c release
A=build/AudioFlow.app
mkdir -p "$A/Contents/MacOS"
cp .build/release/AudioFlow "$A/Contents/MacOS/AudioFlow"
cat > "$A/Contents/Info.plist" <<'P'
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0"><dict>
<key>CFBundleIdentifier</key><string>local.audioflow</string>
<key>CFBundleName</key><string>AudioFlow</string>
<key>CFBundleExecutable</key><string>AudioFlow</string>
<key>CFBundlePackageType</key><string>APPL</string>
<key>CFBundleShortVersionString</key><string>0.4.0</string>
<key>CFBundleVersion</key><string>4</string>
<key>LSMinimumSystemVersion</key><string>14.4</string>
<key>LSUIElement</key><true/>
<key>NSMicrophoneUsageDescription</key><string>Shares this Mac's microphone with your paired computers.</string>
<key>NSAudioCaptureUsageDescription</key><string>Plays this Mac's audio on the host's speakers.</string>
<key>NSLocalNetworkUsageDescription</key><string>Finds and connects to your computers on the local network.</string>
</dict></plist>
P
codesign --force --sign - "$A"
echo "Built $PWD/$A"
