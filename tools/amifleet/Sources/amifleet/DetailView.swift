// DetailView.swift — one machine up close: the INFO report, and a shell that
// EXECs AmigaDOS commands and shows rc + captured output.

import SwiftUI
import AmigaKit

struct DetailView: View {
    @Environment(\.theme) private var theme
    @Environment(\.language) private var t
    @EnvironmentObject var fleet: Fleet
    let machine: Machine

    @State private var command = ""
    @State private var transcript: [ShellEntry] = []
    @State private var running = false

    struct ShellEntry: Identifiable {
        let id = UUID()
        let command: String
        let rc: Int32
        let output: String
    }

    var body: some View {
        VStack(spacing: 0) {
            header
            HSplitView {
                report
                    .frame(minWidth: 230, maxWidth: 320)
                shell
                    .frame(minWidth: 300, maxWidth: .infinity)
            }
        }
        .background(theme.background)
        .navigationTitle("\(machine.name) — \(machine.host)")
    }

    private var status: MachineStatus { fleet.status[machine.id] ?? MachineStatus() }

    private var header: some View {
        HStack(spacing: 8) {
            Circle().fill(status.online ? .green : .red).frame(width: 9, height: 9)
            Text("\(machine.name)  ·  \(status.agent)").font(theme.font(12)).bold()
                .titleText()
            Spacer()
            Button(t("Unfreeze IMP", "IMP lösen")) { unfreezeIMP() }
                .themedButton()
                .disabled(!status.online || running)
                .help(t("Drop the imp3 player task to priority -1 so a spinning "
                        + "UI cannot starve the MP3 decoder (needs agent 0.12+)",
                        "Setzt den imp3-Player auf Priorität -1, damit eine hängende "
                        + "Oberfläche den MP3-Decoder nicht ausbremst (ab Agent 0.12)"))
            Button(t("Refresh", "Aktualisieren")) { fleet.refreshNow() }.themedButton()
        }
        .padding(8)
        .titleBar(active: status.online)
    }

    private var report: some View {
        ScrollView {
            VStack(alignment: .leading, spacing: 4) {
                Text(t("Report", "Bericht")).font(theme.font(12)).bold().padding(.bottom, 2)
                ForEach(status.info.sorted(by: { $0.key < $1.key }), id: \.key) { key, value in
                    VStack(alignment: .leading, spacing: 0) {
                        Text(key).font(theme.font(10)).foregroundColor(theme.secondaryText)
                        Text(value).font(theme.font(11)).foregroundColor(theme.text)
                            .textSelection(.enabled)
                    }
                    .padding(.bottom, 3)
                }
                if let seen = status.lastSeen {
                    Text(t("last seen \(seen.formatted(date: .omitted, time: .standard))", "zuletzt gesehen \(seen.formatted(date: .omitted, time: .standard))"))
                        .font(theme.font(10)).foregroundColor(theme.secondaryText).padding(.top, 4)
                }
            }
            .frame(maxWidth: .infinity, alignment: .leading)
            .padding(10)
        }
        .background(theme.inset(0.4))
        .bevel(sunken: true)
        .padding(8)
    }

    private var shell: some View {
        VStack(spacing: 0) {
            ScrollViewReader { proxy in
                ScrollView {
                    VStack(alignment: .leading, spacing: 8) {
                        if transcript.isEmpty {
                            Text(t("AmigaDOS shell — commands run on \(machine.name) via EXEC.", "AmigaDOS-Shell: Befehle laufen per EXEC auf \(machine.name)."))
                                .font(theme.font(11)).foregroundColor(theme.secondaryText)
                        }
                        ForEach(transcript) { e in
                            VStack(alignment: .leading, spacing: 2) {
                                Text("> \(e.command)").font(theme.mono(11)).bold()
                                    .foregroundColor(theme.accent)
                                Text(e.output.isEmpty ? t("(no output)", "(keine Ausgabe)") : e.output)
                                    .font(theme.mono(11)).foregroundColor(theme.text)
                                    .textSelection(.enabled)
                                if e.rc != 0 {
                                    Text("rc \(e.rc)").font(theme.font(10)).foregroundColor(theme.error)
                                }
                            }
                            .id(e.id)
                        }
                    }
                    .frame(maxWidth: .infinity, alignment: .leading)
                    .padding(10)
                }
                .onChange(of: transcript.count) { _ in
                    if let last = transcript.last { proxy.scrollTo(last.id, anchor: .bottom) }
                }
            }
            .background(theme.inset(0.55))
            .bevel(sunken: true)

            HStack(spacing: 8) {
                Text(running ? "…" : ">").font(theme.mono(12)).bold()
                TextField(t("Dir SYS: — press Return", "Dir SYS: und Return drücken"), text: $command)
                    .textFieldStyle(.plain)
                    .font(theme.mono(12))
                    .onSubmit(run)
                    .disabled(running)
            }
            .padding(8)
            .background(theme.inset(0.7))
            .bevel(sunken: true)
        }
        .padding(8)
    }

    // The channel-lore IMP freeze fix, one click: imp3 occasionally spins at
    // 100% CPU and, at priority 0, starves its own MP3 decoder. Dropping the
    // player task to -1 lets the decoder keep running through the bug
    // (yelworC's remedy). Runs as ARexx against the agent's AMIAGENT port,
    // so it reaches Workbench-started tasks that ChangeTaskPri cannot.
    private func unfreezeIMP() {
        guard !running else { return }
        running = true
        Task {
            defer { running = false }
            let script = """
            options results
            if ~show('P','AMIAGENT') then return 'no AMIAGENT port - needs amiagent 0.12+'
            address 'AMIAGENT'
            'TASKPRI "imp3" -1'
            if rc = 5 then return 'no imp3 task running on this machine'
            if rc ~= 0 then return 'TASKPRI failed, rc=' || rc
            return 'decoder protected: ' || result
            """
            do {
                let (rc, out) = try await machine.client.arexx(script)
                transcript.append(ShellEntry(command: t("Unfreeze IMP", "IMP lösen"), rc: rc,
                    output: out.trimmingCharacters(in: .whitespacesAndNewlines)))
            } catch {
                transcript.append(ShellEntry(command: t("Unfreeze IMP", "IMP lösen"), rc: -1,
                    output: error.localizedDescription))
            }
        }
    }

    private func run() {
        let cmd = command.trimmingCharacters(in: .whitespaces)
        guard !cmd.isEmpty, !running else { return }
        command = ""
        running = true
        Task {
            defer { running = false }
            do {
                let (rc, out) = try await machine.client.exec(cmd)
                transcript.append(ShellEntry(command: cmd, rc: rc,
                    output: out.trimmingCharacters(in: .whitespacesAndNewlines)))
            } catch {
                transcript.append(ShellEntry(command: cmd, rc: -1,
                    output: error.localizedDescription))
            }
        }
    }
}
