# AudioFlow

**One microphone and one set of speakers, shared by all your computers.**

[中文说明](README.zh-CN.md)

Plug your USB microphone and speakers into one computer. Every other Mac or Windows PC on your local network can use that microphone as if it were its own, and play its sound through the same speakers. No USB switch, no cable swapping.

- **Several computers at once.** Everyone hears the mic; everyone's audio is mixed on the speakers, with a volume control for each computer.
- **No codes to type.** Receivers find the host by themselves. Click **Allow** once and they reconnect automatically from then on.
- **Private.** Audio stays on your LAN and is encrypted. No account, no cloud, no recording.
- **Light.** Native menu bar / tray app, no Electron. About 13 MB of memory just after connecting on an M4 Mac mini.
- **Stop sharing any time.** The microphone and speakers have separate switches. When both are off, the audio engine is unloaded.
- **Stays awake only while needed.** Connected computers do not go to sleep. A host with no receivers for 5 minutes may sleep again; sharing stays on, and receivers reconnect once you wake it.

## How it works

```
             Host                                Receivers
  USB mic ──► AudioFlow ══ encrypted UDP ══► AudioFlow ──► virtual mic ──► Zoom, Discord…
 speakers ◄── AudioFlow ◄═ encrypted UDP ═══ AudioFlow ◄── system audio
```

| Role | Runs on | What it does |
|---|---|---|
| **Host** | The computer the mic and speakers are plugged into | Shares the mic, plays everyone's audio |
| **Receiver** | Every other computer | Feeds the shared mic into a virtual audio device, sends its own audio to the host |

## Set up

Download the zip for your system from [**Releases**](https://github.com/yosgi/audioflow/releases/latest), or [build it yourself](#build). The apps are not signed with a developer certificate, so the system asks for confirmation the first time you open them.

### Mac (Apple silicon, macOS 14.4 or later)

1. **Receivers only:** install the [BlackHole](https://github.com/ExistentialAudio/BlackHole) virtual audio driver with `brew install --cask blackhole-2ch`, then restart.
2. Unzip, move AudioFlow to Applications and open it. If macOS blocks it, go to **System Settings → Privacy & Security** and click **Open Anyway**.
3. Click the waveform icon in the menu bar and choose **Host** or **Receiver**.
4. When a receiver finds the host, click **Allow** on the host.
5. On the receiver, choose **Make It the Default Microphone**, or pick `BlackHole 2ch` in each app.

### Windows (10 or 11, 64-bit)

1. **Receivers only:** install [VB-CABLE](https://vb-audio.com/Cable/) (run the installer as administrator), then restart.
2. Unzip and run `AudioFlow.exe`. If SmartScreen appears, choose **More info → Run anyway**.
3. There is no window. Click the AudioFlow icon in the taskbar corner (it may be under **^**) and choose **Receiver** or **Host**.
4. Click **Allow** on the host.
5. In Discord, your game and so on, set the **input** to `CABLE Output`. Keep your normal speakers as the **output**, not `CABLE Input`.

## Troubleshooting

| Problem | Try this |
|---|---|
| The host is not found | Check that both computers are on the same network. On a Mac you can enter the host's IP from the menu. The host listens on UDP port 47800. |
| No sound from a receiver on the host | On a Mac, allow system audio recording, then turn **Play Audio on Host Speakers** off and on again. |
| "Dropouts" keeps going up | The network is unstable. A wired connection helps most. A few dropouts right after connecting are normal while the buffer adapts. |
| Echo or feedback | Move the speakers away from the mic, and turn off direct monitoring if the speakers are plugged into the mic's headphone jack. |
| A Windows PC stays silent after a crash | AudioFlow mutes the PC while sending its audio. Unmute it in the volume control. |
| macOS asks for permissions again | This can happen after rebuilding, because the ad-hoc signature changes. |

Bluetooth speakers add their own delay, which AudioFlow cannot remove.

## Security

- Pairing uses an X25519 key exchange. Traffic uses ChaCha20-Poly1305 with a fresh key for each session, and replayed packets are rejected.
- The Allow prompt shows a 4-digit code that matches the one in the receiver's menu. Comparing them is optional, but without it someone already on your network could in theory impersonate a computer during pairing.
- A paired computer can listen to the shared microphone whenever sharing is on. Remove computers you no longer use from **Paired Computers**.
- Computer names are sent unencrypted during discovery and pairing.
- Pairing keys are stored in a file in your user profile (mode `0600` on macOS), not in the system keychain.
- The code has not had an independent security audit.

## Build

**Mac app.** Needs the Xcode Command Line Tools:

```bash
./build.sh
```

This creates `build/AudioFlow.app`.

**Windows app**, cross-compiled on a Mac:

```bash
brew install mingw-w64
./windows/build.sh
```

This creates `build/AudioFlow.exe`.

**Tests.** They use synthetic signals and never open your microphone:

```bash
./selftest.sh
```

They cover crypto test vectors, clock drift, jitter, packet loss, pairing, reconnecting, and tampered, replayed and malformed packets. In the loopback test, speaker latency is about 30 ms, not counting audio hardware or a real network. The Windows audio and tray code has no automated tests.

### Code layout

| Path | Contents |
|---|---|
| `Sources/CAudioCore/audiocore.c` | Jitter buffer, drift compensation, resampling |
| `Sources/CAudioCore/flowcore.cpp` | Discovery, pairing, encryption, transport; shared by both platforms |
| `Sources/AudioFlow/` | Mac menu, Core Audio devices, self-tests |
| `windows/` | Windows tray app, WASAPI devices, crypto |

## Status

An early version, tested between two Mac minis and one Windows PC. Issues and pull requests are welcome.

## License

[MIT](LICENSE). Bundles [Monocypher](https://monocypher.org) (BSD-2-Clause or CC0). BlackHole and VB-CABLE are separate products with their own licenses and are not included.
