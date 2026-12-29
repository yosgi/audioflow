import AppKit
import AVFAudio
import CAudioCore
import CoreAudio
import IOKit.pwr_mgt
import ServiceManagement

enum Role: String { case none, host, client }

/// UI language: English by default, Chinese from the menu
var useChinese = UserDefaults.standard.bool(forKey: "chinese")
func L(_ en: String, _ zh: String) -> String { useChinese ? zh : en }

@MainActor
final class AppModel {
    private let d = UserDefaults.standard
    var role: Role
    var micUID: String?
    var outputUID: String?
    var shareMic: Bool     // host: share the mic; receiver: use the host's mic
    var shareSpeaker: Bool // host: share the speakers; receiver: send audio to the host
    var hostAddress: String
    var devices: [AudioDevice] = []
    var status: fc_status?
    var gains: [String: Double]
    var loginItem = SMAppService.mainApp.status == .enabled
    var defaultInputIsVirtual = false
    var notice: String?

    private let io = RealAudioIO()
    private(set) var engine: Engine?
    private var timer: Timer?
    private var pendingReopen: DispatchWorkItem?
    private var awake: IOPMAssertionID?

    static let deviceName = Host.current().localizedName ?? "Mac"

    /// Tells the menu to refresh when the state changes
    var onChange: () -> Void = {}
    /// Refresh quickly only while the menu is open; otherwise check once a second
    var menuOpen = false { didSet { if menuOpen != oldValue { schedulePoll() } } }

    init(preview: Bool = false) {
        role = Role(rawValue: d.string(forKey: "role") ?? "") ?? .none
        micUID = d.string(forKey: "micUID"); outputUID = d.string(forKey: "outputUID")
        shareMic = d.object(forKey: "shareMic") as? Bool ?? true
        shareSpeaker = d.object(forKey: "shareSpeaker") as? Bool ?? true
        hostAddress = d.string(forKey: "hostAddress") ?? ""
        gains = d.dictionary(forKey: "gains") as? [String: Double] ?? [:]
        guard !preview else { return }
        let dir = Engine.stateURL.deletingLastPathComponent()
        try? FileManager.default.createDirectory(at: dir, withIntermediateDirectories: true)
        try? FileManager.default.removeItem(at: dir.appendingPathComponent("pairing-code")) // long pairing code used by version 0.1
        refreshDevices()
        watchDevices()
        restart()
        NSWorkspace.shared.notificationCenter.addObserver(forName: NSWorkspace.didWakeNotification, object: nil, queue: .main) {
            [weak self] _ in MainActor.assumeIsolated { self?.restart() }
        }
        NotificationCenter.default.addObserver(forName: NSApplication.willTerminateNotification, object: nil, queue: .main) {
            [weak self] _ in MainActor.assumeIsolated { self?.engine = nil }
        }
    }

    func setRole(_ r: Role) { role = r; d.set(r.rawValue, forKey: "role"); restart() }
    func setMic(_ uid: String?) { micUID = uid; d.set(uid, forKey: "micUID"); io.micUID = uid; engine?.reopenAudio() }
    func setOutput(_ uid: String?) { outputUID = uid; d.set(uid, forKey: "outputUID"); io.outputUID = uid; engine?.reopenAudio() }
    func setHostAddress(_ a: String) {
        hostAddress = a.trimmingCharacters(in: .whitespaces); d.set(hostAddress, forKey: "hostAddress"); restart()
    }
    func share(mic: Bool, speaker: Bool) {
        shareMic = mic; shareSpeaker = speaker
        d.set(mic, forKey: "shareMic"); d.set(speaker, forKey: "shareSpeaker")
        // both off: free the whole engine; one off: the engine closes just that device
        if let engine, mic || speaker { engine.share(mic: mic, speaker: speaker); poll() } else { restart() }
    }
    func setGain(_ g: Double, _ id: PeerID) {
        gains[id.hex] = g; d.set(gains, forKey: "gains")
        engine?.setGain(Float(g), id)
    }
    func toggleLogin(_ on: Bool) {
        do { if on { try SMAppService.mainApp.register() } else { try SMAppService.mainApp.unregister() } }
        catch { notice = L("Could not change Launch at Login: \(error.localizedDescription)", "开机启动设置失败：\(error.localizedDescription)") }
        loginItem = SMAppService.mainApp.status == .enabled
    }
    func makeVirtualMicDefault() {
        if let b = devices.first(where: \.isBlackHole), !HAL.setDefaultInput(b.id) { notice = L("Could not set the default microphone", "无法设置默认麦克风") }
        refreshDevices()
    }

    var hasBlackHole: Bool { devices.contains(where: \.isBlackHole) }
    var sharing: Bool { role != .none && (shareMic || shareSpeaker) }

    func restart() {
        engine = nil; status = nil; notice = nil
        if sharing {
            io.micUID = micUID; io.outputUID = outputUID
            let e = Engine(host: role == .host, io: io, name: Self.deviceName, mic: shareMic, speaker: shareSpeaker, manualHost: hostAddress)
            engine = e
            if role == .host {
                e.peers.forEach { e.setGain(Float(gains[$0.id.hex] ?? 1), $0.id) }
                // a mic opened before permission is granted only delivers silence, so reopen it afterwards
                switch AVAudioApplication.shared.recordPermission {
                case .undetermined: AVAudioApplication.requestRecordPermission { [weak e] _ in e?.reopenAudio() }
                case .denied: notice = L("No microphone permission: System Settings → Privacy & Security → Microphone", "没有麦克风权限：系统设置 → 隐私与安全性 → 麦克风")
                default: break
                }
            }
        } else {
            malloc_zone_pressure_relief(nil, 0) // return free memory to the system
        }
        schedulePoll()
        poll()
    }

    private func schedulePoll() {
        timer?.invalidate(); timer = nil
        guard engine != nil else { return }
        let t = Timer(timeInterval: menuOpen ? 0.2 : 1, repeats: true) { [weak self] _ in
            MainActor.assumeIsolated { self?.poll() }
        }
        t.tolerance = menuOpen ? 0.05 : 0.3
        RunLoop.main.add(t, forMode: .common) // keep firing while a menu is open
        timer = t
    }

    func poll() {
        status = engine?.status
        updateAwake()
        onChange()
    }

    /// Prevent idle sleep while a host is sharing or a receiver is connected (the display may still sleep)
    private func updateAwake() {
        let need = engine != nil && (role == .host || status?.connected == true)
        if need, awake == nil {
            var id = IOPMAssertionID(0)
            if IOPMAssertionCreateWithName(kIOPMAssertPreventUserIdleSystemSleep as CFString, IOPMAssertionLevel(kIOPMAssertionLevelOn),
                                           "AudioFlow is sharing audio" as CFString, &id) == kIOReturnSuccess { awake = id }
        } else if !need, let id = awake {
            IOPMAssertionRelease(id); awake = nil
        }
    }

    private func refreshDevices() {
        devices = HAL.devices()
        let def = HAL.defaultDevice(input: true)
        defaultInputIsVirtual = devices.contains { $0.id == def && $0.isBlackHole }
    }

    /// Reopen audio devices on hot-plug or default device changes (bursts of notifications are coalesced)
    private func watchDevices() {
        for (sel, reopen) in [(kAudioHardwarePropertyDevices, false), (kAudioHardwarePropertyDefaultOutputDevice, true),
                              (kAudioHardwarePropertyDefaultInputDevice, true)] {
            var a = HAL.addr(sel)
            AudioObjectAddPropertyListenerBlock(AudioObjectID(kAudioObjectSystemObject), &a, .main) { [weak self] _, _ in
                MainActor.assumeIsolated { self?.devicesChanged(reopen: reopen) }
            }
        }
    }

    private func devicesChanged(reopen: Bool) {
        let before = Set(devices.map(\.uid))
        refreshDevices()
        // our own aggregate device also triggers this; ignore it when the list is unchanged to avoid a loop
        guard reopen || Set(devices.map(\.uid)) != before else { return }
        pendingReopen?.cancel()
        let w = DispatchWorkItem { [weak self] in self?.engine?.reopenAudio() }
        pendingReopen = w
        DispatchQueue.main.asyncAfter(deadline: .now() + 0.5, execute: w)
    }
}
