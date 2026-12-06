// W0 prototype (gui.md D24): does DocumentGroup(viewing:) read or map a large .isol before
// init(configuration:)? Measures disk bytes read by this process (proc_pid_rusage ri_diskio_bytesread),
// physical footprint and time at launch, at init(configuration:) and 2 s after the window appears, and
// appends one JSON line per stage to $ISOLVER_PROBE_LOG (default /tmp/isolver_probe.jsonl).
// A file whose name contains "control" is read on purpose in init (positive control for the measurement).
// Build and run: run_probe.sh.
import Darwin
import SwiftUI
import UniformTypeIdentifiers

let launch = Date()
func usage() -> (read: UInt64, footprint: UInt64) {
    var info = rusage_info_v4()
    let rc = withUnsafeMutablePointer(to: &info) {
        $0.withMemoryRebound(to: rusage_info_t?.self, capacity: 1) { proc_pid_rusage(getpid(), RUSAGE_INFO_V4, $0) }
    }
    return rc == 0 ? (info.ri_diskio_bytesread, info.ri_phys_footprint) : (0, 0)
}
/// Bytes of this process's address space mapped from files whose path ends in ".isol".
func isolMappedBytes() -> UInt64 {
    var address: mach_vm_address_t = 0
    var total: UInt64 = 0
    while true {
        var size: mach_vm_size_t = 0
        var info = vm_region_basic_info_data_64_t()
        var count = mach_msg_type_number_t(MemoryLayout<vm_region_basic_info_data_64_t>.size / MemoryLayout<Int32>.size)
        var object: mach_port_t = 0
        let kr = withUnsafeMutablePointer(to: &info) {
            $0.withMemoryRebound(to: Int32.self, capacity: Int(count)) {
                mach_vm_region(mach_task_self_, &address, &size, VM_REGION_BASIC_INFO_64, $0, &count, &object)
            }
        }
        if kr != KERN_SUCCESS { break }
        var buf = [CChar](repeating: 0, count: Int(MAXPATHLEN))
        if proc_regionfilename(getpid(), address, &buf, UInt32(buf.count)) > 0,
           String(cString: buf).hasSuffix(".isol") { total += size }
        address += size
    }
    return total
}
func log(_ stage: String, _ extra: [String: Any] = [:]) {
    let u = usage()
    var o: [String: Any] = ["stage": stage, "disk_read_bytes": u.read, "footprint_bytes": u.footprint,
                            "isol_mapped_bytes": isolMappedBytes(), "t_s": Date().timeIntervalSince(launch)]
    o.merge(extra) { $1 }
    let path = ProcessInfo.processInfo.environment["ISOLVER_PROBE_LOG"] ?? "/tmp/isolver_probe.jsonl"
    let line = (try? JSONSerialization.data(withJSONObject: o, options: [.sortedKeys])) ?? Data()
    if let h = FileHandle(forWritingAtPath: path) {
        h.seekToEndOfFile(); h.write(line + Data("\n".utf8)); try? h.close()
    } else {
        FileManager.default.createFile(atPath: path, contents: line + Data("\n".utf8))
    }
}

extension UTType {
    static let isol = UTType(exportedAs: "local.gpusolver.solution")
}

struct SolutionFile: FileDocument {
    static var readableContentTypes: [UTType] { [.isol] }
    var name = ""
    var headerBytes = 0
    init(configuration: ReadConfiguration) throws {
        let f = configuration.file
        name = f.filename ?? "?"
        var extra: [String: Any] = ["file": name, "is_regular": f.isRegularFile]
        if name.contains("control") {
            // Positive control: touch every page of the contents, so a real read must show up.
            if let d = f.regularFileContents {
                var sum: UInt64 = 0
                d.withUnsafeBytes { raw in
                    for i in stride(from: 0, to: raw.count, by: 4096) { sum &+= UInt64(raw[i]) }
                }
                headerBytes = d.count
                extra["touched_contents"] = d.count
                extra["checksum"] = sum
            }
        }
        log("init(configuration:)", extra)
    }
    func fileWrapper(configuration: WriteConfiguration) throws -> FileWrapper {
        throw CocoaError(.featureUnsupported)
    }
}

@main
struct DocViewingProbeApp: App {
    init() { log("app.init") }
    var body: some Scene {
        DocumentGroup(viewing: SolutionFile.self) { file in
            Text("opened \(file.document.name)")
                .frame(width: 320, height: 120)
                .task {
                    try? await Task.sleep(for: .seconds(2))
                    log("window+2s", ["file": file.document.name])
                    try? await Task.sleep(for: .milliseconds(200))
                    NSApplication.shared.terminate(nil)
                }
        }
    }
}
