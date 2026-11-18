import AppKit
import Foundation

struct RunInfo {
    /// Processes started by the launcher (sh/make or the loader itself).
    var ownPID: pid_t?
    /// Running loader processes of this game (also started elsewhere).
    var loaderPIDs: [pid_t] = []
    var running: Bool { ownPID != nil || !loaderPIDs.isEmpty }
}

final class AppModel: ObservableObject {
    @Published var games: [GameState] = []
    @Published var runs: [String: RunInfo] = [:]
    @Published var steamUser: SteamUser?
    @Published var steamRoot = ""
    @Published var steamLibraries: [String] = []
    @Published var steamcmd: String?
    @Published var repoPath = ""
    @Published var message: String?
    @Published var lastLog: [String: String] = [:]
    @Published var lastExit: [String: String] = [:]

    let settings = LauncherSettings.shared
    private var own: [String: pid_t] = [:]
    private var sources: [pid_t: DispatchSourceProcess] = [:]
    private var timer: Timer?
    private var defaultsObserver: NSObjectProtocol?
    private var pendingRefresh: DispatchWorkItem?

    init() {
        refresh()
        scanProcesses()
        timer = Timer.scheduledTimer(withTimeInterval: 2, repeats: true) { [weak self] _ in
            self?.scanProcesses()
        }
        defaultsObserver = NotificationCenter.default.addObserver(
            forName: UserDefaults.didChangeNotification, object: nil, queue: .main) { [weak self] _ in
            self?.scheduleRefresh()
        }
    }

    private func scheduleRefresh() {
        pendingRefresh?.cancel()
        let w = DispatchWorkItem { [weak self] in self?.refresh() }
        pendingRefresh = w
        DispatchQueue.main.asyncAfter(deadline: .now() + 0.4, execute: w)
    }

    func refresh() {
        let (steam, games) = Detector.detect(settings)
        self.games = games
        steamUser = steam.user
        steamRoot = steam.root
        steamLibraries = steam.libraries
        steamcmd = settings.steamcmdPath
        repoPath = settings.repoPath
    }

    func scanProcesses() {
        // Reap own children whose exit event may have been missed.
        for (key, pid) in own {
            var st: Int32 = 0
            if waitpid(pid, &st, WNOHANG) == pid { finished(key: key, pid: pid, status: st) }
        }
        let procs = Processes.loaders()
        var r: [String: RunInfo] = [:]
        for def in GameDef.all {
            r[def.key] = RunInfo(ownPID: own[def.key], loaderPIDs: procs.filter { def.matches($0) }.map { $0.pid })
        }
        if r.mapValues({ [$0.ownPID ?? -1] + $0.loaderPIDs }) != runs.mapValues({ [$0.ownPID ?? -1] + $0.loaderPIDs }) {
            runs = r
        }
    }

    // MARK: start / stop

    func start(_ g: GameState) {
        guard let plan = g.plan else { return }
        if runs[g.def.key]?.running == true {
            message = "\(g.def.title) läuft bereits."
            return
        }
        let fm = FileManager.default
        let dir = settings.logDir
        do {
            try fm.createDirectory(atPath: dir, withIntermediateDirectories: true)
            let df = DateFormatter()
            df.dateFormat = "yyyyMMdd-HHmmss"
            let log = "\(dir)/\(g.def.key)-\(df.string(from: Date())).log"
            let header = """
            # Deus Ex Launcher: \(g.def.title)
            # Start: \(Date())
            # Quelle: \(g.chosen?.root ?? "-")
            # $ \(plan.display)


            """
            try header.write(toFile: log, atomically: false, encoding: .utf8)
            let pid = try Processes.spawn(argv: plan.argv, cwd: plan.cwd, env: plan.environment, log: log)
            own[g.def.key] = pid
            lastLog[g.def.key] = log
            lastExit[g.def.key] = nil
            let src = DispatchSource.makeProcessSource(identifier: pid, eventMask: .exit, queue: .main)
            src.setEventHandler { [weak self] in
                var st: Int32 = 0
                if waitpid(pid, &st, WNOHANG) == pid { self?.finished(key: g.def.key, pid: pid, status: st) }
            }
            sources[pid] = src
            src.resume()
            message = "\(g.def.title) gestartet (PID \(pid)), Log: \(abbreviate(log))"
            scanProcesses()
        } catch {
            message = "Start fehlgeschlagen: \(error.localizedDescription)"
        }
    }

    private func finished(key: String, pid: pid_t, status: Int32) {
        guard own[key] == pid else { return }
        own[key] = nil
        sources[pid]?.cancel()
        sources[pid] = nil
        let text = Processes.describe(status: status)
        lastExit[key] = text
        if let log = lastLog[key], let h = FileHandle(forWritingAtPath: log) {
            h.seekToEndOfFile()
            h.write("\n# Beendet: \(Date()), \(text)\n".data(using: .utf8)!)
            h.closeFile()
        }
        scanProcesses()
    }

    /// SIGTERM to the game's loader processes (and the launcher's own session).
    func stop(_ g: GameState) {
        guard let r = runs[g.def.key] else { return }
        for pid in r.loaderPIDs { kill(pid, SIGTERM) }
        if let p = r.ownPID { kill(-p, SIGTERM) }
        message = "SIGTERM an \(g.def.title) gesendet."
    }

    // MARK: logs and folders

    func logPath(for key: String) -> String? {
        if let l = lastLog[key] { return l }
        let dir = settings.logDir
        let files = (try? FileManager.default.contentsOfDirectory(atPath: dir)) ?? []
        return files.filter { $0.hasPrefix("\(key)-") && $0.hasSuffix(".log") }.sorted().last.map { "\(dir)/\($0)" }
    }

    func openLog(_ key: String) {
        guard let p = logPath(for: key) else { message = "Noch kein Log vorhanden."; return }
        NSWorkspace.shared.open(URL(fileURLWithPath: p))
    }

    func reveal(_ path: String) {
        NSWorkspace.shared.activateFileViewerSelecting([URL(fileURLWithPath: path)])
    }

    func openLogFolder() {
        try? FileManager.default.createDirectory(atPath: settings.logDir, withIntermediateDirectories: true)
        NSWorkspace.shared.open(URL(fileURLWithPath: settings.logDir))
    }

    // MARK: downloads

    func download(_ g: GameState, method: DownloadMethod, account: String, target: String) {
        switch method {
        case .steamClient:
            if let url = URL(string: Downloads.steamURL(g.def)) {
                NSWorkspace.shared.open(url)
                message = "Steam-Client: Installation von \(g.def.title) angefordert."
            }
        case .steamcmd:
            guard let cmd = steamcmd else { message = "steamcmd nicht gefunden (brew install --cask steamcmd)."; return }
            guard !account.isEmpty else { message = "Kein Steam-Konto angegeben."; return }
            let dir = NSTemporaryDirectory() + "DeusExLauncher"
            do {
                try FileManager.default.createDirectory(atPath: dir, withIntermediateDirectories: true)
                let script = "\(dir)/steamcmd-\(g.def.appID).command"
                try Downloads.terminalScript(g.def, steamcmd: cmd, account: account, target: target)
                    .write(toFile: script, atomically: true, encoding: .utf8)
                chmod(script, 0o700)
                let terminal = URL(fileURLWithPath: "/System/Applications/Utilities/Terminal.app")
                NSWorkspace.shared.open([URL(fileURLWithPath: script)], withApplicationAt: terminal,
                                        configuration: NSWorkspace.OpenConfiguration())
                message = "steamcmd läuft im Terminal: \(g.def.title) nach \(abbreviate(target))."
            } catch {
                message = "steamcmd-Start fehlgeschlagen: \(error.localizedDescription)"
            }
        }
    }
}

func abbreviate(_ path: String) -> String { (path as NSString).abbreviatingWithTildeInPath }
