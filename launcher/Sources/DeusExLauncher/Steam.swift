import Foundation

struct SteamUser {
    let steamID64: UInt64
    let accountName: String
    /// The 32-bit account id, the folder name under userdata/.
    var accountID: UInt64 { steamID64 &- 76_561_197_960_265_728 }
}

struct AppManifest {
    let appID: Int
    let name: String
    let installDir: String
    let stateFlags: Int
    let lastOwner: UInt64?
    let path: String

    /// StateFlags bit 4 = StateFullyInstalled.
    var fullyInstalled: Bool { stateFlags & 4 != 0 }

    static func load(_ path: String) -> AppManifest? {
        guard let root = VDF.load(path), let st = root["AppState"],
              let id = st["appid"]?.string.flatMap(Int.init) else { return nil }
        return AppManifest(appID: id,
                           name: st["name"]?.string ?? "",
                           installDir: st["installdir"]?.string ?? "",
                           stateFlags: st["StateFlags"]?.string.flatMap(Int.init) ?? 0,
                           lastOwner: st["LastOwner"]?.string.flatMap(UInt64.init),
                           path: path)
    }
}

enum Ownership {
    case owned(String)
    case likely(String)
    case unknown

    var label: String {
        switch self {
        case .owned: return "im Besitz"
        case .likely: return "vermutlich im Besitz"
        case .unknown: return "Besitz unbekannt"
        }
    }
    var reason: String {
        switch self {
        case .owned(let r), .likely(let r): return r
        case .unknown: return "Keine lokalen Hinweise gefunden (ohne Web-API-Schlüssel nicht sicher feststellbar)."
        }
    }
}

/// What the local Steam client files tell, without network or API key.
final class SteamInfo {
    let root: String
    let libraries: [String]
    let user: SteamUser?
    private let localConfig: VDF?

    init(root: String) {
        self.root = root
        let fm = FileManager.default

        // Library folders: the root itself plus every "path" in libraryfolders.vdf.
        var libs = [root]
        for file in ["\(root)/steamapps/libraryfolders.vdf", "\(root)/config/libraryfolders.vdf"] {
            guard let lf = VDF.load(file)?["libraryfolders"] else { continue }
            for (_, entry) in lf.children {
                if let p = entry["path"]?.string, !libs.contains(p) { libs.append(p) }
            }
        }
        libraries = libs.filter { fm.fileExists(atPath: "\($0)/steamapps") }

        // Logged-in account: MostRecent = 1, else the newest timestamp.
        var best: (SteamUser, Bool, Int)?
        if let users = VDF.load("\(root)/config/loginusers.vdf")?["users"] {
            for (key, u) in users.children {
                guard let id = UInt64(key), let name = u["AccountName"]?.string else { continue }
                let recent = u["MostRecent"]?.string == "1"
                let ts = u["timestamp"]?.string.flatMap(Int.init) ?? 0
                if best == nil || (recent && !best!.1) || (recent == best!.1 && ts > best!.2) {
                    best = (SteamUser(steamID64: id, accountName: name), recent, ts)
                }
            }
        }
        user = best?.0
        if let u = user {
            localConfig = VDF.load("\(root)/userdata/\(u.accountID)/config/localconfig.vdf")?["UserLocalConfigStore"]
        } else {
            localConfig = nil
        }
    }

    /// The manifest of an app in any Steam library.
    func manifest(appID: Int) -> (library: String, manifest: AppManifest)? {
        for lib in libraries {
            if let m = AppManifest.load("\(lib)/steamapps/appmanifest_\(appID).acf") { return (lib, m) }
        }
        return nil
    }

    /// Ownership from local hints, strongest first:
    /// - an app ownership ticket cached in localconfig.vdf ("apptickets"),
    /// - an appmanifest whose LastOwner is the logged-in account (Steam/steamcmd
    ///   only download apps the account owns),
    /// - an entry in localconfig.vdf's app list (played or configured),
    /// - library artwork cached by the client (appcache/librarycache/<appid>).
    func ownership(appID: Int, manifests: [AppManifest]) -> Ownership {
        let id = String(appID)
        if localConfig?["apptickets"]?[id] != nil {
            return .owned("App-Ticket des Steam-Kontos in localconfig.vdf")
        }
        if let u = user, manifests.contains(where: { $0.lastOwner == u.steamID64 }) {
            return .owned("Mit diesem Steam-Konto installiert (LastOwner im appmanifest)")
        }
        if localConfig?["Software"]?["Valve"]?["Steam"]?["apps"]?[id] != nil {
            return .likely("In der Steam-Bibliothek gestartet oder eingestellt (localconfig.vdf)")
        }
        if let u = user, manifests.contains(where: { $0.lastOwner != nil && $0.lastOwner != u.steamID64 }) {
            return .likely("Von einem anderen Steam-Konto installiert (LastOwner im appmanifest)")
        }
        if FileManager.default.fileExists(atPath: "\(root)/appcache/librarycache/\(id)") {
            return .likely("Bibliotheks-Grafiken im Steam-Cache (appcache/librarycache)")
        }
        return .unknown
    }
}
