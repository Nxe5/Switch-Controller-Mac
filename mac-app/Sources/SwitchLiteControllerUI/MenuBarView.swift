import SwiftUI

private let allButtons = [
    "UP", "DOWN", "LEFT", "RIGHT",
    "MINUS", "PLUS", "L3", "R3",
    "L", "R", "ZL", "ZR",
    "A", "B", "X", "Y",
]

struct MenuBarView: View {
    @ObservedObject var state: ReceiverState

    var body: some View {
        VStack(alignment: .leading, spacing: 12) {
            statusSection
            Divider()
            HStack(spacing: 24) {
                StickView(label: "L", x: state.leftStick.x, y: state.leftStick.y)
                StickView(label: "R", x: state.rightStick.x, y: state.rightStick.y)
            }
            .frame(maxWidth: .infinity, alignment: .center)
            Divider()
            ButtonGridView(held: state.heldButtons)
            Divider()
            controls
            if let error = state.lastError {
                Text(error)
                    .font(.caption)
                    .foregroundStyle(.red)
                    .lineLimit(3)
            }
        }
        .padding(14)
        .frame(width: 260)
    }

    @ViewBuilder
    private var statusSection: some View {
        switch state.connection {
        case .stopped:
            Label("Not running", systemImage: "stop.circle")
                .foregroundStyle(.secondary)
        case .waitingForSwitch(let port, let code):
            VStack(alignment: .leading, spacing: 2) {
                Label("Waiting for Switch on port \(port)", systemImage: "wifi.exclamationmark")
                    .foregroundStyle(.orange)
                Text("Pairing code: \(code)")
                    .font(.system(.body, design: .monospaced).bold())
            }
        case .paired(let peer):
            VStack(alignment: .leading, spacing: 2) {
                Label("Connected", systemImage: "gamecontroller.fill")
                    .foregroundStyle(.green)
                Text(peer).font(.caption).foregroundStyle(.secondary)
            }
        }
        if state.ojdFeedConnected {
            Label("Virtual gamepad active", systemImage: "cpu")
                .font(.caption)
                .foregroundStyle(.blue)
        }
    }

    private var controls: some View {
        HStack {
            if state.connection == .stopped {
                Button("Connect") { state.start() }
            } else {
                Button("Disconnect") { state.stop() }
            }
            Spacer()
            Button("Quit") { NSApplication.shared.terminate(nil) }
        }
    }
}

private struct StickView: View {
    let label: String
    let x: Double
    let y: Double
    private let size: CGFloat = 64

    var body: some View {
        VStack(spacing: 4) {
            ZStack {
                Circle().strokeBorder(.secondary, lineWidth: 1)
                Circle()
                    .fill(Color.accentColor)
                    .frame(width: 10, height: 10)
                    // Screen y increases downward; stick y increases upward, so flip it.
                    .offset(x: x * (size / 2 - 5), y: -y * (size / 2 - 5))
            }
            .frame(width: size, height: size)
            Text(label).font(.caption).foregroundStyle(.secondary)
        }
    }
}

private struct ButtonGridView: View {
    let held: Set<String>
    private let columns = Array(repeating: GridItem(.flexible(), spacing: 4), count: 4)

    var body: some View {
        LazyVGrid(columns: columns, spacing: 4) {
            ForEach(allButtons, id: \.self) { name in
                Text(name)
                    .font(.system(size: 10, weight: .medium, design: .monospaced))
                    .padding(.vertical, 4)
                    .frame(maxWidth: .infinity)
                    .background(held.contains(name) ? Color.accentColor : Color.secondary.opacity(0.15))
                    .foregroundStyle(held.contains(name) ? Color.white : Color.secondary)
                    .clipShape(RoundedRectangle(cornerRadius: 4))
            }
        }
    }
}
