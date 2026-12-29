import AppKit
import CAudioCore

// A native NSMenu rather than SwiftUI: a SwiftUI panel keeps about 20 MB resident.
@MainActor
final class MenuUI: NSObject, NSMenuDelegate, NSApplicationDelegate {
    let m: AppModel
    let menu = NSMenu()
    private var item: NSStatusItem?
    private var live: [() -> Void] = [] // rows refreshed while the menu is open
    private var shape = ""

    init(model: AppModel) {
        m = model
        super.init()
        menu.delegate = self
        menu.autoenablesItems = false
    }

    func applicationDidFinishLaunching(_: Notification) {
        item = NSStatusBar.system.statusItem(withLength: NSStatusItem.squareLength)
        item?.menu = menu
        m.onChange = { [weak self] in self?.refresh() }
        refresh()
    }

    func menuNeedsUpdate(_: NSMenu) { rebuild() }
    func menuWillOpen(_: NSMenu) { m.menuOpen = true }
    func menuDidClose(_: NSMenu) { m.menuOpen = false; live = [] }

    private var connected: Bool { m.status.map { $0.connected || $0.n_clients > 0 } ?? false }

    private var statusText: String {
        guard m.role != .none else { return L("What is this Mac?", "这台 Mac 是哪一种？") }
        guard let s = m.status else { return L("Sharing stopped", "已停止分享") }
        let err = cString(s.error)
        if !err.isEmpty { return err }
        if m.role == .host { return s.n_clients == 0 ? L("Waiting for receivers", "等待接收端连接") : L("\(s.n_clients) connected", "已连接 \(s.n_clients) 台") }
        if s.connected { return L("Connected to \(cString(s.host_name))", "已连接：\(cString(s.host_name))") }
        let name = cString(s.pair_name)
        switch Int(s.pair_state) {
        case FC_PAIR_REQUESTING: return L("Asking \(name)…", "正在请求“\(name)”…")
        case FC_PAIR_CONFIRM: return L("Click Allow on \(name) (code \(s.codeText))", "请在“\(name)”上点“允许”（校验数字 \(s.codeText)）")
        case FC_PAIR_REJECTED: return L("\(name) declined", "“\(name)”拒绝了请求")
        case FC_PAIR_TIMEOUT: return L("\(name) did not respond", "“\(name)”没有回应")
        default: return s.n_hosts == 0 ? L("Looking for a host…", "正在查找主机…") : L("\(s.n_hosts) host(s) found", "找到 \(s.n_hosts) 台主机")
        }
    }

    /// Rebuild the whole menu only when the set of rows changes
    private var currentShape: String {
        let s = m.status
        let clients = s?.clientList.map { cString($0.name) } ?? [], hosts = s?.hostList.map { cString($0.name) + "\($0.paired)" } ?? []
        let flags = [s == nil, connected, s?.mic_failed, s?.speaker_failed, s?.host_mic, s?.host_speaker, s?.has_mic,
                     s?.mic_out_missing, m.hasBlackHole, m.defaultInputIsVirtual, m.shareMic, m.shareSpeaker]
        return "\(m.role)\(clients)\(hosts)\(flags)\(m.notice ?? "")"
    }

    private func refresh() {
        askPairing()
        let name = m.role != .none && m.engine == nil ? "pause.circle" : connected ? "waveform.circle.fill" : "waveform.circle"
        if let b = item?.button, b.toolTip != name {
            b.image = NSImage(systemSymbolName: name, accessibilityDescription: "AudioFlow")
            b.toolTip = name
        }
        guard m.menuOpen else { return }
        if shape != currentShape { rebuild() } else { live.forEach { $0() } }
    }

    func rebuild() {
        shape = currentShape
        live = []
        menu.removeAllItems()
        let status = label(statusText)
        live.append { [weak self] in if let self { status.title = self.statusText } }
        if let n = m.notice { warn(n) }
        menu.addItem(.separator())
        switch m.role {
        case .none:
            action(L("Host: the mic and speakers are plugged in here", "主机：RØDE 和音响插在这台上")) { $0.setRole(.host) }
            action(L("Receiver: use the host's mic and speakers", "接收端：借用主机的麦克风和音响")) { $0.setRole(.client) }
        case .host: buildHost()
        case .client: buildClient()
        }
        menu.addItem(.separator())
        action(L("Launch at Login", "开机启动"), on: m.loginItem) { $0.toggleLogin(!$0.loginItem) }
        action(useChinese ? "Switch to English" : "切换到中文") { m in
            useChinese.toggle()
            UserDefaults.standard.set(useChinese, forKey: "chinese")
            m.restart() // also refreshes stored notices
        }
        if m.role != .none { action(L("Change Role", "更换角色")) { $0.setRole(.none) } }
        action(L("Quit AudioFlow", "退出 AudioFlow")) { _ in NSApp.terminate(nil) }
    }

    private func buildHost() {
        action(L("Share Microphone", "分享麦克风"), on: m.shareMic) { $0.share(mic: !$0.shareMic, speaker: $0.shareSpeaker) }
        action(L("Share Speakers", "分享音响"), on: m.shareSpeaker) { $0.share(mic: $0.shareMic, speaker: !$0.shareSpeaker) }
        menu.addItem(.separator())
        picker(L("Microphone", "麦克风"), m.devices.filter { $0.inputs > 0 && !$0.isBlackHole }, m.micUID) { $0.setMic($1) }
        picker(L("Speakers", "音响"), m.devices.filter { $0.outputs > 0 && !$0.isBlackHole }, m.outputUID) { $0.setOutput($1) }
        if m.status?.mic_failed == true { warn(L("Cannot open the microphone. Check the connection and permission", "麦克风打不开，请检查连接和麦克风权限")) }
        if m.status?.mic_live == true { level(L("Mic level", "麦克风音量")) { $0.status?.mic_peak ?? 0 } }
        for c in m.status?.clientList ?? [] {
            let id = PeerID(c.id)
            menu.addItem(.separator())
            level(cString(c.name)) { m in m.status?.clientList.first { PeerID($0.id) == id }?.speaker.peak ?? 0 }
            volume(id)
        }
        peerMenu()
    }

    private func buildClient() {
        action(L("Use Host Microphone", "使用主机的麦克风"), on: m.shareMic) { $0.share(mic: !$0.shareMic, speaker: $0.shareSpeaker) }
        action(L("Play Audio on Host Speakers", "声音送到主机的音响"), on: m.shareSpeaker) { $0.share(mic: $0.shareMic, speaker: !$0.shareSpeaker) }
        if let s = m.status, s.connected {
            if s.speaker_failed { warn(L("Cannot capture system audio. Allow it in Privacy & Security", "无法采集系统声音，请在“隐私与安全性”里允许系统录音")) }
            if m.shareMic, !s.host_mic { warn(L("The host is not sharing its microphone", "主机没有分享麦克风")) }
            if m.shareSpeaker, !s.host_speaker { warn(L("The host is not sharing its speakers; playing here", "主机没有分享音响，声音从本机播放")) }
            if s.has_mic {
                level(L("Mic level", "麦克风音量")) { $0.status?.mic.peak ?? 0 }
                let text = { [weak self] in
                    let s = self?.m.status
                    return String(format: L("Round trip %.0f ms · Buffer %.0f ms · Dropouts %llu", "往返 %.0f ms · 缓冲 %.0f ms · 断流 %llu 次"), s?.rtt_ms ?? 0, s?.mic.buffered_ms ?? 0, s?.mic.underruns ?? 0)
                }
                let l = label(text())
                live.append { l.title = text() }
            }
        }
        if m.shareMic {
            if !m.hasBlackHole { warn(L("BlackHole virtual audio driver is not installed", "还没安装 BlackHole 虚拟声卡")) }
            else if !m.defaultInputIsVirtual { action(L("Make It the Default Microphone", "设为系统默认麦克风")) { $0.makeVirtualMicDefault() } }
        }
        let others = (m.status?.hostList ?? []).filter { !$0.paired }
        if !others.isEmpty { menu.addItem(.separator()) }
        for h in others { let id = PeerID(h.id); action(L("Connect to \(cString(h.name))", "连接“\(cString(h.name))”")) { $0.engine?.pair(id) } }
        peerMenu()
        action(L("Enter Host IP…", "手动填写主机 IP…")) { [weak self] _ in self?.askAddress() }
    }

    private func peerMenu() {
        guard let peers = m.engine?.peers, !peers.isEmpty else { return }
        menu.addItem(.separator())
        let sub = NSMenu()
        for p in peers {
            action(L("Remove \(p.name)…", "移除“\(p.name)”…"), in: sub) { [weak self] m in
                if self?.confirm(L("Remove \(p.name)?", "移除“\(p.name)”？"), L("It disconnects right away and must be paired again to reconnect.", "它会立即断开。以后要用，需要重新配对。"), L("Remove", "移除")) == true { m.engine?.forget(p.id) }
            }
        }
        let i = NSMenuItem(title: L("Paired Computers", "已配对的电脑"), action: nil, keyEquivalent: "")
        i.submenu = sub
        menu.addItem(i)
    }

    // MARK: rows

    @discardableResult private func label(_ t: String) -> NSMenuItem {
        let i = NSMenuItem(title: t, action: nil, keyEquivalent: "")
        i.isEnabled = false
        menu.addItem(i)
        return i
    }
    private func warn(_ t: String) { label("⚠️ " + t) }

    private func action(_ t: String, on: Bool = false, in target: NSMenu? = nil, _ f: @escaping (AppModel) -> Void) {
        let i = ActionItem(t) { [weak self] in if let self { f(self.m) } }
        i.state = on ? .on : .off
        (target ?? menu).addItem(i)
    }

    private func picker(_ t: String, _ list: [AudioDevice], _ sel: String?, _ set: @escaping (AppModel, String?) -> Void) {
        let sub = NSMenu(), chosen = list.first { $0.uid == sel }
        sub.autoenablesItems = false
        action(L("System Default", "跟随系统默认"), on: sel == nil, in: sub) { set($0, nil) }
        for d in list { action(d.name, on: d.uid == sel, in: sub) { set($0, d.uid) } }
        let i = NSMenuItem(title: "\(t): \(sel == nil ? L("System Default", "跟随系统默认") : chosen?.name ?? L("Disconnected device", "未连接的设备"))", action: nil, keyEquivalent: "")
        i.submenu = sub
        menu.addItem(i)
    }

    private func row(_ views: [NSView]) {
        let v = NSStackView(views: views)
        v.edgeInsets = .init(top: 2, left: 22, bottom: 2, right: 14)
        v.frame = NSRect(x: 0, y: 0, width: 300, height: 24)
        v.autoresizingMask = .width
        let i = NSMenuItem()
        i.view = v
        menu.addItem(i)
    }

    private func level(_ t: String, _ peak: @escaping (AppModel) -> Float) {
        let l = NSLevelIndicator()
        l.levelIndicatorStyle = .continuousCapacity
        l.minValue = 0; l.maxValue = 60; l.warningValue = 54; l.criticalValue = 59
        l.widthAnchor.constraint(equalToConstant: 90).isActive = true
        let text = NSTextField(labelWithString: t)
        text.lineBreakMode = .byTruncatingTail
        text.setContentHuggingPriority(.init(1), for: .horizontal)
        text.setContentCompressionResistancePriority(.init(1), for: .horizontal)
        row([text, l])
        live.append { [weak self, weak l] in
            if let self { l?.doubleValue = max(0, 60 + 20 * log10(max(Double(peak(self.m)), 1e-4))) }
        }
    }

    private func volume(_ id: PeerID) {
        let g = m.gains[id.hex] ?? 1
        let pct = NSTextField(labelWithString: "\(Int(g * 100))%")
        pct.widthAnchor.constraint(equalToConstant: 42).isActive = true
        pct.alignment = .right
        row([ActionSlider(g) { [weak self, weak pct] v in
            self?.m.setGain(v, id)
            pct?.stringValue = "\(Int(v * 100))%"
        }, pct])
    }

    // MARK: dialogs

    private func confirm(_ t: String, _ info: String, _ ok: String) -> Bool? {
        let a = NSAlert()
        a.messageText = t; a.informativeText = info
        a.addButton(withTitle: ok); a.addButton(withTitle: L("Cancel", "取消"))
        NSApp.activate(ignoringOtherApps: true)
        let r = a.runModal()
        return r == .abort ? nil : r == .alertFirstButtonReturn
    }

    private var asking = false
    /// Prompts when a pairing request arrives; closes by itself if it is cancelled or times out
    private func askPairing() {
        let waiting = m.role == .host && m.status.map { Int($0.pair_state) == FC_PAIR_CONFIRM } ?? false
        if asking { if !waiting { NSApp.abortModal() }; return }
        guard waiting, let s = m.status else { return }
        asking = true
        // leave the timer callback first so refreshes keep running
        DispatchQueue.main.async { [self] in
            menu.cancelTracking()
            let ok = confirm(L("Allow \(cString(s.pair_name)) to use this Mac's microphone and speakers?", "允许“\(cString(s.pair_name))”使用这台 Mac 的麦克风和音响？"),
                             L("Code: \(s.codeText)\nTo be sure it is your computer, compare this with the code in its AudioFlow menu. Checking is optional.", "校验数字：\(s.codeText)\n想确认是不是自己的电脑，可以对照那台菜单里显示的数字；不对照也能用。"), L("Allow", "允许"))
            if ok != nil { m.engine?.answerPairing(ok == true) }
            asking = false
            m.poll()
        }
    }

    private func askAddress() {
        let host = NSTextField(string: m.hostAddress)
        host.placeholderString = L("e.g. 192.168.1.20; leave empty to search automatically", "例如 192.168.1.20，留空则自动查找")
        host.frame = NSRect(x: 0, y: 0, width: 280, height: 24)
        let a = NSAlert()
        a.messageText = L("Host IP", "主机 IP")
        a.accessoryView = host
        a.addButton(withTitle: L("OK", "好")); a.addButton(withTitle: L("Cancel", "取消"))
        a.window.initialFirstResponder = host
        NSApp.activate(ignoringOtherApps: true)
        if a.runModal() == .alertFirstButtonReturn { m.setHostAddress(host.stringValue) }
    }
}

private final class ActionItem: NSMenuItem {
    private let f: () -> Void
    init(_ t: String, _ f: @escaping () -> Void) {
        self.f = f
        super.init(title: t, action: #selector(fire), keyEquivalent: "")
        target = self
    }
    required init(coder: NSCoder) { fatalError() }
    @objc private func fire() { f() }
}

private final class ActionSlider: NSSlider {
    private var f: (Double) -> Void = { _ in }
    convenience init(_ v: Double, _ f: @escaping (Double) -> Void) {
        self.init(value: v, minValue: 0, maxValue: 1, target: nil, action: nil)
        self.f = f
        target = self; action = #selector(fire)
    }
    @objc private func fire() { f(doubleValue) }
}

/// Development aid: prints the menu for each role without starting the engine
@MainActor func dumpMenus() {
    func show(_ name: String, _ f: (AppModel) -> Void) {
        let m = AppModel(preview: true); f(m)
        let ui = MenuUI(model: m); ui.rebuild()
        print("== \(name)")
        for i in ui.menu.items {
            let v = i.view.map { v in "[" + v.subviews.map { ($0 as? NSTextField)?.stringValue ?? String(describing: type(of: $0)) }.joined(separator: " | ") + "]" }
            print("  \(i.state == .on ? "✓" : " ") \(i.isSeparatorItem ? "----" : v ?? i.title)\(i.submenu.map { " ▸ \($0.items.map(\.title))" } ?? "")")
        }
    }
    func set<T>(_ t: inout T, _ v: String) { withUnsafeMutableBytes(of: &t) { $0.copyBytes(from: Array(v.utf8)) } }
    show("unset") { $0.role = .none }
    show("host") {
        $0.role = .host; $0.devices = HAL.devices()
        var s = fc_status(); s.n_clients = 1; s.mic_live = true; set(&s.clients.0.name, "Mac mini M4"); $0.status = s
    }
    show("receiver") {
        $0.role = .client; $0.devices = HAL.devices()
        var s = fc_status(); s.connected = true; s.host_mic = true; s.has_mic = true; set(&s.host_name, "Mac mini"); $0.status = s
    }
    show("waiting for Allow") {
        $0.role = .client
        var s = fc_status(); s.pair_state = Int32(FC_PAIR_CONFIRM); s.pair_code = 42; set(&s.pair_name, "Mac mini")
        s.n_hosts = 1; set(&s.hosts.0.name, "Mac mini"); $0.status = s
    }
    show("stopped") { $0.role = .host; $0.shareMic = false; $0.shareSpeaker = false }
}
