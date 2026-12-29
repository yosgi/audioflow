import CAudioCore
import CryptoKit
import Foundation

/// Swift wrapper around the C++ engine (flowcore), supplying CryptoKit primitives and Core Audio devices
final class Engine {
    private let raw: OpaquePointer
    private let box: Unmanaged<Box>
    private final class Box { let io: AudioIO; init(_ io: AudioIO) { self.io = io } }

    static var stateURL: URL {
        FileManager.default.urls(for: .applicationSupportDirectory, in: .userDomainMask)[0].appendingPathComponent("AudioFlow/state")
    }

    init(host: Bool, io: AudioIO, name: String, mic: Bool, speaker: Bool, manualHost: String = "",
         statePath: String = Engine.stateURL.path, port: UInt16 = UInt16(FC_PORT), broadcast: Bool = true, idleSleep: Double = 0) {
        box = .passRetained(Box(io))
        var p = Self.platform
        p.ctx = box.toOpaque()
        raw = name.withCString { n in statePath.withCString { s in manualHost.withCString { h in
            var c = fc_config(role: Int32(host ? FC_HOST : FC_CLIENT), port: port, name: n, state_path: s, manual_host: h,
                              broadcast: broadcast, mic: mic, speaker: speaker, idle_sleep_s: idleSleep)
            return fc_start(&c, &p)
        } } }
    }
    /// Stops the engine thread, closes audio devices and frees all audio memory
    deinit { fc_stop(raw); box.release() }

    var status: fc_status { var s = fc_status(); fc_get_status(raw, &s); return s }
    func share(mic: Bool, speaker: Bool) { fc_set_share(raw, mic, speaker) }
    func setGain(_ g: Float, _ id: PeerID) { fc_set_gain(raw, id.bytes, g) }
    func reopenAudio() { fc_reopen_audio(raw) }
    func pair(_ id: PeerID) { fc_pair(raw, id.bytes) }
    func answerPairing(_ allow: Bool) { fc_pair_answer(raw, allow) }
    func cancelPairing() { fc_pair_cancel(raw) }
    func forget(_ id: PeerID) { fc_forget(raw, id.bytes) }
    var peers: [(id: PeerID, name: String)] {
        var a = [fc_host_info](repeating: fc_host_info(), count: 32)
        let n = Int(fc_peers(raw, &a, 32))
        return a.prefix(n).map { (PeerID($0.id), cString($0.name)) }
    }

    static let platform: fc_platform = {
        var p = fc_platform()
        p.random = { out, n in arc4random_buf(out, n) }
        p.sha256 = { i, n, out in
            SHA256.hash(data: UnsafeRawBufferPointer(start: i, count: n)).withUnsafeBytes { out!.update(from: $0.bindMemory(to: UInt8.self).baseAddress!, count: 32) }
        }
        p.hkdf = { ikm, ikmN, salt, saltN, info, infoN, out in
            let k = HKDF<SHA256>.deriveKey(inputKeyMaterial: SymmetricKey(data: UnsafeRawBufferPointer(start: ikm, count: ikmN)),
                                           salt: Data(bytes: salt!, count: saltN), info: Data(bytes: info!, count: infoN), outputByteCount: 32)
            k.withUnsafeBytes { out!.update(from: $0.bindMemory(to: UInt8.self).baseAddress!, count: 32) }
        }
        p.x25519_keypair = { priv, pub in
            let k = Curve25519.KeyAgreement.PrivateKey()
            k.rawRepresentation.copyBytes(to: priv!, count: 32)
            k.publicKey.rawRepresentation.copyBytes(to: pub!, count: 32)
            return true
        }
        p.x25519 = { priv, pub, out in
            guard let k = try? Curve25519.KeyAgreement.PrivateKey(rawRepresentation: Data(bytes: priv!, count: 32)),
                  let q = try? Curve25519.KeyAgreement.PublicKey(rawRepresentation: Data(bytes: pub!, count: 32)),
                  let s = try? k.sharedSecretFromKeyAgreement(with: q) else { return false }
            s.withUnsafeBytes { out!.update(from: $0.bindMemory(to: UInt8.self).baseAddress!, count: 32) }
            return true
        }
        p.seal = { key, nonce, aad, aadN, i, n, out in
            guard let nn = try? ChaChaPoly.Nonce(data: UnsafeRawBufferPointer(start: nonce, count: 12)),
                  let b = try? ChaChaPoly.seal(UnsafeRawBufferPointer(start: i, count: n),
                                               using: SymmetricKey(data: UnsafeRawBufferPointer(start: key, count: 32)), nonce: nn,
                                               authenticating: UnsafeRawBufferPointer(start: aad, count: aadN)) else { return false }
            b.ciphertext.copyBytes(to: out!, count: n)
            b.tag.copyBytes(to: out! + n, count: 16)
            return true
        }
        p.open = { key, nonce, aad, aadN, i, n, out in
            guard n >= 16, let nn = try? ChaChaPoly.Nonce(data: UnsafeRawBufferPointer(start: nonce, count: 12)),
                  let b = try? ChaChaPoly.SealedBox(nonce: nn, ciphertext: UnsafeRawBufferPointer(start: i, count: n - 16),
                                                    tag: UnsafeRawBufferPointer(start: i! + (n - 16), count: 16)),
                  let m = try? ChaChaPoly.open(b, using: SymmetricKey(data: UnsafeRawBufferPointer(start: key, count: 32)),
                                               authenticating: UnsafeRawBufferPointer(start: aad, count: aadN)) else { return false }
            m.copyBytes(to: out!, count: n - 16)
            return true
        }
        p.open_capture = { ctx, kind, out in
            let io = Unmanaged<Box>.fromOpaque(ctx!).takeUnretainedValue().io
            guard let c = kind == Int32(FC_MIC) ? io.openMic() : io.openSystemAudio() else { return false }
            out!.pointee = fc_capture(core: c.core, rate: c.rate, channels: Int32(c.channels), handle: Unmanaged.passRetained(c).toOpaque())
            return true
        }
        p.close_capture = { _, c in Unmanaged<Capture>.fromOpaque(c!.pointee.handle).release() }
        p.open_player = { ctx, kind, ch, rate, out in
            let io = Unmanaged<Box>.fromOpaque(ctx!).takeUnretainedValue().io
            guard let pl = io.openPlayer(mic: kind == Int32(FC_MIC), channels: Int(ch), rate: rate) else { return false }
            out!.pointee = fc_player(core: pl.core, handle: Unmanaged.passRetained(pl).toOpaque())
            return true
        }
        p.close_player = { _, x in Unmanaged<Player>.fromOpaque(x!.pointee.handle).release() }
        return p
    }()
}

struct PeerID: Hashable {
    let bytes: [UInt8]
    init<T>(_ tuple: T) { bytes = withUnsafeBytes(of: tuple) { Array($0) } }
    var hex: String { bytes.map { String(format: "%02x", $0) }.joined() }
}

/// Fixed-size C arrays are tuples in Swift
func cString<T>(_ t: T) -> String {
    withUnsafeBytes(of: t) { String(decoding: $0.prefix { $0 != 0 }, as: UTF8.self) }
}
func cArray<T, E>(_ t: T, _: E.Type, _ n: Int32) -> [E] {
    withUnsafeBytes(of: t) { Array($0.bindMemory(to: E.self).prefix(Int(n))) }
}
extension fc_status {
    var clientList: [fc_client_info] { cArray(clients, fc_client_info.self, n_clients) }
    var hostList: [fc_host_info] { cArray(hosts, fc_host_info.self, n_hosts) }
    var codeText: String { String(format: "%04d", pair_code) }
}

func monotonicNow() -> Double { Double(clock_gettime_nsec_np(CLOCK_UPTIME_RAW)) / 1e9 }
