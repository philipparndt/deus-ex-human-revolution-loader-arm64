import Foundation
import Darwin

struct ProcInfo {
    let pid: pid_t
    let comm: String
    let args: [String]
}

enum Processes {
    /// Starts argv in its own session (the game keeps running when the launcher
    /// quits or its terminal gets Ctrl-C), stdout and stderr appended to `log`.
    static func spawn(argv: [String], cwd: String, env: [String: String], log: String) throws -> pid_t {
        var fa: posix_spawn_file_actions_t?
        posix_spawn_file_actions_init(&fa)
        defer { posix_spawn_file_actions_destroy(&fa) }
        posix_spawn_file_actions_addopen(&fa, 0, "/dev/null", O_RDONLY, 0)
        posix_spawn_file_actions_addopen(&fa, 1, log, O_WRONLY | O_CREAT | O_APPEND, 0o644)
        posix_spawn_file_actions_adddup2(&fa, 1, 2)
        posix_spawn_file_actions_addchdir_np(&fa, cwd)

        var attr: posix_spawnattr_t?
        posix_spawnattr_init(&attr)
        defer { posix_spawnattr_destroy(&attr) }
        posix_spawnattr_setflags(&attr, Int16(POSIX_SPAWN_SETSID | POSIX_SPAWN_SETSIGDEF))
        var all = sigset_t()
        sigfillset(&all)
        posix_spawnattr_setsigdefault(&attr, &all)

        let cargs: [UnsafeMutablePointer<CChar>?] = argv.map { strdup($0) } + [nil]
        let cenv: [UnsafeMutablePointer<CChar>?] = env.map { strdup("\($0.key)=\($0.value)") } + [nil]
        defer {
            for p in cargs { free(p) }
            for p in cenv { free(p) }
        }
        var pid: pid_t = 0
        let rc = posix_spawn(&pid, argv[0], &fa, &attr, cargs, cenv)
        if rc != 0 {
            throw NSError(domain: NSPOSIXErrorDomain, code: Int(rc),
                          userInfo: [NSLocalizedDescriptionKey: "\(argv[0]): \(String(cString: strerror(rc)))"])
        }
        return pid
    }

    /// Exit status text from a waitpid status.
    static func describe(status: Int32) -> String {
        if status & 0x7f == 0 { return "Exit-Code \((status >> 8) & 0xff)" }
        return "Signal \(status & 0x7f)"
    }

    /// All dxhost* processes of this user (also ones not started by the launcher).
    static func loaders() -> [ProcInfo] {
        var mib: [Int32] = [CTL_KERN, KERN_PROC, KERN_PROC_UID, Int32(bitPattern: getuid())]
        var size = 0
        guard sysctl(&mib, 4, nil, &size, nil, 0) == 0 else { return [] }
        let stride = MemoryLayout<kinfo_proc>.stride
        var procs = [kinfo_proc](repeating: kinfo_proc(), count: size / stride + 32)
        size = procs.count * stride
        guard sysctl(&mib, 4, &procs, &size, nil, 0) == 0 else { return [] }
        var out: [ProcInfo] = []
        for p in procs.prefix(size / stride) {
            var commTuple = p.kp_proc.p_comm
            let comm = withUnsafeBytes(of: &commTuple) { raw -> String in
                let bytes = raw.prefix { $0 != 0 }
                return String(decoding: bytes, as: UTF8.self)
            }
            guard comm.hasPrefix("dxhost") else { continue }
            let pid = p.kp_proc.p_pid
            out.append(ProcInfo(pid: pid, comm: comm, args: arguments(of: pid)))
        }
        return out
    }

    /// argv of a process (KERN_PROCARGS2: argc, exec path, padding, argv...).
    static func arguments(of pid: pid_t) -> [String] {
        var argmax: Int32 = 0
        var sz = MemoryLayout<Int32>.size
        var m: [Int32] = [CTL_KERN, KERN_ARGMAX]
        guard sysctl(&m, 2, &argmax, &sz, nil, 0) == 0, argmax > 0 else { return [] }
        var buf = [UInt8](repeating: 0, count: Int(argmax))
        var size = buf.count
        var mib: [Int32] = [CTL_KERN, KERN_PROCARGS2, pid]
        guard sysctl(&mib, 3, &buf, &size, nil, 0) == 0, size > 4 else { return [] }
        let argc = buf.withUnsafeBytes { $0.load(as: Int32.self) }
        var i = 4
        while i < size && buf[i] != 0 { i += 1 }   // exec path
        while i < size && buf[i] == 0 { i += 1 }   // padding
        var args: [String] = []
        while args.count < argc && i < size {
            let start = i
            while i < size && buf[i] != 0 { i += 1 }
            args.append(String(decoding: buf[start..<i], as: UTF8.self))
            i += 1
        }
        return args
    }
}
