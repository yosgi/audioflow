import AppKit
let args = CommandLine.arguments
if args.count >= 3, args[1] == "selftest" { exit(SelfTest.run(args[2])) }
let app = NSApplication.shared
MainActor.assumeIsolated {
    if args.count >= 2, args[1] == "menus" { dumpMenus(); exit(0) }
    app.setActivationPolicy(.accessory)
    let ui = MenuUI(model: AppModel())
    app.delegate = ui
    withExtendedLifetime(ui) { app.run() }
}
