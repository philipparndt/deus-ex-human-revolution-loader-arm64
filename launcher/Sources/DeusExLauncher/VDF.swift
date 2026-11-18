import Foundation

/// Valve's text KeyValues format (appmanifest_*.acf, libraryfolders.vdf,
/// loginusers.vdf, localconfig.vdf). Keys are looked up case-insensitively,
/// as Steam itself does.
final class VDF {
    var value: String?
    var children: [(key: String, node: VDF)] = []

    init(value: String? = nil) { self.value = value }

    subscript(_ key: String) -> VDF? {
        children.first { $0.key.caseInsensitiveCompare(key) == .orderedSame }?.node
    }

    var string: String? { value }

    static func load(_ path: String) -> VDF? {
        guard let data = FileManager.default.contents(atPath: path) else { return nil }
        let text = String(decoding: data, as: UTF8.self)
        return parse(text)
    }

    private enum Token { case str(String), open, close }

    static func parse(_ text: String) -> VDF {
        let s = Array(text.unicodeScalars)
        var toks: [Token] = []
        var i = 0
        func isSpace(_ c: Unicode.Scalar) -> Bool { c == " " || c == "\t" || c == "\n" || c == "\r" }
        while i < s.count {
            let c = s[i]
            if c == "\"" {
                i += 1
                var out = String.UnicodeScalarView()
                while i < s.count && s[i] != "\"" {
                    if s[i] == "\\" && i + 1 < s.count {
                        i += 1
                        switch s[i] {
                        case "n": out.append("\n")
                        case "t": out.append("\t")
                        default: out.append(s[i])
                        }
                    } else {
                        out.append(s[i])
                    }
                    i += 1
                }
                i += 1
                toks.append(.str(String(out)))
            } else if c == "{" {
                toks.append(.open); i += 1
            } else if c == "}" {
                toks.append(.close); i += 1
            } else if c == "/" && i + 1 < s.count && s[i + 1] == "/" {
                while i < s.count && s[i] != "\n" { i += 1 }
            } else if isSpace(c) {
                i += 1
            } else {
                var out = String.UnicodeScalarView()
                while i < s.count && !isSpace(s[i]) && s[i] != "{" && s[i] != "}" && s[i] != "\"" {
                    out.append(s[i]); i += 1
                }
                let word = String(out)
                // [$WIN32]-style conditionals are ignored.
                if !word.hasPrefix("[") { toks.append(.str(word)) }
            }
        }

        var p = 0
        func dict() -> VDF {
            let node = VDF()
            while p < toks.count {
                switch toks[p] {
                case .close:
                    p += 1
                    return node
                case .open:
                    p += 1 // stray brace
                case .str(let key):
                    p += 1
                    guard p < toks.count else { return node }
                    switch toks[p] {
                    case .str(let v):
                        p += 1
                        node.children.append((key, VDF(value: v)))
                    case .open:
                        p += 1
                        node.children.append((key, dict()))
                    case .close:
                        p += 1
                        return node
                    }
                }
            }
            return node
        }
        return dict()
    }
}
