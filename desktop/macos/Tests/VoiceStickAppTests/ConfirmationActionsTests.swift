import AppKit
import XCTest
@testable import VoiceStickApp

final class ConfirmationActionsTests: XCTestCase {
    @MainActor
    func testPasteHereSurvivesShortcutRefreshAndResetsForNewDraft() {
        let actions = ConfirmationActions(frame: .zero)
        var destinations: [Bool] = []
        actions.onSend = { destinations.append($0) }
        actions.reset(shortcuts: .none)
        actions.send()
        actions.showPasteHere()
        actions.updateShortcuts(ConfirmationShortcuts(buttons: ["primary", "secondary"]))
        actions.send()
        actions.send()
        actions.reset(shortcuts: .none)
        actions.send()
        XCTAssertEqual(destinations, [false, true, true, false])
    }

    func testConfirmationShortcutsDropShakeWhenEditingStarts() {
        let magiclick = ConfirmationShortcuts(hardware: "magiclick_2p5", buttons: ["primary"], allowShakeCancel: true)
        XCTAssertEqual(magiclick.cancel, "Shake")
        XCTAssertEqual(magiclick.send, "Main")

        let magiclickEditing = ConfirmationShortcuts(
            hardware: "magiclick_2p5", buttons: ["primary"], allowShakeCancel: false
        )
        XCTAssertNil(magiclickEditing.cancel)
        XCTAssertEqual(magiclickEditing.send, "Main")

        let stickS3 = ConfirmationShortcuts(
            hardware: "stick_s3", buttons: ["primary", "secondary"], allowShakeCancel: true
        )
        XCTAssertEqual(stickS3.cancel, "Shake")

        let stickS3Editing = ConfirmationShortcuts(
            hardware: "stick_s3", buttons: ["primary", "secondary"], allowShakeCancel: false
        )
        XCTAssertEqual(stickS3Editing.cancel, "Side")
        XCTAssertEqual(stickS3Editing.send, "Main")
    }

    @MainActor
    func testOverlayNotifiesBeginEditingOncePerConfirmationOnFocusOrEdit() throws {
        _ = NSApplication.shared
        let existingWindows = Set(NSApp.windows)
        let overlay = OverlayController(deviceID: "AAAA", batteryStatus: nil)
        defer { overlay.hide() }

        var editStartedCount = 0
        overlay.showConfirmation(
            text: "Original draft",
            shortcuts: ConfirmationShortcuts(hardware: "magiclick_2p5", buttons: ["primary"]),
            onSend: { _ in },
            onCancel: {},
            onBeginEditing: { editStartedCount += 1 }
        )

        XCTAssertEqual(editStartedCount, 0)

        let window = try XCTUnwrap(NSApp.windows.first { !existingWindows.contains($0) && $0.isVisible })
        defer { window.orderOut(nil) }
        func findTextView(in view: NSView) -> NSTextView? {
            if let tv = view as? NSTextView { return tv }
            for subview in view.subviews {
                if let found = findTextView(in: subview) { return found }
            }
            return nil
        }
        let editor = try XCTUnwrap(window.contentView.flatMap(findTextView))

        window.becomeKey()
        XCTAssertEqual(editStartedCount, 1)

        editor.string = "Edited draft"
        editor.didChangeText()
        XCTAssertEqual(editStartedCount, 1)

        // A subsequent confirmation resets editing notification state.
        overlay.showConfirmation(
            text: "Second draft",
            shortcuts: ConfirmationShortcuts(hardware: "magiclick_2p5", buttons: ["primary"]),
            onSend: { _ in },
            onCancel: {},
            onBeginEditing: { editStartedCount += 1 }
        )
        XCTAssertEqual(editStartedCount, 1)
        editor.string = "Second edited"
        editor.didChangeText()
        XCTAssertEqual(editStartedCount, 2)
    }
}
