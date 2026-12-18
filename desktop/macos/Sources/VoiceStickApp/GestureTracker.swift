import CoreGraphics
import Foundation

enum RadialGestureAction: String, CaseIterable, Equatable {
    case openGames
    case openChrome
    case restoreLastInput
    case switchApp
    case toggleRememberApp
    case toggleTranslate

    var title: String {
        switch self {
        case .openGames: return "Games"
        case .toggleRememberApp: return "Pin App"
        case .restoreLastInput: return "Restore Last"
        case .switchApp: return "Switch App"
        case .toggleTranslate: return "Translate"
        case .openChrome: return "Chrome"
        }
    }

    var subtitle: String {
        switch self {
        case .openGames: return "VoiceStick Games"
        case .toggleRememberApp: return "Save / Remove"
        case .restoreLastInput: return "Previous Draft"
        case .switchApp: return "Next Saved App"
        case .toggleTranslate: return "Toggle Translate"
        case .openChrome: return "Google Chrome"
        }
    }

    var symbolName: String {
        switch self {
        case .openGames: return "gamecontroller.fill"
        case .toggleRememberApp: return "pin.circle"
        case .restoreLastInput: return "arrow.uturn.backward.circle"
        case .switchApp: return "rectangle.2.swap"
        case .toggleTranslate: return "character.book.closed"
        case .openChrome: return "globe"
        }
    }
}

/// Classic 1-Euro adaptive low-pass filter (Casiez et al., CHI 2012).
struct OneEuroFilter {
    private let minCutoff: Double
    private let beta: Double
    private let dCutoff: Double
    private var xPrev: Double?
    private var dxPrev: Double = 0

    init(minCutoff: Double = 2.2, beta: Double = 0.05, dCutoff: Double = 1.0) {
        self.minCutoff = minCutoff
        self.beta = beta
        self.dCutoff = dCutoff
    }

    mutating func reset() {
        xPrev = nil
        dxPrev = 0
    }

    private func alpha(cutoff: Double, dt: Double) -> Double {
        let tau = 1.0 / (2.0 * .pi * cutoff)
        return 1.0 / (1.0 + tau / max(0.001, dt))
    }

    mutating func filter(_ x: Double, dt: Double) -> Double {
        guard let prev = xPrev else {
            xPrev = x
            dxPrev = 0
            return x
        }
        let dx = (x - prev) / max(0.002, dt)
        let ad = alpha(cutoff: dCutoff, dt: dt)
        let edx = dxPrev + ad * (dx - dxPrev)
        let cutoff = minCutoff + beta * abs(edx)
        let a = alpha(cutoff: cutoff, dt: dt)
        let out = prev + a * (x - prev)
        xPrev = out
        dxPrev = edx
        return out
    }
}

/// Pure horizontal left-right shake detector aligned to world gravity (like WeChat Shake):
/// ignores vertical up/down lifts & nods while catching left-right shakes across any grip angle
/// via horizontal-plane acceleration reversal and world-horizontal angular velocity reversal.
struct HorizontalShakeDetector {
    private struct AccelPeak {
        let deviceMs: UInt32
        let ax: Double
        let az: Double
        let mag: Double
    }

    let minSideAccelG: Double
    let minSwingAccelG: Double
    let gyroPeakDps: Double
    let gyroReverseDps: Double
    let minAccelTurnMs: UInt32
    let minGyroTurnMs: UInt32
    let accelWindowMs: UInt32
    let gyroWindowMs: UInt32

    private var recentAccelPeaks: [AccelPeak] = []
    private var gyroPosMs: UInt32?
    private var gyroNegMs: UInt32?

    init(
        minSideAccelG: Double = 0.90,
        minSwingAccelG: Double = 2.05,
        gyroPeakDps: Double = 275.0,
        gyroReverseDps: Double = 190.0,
        minAccelTurnMs: UInt32 = 45,
        minGyroTurnMs: UInt32 = 55,
        accelWindowMs: UInt32 = 420,
        gyroWindowMs: UInt32 = 380
    ) {
        self.minSideAccelG = minSideAccelG
        self.minSwingAccelG = minSwingAccelG
        self.gyroPeakDps = gyroPeakDps
        self.gyroReverseDps = gyroReverseDps
        self.minAccelTurnMs = minAccelTurnMs
        self.minGyroTurnMs = minGyroTurnMs
        self.accelWindowMs = accelWindowMs
        self.gyroWindowMs = gyroWindowMs
    }

    mutating func reset() {
        recentAccelPeaks.removeAll(keepingCapacity: true)
        gyroPosMs = nil
        gyroNegMs = nil
    }

    var isHalfwayArmed: Bool {
        !recentAccelPeaks.isEmpty || gyroPosMs != nil || gyroNegMs != nil
    }

    /// Feeds world-horizontal linear acceleration `(awX, awZ)` (in g) and clean world-horizontal
    /// angular rate `horizDps` (in deg/s). Returns `"horiz_accel"` or `"horiz_gyro"` on a deliberate shake.
    mutating func push(
        awX: Double, awZ: Double,
        horizDps: Double,
        deviceMs: UInt32
    ) -> String? {
        recentAccelPeaks.removeAll { (deviceMs &- $0.deviceMs) > accelWindowMs }
        let mag = hypot(awX, awZ)
        if mag >= minSideAccelG {
            for prior in recentAccelPeaks {
                let dt = deviceMs &- prior.deviceMs
                if dt >= minAccelTurnMs {
                    let cosAngle = (awX * prior.ax + awZ * prior.az) / max(1e-6, mag * prior.mag)
                    if cosAngle <= -0.35 && hypot(awX - prior.ax, awZ - prior.az) >= minSwingAccelG {
                        reset()
                        return "horiz_accel"
                    }
                }
            }
            recentAccelPeaks.append(AccelPeak(deviceMs: deviceMs, ax: awX, az: awZ, mag: mag))
            if recentAccelPeaks.count > 24 {
                recentAccelPeaks.removeFirst(recentAccelPeaks.count - 24)
            }
        }

        if let p = gyroPosMs, (deviceMs &- p) > gyroWindowMs { gyroPosMs = nil }
        if let n = gyroNegMs, (deviceMs &- n) > gyroWindowMs { gyroNegMs = nil }

        if horizDps >= gyroPeakDps {
            if withinGyroWindow(deviceMs, since: gyroNegMs) {
                reset()
                return "horiz_gyro"
            }
            if gyroPosMs == nil || (deviceMs &- gyroPosMs!) > 140 { gyroPosMs = deviceMs }
        } else if horizDps <= -gyroPeakDps {
            if withinGyroWindow(deviceMs, since: gyroPosMs) {
                reset()
                return "horiz_gyro"
            }
            if gyroNegMs == nil || (deviceMs &- gyroNegMs!) > 140 { gyroNegMs = deviceMs }
        } else if horizDps >= gyroReverseDps {
            if withinGyroWindow(deviceMs, since: gyroNegMs) {
                reset()
                return "horiz_gyro"
            }
        } else if horizDps <= -gyroReverseDps {
            if withinGyroWindow(deviceMs, since: gyroPosMs) {
                reset()
                return "horiz_gyro"
            }
        }
        return nil
    }

    private func withinGyroWindow(_ now: UInt32, since prior: UInt32?) -> Bool {
        guard let prior else { return false }
        let dt = now &- prior
        return dt >= minGyroTurnMs && dt <= gyroWindowMs
    }
}

/// Consumes standard `right_up_front` 6-axis IMU frames (+X right, +Y up, +Z front),
/// maintains a Mahony gravity reference, opens the 1D horizontal menu on a crisp left-right shake,
/// and tracks 1:1 horizontal left-right selection with center Cancel and notch hysteresis.
final class GestureTracker {
    enum Phase: Equatable {
        case idle
        case armed
        case radial
    }

    struct Update {
        let phase: Phase
        let enteredRadial: Bool
        let triggerReason: String?
        let selectionChanged: Bool
        let selectedIndex: Int?
        let selectedAction: RadialGestureAction?
        /// Subtle armed feedback (0.55 when first half of a horizontal shake is detected).
        let pullProgress: Double
        /// Normalized horizontal pointer position (-1...1, 0 = center Cancel).
        let pointerNormalized: CGPoint
        /// Current gyro magnitude in deg/s and integrated horizontal degrees (for debug logging).
        let gyroMagDps: Double
        let vecDegX: Double
    }

    /// Default left-to-right action layout around center Cancel:
    /// [-3 Games] [-2 Chrome] [-1 Restore Last] (0 Cancel) [+1 Switch App] [+2 Pin App] [+3 Translate]
    static let defaultActions: [RadialGestureAction] = RadialGestureAction.allCases

    let actions: [RadialGestureAction]
    let centerHalfDegrees: Double
    let stepDegrees: Double
    let hysteresisDegrees: Double
    let recoilIgnoreMs: Double
    let sensitivity: Double
    let clickImpulseIgnoreMs: Double

    var selectedAction: RadialGestureAction? {
        guard let idx = selectedIndex, actions.indices.contains(idx) else { return nil }
        return actions[idx]
    }

    private(set) var phase: Phase = .idle
    private(set) var speechLocked = false
    private(set) var selectedIndex: Int?

    // Mahony AHRS state (in standard right_up_front frame)
    private var qw = 1.0, qx = 0.0, qy = 0.0, qz = 0.0
    private var gxBias = 0.0, gyBias = 0.0, gzBias = 0.0
    private var errIntX = 0.0, errIntY = 0.0, errIntZ = 0.0
    private var hasInitializedQuat = false
    private var lastDeviceMs: UInt32?
    private var filterX = OneEuroFilter(minCutoff: 2.0, beta: 0.04, dCutoff: 1.0)
    private var shakeDetector = HorizontalShakeDetector()

    // 1D horizontal pointing state (+X right)
    private var vecDegX = 0.0
    private var armStartUptime: TimeInterval = 0
    private var menuEnteredUptime: TimeInterval = 0

    init(
        actions: [RadialGestureAction] = GestureTracker.defaultActions,
        centerHalfDegrees: Double = 11.0,
        stepDegrees: Double = 15.5,
        hysteresisDegrees: Double = 3.2,
        recoilIgnoreMs: Double = 280.0,
        sensitivity: Double = 1.0,
        clickImpulseIgnoreMs: Double = 40.0
    ) {
        self.actions = actions
        self.centerHalfDegrees = centerHalfDegrees
        self.stepDegrees = stepDegrees
        self.hysteresisDegrees = max(0.0, hysteresisDegrees)
        self.recoilIgnoreMs = recoilIgnoreMs
        self.sensitivity = sensitivity
        self.clickImpulseIgnoreMs = clickImpulseIgnoreMs
    }

    func arm(now: TimeInterval = ProcessInfo.processInfo.systemUptime) {
        phase = .armed
        speechLocked = false
        selectedIndex = nil
        vecDegX = 0
        armStartUptime = now
        menuEnteredUptime = 0
        hasInitializedQuat = false
        lastDeviceMs = nil
        errIntX = 0
        errIntY = 0
        errIntZ = 0
        filterX.reset()
        shakeDetector.reset()
    }

    func lockSpeech() {
        guard phase == .armed else { return }
        speechLocked = true
    }

    func reset() {
        phase = .idle
        speechLocked = false
        selectedIndex = nil
        vecDegX = 0
        hasInitializedQuat = false
        lastDeviceMs = nil
        filterX.reset()
        shakeDetector.reset()
    }

    /// Feeds one 6-axis `right_up_front` sample (in g and deg/s).
    func pushSample(
        ax: Double, ay: Double, az: Double,
        gx rawGx: Double, gy rawGy: Double, gz rawGz: Double,
        deviceMs: UInt32,
        now: TimeInterval = ProcessInfo.processInfo.systemUptime
    ) -> Update? {
        guard phase != .idle else { return nil }

        var dt = 0.02
        if let prev = lastDeviceMs {
            let deltaMs = deviceMs &- prev
            if deltaMs > 0 && deltaMs < 120 {
                dt = Double(deltaMs) / 1000.0
            }
        }
        lastDeviceMs = deviceMs

        let aMag = max(1e-6, hypot(ax, hypot(ay, az)))
        let anx = ax / aMag, any = ay / aMag, anz = az / aMag

        // Online gyro bias adaptation when held nearly still
        let rawGMag = hypot(rawGx, hypot(rawGy, rawGz))
        if rawGMag < 4.5 && abs(aMag - 1.0) < 0.07 {
            let alpha = 0.02
            gxBias += (rawGx - gxBias) * alpha
            gyBias += (rawGy - gyBias) * alpha
            gzBias += (rawGz - gzBias) * alpha
        }

        let gx = rawGx - gxBias
        let gy = rawGy - gyBias
        let gz = rawGz - gzBias
        let gMag = hypot(gx, hypot(gy, gz))
        let deg2rad = Double.pi / 180.0

        if !hasInitializedQuat {
            initQuatFromUpAccel(ax: anx, ay: any, az: anz)
            hasInitializedQuat = true
            errIntX = 0
            errIntY = 0
            errIntZ = 0
        } else {
            let gvx = 2.0 * (qx * qy + qw * qz)
            let gvy = qw * qw - qx * qx + qy * qy - qz * qz
            let gvz = 2.0 * (qy * qz - qw * qx)

            var wx = gx * deg2rad
            var wy = gy * deg2rad
            var wz = gz * deg2rad

            let aErr = abs(aMag - 1.0)
            if aErr < 0.20 && gMag < 140.0 {
                let kp = (aErr < 0.06 && gMag < 32.0) ? 2.6 : 0.75
                let ki = (aErr < 0.06 && gMag < 32.0) ? 0.08 : 0.012
                let ex = any * gvz - anz * gvy
                let ey = anz * gvx - anx * gvz
                let ez = anx * gvy - any * gvx
                errIntX = max(-0.25, min(0.25, errIntX + ex * ki * dt))
                errIntY = max(-0.25, min(0.25, errIntY + ey * ki * dt))
                errIntZ = max(-0.25, min(0.25, errIntZ + ez * ki * dt))
                wx += kp * ex + errIntX
                wy += kp * ey + errIntY
                wz += kp * ez + errIntZ
            }

            let hdt = 0.5 * dt
            let dw = (-qx * wx - qy * wy - qz * wz) * hdt
            let dx = (qw * wx + qy * wz - qz * wy) * hdt
            let dy = (qw * wy - qx * wz + qz * wx) * hdt
            let dz = (qw * wz + qx * wy - qy * wx) * hdt
            qw += dw; qx += dx; qy += dy; qz += dz
            let inv = 1.0 / max(1e-6, sqrt(qw * qw + qx * qx + qy * qy + qz * qz))
            qw *= inv; qx *= inv; qy *= inv; qz *= inv
        }

        // World-up gravity estimate in handheld frame
        let gex = 2.0 * (qx * qy + qw * qz)
        let gey = qw * qw - qx * qx + qy * qy - qz * qz
        let gez = 2.0 * (qy * qz - qw * qx)

        // World-horizontal angular velocity without double-counting gz when held tilted (~45°)
        let yawWorld = gx * gex + gy * gey + gz * gez
        let uprightFactor = max(0.0, min(1.0, gey))
        let horizDps = yawWorld + max(0.0, 0.35 - abs(gez)) * uprightFactor * gz

        let fHoriz = filterX.filter(horizDps, dt: dt)
        let deadzone = 1.2
        let wx = abs(fHoriz) < deadzone ? 0.0 : (abs(fHoriz) - deadzone) * (fHoriz >= 0 ? 1.0 : -1.0)
        let rateX = -wx

        // World-horizontal linear acceleration (rotate body accel by q; gravity lies purely on world +Y)
        let tx = 2.0 * (qy * az - qz * ay)
        let ty = 2.0 * (qz * ax - qx * az)
        let tz = 2.0 * (qx * ay - qy * ax)
        let awX = ax + qw * tx + (qy * tz - qz * ty)
        let awZ = az + qw * tz + (qx * ty - qy * tx)

        let elapsedMs = (now - armStartUptime) * 1000.0
        var enteredRadial = false
        var triggerReason: String?

        if phase == .armed {
            if elapsedMs >= clickImpulseIgnoreMs, !speechLocked {
                if let reason = shakeDetector.push(
                    awX: awX, awZ: awZ,
                    horizDps: horizDps,
                    deviceMs: deviceMs
                ) {
                    phase = .radial
                    enteredRadial = true
                    triggerReason = reason
                    menuEnteredUptime = now
                    // Always open centered cleanly on Cancel so accidental opens cancel safely
                    vecDegX = 0
                    selectedIndex = nil
                    filterX.reset()
                }
            }
        } else if phase == .radial {
            // Absorb trailing shake recoil before enabling 1:1 horizontal selection
            let menuElapsedMs = (now - menuEnteredUptime) * 1000.0
            if menuElapsedMs >= recoilIgnoreMs {
                vecDegX += (rateX * dt) * sensitivity
                let halfSlots = max(1, actions.count / 2)
                let maxSpan = centerHalfDegrees + Double(halfSlots) * stepDegrees - stepDegrees * 0.20
                vecDegX = max(-maxSpan, min(maxSpan, vecDegX))
            }
        }

        let halfSlots = max(1, actions.count / 2)
        let normX = Self.normalized1DPosition(
            degrees: vecDegX,
            centerHalfDeg: centerHalfDegrees,
            stepDeg: stepDegrees,
            halfSlots: halfSlots
        )

        var selectionChanged = false
        if phase == .radial {
            let nextIndex = Self.linearSlotIndex(
                degrees: vecDegX,
                centerHalfDeg: centerHalfDegrees,
                stepDeg: stepDegrees,
                hysteresisDeg: hysteresisDegrees,
                currentIndex: selectedIndex,
                count: actions.count
            )
            if nextIndex != selectedIndex {
                selectedIndex = nextIndex
                selectionChanged = true
            }
        }

        let pullProgress = (!speechLocked && phase == .armed && shakeDetector.isHalfwayArmed) ? 0.55 : 0.0
        return Update(
            phase: phase,
            enteredRadial: enteredRadial,
            triggerReason: triggerReason,
            selectionChanged: selectionChanged,
            selectedIndex: selectedIndex,
            selectedAction: selectedAction,
            pullProgress: pullProgress,
            pointerNormalized: CGPoint(x: normX, y: 0),
            gyroMagDps: gMag,
            vecDegX: vecDegX
        )
    }

    /// Maps signed 1D degrees into visual normalized range [-1, 1] where center Cancel sits at 0
    /// (borders at ±1/(2*halfSlots)) and outer slot centers align evenly at ±k/halfSlots.
    static func normalized1DPosition(
        degrees: Double,
        centerHalfDeg: Double,
        stepDeg: Double,
        halfSlots: Int
    ) -> Double {
        guard halfSlots > 0, centerHalfDeg > 0, stepDeg > 0 else { return 0 }
        let mag = abs(degrees)
        let sign = degrees >= 0 ? 1.0 : -1.0
        let slotSpacing = 1.0 / Double(halfSlots)
        let centerNorm = slotSpacing * 0.5
        let norm: Double
        if mag <= centerHalfDeg {
            norm = (mag / centerHalfDeg) * centerNorm
        } else {
            norm = min(1.0, centerNorm + ((mag - centerHalfDeg) / stepDeg) * slotSpacing)
        }
        return sign * norm
    }

    /// Symmetric 1D slot selector with Cancel at center (nil), `half` slots on left (`0..<half`)
    /// and `half` slots on right (`half..<count`), plus per-notch hysteresis.
    static func linearSlotIndex(
        degrees: Double,
        centerHalfDeg: Double,
        stepDeg: Double,
        hysteresisDeg: Double,
        currentIndex: Int?,
        count: Int
    ) -> Int? {
        let half = count / 2
        guard half > 0, count == half * 2 else { return nil }

        func signedSlot(for index: Int?) -> Int {
            guard let idx = index, idx >= 0, idx < count else { return 0 }
            return idx < half ? (idx - half) : (idx - half + 1)
        }

        func index(for signed: Int) -> Int? {
            guard signed != 0 else { return nil }
            let clamped = max(-half, min(half, signed))
            return clamped < 0 ? (half + clamped) : (half + clamped - 1)
        }

        func bounds(for signed: Int) -> (Double, Double) {
            if signed == 0 {
                return (-centerHalfDeg, centerHalfDeg)
            } else if signed > 0 {
                let lo = centerHalfDeg + Double(signed - 1) * stepDeg
                let hi = (signed == half) ? Double.infinity : (centerHalfDeg + Double(signed) * stepDeg)
                return (lo, hi)
            } else {
                let k = -signed
                let hi = -(centerHalfDeg + Double(k - 1) * stepDeg)
                let lo = (k == half) ? -Double.infinity : -(centerHalfDeg + Double(k) * stepDeg)
                return (lo, hi)
            }
        }

        let curSigned = signedSlot(for: currentIndex)
        if curSigned == 0 {
            if abs(degrees) < centerHalfDeg {
                return nil
            }
        } else {
            let (lo, hi) = bounds(for: curSigned)
            if degrees >= lo - hysteresisDeg && degrees <= hi + hysteresisDeg {
                return currentIndex
            }
        }

        if abs(degrees) < centerHalfDeg {
            return nil
        }
        let magBeyondCenter = abs(degrees) - centerHalfDeg
        let stepNum = min(half, Int(floor(magBeyondCenter / stepDeg)) + 1)
        let targetSigned = degrees >= 0 ? stepNum : -stepNum
        return index(for: targetSigned)
    }

    private func initQuatFromUpAccel(ax: Double, ay: Double, az: Double) {
        let dot = max(-1.0, min(1.0, ay))
        if dot > 0.99999 {
            qw = 1; qx = 0; qy = 0; qz = 0
            return
        }
        if dot < -0.99999 {
            qw = 0; qx = 1; qy = 0; qz = 0
            return
        }
        let w = 1.0 + dot
        let x = -az
        let y = 0.0
        let z = ax
        let inv = 1.0 / max(1e-6, sqrt(w * w + x * x + y * y + z * z))
        qw = w * inv; qx = x * inv; qy = y * inv; qz = z * inv
    }
}
