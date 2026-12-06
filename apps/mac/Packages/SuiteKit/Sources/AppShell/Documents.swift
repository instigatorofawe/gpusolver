// Documents (gui.md §3.8, D24, D25): `.ispot` spot documents (gs.spotdoc/1, ReferenceFileDocument with undo,
// autosave, Versions, recents, window tabs) and `.isol` solutions opened read-only through
// DocumentGroup(viewing:) without reading the body (W0 prototype): the document's init never touches
// `regularFileContents`; the window takes the file URL and the engine opens it off the main actor.
import Combine
import Foundation
import SwiftUI
import UniformTypeIdentifiers
import SuiteCore

nonisolated extension UTType {
    /// `.ispot` (gs.spotdoc/1 JSON); declared in the app's Info.plist.
    public static let ispot = UTType(exportedAs: "local.gpusolver.spot", conformingTo: .json)
    /// `.isol` (gs.sol/1); declared in the app's Info.plist.
    public static let isol = UTType(exportedAs: "local.gpusolver.solution", conformingTo: .data)
}

/// Built-in templates (schemas/examples goldens, bundled with AppShell).
nonisolated public enum SpotTemplates {
    public struct Template: Identifiable, Hashable, Sendable {
        public var id: String
        public var title: String
        public var url: URL
    }
    public static var all: [Template] {
        guard let dir = Bundle.module.url(forResource: "Templates", withExtension: nil),
              let files = try? FileManager.default.contentsOfDirectory(at: dir, includingPropertiesForKeys: nil)
        else { return [] }
        return files.filter { $0.pathExtension == "ispot" }.sorted { $0.lastPathComponent < $1.lastPathComponent }
            .compactMap { u in
                guard let d = try? load(u) else { return nil }
                return Template(id: u.deletingPathExtension().lastPathComponent,
                                title: d.name ?? u.deletingPathExtension().lastPathComponent, url: u)
            }
    }
    public static func load(_ url: URL) throws -> SpotDocument {
        try JSONDecoder().decode(SpotDocument.self, from: Data(contentsOf: url))
    }
    /// The default new spot: S3 QsJh2h.
    public static var defaultDocument: SpotDocument {
        if let t = all.first(where: { $0.id == "S3_QsJh2h" }), let d = try? load(t.url) { return d }
        return SpotDocument(name: "New spot", spot: SpotSpec(
            game: .init(bb: 2), players: [.init(id: "BB", role: "OOP", stack: 975), .init(id: "BTN", role: "IP", stack: 975)],
            start: .init(street: "flop", board: "QsJh2h", pot: 55), ranges: ["BB": "", "BTN": ""],
            tree: .sizes(.init(sizes: .init()))))
    }
}

/// An `.ispot` document. Edits go through `update(_:undoManager:)`, which registers undo and so marks the
/// document dirty (autosave, Versions). `document` is set at init and otherwise only by the @MainActor
/// `update` / undo path; SwiftUI reads snapshots on the main thread, hence the unchecked Sendable.
public final class SpotFile: ReferenceFileDocument, @unchecked Sendable {
    nonisolated public static let readableContentTypes: [UTType] = [.ispot, .json]
    nonisolated public static let writableContentTypes: [UTType] = [.ispot]

    @Published public private(set) var document: SpotDocument

    nonisolated public init(document: SpotDocument = SpotTemplates.defaultDocument) { self.document = document }

    nonisolated public required init(configuration: ReadConfiguration) throws {
        guard let data = configuration.file.regularFileContents else { throw CocoaError(.fileReadCorruptFile) }
        document = try SpotFile.decode(data)
    }

    nonisolated public static func decode(_ data: Data) throws -> SpotDocument {
        do { return try JSONDecoder().decode(SpotDocument.self, from: data) }
        catch { throw CocoaError(.fileReadCorruptFile, userInfo: [NSLocalizedDescriptionKey: "Not a gs.spotdoc/1 file: \(error)"]) }
    }
    /// Pretty, key-sorted JSON (stable diffs; null members omitted, gs.spotdoc/1).
    nonisolated public static func encode(_ d: SpotDocument) throws -> Data {
        let e = JSONEncoder()
        e.outputFormatting = [.prettyPrinted, .sortedKeys, .withoutEscapingSlashes]
        return try e.encode(d) + Data("\n".utf8)
    }

    public func snapshot(contentType: UTType) throws -> SpotDocument { document }
    nonisolated public func fileWrapper(snapshot: SpotDocument, configuration: WriteConfiguration) throws -> FileWrapper {
        FileWrapper(regularFileWithContents: try SpotFile.encode(snapshot))
    }

    /// Applies `change`, registering its inverse with `undoManager` under `actionName`.
    @MainActor
    public func update(actionName: String, undoManager: UndoManager?, _ change: (inout SpotDocument) -> Void) {
        let before = document
        change(&document)
        guard document != before else { return }
        let after = document
        undoManager?.registerUndo(withTarget: self) { file in
            MainActor.assumeIsolated {
                file.replace(with: before, actionName: actionName, undoManager: undoManager, redo: after)
            }
        }
        undoManager?.setActionName(actionName)
    }
    @MainActor
    private func replace(with d: SpotDocument, actionName: String, undoManager: UndoManager?, redo: SpotDocument) {
        document = d
        undoManager?.registerUndo(withTarget: self) { file in
            MainActor.assumeIsolated {
                file.replace(with: redo, actionName: actionName, undoManager: undoManager, redo: d)
            }
        }
        undoManager?.setActionName(actionName)
    }
}

/// An `.isol` solution, read-only. Never reads the file body (D24): the window uses the URL.
nonisolated public struct SolutionFile: FileDocument {
    public static let readableContentTypes: [UTType] = [.isol]
    public static let writableContentTypes: [UTType] = []
    public let filename: String

    public init(configuration: ReadConfiguration) throws {
        // Deliberately not touching configuration.file.regularFileContents (that maps the whole file).
        filename = configuration.file.filename ?? "solution.isol"
    }
    public func fileWrapper(configuration: WriteConfiguration) throws -> FileWrapper {
        throw CocoaError(.featureUnsupported)
    }
}
