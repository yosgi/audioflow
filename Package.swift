// swift-tools-version:5.9
import PackageDescription

let package = Package(
    name: "AudioFlow",
    platforms: [.macOS("14.4")],
    targets: [
        .target(name: "CAudioCore",
                cSettings: [.unsafeFlags(["-O3"])],
                cxxSettings: [.unsafeFlags(["-O3"])],
                linkerSettings: [.linkedFramework("CoreAudio")]),
        .executableTarget(name: "AudioFlow", dependencies: ["CAudioCore"]),
    ],
    cxxLanguageStandard: .cxx17
)
