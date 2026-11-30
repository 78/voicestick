import XCTest
@testable import VoiceStickApp

final class OutputRequestQueueTests: XCTestCase {
    func testSevenShortTapsThenHoldWithSlowReplies() {
        var queue = OutputRequestQueue<String>()
        queue.enqueue("open", as: .windowStart)
        XCTAssertEqual(queue.takeNext(), "open")
        for _ in 0..<7 {
            queue.enqueue("red", as: .display)
            queue.enqueue("off", as: .display)
            queue.enqueue("stop", as: .windowStop)
            queue.enqueue("open", as: .windowStart)
        }
        queue.enqueue("held red", as: .display)
        queue.enqueue("renew", as: .windowStart)
        XCTAssertNil(queue.takeNext())
        queue.finish()
        XCTAssertEqual(queue.takeNext(), "renew")
        queue.finish()
        XCTAssertEqual(queue.takeNext(), "held red")
        queue.enqueue("off", as: .display)
        queue.enqueue("stop", as: .windowStop)
        XCTAssertNil(queue.takeNext())
        queue.finish()
        XCTAssertEqual(queue.takeNext(), "off")
        queue.finish()
        XCTAssertEqual(queue.takeNext(), "stop")
        queue.finish()
        XCTAssertNil(queue.takeNext())
    }
}
