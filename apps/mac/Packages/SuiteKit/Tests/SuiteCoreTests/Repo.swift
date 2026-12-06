import Foundation

/// Repository-relative fixture access (tests/fixtures, schemas/examples), shared with the C++ tests.
enum Repo {
    static let root: URL = URL(fileURLWithPath: #filePath)
        .deletingLastPathComponent()   // Repo.swift
        .deletingLastPathComponent()   // SuiteCoreTests
        .deletingLastPathComponent()   // Tests
        .deletingLastPathComponent()   // SuiteKit
        .deletingLastPathComponent()   // Packages
        .deletingLastPathComponent()   // mac
        .deletingLastPathComponent()   // apps
    static func url(_ relative: String) -> URL { root.appendingPathComponent(relative) }
    static func data(_ relative: String) throws -> Data { try Data(contentsOf: url(relative)) }
    static func json(_ relative: String) throws -> Any { try JSONSerialization.jsonObject(with: data(relative)) }
}
