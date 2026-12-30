// InspectorView.swift — the "amiinspect" panel: the frontmost screen's window/
// gadget tree beside the live view. Click a gadget row to drive the Amiga by
// object (uiClick). The analog of AmiPilot's inspector, on the Mac side.

import SwiftUI
import AmigaKit

struct InspectorPanel: View {
    @Environment(\.theme) private var theme
    @Environment(\.language) private var t
    let client: AmigaClient
    /// Called after an action so the live screen pulls a fresh frame.
    var onAction: () -> Void = {}

    @State private var tree = FleetUITree(screen: "", windows: [])
    @State private var status = Language.t("Loading object tree…", "Objektbaum wird geladen…")
    @State private var busy = false

    var body: some View {
        VStack(spacing: 0) {
            HStack(spacing: 6) {
                Text("Inspector").font(theme.font(12)).bold().titleText()
                if !tree.screen.isEmpty {
                    Text(tree.screen).font(theme.font(9)).titleText(secondary: true)
                        .lineLimit(1)
                }
                Spacer()
                Button(busy ? "…" : t("Refresh", "Aktualisieren")) { load() }
                    .themedButton().disabled(busy)
            }
            .padding(6)
            .titleBar()

            if tree.windows.isEmpty {
                Text(status).font(theme.font(11)).foregroundColor(theme.secondaryText)
                    .multilineTextAlignment(.center).padding()
                    .frame(maxWidth: .infinity, maxHeight: .infinity)
            } else {
                ScrollView {
                    VStack(alignment: .leading, spacing: 6) {
                        ForEach(tree.windows) { win in
                            VStack(alignment: .leading, spacing: 1) {
                                HStack(spacing: 4) {
                                    if win.active {
                                        Circle().fill(.green).frame(width: 7, height: 7)
                                    }
                                    Text(win.displayTitle).font(theme.font(11)).bold()
                                        .foregroundColor(theme.text).lineLimit(1)
                                }
                                .padding(.horizontal, 6).padding(.vertical, 3)
                                .frame(maxWidth: .infinity, alignment: .leading)
                                .background(theme.section)

                                ForEach(win.gadgets) { g in
                                    GadgetRow(gadget: g) { act(win, g) }
                                }
                            }
                            .bevel()
                        }
                    }
                    .padding(8)
                }
            }
        }
        .frame(width: 300)
        .background(theme.background)
        .onAppear { load() }
    }

    private func load() {
        busy = true
        Task {
            defer { busy = false }
            do {
                let text = try await client.uiTree()
                tree = FleetUITree.parse(text)
                if tree.windows.isEmpty { status = t("No standard-GUI windows on the frontmost screen.", "Keine Standard-Fenster auf dem vordersten Bildschirm.") }
            } catch {
                status = error.localizedDescription
            }
        }
    }

    private func act(_ win: FleetUIWindow, _ g: FleetUIGadget) {
        busy = true
        Task {
            defer { busy = false }
            _ = try? await client.uiClick(gadget: g.selector, window: win.title)
            onAction()
            try? await Task.sleep(nanoseconds: 400_000_000)
            load()
        }
    }
}

/// One clickable gadget row: role tag, label/value, and a hint of its bounds.
struct GadgetRow: View {
    @Environment(\.theme) private var theme
    @Environment(\.language) private var t
    let gadget: FleetUIGadget
    let action: () -> Void

    var body: some View {
        Button(action: action) {
            HStack(spacing: 6) {
                Text(gadget.kind).font(theme.font(9))
                    .foregroundColor(theme.accent).frame(width: 62, alignment: .leading)
                Text(gadget.display).font(theme.font(11)).foregroundColor(theme.text)
                    .lineLimit(1)
                Spacer(minLength: 4)
                if gadget.state != "-" {
                    Text(gadget.state).font(theme.font(9)).foregroundColor(theme.secondaryText)
                }
            }
            .padding(.horizontal, 6).padding(.vertical, 2)
            .frame(maxWidth: .infinity, alignment: .leading)
            .contentShape(Rectangle())
        }
        .buttonStyle(.plain)
        .help(t("Click \(gadget.display) on the Amiga (\(gadget.x),\(gadget.y) \(gadget.w)×\(gadget.h))", "\(gadget.display) auf dem Amiga anklicken (\(gadget.x),\(gadget.y) \(gadget.w)×\(gadget.h))"))
    }
}
