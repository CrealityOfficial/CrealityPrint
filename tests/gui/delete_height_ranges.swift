// macOS integration test. Run from the repository root in a terminal with Accessibility access:
// swift tests/gui/delete_height_ranges.swift "/path/to/Creality Print.app"
// Only the new process receives events. No screen coordinates or user profiles are needed.
import Cocoa
import Carbon.HIToolbox

struct Failure: Error, CustomStringConvertible {
    let description: String
    init(_ message: String) { description = message }
}

func run() throws {
    guard CommandLine.arguments.count == 2,
          let app = Bundle(path: CommandLine.arguments[1]),
          let executable = app.executableURL, executable.lastPathComponent == "CrealityPrint",
          let resources = app.resourceURL,
          let version = app.infoDictionary?["CFBundleShortVersionString"] as? String
    else { throw Failure("Pass a built Creality Print .app bundle") }
    guard AXIsProcessTrusted() else { throw Failure("Accessibility permission required") }

    let files = FileManager.default
    let project = URL(fileURLWithPath: "tests/data/test_3mf/three_cubes_layer_height_only.3mf")
    guard files.isReadableFile(atPath: project.path) else { throw Failure("Missing \(project.path)") }
    let work = files.temporaryDirectory.appendingPathComponent("delete-layers-\(UUID())")
    let data = work.appendingPathComponent("data")
    // CREALITYPRINT_DATA_VERSION is independent of the bundle version.
    let profile = data.appendingPathComponent("Creality Print/8.0")
    let system = profile.appendingPathComponent("system")
    try files.createDirectory(at: system, withIntermediateDirectories: true)
    defer { try? files.removeItem(at: work) }
    for name in ["Creality", "Creality.json"] {
        try files.copyItem(at: resources.appendingPathComponent("profiles/\(name)"),
                           to: system.appendingPathComponent(name))
    }
    let printer = "Creality K2 Plus 0.4 nozzle"
    let filament = "Hyper PLA @\(printer)"
    let settings: [String: Any] = [
        "app": ["version": version, "language": "en_US", "single_instance": false,
                "check_updates": false, "sync_user_preset": false, "sync_system_preset": false,
                "stealth_mode": true, "backup_switch": false, "default_page": "1",
                "show_home_page": false, "show_startup_tips": false, "is_first_install": "0",
                "easy_print_mode": "0", "import_project_action": "1", "user_mode": "advanced"],
        "firstguide": ["finish": "1"], "header": "CrealityPrint \(version)",
        "models": [["vendor": "Creality", "model": "Creality K2 Plus", "nozzle_diameter": "0.4"]],
        "filaments": [filament],
        "presets": ["machine": printer, "process": "0.20mm Standard @\(printer)",
                    "filaments": [filament], "filament_colors": "#36A4DA"]
    ]
    try JSONSerialization.data(withJSONObject: settings).write(to: profile.appendingPathComponent("Creality.conf"))

    let process = Process()
    process.executableURL = executable
    process.currentDirectoryURL = work
    process.arguments = ["--datadir", data.path, project.path]
    var env = ProcessInfo.processInfo.environment
    for key in ["HOME", "CFFIXED_USER_HOME", "TMPDIR"] { env[key] = work.path + "/" }
    process.environment = env
    process.standardOutput = FileHandle.nullDevice
    process.standardError = FileHandle.nullDevice
    try process.run()
    let pid = process.processIdentifier
    defer {
        if process.isRunning { process.terminate() }
        for _ in 0..<20 {
            if !process.isRunning { break }
            usleep(100_000)
        }
        if process.isRunning { kill(pid, SIGKILL) }
        process.waitUntilExit()
    }

    func key(_ code: Int, _ flags: CGEventFlags = []) throws {
        for down in [true, false] {
            guard process.isRunning, let event = CGEvent(keyboardEventSource: nil,
                    virtualKey: CGKeyCode(code), keyDown: down) else { throw Failure("Cannot send key") }
            event.flags = flags
            event.postToPid(pid)
            usleep(80_000)
        }
    }

    // Each step must produce a new scene update, even if the expected count
    // already appeared during startup or the previous undo.
    let logs = profile.appendingPathComponent("log")
    var offset = 0
    func expect(_ step: String, _ count: Int, _ markers: [String] = []) throws {
        let deadline = ProcessInfo.processInfo.systemUptime + 30
        var missing = markers
        var lastScene: Substring?
        while process.isRunning && ProcessInfo.processInfo.systemUptime < deadline {
            let entries = (try? files.contentsOfDirectory(at: logs, includingPropertiesForKeys: nil)) ?? []
            if let log = entries.first(where: { $0.lastPathComponent.hasSuffix("_\(pid).log.0") }),
               let bytes = try? Data(contentsOf: log) {
                let text = String(decoding: bytes.dropFirst(offset), as: UTF8.self)
                lastScene = text.split(separator: "\n").last { $0.contains("stage=scene_reload canvas=0 ") }
                missing = markers.filter { !text.contains($0) }
                if lastScene?.contains(" objects=\(count) ") == true && missing.isEmpty {
                    offset = bytes.count
                    print("\(step) passed (\(count) objects)")
                    return
                }
            }
            usleep(100_000)
        }
        throw Failure("\(step) failed, expected \(count) objects. Process running: \(process.isRunning). " +
                      "Missing log entries: \(missing). Last scene: \(lastScene ?? "none")")
    }

    try expect("Load", 3, ["load_files start filename \(project.path)", "load_files end"])
    usleep(800_000)
    for attempt in 1...2 {
        try key(kVK_ANSI_A, .maskCommand)
        try key(kVK_Delete)
        try expect("Delete \(attempt)", 0, [
            "Batch deletion: items_count=3", "Model::delete_object(idx=2) - Object name: 'TestCube-03'",
            "Model::delete_object(idx=1) - Object name: 'TestCube-02'", "layer_config_ranges: 1",
            "Model::delete_object(idx=0) - Object name: 'TestCube-01'"
        ])
        try key(kVK_ANSI_Z, .maskCommand)
        try expect("Undo \(attempt)", 3)
        if attempt == 1 {
            try key(kVK_ANSI_Y, .maskCommand)
            try expect("Redo", 0)
            try key(kVK_ANSI_Z, .maskCommand)
            try expect("Undo redo", 3)
        }
    }
}

do { try run() }
catch { fputs("\(error)\n", stderr); exit(1) }
