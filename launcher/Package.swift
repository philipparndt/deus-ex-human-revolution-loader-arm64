// swift-tools-version:5.9
// Deus Ex Launcher: lists the games, starts them with the loaders of this repo,
// detects Steam installs and offers downloads. Built by `make launcher`.
import PackageDescription

let package = Package(
    name: "DeusExLauncher",
    platforms: [.macOS(.v13)],
    targets: [
        .executableTarget(name: "DeusExLauncher", path: "Sources/DeusExLauncher")
    ]
)
