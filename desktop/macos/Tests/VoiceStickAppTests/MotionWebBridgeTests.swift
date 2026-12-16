import Foundation
import Network
import XCTest
@testable import VoiceStickApp

final class MotionWebBridgeTests: XCTestCase {
    func testLoopbackOriginHandshakesWithoutPrompting() throws {
        let httpPort = UInt16.random(in: 50000...59999)
        let wsPort = httpPort + 1
        let ble = BleCentral(pairedDeviceIDs: [])
        let bridge = MotionWebBridge(ble: ble, httpPort: httpPort, wsPort: wsPort)
        try bridge.start { false }
        defer { bridge.stop() }
        Thread.sleep(forTimeInterval: 0.15)

        let wsOptions = NWProtocolWebSocket.Options()
        wsOptions.setAdditionalHeaders([
            (name: "Origin", value: "http://127.0.0.1:\(httpPort)")
        ])
        let params = NWParameters.tcp
        params.defaultProtocolStack.applicationProtocols.insert(wsOptions, at: 0)
        let client = NWConnection(
            to: .url(URL(string: "ws://127.0.0.1:\(wsPort)/")!),
            using: params
        )
        defer { client.cancel() }

        let welcomed = expectation(description: "received welcome with loopback origin")
        var receivedOrigin: String?
        var receivedCoordinateFrame: String?
        client.stateUpdateHandler = { state in
            if case .ready = state {
                client.receiveMessage { data, _, _, error in
                    XCTAssertNil(error)
                    if let data,
                       let obj = try? JSONSerialization.jsonObject(with: data) as? [String: Any],
                       obj["type"] as? String == "welcome" {
                        receivedOrigin = obj["origin"] as? String
                        receivedCoordinateFrame = obj["imuCoordinateFrame"] as? String
                        welcomed.fulfill()
                    }
                }
            }
        }
        client.start(queue: .global())

        wait(for: [welcomed], timeout: 5.0)
        XCTAssertEqual(receivedOrigin, "http://127.0.0.1:\(httpPort)")
        XCTAssertEqual(receivedCoordinateFrame, ImuCapabilities.standardCoordinateFrame)
    }

    func testImuCoordinateFrameNormalizationAndCapabilityParsing() throws {
        let standardJSON = """
        {"channels":["accel","gyro"],"coordinate_frame":"right_up_front","rates_hz":[50,100],"accel_lsb_per_g":8192,"gyro_lsb_per_dps":16.384,"max_lease_ms":5000,"triggers":["immediate","button_hold"]}
        """.data(using: .utf8)!
        let standardCaps = try JSONDecoder().decode(ImuCapabilities.self, from: standardJSON)
        XCTAssertTrue(standardCaps.usesStandardCoordinateFrame)
        XCTAssertTrue(standardCaps.supportsButtonHold)

        let legacyJSON = """
        {"channels":["accel","gyro"],"rates_hz":[50,100],"accel_lsb_per_g":8192,"gyro_lsb_per_dps":16.384,"max_lease_ms":5000}
        """.data(using: .utf8)!
        let legacyCaps = try JSONDecoder().decode(ImuCapabilities.self, from: legacyJSON)
        XCTAssertFalse(legacyCaps.usesStandardCoordinateFrame)
        XCTAssertFalse(legacyCaps.supportsButtonHold)

        let raw = ImuStreamFrame(
            streamID: 7,
            seq: 1,
            timestampMs: 100,
            samples: [-8192, 1200, 300, Int16.min, 500, -40]
        )
        let remapped = raw.normalizedToHandheld(fromLegacyStickS3: true)
        XCTAssertEqual(remapped.samples, [1200, 8192, 300, 500, Int16.max, -40])

        let passthrough = raw.normalizedToHandheld(fromLegacyStickS3: false)
        XCTAssertEqual(passthrough.samples, raw.samples)
    }
}
