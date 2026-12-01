import SwiftUI
import AppKit

@MainActor
final class Model: ObservableObject {
    @Published var volumes: [NTFSVolume] = []
    @Published var autoMount = Engine.daemonInstalled
    @Published var busy: Set<String> = []
    @Published var message: String?
    /// The auto-mount helper answers with a different version than this app.
    @Published var helperOutdated = false
    private var timer: Timer?

    init() {
        refresh()
        timer = Timer.scheduledTimer(withTimeInterval: 2, repeats: true) { [weak self] _ in
            Task { @MainActor in self?.refresh() }
        }
    }

    func refresh() {
        Task.detached {
            let v = Engine.volumes()
            let installed = Engine.daemonInstalled
            let helper = installed ? Engine.helperVersion() : nil
            let outdated = helper != nil && helper != Engine.appVersion
            await MainActor.run {
                if self.volumes != v { self.volumes = v }
                if self.autoMount != installed { self.autoMount = installed }
                if self.helperOutdated != outdated { self.helperOutdated = outdated }
            }
        }
    }

    func perform(_ v: NTFSVolume, _ work: @escaping () -> String?) {
        busy.insert(v.bsd)
        message = nil
        Task.detached {
            let err = work()
            try? await Task.sleep(nanoseconds: 1_200_000_000)
            await MainActor.run {
                self.busy.remove(v.bsd)
                self.message = err
                self.refresh()
            }
        }
    }

    func toggleAutoMount() {
        let target = !autoMount
        Task.detached {
            let err = Engine.setAutoMount(target)
            await MainActor.run { self.message = err; self.refresh() }
        }
    }

    /// Reinstalls the helper from this app's copy of the engine.
    func updateHelper() {
        Task.detached {
            let err = Engine.setAutoMount(true)
            await MainActor.run { self.message = err; self.refresh() }
        }
    }
}

struct VolumeRow: View {
    let v: NTFSVolume
    @ObservedObject var model: Model

    private var status: (text: String, color: Color) {
        switch v.state {
        case .mountedRW: return ("Read & write", .green)
        case .mountedRO: return ("Read-only (Windows hibernated or disk protected)", .orange)
        case .system: return ("Mounted by another driver", .secondary)
        case .unmounted: return ("Not mounted", .secondary)
        }
    }

    var body: some View {
        HStack(spacing: 10) {
            Image(systemName: "externaldrive.fill").font(.title2).foregroundStyle(status.color)
            VStack(alignment: .leading, spacing: 2) {
                Text(v.label).font(.headline).lineLimit(1)
                Text("\(v.sizeText) · \(v.bsd) · \(status.text)").font(.caption).foregroundStyle(.secondary).lineLimit(2)
            }
            Spacer()
            if model.busy.contains(v.bsd) {
                ProgressView().controlSize(.small)
            } else if v.state == .mountedRW || v.state == .mountedRO {
                Button("Show") { NSWorkspace.shared.open(URL(fileURLWithPath: v.mountPoint)) }
                Button("Eject") { model.perform(v) { Engine.unmount(v) } }
            } else {
                Menu(v.state == .system ? "Take over" : "Mount") {
                    Button("Read & write") { model.perform(v) { Engine.mount(v, readOnly: false) } }
                    Button("Read-only") { model.perform(v) { Engine.mount(v, readOnly: true) } }
                }.fixedSize()
            }
        }
        .padding(.vertical, 4)
    }
}

struct PanelView: View {
    @ObservedObject var model: Model

    var body: some View {
        VStack(alignment: .leading, spacing: 8) {
            HStack {
                Text("Quillmount").font(.title3.bold())
                Spacer()
                Button { model.refresh() } label: { Image(systemName: "arrow.clockwise") }.buttonStyle(.borderless)
            }
            if model.volumes.isEmpty {
                Text("No NTFS drives connected.").foregroundStyle(.secondary).padding(.vertical, 12)
            } else {
                ForEach(model.volumes) { VolumeRow(v: $0, model: model); Divider() }
            }
            if let m = model.message, !m.isEmpty {
                Text(m).font(.caption).foregroundStyle(.red).fixedSize(horizontal: false, vertical: true)
            }
            Toggle(isOn: Binding(get: { model.autoMount }, set: { _ in model.toggleAutoMount() })) {
                VStack(alignment: .leading) {
                    Text("Mount NTFS drives automatically")
                    Text("Asks for your password once. No restart, no system extension.")
                        .font(.caption).foregroundStyle(.secondary)
                }
            }.toggleStyle(.switch)
            if model.autoMount && model.helperOutdated {
                HStack(alignment: .top) {
                    Text("The automatic-mount helper is from an older version of Quillmount. Updating it ejects mounted NTFS drives.")
                        .font(.caption).foregroundStyle(.orange).fixedSize(horizontal: false, vertical: true)
                    Spacer()
                    Button("Update helper") { model.updateHelper() }
                }
            }
            HStack {
                Text("v\(Engine.appVersion)").font(.caption).foregroundStyle(.secondary)
                Spacer()
                Button("Quit") { NSApp.terminate(nil) }
            }
        }
        .padding(14)
        .frame(width: 420)
    }
}

@main
struct QuillmountApp: App {
    @StateObject private var model = Model()

    var body: some Scene {
        MenuBarExtra("Quillmount", systemImage: "externaldrive.badge.checkmark") {
            PanelView(model: model)
        }
        .menuBarExtraStyle(.window)
    }
}
