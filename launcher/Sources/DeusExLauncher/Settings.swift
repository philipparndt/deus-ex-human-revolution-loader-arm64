import Foundation

/// User settings (UserDefaults). Empty strings mean "default".
/// Never stores Steam login data.
enum Key {
    static let repoPath = "repoPath"
    static let gamesDir = "gamesDir"
    static let steamDir = "steamDir"
    static let steamcmdPath = "steamcmdPath"
    static let logDir = "logDir"
    static let buildBeforeStart = "buildBeforeStart"
    static let hrSteamMode = "hrSteamMode"
    static func preferSteam(_ game: String) -> String { "preferSteam.\(game)" }
}

final class LauncherSettings {
    static let shared = LauncherSettings()
    private let d = UserDefaults.standard

    private func str(_ key: String) -> String? {
        guard let v = d.string(forKey: key)?.trimmingCharacters(in: .whitespaces), !v.isEmpty else { return nil }
        return (v as NSString).expandingTildeInPath
    }

    /// Repo: setting, else $DXL_REPO (set by `make run`), else the folder above the
    /// app bundle that contains the Makefile and src/host, else the current directory.
    var repoPath: String {
        if let v = str(Key.repoPath) { return v }
        if let e = ProcessInfo.processInfo.environment["DXL_REPO"], !e.isEmpty { return e }
        return LauncherSettings.detectRepo() ?? FileManager.default.currentDirectoryPath
    }

    static func detectRepo() -> String? {
        let fm = FileManager.default
        var starts = [Bundle.main.bundleURL, URL(fileURLWithPath: CommandLine.arguments[0]).resolvingSymlinksInPath()]
        starts.append(URL(fileURLWithPath: fm.currentDirectoryPath))
        for start in starts {
            var dir = start.standardizedFileURL
            for _ in 0..<8 {
                if fm.fileExists(atPath: dir.appendingPathComponent("Makefile").path),
                   fm.fileExists(atPath: dir.appendingPathComponent("src/host").path) {
                    return dir.path
                }
                let up = dir.deletingLastPathComponent()
                if up.path == dir.path { break }
                dir = up
            }
        }
        return nil
    }

    var gamesDir: String { str(Key.gamesDir) ?? "\(repoPath)/games" }
    var steamDir: String { str(Key.steamDir) ?? "\(NSHomeDirectory())/Library/Application Support/Steam" }
    var logDir: String { str(Key.logDir) ?? "\(NSHomeDirectory())/Library/Logs/DeusExLauncher" }

    var steamcmdPath: String? {
        if let v = str(Key.steamcmdPath) { return v }
        let candidates = ["/opt/homebrew/bin/steamcmd", "/usr/local/bin/steamcmd",
                          "\(NSHomeDirectory())/Steam/steamcmd.sh", "\(NSHomeDirectory())/steamcmd/steamcmd.sh"]
        return candidates.first { FileManager.default.isExecutableFile(atPath: $0) }
    }

    var buildBeforeStart: Bool { d.object(forKey: Key.buildBeforeStart) as? Bool ?? true }
    var hrSteamMode: String { d.string(forKey: Key.hrSteamMode) ?? "offline" }

    /// Start a Mac game from the Steam install (updates, language packs) rather than
    /// the copy under games/. Default: MD yes, HR no.
    func preferSteam(_ game: String) -> Bool {
        d.object(forKey: Key.preferSteam(game)) as? Bool ?? LauncherSettings.preferSteamDefault(game)
    }
    static func preferSteamDefault(_ game: String) -> Bool { game == "md" }
}
