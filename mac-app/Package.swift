// swift-tools-version: 5.9
import PackageDescription

let package = Package(
    name: "SwitchLiteControllerUI",
    platforms: [.macOS(.v13)],
    targets: [
        .executableTarget(
            name: "SwitchLiteControllerUI",
            path: "Sources/SwitchLiteControllerUI"
        )
    ]
)
