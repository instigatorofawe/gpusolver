// Settings scene (⌘,; gui.md §2.13 "Settings", Pio's grouping): Appearance, Data presentation, Solver,
// Files, Shortcuts. Values live in UserDefaults under the keys of `Pref`; the panes edit them with
// @AppStorage, `Preferences.current` turns them into the presentation values PokerUI takes (ActionPalette,
// GridOptions, ValueDisplay), and open windows read `PreferencesStore.shared.current`, which follows every
// change, so a new palette or band order redraws the open grids at once.
import Observation
import AppKit
import SwiftUI
import PokerUI
import SuiteCore

/// UserDefaults keys (stable; renaming one loses the user's setting).
public enum Pref {
    // Appearance
    public static let palettePreset = "appearance.palette"          // PalettePreset raw value
    public static let sizeShading = "appearance.sizeShading"         // SizeShading raw value
    public static let bandOrder = "appearance.bandOrder"             // BandOrder raw value
    public static let cellWeight = "appearance.cellWeight"           // CellWeightMode raw value
    public static let fourColorDeck = "appearance.fourColorDeck"     // Bool
    public static let heatPalette = "appearance.heatPalette"         // HeatScale.Palette raw value
    public static let actionNumbers = "appearance.actionNumbers"     // Bool: per-action numbers in wide cells
    /// JSON object {palette key ("bet.le50") or exact size ("bet:75%") → "#RRGGBB"} (C6 §1 overrides).
    /// No editor yet (U4b / U8 add it); set with `defaults write` or `Preferences.encodeOverrides`.
    public static let paletteOverrides = "appearance.paletteOverrides"
    // Data presentation
    public static let units = "data.units"                           // Units raw value
    public static let refreshOn = "data.refreshOn"                   // "hover" | "click"
    public static let showFoldedHands = "data.showFoldedHands"       // Bool
    public static let nodeIDForm = "data.nodeIDForm"                 // PioNodeID.Form raw value
    // Solver
    public static let backend = "solver.backend"                     // "hybrid" | "cpu"
    public static let performance = "solver.performance"             // PerformanceProfile raw value
    public static let threads = "solver.threads"                     // Int, 0 = all cores
    public static let accuracy = "solver.accuracy"                   // Double, % of the starting pot
    public static let maxIterations = "solver.maxIterations"         // Int, 0 = none
    public static let isomorphism = "solver.isomorphism"             // Bool
    public static let memoryWarning = "solver.memoryWarningPct"      // Double, % of available memory
    // Files
    public static let libraryRoot = "files.libraryRoot"              // path; default ~/Documents/iSolver
    public static let defaultSaveMode = "files.defaultSaveMode"      // SaveMode raw value
    // Shortcuts
    public static let verticalModifier = "shortcuts.verticalModifier" // "command" | "control"
    public static let numberKeys = "shortcuts.numberKeys"             // Bool: 1-9 take actions

    public static let defaults: [String: Any] = [
        palettePreset: PalettePreset.classic.rawValue, sizeShading: SizeShading.absolute.rawValue,
        bandOrder: BandOrder.aggressiveFirst.rawValue, cellWeight: CellWeightMode.none.rawValue,
        paletteOverrides: "{}", fourColorDeck: false, heatPalette: HeatScale.Palette.standard.rawValue, actionNumbers: true,
        units: Units.chips.rawValue, refreshOn: "hover", showFoldedHands: false,
        nodeIDForm: PioNodeID.Form.pio.rawValue,
        backend: "hybrid", performance: PerformanceProfile.balanced.rawValue, threads: 0, accuracy: 0.3,
        maxIterations: 0, isomorphism: true, memoryWarning: 70.0,
        libraryRoot: Preferences.defaultLibraryRoot.path, defaultSaveMode: SaveMode.standard.rawValue,
        verticalModifier: "command", numberKeys: true,
    ]
    /// Registers the defaults (once, at launch).
    public static func register(in d: UserDefaults = .standard) { d.register(defaults: defaults) }
}

/// Typed snapshot of the presentation settings.
public struct Preferences: Equatable {
    public var palette: ActionPalette
    public var bandOrder: BandOrder
    public var cellWeight: CellWeightMode
    public var fourColorDeck: Bool
    public var heatPalette: HeatScale.Palette
    public var actionNumbers: Bool
    public var units: Units
    public var nodeIDForm: PioNodeID.Form

    public static var defaultLibraryRoot: URL {
        FileManager.default.urls(for: .documentDirectory, in: .userDomainMask)[0].appendingPathComponent("iSolver", isDirectory: true)
    }

    public static func current(_ d: UserDefaults = .standard) -> Preferences {
        func s(_ k: String) -> String { d.string(forKey: k) ?? (Pref.defaults[k] as? String ?? "") }
        return Preferences(
            palette: ActionPalette(preset: PalettePreset(rawValue: s(Pref.palettePreset)) ?? .classic,
                                   shading: SizeShading(rawValue: s(Pref.sizeShading)) ?? .absolute,
                                   overrides: decodeOverrides(s(Pref.paletteOverrides))),
            bandOrder: BandOrder(rawValue: s(Pref.bandOrder)) ?? .aggressiveFirst,
            cellWeight: CellWeightMode(rawValue: s(Pref.cellWeight)) ?? .none,
            fourColorDeck: d.bool(forKey: Pref.fourColorDeck),
            heatPalette: HeatScale.Palette(rawValue: s(Pref.heatPalette)) ?? .standard,
            actionNumbers: d.object(forKey: Pref.actionNumbers) as? Bool ?? true,
            units: Units(rawValue: s(Pref.units)) ?? .chips,
            nodeIDForm: PioNodeID.Form(rawValue: s(Pref.nodeIDForm)) ?? .pio)
    }

    /// `{"bet.le50": "#E5674A", "bet:75%": "#AA0000"}` → overrides; malformed entries are skipped.
    public static func decodeOverrides(_ json: String) -> [String: RGB] {
        guard let d = json.data(using: .utf8),
              let o = try? JSONDecoder().decode([String: String].self, from: d) else { return [:] }
        return o.compactMapValues(RGB.init(hex:))
    }
    public static func encodeOverrides(_ o: [String: RGB]) -> String {
        let e = JSONEncoder()
        e.outputFormatting = .sortedKeys
        return (try? e.encode(o.mapValues(\.hex))).map { String(decoding: $0, as: UTF8.self) } ?? "{}"
    }

    public func gridOptions(units: Units, bigBlind: Double, filter: Set<Int>) -> GridOptions {
        GridOptions(palette: palette, bandOrder: bandOrder, weightMode: cellWeight, units: units, bigBlind: bigBlind,
                    heatPalette: heatPalette, actionFilter: filter, showActionNumbers: actionNumbers)
    }
    public func display(units: Units, bigBlind: Double) -> ValueDisplay {
        ValueDisplay(units: units, bigBlind: bigBlind, palette: palette, bandOrder: bandOrder)
    }
}

/// The presentation settings as open windows see them: re-read whenever UserDefaults change (Settings
/// writes through @AppStorage), published only when they differ, so views that read `current` in `body`
/// redraw on a settings change and on nothing else.
@MainActor @Observable
public final class PreferencesStore {
    public static let shared = PreferencesStore()
    public private(set) var current: Preferences
    @ObservationIgnored private let defaults: UserDefaults
    @ObservationIgnored nonisolated(unsafe) private var observer: NSObjectProtocol?

    public init(defaults: UserDefaults = .standard) {
        self.defaults = defaults
        current = Preferences.current(defaults)
        observer = NotificationCenter.default.addObserver(forName: UserDefaults.didChangeNotification, object: nil,
                                                          queue: .main) { [weak self] _ in
            MainActor.assumeIsolated { self?.reload() }
        }
    }
    deinit { if let observer { NotificationCenter.default.removeObserver(observer) } }

    /// Re-reads the defaults (also called by the notification).
    public func reload() {
        let p = Preferences.current(defaults)
        if p != current { current = p }
    }
}

public struct SettingsView: View {
    public init() {}
    public var body: some View {
        TabView {
            Tab("Appearance", systemImage: "paintpalette") { AppearancePane() }
            Tab("Data", systemImage: "number") { DataPane() }
            Tab("Solver", systemImage: "cpu") { SolverPane() }
            Tab("Files", systemImage: "folder") { FilesPane() }
            Tab("Shortcuts", systemImage: "keyboard") { ShortcutsPane() }
        }
        .frame(width: 520)
        .scenePadding()
    }
}

struct AppearancePane: View {
    @AppStorage(Pref.palettePreset) var preset = PalettePreset.classic.rawValue
    @AppStorage(Pref.sizeShading) var shading = SizeShading.absolute.rawValue
    @AppStorage(Pref.bandOrder) var bandOrder = BandOrder.aggressiveFirst.rawValue
    @AppStorage(Pref.cellWeight) var cellWeight = CellWeightMode.none.rawValue
    @AppStorage(Pref.heatPalette) var heat = HeatScale.Palette.standard.rawValue
    @AppStorage(Pref.fourColorDeck) var fourColor = false
    @AppStorage(Pref.actionNumbers) var actionNumbers = true

    var body: some View {
        Form {
            Picker("Action colours", selection: $preset) {
                Text("Classic").tag(PalettePreset.classic.rawValue)
                Text("Colour-blind (Okabe–Ito)").tag(PalettePreset.colorBlind.rawValue)
            }
            PaletteSwatches(preset: PalettePreset(rawValue: preset) ?? .classic)
            Picker("Size shading", selection: $shading) {
                Text("Absolute (by % pot)").tag(SizeShading.absolute.rawValue)
                Text("Relative to the node (Pio)").tag(SizeShading.relative.rawValue)
            }
            Picker("Band order", selection: $bandOrder) {
                Text("Aggressive first (Pio)").tag(BandOrder.aggressiveFirst.rawValue)
                Text("Passive first (engine order)").tag(BandOrder.engine.rawValue)
            }
            Picker("Cell weight", selection: $cellWeight) {
                Text("Full cell (Pio)").tag(CellWeightMode.none.rawValue)
                Text("Fill height = weight in range").tag(CellWeightMode.fillHeight.rawValue)
            }
            Toggle("Per-action numbers in wide cells", isOn: $actionNumbers)
            Picker("Value heat maps", selection: $heat) {
                Text("Purple – grey – green").tag(HeatScale.Palette.standard.rawValue)
                Text("Red – yellow – green (Pio)").tag(HeatScale.Palette.pio.rawValue)
            }
            Toggle("Four-colour deck", isOn: $fourColor)
        }
        .formStyle(.grouped)
    }
}

struct PaletteSwatches: View {
    let preset: PalettePreset
    var body: some View {
        HStack(spacing: 3) {
            ForEach(PaletteKey.allCases, id: \.self) { k in
                RoundedRectangle(cornerRadius: 3).fill(Color(preset.colors[k]!)).frame(width: 30, height: 16)
                    .help(k.rawValue)
            }
        }
        .accessibilityHidden(true)
    }
}

struct DataPane: View {
    @AppStorage(Pref.units) var units = Units.chips.rawValue
    @AppStorage(Pref.refreshOn) var refreshOn = "hover"
    @AppStorage(Pref.showFoldedHands) var folded = false
    @AppStorage(Pref.nodeIDForm) var form = PioNodeID.Form.pio.rawValue
    var body: some View {
        Form {
            Picker("Units", selection: $units) {
                Text("Chips").tag(Units.chips.rawValue); Text("% pot").tag(Units.pot.rawValue); Text("Big blinds").tag(Units.bb.rawValue)
            }
            Picker("Combo detail refreshes on", selection: $refreshOn) {
                Text("Hover").tag("hover"); Text("Click (Pio option)").tag("click")
            }
            Toggle("Show folded hands", isOn: $folded)
            Picker("Node id", selection: $form) {
                Text("Pio form (r:0:c:b18)").tag(PioNodeID.Form.pio.rawValue)
                Text("Canonical (X/B18)").tag(PioNodeID.Form.canonical.rawValue)
            }
            Section("v0.2") {
                LabeledContent("Real frequencies, line memory, auto-refresh", value: "later").foregroundStyle(.secondary)
            }
        }
        .formStyle(.grouped)
    }
}

struct SolverPane: View {
    @AppStorage(Pref.backend) var backend = "hybrid"
    @AppStorage(Pref.performance) var perf = PerformanceProfile.balanced.rawValue
    @AppStorage(Pref.threads) var threads = 0
    @AppStorage(Pref.accuracy) var accuracy = 0.3
    @AppStorage(Pref.maxIterations) var maxIterations = 0
    @AppStorage(Pref.isomorphism) var iso = true
    @AppStorage(Pref.memoryWarning) var memWarn = 70.0
    var body: some View {
        Form {
            Picker("Backend", selection: $backend) { Text("hybrid (CPU + GPU)").tag("hybrid"); Text("cpu").tag("cpu") }
            Picker("Performance", selection: $perf) {
                Text("Default (all cores, below the UI)").tag(PerformanceProfile.balanced.rawValue)
                Text("Background (other apps first)").tag(PerformanceProfile.background.rawValue)
                Text("Max").tag(PerformanceProfile.max.rawValue)
            }
            Stepper("Threads: \(threads == 0 ? "all cores" : "\(threads)")", value: $threads, in: 0...ProcessInfo.processInfo.activeProcessorCount)
            LabeledContent("Accuracy (% of pot)") {
                TextField("", value: $accuracy, format: .number.precision(.fractionLength(0...3))).frame(width: 80)
            }
            LabeledContent("Max iterations (0 = none)") {
                TextField("", value: $maxIterations, format: .number).frame(width: 80)
            }
            Toggle("Suit isomorphism", isOn: $iso)
            LabeledContent("Memory warning above") {
                HStack { TextField("", value: $memWarn, format: .number).frame(width: 50); Text("% of available") }
            }
        }
        .formStyle(.grouped)
    }
}

struct FilesPane: View {
    @AppStorage(Pref.libraryRoot) var root = Preferences.defaultLibraryRoot.path
    @AppStorage(Pref.defaultSaveMode) var mode = SaveMode.standard.rawValue
    var body: some View {
        Form {
            LabeledContent("Library folder") {
                HStack {
                    Text(root).lineLimit(1).truncationMode(.middle).foregroundStyle(.secondary)
                    Button("Choose…") { choose() }
                    Button("Reveal") { NSWorkspace.shared.activateFileViewerSelecting([URL(fileURLWithPath: root)]) }
                }
            }
            Text("Spots in Trees/, ranges in Ranges/, solutions in Solutions/ (Pio-like folders).")
                .font(.caption).foregroundStyle(.secondary)
            Picker("Default save mode", selection: $mode) {
                Text("Standard").tag(SaveMode.standard.rawValue)
                Text("Full (v0.2)").tag(SaveMode.full.rawValue).disabled(true)
            }
        }
        .formStyle(.grouped)
    }
    func choose() {
        let p = NSOpenPanel()
        p.canChooseDirectories = true; p.canChooseFiles = false; p.canCreateDirectories = true
        p.directoryURL = URL(fileURLWithPath: root)
        if p.runModal() == .OK, let u = p.url { root = u.path }
    }
}

struct ShortcutsPane: View {
    @AppStorage(Pref.verticalModifier) var vertical = "command"
    @AppStorage(Pref.numberKeys) var numberKeys = true
    var body: some View {
        Form {
            Picker("Vertical browsing", selection: $vertical) {
                Text("⌘ + arrows").tag("command")
                Text("⌃ + arrows (conflicts with Mission Control)").tag("control")
            }
            Toggle("Number keys 1–9 take actions in the browser", isOn: $numberKeys)
        }
        .formStyle(.grouped)
    }
}
