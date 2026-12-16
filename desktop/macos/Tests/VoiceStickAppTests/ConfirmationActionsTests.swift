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
}
