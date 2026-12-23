import Foundation

enum Platform {
    case mac, windows
    var label: String { self == .mac ? "Mac-Build" : "Windows" }
    var steamcmdName: String { self == .mac ? "macos" : "windows" }
}

enum LoaderStatus {
    case playable(String)
    case experimental(String)
    case unsupported

    var label: String {
        switch self {
        case .playable: return "spielbar"
        case .experimental: return "experimentell"
        case .unsupported: return "Loader noch nicht fertig"
        }
    }
    var detail: String {
        switch self {
        case .playable(let s), .experimental(let s): return s
        case .unsupported: return "Für dieses Spiel gibt es noch keinen Loader. Herunterladen geht trotzdem."
        }
    }
    var canStart: Bool { if case .unsupported = self { return false }; return true }
}

struct GameDef: Identifiable {
    let key: String
    let title: String
    let year: Int
    let appID: Int
    let platform: Platform
    let engine: String
    let loader: LoaderStatus
    /// Folder under the games directory (repo copies).
    let localDir: String
    /// installdir under steamapps/common when no manifest says otherwise.
    let steamInstallDir: String
    /// Relative path that must exist in an install (the app bundle or exe).
    let marker: String

    var id: String { key }

    static let all: [GameDef] = [
        GameDef(key: "dx1", title: "Deus Ex: Game of the Year Edition", year: 2000, appID: 6910,
                platform: .windows, engine: "Unreal Engine 1",
                loader: .experimental("PE-Loader mit dxhost (i386-JIT), experimentell"),
                localDir: "dx1", steamInstallDir: "Deus Ex", marker: "System/DeusEx.exe"),
        GameDef(key: "iw", title: "Deus Ex: Invisible War", year: 2003, appID: 6920,
                platform: .windows, engine: "Unreal Engine 2",
                loader: .experimental("PE-Loader mit dxhost (i386-JIT, Direct3D 8 auf Metal); bis ins erste Level getestet"),
                localDir: "iw", steamInstallDir: "Deus Ex Invisible War", marker: "System/DX2Main.exe"),
        GameDef(key: "hr", title: "Deus Ex: Human Revolution – Director's Cut", year: 2013, appID: 238010,
                platform: .mac, engine: "Feral-Port, i386",
                loader: .playable("dxhost (i386-JIT, Metal-Renderer), wie make run-hr"),
                localDir: "hr", steamInstallDir: "Deus Ex Human Revolution Director's Cut",
                marker: "Deus Ex Human Revolution - Directors Cut.app"),
        GameDef(key: "fall", title: "Deus Ex: The Fall", year: 2014, appID: 258180,
                platform: .windows, engine: "Unity 4.3 (Mono)",
                loader: .experimental("PE-Loader mit dxhost (i386-JIT), Unity mit -force-opengl; bis zum Ladebildschirm"),
                localDir: "fall", steamInstallDir: "Deus Ex The Fall", marker: "DeusEx_steam.exe"),
        GameDef(key: "md", title: "Deus Ex: Mankind Divided", year: 2016, appID: 337000,
                platform: .mac, engine: "Feral-Port, x86_64",
                loader: .experimental("dxhost64 (x86_64-Loader), in Arbeit"),
                localDir: "md", steamInstallDir: "Deus Ex Mankind Divided",
                marker: "Deus Ex Mankind Divided.app"),
    ].sorted { $0.year < $1.year }

    /// Does a running dxhost/dxhost64 process belong to this game?
    func matches(_ p: ProcInfo) -> Bool {
        switch key {
        case "md": return p.comm == "dxhost64"
        case "hr": return p.comm == "dxhost" && p.args.dropFirst().contains { $0.contains("Human Revolution") }
        case "dx1": return p.comm == "dxhost" && p.args.dropFirst().contains { $0.lowercased().hasSuffix("deusex.exe") }
        case "fall": return p.comm == "dxhost" && p.args.dropFirst().contains { $0.lowercased().hasSuffix("deusex_steam.exe") }
        case "iw":
            // dx2.exe starts DX2Main.exe (and again at every map change) in the same process.
            return p.comm == "dxhost" && p.args.dropFirst().contains {
                let a = $0.lowercased()
                return a.hasSuffix("dx2.exe") || a.hasSuffix("dx2main.exe")
            }
        default: return false
        }
    }
}

struct InstallLocation {
    enum Kind { case steam, local }
    let kind: Kind
    let root: String
    let manifest: AppManifest?
    let marker: String

    var markerPath: String { "\(root)/\(marker)" }
    var present: Bool { FileManager.default.fileExists(atPath: markerPath) }
    var complete: Bool { present && (manifest?.fullyInstalled ?? true) }
    var kindLabel: String { kind == .steam ? "Steam" : "games/" }
}

struct LaunchPlan {
    let argv: [String]
    let cwd: String
    let extraEnv: [String: String]

    var display: String {
        let env = extraEnv.keys.sorted().map { "\($0)=\(Shell.quote(extraEnv[$0]!))" }
        return "cd \(Shell.quote(cwd)) && " + (env + argv.map(Shell.quote)).joined(separator: " ")
    }

    var environment: [String: String] {
        var env = ProcessInfo.processInfo.environment
        // Apps started from the Finder get a minimal PATH; make needs cargo and clang.
        var path = (env["PATH"] ?? "/usr/bin:/bin:/usr/sbin:/sbin").split(separator: ":").map(String.init)
        for extra in ["/opt/homebrew/bin", "/usr/local/bin", "\(NSHomeDirectory())/.cargo/bin"] where !path.contains(extra) {
            path.append(extra)
        }
        env["PATH"] = path.joined(separator: ":")
        for (k, v) in extraEnv { env[k] = v }
        return env
    }
}

struct GameState: Identifiable {
    let def: GameDef
    let locations: [InstallLocation]
    let chosen: InstallLocation?
    let ownership: Ownership
    let plan: LaunchPlan?
    let problem: String?
    var id: String { def.key }

    var installed: Bool { locations.contains { $0.complete } }
    var installLabel: String {
        if let c = chosen { return "installiert (\(c.kindLabel))" }
        if locations.contains(where: { $0.present }) { return "unvollständig" }
        return "nicht installiert"
    }
}

enum Shell {
    static func quote(_ s: String) -> String {
        let safe = CharacterSet(charactersIn: "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-_./=+@:,")
        if !s.isEmpty && s.unicodeScalars.allSatisfy({ safe.contains($0) }) { return s }
        return "'" + s.replacingOccurrences(of: "'", with: "'\\''") + "'"
    }
}

enum Detector {
    static func detect(_ s: LauncherSettings = .shared) -> (steam: SteamInfo, games: [GameState]) {
        let steam = SteamInfo(root: s.steamDir)
        let games = GameDef.all.map { state(for: $0, steam: steam, settings: s) }
        return (steam, games)
    }

    static func state(for def: GameDef, steam: SteamInfo, settings s: LauncherSettings) -> GameState {
        var locs: [InstallLocation] = []
        if let (lib, m) = steam.manifest(appID: def.appID) {
            let dir = m.installDir.isEmpty ? def.steamInstallDir : m.installDir
            locs.append(InstallLocation(kind: .steam, root: "\(lib)/steamapps/common/\(dir)", manifest: m, marker: def.marker))
        } else {
            // Copied without a manifest: still look in the default library.
            let root = "\(steam.root)/steamapps/common/\(def.steamInstallDir)"
            let l = InstallLocation(kind: .steam, root: root, manifest: nil, marker: def.marker)
            if l.present { locs.append(l) }
        }
        let localRoot = "\(s.gamesDir)/\(def.localDir)"
        let localManifest = AppManifest.load("\(localRoot)/steamapps/appmanifest_\(def.appID).acf")
        let local = InstallLocation(kind: .local, root: localRoot, manifest: localManifest, marker: def.marker)
        if local.present || localManifest != nil { locs.append(local) }

        let complete = locs.filter { $0.complete }
        let chosen: InstallLocation?
        if def.platform == .mac && s.preferSteam(def.key) {
            chosen = complete.first { $0.kind == .steam } ?? complete.first
        } else {
            chosen = complete.first { $0.kind == .local } ?? complete.first
        }

        let ownership = steam.ownership(appID: def.appID, manifests: locs.compactMap { $0.manifest })
        var plan: LaunchPlan?
        var problem: String?
        if !def.loader.canStart {
            problem = "Noch kein Loader"
        } else if let c = chosen {
            (plan, problem) = launchPlan(def, c, s)
        } else {
            problem = "Nicht installiert"
        }
        return GameState(def: def, locations: locs, chosen: chosen, ownership: ownership, plan: plan, problem: problem)
    }

    /// The command lines from the Makefile (run-hr, run-md) and README.
    static func launchPlan(_ def: GameDef, _ loc: InstallLocation, _ s: LauncherSettings) -> (LaunchPlan?, String?) {
        let repo = s.repoPath
        let build = s.buildBeforeStart
        let fm = FileManager.default
        guard fm.fileExists(atPath: "\(repo)/Makefile") else {
            return (nil, "Repo nicht gefunden (Einstellungen)")
        }
        // sh -c: build with make, then exec the loader (its pid stays the started one).
        func withBuild(_ target: String, _ argv: [String], cwd: String) -> LaunchPlan {
            LaunchPlan(argv: ["/bin/sh", "-c", "make -C \"$1\" \"$2\" || exit $?; shift 2; exec \"$@\"",
                              "dxlauncher", repo, target] + argv, cwd: cwd, extraEnv: [:])
        }
        func missing(_ bin: String, _ target: String) -> String? {
            build || fm.isExecutableFile(atPath: bin) ? nil : "\(bin.replacingOccurrences(of: repo + "/", with: "")) fehlt (make \(target))"
        }
        switch def.key {
        case "hr":
            let app = loc.markerPath
            if build {
                // Exactly `make run-hr`, with the chosen app and Steam mode.
                return (LaunchPlan(argv: ["/usr/bin/make", "run-hr", "HR_APP=\(app)", "STEAM=\(s.hrSteamMode)"],
                                   cwd: repo, extraEnv: [:]), nil)
            }
            let bin = "\(repo)/build/arm64-dxcpu/dxhost"
            if let m = missing(bin, "native-dxcpu") { return (nil, m) }
            return (LaunchPlan(argv: [bin, app], cwd: repo, extraEnv: ["DXH_STEAM": s.hrSteamMode]), nil)
        case "md":
            let bin = "\(repo)/build/arm64-x64/dxhost64"
            let argv = [bin, loc.markerPath, "-ApplePersistenceIgnoreState", "YES"]
            if build { return (withBuild("md", argv, cwd: repo), nil) }
            if let m = missing(bin, "md") { return (nil, m) }
            return (LaunchPlan(argv: argv, cwd: repo, extraEnv: [:]), nil)
        case "dx1":
            let bin = "\(repo)/build/arm64-dxcpu/dxhost"
            let argv = [bin, "DeusEx.exe"]
            let cwd = "\(loc.root)/System"
            if build { return (withBuild("native-dxcpu", argv, cwd: cwd), nil) }
            if let m = missing(bin, "native-dxcpu") { return (nil, m) }
            return (LaunchPlan(argv: argv, cwd: cwd, extraEnv: [:]), nil)
        case "iw":
            // dx2.exe is the starter; DX2Main.exe refuses to run without its arguments.
            let bin = "\(repo)/build/arm64-dxcpu/dxhost"
            let argv = [bin, "dx2.exe"]
            let cwd = "\(loc.root)/System"
            if build { return (withBuild("native-dxcpu", argv, cwd: cwd), nil) }
            if let m = missing(bin, "native-dxcpu") { return (nil, m) }
            return (LaunchPlan(argv: argv, cwd: cwd, extraEnv: [:]), nil)
        case "fall":
            // Unity's OpenGL renderer (no Direct3D); the player log goes to the
            // Windows profile (~/Library/Application Support/dxhost/windows-profile).
            let bin = "\(repo)/build/arm64-dxcpu/dxhost"
            let argv = [bin, "DeusEx_steam.exe", "-force-opengl",
                        "-logFile", "C:\\Users\\Player\\AppData\\LocalLow\\fall_output_log.txt"]
            if build { return (withBuild("native-dxcpu", argv, cwd: loc.root), nil) }
            if let m = missing(bin, "native-dxcpu") { return (nil, m) }
            return (LaunchPlan(argv: argv, cwd: loc.root, extraEnv: [:]), nil)
        default:
            return (nil, "Noch kein Loader")
        }
    }
}

enum DownloadMethod: String, CaseIterable, Identifiable {
    case steamClient, steamcmd
    var id: String { rawValue }
    var label: String { self == .steamClient ? "Steam-Client" : "steamcmd" }
}

enum Downloads {
    static func steamURL(_ def: GameDef) -> String { "steam://install/\(def.appID)" }

    static func defaultTarget(_ def: GameDef, _ s: LauncherSettings = .shared) -> String {
        "\(s.gamesDir)/\(def.localDir)"
    }

    /// Login and download in one steamcmd call; steamcmd asks for the password
    /// (and Steam Guard) itself, nothing is stored by the launcher.
    static func steamcmdArgs(_ def: GameDef, steamcmd: String, account: String, target: String) -> [String] {
        [steamcmd, "+@sSteamCmdForcePlatformType", def.platform.steamcmdName,
         "+force_install_dir", target, "+login", account,
         "+app_update", String(def.appID), "validate", "+quit"]
    }

    static func commandLine(_ def: GameDef, method: DownloadMethod, steamcmd: String?, account: String, target: String) -> String {
        switch method {
        case .steamClient:
            return "open \(steamURL(def))"
        case .steamcmd:
            return steamcmdArgs(def, steamcmd: steamcmd ?? "steamcmd", account: account.isEmpty ? "<konto>" : account,
                                target: target).map(Shell.quote).joined(separator: " ")
        }
    }

    /// A self-deleting .command script for Terminal, so steamcmd can prompt.
    static func terminalScript(_ def: GameDef, steamcmd: String, account: String, target: String) -> String {
        let cmd = steamcmdArgs(def, steamcmd: steamcmd, account: account, target: target).map(Shell.quote).joined(separator: " ")
        return """
        #!/bin/sh
        rm -f "$0"
        echo "Deus Ex Launcher: \(def.title) (Steam \(def.appID)) nach \(target)"
        echo "steamcmd fragt Passwort und ggf. Steam Guard ab; der Launcher speichert nichts."
        mkdir -p \(Shell.quote(target)) || exit 1
        \(cmd)
        rc=$?
        echo
        echo "steamcmd beendet (Status $rc). Das Fenster kann geschlossen werden."

        """
    }
}
