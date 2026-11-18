import AppKit
import SwiftUI

final class AppDelegate: NSObject, NSApplicationDelegate {
    func applicationDidFinishLaunching(_ notification: Notification) {
        NSApp.setActivationPolicy(.regular)
        NSApp.activate(ignoringOtherApps: true)
    }
    func applicationShouldTerminateAfterLastWindowClosed(_ sender: NSApplication) -> Bool { true }
}

@main
struct LauncherApp: App {
    @NSApplicationDelegateAdaptor(AppDelegate.self) private var delegate
    @StateObject private var model = AppModel()

    init() {
        if CommandLine.arguments.contains("--dry-run") {
            DryRun.run()
            exit(0)
        }
    }

    var body: some Scene {
        WindowGroup("Deus Ex Launcher") {
            ContentView().environmentObject(model)
        }
        .defaultSize(width: 900, height: 860)
        .windowResizability(.contentMinSize)
        Settings {
            SettingsView().environmentObject(model)
        }
    }
}

/// `DeusExLauncher --dry-run`: prints detection results and the start and
/// download commands without starting or downloading anything.
enum DryRun {
    static func run() {
        let s = LauncherSettings.shared
        let (steam, games) = Detector.detect(s)
        print("Repo:        \(s.repoPath)")
        print("Spielordner: \(s.gamesDir)")
        print("Steam:       \(steam.root)")
        print("Bibliotheken: \(steam.libraries.joined(separator: ", "))")
        print("Steam-Konto: \(steam.user?.accountName ?? "-")")
        print("steamcmd:    \(s.steamcmdPath ?? "nicht gefunden")")
        print("Logs:        \(s.logDir)")
        print("Laufende Loader:")
        for p in Processes.loaders() { print("  \(p.pid) \(p.args.joined(separator: " "))") }
        for g in games {
            print("")
            print("== \(g.def.year) \(g.def.title) (Steam \(g.def.appID), \(g.def.platform.label))")
            print("   Installation: \(g.installLabel)")
            for l in g.locations {
                print("     \(l.kindLabel): \(l.root) [\(l.complete ? "vollständig" : "unvollständig")\(l.manifest != nil ? ", Manifest" : "")]")
            }
            print("   Loader: \(g.def.loader.label) – \(g.def.loader.detail)")
            print("   Besitz: \(g.ownership.label) – \(g.ownership.reason)")
            let pids = Processes.loaders().filter { g.def.matches($0) }.map { String($0.pid) }
            print("   Läuft: \(pids.isEmpty ? "nein" : "ja, PID " + pids.joined(separator: ", "))")
            if let p = g.plan { print("   Start: \(p.display)") } else { print("   Start: – (\(g.problem ?? ""))") }
            let account = steam.user?.accountName ?? ""
            let target = Downloads.defaultTarget(g.def, s)
            if g.def.platform == .mac {
                print("   Download (Steam-Client): \(Downloads.commandLine(g.def, method: .steamClient, steamcmd: nil, account: "", target: ""))")
            }
            print("   Download (steamcmd): \(Downloads.commandLine(g.def, method: .steamcmd, steamcmd: s.steamcmdPath, account: account, target: target))")
        }
    }
}
