import Foundation

/// One decoded JSON line from `mac-receiver --json`. Mirrors the `emit(...)` call sites in
/// mac-receiver/src/main.rs — any new event type added there needs a case added here.
enum ReceiverEvent {
    case listening(port: Int, code: String)
    case paired(peer: String)
    case rejected(peer: String)
    case state(seq: Int, buttons: [String], lx: Int, ly: Int, rx: Int, ry: Int)
    case timeout
    case feedConnected
    case feedError(message: String)
    case rumble

    init?(json: [String: Any]) {
        guard let type = json["type"] as? String else { return nil }
        switch type {
        case "listening":
            guard let port = json["port"] as? Int, let code = json["code"] as? String else { return nil }
            self = .listening(port: port, code: code)
        case "paired":
            guard let peer = json["peer"] as? String else { return nil }
            self = .paired(peer: peer)
        case "rejected":
            guard let peer = json["peer"] as? String else { return nil }
            self = .rejected(peer: peer)
        case "state":
            guard let seq = json["seq"] as? Int,
                  let buttons = json["buttons"] as? [String],
                  let lx = json["lx"] as? Int, let ly = json["ly"] as? Int,
                  let rx = json["rx"] as? Int, let ry = json["ry"] as? Int
            else { return nil }
            self = .state(seq: seq, buttons: buttons, lx: lx, ly: ly, rx: rx, ry: ry)
        case "timeout":
            self = .timeout
        case "feed_connected":
            self = .feedConnected
        case "feed_error":
            self = .feedError(message: json["message"] as? String ?? "unknown error")
        case "rumble":
            self = .rumble
        default:
            return nil
        }
    }
}

@MainActor
final class ReceiverState: ObservableObject {
    enum Connection: Equatable {
        case stopped
        case waitingForSwitch(port: Int, code: String)
        case paired(peer: String)
    }

    @Published var connection: Connection = .stopped
    @Published var heldButtons: Set<String> = []
    @Published var leftStick: (x: Double, y: Double) = (0, 0)
    @Published var rightStick: (x: Double, y: Double) = (0, 0)
    @Published var ojdFeedConnected = false
    @Published var lastError: String?

    private var process: Process?
    private var stdoutPipe: Pipe?
    private var buffer = Data()

    // MenuBarExtra's content view is built lazily (only while the menu is open), so we
    // can't rely on `.onAppear` to start the receiver — start it eagerly here instead.
    init() {
        start()
    }

    /// Path to the mac-receiver binary. Defaults to the sibling crate's debug build so
    /// `swift run` from mac-app/ just works during development; override with the
    /// RECEIVER_PATH environment variable once this is packaged properly.
    private var receiverPath: String {
        ProcessInfo.processInfo.environment["RECEIVER_PATH"]
            ?? FileManager.default.currentDirectoryPath + "/../mac-receiver/target/debug/mac-receiver"
    }

    func start() {
        guard process == nil else { return }
        guard FileManager.default.fileExists(atPath: receiverPath) else {
            lastError = "receiver binary not found at \(receiverPath) — run `cargo build` in mac-receiver/ first"
            return
        }

        let task = Process()
        task.executableURL = URL(fileURLWithPath: receiverPath)
        task.arguments = ["--json"]

        let pipe = Pipe()
        task.standardOutput = pipe
        task.standardError = Pipe() // drained and discarded; stderr is for human debugging only

        pipe.fileHandleForReading.readabilityHandler = { [weak self] handle in
            let data = handle.availableData
            guard !data.isEmpty else { return }
            Task { @MainActor in
                self?.consume(data)
            }
        }

        do {
            try task.run()
            process = task
            stdoutPipe = pipe
            lastError = nil
        } catch {
            lastError = "failed to launch receiver: \(error.localizedDescription)"
        }
    }

    func stop() {
        stdoutPipe?.fileHandleForReading.readabilityHandler = nil
        process?.terminate()
        process = nil
        stdoutPipe = nil
        connection = .stopped
        heldButtons = []
        leftStick = (0, 0)
        rightStick = (0, 0)
        ojdFeedConnected = false
    }

    private func consume(_ data: Data) {
        buffer.append(data)
        while let newlineRange = buffer.range(of: Data([0x0A])) {
            let lineData = buffer.subdata(in: buffer.startIndex..<newlineRange.lowerBound)
            buffer.removeSubrange(buffer.startIndex..<newlineRange.upperBound)
            guard !lineData.isEmpty,
                  let json = try? JSONSerialization.jsonObject(with: lineData) as? [String: Any],
                  let event = ReceiverEvent(json: json)
            else { continue }
            handle(event)
        }
    }

    private func handle(_ event: ReceiverEvent) {
        switch event {
        case .listening(let port, let code):
            connection = .waitingForSwitch(port: port, code: code)
        case .paired(let peer):
            connection = .paired(peer: peer)
        case .rejected:
            break // surfaced in mac-receiver's own log; nothing actionable here yet
        case .state(_, let buttons, let lx, let ly, let rx, let ry):
            heldButtons = Set(buttons)
            leftStick = (Double(lx) / 32768.0, Double(ly) / 32768.0)
            rightStick = (Double(rx) / 32768.0, Double(ry) / 32768.0)
        case .timeout:
            heldButtons = []
            leftStick = (0, 0)
            rightStick = (0, 0)
        case .feedConnected:
            ojdFeedConnected = true
        case .feedError(let message):
            ojdFeedConnected = false
            lastError = message
        case .rumble:
            break
        }
    }
}
