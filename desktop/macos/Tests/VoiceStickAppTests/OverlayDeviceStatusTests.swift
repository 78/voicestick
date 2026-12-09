import AppKit
import XCTest
@testable import VoiceStickApp

final class OverlayDeviceStatusTests: XCTestCase {
    func testEachOverlayShowsItsOwnDeviceAndRefreshesItsBatteryReading() throws {
        _ = NSApplication.shared
        let first = ConnectedVoiceStickDevice(name: "VS-AAAA", deviceID: "AAAA")
        let second = ConnectedVoiceStickDevice(name: "VS-BBBB", deviceID: "BBBB")
        let controller = StatusController(
            pairedDeviceIDs: [first.deviceID, second.deviceID],
            defaultOutputProfile: OutputProfile(target: .focusedApp, transform: .translate, translationTarget: "zh-Hant")
        )
        controller.setConnectedDevices([first, second])
        controller.setBatteryStatus(
            DeviceBatteryStatus(percent: 100, charging: false, usbPowered: false), for: first.deviceID
        )

        let firstWindow = try showOverlay(using: controller, for: first.deviceID)
        defer { firstWindow.orderOut(nil) }
        let secondWindow = try showOverlay(using: controller, for: second.deviceID)
        defer { secondWindow.orderOut(nil) }
        let firstLabel = try deviceLabel(in: firstWindow)
        let secondLabel = try deviceLabel(in: secondWindow)
        let firstBattery = try batteryView(in: firstWindow)
        let secondBattery = try batteryView(in: secondWindow)
        XCTAssertEqual(firstLabel.stringValue, "VS-AAAA")
        XCTAssertEqual(secondLabel.stringValue, "VS-BBBB")
        XCTAssertFalse(firstBattery.isHidden)
        XCTAssertEqual(firstBattery.status, DeviceBatteryStatus(percent: 100, charging: false, usbPowered: false))
        XCTAssertEqual(firstBattery.fillRatio, 1.0, accuracy: 0.001)
        XCTAssertFalse(firstBattery.isLowBattery)
        XCTAssertFalse(firstBattery.isCharging)
        XCTAssertEqual(firstBattery.tintColor, BatteryIndicatorView.normalColor)
        XCTAssertTrue(secondBattery.isHidden)
        XCTAssertNil(secondBattery.status)

        let content = try XCTUnwrap(firstWindow.contentView)
        content.layoutSubtreeIfNeeded()
        let labelBounds = firstLabel.alignmentRect(forFrame: firstLabel.frame)
        let batteryBounds = firstBattery.alignmentRect(forFrame: firstBattery.frame)
        XCTAssertEqual(labelBounds.minX, 14, accuracy: 1)
        XCTAssertEqual(content.bounds.maxY - labelBounds.maxY, 8, accuracy: 1)
        XCTAssertGreaterThanOrEqual(labelBounds.width, firstLabel.intrinsicContentSize.width)
        XCTAssertEqual(batteryBounds.minX - labelBounds.maxX, 5, accuracy: 1)
        let capCenterY = labelBounds.minY + firstLabel.baselineOffsetFromBottom + (firstLabel.font?.capHeight ?? 7.0) / 2.0
        XCTAssertEqual(batteryBounds.midY, capCenterY, accuracy: 1)
        XCTAssertEqual(batteryBounds.size.width, BatteryIndicatorView.iconSize.width, accuracy: 0.5)
        XCTAssertEqual(batteryBounds.size.height, BatteryIndicatorView.iconSize.height, accuracy: 0.5)
        let modeLabel = try XCTUnwrap(visibleLabels(in: firstWindow).first { $0.stringValue == "→ Chinese (Traditional)" })
        let modeBounds = modeLabel.alignmentRect(forFrame: modeLabel.frame)
        XCTAssertEqual(content.bounds.maxX - modeBounds.maxX, 14, accuracy: 1)
        XCTAssertEqual(modeBounds.maxY, labelBounds.maxY, accuracy: 1)
        XCTAssertGreaterThanOrEqual(modeBounds.minX - batteryBounds.maxX, 8)
        XCTAssertGreaterThanOrEqual(modeBounds.width, modeLabel.intrinsicContentSize.width)

        controller.setBatteryStatus(
            DeviceBatteryStatus(percent: 60, charging: false, usbPowered: false), for: second.deviceID
        )
        XCTAssertEqual(firstBattery.status?.percent, 100)
        XCTAssertFalse(secondBattery.isHidden)
        XCTAssertEqual(secondBattery.status?.percent, 60)
        XCTAssertEqual(secondBattery.fillRatio, 0.6, accuracy: 0.001)
        XCTAssertFalse(secondBattery.isLowBattery)
        XCTAssertEqual(secondBattery.tintColor, BatteryIndicatorView.normalColor)

        // Low battery (< 20%) turns red when not charging
        controller.setBatteryStatus(
            DeviceBatteryStatus(percent: 19, charging: false, usbPowered: false), for: second.deviceID
        )
        XCTAssertTrue(secondBattery.isLowBattery)
        XCTAssertFalse(secondBattery.isCharging)
        XCTAssertEqual(secondBattery.tintColor, BatteryIndicatorView.lowBatteryColor)

        // Charging uses normal color with lightning bolt even below 20%
        controller.setBatteryStatus(
            DeviceBatteryStatus(percent: 15, charging: true, usbPowered: true), for: second.deviceID
        )
        XCTAssertFalse(secondBattery.isLowBattery)
        XCTAssertTrue(secondBattery.isCharging)
        XCTAssertEqual(secondBattery.tintColor, BatteryIndicatorView.normalColor)

        controller.setConnectedDevices([second])
        XCTAssertTrue(firstBattery.isHidden)
        XCTAssertNil(firstBattery.status)
        XCTAssertFalse(secondBattery.isHidden)
        XCTAssertEqual(secondBattery.status?.percent, 15)
    }

    func testBatteryIndicatorDrawsRedOnlyWhenLowAndNotCharging() throws {
        _ = NSApplication.shared

        func maxRedMinusGreen(for status: DeviceBatteryStatus) throws -> CGFloat {
            let view = BatteryIndicatorView(frame: NSRect(origin: .zero, size: BatteryIndicatorView.iconSize))
            view.status = status
            let rep = try XCTUnwrap(view.bitmapImageRepForCachingDisplay(in: view.bounds))
            view.cacheDisplay(in: view.bounds, to: rep)
            var peak: CGFloat = 0
            for y in 0..<rep.pixelsHigh {
                for x in 0..<rep.pixelsWide {
                    if let color = rep.colorAt(x: x, y: y)?.usingColorSpace(.sRGB), color.alphaComponent > 0.1 {
                        peak = max(peak, color.redComponent - color.greenComponent)
                    }
                }
            }
            return peak
        }

        let normalPeak = try maxRedMinusGreen(for: DeviceBatteryStatus(percent: 60, charging: false, usbPowered: false))
        let boundaryPeak = try maxRedMinusGreen(for: DeviceBatteryStatus(percent: 20, charging: false, usbPowered: false))
        let lowPeak = try maxRedMinusGreen(for: DeviceBatteryStatus(percent: 19, charging: false, usbPowered: false))
        let chargingLowPeak = try maxRedMinusGreen(for: DeviceBatteryStatus(percent: 15, charging: true, usbPowered: true))

        XCTAssertLessThan(normalPeak, 0.05)
        XCTAssertLessThan(boundaryPeak, 0.05)
        XCTAssertGreaterThan(lowPeak, 0.4)
        XCTAssertLessThan(chargingLowPeak, 0.05)
    }

    private func showOverlay(using controller: StatusController, for deviceID: String) throws -> NSWindow {
        let existingWindows = Set(NSApp.windows)
        controller.showListening(deviceID: deviceID)
        return try XCTUnwrap(NSApp.windows.first { !existingWindows.contains($0) && $0.isVisible })
    }

    private func deviceLabel(in window: NSWindow) throws -> NSTextField {
        try XCTUnwrap(visibleLabels(in: window).first { $0.stringValue.hasPrefix("VS-") })
    }

    private func batteryView(in window: NSWindow) throws -> BatteryIndicatorView {
        try XCTUnwrap(window.contentView?.subviews.compactMap { $0 as? BatteryIndicatorView }.first)
    }

    private func visibleLabels(in window: NSWindow) -> [NSTextField] {
        window.contentView?.subviews.compactMap { $0 as? NSTextField }.filter { !$0.isHidden } ?? []
    }
}
