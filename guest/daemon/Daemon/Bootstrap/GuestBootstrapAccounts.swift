// SPDX-License-Identifier: GPL-3.0-or-later
import Darwin
import Foundation

/// The databases the bootstrap's programs look accounts and passwords up in,
/// which pwd_mkdb makes from master.passwd. iDroid's app tells by the same
/// times whether a password it wrote is in effect (BootstrapAccounts.java).
struct GuestBootstrapAccounts {
    enum State {
        /// No master.passwd yet: a package brings it.
        case absent
        case current
        /// A database was never made.
        case incomplete
        /// A database is older than master.passwd, and may have the passwords
        /// from before a change.
        case outdated
    }

    private static let databases = ["pwd.db", "spwd.db"]
    private let etc: String

    init(root: String) {
        etc = root + "/etc/"
    }

    func state() throws -> State {
        guard let master = try modified("master.passwd") else { return .absent }
        let made = try Self.databases.map { try modified($0) }
        if made.contains(where: { $0.map { Self.earlier($0, master) } ?? false }) {
            return .outdated
        }
        return made.contains { $0 == nil } ? .incomplete : .current
    }

    /// Runs pwd_mkdb, and gives the databases the time of the master.passwd it
    /// started from. Not of the one there afterwards: the app may have written
    /// another meanwhile, which is then the newer one, whatever the clock says.
    func rebuild(_ makeDatabases: () throws -> Void) throws {
        let source = try modified("master.passwd")
        try makeDatabases()
        guard let source else { return }
        for name in Self.databases where try modified(name) != nil {
            guard utimensat(AT_FDCWD, etc + name, [source, source], 0) == 0 else { throw failure(name) }
        }
    }

    /// The jobs of `plists` that may start. A server that asks for a password
    /// would take the one from before a change that is not in the databases.
    func startable(_ plists: [String]) -> [String] {
        // Where the state cannot be told, it is not known to be current.
        guard (try? state()) ?? .outdated == .outdated else { return plists }
        return plists.filter { name in !["ssh", "dropbear"].contains { name.lowercased().contains($0) } }
    }

    private static func earlier(_ a: timespec, _ b: timespec) -> Bool {
        (a.tv_sec, a.tv_nsec) < (b.tv_sec, b.tv_nsec)
    }

    private func modified(_ name: String) throws -> timespec? {
        var info = stat()
        guard lstat(etc + name, &info) == 0 else {
            if errno == ENOENT { return nil }
            throw failure(name)
        }
        return info.st_mtimespec
    }

    private func failure(_ name: String) -> any Error {
        GuestAPIError.operationFailed("\(etc)\(name): \(String(cString: strerror(errno)))")
    }
}
