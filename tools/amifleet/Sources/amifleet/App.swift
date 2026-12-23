// App.swift — amifleet entry point. Three window kinds: the fleet board,
// a detail (report + shell) window per machine, and a live screen per machine.

import SwiftUI

@main
struct AmifleetApp: App {
    @NSApplicationDelegateAdaptor(AppDelegate.self) var appDelegate
    @StateObject private var fleet = Fleet()

    var body: some Scene {
        Window("amifleet — Amiga fleet", id: "fleet") {
            FleetView()
                .environmentObject(fleet)
                .themedWindow()
        }
        .defaultSize(width: 720, height: 420)
        .commands { ThemeCommands() }

        Settings { SettingsView().themedWindow() }

        WindowGroup("Machine", id: "detail", for: UUID.self) { $id in
            if let m = fleet.machine(id) {
                DetailView(machine: m)
                    .environmentObject(fleet)
                    .themedWindow()
            }
        }
        .defaultSize(width: 640, height: 520)

        WindowGroup("Screen", id: "screen", for: UUID.self) { $id in
            if let m = fleet.machine(id) {
                ScreenView(machine: m)
                    .environmentObject(fleet)
                    .themedWindow()
            }
        }
        .defaultSize(width: 980, height: 620)

        WindowGroup("VNC", id: "vnc", for: UUID.self) { $id in
            if let m = fleet.machine(id) {
                RFBView(machine: m)
                    .environmentObject(fleet)
                    .themedWindow()
            }
        }
        .defaultSize(width: 1000, height: 640)
    }
}

final class AppDelegate: NSObject, NSApplicationDelegate {
    func applicationDidFinishLaunching(_ notification: Notification) {
        // `swift run` starts us as a bare executable; claim a real UI presence.
        NSApp.setActivationPolicy(.regular)
        NSApp.appearance = Theme.saved.appearance
        NSApp.activate(ignoringOtherApps: true)
    }
}
