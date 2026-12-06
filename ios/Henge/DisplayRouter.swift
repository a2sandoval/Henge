import SwiftUI
import QuartzCore

/// Pixel dimensions and refresh rate of a connected host display surface.
struct DisplayMetrics: Equatable {
    let pixelWidth: UInt32
    let pixelHeight: UInt32
    let widthMM: UInt32
    let heightMM: UInt32
    let refreshHz: UInt32
}

/// Owned by SessionView, and shared with its display accessory. Only one layer
/// receives frames; the phone's input views stay alive when the monitor takes over.
@MainActor
final class DisplayRouter: ObservableObject {
    @Published private(set) var isExternal = false

    static let dynamicResizeKey = "henge.display.dynamicResize"

    private var targets = DisplayTargetSelection()
    private var layers: [UUID: CAMetalLayer] = [:]
    private var metrics: [UUID: DisplayMetrics] = [:]
    private var selected: UUID?
    private var lastAppliedMetrics: DisplayMetrics?
    private var resizeTask: Task<Void, Never>?

    func connect(_ id: UUID, layer: CAMetalLayer, role: DisplayTargetSelection.Role, metrics: DisplayMetrics? = nil) {
        layers[id] = layer
        if let metrics { self.metrics[id] = metrics }
        targets.connect(id, role: role)
        updateTarget()
    }

    func updateMetrics(_ id: UUID, metrics: DisplayMetrics) {
        guard self.metrics[id] != metrics else { return }
        self.metrics[id] = metrics
        if id == selected { scheduleResize(for: metrics) }
    }

    func disconnect(_ id: UUID) {
        targets.disconnect(id)
        metrics.removeValue(forKey: id)
        updateTarget()
        layers.removeValue(forKey: id)
    }

    /// Re-present the latest frame after layout or a return from the background,
    /// even when macOS is idle and isn't submitting another frame.
    func refresh(_ id: UUID? = nil) {
        guard id == nil || id == selected else { return }
        sendTarget()
    }

    private func updateTarget() {
        let next = targets.selected
        if next != selected {
            selected = next
            sendTarget()
            if let next, let m = metrics[next] { scheduleResize(for: m) }
        }
        if isExternal != targets.isExternal { isExternal = targets.isExternal }
    }

    private func sendTarget() {
        let layer = selected.flatMap { layers[$0] }
        henge_vm_set_display_layer(layer.map { Unmanaged.passUnretained($0).toOpaque() })
    }

    private func scheduleResize(for target: DisplayMetrics) {
        let enabled = UserDefaults.standard.object(forKey: Self.dynamicResizeKey) as? Bool ?? true
        guard enabled, henge_vm_state() == 1, henge_vm_gpu_frames() > 0 else { return }
        guard target != lastAppliedMetrics else { return }
        resizeTask?.cancel()
        resizeTask = Task { [weak self] in
            do { try await Task.sleep(nanoseconds: 250_000_000) } catch { return }
            guard let self, !Task.isCancelled, henge_vm_state() == 1 else { return }
            guard let active = self.selected, self.metrics[active] == target else { return }
            self.lastAppliedMetrics = target
            henge_vm_resize_display(target.pixelWidth, target.pixelHeight, target.widthMM, target.heightMM, target.refreshHz)
        }
    }
}
