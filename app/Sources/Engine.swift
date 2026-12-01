import Foundation
import Darwin

/// One NTFS volume as reported by `quillmount list`.
struct NTFSVolume: Identifiable, Equatable {
    enum State: String { case mountedRW = "mounted-rw", mountedRO = "mounted-ro", system, unmounted }
    let bsd: String
    let label: String
    let bytes: Int64
    let state: State
    let mountPoint: String
    var id: String { bsd }
    var sizeText: String { ByteCountFormatter.string(fromByteCount: bytes, countStyle: .file) }
}

/// Thin wrapper around the bundled `quillmount` tool and the optional root daemon.
enum Engine {
    static let daemonSocket = "/var/run/quillmount.sock"
    static let daemonPlist = "/Library/LaunchDaemons/com.williamsepahi.Quillmount.daemon.plist"

    static var helpers: URL { Bundle.main.bundleURL.appendingPathComponent("Contents/Helpers") }
    static var quillmount: String { helpers.appendingPathComponent("quillmount").path }

    @discardableResult
    static func run(_ tool: String, _ args: [String]) -> (status: Int32, out: String, err: String) {
        let p = Process()
        let out = Pipe(), err = Pipe()
        p.executableURL = URL(fileURLWithPath: tool)
        p.arguments = args
        p.standardOutput = out
        p.standardError = err
        do { try p.run() } catch { return (-1, "", error.localizedDescription) }
        let o = out.fileHandleForReading.readDataToEndOfFile()
        let e = err.fileHandleForReading.readDataToEndOfFile()
        p.waitUntilExit()
        return (p.terminationStatus, String(decoding: o, as: UTF8.self), String(decoding: e, as: UTF8.self))
    }

    static func volumes() -> [NTFSVolume] {
        run(quillmount, ["list"]).out.split(separator: "\n").compactMap { line in
            let f = line.split(separator: "\t", omittingEmptySubsequences: false).map(String.init)
            guard f.count >= 5, let state = NTFSVolume.State(rawValue: f[3]) else { return nil }
            return NTFSVolume(bsd: f[0], label: f[1].isEmpty ? "Untitled" : f[1],
                              bytes: Int64(f[2]) ?? 0, state: state, mountPoint: f[4])
        }
    }

    static var daemonInstalled: Bool { FileManager.default.fileExists(atPath: daemonPlist) }

    static var appVersion: String {
        Bundle.main.infoDictionary?["CFBundleShortVersionString"] as? String ?? "?"
    }

    /// The running helper's version ("OK 1.0.1" -> "1.0.1"), or nil if it does not answer.
    /// Updating the app does not replace the root copy of the engine the helper
    /// runs from, so the app compares versions and offers to reinstall it.
    static func helperVersion() -> String? {
        guard let reply = askDaemon("ping\n"), reply.hasPrefix("OK ") else { return nil }
        return String(reply.dropFirst(3))
    }

    /// One request/one reply over the daemon's control socket; nil when it is not running.
    static func askDaemon(_ request: String) -> String? {
        let fd = socket(AF_UNIX, SOCK_STREAM, 0)
        guard fd >= 0 else { return nil }
        defer { close(fd) }
        var addr = sockaddr_un()
        addr.sun_family = sa_family_t(AF_UNIX)
        withUnsafeMutableBytes(of: &addr.sun_path) { raw in
            raw.copyBytes(from: daemonSocket.utf8.prefix(raw.count - 1))
        }
        let ok = withUnsafePointer(to: &addr) {
            $0.withMemoryRebound(to: sockaddr.self, capacity: 1) {
                connect(fd, $0, socklen_t(MemoryLayout<sockaddr_un>.size)) == 0
            }
        }
        guard ok else { return nil }
        _ = request.withCString { write(fd, $0, strlen($0)) }
        var buf = [UInt8](repeating: 0, count: 256)
        let n = read(fd, &buf, buf.count)
        return n > 0 ? String(decoding: buf[0..<n], as: UTF8.self).trimmingCharacters(in: .whitespacesAndNewlines) : nil
    }

    /// An AppleScript string literal for arbitrary text. Volume labels come from
    /// the drive itself, so they are untrusted: without this a label containing
    /// `"` could close the string and inject AppleScript into the root prompt.
    static func appleScriptLiteral(_ s: String) -> String {
        let printable = String(String.UnicodeScalarView(s.unicodeScalars.filter { $0.value >= 0x20 && $0.value != 0x7F }))
        return "\"" + printable.replacingOccurrences(of: "\\", with: "\\\\").replacingOccurrences(of: "\"", with: "\\\"") + "\""
    }

    /// Runs a shell command as root through the standard macOS password dialog.
    static func runAsAdmin(_ command: String, prompt: String) -> (ok: Bool, message: String) {
        let script = "do shell script \(appleScriptLiteral(command)) with prompt \(appleScriptLiteral(prompt)) with administrator privileges"
        let r = run("/usr/bin/osascript", ["-e", script])
        return (r.status == 0, (r.status == 0 ? r.out : r.err).trimmingCharacters(in: .whitespacesAndNewlines))
    }

    static func shellQuote(_ s: String) -> String { "'" + s.replacingOccurrences(of: "'", with: "'\\''") + "'" }

    /// Mounts through the daemon when it runs, otherwise with a one-off password prompt.
    static func mount(_ v: NTFSVolume, readOnly: Bool) -> String? {
        if let reply = askDaemon("mount \(v.bsd)\(readOnly ? " ro" : "")\n") {
            return reply.hasPrefix("OK") ? nil : reply
        }
        let cmd = "\(shellQuote(quillmount)) mount \(readOnly ? "-r " : "")--uid \(getuid()) --gid \(getgid()) /dev/\(v.bsd)"
        let r = runAsAdmin(cmd, prompt: "Quillmount needs administrator rights to open the disk “\(v.label)”.")
        if r.ok { return nil }
        return r.message.contains("-128") ? "Cancelled." : r.message
    }

    static func unmount(_ v: NTFSVolume) -> String? {
        let r = run("/sbin/umount", [v.mountPoint])
        if r.status == 0 { return nil }
        return r.err.contains("busy") ? "“\(v.label)” is in use. Close the files on it and try again." : r.err
    }

    static func setAutoMount(_ on: Bool) -> String? {
        let script = Bundle.main.url(forResource: on ? "install-daemon" : "uninstall-daemon", withExtension: "sh")!.path
        let cmd = on ? "\(shellQuote(script)) \(shellQuote(quillmount))" : shellQuote(script)
        let r = runAsAdmin(cmd, prompt: on
            ? "Quillmount will install its helper so NTFS drives mount read-write automatically."
            : "Quillmount will remove its automatic mounting helper.")
        if r.ok { return nil }
        return r.message.contains("-128") ? "Cancelled." : r.message
    }
}
