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
        XCTAssertEqual(firstLabel.stringValue, "VS-AAAA · 100%")
        XCTAssertEqual(secondLabel.stringValue, "VS-BBBB")

        let content = try XCTUnwrap(firstWindow.contentView)
        content.layoutSubtreeIfNeeded()
        let labelBounds = firstLabel.alignmentRect(forFrame: firstLabel.frame)
        XCTAssertEqual(labelBounds.minX, 14, accuracy: 1)
        XCTAssertEqual(content.bounds.maxY - labelBounds.maxY, 8, accuracy: 1)
        XCTAssertGreaterThanOrEqual(labelBounds.width, firstLabel.intrinsicContentSize.width)
        let modeLabel = try XCTUnwrap(visibleLabels(in: firstWindow).first { $0.stringValue == "→ Chinese (Traditional)" })
        let modeBounds = modeLabel.alignmentRect(forFrame: modeLabel.frame)
        XCTAssertEqual(content.bounds.maxX - modeBounds.maxX, 14, accuracy: 1)
        XCTAssertEqual(modeBounds.maxY, labelBounds.maxY, accuracy: 1)
        XCTAssertGreaterThanOrEqual(modeBounds.minX - labelBounds.maxX, 8)
        XCTAssertGreaterThanOrEqual(modeBounds.width, modeLabel.intrinsicContentSize.width)

        controller.setBatteryStatus(
            DeviceBatteryStatus(percent: 60, charging: false, usbPowered: false), for: second.deviceID
        )
        XCTAssertEqual(firstLabel.stringValue, "VS-AAAA · 100%")
        XCTAssertEqual(secondLabel.stringValue, "VS-BBBB · 60%")

        controller.setConnectedDevices([second])
        XCTAssertEqual(firstLabel.stringValue, "VS-AAAA")
        XCTAssertEqual(secondLabel.stringValue, "VS-BBBB · 60%")
    }

    private func showOverlay(using controller: StatusController, for deviceID: String) throws -> NSWindow {
        let existingWindows = Set(NSApp.windows)
        controller.showListening(deviceID: deviceID)
        return try XCTUnwrap(NSApp.windows.first { !existingWindows.contains($0) && $0.isVisible })
    }

    private func deviceLabel(in window: NSWindow) throws -> NSTextField {
        try XCTUnwrap(visibleLabels(in: window).first { $0.stringValue.hasPrefix("VS-") })
    }

    private func visibleLabels(in window: NSWindow) -> [NSTextField] {
        window.contentView?.subviews.compactMap { $0 as? NSTextField }.filter { !$0.isHidden } ?? []
    }
}
