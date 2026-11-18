import AppKit
import SwiftUI

struct ContentView: View {
    @EnvironmentObject var model: AppModel
    @State private var downloadGame: GameState?

    var body: some View {
        VStack(spacing: 0) {
            HStack(alignment: .firstTextBaseline) {
                Text("Deus Ex").font(.system(size: 26, weight: .heavy))
                Text("Launcher").font(.system(size: 26, weight: .light)).foregroundStyle(.secondary)
                Spacer()
                Button { model.refresh(); model.scanProcesses() } label: {
                    Label("Aktualisieren", systemImage: "arrow.clockwise")
                }
                SettingsLink14()
            }
            .padding(.horizontal, 20).padding(.vertical, 14)
            Divider()
            ScrollView {
                VStack(spacing: 8) {
                    ForEach(model.games) { g in
                        GameRow(game: g, run: model.runs[g.def.key] ?? RunInfo(), download: { downloadGame = g })
                    }
                }
                .padding(16)
            }
            Divider()
            Footer()
        }
        .frame(minWidth: 820, minHeight: 680)
        .sheet(item: $downloadGame) { g in DownloadSheet(game: g) }
    }
}

/// Opens the Settings scene (SettingsLink needs macOS 14).
struct SettingsLink14: View {
    var body: some View {
        if #available(macOS 14, *) {
            SettingsLink { Label("Einstellungen", systemImage: "gearshape") }
        } else {
            Button {
                NSApp.sendAction(Selector(("showSettingsWindow:")), to: nil, from: nil)
            } label: { Label("Einstellungen", systemImage: "gearshape") }
        }
    }
}

struct Badge: View {
    let text: String
    let color: Color
    var help: String = ""
    var body: some View {
        Text(text)
            .font(.caption.weight(.semibold))
            .padding(.horizontal, 8).padding(.vertical, 3)
            .background(Capsule().fill(color.opacity(0.18)))
            .foregroundStyle(color)
            .help(help)
    }
}

struct GameRow: View {
    @EnvironmentObject var model: AppModel
    let game: GameState
    let run: RunInfo
    let download: () -> Void
    @State private var confirmStop = false

    init(game: GameState, run: RunInfo, download: @escaping () -> Void) {
        self.game = game
        self.run = run
        self.download = download
    }

    private var loaderColor: Color {
        switch game.def.loader {
        case .playable: return .green
        case .experimental: return .orange
        case .unsupported: return .gray
        }
    }
    private var ownershipColor: Color {
        switch game.ownership {
        case .owned: return .green
        case .likely: return .teal
        case .unknown: return .gray
        }
    }

    var body: some View {
        HStack(alignment: .top, spacing: 16) {
            Text(String(game.def.year))
                .font(.system(size: 28, weight: .bold, design: .rounded))
                .monospacedDigit()
                .foregroundStyle(.secondary)
                .fixedSize()
                .frame(width: 80, alignment: .leading)

            VStack(alignment: .leading, spacing: 4) {
                Text(game.def.title).font(.headline)
                Text("Steam \(String(game.def.appID)) · \(game.def.platform.label) · \(game.def.engine)")
                    .font(.caption).foregroundStyle(.secondary)
                HStack(spacing: 6) {
                    Badge(text: game.installLabel, color: game.installed ? .blue : .gray,
                          help: game.locations.map { "\($0.kindLabel): \($0.root)\($0.complete ? "" : " (unvollständig)")" }
                            .joined(separator: "\n"))
                    Badge(text: game.def.loader.label, color: loaderColor, help: game.def.loader.detail)
                    Badge(text: game.ownership.label, color: ownershipColor, help: game.ownership.reason)
                    if run.running {
                        Badge(text: runningText, color: .green)
                    }
                }
                if let c = game.chosen {
                    Text("\(game.def.loader.canStart ? "Start aus" : "Installiert in") \(abbreviate(c.root))")
                        .font(.caption2).foregroundStyle(.secondary).lineLimit(1).truncationMode(.middle)
                }
                if let e = model.lastExit[game.def.key] {
                    Text("Zuletzt beendet: \(e)").font(.caption2).foregroundStyle(.secondary)
                }
            }
            Spacer(minLength: 8)

            VStack(alignment: .trailing, spacing: 6) {
                if run.running {
                    Button(role: .destructive) { confirmStop = true } label: { Label("Beenden", systemImage: "stop.fill") }
                        .confirmationDialog("\(game.def.title) beenden?", isPresented: $confirmStop) {
                            Button("Beenden (SIGTERM)", role: .destructive) { model.stop(game) }
                        } message: {
                            Text("Nicht gespeicherter Fortschritt geht verloren. Vorher im Spiel speichern.")
                        }
                } else if !game.def.loader.canStart {
                    Button {} label: { Label("Nicht unterstützt", systemImage: "nosign").frame(minWidth: 90) }
                        .disabled(true)
                } else {
                    Button { model.start(game) } label: { Label("Starten", systemImage: "play.fill").frame(minWidth: 90) }
                        .buttonStyle(.borderedProminent)
                        .disabled(game.plan == nil)
                        .help(game.plan?.display ?? (game.problem ?? ""))
                }
                if let p = game.problem, game.plan == nil, game.def.loader.canStart {
                    Text(p).font(.caption2).foregroundStyle(.secondary)
                }
                HStack(spacing: 6) {
                    Button("Log") { model.openLog(game.def.key) }
                        .disabled(model.logPath(for: game.def.key) == nil)
                    Button("Download…", action: download)
                        .help(game.installed ? "Erneut herunterladen / prüfen (validate)" : "Herunterladen")
                    if let c = game.chosen ?? game.locations.first {
                        Button { model.reveal(c.root) } label: { Image(systemName: "folder") }.help("Im Finder zeigen")
                    }
                }
                .controlSize(.small)
            }
        }
        .padding(.horizontal, 14).padding(.vertical, 10)
        .background(RoundedRectangle(cornerRadius: 10).fill(Color(nsColor: .controlBackgroundColor)))
        .overlay(RoundedRectangle(cornerRadius: 10).stroke(run.running ? Color.green.opacity(0.6) : Color.primary.opacity(0.08)))
    }

    private var runningText: String {
        if !run.loaderPIDs.isEmpty {
            return "läuft · PID " + run.loaderPIDs.map(String.init).joined(separator: ", ")
        }
        return "wird gebaut/gestartet · PID \(run.ownPID ?? 0)"
    }
}

struct Footer: View {
    @EnvironmentObject var model: AppModel
    var body: some View {
        VStack(alignment: .leading, spacing: 4) {
            if let m = model.message {
                Text(m).font(.callout).lineLimit(2).textSelection(.enabled)
            }
            HStack(spacing: 14) {
                Label(model.steamUser.map { "Steam-Konto: \($0.accountName)" } ?? "Kein Steam-Konto gefunden",
                      systemImage: "person.crop.circle")
                Label(model.steamcmd.map { "steamcmd: \(abbreviate($0))" } ?? "steamcmd nicht gefunden",
                      systemImage: "terminal")
                Label("Repo: \(abbreviate(model.repoPath))", systemImage: "hammer")
                Spacer()
                Button("Logs") { model.openLogFolder() }.controlSize(.small)
            }
            .font(.caption).foregroundStyle(.secondary).lineLimit(1)
        }
        .padding(.horizontal, 20).padding(.vertical, 10)
    }
}

struct DownloadSheet: View {
    @EnvironmentObject var model: AppModel
    @Environment(\.dismiss) private var dismiss
    let game: GameState
    @State private var method: DownloadMethod = .steamcmd
    @State private var account = ""
    @State private var target = ""
    @State private var confirm = false

    init(game: GameState) { self.game = game }

    var body: some View {
        VStack(alignment: .leading, spacing: 12) {
            Text("\(game.def.title) herunterladen").font(.title3.bold())
            if game.def.platform == .mac {
                Picker("Weg", selection: $method) {
                    Text("Steam-Client (Steam-Bibliothek)").tag(DownloadMethod.steamClient)
                    Text("steamcmd (macOS-Depots nach games/)").tag(DownloadMethod.steamcmd)
                }
                .pickerStyle(.radioGroup)
            } else {
                Text("Windows-Spiel: Download der Windows-Depots mit steamcmd.").font(.callout)
            }
            if method == .steamcmd {
                Grid(alignment: .leading) {
                    GridRow {
                        Text("Steam-Konto")
                        TextField("Kontoname", text: $account).textFieldStyle(.roundedBorder)
                    }
                    GridRow {
                        Text("Ziel")
                        TextField("Ordner", text: $target).textFieldStyle(.roundedBorder)
                    }
                }
                Text("Anmeldung und Download laufen in einem steamcmd-Aufruf im Terminal. Passwort und Steam Guard fragt steamcmd dort selbst ab; der Launcher speichert keine Zugangsdaten.")
                    .font(.caption).foregroundStyle(.secondary).fixedSize(horizontal: false, vertical: true)
                if model.steamcmd == nil {
                    Text("steamcmd nicht gefunden: brew install --cask steamcmd, oder Pfad in den Einstellungen setzen.")
                        .font(.caption).foregroundStyle(.red)
                }
            } else {
                Text("Öffnet steam://install/\(game.def.appID); der Steam-Client installiert in seine Bibliothek.")
                    .font(.caption).foregroundStyle(.secondary)
            }
            Text("Befehl").font(.caption.bold())
            ScrollView(.horizontal) {
                Text(command).font(.system(.caption, design: .monospaced)).textSelection(.enabled).padding(6)
            }
            .background(RoundedRectangle(cornerRadius: 6).fill(Color(nsColor: .textBackgroundColor)))
            HStack {
                Button("Befehl kopieren") {
                    NSPasteboard.general.clearContents()
                    NSPasteboard.general.setString(command, forType: .string)
                }
                Spacer()
                Button("Abbrechen") { dismiss() }.keyboardShortcut(.cancelAction)
                Button("Herunterladen") { confirm = true }
                    .buttonStyle(.borderedProminent)
                    .disabled(method == .steamcmd && (account.isEmpty || target.isEmpty || model.steamcmd == nil))
            }
        }
        .padding(20)
        .frame(width: 620)
        .onAppear {
            method = game.def.platform == .mac ? .steamClient : .steamcmd
            account = model.steamUser?.accountName ?? ""
            target = Downloads.defaultTarget(game.def)
        }
        .confirmationDialog("Download starten?", isPresented: $confirm) {
            Button("Herunterladen") {
                model.download(game, method: method, account: account, target: target)
                dismiss()
            }
        } message: {
            Text(method == .steamcmd ? "steamcmd lädt \(game.def.title) nach \(target)." : "Steam-Client installiert \(game.def.title).")
        }
    }

    private var command: String {
        Downloads.commandLine(game.def, method: method, steamcmd: model.steamcmd, account: account, target: target)
    }
}

struct SettingsView: View {
    @EnvironmentObject var model: AppModel
    @AppStorage(Key.repoPath) private var repoPath = ""
    @AppStorage(Key.gamesDir) private var gamesDir = ""
    @AppStorage(Key.steamDir) private var steamDir = ""
    @AppStorage(Key.steamcmdPath) private var steamcmdPath = ""
    @AppStorage(Key.logDir) private var logDir = ""
    @AppStorage(Key.buildBeforeStart) private var buildBeforeStart = true
    @AppStorage(Key.hrSteamMode) private var hrSteamMode = "offline"
    @AppStorage(Key.preferSteam("hr")) private var preferSteamHR = LauncherSettings.preferSteamDefault("hr")
    @AppStorage(Key.preferSteam("md")) private var preferSteamMD = LauncherSettings.preferSteamDefault("md")

    var body: some View {
        Form {
            Section("Pfade (leer = Standard)") {
                PathField(title: "Repo", text: $repoPath, placeholder: LauncherSettings.detectRepo() ?? "automatisch")
                PathField(title: "Spielordner", text: $gamesDir, placeholder: "<Repo>/games")
                PathField(title: "Steam", text: $steamDir, placeholder: "~/Library/Application Support/Steam")
                PathField(title: "steamcmd", text: $steamcmdPath, placeholder: "automatisch (Homebrew, ~/Steam)", directory: false)
                PathField(title: "Logs", text: $logDir, placeholder: "~/Library/Logs/DeusExLauncher")
            }
            Section("Start") {
                Toggle("Vor dem Start bauen (make run-hr / make md / make native-dxcpu)", isOn: $buildBeforeStart)
                Picker("HR: Steam-Modus", selection: $hrSteamMode) {
                    Text("offline (Standard von make run-hr)").tag("offline")
                    Text("online (Steam-Client)").tag("online")
                }
                Toggle("HR aus der Steam-Installation starten, falls vorhanden", isOn: $preferSteamHR)
                Toggle("MD aus der Steam-Installation starten, falls vorhanden", isOn: $preferSteamMD)
            }
        }
        .formStyle(.grouped)
        .frame(width: 620, height: 480)
    }
}

struct PathField: View {
    let title: String
    @Binding var text: String
    var placeholder: String
    var directory = true

    var body: some View {
        HStack {
            TextField(title, text: $text, prompt: Text(placeholder))
            Button("Wählen…") {
                let panel = NSOpenPanel()
                panel.canChooseDirectories = directory
                panel.canChooseFiles = !directory
                panel.allowsMultipleSelection = false
                if panel.runModal() == .OK, let url = panel.url { text = url.path }
            }
        }
    }
}
