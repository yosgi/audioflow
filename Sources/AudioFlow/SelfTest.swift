import CAudioCore
import CoreAudio
import Foundation

// Self-tests never touch the real microphone: signals are synthetic and devices run on a simulated clock.
enum SelfTest {
    static var failures = 0
    static func check(_ ok: Bool, _ what: String) {
        print((ok ? "  PASS  " : "  FAIL  ") + what)
        if !ok { failures += 1 }
    }

    static func run(_ which: String) -> Int32 {
        setvbuf(stdout, nil, _IOLBF, 0)
        switch which {
        case "crypto": crypto()
        case "dsp": dsp()
        case "e2e": endToEnd()
        case "recover": recover()
        case "attack": attack()
        case "interop": interop()
        case "hal": hal()
        default: print("unknown test \(which)"); return 2
        }
        try? FileManager.default.removeItem(atPath: dir)
        return failures == 0 ? 0 : 1
    }

    // MARK: crypto primitives
    static func crypto() {
        print("[crypto]")
        var p = Engine.platform
        check(fc_check_crypto(&p), "X25519 / HKDF / SHA-256 / ChaCha20-Poly1305 match the RFC vectors; tampering is rejected")
    }

    // MARK: jitter buffer (offline, simulated time)
    /// Returns the output signal (left channel) and stats
    static func simulate(seconds: Double, inRate: Double, outRate: Double, ppm: Double,
                         jitterMs: Double, loss: Double, burst: Bool = false) -> ([Float], af_stats) {
        let s = af_stream_create(1, inRate, outRate)!
        defer { af_stream_free(s) }
        var rng = SplitMix(seed: 7)
        var arrivals: [(Double, UInt64)] = []
        let n = 240
        for k in 0..<Int(seconds * inRate) / n {
            if Double.random(in: 0..<1, using: &rng) < loss { continue }
            var t = Double((k + 1) * n) / inRate + Double.random(in: 0...max(jitterMs, 0.001), using: &rng) / 1000
            if burst, t.truncatingRemainder(dividingBy: 5) < 0.06 { t += 0.06 - t.truncatingRemainder(dividingBy: 5) }
            arrivals.append((t, UInt64(k * n)))
        }
        arrivals.sort { $0.0 < $1.0 }
        var out: [Float] = [], i = 0
        var l = [Float](repeating: 0, count: 256), r = l
        let dt = 256 / (outRate * (1 + ppm / 1e6))
        var t = 0.0
        while t < seconds {
            while i < arrivals.count, arrivals[i].0 <= t {
                let pos = arrivals[i].1
                let pcm = (0..<n).map { Int16(16000 * sin(2 * .pi * 997 * Double(pos + UInt64($0)) / inRate)) }
                af_stream_push(s, pos, pcm, Int32(n)); i += 1
            }
            af_stream_pull(s, &l, &r, 256)
            out += l
            t += dt
        }
        return (out, af_stream_stats(s))
    }

    /// Fits a sine in short windows and derives SNR from the residual
    static func snr(_ x: ArraySlice<Float>, rate: Double) -> Double {
        let w = 2048
        var sig = 0.0, err = 0.0, i = x.startIndex
        while i + w <= x.endIndex {
            func residual(_ f: Double) -> (Double, Double) {
                var ss = 0.0, cc = 0.0, sc = 0.0, xs = 0.0, xc = 0.0, xx = 0.0
                for k in 0..<w {
                    let a = 2 * .pi * f * Double(k) / rate, s = sin(a), c = cos(a), v = Double(x[i + k])
                    ss += s * s; cc += c * c; sc += s * c; xs += v * s; xc += v * c; xx += v * v
                }
                let det = ss * cc - sc * sc
                let A = (xs * cc - xc * sc) / det, B = (xc * ss - xs * sc) / det
                return (xx - A * xs - B * xc, xx)
            }
            var lo = 994.0, hi = 1000.0 // the residual has one minimum inside the main lobe; ternary search below 0.001 Hz
            while hi - lo > 0.0005 {
                let m1 = lo + (hi - lo) / 3, m2 = hi - (hi - lo) / 3
                if residual(m1).0 < residual(m2).0 { hi = m2 } else { lo = m1 }
            }
            let best = residual((lo + hi) / 2)
            err += max(best.0, 1e-12); sig += best.1
            i += w * 8
        }
        return 10 * log10(sig / err)
    }

    static func dsp() {
        print("[dsp]")
        for (inR, outR, ppm) in [(48000.0, 48000.0, 0.0), (48000, 48000, 300), (48000, 48000, -300),
                                 (48000, 44100, 50), (44100, 48000, 50)] {
            let (o, st) = simulate(seconds: 60, inRate: inR, outRate: outR, ppm: ppm, jitterMs: 3, loss: 0)
            let db = snr(o[(o.count / 2)...], rate: outR)
            check(st.underruns == 0 && db > 60,
                  String(format: "%.0f->%.0f Hz, clock offset %+.0f ppm, 60 s: %llu dropouts, SNR %.0f dB, buffer %.0f ms",
                         inR, outR, ppm, st.underruns, db, st.buffered_ms))
        }
        let (_, w) = simulate(seconds: 120, inRate: 48000, outRate: 48000, ppm: 80, jitterMs: 12, loss: 0.005)
        check(w.underruns <= 3 && w.buffered_ms < 60,
              String(format: "simulated Wi-Fi (12 ms jitter, 0.5%% loss), 120 s: %llu dropouts, buffer %.0f ms", w.underruns, w.buffered_ms))
        let (_, b) = simulate(seconds: 120, inRate: 48000, outRate: 48000, ppm: 80, jitterMs: 3, loss: 0, burst: true)
        check(b.underruns <= 6 && b.buffered_ms < 110,
              String(format: "60 ms stall every 5 s, 120 s: adapts after %llu dropouts, buffer %.0f ms", b.underruns, b.buffered_ms))
    }

    // MARK: end to end (real UDP, real time)
    /// Fake devices: the mic produces a sine, system audio produces a click every 0.5 s
    final class FakeIO: AudioIO {
        let ppm: Double
        var recorded: [Float] = [], clickOut: [Double] = [], lat: [Double] = []
        var clickIn: [Double] = []
        let lock = NSLock()
        var micOpens = 0
        weak var mic: Capture?, sys: Capture?, player: Player?
        private var alive = true

        init(ppm: Double) {
            self.ppm = ppm
            Thread.detachNewThread { [self] in
                pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0)
                var n: UInt64 = 0
                let t0 = monotonicNow(), block = 256
                while alive {
                    n += 1
                    let due = t0 + Double(n) * Double(block) / (48000 * (1 + ppm / 1e6))
                    let w = due - monotonicNow()
                    if w > 0 { usleep(UInt32(w * 1e6)) }
                    lock.lock(); tickOnce(n, block); lock.unlock()
                }
            }
        }
        func stop() { lock.lock(); alive = false; lock.unlock() }

        private func tickOnce(_ n: UInt64, _ block: Int) {
            if let mic {
                let b = (0..<block).map { Float(0.5 * sin(2 * .pi * 997 * Double(n * 256 + UInt64($0)) / 48000)) }
                af_capture_write(mic.core, b, Int32(block))
            }
            if let sys {
                var b = [Float](repeating: 0, count: block * 2)
                if n % 94 == 0 { for i in 0..<16 { b[i] = 0.8 }; clickIn.append(monotonicNow()) }
                af_capture_write(sys.core, b, Int32(block))
            }
            if let player {
                var l = [Float](repeating: 0, count: block), r = l
                af_stream_pull(player.core, &l, &r, Int32(block))
                recorded += l
                if let i = l.firstIndex(where: { $0 > 0.4 }), monotonicNow() - (clickOut.last ?? 0) > 0.2 {
                    clickOut.append(monotonicNow() + Double(i) / 48000)
                }
            }
        }
        private func locked<T>(_ f: () -> T) -> T { lock.lock(); defer { lock.unlock() }; return f() }
        func openMic() -> Capture? { let c = Capture(channels: 1, rate: 48000); locked { mic = c; micOpens += 1 }; return c }
        func openSystemAudio() -> Capture? { let c = Capture(channels: 2, rate: 48000); locked { sys = c }; return c }
        func openPlayer(mic: Bool, channels: Int, rate: UInt32) -> Player? {
            let p = Player(channels: channels, inRate: rate, outRate: 48000); locked { player = p }; return p
        }
    }

    static func waitFor(_ s: Double, _ f: () -> Bool) -> Bool {
        let end = monotonicNow() + s
        while monotonicNow() < end { if f() { return true }; usleep(50_000) }
        return f()
    }

    static func cpuSeconds() -> Double {
        var r = rusage(); getrusage(RUSAGE_SELF, &r)
        return Double(r.ru_utime.tv_sec + r.ru_stime.tv_sec) + Double(r.ru_utime.tv_usec + r.ru_stime.tv_usec) / 1e6
    }

    static let dir: String = {
        let d = NSTemporaryDirectory() + "audioflow-test-\(getpid())"
        try? FileManager.default.createDirectory(atPath: d, withIntermediateDirectories: true)
        return d
    }()
    static func host(_ io: AudioIO, _ port: UInt16, idleSleep: Double = 0) -> Engine {
        Engine(host: true, io: io, name: "host", mic: true, speaker: true, statePath: "\(dir)/host-\(port)", port: port, broadcast: false, idleSleep: idleSleep)
    }
    static func client(_ io: AudioIO, _ name: String, _ port: UInt16, mic: Bool = true, speaker: Bool = true) -> Engine {
        Engine(host: false, io: io, name: name, mic: mic, speaker: speaker, manualHost: "127.0.0.1", statePath: "\(dir)/\(name)", port: port, broadcast: false)
    }
    static func pairState(_ e: Engine) -> Int { Int(e.status.pair_state) }
    /// Waits for the request, clicks Allow, and returns whether both codes match
    static func allow(_ h: Engine, _ c: Engine) -> Bool {
        guard waitFor(6, { pairState(h) == FC_PAIR_CONFIRM && pairState(c) == FC_PAIR_CONFIRM }) else { return false }
        let same = h.status.pair_code == c.status.pair_code
        h.answerPairing(true)
        return same && waitFor(3) { c.status.connected }
    }

    static func endToEnd() {
        print("[e2e] host + 2 receivers, both directions, loopback UDP, 16 s")
        let hio = FakeIO(ppm: 0), c1 = FakeIO(ppm: 120), c2 = FakeIO(ppm: -120)
        let h = host(hio, 47811), a = client(c1, "A", 47811)
        let p1 = allow(h, a)
        let b = client(c2, "B", 47811, speaker: false)
        let p2 = allow(h, b)
        check(p1 && p2 && h.status.n_clients == 2, "both receivers find the host, connect after Allow, and codes match")
        let cpu0 = cpuSeconds(), t0 = monotonicNow()
        sleep(16)
        let cpu = (cpuSeconds() - cpu0) / (monotonicNow() - t0) * 100
        let sa = a.status, sb = b.status, sh = h.status
        c1.stop(); c2.stop(); hio.stop()
        for (n, s, io) in [("A", sa, c1), ("B", sb, c2)] {
            let r = io.recorded, db = r.count > 480_000 ? snr(r[(r.count - 480_000)...], rate: 48000) : 0
            check(db > 50 && s.has_mic,
                  String(format: "%@ receives the mic: last 10 s SNR %.0f dB, %llu dropouts, buffer %.0f ms", n, db, s.mic.underruns, s.mic.buffered_ms))
        }
        let lat = hio.clickOut.compactMap { o in c1.clickIn.last { $0 < o }.map { (o - $0) * 1000 } }.sorted()
        let med = lat.isEmpty ? 999 : lat[lat.count / 2]
        check(lat.count > 20 && med < 60,
              String(format: "speaker latency: median %.0f ms, max %.0f ms (%d clicks; excludes audio hardware and a real network)", med, lat.last ?? 0, lat.count))
        let l = sh.clientList
        check(l.first { cString($0.name) == "A" }?.has_speaker == true && l.first { cString($0.name) == "B" }?.has_speaker == false,
              "only A, which sends its audio, plays on the host")
        print(String(format: "  INFO  three engines plus fake devices, total CPU %.1f%%", cpu))
    }

    // MARK: pairing, stop sharing, reconnects
    static func recover() {
        print("[recover]")
        let hio = FakeIO(ppm: 0), cio = FakeIO(ppm: 0)
        var h: Engine? = host(hio, 47812)
        var c: Engine? = client(cio, "C", 47812)
        check(waitFor(6) { pairState(h!) == FC_PAIR_CONFIRM }, "unpaired: finds the host and asks to pair")
        sleep(1)
        check(!c!.status.connected && h!.status.n_clients == 0 && hio.micOpens == 0, "before Allow: not connected, host mic stays closed")
        h!.answerPairing(false)
        check(waitFor(2) { pairState(c!) == FC_PAIR_REJECTED }, "denied by the host: the receiver shows it")
        sleep(1)
        check(pairState(h!) == FC_PAIR_NONE && !c!.status.connected, "no repeated prompts after a denial")
        c!.pair(PeerID(c!.status.hostList[0].id)); usleep(600_000)
        check(pairState(h!) == FC_PAIR_NONE, "another request within 30 s is still blocked")
        h = nil; h = host(hio, 47812) // restarting clears the block
        _ = waitFor(6) { c!.status.n_hosts == 1 }
        c!.pair(PeerID(c!.status.hostList[0].id))
        check(allow(h!, c!) && waitFor(3) { c!.status.has_mic && h!.status.mic_live }, "asked again and allowed: connects and receives the mic")
        let mode = (try? FileManager.default.attributesOfItem(atPath: "\(dir)/C")[.posixPermissions] as? Int) ?? 0
        check(mode == 0o600, "the key file is readable only by its owner")

        h!.share(mic: false, speaker: true)
        check(waitFor(1) { !h!.status.mic_live && hio.mic == nil && !c!.status.has_mic && cio.player == nil }, "stop sharing the mic: host releases it, both sides free their buffers")
        check(waitFor(1) { cio.sys != nil }, "speakers keep working while the mic is not shared")
        h!.share(mic: true, speaker: false)
        check(waitFor(1) { c!.status.has_mic && cio.sys == nil && hio.player == nil }, "stop sharing speakers: receiver plays locally again, mic keeps working")
        h!.share(mic: true, speaker: true)
        c!.share(mic: false, speaker: false)
        check(waitFor(1) { !h!.status.mic_live && cio.sys == nil }, "receiver turns both off: host mic closes, local audio is released")
        c!.share(mic: true, speaker: true)
        _ = waitFor(2) { cio.sys != nil }

        h = nil
        check(waitFor(5) { !c!.status.connected && cio.sys == nil && hio.mic == nil }, "host quits: receiver disconnects and plays locally again")
        h = host(hio, 47812, idleSleep: 2) // 5 minutes in the app
        check(waitFor(6) { c!.status.has_mic && h!.status.mic_live }, "host restarts: reconnects without pairing again")
        sleep(3)
        check(h!.status.keep_awake && c!.status.keep_awake, "connected for longer than the idle limit: both stay awake")
        c = nil
        check(waitFor(2) { h!.status.n_clients == 0 && !h!.status.mic_live }, "receiver quits: host closes the mic")
        check(h!.status.keep_awake, "receiver just left: host stays awake")
        sleep(3)
        check(!h!.status.keep_awake, "no receiver for the idle limit: host may sleep")
        c = client(cio, "C", 47812)
        check(waitFor(5) { c!.status.connected }, "receiver restarts: reconnects without pairing again")
        check(h!.status.keep_awake, "receiver is back: host stays awake again")
        h!.forget(h!.peers[0].id)
        sleep(1)
        check(!c!.status.connected && h!.status.n_clients == 0 && !h!.status.mic_live, "host removes the pairing: disconnects at once, old key is dead")
        c = nil; h = nil; hio.stop(); cio.stop()
    }

    // MARK: hostile or bad network (a UDP relay in the middle)
    final class Relay {
        enum Mode { case clean, tamper, replay, lossy, cut }
        var mode = Mode.clean, last: [UInt8] = []
        private var run = true
        init(listen: UInt16, to: UInt16) {
            func sock(_ port: UInt16) -> Int32 {
                let s = socket(AF_INET, SOCK_DGRAM, 0); var a = Relay.addr(port)
                _ = withUnsafePointer(to: &a) { $0.withMemoryRebound(to: sockaddr.self, capacity: 1) { bind(s, $0, 16) } }
                return s
            }
            let front = sock(listen), back = sock(0)
            Thread.detachNewThread { [self] in
                var client = sockaddr_in(), rng = SplitMix(seed: 3), buf = [UInt8](repeating: 0, count: 2048)
                var fds = [pollfd(fd: front, events: Int16(POLLIN), revents: 0), pollfd(fd: back, events: Int16(POLLIN), revents: 0)]
                func send(_ s: Int32, _ d: [UInt8], _ to: sockaddr_in) {
                    var t = to
                    _ = withUnsafePointer(to: &t) { $0.withMemoryRebound(to: sockaddr.self, capacity: 1) { sendto(s, d, d.count, 0, $0, 16) } }
                }
                while run {
                    guard Darwin.poll(&fds, 2, 100) > 0 else { continue }
                    for i in 0..<2 where fds[i].revents != 0 {
                        var from = sockaddr_in(), l = socklen_t(16)
                        let n = withUnsafeMutablePointer(to: &from) { $0.withMemoryRebound(to: sockaddr.self, capacity: 1) { recvfrom(fds[i].fd, &buf, 2048, 0, $0, &l) } }
                        guard n > 0 else { continue }
                        if i == 0 { client = from }
                        var d = Array(buf[0..<n])
                        let out = i == 0 ? back : front, dst = i == 0 ? Relay.addr(to) : client
                        switch mode {
                        case .cut: continue
                        case .lossy: if Int.random(in: 0..<100, using: &rng) < 3 { continue }
                        case .tamper: if d[3] < 20 { d[n - 1] ^= 1 }
                        case .replay: send(out, d, dst)
                        case .clean: break
                        }
                        send(out, d, dst)
                    }
                }
                Darwin.close(front); Darwin.close(back)
            }
        }
        func stop() { run = false }
        static func addr(_ p: UInt16) -> sockaddr_in {
            var a = sockaddr_in(); a.sin_family = sa_family_t(AF_INET); a.sin_port = p.bigEndian; a.sin_addr.s_addr = inet_addr("127.0.0.1"); return a
        }
    }

    static func attack() {
        print("[attack]")
        let hio = FakeIO(ppm: 0), cio = FakeIO(ppm: 0), relay = Relay(listen: 47814, to: 47813)
        let h = host(hio, 47813), c = client(cio, "R", 47814)
        check(allow(h, c) && waitFor(3) { c.status.has_mic }, "pairs and streams through the relay")
        relay.mode = .replay; sleep(2)
        let s = c.status
        check(s.connected && s.mic.late_packets == 0 && h.status.n_clients == 1, "every packet replayed once: all dropped, connection unaffected")
        relay.mode = .lossy; sleep(4)
        let l = c.status
        check(l.connected && l.mic.lost_frames > 0 && l.mic.buffered_ms < 80,
              String(format: "3%% packet loss: stays connected, %llu frames lost, buffer %.0f ms", l.mic.lost_frames, l.mic.buffered_ms))
        relay.mode = .tamper
        check(waitFor(7) { !c.status.connected && h.status.n_clients == 0 }, "every packet tampered with: none accepted, both sides disconnect")
        relay.mode = .clean
        check(waitFor(5) { c.status.has_mic }, "reconnects once the network recovers")
        relay.mode = .cut; usleep(3_600_000); relay.mode = .clean // the receiver has given up, the host still holds the old session
        let t = monotonicNow()
        check(waitFor(5) { c.status.has_mic } && monotonicNow() - t < 2, String(format: "recovers %.1f s after a 3.6 s outage", monotonicNow() - t))
        // random garbage and truncated packets
        let fd = socket(AF_INET, SOCK_DGRAM, 0); var a = Relay.addr(47813), rng = SplitMix(seed: 9)
        for k in 0..<20000 {
            var d = (0..<Int.random(in: 0...120, using: &rng)).map { _ in UInt8.random(in: 0...255, using: &rng) }
            for (i, v) in [UInt8(0xAF), 0x10, 2, [1, 3, 4, 5, 20, 22, 24, 25][k % 8]].enumerated() where i < d.count { d[i] = v }
            _ = withUnsafePointer(to: &a) { $0.withMemoryRebound(to: sockaddr.self, capacity: 1) { sendto(fd, d, d.count, 0, $0, 16) } }
            if k % 50 == 0 { usleep(2000) }
        }
        Darwin.close(fd); sleep(1)
        check(c.status.connected && h.status.n_clients == 1, "20,000 malformed packets: no crash, connection holds")
        relay.stop(); hio.stop(); cio.stop()
    }

    /// The peer is windows/interop_test.cpp, built with the Windows crypto code
    static func interop() {
        print("[interop] Mac host")
        let io = FakeIO(ppm: 0), h = host(io, 47815)
        check(waitFor(8) { pairState(h) == FC_PAIR_CONFIRM }, "pairing request received")
        print("  INFO  host code \(h.status.codeText)")
        h.answerPairing(true)
        check(waitFor(4) { h.status.mic_live && h.status.clientList.first?.has_speaker == true }, "connected, audio flowing both ways")
        sleep(5)
        let c = h.status.clientList.first
        check(c != nil && c!.speaker.peak > 0.2, String(format: "received the peer's audio: peak %.2f, %llu dropouts", c?.speaker.peak ?? 0, c?.speaker.underruns ?? 0))
        io.stop()
    }

    // MARK: real audio device (plays digital silence)
    static func hal() {
        print("[hal] real default output device, 8 s of silence")
        guard let d = HAL.defaultDevice(input: false), let p = Player.device(d, channels: 2, inRate: 48000) else {
            check(false, "open the default output device"); return
        }
        let z = [Int16](repeating: 0, count: 480), t0 = monotonicNow()
        var pos: UInt64 = 0
        while monotonicNow() - t0 < 8 {
            while Double(pos) / 48000 < monotonicNow() - t0 {
                af_stream_push(p.core, pos, z, 240); pos += 240
            }
            usleep(2000)
        }
        let s = p.stats
        check(s.buffered_ms > 0 && s.underruns <= 2,
              String(format: "%@ %.0f Hz: %llu dropouts, buffer %.0f ms, drift correction %.0f ppm",
                     HAL.string(d, kAudioObjectPropertyName) ?? "?", HAL.rate(d), s.underruns, s.buffered_ms, s.drift_ppm))
    }
}

struct SplitMix: RandomNumberGenerator {
    var s: UInt64
    init(seed: UInt64) { s = seed }
    mutating func next() -> UInt64 {
        s &+= 0x9E3779B97F4A7C15
        var z = s
        z = (z ^ (z >> 30)) &* 0xBF58476D1CE4E5B9
        z = (z ^ (z >> 27)) &* 0x94D049BB133111EB
        return z ^ (z >> 31)
    }
}
