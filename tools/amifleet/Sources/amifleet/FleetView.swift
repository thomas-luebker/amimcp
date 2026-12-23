// FleetView.swift — the board: one beveled tile per Amiga, Apple-Remote-
// Desktop style, dressed like a Workbench 3.x window.

import SwiftUI
import AmigaKit

struct FleetView: View {
    @Environment(\.theme) private var theme
    @Environment(\.language) private var t
    @EnvironmentObject var fleet: Fleet
    @Environment(\.openWindow) private var openWindow
    @State private var editing: Machine?          // nil = closed; .some = sheet
    @State private var addingNew = false
    @State private var scanSheet = false
    @State private var forgetting: Machine?       // confirming "Forget certificate"

    private let columns = [GridItem(.adaptive(minimum: 300), spacing: 12)]

    var body: some View {
        VStack(spacing: 0) {
            HStack(spacing: 8) {
                Text("amifleet").font(theme.font(13)).titleText().bold()
                Text(t("\(fleet.machines.count) machine\(fleet.machines.count == 1 ? "" : "s"), \(onlineCount) online",
                       "\(fleet.machines.count) Rechner, \(onlineCount) online"))
                    .font(theme.font(11)).titleText(secondary: true)
                Spacer()
                Button(fleet.scanning ? t("Scanning…", "Suche läuft…") : t("Scan LAN", "LAN durchsuchen")) { scanSheet = true }
                    .themedButton().disabled(fleet.scanning)
                Button(t("Add…", "Hinzufügen…")) { addingNew = true }.themedButton()
                Button(t("Refresh", "Aktualisieren")) { fleet.refreshNow() }.themedButton()
            }
            .padding(8)
            .titleBar()

            if let problem = fleet.storageProblem {
                Text("Tokens: \(problem)").font(theme.font(11)).foregroundColor(.black)
                    .frame(maxWidth: .infinity, alignment: .leading)
                    .padding(6).background(theme.warning)
            }

            if fleet.machines.isEmpty {
                EmptyFleetView(scan: { scanSheet = true }, add: { addingNew = true },
                               scanning: fleet.scanning)
            } else {
                ScrollView {
                    LazyVGrid(columns: columns, spacing: 12) {
                        ForEach(fleet.machines) { m in
                            MachineTile(machine: m, status: fleet.status[m.id] ?? MachineStatus())
                                .contextMenu {
                                    Button(t("Open Screen", "Bildschirm öffnen")) { openWindow(id: "screen", value: m.id) }
                                    Button(t("Open VNC", "VNC öffnen")) { openWindow(id: "vnc", value: m.id) }
                                    Button(t("Report & Shell", "Bericht & Shell")) { openWindow(id: "detail", value: m.id) }
                                    Button(t("Edit…", "Bearbeiten…")) { editing = m }
                                    if m.client.hasPinnedCertificate {
                                        Button(t("Forget certificate…", "Zertifikat vergessen…")) { forgetting = m }
                                    }
                                    Divider()
                                    Button(t("Remove", "Entfernen"), role: .destructive) { fleet.remove(m) }
                                }
                        }
                    }
                    .padding(12)
                }
            }
        }
        .background(theme.background)
        .navigationTitle(t("amifleet — Amiga fleet", "amifleet — Amiga-Flotte"))
        .sheet(isPresented: $addingNew) { MachineSheet(existing: nil) }
        .sheet(item: $editing) { m in MachineSheet(existing: m) }
        .sheet(isPresented: $scanSheet) { ScanSheet() }
        .alert(t("Forget the TLS certificate of \(forgetting?.name ?? "")?", "TLS-Zertifikat von \(forgetting?.name ?? "") vergessen?"),
               isPresented: Binding(get: { forgetting != nil }, set: { if !$0 { forgetting = nil } }),
               presenting: forgetting) { m in
            Button(t("Forget", "Vergessen"), role: .destructive) { m.client.forgetCertificate(); fleet.refreshNow() }
            Button(t("Cancel", "Abbrechen"), role: .cancel) {}
        } message: { _ in
            Text(t("Do this only if you reinstalled the agent or removed its TLS. "
                   + "amifleet will trust the next certificate it sees, or connect unencrypted if there is none.",
                   "Nur sinnvoll, wenn du den Agenten neu installiert oder sein TLS entfernt hast. "
                   + "amifleet vertraut dann dem nächsten Zertifikat oder verbindet sich unverschlüsselt, wenn es keines gibt."))
        }
    }

    private var onlineCount: Int {
        fleet.machines.filter { fleet.status[$0.id]?.online == true }.count
    }
}

struct EmptyFleetView: View {
    @Environment(\.theme) private var theme
    @Environment(\.language) private var t
    let scan: () -> Void
    let add: () -> Void
    let scanning: Bool

    var body: some View {
        VStack(spacing: 14) {
            Spacer()
            Image(systemName: "desktopcomputer").font(.system(size: 48))
                .foregroundColor(theme.accent)
            Text(t("No machines yet", "Noch keine Rechner")).font(theme.font(15)).bold()
            Text(t("""
                 amifleet talks straight to the amiagent daemon on each Amiga —
                 there is no server to install. Start amiagent on a machine
                 (with a token), then find it here.
                 """, """
                 amifleet spricht direkt mit dem Dienst amiagent auf jedem Amiga,
                 ein Server ist nicht nötig. Starte amiagent auf einem Rechner
                 (mit Token) und suche ihn dann hier.
                 """))
                .font(theme.font(11)).foregroundColor(theme.secondaryText)
                .multilineTextAlignment(.center)
                .fixedSize(horizontal: false, vertical: true)
                // Fixed, not maxWidth: the window's minimum height is measured at
                // the narrowest width, where this would wrap to one letter a line.
                .frame(width: 380)
            HStack(spacing: 10) {
                Button(scanning ? t("Scanning…", "Suche läuft…") : t("Scan my network", "Netzwerk durchsuchen")) { scan() }
                    .themedButton().disabled(scanning)
                Button(t("Add a machine…", "Rechner hinzufügen…")) { add() }.themedButton()
            }
            Spacer()
        }
        .frame(maxWidth: .infinity, maxHeight: .infinity)
    }
}

struct MachineTile: View {
    @Environment(\.theme) private var theme
    @Environment(\.language) private var t
    @EnvironmentObject var fleet: Fleet
    @Environment(\.openWindow) private var openWindow
    let machine: Machine
    let status: MachineStatus

    var body: some View {
        VStack(spacing: 0) {
            // title strip, like a WB window drag bar
            HStack(spacing: 6) {
                Circle().fill(status.online ? .green : .red)
                    .frame(width: 9, height: 9)
                    .overlay(Circle().stroke(theme.outline, lineWidth: 0.5))
                Text(machine.name).font(theme.font(12)).bold().titleText()
                Text(machine.host).font(theme.font(10)).titleText(secondary: true)
                Spacer()
                if status.online, let tls = status.encrypted {
                    Image(systemName: tls ? "lock.fill" : "lock.open")
                        .font(.system(size: 9)).titleText(secondary: true)
                        .help(tls ? t("Encrypted (TLS, pinned certificate)", "Verschlüsselt (TLS, bekanntes Zertifikat)")
                                  : t("Not encrypted — token and data travel in cleartext", "Nicht verschlüsselt: Token und Daten gehen im Klartext übers Netz"))
                }
                if let ms = status.latencyMs {
                    Text("\(ms) ms").font(theme.font(10)).titleText(secondary: true)
                }
            }
            .padding(.horizontal, 8).padding(.vertical, 5)
            .titleBar(active: status.online)

            HStack(alignment: .top, spacing: 10) {
                Image(systemName: "desktopcomputer")
                    .font(.system(size: 34))
                    .foregroundColor(status.online ? theme.accent : theme.disabled)
                    .frame(width: 52, height: 52)
                    .background(theme.inset(0.35))
                    .bevel(sunken: true)

                VStack(alignment: .leading, spacing: 3) {
                    row("Agent", status.agent)
                    row("CPU", "\(status.cpu)  KS \(status.kickstart)")
                    row("RAM", status.ramLine())
                    if !status.online, let err = status.lastError {
                        Text(err).font(theme.font(10)).foregroundColor(theme.error)
                            .lineLimit(2)
                    }
                }
                Spacer(minLength: 0)
            }
            .padding(8)

            HStack(spacing: 8) {
                Button(t("Screen", "Bildschirm")) { openWindow(id: "screen", value: machine.id) }
                    .themedButton().disabled(!status.online)
                Button("VNC") { openWindow(id: "vnc", value: machine.id) }
                    .themedButton().disabled(!status.online)
                    .help(t("Native VNC view (starts AmiVNC and renders it in amifleet)", "Eigene VNC-Ansicht (startet AmiVNC und zeigt es in amifleet)"))
                Button(t("Report", "Bericht")) { openWindow(id: "detail", value: machine.id) }
                    .themedButton()
                Spacer()
            }
            .padding(.horizontal, 8).padding(.bottom, 8)
        }
        .background(theme.card)
        .bevel()
    }

    private func row(_ label: String, _ value: String) -> some View {
        HStack(spacing: 6) {
            Text(label).font(theme.font(11)).foregroundColor(theme.secondaryText)
                .frame(width: 44, alignment: .leading)
            Text(value).font(theme.font(11)).foregroundColor(theme.text)
                .lineLimit(1).truncationMode(.middle)
        }
    }
}

/// Add a new machine, or edit an existing one (`existing != nil`).
struct MachineSheet: View {
    @Environment(\.theme) private var theme
    @Environment(\.language) private var t
    @EnvironmentObject var fleet: Fleet
    @Environment(\.dismiss) private var dismiss
    let existing: Machine?

    @State private var name: String
    @State private var host: String
    @State private var port: String
    @State private var token: String

    init(existing: Machine?) {
        self.existing = existing
        _name = State(initialValue: existing?.name ?? "")
        _host = State(initialValue: existing?.host ?? "")
        _port = State(initialValue: String(existing?.port ?? 7846))
        _token = State(initialValue: existing?.token ?? "")
    }

    var body: some View {
        VStack(alignment: .leading, spacing: 10) {
            Text(existing == nil ? t("Add a machine", "Rechner hinzufügen") : t("Edit machine", "Rechner bearbeiten")).font(theme.font(13)).bold()
            Grid(alignment: .leading, horizontalSpacing: 8, verticalSpacing: 6) {
                GridRow { Text("Name").font(theme.font()); TextField("A1200", text: $name).themedField() }
                GridRow { Text("Host").font(theme.font()); TextField("192.168.0.x", text: $host).themedField() }
                GridRow { Text("Port").font(theme.font()); TextField("7846", text: $port).themedField() }
                GridRow { Text("Token").font(theme.font()); TextField(t("your agent's token", "Token deines Agenten"), text: $token).themedField() }
            }
            Text(LocalizedStringKey(t("The token is whatever you passed to `amiagent TOKEN=…`. Leave blank only if the agent runs open.",
                                      "Das Token ist der Wert aus `amiagent TOKEN=…`. Nur leer lassen, wenn der Agent ohne Token läuft.")))
                .font(theme.font(10)).foregroundColor(theme.secondaryText)
                .fixedSize(horizontal: false, vertical: true)
            HStack {
                Spacer()
                Button(t("Cancel", "Abbrechen")) { dismiss() }.themedButton()
                Button(existing == nil ? t("Add", "Hinzufügen") : t("Save", "Sichern")) {
                    let m = Machine(id: existing?.id ?? UUID(),
                                    name: name.isEmpty ? host : name, host: host,
                                    port: UInt16(port) ?? 7846, token: token)
                    if existing == nil { fleet.add(m) } else { fleet.update(m) }
                    dismiss()
                }
                .themedButton()
                .disabled(host.isEmpty)
            }
        }
        .padding(16)
        .frame(width: 400)
        .background(theme.background)
    }
}

/// Scan the Mac's own subnet(s) for agents, tagging found machines with a token.
struct ScanSheet: View {
    @Environment(\.theme) private var theme
    @Environment(\.language) private var t
    @EnvironmentObject var fleet: Fleet
    @Environment(\.dismiss) private var dismiss
    @State private var token = ""

    var body: some View {
        VStack(alignment: .leading, spacing: 10) {
            Text(t("Scan for Amigas", "Amigas suchen")).font(theme.font(13)).bold()
            Text(t("""
                 Sweeps this Mac's local network for agents on port 7846.
                 Enter the token your agents use so amifleet can talk to them —
                 leave it blank if they run without one.
                 """, """
                 Durchsucht das lokale Netzwerk dieses Macs nach Agenten auf Port 7846.
                 Gib das Token deiner Agenten ein, damit amifleet mit ihnen sprechen
                 kann. Laufen sie ohne Token, lass das Feld leer.
                 """))
                .font(theme.font(11)).foregroundColor(theme.secondaryText)
                .fixedSize(horizontal: false, vertical: true)
            HStack {
                Text("Token").font(theme.font())
                TextField(t("your agent's token", "Token deines Agenten"), text: $token).themedField()
            }
            HStack {
                Spacer()
                Button(t("Cancel", "Abbrechen")) { dismiss() }.themedButton()
                Button(t("Scan", "Suchen")) { fleet.scan(token: token); dismiss() }.themedButton()
            }
        }
        .padding(16)
        .frame(width: 420)
        .background(theme.background)
    }
}
