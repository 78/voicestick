import Foundation

final class SecondaryButtonClicks {
    private struct PendingClick {
        let releaseMs: UInt64
        let perform: () -> Void
    }

    private static let intervalMs = 180
    static let defaultLongPressThresholdMs = 650

    private let longPressThresholdMs: Int
    private var pendingClicks: [UUID: PendingClick] = [:]
    private var secondPresses: [UUID: PendingClick] = [:]
    private var longPressWorkItems: [UUID: DispatchWorkItem] = [:]
    private var longPressFired: Set<UUID> = []

    init(longPressThresholdMs: Int = SecondaryButtonClicks.defaultLongPressThresholdMs) {
        self.longPressThresholdMs = longPressThresholdMs
    }

    func press(
        from peripheralID: UUID,
        at timestampMs: UInt64,
        canDoubleClick: Bool,
        onLongPress: (() -> Void)? = nil
    ) {
        cancelLongPress(for: peripheralID)
        longPressFired.remove(peripheralID)

        var isSecondPress = false
        if let first = pendingClicks.removeValue(forKey: peripheralID) {
            if canDoubleClick, timestampMs >= first.releaseMs,
               timestampMs - first.releaseMs <= Self.intervalMs {
                secondPresses[peripheralID] = first
                isSecondPress = true
            } else {
                first.perform()
            }
        }

        guard !isSecondPress, let onLongPress else { return }
        let workItem = DispatchWorkItem { [weak self] in
            guard let self else { return }
            self.longPressWorkItems.removeValue(forKey: peripheralID)
            self.pendingClicks.removeValue(forKey: peripheralID)
            self.longPressFired.insert(peripheralID)
            onLongPress()
        }
        longPressWorkItems[peripheralID] = workItem
        DispatchQueue.main.asyncAfter(deadline: .now() + .milliseconds(longPressThresholdMs), execute: workItem)
    }

    func release(
        from peripheralID: UUID,
        at timestampMs: UInt64,
        heldFor durationMs: UInt64,
        canDoubleClick: @escaping () -> Bool,
        onSingleClick: @escaping () -> Void,
        onDoubleClick: () -> Void
    ) {
        cancelLongPress(for: peripheralID)
        if longPressFired.remove(peripheralID) != nil {
            return
        }
        if let first = secondPresses.removeValue(forKey: peripheralID) {
            if durationMs <= Self.intervalMs, canDoubleClick() {
                onDoubleClick()
                return
            }
            first.perform()
        }
        guard durationMs < 3_000 else { return }
        guard canDoubleClick() else {
            onSingleClick()
            return
        }

        pendingClicks[peripheralID] = PendingClick(releaseMs: timestampMs) {
            if canDoubleClick() { onSingleClick() }
        }
        DispatchQueue.main.asyncAfter(deadline: .now() + .milliseconds(Self.intervalMs)) { [weak self] in
            guard let self, self.pendingClicks[peripheralID]?.releaseMs == timestampMs else { return }
            self.pendingClicks.removeValue(forKey: peripheralID)?.perform()
        }
    }

    func cancelAll() {
        pendingClicks.removeAll()
        secondPresses.removeAll()
        for workItem in longPressWorkItems.values {
            workItem.cancel()
        }
        longPressWorkItems.removeAll()
        longPressFired.removeAll()
    }

    func removeDisconnected(isConnected: (UUID) -> Bool) {
        pendingClicks = pendingClicks.filter { isConnected($0.key) }
        secondPresses = secondPresses.filter { isConnected($0.key) }
        for (peripheralID, workItem) in longPressWorkItems where !isConnected(peripheralID) {
            workItem.cancel()
            longPressWorkItems.removeValue(forKey: peripheralID)
        }
        longPressFired = longPressFired.filter(isConnected)
    }

    private func cancelLongPress(for peripheralID: UUID) {
        longPressWorkItems.removeValue(forKey: peripheralID)?.cancel()
    }
}
