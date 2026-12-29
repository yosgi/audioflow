import CAudioCore
import CoreAudio
import Foundation

struct AudioDevice: Identifiable, Hashable {
    let id: AudioDeviceID
    let uid: String
    let name: String
    let inputs: Int
    let outputs: Int
    var isBlackHole: Bool { name.hasPrefix("BlackHole") }
}

enum HAL {
    static func addr(_ sel: AudioObjectPropertySelector,
                     _ scope: AudioObjectPropertyScope = kAudioObjectPropertyScopeGlobal) -> AudioObjectPropertyAddress {
        .init(mSelector: sel, mScope: scope, mElement: kAudioObjectPropertyElementMain)
    }

    static func get<T>(_ obj: AudioObjectID, _ sel: AudioObjectPropertySelector, _ initial: T) -> T? {
        var a = addr(sel), v = initial, size = UInt32(MemoryLayout<T>.size)
        return withUnsafeMutablePointer(to: &v) {
            AudioObjectGetPropertyData(obj, &a, 0, nil, &size, $0) == noErr
        } ? v : nil
    }

    static func string(_ obj: AudioObjectID, _ sel: AudioObjectPropertySelector) -> String? {
        var a = addr(sel), size = UInt32(MemoryLayout<CFString?>.size)
        var v: Unmanaged<CFString>?
        guard AudioObjectGetPropertyData(obj, &a, 0, nil, &size, &v) == noErr else { return nil }
        return v?.takeRetainedValue() as String?
    }

    static func channels(_ dev: AudioDeviceID, _ scope: AudioObjectPropertyScope) -> Int {
        var a = addr(kAudioDevicePropertyStreamConfiguration, scope), size: UInt32 = 0
        guard AudioObjectGetPropertyDataSize(dev, &a, 0, nil, &size) == noErr, size > 0 else { return 0 }
        let p = UnsafeMutableRawPointer.allocate(byteCount: Int(size), alignment: 16)
        defer { p.deallocate() }
        guard AudioObjectGetPropertyData(dev, &a, 0, nil, &size, p) == noErr else { return 0 }
        return UnsafeMutableAudioBufferListPointer(p.assumingMemoryBound(to: AudioBufferList.self))
            .reduce(0) { $0 + Int($1.mNumberChannels) }
    }

    static func devices() -> [AudioDevice] {
        var a = addr(kAudioHardwarePropertyDevices), size: UInt32 = 0
        let sys = AudioObjectID(kAudioObjectSystemObject)
        guard AudioObjectGetPropertyDataSize(sys, &a, 0, nil, &size) == noErr else { return [] }
        var ids = [AudioDeviceID](repeating: 0, count: Int(size) / 4)
        guard AudioObjectGetPropertyData(sys, &a, 0, nil, &size, &ids) == noErr else { return [] }
        return ids.compactMap { id in
            guard let uid = string(id, kAudioDevicePropertyDeviceUID),
                  let name = string(id, kAudioObjectPropertyName), !uid.hasPrefix("AudioFlow.") else { return nil }
            return AudioDevice(id: id, uid: uid, name: name,
                               inputs: channels(id, kAudioObjectPropertyScopeInput),
                               outputs: channels(id, kAudioObjectPropertyScopeOutput))
        }
    }

    static func defaultDevice(input: Bool) -> AudioDeviceID? {
        get(AudioObjectID(kAudioObjectSystemObject),
            input ? kAudioHardwarePropertyDefaultInputDevice : kAudioHardwarePropertyDefaultOutputDevice,
            AudioDeviceID(0)).flatMap { $0 == 0 ? nil : $0 }
    }

    static func setDefaultInput(_ dev: AudioDeviceID) -> Bool {
        var a = addr(kAudioHardwarePropertyDefaultInputDevice), v = dev
        return AudioObjectSetPropertyData(AudioObjectID(kAudioObjectSystemObject), &a, 0, nil, 4, &v) == noErr
    }

    static func rate(_ dev: AudioDeviceID) -> Double {
        get(dev, kAudioDevicePropertyNominalSampleRate, Float64(0)) ?? 0
    }

    /// The buffer size is per process and does not affect other apps
    static func setSmallBuffer(_ dev: AudioDeviceID) {
        var a = addr(kAudioDevicePropertyBufferFrameSize), v: UInt32 = 256
        AudioObjectSetPropertyData(dev, &a, 0, nil, 4, &v)
    }
}

/// Running capture: device IOProc -> ring buffer -> engine thread
final class Capture {
    let core: OpaquePointer
    let channels: Int
    let rate: UInt32
    private var onStop: () -> Void = {}

    init?(channels: Int, rate: Double) {
        guard rate > 0, let c = af_capture_create(Int32(channels)) else { return nil }
        core = c; self.channels = channels; self.rate = UInt32(rate)
    }

    static func device(_ dev: AudioDeviceID, channels: Int, cleanup: @escaping () -> Void = {}) -> Capture? {
        HAL.setSmallBuffer(dev)
        var id: AudioDeviceIOProcID?
        guard let c = Capture(channels: channels, rate: HAL.rate(dev)),
              af_capture_start(dev, c.core, &id) == noErr else { cleanup(); return nil }
        c.onStop = { af_io_stop(dev, id); cleanup() }
        return c
    }

    deinit { onStop(); af_capture_free(core) }
}

/// Running playback: engine thread -> jitter buffer -> device IOProc
final class Player {
    let core: OpaquePointer
    let channels: Int
    let rate: UInt32
    private var onStop: () -> Void = {}

    init?(channels: Int, inRate: UInt32, outRate: Double) {
        guard let s = af_stream_create(Int32(channels), Double(inRate), outRate) else { return nil }
        core = s; self.channels = channels; rate = inRate
    }

    static func device(_ dev: AudioDeviceID, channels: Int, inRate: UInt32) -> Player? {
        HAL.setSmallBuffer(dev)
        var id: AudioDeviceIOProcID?
        guard let p = Player(channels: channels, inRate: inRate, outRate: HAL.rate(dev)),
              af_play_start(dev, p.core, &id) == noErr else { return nil }
        p.onStop = { af_io_stop(dev, id) }
        return p
    }

    var stats: af_stats { af_stream_stats(core) }

    deinit { onStop(); af_stream_free(core) }
}

/// The engine only depends on this; self-tests swap in fake devices driven by a simulated clock
protocol AudioIO: AnyObject {
    func openMic() -> Capture?
    func openSystemAudio() -> Capture?
    func openPlayer(mic: Bool, channels: Int, rate: UInt32) -> Player?
}

final class RealAudioIO: AudioIO {
    var micUID: String?    // nil = follow the system default
    var outputUID: String?

    private func find(_ uid: String?, input: Bool) -> AudioDeviceID? {
        if let uid { return HAL.devices().first { $0.uid == uid }?.id }
        return HAL.defaultDevice(input: input)
    }

    func openMic() -> Capture? {
        guard let d = find(micUID, input: true) else { return nil }
        return Capture.device(d, channels: 1)
    }

    func openPlayer(mic: Bool, channels: Int, rate: UInt32) -> Player? {
        let dev = mic ? HAL.devices().first { $0.isBlackHole }?.id : find(outputUID, input: false)
        return dev.flatMap { Player.device($0, channels: channels, inRate: rate) }
    }

    /// Captures all system audio with a Core Audio process tap; local output is muted meanwhile
    func openSystemAudio() -> Capture? {
        guard let out = HAL.defaultDevice(input: false),
              let outUID = HAL.string(out, kAudioDevicePropertyDeviceUID) else { return nil }
        let desc = CATapDescription(stereoGlobalTapButExcludeProcesses: ownProcess().map { [$0] } ?? [])
        desc.name = "AudioFlow"
        desc.uuid = UUID()
        desc.isPrivate = true
        desc.muteBehavior = .mutedWhenTapped
        var tap = AudioObjectID(0)
        guard AudioHardwareCreateProcessTap(desc, &tap) == noErr else { return nil }
        let agg: [String: Any] = [
            kAudioAggregateDeviceNameKey: "AudioFlow Tap",
            kAudioAggregateDeviceUIDKey: "AudioFlow.\(UUID().uuidString)",
            kAudioAggregateDeviceMainSubDeviceKey: outUID,
            kAudioAggregateDeviceIsPrivateKey: true,
            kAudioAggregateDeviceIsStackedKey: false,
            kAudioAggregateDeviceTapAutoStartKey: true,
            kAudioAggregateDeviceSubDeviceListKey: [[kAudioSubDeviceUIDKey: outUID]],
            kAudioAggregateDeviceTapListKey: [[kAudioSubTapUIDKey: desc.uuid.uuidString,
                                               kAudioSubTapDriftCompensationKey: true]],
        ]
        var dev = AudioDeviceID(0)
        guard AudioHardwareCreateAggregateDevice(agg as CFDictionary, &dev) == noErr else {
            AudioHardwareDestroyProcessTap(tap)
            return nil
        }
        return Capture.device(dev, channels: 2) {
            AudioHardwareDestroyAggregateDevice(dev)
            AudioHardwareDestroyProcessTap(tap)
        }
    }

    private func ownProcess() -> AudioObjectID? {
        var a = HAL.addr(kAudioHardwarePropertyTranslatePIDToProcessObject)
        var pid = getpid(), obj = AudioObjectID(0), size: UInt32 = 4
        let e = AudioObjectGetPropertyData(AudioObjectID(kAudioObjectSystemObject), &a, 4, &pid, &size, &obj)
        return e == noErr && obj != 0 ? obj : nil
    }
}
