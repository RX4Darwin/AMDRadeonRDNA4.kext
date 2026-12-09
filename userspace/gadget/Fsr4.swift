// Fsr4.swift: FSR 4 for D3D12 games under Wine (vkd3d-proton on the driver's RADV), as Proton gives it on Linux. Into a Wine
// prefix go Proton's amdxc64.dll shim (built from lib/wine by tools/build/amdxc64.sh, shipped in this app) and AMD's
// amdxcffx64.dll (fetched from AMD, never shipped: its terms are not published), and FSR4_UPGRADE=1 into the prefix's
// HKCU\Environment, which Wine hands to every program. An FSR 3.1 game's upscaler then gets FSR 4 from AMD's DLL.
// See docs/fsr2-fsr4-evaluation.md.

import Foundation
import CryptoKit

enum Fsr4 {
    /// The only build AMD still serves (4.0.0); the newer ones come only with AMD's Windows driver.
    static let amdURL = URL(string: "https://download.amd.com/dir/bin/amdxcffx64.dll/67A4D2BC10ad000/amdxcffx64.dll")!
    static let amdSize = 17_799_000
    static let amdSHA256 = "63ea321678072bb4e1fa956fd9977d7b998f496936e59b470a31677ed2bc69af"
    static let variable = "FSR4_UPGRADE"

    static var shim: URL? { Bundle.main.url(forResource: "amdxc64", withExtension: "dll") }
    static var defaultPrefix: URL { FileManager.default.homeDirectoryForCurrentUser.appendingPathComponent(".wine", isDirectory: true) }

    static func system32(_ prefix: URL) -> URL { prefix.appendingPathComponent("drive_c/windows/system32", isDirectory: true) }
    static func userReg(_ prefix: URL) -> URL { prefix.appendingPathComponent("user.reg") }

    static func isPrefix(_ prefix: URL) -> Bool {
        FileManager.default.fileExists(atPath: system32(prefix).path) && FileManager.default.fileExists(atPath: userReg(prefix).path)
    }

    /// Both DLLs in the prefix and the variable set.
    static func installed(in prefix: URL) -> Bool {
        let s = system32(prefix)
        return ["amdxc64.dll", "amdxcffx64.dll"].allSatisfy { FileManager.default.fileExists(atPath: s.appendingPathComponent($0).path) } &&
            ((try? String(contentsOf: userReg(prefix), encoding: .utf8)).map { environmentValue($0, variable) == "1" } ?? false)
    }

    static func install(into prefix: URL) async throws {
        try check(prefix)
        guard let shim else { throw GadgetError("this RDNA4 Gadget was built without amdxc64.dll (tools/build/amdxc64.sh, then make gadget)") }
        let amd = try await fetchAMD()
        let s = system32(prefix)
        for (from, name) in [(shim, "amdxc64.dll"), (amd, "amdxcffx64.dll")] {
            let to = s.appendingPathComponent(name)
            try? FileManager.default.removeItem(at: to)
            try FileManager.default.copyItem(at: from, to: to)
        }
        try setVariable(in: prefix, "1")
    }

    /// Takes out what install put in: the two DLLs if they are the ones it copies, and the variable.
    static func remove(from prefix: URL) throws {
        try check(prefix)
        let s = system32(prefix)
        if let shim, FileManager.default.contentsEqual(atPath: shim.path, andPath: s.appendingPathComponent("amdxc64.dll").path) {
            try FileManager.default.removeItem(at: s.appendingPathComponent("amdxc64.dll"))
        }
        let amd = s.appendingPathComponent("amdxcffx64.dll")
        if let data = try? Data(contentsOf: amd), sha256(data) == amdSHA256 { try FileManager.default.removeItem(at: amd) }
        try setVariable(in: prefix, nil)
    }

    /// A prefix, and no Wine running: wineserver writes the registry back when it quits, which would undo the change.
    private static func check(_ prefix: URL) throws {
        guard isPrefix(prefix) else { throw GadgetError("\(prefix.path) is not a Wine prefix (no drive_c/windows/system32 or user.reg)") }
        guard Driver.run("/usr/bin/pgrep", ["-x", "wineserver"]) == nil else { throw GadgetError("quit the Wine programs first (wineserver is running)") }
    }

    /// AMD's DLL, from the cache or from AMD, checked against the size and hash of the build this was tested with.
    private static func fetchAMD() async throws -> URL {
        let dir = FileManager.default.urls(for: .cachesDirectory, in: .userDomainMask)[0].appendingPathComponent("RDNA4Gadget/fsr4", isDirectory: true)
        let file = dir.appendingPathComponent("amdxcffx64.dll")
        if let data = try? Data(contentsOf: file), sha256(data) == amdSHA256 { return file }
        try FileManager.default.createDirectory(at: dir, withIntermediateDirectories: true)
        let (tmp, response) = try await URLSession.shared.download(from: amdURL)
        guard (response as? HTTPURLResponse)?.statusCode == 200 else {
            throw GadgetError("AMD's server did not give amdxcffx64.dll (HTTP \((response as? HTTPURLResponse)?.statusCode ?? 0)); it may have been taken down")
        }
        let data = try Data(contentsOf: tmp)
        guard data.count == amdSize, sha256(data) == amdSHA256 else {
            throw GadgetError("amdxcffx64.dll from AMD is not the build this was tested with (\(data.count) bytes); not installed")
        }
        try? FileManager.default.removeItem(at: file)
        try FileManager.default.moveItem(at: tmp, to: file)
        return file
    }

    private static func sha256(_ data: Data) -> String { SHA256.hash(data: data).map { String(format: "%02x", $0) }.joined() }

    private static func setVariable(in prefix: URL, _ value: String?) throws {
        let reg = userReg(prefix)
        let text = try String(contentsOf: reg, encoding: .utf8)
        try setEnvironment(text, variable, value).write(to: reg, atomically: true, encoding: .utf8)
    }

    // Wine's user.reg: a key is a "[Name] <time>" line, then its "#..." and "\"name\"=\"value\"" lines, then a blank line.

    private static func isEnvironmentHeader(_ line: Substring) -> Bool { line == "[Environment]" || line.hasPrefix("[Environment] ") }

    /// The text with `name` set to `value` in HKCU\Environment (the key made if missing), or taken out for nil.
    static func setEnvironment(_ text: String, _ name: String, _ value: String?) -> String {
        var lines = text.split(separator: "\n", omittingEmptySubsequences: false).map(String.init)
        let entry = "\"\(name)\"="
        if let i = lines.firstIndex(where: { isEnvironmentHeader(Substring($0)) }) {
            var j = i + 1
            while j < lines.count, !lines[j].isEmpty, !lines[j].hasPrefix("[") {
                if lines[j].hasPrefix(entry) { lines.remove(at: j) } else { j += 1 }
            }
            if let value { lines.insert(entry + "\"\(value)\"", at: j) }
        } else if let value {
            if lines.last == "" { lines.removeLast() }
            lines += ["", "[Environment] \(Int(Date().timeIntervalSince1970))", entry + "\"\(value)\"", ""]
        }
        return lines.joined(separator: "\n")
    }

    /// The value of `name` in HKCU\Environment, nil if it is not there.
    static func environmentValue(_ text: String, _ name: String) -> String? {
        let entry = "\"\(name)\"=\""
        var inKey = false
        for line in text.split(separator: "\n", omittingEmptySubsequences: false) {
            if line.hasPrefix("[") { inKey = isEnvironmentHeader(line) } else if inKey, line.hasPrefix(entry), line.hasSuffix("\"") {
                return String(line.dropFirst(entry.count).dropLast())
            }
        }
        return nil
    }
}
