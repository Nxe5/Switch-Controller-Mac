import SwiftUI

@main
struct SwitchLiteControllerApp: App {
    @StateObject private var receiverState = ReceiverState()

    var body: some Scene {
        MenuBarExtra("Switch Lite Controller", systemImage: "gamecontroller") {
            MenuBarView(state: receiverState)
        }
        .menuBarExtraStyle(.window)
    }
}
