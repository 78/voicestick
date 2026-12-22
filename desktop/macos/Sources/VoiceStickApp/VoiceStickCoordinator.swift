import AppKit
import Foundation
import OSLog

final class VoiceStickCoordinator {
    private enum PendingPasteState {
        case idle
        case waitingToPaste(id: UUID, text: String)
        case paused(id: UUID, target: InputInjector.PasteTarget?, overlay: OverlayController, deviceID: String?)

        var isIdle: Bool {
            if case .idle = self {
                return true
            }
            return false
        }
    }

    private enum MainInputState {
        case ready
        case recording(sessionID: UInt32, peripheralID: UUID)
        case finalizing(sessionID: UInt32, peripheralID: UUID)
        case pendingConfirmation(peripheralID: UUID)
        case pausedConfirmation(peripheralID: UUID?)
        case error(peripheralID: UUID?)

        var sessionID: UInt32? {
            switch self {
            case .recording(let sessionID, _), .finalizing(let sessionID, _):
                return sessionID
            case .ready, .pendingConfirmation, .pausedConfirmation, .error:
                return nil
            }
        }

        var peripheralID: UUID? {
            switch self {
            case .recording(_, let peripheralID),
                 .finalizing(_, let peripheralID),
                 .pendingConfirmation(let peripheralID):
                return peripheralID
            case .pausedConfirmation(let peripheralID), .error(let peripheralID):
                return peripheralID
            case .ready:
                return nil
            }
        }

        var isRecording: Bool {
            if case .recording = self {
                return true
            }
            return false
        }

        var isFinalizing: Bool {
            if case .finalizing = self {
                return true
            }
            return false
        }

        var isBusy: Bool {
            if case .ready = self {
                return false
            }
            return true
        }
    }

    private struct CaptureClock {
        let startTimestampMs: UInt32
        private let hostStart = ProcessInfo.processInfo.systemUptime
        private(set) var duration: TimeInterval = 0
        private var durationAtStop: TimeInterval?

        init(startTimestampMs: UInt32) {
            self.startTimestampMs = startTimestampMs
        }

        mutating func observe(_ timestampMs: UInt32) {
            duration = max(duration, elapsed(at: timestampMs))
        }

        mutating func stop(at timestampMs: UInt32?) {
            guard durationAtStop == nil else { return }
            durationAtStop = timestampMs.map { max(duration, elapsed(at: $0)) } ?? durationWithoutEnd
        }

        var durationWithoutEnd: TimeInterval {
            max(duration, durationAtStop ?? (ProcessInfo.processInfo.systemUptime - hostStart))
        }

        private func elapsed(at timestampMs: UInt32) -> TimeInterval {
            // The device clock wraps. An event stamped before START yields a negative interval.
            TimeInterval(Int32(bitPattern: timestampMs &- startTimestampMs)) / 1_000
        }
    }

    private final class SubtitleCycle {
        let peripheralID: UUID
        let deviceID: String?
        let sessionID: UInt32
        var captureClock: CaptureClock
        let oggMuxer = OggOpusMuxer(sampleRate: 16_000, channels: 1)
        let debugAudioRecorder: DebugAudioRecorder
        let asr: any ASRClient
        var receivedAudioFrames = 0
        var bufferedOggChunks: [Data] = []
        var asrStarted = false
        var sentFinalAudioChunk = false
        var finishedFinalText = false
        var waitingForAudioEnd = false
        var audioEndTimeoutTimer: Timer?

        init(
            peripheralID: UUID, deviceID: String?, sessionID: UInt32,
            startTimestampMs: UInt32, config: AppConfig, asr: any ASRClient
        ) {
            self.peripheralID = peripheralID
            self.deviceID = deviceID
            self.sessionID = sessionID
            self.captureClock = CaptureClock(startTimestampMs: startTimestampMs)
            self.asr = asr
            self.debugAudioRecorder = DebugAudioRecorder(
                enabled: config.debugAudioCache,
                directory: config.debugAudioDirectory
            )
        }

        deinit {
            audioEndTimeoutTimer?.invalidate()
        }
    }

    private struct SubtitleCycleKey: Hashable {
        let peripheralID: UUID
        let sessionID: UInt32
    }

    private var config: AppConfig
    private let statusController: StatusController
    private let ble: BleCentral
    private let asrFactory: (AppConfig) -> any ASRClient
    private var asr: any ASRClient
    private var textClient: LLMTextClient
    private let subtitleController = SubtitleController()
    private let oggMuxer = OggOpusMuxer(sampleRate: 16_000, channels: 1)
    private let inputInjector = InputInjector()
    let appSwitcher: AppSwitcher
    private let firmwareManifestClient = FirmwareManifestClient()
    private var debugAudioRecorder: DebugAudioRecorder
    private let minimumRecordingDuration: TimeInterval = 0.5
    private let audioEndTimeout: TimeInterval = 1.0
    private let firmwareManifestCacheDuration: TimeInterval = 24 * 60 * 60
    private let secondaryButtonClicks = SecondaryButtonClicks()
    private lazy var gameWindowController: GameWindowController = {
        let controller = GameWindowController()
        controller.onClose = { [weak self] in
            self?.secondaryButtonClicks.cancelAll()
            self?.motionWebBridge.releaseMotionClient()
        }
        controller.onBridgeOpen = { [weak self] id, origin, sendText, sendBinary, onClosed in
            self?.motionWebBridge.attachNativeClient(
                id: id,
                origin: origin,
                sendText: sendText,
                sendBinary: sendBinary,
                onClosed: onClosed
            )
        }
        controller.onBridgeSend = { [weak self] id, text in
            self?.motionWebBridge.receiveNativeClientText(text, id: id)
        }
        controller.onBridgeClose = { [weak self] id in
            self?.motionWebBridge.detachNativeClient(id: id, immediateRelease: false)
        }
        return controller
    }()
    private var buttonPresses: [UUID: [String: UInt64]] = [:]
    private var webOwnedButtonPresses: [UUID: Set<String>] = [:]
    private var pendingVoiceRestorePeripherals: Set<UUID> = []
    private var nextUtteranceID: UInt32 = 1
    private var activeCaptureUtterance: [UUID: UInt32] = [:]
    private var activeCaptureAudioStreamID: [UUID: UInt16] = [:]
    private var shakePeripheralID: UUID?
    private var shakeDetector = ShakeDetector()
    private var shakeReadyAt: TimeInterval = 0
    private var shakeRenewTimer: Timer?
    private var gesturePeripheralID: UUID?
    private var gestureImuActive = false
    private var gestureUsesHoldImu = false
    private let gestureTracker = GestureTracker()
    private let radialGestureMenu = RadialGestureMenuController()
    private let gestureDebugLogger: GestureDebugLogger
    private var gestureRenewTimer: Timer?
    private var listeningPCMDecoder: OpusPCMDecoder?
    private var gestureSpeechFrameCount = 0
    private var gesturePartialCharCount = 0
    private var lastGestureHapticUptime: TimeInterval = 0
    private var pendingSelectionHaptic: (peripheralID: UUID, isAction: Bool)?
    private var selectionHapticFlushScheduled = false

    private var mainInputState = MainInputState.ready {
        didSet {
            if mainInputState.isBusy {
                secondaryButtonClicks.cancelAll()
            } else {
                recordingDeviceID = nil
                scheduleFirmwareUpdatePrompt()
            }
        }
    }
    private var recordingDeviceID: String?
    private var captureClock: CaptureClock?
    private var requiresManualConfirmationAfterDisconnect = false
    private var receivedAudioFrames = 0
    private var bufferedOggChunks: [Data] = []
    private var asrStarted = false
    private var sentFinalAudioChunk = false
    private var pastedFinalText = false
    private var pendingTextTransformID: UUID?
    private var waitingForAudioEnd = false
    private var audioEndTimeoutTimer: Timer?
    private var pendingPasteState = PendingPasteState.idle {
        didSet {
            if case .paused(_, _, _, let deviceID) = oldValue {
                statusController.hideOverlay(deviceID: deviceID)
                isSendingConfirmation = false
                isConfirmationEditing = false
            }
        }
    }
    private var isSendingConfirmation = false
    private var isConfirmationEditing = false
    private var countdownPasteTarget: InputInjector.PasteTarget?
    private var lastRecoverableText: String?
    private var lastRecoverablePeripheralID: UUID?
    private var pairedDeviceIDs: [String]
    private var firmwareInfoByDeviceID: [String: DeviceFirmwareInfo] = [:]
    private var firmwareReportingPeripherals: [String: UUID] = [:]
    private typealias FirmwareFeedCompletion = (Result<FirmwareManifest, Error>) -> Void
    private struct FirmwareFeed {
        var manifest: FirmwareManifest?
        var lastChecked: Date?
        var isChecking = false
        var completions: [FirmwareFeedCompletion] = []
        var errorMessage: String?
    }
    private var firmwareFeeds: [String: FirmwareFeed] = [:]
    private var firmwareManifestRefreshTimer: Timer?
    private static let firmwareReminderHistoryKey = "firmwareUpdateReminderHistory"
    private var firmwareUpdatePromptScheduled = false
    private var isShowingFirmwareUpdatePrompt = false
    private var shownFirmwareRequirements: Set<UUID> = []
    private var errorRecoveryToken = 0
    private var isShowingASRError = false
    private var subtitleCycles: [SubtitleCycleKey: SubtitleCycle] = [:] {
        didSet {
            if subtitleCycles.isEmpty {
                scheduleFirmwareUpdatePrompt()
            } else {
                secondaryButtonClicks.cancelAll()
            }
        }
    }
    private var activeSubtitleSessions: [UUID: UInt32] = [:]
    enum FirmwareUpdateWindowState {
        case closed, updating, showingResult
    }

    var firmwareUpdateWindowState: FirmwareUpdateWindowState = .closed {
        didSet {
            if firmwareUpdateWindowState == .closed { scheduleFirmwareUpdatePrompt() }
        }
    }
    var isFirmwareRequirementWindowOpen = false {
        didSet {
            if !isFirmwareRequirementWindowOpen { scheduleFirmwareUpdatePrompt() }
        }
    }
    var onFirmwareUpdatePrompt: ((String, String, String) -> Void)?
    var onFirmwareRequirement: ((String) -> Void)?
    var onFirmwareAvailabilityChanged: (() -> Void)?
    var onToggleTranslationMode: ((String) -> Void)?

    init(
        config: AppConfig,
        statusController: StatusController,
        appSwitcher: AppSwitcher = AppSwitcher(),
        asrFactory: @escaping (AppConfig) -> any ASRClient = VoiceStickCoordinator.makeASRClient
    ) {
        self.config = config
        self.statusController = statusController
        self.appSwitcher = appSwitcher
        self.pairedDeviceIDs = config.pairedDeviceIDs
        self.ble = BleCentral(pairedDeviceIDs: config.pairedDeviceIDs)
        self.asrFactory = asrFactory
        self.asr = asrFactory(config)
        self.textClient = LLMTextClient(config: config)
        self.debugAudioRecorder = DebugAudioRecorder(
            enabled: config.debugAudioCache,
            directory: config.debugAudioDirectory
        )
        self.gestureDebugLogger = GestureDebugLogger(enabled: config.gestureDebugLog)
        self.appSwitcher.onTargetsChanged = { [weak statusController] targets in
            statusController?.setSavedAppTargets(targets)
        }
        statusController.setSavedAppTargets(appSwitcher.savedTargets)
        configureASRCallbacks()
    }

    private lazy var motionWebBridge = MotionWebBridge(ble: ble)

    func isVoiceBusy() -> Bool {
        mainInputState.isBusy ||
            !subtitleCycles.isEmpty ||
            firmwareUpdateWindowState == .updating ||
            gestureTracker.phase == .radial
    }

    func start() {
        motionWebBridge.onDeviceReleased = { [weak self] id in
            self?.restoreVoiceMode(for: id)
        }
        do {
            try motionWebBridge.start { [weak self] in
                self?.isVoiceBusy() ?? true
            }
        } catch {
            NSLog("Failed to start MotionWebBridge: %@", error.localizedDescription)
        }
        statusController.onOpenGames = { [weak self] in
            self?.openGames(peripheralID: nil)
        }
        ble.onImuFrame = { [weak self] id, frame in
            self?.handleImuFrame(frame, from: id)
        }
        ble.onConnectionChange = { [weak self] connectedDevices in
            self?.handleConnectionChange(connectedDevices)
        }

        ble.onDeviceInfo = { [weak self] peripheralID, info in
            guard let self else { return }
            Logger(subsystem: "app.voicestick.mac", category: "connection")
                .notice("Connected VoiceStick v2 hardware=\(info.hardware, privacy: .public) firmware=\(info.firmwareVersion, privacy: .public)")
            self.updateDeviceFirmwareInfo(
                hardware: info.hardware,
                firmwareVersion: info.firmwareVersion,
                buttons: info.buttons,
                supportsDisplayPowerControl: info.display?.supportsPowerControl == true,
                requiresUpgrade: !info.supportsProtocolV2,
                peripheralID: peripheralID
            )
            if self.activePeripheralID == peripheralID {
                self.refreshConfirmationShortcuts()
            }
        }

        ble.onLegacyDeviceInfo = { [weak self] peripheralID, legacy in
            guard let self else { return }
            NSLog("Connected legacy VoiceStick hardware=\(legacy.hardware ?? "unknown") firmware=\(legacy.firmwareVersion ?? "unknown")")
            self.updateDeviceFirmwareInfo(
                hardware: legacy.hardware,
                firmwareVersion: legacy.firmwareVersion,
                buttons: nil,
                supportsDisplayPowerControl: false,
                requiresUpgrade: true,
                peripheralID: peripheralID
            )
        }

        ble.onDeviceReady = { [weak self] peripheralID, _ in
            guard let self else { return }
            self.applyDisplayPower(for: peripheralID)
            if self.activePeripheralID == peripheralID, case .paused = self.pendingPasteState {
                self.sendDisplayState("pending_confirmation", to: peripheralID)
                self.startShakeConfirmation(for: peripheralID)
                return
            }
            self.restoreVoiceMode(for: peripheralID)
        }

        ble.onBatteryChanged = { [weak self] peripheralID, status in
            guard let self, self.ble.isConnected(peripheralID),
                  let deviceID = self.ble.deviceID(for: peripheralID) else { return }
            self.statusController.setBatteryStatus(status, for: deviceID)
        }

        ble.onButtonInput = { [weak self] peripheralID, button in
            self?.handleButton(button, peripheralID: peripheralID)
        }

        ble.onInputGap = { [weak self] peripheralID in
            self?.buttonPresses.removeValue(forKey: peripheralID)
            self?.webOwnedButtonPresses.removeValue(forKey: peripheralID)
            self?.pendingVoiceRestorePeripherals.remove(peripheralID)
            self?.secondaryButtonClicks.cancelAll()
        }

        ble.onAudioFrame = { [weak self] peripheralID, frame in
            self?.handleAudioFrame(frame, peripheralID: peripheralID)
        }

        ble.onStreamClosed = { [weak self] peripheralID, streamID, kind, reason in
            self?.handleStreamClosed(peripheralID: peripheralID, streamID: streamID, kind: kind, reason: reason)
        }

        ble.start()
        checkFirmwareUpdatesIfNeeded(force: false)
        startFirmwareManifestRefreshTimer()
    }

    func handleConnectionChange(_ connectedDevices: [ConnectedVoiceStickDevice]) {
        secondaryButtonClicks.removeDisconnected(isConnected: ble.isConnected)
        buttonPresses = buttonPresses.filter { ble.isConnected($0.key) }
        webOwnedButtonPresses = webOwnedButtonPresses.filter { ble.isConnected($0.key) }
        pendingVoiceRestorePeripherals = pendingVoiceRestorePeripherals.filter { ble.isConnected($0) }
        activeCaptureUtterance = activeCaptureUtterance.filter { ble.isConnected($0.key) }
        activeCaptureAudioStreamID = activeCaptureAudioStreamID.filter { ble.isConnected($0.key) }
        if let shakePeripheralID, !ble.isConnected(shakePeripheralID) {
            stopShakeConfirmation()
        }
        if let gesturePeripheralID, !ble.isConnected(gesturePeripheralID) {
            abortGestureMonitoring(outcome: "disconnected")
        }
        statusController.setConnectedDevices(connectedDevices)
        firmwareReportingPeripherals = firmwareReportingPeripherals.filter { ble.isConnected($0.value) }
        shownFirmwareRequirements = shownFirmwareRequirements.filter(ble.isConnected)
        handleDisconnectedCaptures()
        refreshFirmwareAvailability()
        refreshConfirmationShortcuts()
        if case .pausedConfirmation = mainInputState {
            statusController.setStatus("Awaiting confirmation")
        } else if !mainInputState.isBusy {
            statusController.setStatus(pairedDeviceIDs.isEmpty ? "Pair a VoiceStick" : "Ready")
        }
    }

    deinit {
        audioEndTimeoutTimer?.invalidate()
        firmwareManifestRefreshTimer?.invalidate()
        shakeRenewTimer?.invalidate()
        gestureRenewTimer?.invalidate()
    }

    func updateConfig(_ config: AppConfig) {
        let wasRecognizing = asrStarted || mainInputState.isBusy || isWaitingForFinalText || !subtitleCycles.isEmpty
        if wasRecognizing || gesturePeripheralID != nil {
            abortGestureMonitoring(outcome: "config_changed")
            stopShakeConfirmation()
            asr.onPartial = nil
            asr.onSegment = nil
            asr.onFinal = nil
            asr.onError = nil
            asr.onUpgradeURL = nil
            asr.cancel()
            for cycle in subtitleCycles.values {
                cycle.asr.cancel()
                cycle.debugAudioRecorder.discard()
            }
            subtitleCycles.removeAll()
            activeSubtitleSessions.removeAll()
            activeCaptureUtterance.removeAll()
            activeCaptureAudioStreamID.removeAll()
            mainInputState = .ready
            pendingPasteState = .idle
            debugAudioRecorder.discard()
            statusController.hideOverlay()
            subtitleController.hideAll()
            sendUIStateForActiveDevice("ready")
            finishRecognitionCycle()
        }

        let previousDeviceScreenOffIDs = self.config.deviceScreenOffIDs
        let interactionChanged = self.config.interactionMode != config.interactionMode
        let gestureHoldImuConfigChanged =
            self.config.voiceGestureMenu != config.voiceGestureMenu ||
            self.config.defaultOutputProfile.target != config.defaultOutputProfile.target
        gestureDebugLogger.isEnabled = config.gestureDebugLog
        let changedScreenOffIDs = previousDeviceScreenOffIDs.symmetricDifference(config.deviceScreenOffIDs)
        let turnedBackOnIDs = previousDeviceScreenOffIDs.subtracting(config.deviceScreenOffIDs)
        self.config = config
        if !changedScreenOffIDs.isEmpty {
            for id in ble.connectedReadyPeripheralIDs() {
                guard let deviceID = ble.deviceID(for: id) else { continue }
                let normalized = AppConfig.normalizedDeviceID(deviceID)
                guard changedScreenOffIDs.contains(normalized) else { continue }
                ble.setDisplayPower(enabled: !config.deviceScreenOffIDs.contains(normalized), to: id)
            }
        }
        if interactionChanged || gestureHoldImuConfigChanged || wasRecognizing {
            for id in ble.connectedReadyPeripheralIDs() {
                restoreVoiceMode(for: id)
            }
        }
        if !turnedBackOnIDs.isEmpty {
            for id in ble.connectedReadyPeripheralIDs() {
                guard let deviceID = ble.deviceID(for: id) else { continue }
                let normalized = AppConfig.normalizedDeviceID(deviceID)
                guard turnedBackOnIDs.contains(normalized) else { continue }
                restoreDisplayScene(for: id)
            }
        }
        debugAudioRecorder = DebugAudioRecorder(
            enabled: config.debugAudioCache,
            directory: config.debugAudioDirectory
        )
        asr = asrFactory(config)
        textClient = LLMTextClient(config: config)
        configureASRCallbacks()

        if pairedDeviceIDs != config.pairedDeviceIDs {
            updatePairedDeviceIDs(config.pairedDeviceIDs)
        } else if isShowingASRError {
            recoverFromASRError()
        } else if wasRecognizing {
            statusController.setStatus("Ready")
        }
    }

    static func makeASRClient(config: AppConfig) -> any ASRClient {
        switch config.asrProvider {
        case .voiceStickCloud:
            return ASRWebSocketClient(config: config)
        case .openAI:
            return OpenAIRealtimeASRClient(config: config)
        }
    }

    private func configureASRCallbacks() {
        asr.onPartial = { [weak self] text in
            guard let self, self.asrStarted, !self.pastedFinalText else { return }
            if !text.trimmingCharacters(in: .whitespacesAndNewlines).isEmpty {
                self.gesturePartialCharCount = text.count
                self.lockGestureForSpeech(reason: "asr_partial")
            }
            self.statusController.showPartial(text, deviceID: self.activeDeviceID)
            if self.shouldSendPartialToDevice() {
                self.sendUIStateForActiveDevice("thinking", text: text)
            }
        }

        asr.onSegment = { [weak self] segment in
            guard let self else { return }
            if !segment.text.trimmingCharacters(in: .whitespacesAndNewlines).isEmpty {
                self.lockGestureForSpeech(reason: "asr_segment")
            }
            self.handleDefiniteSegment(segment)
        }

        asr.onFinal = { [weak self] result in
            guard let self, self.asrStarted else { return }
            if !result.text.trimmingCharacters(in: .whitespacesAndNewlines).isEmpty {
                self.lockGestureForSpeech(reason: "asr_final")
            }
            self.finishWithFinalText(result)
        }

        asr.onError = { [weak self] message, partialText in
            guard let self, self.asrStarted, !self.pastedFinalText else { return }
            self.finishWithASRError(message, partialText: partialText)
        }

        asr.onUpgradeURL = { [weak self] url, message in
            guard let self, self.isShowingASRError else { return }
            self.presentASRUpgradeAlert(url: url, message: message)
        }
    }

    private func configureSubtitleASRCallbacks(for cycle: SubtitleCycle) {
        let peripheralID = cycle.peripheralID
        let sessionID = cycle.sessionID
        cycle.asr.onPartial = { [weak self] text in
            guard
                let self,
                let cycle = self.subtitleCycle(peripheralID: peripheralID, sessionID: sessionID),
                self.canUpdateOverlayForSubtitleCycle(peripheralID: peripheralID, sessionID: sessionID)
            else { return }
            self.statusController.showPartial(text, deviceID: cycle.deviceID)
            if self.shouldSendSubtitlePartialToDevice(cycle) {
                self.sendDisplayState("thinking", text: text, to: peripheralID)
            }
        }
        cycle.asr.onSegment = { [weak self] segment in
            guard self?.isActiveSubtitleCycle(peripheralID: peripheralID, sessionID: sessionID) == true else {
                return
            }
            self?.handleSubtitleDefiniteSegment(segment, peripheralID: peripheralID)
        }
        cycle.asr.onFinal = { [weak self] result in
            self?.finishSubtitleCycleWithFinalText(
                peripheralID: peripheralID,
                sessionID: sessionID,
                result: result
            )
        }
        cycle.asr.onError = { [weak self] message, _ in
            self?.finishSubtitleCycleWithError(
                peripheralID: peripheralID,
                sessionID: sessionID,
                message: message
            )
        }
        cycle.asr.onUpgradeURL = { url, _ in
            NSWorkspace.shared.open(url)
        }
    }

    func setDeviceScreenOffIDs(_ screenOffIDs: Set<String>) {
        config.deviceScreenOffIDs = screenOffIDs
    }

    func updatePairedDeviceIDs(_ deviceIDs: [String]) {
        let wasEmpty = pairedDeviceIDs.isEmpty
        pairedDeviceIDs = deviceIDs
        statusController.setPairedDeviceIDs(deviceIDs)
        if deviceIDs.isEmpty != wasEmpty {
            statusController.setStatus(deviceIDs.isEmpty ? "Pair a VoiceStick" : "Ready")
        }
        ble.updatePairedDeviceIDs(deviceIDs)
    }

    func updateFirmware(from url: URL, for deviceID: String,
                        progress: @escaping (FirmwareUpdateProgress) -> Void,
                        completion: @escaping (Result<Void, Error>) -> Void) {
        do {
            let image = try Data(contentsOf: url)
            ble.updateFirmware(image: image, for: deviceID, progress: progress) { result in
                DispatchQueue.main.async {
                    completion(result)
                }
            }
        } catch {
            completion(.failure(error))
        }
    }

    func cancelFirmwareUpdate() {
        ble.cancelFirmwareUpdate()
    }

    func isDeviceConnected(_ deviceID: String) -> Bool {
        ble.isConnected(deviceID: deviceID)
    }

    func firmwareRequirement(for deviceID: String) -> DeviceFirmwareInfo? {
        guard let peripheralID = firmwareReportingPeripherals[deviceID], ble.isConnected(peripheralID),
              let info = firmwareInfoByDeviceID[deviceID], info.requiresInputFirmware else { return nil }
        return info
    }

    func supportsFirmwareUpdate(for deviceID: String) -> Bool {
        ble.supportsFirmwareUpdate(deviceID: deviceID)
    }

    func checkFirmwareUpdatesNow(for deviceID: String,
                                 completion: @escaping (Result<(current: String, latest: String, required: Bool), Error>) -> Void) {
        guard let info = firmwareInfoByDeviceID[deviceID], let current = info.currentVersion,
              let hardware = info.hardware, let url = AppConfig.firmwareManifestURLs[hardware] else {
            completion(.failure(FirmwareManifestClient.FirmwareManifestError.deviceInfoUnavailable))
            return
        }
        let reportingPeripheral = firmwareReportingPeripherals[deviceID]
        checkFirmwareFeed(for: hardware, at: url, force: true) { [weak self] result in
            completion(result.flatMap { manifest in
                if info.requiresInputFirmware && !FirmwareVersion.meetsMinimum(
                    AppConfig.minimumCompatibleFirmwareVersion, current: manifest.version
                ) {
                    return .failure(FirmwareManifestClient.FirmwareManifestError.compatibleFirmwareUnavailable)
                }
                if let reportingPeripheral, FirmwareVersion.isVersion(current, olderThan: manifest.version) {
                    _ = self?.recordFirmwareReminder(for: reportingPeripheral, version: manifest.version)
                }
                return .success((current, manifest.version, info.requiresInputFirmware))
            })
            self?.scheduleFirmwareUpdatePrompt()
        }
        refreshFirmwareAvailability()
    }

    func checkFirmwareAfterPairing() {
        checkFirmwareUpdatesIfNeeded(force: true)
    }

    func updateFirmwareFromLatest(for deviceID: String,
                                  progress: @escaping (FirmwareUpdateProgress) -> Void,
                                  completion: @escaping (Result<Void, Error>) -> Void) {
        guard let info = firmwareInfoByDeviceID[deviceID], let hardware = info.hardware,
              let manifest = firmwareFeeds[hardware]?.manifest, info.updateAvailable else {
            completion(.failure(FirmwareManifestClient.FirmwareManifestError.invalidResponse))
            return
        }

        firmwareManifestClient.downloadOTA(from: manifest) { [weak self] result in
            DispatchQueue.main.async {
                guard let self else { return }
                switch result {
                case .success(let image):
                    guard self.firmwareInfoByDeviceID[deviceID]?.hardware == manifest.hardware else {
                        completion(.failure(FirmwareManifestClient.FirmwareManifestError.invalidResponse))
                        return
                    }
                    self.ble.updateFirmware(image: image, for: deviceID, progress: progress) { result in
                        DispatchQueue.main.async {
                            completion(result)
                        }
                    }
                case .failure(let error):
                    completion(.failure(error))
                }
            }
        }
    }

    private var idleDisplayHint: String {
        config.interactionMode == .clickToTalk ? "Click to Talk" : "Hold to Talk"
    }

    private func sendDisplayState(_ state: String, text: String = "", to peripheralID: UUID?) {
        switch state {
        case "ready":
            ble.setDisplay(scene: "idle", text: idleDisplayHint, to: peripheralID)
        case "recording":
            if let peripheralID { ble.setVoiceWindow(true, to: peripheralID) }
            ble.setDisplay(scene: "recording", text: "", to: peripheralID)
        case "thinking":
            ble.setDisplay(scene: "busy", text: text, to: peripheralID)
        case "pending_confirmation":
            if let peripheralID { ble.setVoiceWindow(true, to: peripheralID) }
            ble.setDisplay(scene: "confirmation", text: "Confirm or cancel", to: peripheralID)
        case "error":
            ble.setDisplay(scene: "error", text: text, to: peripheralID)
        default:
            break
        }
        if let peripheralID, ["ready", "error"].contains(state) {
            ble.setVoiceWindow(false, to: peripheralID)
        }
    }

    private func applyDisplayPower(for peripheralID: UUID? = nil) {
        let targets = peripheralID.map { [$0] } ?? ble.connectedReadyPeripheralIDs()
        for id in targets {
            guard let deviceID = ble.deviceID(for: id) else { continue }
            let screenOff = config.isDeviceScreenOff(for: deviceID)
            ble.setDisplayPower(enabled: !screenOff, to: id)
        }
    }

    private func restoreDisplayScene(for peripheralID: UUID) {
        guard !motionWebBridge.ownsDevice(peripheralID) else { return }
        if activePeripheralID == peripheralID, !pendingPasteState.isIdle {
            sendDisplayState("pending_confirmation", to: peripheralID)
        } else {
            sendDisplayState("ready", to: peripheralID)
        }
    }

    private func restoreVoiceMode(for peripheralID: UUID) {
        guard ble.supportsProtocolV2(peripheralID),
              !motionWebBridge.ownsDevice(peripheralID) else { return }
        // Never re-arm holdToTalk audio_in with start_if_held while the user is still
        // releasing a primary click that belonged to a web game / lobby.
        if webOwnedButtonPresses[peripheralID]?.contains("primary") == true {
            pendingVoiceRestorePeripherals.insert(peripheralID)
            return
        }
        pendingVoiceRestorePeripherals.remove(peripheralID)
        applyDisplayPower(for: peripheralID)
        if activePeripheralID == peripheralID, !pendingPasteState.isIdle {
            return
        }
        ble.startAudioIn(mode: config.interactionMode, localDisplayFeedback: true, to: peripheralID)
        syncButtonHoldImu(for: peripheralID)
        sendDisplayState("ready", to: peripheralID)
    }

    private func shouldArmButtonHoldImu(for peripheralID: UUID) -> Bool {
        config.voiceGestureMenu &&
            config.interactionMode == .holdToTalk &&
            config.defaultOutputProfile.target != .subtitle &&
            pendingPasteState.isIdle &&
            !motionWebBridge.ownsDevice(peripheralID) &&
            ble.supportsButtonHoldImu(for: peripheralID) &&
            ble.deviceInfo(for: peripheralID)?.streams?.imu?.hasGyro == true
    }

    private func syncButtonHoldImu(for peripheralID: UUID) {
        if shouldArmButtonHoldImu(for: peripheralID) {
            ble.startHoldImu(button: "primary", includeGyro: true, rateHz: 50, to: peripheralID)
        } else if ble.isHoldImuArmed(for: peripheralID) {
            ble.stopImu(for: peripheralID)
        }
    }

    private func startShakeConfirmation(for peripheralID: UUID) {
        stopShakeConfirmation()
        guard !isConfirmationEditing,
              ble.deviceInfo(for: peripheralID)?.streams?.imu?.hasAccel == true else { return }
        shakePeripheralID = peripheralID
        shakeDetector.reset()
        shakeReadyAt = ProcessInfo.processInfo.systemUptime + 0.15
        ble.startImu(includeGyro: false, rateHz: 50, leaseMs: 3000, to: peripheralID)
        shakeRenewTimer = Timer.scheduledTimer(withTimeInterval: 0.8, repeats: true) { [weak self] _ in
            guard let self, let id = self.shakePeripheralID else { return }
            self.ble.renewImu(for: id)
        }
    }

    private func stopShakeConfirmation() {
        shakeRenewTimer?.invalidate()
        shakeRenewTimer = nil
        if let id = shakePeripheralID {
            shakePeripheralID = nil
            ble.stopImu(for: id)
        }
        shakeDetector.reset()
    }

    private func handleImuFrame(_ frame: ImuStreamFrame, from peripheralID: UUID) {
        if gesturePeripheralID == peripheralID,
           gestureTracker.phase != .idle {
            guard gestureImuActive,
                  !gestureTracker.speechLocked,
                  frame.samples.count >= 6,
                  let imuCaps = ble.deviceInfo(for: peripheralID)?.streams?.imu,
                  imuCaps.accelLsbPerG > 0,
                  let gyroScale = imuCaps.gyroLsbPerDps, gyroScale > 0 else {
                return
            }
            handleGestureImuFrame(frame, peripheralID: peripheralID, accelScale: imuCaps.accelLsbPerG, gyroScale: gyroScale)
            return
        }
        if shakePeripheralID == peripheralID,
           case .paused = pendingPasteState,
           !isSendingConfirmation,
           !isConfirmationEditing,
           frame.samples.count >= 3,
           ProcessInfo.processInfo.systemUptime >= shakeReadyAt,
           let accelScale = ble.deviceInfo(for: peripheralID)?.streams?.imu?.accelLsbPerG {
            let triggered = shakeDetector.sample(
                ax: frame.samples[0], ay: frame.samples[1], az: frame.samples[2],
                accelLsbPerG: accelScale, timestampUs: Int64(frame.timestampMs) * 1000
            )
            if triggered {
                NSLog("Host shake detector cancelled paused confirmation")
                dismissPendingConfirmation()
                return
            }
        }
        motionWebBridge.receive(frame, from: peripheralID)
    }

    private func startGestureMonitoring(for peripheralID: UUID) {
        if gesturePeripheralID == peripheralID && gestureTracker.phase != .idle {
            return
        }
        abortGestureMonitoring(outcome: "superseded")
        guard config.voiceGestureMenu,
              config.interactionMode == .holdToTalk,
              config.defaultOutputProfile.target != .subtitle,
              pendingPasteState.isIdle,
              !motionWebBridge.ownsDevice(peripheralID),
              ble.deviceInfo(for: peripheralID)?.streams?.imu?.hasGyro == true else {
            return
        }
        gesturePeripheralID = peripheralID
        gestureSpeechFrameCount = 0
        gesturePartialCharCount = 0
        pendingSelectionHaptic = nil
        gestureTracker.arm()
        gestureDebugLogger.beginSession(
            deviceID: deviceID(for: peripheralID),
            centerHalfDegrees: gestureTracker.centerHalfDegrees,
            stepDegrees: gestureTracker.stepDegrees,
            hysteresisDegrees: gestureTracker.hysteresisDegrees,
            recoilIgnoreMs: gestureTracker.recoilIgnoreMs
        )
        gestureImuActive = true
        if ble.isHoldImuArmed(for: peripheralID) {
            gestureUsesHoldImu = true
        } else {
            gestureUsesHoldImu = false
            ble.startImu(includeGyro: true, rateHz: 50, leaseMs: 5000, to: peripheralID)
            gestureRenewTimer = Timer.scheduledTimer(withTimeInterval: 2.0, repeats: true) { [weak self] _ in
                guard let self, self.gestureImuActive, let id = self.gesturePeripheralID else { return }
                self.ble.renewImu(for: id)
            }
        }
    }

    private func stopGestureImuOnly() {
        gestureRenewTimer?.invalidate()
        gestureRenewTimer = nil
        let usesHoldImu = gestureUsesHoldImu
        gestureUsesHoldImu = false
        if gestureImuActive, let id = gesturePeripheralID {
            gestureImuActive = false
            if !usesHoldImu {
                ble.stopImu(for: id)
            }
        }
    }

    private func lockGestureForSpeech(reason: String, rms: Double? = nil) {
        guard gesturePeripheralID != nil,
              gestureTracker.phase == .armed,
              !gestureTracker.speechLocked else {
            return
        }
        gestureTracker.lockSpeech()
        var detail: [String: Any] = ["reason": reason]
        if let rms {
            detail["rms"] = Int(rms.rounded())
        }
        gestureDebugLogger.logEvent("speech_locked", detail: detail)
        statusController.updateListeningGesturePull(offset: .zero, progress: 0, deviceID: activeDeviceID)
        stopGestureImuOnly()
    }

    func handleStreamClosed(
        peripheralID: UUID,
        streamID: UInt16,
        kind: ClosedStreamKind,
        reason: String
    ) {
        let dev = deviceID(for: peripheralID) ?? "unknown"
        Logger(subsystem: "app.voicestick.mac", category: "connection")
            .notice("BLE stream closed id=\(streamID, privacy: .public) kind=\(kind.rawValue, privacy: .public) reason=\(reason, privacy: .public) dev=VS-\(dev, privacy: .public)")
        NSLog("BLE stream closed id=\(streamID) kind=\(kind.rawValue) reason=\(reason) dev=VS-\(dev)")

        let isAudioStream = kind == .audioIn || activeCaptureAudioStreamID[peripheralID] == streamID
        if isAudioStream, activeCaptureUtterance.removeValue(forKey: peripheralID) != nil {
            activeCaptureAudioStreamID.removeValue(forKey: peripheralID)
            handleCaptureStop(peripheralID: peripheralID, reason: "stream_closed")
        }

        if kind == .imu || (!isAudioStream && kind == .unknown) {
            if gesturePeripheralID == peripheralID {
                if gestureTracker.phase == .radial {
                    abortGestureMonitoring(outcome: "imu_stream_closed")
                } else {
                    finishGestureMonitoringForVoice(outcome: "imu_stream_closed")
                }
            }
            if shakePeripheralID == peripheralID && reason != "ota" {
                stopShakeConfirmation()
            }
        }
    }

    private func finishGestureMonitoringForVoice(outcome: String) {
        guard let id = gesturePeripheralID else { return }
        stopGestureImuOnly()
        statusController.updateListeningGesturePull(offset: .zero, progress: 0, deviceID: deviceID(for: id))
        gestureDebugLogger.endSession(outcome: outcome, action: nil, partialCharCount: gesturePartialCharCount)
        gesturePeripheralID = nil
        pendingSelectionHaptic = nil
        gestureTracker.reset()
    }

    private func abortGestureMonitoring(outcome: String) {
        guard gesturePeripheralID != nil || radialGestureMenu.isVisible else { return }
        let id = gesturePeripheralID
        stopGestureImuOnly()
        radialGestureMenu.hideImmediately()
        gestureDebugLogger.endSession(outcome: outcome, action: nil, partialCharCount: gesturePartialCharCount)
        gesturePeripheralID = nil
        pendingSelectionHaptic = nil
        gestureTracker.reset()
        if let id, !mainInputState.isBusy {
            sendDisplayState("ready", to: id)
        }
    }

    private func handleGestureImuFrame(
        _ frame: ImuStreamFrame,
        peripheralID: UUID,
        accelScale: Double,
        gyroScale: Double
    ) {
        let ax = Double(frame.samples[0]) / accelScale
        let ay = Double(frame.samples[1]) / accelScale
        let az = Double(frame.samples[2]) / accelScale
        let gx = Double(frame.samples[3]) / gyroScale
        let gy = Double(frame.samples[4]) / gyroScale
        let gz = Double(frame.samples[5]) / gyroScale

        guard let update = gestureTracker.pushSample(
            ax: ax, ay: ay, az: az,
            gx: gx, gy: gy, gz: gz,
            deviceMs: frame.timestampMs
        ) else { return }

        gestureDebugLogger.logImu(
            deviceMs: frame.timestampMs,
            ax: ax, ay: ay, az: az,
            gx: gx, gy: gy, gz: gz,
            update: update
        )

        if update.phase == .armed {
            statusController.updateListeningGesturePull(
                offset: update.pointerNormalized,
                progress: CGFloat(update.pullProgress),
                deviceID: deviceID(for: peripheralID)
            )
        } else if update.enteredRadial {
            gestureDebugLogger.logEvent("entered_radial", detail: [
                "sel": update.selectedIndex ?? -1,
                "action": update.selectedAction?.rawValue ?? "cancel",
                "trigger": update.triggerReason ?? "unknown",
            ])
            cancelVoiceForGesture(peripheralID: peripheralID)
            pendingSelectionHaptic = nil
            lastGestureHapticUptime = ProcessInfo.processInfo.systemUptime
            ble.triggerHaptic(intensity: 0.75, durationMs: 16, freqHz: 170, brake: 1, to: peripheralID)
            let pinState = appSwitcher.frontmostPinState()
            radialGestureMenu.show(
                pointerNormalized: update.pointerNormalized,
                selectedIndex: update.selectedIndex,
                context: GestureMenuContext(
                    frontmostAppName: pinState?.appName,
                    isFrontmostPinned: pinState?.isPinned ?? false
                )
            )
        } else if update.phase == .radial {
            radialGestureMenu.update(pointerNormalized: update.pointerNormalized, selectedIndex: update.selectedIndex)
            if update.selectionChanged {
                gestureDebugLogger.logEvent("selection_changed", detail: [
                    "sel": update.selectedIndex ?? -1,
                    "action": update.selectedAction?.rawValue ?? "cancel",
                ])
                scheduleCoalescedSelectionHaptic(
                    peripheralID: peripheralID,
                    isAction: update.selectedIndex != nil
                )
            }
        }
    }

    /// Coalesces rapid selection changes arriving inside the same BLE IMU burst and enforces
    /// a 95 ms cooldown so back-to-back LRA commands never preempt or stall the haptic driver.
    private func scheduleCoalescedSelectionHaptic(peripheralID: UUID, isAction: Bool) {
        pendingSelectionHaptic = (peripheralID: peripheralID, isAction: isAction)
        guard !selectionHapticFlushScheduled else { return }
        selectionHapticFlushScheduled = true
        DispatchQueue.main.async { [weak self] in
            guard let self else { return }
            self.selectionHapticFlushScheduled = false
            guard let pending = self.pendingSelectionHaptic,
                  self.gesturePeripheralID == pending.peripheralID,
                  self.gestureTracker.phase == .radial else {
                self.pendingSelectionHaptic = nil
                return
            }
            self.pendingSelectionHaptic = nil
            let now = ProcessInfo.processInfo.systemUptime
            guard now - self.lastGestureHapticUptime >= 0.095 else { return }
            self.lastGestureHapticUptime = now
            if pending.isAction {
                self.ble.triggerHaptic(intensity: 0.55, durationMs: 12, freqHz: 170, brake: 1, to: pending.peripheralID)
            } else {
                self.ble.triggerHaptic(intensity: 0.40, durationMs: 12, freqHz: 170, brake: 1, to: pending.peripheralID)
            }
        }
    }

    private func cancelVoiceForGesture(peripheralID: UUID) {
        activeCaptureUtterance.removeValue(forKey: peripheralID)
        activeCaptureAudioStreamID.removeValue(forKey: peripheralID)
        cancelAudioEndTimeout()
        asr.cancel()
        debugAudioRecorder.discard()
        pendingPasteState = .idle
        finishRecognitionCycle()
        statusController.hideOverlay(deviceID: deviceID(for: peripheralID))
        mainInputState = .ready
    }

    private func completeRadialGestureOnRelease(peripheralID: UUID) -> Bool {
        guard gesturePeripheralID == peripheralID else { return false }
        if gestureTracker.phase == .radial {
            let chosenIndex = gestureTracker.selectedIndex
            let chosenAction = gestureTracker.selectedAction
            stopGestureImuOnly()
            gestureDebugLogger.endSession(
                outcome: chosenAction != nil ? "gesture_executed" : "gesture_cancelled",
                action: chosenAction,
                partialCharCount: gesturePartialCharCount
            )
            gesturePeripheralID = nil
            pendingSelectionHaptic = nil
            gestureTracker.reset()
            radialGestureMenu.dismiss(confirming: chosenIndex)
            sendDisplayState("ready", to: peripheralID)
            if let chosenAction {
                executeRadialGestureAction(chosenAction, peripheralID: peripheralID)
            }
            return true
        }
        finishGestureMonitoringForVoice(
            outcome: gestureTracker.speechLocked ? "voice_speech_locked" : "voice_normal"
        )
        return false
    }

    private func executeRadialGestureAction(_ action: RadialGestureAction, peripheralID: UUID) {
        let devID = deviceID(for: peripheralID)
        switch action {
        case .openGames:
            openGames(peripheralID: peripheralID)
        case .switchApp:
            switchToNextSavedApp(peripheralID: peripheralID)
        case .toggleTranslate:
            if let devID { onToggleTranslationMode?(devID) }
        case .restoreLastInput:
            if !restoreLastInputConfirmation(peripheralID: peripheralID) {
                statusController.showBriefNotice("No Previous Input", deviceID: devID)
            }
        case .toggleRememberApp:
            toggleRememberCurrentAppUnconditional(peripheralID: peripheralID)
        case .openChrome:
            openGoogleChrome(peripheralID: peripheralID)
        }
    }

    private func openGames(peripheralID: UUID?) {
        do {
            try motionWebBridge.start { [weak self] in
                self?.isVoiceBusy() ?? true
            }
            motionWebBridge.onCloseGameWindow = { [weak self] in
                self?.gameWindowController.close()
            }
            let url = motionWebBridge.resolvedGamesURL()
            motionWebBridge.trustOriginForSession(url)
            gameWindowController.open(url: url)
            if let peripheralID {
                statusController.showBriefNotice("→ VoiceStick Games", deviceID: deviceID(for: peripheralID))
            }
        } catch {
            if let peripheralID {
                NSLog("Failed to open VoiceStick Games: %@", error.localizedDescription)
                statusController.showBriefNotice("Games Failed to Start", deviceID: deviceID(for: peripheralID))
            } else {
                NSAlert(error: error).runModal()
            }
        }
    }

    private func openGoogleChrome(peripheralID: UUID) {
        let devID = deviceID(for: peripheralID)
        guard let appURL = NSWorkspace.shared.urlForApplication(withBundleIdentifier: "com.google.Chrome") else {
            statusController.showBriefNotice("Chrome Not Installed", deviceID: devID)
            return
        }
        let cfg = NSWorkspace.OpenConfiguration()
        cfg.activates = true
        NSWorkspace.shared.openApplication(at: appURL, configuration: cfg) { _, error in
            if let error {
                NSLog("Failed to open Google Chrome: %@", error.localizedDescription)
            }
        }
        statusController.showBriefNotice("→ Google Chrome", deviceID: devID)
    }

    private func toggleRememberCurrentAppUnconditional(peripheralID: UUID) {
        let devID = deviceID(for: peripheralID)
        switch appSwitcher.toggleRememberFrontmost() {
        case .added(let appName, let capturedField):
            let notice = capturedField ? "Saved \(appName) Input" : "Saved \(appName)"
            statusController.showBriefNotice(notice, deviceID: devID)
        case .removed(let appName):
            statusController.showBriefNotice("Removed \(appName)", deviceID: devID)
        case .unavailable:
            break
        }
    }

    private func observeIncomingAudio(oggChunk: Data, opusBytes: Int, peripheralID: UUID) {
        guard let pcm = try? listeningPCMDecoder?.decode(oggChunk),
              pcm.count >= 2 else {
            return
        }
        let sampleCount = pcm.count / MemoryLayout<Int16>.size
        var sumSq = 0.0
        var peak = 0
        pcm.withUnsafeBytes { raw in
            let samples = raw.bindMemory(to: Int16.self)
            for i in 0..<sampleCount {
                let s = Int(samples[i])
                let absS = abs(s)
                if absS > peak { peak = absS }
                sumSq += Double(s * s)
            }
        }
        let rms = sqrt(sumSq / Double(max(1, sampleCount)))
        // Hardware mic power-up produces a ~7000 RMS DC pop on the first 1-3 frames (~180 ms),
        // and quiet room noise sits around 350-550 RMS. Gate below 620 so silent pauses stay still.
        let isPowerUpPopWindow = receivedAudioFrames <= 3
        let level = isPowerUpPopWindow ? 0 : CGFloat(min(1.0, max(0.0, (rms - 620.0) / 2600.0)))
        statusController.updateListeningAudioLevel(level, deviceID: deviceID(for: peripheralID))

        guard gesturePeripheralID == peripheralID else { return }
        if !isPowerUpPopWindow {
            if rms >= 1350.0 {
                gestureSpeechFrameCount += 1
            } else if gestureSpeechFrameCount > 0 {
                gestureSpeechFrameCount -= 1
            }
        }
        gestureDebugLogger.logAudio(
            opusBytes: opusBytes,
            rms: rms,
            peak: peak,
            speechFrames: gestureSpeechFrameCount
        )
    }

    func handleButton(_ button: ButtonInput, peripheralID: UUID) {
        let heldFor: UInt64?
        if button.action == .down {
            buttonPresses[peripheralID, default: [:]][button.id] = button.timestampMs
            heldFor = nil
        } else if let pressedAt = buttonPresses[peripheralID]?.removeValue(forKey: button.id) {
            let delta = UInt32(truncatingIfNeeded: button.timestampMs) &- UInt32(truncatingIfNeeded: pressedAt)
            heldFor = UInt64(delta)
        } else {
            heldFor = nil
        }

        let webOwnsButton: Bool
        if button.action == .down {
            let owned = motionWebBridge.handleButton(button, from: peripheralID)
            if owned {
                webOwnedButtonPresses[peripheralID, default: []].insert(button.id)
            } else {
                webOwnedButtonPresses[peripheralID]?.remove(button.id)
            }
            webOwnsButton = owned
        } else {
            let owned = motionWebBridge.handleButton(button, from: peripheralID)
            let wasOwnedOnDown = webOwnedButtonPresses[peripheralID]?.remove(button.id) != nil
            if button.id == "primary", wasOwnedOnDown,
               pendingVoiceRestorePeripherals.remove(peripheralID) != nil {
                restoreVoiceMode(for: peripheralID)
            }
            webOwnsButton = owned || wasOwnedOnDown
        }
        if button.id == "secondary", let heldFor, heldFor < 3_000 {
            motionWebBridge.identify(peripheralID)
        }
        if webOwnsButton { return }

        let timestampMs = UInt32(truncatingIfNeeded: button.timestampMs)
        switch (button.id, button.action) {
        case ("primary", .down):
            if handleFrontButtonDuringPendingPaste(peripheralID: peripheralID) { return }
            if config.interactionMode == .clickToTalk, activeCaptureUtterance[peripheralID] != nil {
                handleCaptureStop(peripheralID: peripheralID, reason: "button_toggle", timestampMs: timestampMs)
            } else if !mainInputState.isBusy {
                // Start 6-axis IMU immediately on button press before audio START / display RPCs queue up
                startGestureMonitoring(for: peripheralID)
            }
            if mainInputState.isFinalizing, activePeripheralID == peripheralID {
                sendDisplayState("thinking", to: peripheralID)
            }
        case ("primary", .up):
            if completeRadialGestureOnRelease(peripheralID: peripheralID) { return }
            if config.interactionMode == .holdToTalk, activeCaptureUtterance[peripheralID] != nil {
                handleCaptureStop(peripheralID: peripheralID, reason: "button_up", timestampMs: timestampMs)
            }
        case ("secondary", _):
            if gameWindowController.isVisible && gameWindowController.isOnLobbyRoot {
                if button.action == .down {
                    webOwnedButtonPresses[peripheralID, default: []].insert(button.id)
                    secondaryButtonClicks.cancelAll()
                    gameWindowController.close()
                }
                return
            }
            handleSecondaryButton(button, heldFor: heldFor, peripheralID: peripheralID)
        default:
            break
        }
    }

    private func canDoubleClick(_ peripheralID: UUID) -> Bool {
        pendingPasteState.isIdle && !isVoiceBusy() && ble.supportsProtocolV2(peripheralID)
    }

    private func canUseAppSwitcher(_ peripheralID: UUID) -> Bool {
        config.secondaryIdleAction == .switchApp &&
            pendingPasteState.isIdle &&
            !isVoiceBusy() &&
            activeSessionID == nil &&
            !isWaitingForFinalText &&
            pendingTextTransformID == nil &&
            !subtitleCycles.values.contains(where: { $0.peripheralID == peripheralID })
    }

    private func handleSecondaryButton(_ button: ButtonInput, heldFor: UInt64?, peripheralID: UUID) {
        if button.action == .down {
            let longPressAction: (() -> Void)? = canUseAppSwitcher(peripheralID) ? { [weak self] in
                self?.toggleRememberCurrentApp(peripheralID: peripheralID)
            } : nil
            secondaryButtonClicks.press(
                from: peripheralID,
                at: button.timestampMs,
                canDoubleClick: canDoubleClick(peripheralID),
                onLongPress: longPressAction
            )
            return
        }
        guard let heldFor, let deviceID = deviceID(for: peripheralID) else { return }
        secondaryButtonClicks.release(
            from: peripheralID, at: button.timestampMs, heldFor: heldFor,
            canDoubleClick: { [weak self] in self?.canDoubleClick(peripheralID) == true },
            onSingleClick: { [weak self] in self?.performSecondarySingleClick(peripheralID: peripheralID) },
            onDoubleClick: { onToggleTranslationMode?(deviceID) }
        )
    }

    private func toggleRememberCurrentApp(peripheralID: UUID) {
        guard canUseAppSwitcher(peripheralID) else { return }
        let deviceID = deviceID(for: peripheralID)
        switch appSwitcher.toggleRememberFrontmost() {
        case .added(let appName, let capturedField):
            let notice = capturedField ? "Saved \(appName) Input" : "Saved \(appName)"
            statusController.showBriefNotice(notice, deviceID: deviceID)
        case .removed(let appName):
            statusController.showBriefNotice("Removed \(appName)", deviceID: deviceID)
        case .unavailable:
            break
        }
    }

    private func switchToNextSavedApp(peripheralID: UUID) {
        let deviceID = deviceID(for: peripheralID)
        switch appSwitcher.switchToNextRunningTarget() {
        case .switched(let appName):
            statusController.showBriefNotice("→ \(appName)", deviceID: deviceID)
        case .alreadyOnlyRunning, .noRunningTargets:
            break
        }
    }

    private func performSecondarySingleClick(peripheralID: UUID) {
        if gesturePeripheralID == peripheralID && gestureTracker.phase == .radial {
            abortGestureMonitoring(outcome: "secondary_cancel")
            return
        }
        if let cycle = activeSubtitleCycle(peripheralID: peripheralID) {
            cancelSubtitleCycle(cycle, reason: "secondary_cancel")
            return
        }
        if subtitleCycles.values.contains(where: { $0.peripheralID == peripheralID }) {
            cancelSubtitleCycles(peripheralID: peripheralID, reason: "secondary_cancel")
            return
        }
        cancelPendingPaste(peripheralID: peripheralID)
    }

    private func handlePrimaryButtonDown(sessionID: UInt32?, peripheralID: UUID, startTimestampMs: UInt32) {
        if config.defaultOutputProfile.target == .subtitle {
            handleSubtitlePrimaryButtonDown(
                sessionID: sessionID, peripheralID: peripheralID, startTimestampMs: startTimestampMs
            )
            return
        }
        if isShowingASRError {
            recoverFromASRError()
        }
        if mainInputState.isRecording, activePeripheralID == peripheralID {
            // A new audio START confirms that the device stopped the previous capture.
            NSLog("New audio START supersedes an unfinished capture")
            cancelRecognitionInProgress()
        }
        if mainInputState.isBusy {
            if activePeripheralID != peripheralID {
                sendDisplayState("ready", to: peripheralID)
            } else if mainInputState.isFinalizing || isWaitingForFinalText {
                sendDisplayState("thinking", to: peripheralID)
            }
            NSLog("Ignoring primary button while main input is busy")
            return
        }
        guard let sessionID, sessionID != 0 else {
            NSLog("Ignoring primary button down with missing/zero session; sending ready")
            sendDisplayState("ready", to: peripheralID)
            return
        }

        recordingDeviceID = deviceID(for: peripheralID)
        captureClock = CaptureClock(startTimestampMs: startTimestampMs)
        mainInputState = .recording(sessionID: sessionID, peripheralID: peripheralID)
        receivedAudioFrames = 0
        bufferedOggChunks.removeAll(keepingCapacity: true)
        asrStarted = false
        sentFinalAudioChunk = false
        pastedFinalText = false
        pendingPasteState = .idle
        isShowingASRError = false
        oggMuxer.reset()
        listeningPCMDecoder = try? OpusPCMDecoder()
        debugAudioRecorder.start(deviceID: recordingDeviceID, sessionID: sessionID)
        startGestureMonitoring(for: peripheralID)
        statusController.showListening(deviceID: recordingDeviceID)
        sendUIStateForActiveDevice("recording")
    }

    private func handleCaptureStop(peripheralID: UUID, reason: String, timestampMs: UInt32? = nil) {
        if activeSubtitleSessions[peripheralID] != nil {
            handleSubtitleCaptureStop(peripheralID: peripheralID, reason: reason, timestampMs: timestampMs)
            return
        }
        guard case .recording(_, let recordingPeripheralID) = mainInputState,
              recordingPeripheralID == peripheralID
        else {
            return
        }
        if gesturePeripheralID == peripheralID && gestureTracker.phase == .armed {
            finishGestureMonitoringForVoice(
                outcome: gestureTracker.speechLocked ? "voice_speech_locked" : "voice_normal"
            )
        }
        captureClock?.stop(at: timestampMs)
        statusController.updateListeningAudioLevel(0, deviceID: deviceID(for: peripheralID))
        beginWaitingForAudioEnd(reason: reason)
    }

    func handleAudioFrame(_ frame: AudioStreamFrame, peripheralID: UUID) {
        if frame.isStart {
            guard pendingPasteState.isIdle,
                  gestureTracker.phase != .radial,
                  !motionWebBridge.ownsDevice(peripheralID),
                  !motionWebBridge.willClaimPrimaryPress(from: peripheralID),
                  webOwnedButtonPresses[peripheralID]?.contains("primary") != true else { return }
            let utteranceID = nextUtteranceID
            nextUtteranceID &+= 1
            if nextUtteranceID == 0 { nextUtteranceID = 1 }
            activeCaptureUtterance[peripheralID] = utteranceID
            activeCaptureAudioStreamID[peripheralID] = frame.streamID
            handlePrimaryButtonDown(
                sessionID: utteranceID, peripheralID: peripheralID, startTimestampMs: frame.timestampMs
            )
            if frame.payload.isEmpty && !frame.isEnd {
                return
            }
        }

        guard let utteranceID = activeCaptureUtterance[peripheralID] else { return }
        if frame.isEnd {
            activeCaptureUtterance.removeValue(forKey: peripheralID)
            activeCaptureAudioStreamID.removeValue(forKey: peripheralID)
        }

        if subtitleCycle(peripheralID: peripheralID, sessionID: utteranceID) != nil {
            handleSubtitleAudioFrame(frame, sessionID: utteranceID, peripheralID: peripheralID)
            return
        }
        guard utteranceID == activeSessionID, activePeripheralID == peripheralID else { return }
        guard !sentFinalAudioChunk else { return }
        captureClock?.observe(frame.timestampMs)
        let recordingDuration = captureClock?.duration ?? 0

        if frame.isEnd && frame.payload.isEmpty {
            sendFinalOggChunkIfNeeded(recordingDuration: recordingDuration)
            return
        }

        guard !frame.payload.isEmpty else { return }
        receivedAudioFrames += 1
        let oggChunk = oggMuxer.append(opusPayload: frame.payload, isLast: frame.isEnd)
        observeIncomingAudio(oggChunk: oggChunk, opusBytes: frame.payload.count, peripheralID: peripheralID)
        debugAudioRecorder.append(oggChunk)
        sendOrBufferOggChunk(
            oggChunk,
            isLast: frame.isEnd,
            canStartASR: recordingDuration >= minimumRecordingDuration
        )
        guard activeSessionID == utteranceID else { return }
        if frame.isEnd {
            cancelAudioEndTimeout()
            sentFinalAudioChunk = true
            if !asrStarted && recordingDuration < minimumRecordingDuration {
                cancelShortRecording()
            } else if asrStarted {
                enterFinalizingState(reason: "audio_end")
                debugAudioRecorder.finish()
            } else {
                enterFinalizingState(reason: "audio_end")
                debugAudioRecorder.finish()
                if !startASRAndFlushBufferedChunks(lastChunkIsFinal: true) {
                    finishWithASRError(asr.lastStartError ?? "Failed to start ASR")
                    return
                }
            }
        }
    }

    private func beginWaitingForAudioEnd(reason: String) {
        guard !waitingForAudioEnd else { return }
        waitingForAudioEnd = true
        NSLog("Waiting for audio END frame reason=\(reason)")
        enterFinalizingState(reason: reason)
        scheduleAudioEndTimeout()
    }

    private func enterFinalizingState(reason: String) {
        guard case .recording(let sessionID, let peripheralID) = mainInputState else {
            return
        }
        NSLog("Main input finalizing reason=\(reason)")
        mainInputState = .finalizing(sessionID: sessionID, peripheralID: peripheralID)
        statusController.setStatus("Processing")
        sendUIStateForActiveDevice("thinking")
    }

    private func scheduleAudioEndTimeout() {
        audioEndTimeoutTimer?.invalidate()
        let sessionID = activeSessionID
        let peripheralID = activePeripheralID
        audioEndTimeoutTimer = Timer.scheduledTimer(withTimeInterval: audioEndTimeout, repeats: false) { [weak self] _ in
            guard let self else { return }
            guard self.waitingForAudioEnd,
                  self.activeSessionID == sessionID,
                  self.activePeripheralID == peripheralID
            else { return }
            NSLog("Audio END timeout; finalizing buffered audio")
            self.sendFinalOggChunkIfNeeded(recordingDuration: self.captureClock?.durationWithoutEnd ?? 0)
        }
    }

    private func cancelAudioEndTimeout() {
        waitingForAudioEnd = false
        audioEndTimeoutTimer?.invalidate()
        audioEndTimeoutTimer = nil
    }

    private func handleSubtitlePrimaryButtonDown(sessionID: UInt32?, peripheralID: UUID, startTimestampMs: UInt32) {
        guard let sessionID, sessionID != 0 else {
            NSLog("Ignoring subtitle button_down with missing/zero session dev=VS-\(deviceID(for: peripheralID) ?? "unknown"); sending ready")
            sendDisplayState("ready", to: peripheralID)
            return
        }
        let deviceID = deviceID(for: peripheralID)
        NSLog("Subtitle button_down dev=VS-\(deviceID ?? "unknown") session=\(sessionID) active=\(activeSubtitleSessions[peripheralID].map(String.init) ?? "nil") existing=\(subtitleCycle(peripheralID: peripheralID, sessionID: sessionID) != nil)")
        if activeSubtitleSessions[peripheralID] == sessionID ||
            subtitleCycle(peripheralID: peripheralID, sessionID: sessionID) != nil {
            NSLog("Subtitle button_down ignored dev=VS-\(deviceID ?? "unknown") session=\(sessionID)")
            return
        }
        if let previous = activeSubtitleCycle(peripheralID: peripheralID) {
            if previous.waitingForAudioEnd || previous.sentFinalAudioChunk {
                clearActiveSubtitleSession(peripheralID: peripheralID, sessionID: previous.sessionID)
            } else {
                cancelSubtitleCycle(previous, reason: "superseded_capture")
            }
        }
        let cycle = SubtitleCycle(
            peripheralID: peripheralID,
            deviceID: deviceID,
            sessionID: sessionID,
            startTimestampMs: startTimestampMs,
            config: config,
            asr: asrFactory(config)
        )
        configureSubtitleASRCallbacks(for: cycle)
        subtitleCycles[SubtitleCycleKey(peripheralID: peripheralID, sessionID: sessionID)] = cycle
        activeSubtitleSessions[peripheralID] = sessionID
        cycle.debugAudioRecorder.start(deviceID: deviceID, sessionID: sessionID)
        NSLog("Subtitle cycle start dev=VS-\(deviceID ?? "unknown") session=\(sessionID)")
        statusController.showListening(deviceID: deviceID)
        sendDisplayState("recording", to: peripheralID)
    }

    private func handleSubtitleCaptureStop(peripheralID: UUID, reason: String, timestampMs: UInt32?) {
        guard let cycle = activeSubtitleCycle(peripheralID: peripheralID), !cycle.sentFinalAudioChunk else {
            NSLog("Subtitle capture stop ignored no active cycle dev=VS-\(deviceID(for: peripheralID) ?? "unknown")")
            return
        }
        cycle.captureClock.stop(at: timestampMs)
        beginWaitingForSubtitleAudioEnd(cycle, reason: reason)
        if config.interactionMode == .holdToTalk {
            finishSubtitleAudioInput(cycle)
        }
    }

    private func handleSubtitleAudioFrame(_ frame: AudioStreamFrame, sessionID: UInt32, peripheralID: UUID) {
        guard let cycle = subtitleCycle(peripheralID: peripheralID, sessionID: sessionID),
              !cycle.sentFinalAudioChunk else { return }
        cycle.captureClock.observe(frame.timestampMs)
        let recordingDuration = cycle.captureClock.duration
        if frame.isEnd && frame.payload.isEmpty {
            sendSubtitleFinalOggChunkIfNeeded(cycle, recordingDuration: recordingDuration)
            return
        }
        guard !frame.payload.isEmpty else { return }
        cycle.receivedAudioFrames += 1
        let oggChunk = cycle.oggMuxer.append(opusPayload: frame.payload, isLast: frame.isEnd)
        cycle.debugAudioRecorder.append(oggChunk)
        sendOrBufferSubtitleOggChunk(
            oggChunk,
            isLast: frame.isEnd,
            canStartASR: recordingDuration >= minimumRecordingDuration,
            cycle: cycle
        )
        if frame.isEnd {
            cancelSubtitleAudioEndTimeout(cycle)
            cycle.sentFinalAudioChunk = true
            if !cycle.asrStarted && recordingDuration < minimumRecordingDuration {
                cancelSubtitleCycle(cycle, reason: "short_recording")
            } else if cycle.asrStarted {
                cycle.debugAudioRecorder.finish()
                finishSubtitleAudioInput(cycle)
            } else {
                cycle.debugAudioRecorder.finish()
                if !startSubtitleASRAndFlushBufferedChunks(cycle, lastChunkIsFinal: true) {
                    finishSubtitleCycleWithError(
                        peripheralID: peripheralID,
                        sessionID: cycle.sessionID,
                        message: cycle.asr.lastStartError ?? "Failed to start ASR"
                    )
                    return
                }
                finishSubtitleAudioInput(cycle)
            }
        }
    }

    private func beginWaitingForSubtitleAudioEnd(_ cycle: SubtitleCycle, reason: String) {
        guard !cycle.waitingForAudioEnd else { return }
        cycle.waitingForAudioEnd = true
        NSLog("Waiting for subtitle audio END frame VS-\(cycle.deviceID ?? "unknown") reason=\(reason)")
        if config.interactionMode != .holdToTalk {
            statusController.setStatus("Processing")
            sendDisplayState("thinking", to: cycle.peripheralID)
        }
        scheduleSubtitleAudioEndTimeout(cycle)
    }

    private func scheduleSubtitleAudioEndTimeout(_ cycle: SubtitleCycle) {
        cycle.audioEndTimeoutTimer?.invalidate()
        let peripheralID = cycle.peripheralID
        let sessionID = cycle.sessionID
        cycle.audioEndTimeoutTimer = Timer.scheduledTimer(withTimeInterval: audioEndTimeout, repeats: false) { [weak self] _ in
            guard let self,
                  let cycle = self.subtitleCycle(peripheralID: peripheralID, sessionID: sessionID),
                  cycle.waitingForAudioEnd
            else { return }
            NSLog("Subtitle audio END timeout VS-\(cycle.deviceID ?? "unknown"); finalizing buffered audio")
            self.sendSubtitleFinalOggChunkIfNeeded(cycle, recordingDuration: cycle.captureClock.durationWithoutEnd)
        }
    }

    private func cancelSubtitleAudioEndTimeout(_ cycle: SubtitleCycle) {
        cycle.waitingForAudioEnd = false
        cycle.audioEndTimeoutTimer?.invalidate()
        cycle.audioEndTimeoutTimer = nil
    }

    private func sendSubtitleFinalOggChunkIfNeeded(_ cycle: SubtitleCycle, recordingDuration: TimeInterval) {
        guard !cycle.sentFinalAudioChunk else { return }
        let peripheralID = cycle.peripheralID
        let sessionID = cycle.sessionID
        cycle.sentFinalAudioChunk = true
        NSLog("Subtitle audio final dev=VS-\(cycle.deviceID ?? "unknown") session=\(sessionID) frames=\(cycle.receivedAudioFrames) asr_started=\(cycle.asrStarted)")
        cancelSubtitleAudioEndTimeout(cycle)
        if !cycle.asrStarted && recordingDuration < minimumRecordingDuration {
            cancelSubtitleCycle(cycle, reason: "short_recording")
            return
        }
        if cycle.receivedAudioFrames == 0 {
            finishSubtitleCycleWithError(
                peripheralID: peripheralID,
                sessionID: sessionID,
                message: "No audio frames from device"
            )
            return
        }
        let finalChunk = cycle.oggMuxer.finish()
        cycle.debugAudioRecorder.append(finalChunk)
        cycle.debugAudioRecorder.finish()
        sendOrBufferSubtitleOggChunk(finalChunk, isLast: true, canStartASR: true, cycle: cycle)
        if let updatedCycle = subtitleCycle(peripheralID: peripheralID, sessionID: sessionID) {
            finishSubtitleAudioInput(updatedCycle)
        }
    }

    private func finishSubtitleAudioInput(_ cycle: SubtitleCycle) {
        guard canUpdateOverlayForSubtitleCycle(peripheralID: cycle.peripheralID, sessionID: cycle.sessionID) else {
            return
        }
        if config.interactionMode == .holdToTalk {
            NSLog("Subtitle audio input finished dev=VS-\(cycle.deviceID ?? "unknown") session=\(cycle.sessionID) -> device ready")
            clearActiveSubtitleSession(peripheralID: cycle.peripheralID, sessionID: cycle.sessionID)
            sendDisplayState("ready", to: cycle.peripheralID)
        } else {
            statusController.setStatus("Processing")
            sendDisplayState("thinking", to: cycle.peripheralID)
        }
    }

    private func sendOrBufferSubtitleOggChunk(_ chunk: Data, isLast: Bool, canStartASR: Bool, cycle: SubtitleCycle) {
        if cycle.asrStarted {
            cycle.asr.sendOggOpusChunk(chunk, isLast: isLast)
            return
        }
        cycle.bufferedOggChunks.append(chunk)
        guard canStartASR else { return }
        if !startSubtitleASRAndFlushBufferedChunks(cycle, lastChunkIsFinal: isLast) {
            finishSubtitleCycleWithError(
                peripheralID: cycle.peripheralID,
                sessionID: cycle.sessionID,
                message: cycle.asr.lastStartError ?? "Failed to start ASR"
            )
        }
    }

    private func startSubtitleASRAndFlushBufferedChunks(_ cycle: SubtitleCycle, lastChunkIsFinal: Bool) -> Bool {
        guard !cycle.asrStarted else { return true }
        let profile = outputProfile(for: cycle.deviceID)
        let useDefiniteSegments = shouldUseDefiniteSegments(for: profile)
        guard cycle.asr.start(options: ASRSessionOptions(
            hotwords: config.asrHotwords,
            resultType: useDefiniteSegments ? .single : .full,
            showUtterances: useDefiniteSegments,
            cloudTextProfile: cloudTextProfile(for: profile)
        )) else {
            cycle.bufferedOggChunks.removeAll(keepingCapacity: true)
            return false
        }
        cycle.asrStarted = true
        for bufferedChunk in cycle.bufferedOggChunks.dropLast() {
            cycle.asr.sendOggOpusChunk(bufferedChunk, isLast: false)
        }
        if let lastChunk = cycle.bufferedOggChunks.last {
            cycle.asr.sendOggOpusChunk(lastChunk, isLast: lastChunkIsFinal)
        }
        cycle.bufferedOggChunks.removeAll(keepingCapacity: true)
        return true
    }

    private func sendFinalOggChunkIfNeeded(recordingDuration: TimeInterval) {
        guard !sentFinalAudioChunk else { return }
        sentFinalAudioChunk = true
        cancelAudioEndTimeout()
        if !asrStarted && recordingDuration < minimumRecordingDuration {
            cancelShortRecording()
            return
        }
        if receivedAudioFrames == 0 {
            finishWithASRError("No audio frames from device")
            return
        }
        enterFinalizingState(reason: "final_audio_sent")

        let finalChunk = oggMuxer.finish()
        debugAudioRecorder.append(finalChunk)
        debugAudioRecorder.finish()
        sendOrBufferOggChunk(finalChunk, isLast: true, canStartASR: true)
    }

    private func shouldSendPartialToDevice() -> Bool {
        sentFinalAudioChunk
    }

    private func sendOrBufferOggChunk(_ chunk: Data, isLast: Bool, canStartASR: Bool) {
        if asrStarted {
            asr.sendOggOpusChunk(chunk, isLast: isLast)
            return
        }

        bufferedOggChunks.append(chunk)
        guard canStartASR else { return }
        if !startASRAndFlushBufferedChunks(lastChunkIsFinal: isLast) {
            finishWithASRError(asr.lastStartError ?? "Failed to start ASR")
        }
    }

    private func startASRAndFlushBufferedChunks(lastChunkIsFinal: Bool) -> Bool {
        guard !asrStarted else { return true }
        let profile = outputProfile(for: activeDeviceID)
        let useDefiniteSegments = shouldUseDefiniteSegments(for: profile)
        guard asr.start(options: ASRSessionOptions(
            hotwords: config.asrHotwords,
            resultType: useDefiniteSegments ? .single : .full,
            showUtterances: useDefiniteSegments,
            cloudTextProfile: cloudTextProfile(for: profile)
        )) else {
            bufferedOggChunks.removeAll(keepingCapacity: true)
            return false
        }

        asrStarted = true
        for bufferedChunk in bufferedOggChunks.dropLast() {
            asr.sendOggOpusChunk(bufferedChunk, isLast: false)
        }
        if let lastChunk = bufferedOggChunks.last {
            asr.sendOggOpusChunk(lastChunk, isLast: lastChunkIsFinal)
        }
        bufferedOggChunks.removeAll(keepingCapacity: true)
        return true
    }

    private func cancelShortRecording() {
        NSLog("Ignoring short recording under \(minimumRecordingDuration)s")
        asr.cancel()
        finishRecognitionCycle()
        debugAudioRecorder.discard()
        statusController.setStatus("Ready")
        statusController.hideOverlay()
        sendUIStateForActiveDevice("ready")
        mainInputState = .ready
    }

    private func finishWithFinalText(_ result: ASRFinalResult) {
        guard !pastedFinalText else { return }
        let text = result.text
        var profile = outputProfile(for: activeDeviceID)
        if result.handledByCloud { profile.transform = .original }
        if profile.target == .subtitle {
            pastedFinalText = true
            pendingPasteState = .idle
            let deviceID = activeDeviceID
            if !text.trimmingCharacters(in: .whitespacesAndNewlines).isEmpty {
                showSubtitleText(text, profile: profile, deviceID: deviceID)
            }
            finishRecognitionCycle()
            statusController.hideOverlay()
            statusController.setStatus("Ready")
            sendUIStateForActiveDevice("ready")
            mainInputState = .ready
            return
        }
        if text.isEmpty {
            pastedFinalText = true
            pendingPasteState = .idle
            finishRecognitionCycle()
            statusController.hideOverlay()
            statusController.setStatus("Ready")
            sendUIStateForActiveDevice("ready")
            mainInputState = .ready
            return
        }

        if profile.transform != .original {
            pastedFinalText = true
            if profile.transform == .polish {
                statusController.showPartial(text, deviceID: activeDeviceID)
            } else {
                statusController.setStatus("Translating")
            }
            let transformID = UUID()
            pendingTextTransformID = transformID
            transformText(text, profile: profile) { [weak self] result in
                guard let self, self.pendingTextTransformID == transformID else { return }
                self.pendingTextTransformID = nil
                switch result {
                case .success(let outputText):
                    self.enterPendingConfirmation(text: outputText)
                case .failure(let error):
                    self.finishWithASRError(error.localizedDescription)
                }
            }
            return
        }

        enterPendingConfirmation(text: text)
    }

    private func enterPendingConfirmation(text: String) {
        pastedFinalText = true
        let mode = requiresManualConfirmationAfterDisconnect ? .manual : ConfirmationMode.preferred
        if mode == .immediate {
            statusController.hideOverlay(deviceID: activeDeviceID)
            completePendingPaste(text: text)
            return
        }

        rememberInput(text)
        if mode == .manual {
            enterPausedConfirmation(text: text, peripheralID: activePeripheralID)
            return
        }

        let id = UUID()
        countdownPasteTarget = inputInjector.capturePasteTarget()
        pendingPasteState = .waitingToPaste(id: id, text: text)
        if let peripheralID = activePeripheralID {
            mainInputState = .pendingConfirmation(peripheralID: peripheralID)
            ble.stopAudioIn(for: peripheralID)
        }
        let duration = TimeInterval(mode.rawValue) / 1000
        statusController.showFinal(text, duration: duration, deviceID: activeDeviceID) { [weak self] in
            guard let self, case .waitingToPaste(let pendingID, let pendingText) = self.pendingPasteState,
                  pendingID == id
            else { return }
            self.completePendingPaste(text: pendingText)
        }
        sendUIStateForActiveDevice("pending_confirmation", text: text)
    }

    private func enterPausedConfirmation(text: String, peripheralID: UUID?, useCurrentField: Bool = false) {
        // Restored drafts resolve the destination at confirmation, after the user picks a field.
        let target = useCurrentField ? nil : (countdownPasteTarget ?? inputInjector.capturePasteTarget())
        mainInputState = .pausedConfirmation(peripheralID: peripheralID)
        let deviceID = activeDeviceID
        isConfirmationEditing = false
        let id = UUID()
        statusController.setStatus("Awaiting confirmation")
        let overlay = statusController.showConfirmation(
            text,
            deviceID: deviceID,
            shortcuts: confirmationShortcuts(for: peripheralID),
            onSend: { [weak self] useCurrentField in
                self?.sendEditedConfirmation(useCurrentField: useCurrentField)
            },
            onCancel: { [weak self] in
                self?.dismissPendingConfirmation()
            },
            onBeginEditing: { [weak self] in
                self?.handleConfirmationEditingStarted(confirmationID: id)
            }
        )
        pendingPasteState = .paused(id: id, target: target, overlay: overlay, deviceID: deviceID)
        if useCurrentField { overlay.showPasteHere() }
        if let peripheralID {
            ble.stopAudioIn(for: peripheralID)
            sendDisplayState("pending_confirmation", to: peripheralID)
            startShakeConfirmation(for: peripheralID)
        }
    }

    private func handleConfirmationEditingStarted(confirmationID: UUID) {
        guard case .paused(let pendingID, _, _, _) = pendingPasteState,
              pendingID == confirmationID,
              !isConfirmationEditing
        else { return }
        isConfirmationEditing = true
        stopShakeConfirmation()
        refreshConfirmationShortcuts()
    }

    private func confirmationShortcuts(for peripheralID: UUID?) -> ConfirmationShortcuts {
        guard let peripheralID, ble.isConnected(peripheralID),
              let deviceID = ble.deviceID(for: peripheralID),
              let info = firmwareInfoByDeviceID[deviceID]
        else { return .none }
        return ConfirmationShortcuts(
            hardware: info.hardware,
            buttons: info.buttons,
            allowShakeCancel: !isConfirmationEditing
        )
    }

    private func refreshConfirmationShortcuts() {
        guard case .paused(_, _, let overlay, _) = pendingPasteState else { return }
        overlay.updateConfirmationShortcuts(confirmationShortcuts(for: activePeripheralID))
    }

    private func handleDefiniteSegment(_ segment: ASRSegment) {
        guard segment.definite, let deviceID = activeDeviceID else { return }
        let profile = outputProfile(for: deviceID)
        guard shouldUseDefiniteSegments(for: profile) else { return }
        statusController.hideOverlay(deviceID: deviceID)
        showSubtitleText(segment.text, profile: profile, deviceID: deviceID)
    }

    private func handleSubtitleDefiniteSegment(_ segment: ASRSegment, peripheralID: UUID) {
        guard segment.definite, let cycle = activeSubtitleCycle(peripheralID: peripheralID) else { return }
        let profile = outputProfile(for: cycle.deviceID)
        guard shouldUseDefiniteSegments(for: profile) else { return }
        statusController.hideOverlay(deviceID: cycle.deviceID)
        showSubtitleText(segment.text, profile: profile, deviceID: cycle.deviceID, cycle: cycle)
    }

    private func finishSubtitleCycleWithFinalText(peripheralID: UUID, sessionID: UInt32, result: ASRFinalResult) {
        guard let cycle = subtitleCycle(peripheralID: peripheralID, sessionID: sessionID),
              !cycle.finishedFinalText
        else { return }
        cycle.finishedFinalText = true
        let text = result.text
        NSLog("Subtitle final text dev=VS-\(cycle.deviceID ?? "unknown") session=\(sessionID) text_len=\(text.count)")
        var profile = outputProfile(for: cycle.deviceID)
        if result.handledByCloud { profile.transform = .original }
        if !text.trimmingCharacters(in: .whitespacesAndNewlines).isEmpty {
            showSubtitleText(text, profile: profile, deviceID: cycle.deviceID, cycle: cycle) { [weak self] didShowSubtitle in
                guard let self else { return }
                self.finishSubtitleCycle(
                    peripheralID: peripheralID,
                    sessionID: sessionID,
                    hideOverlay: didShowSubtitle &&
                        self.shouldHideOverlayForFinishedSubtitleCycle(
                            peripheralID: peripheralID,
                            sessionID: sessionID
                        )
                )
            }
            return
        }
        finishSubtitleCycle(
            peripheralID: peripheralID,
            sessionID: sessionID,
            hideOverlay: shouldHideOverlayForFinishedSubtitleCycle(peripheralID: peripheralID, sessionID: sessionID)
        )
    }

    private func finishSubtitleCycleWithError(peripheralID: UUID, sessionID: UInt32, message: String) {
        guard let cycle = subtitleCycle(peripheralID: peripheralID, sessionID: sessionID) else { return }
        NSLog("ASR error VS-\(cycle.deviceID ?? "unknown"): \(message)")
        cycle.asr.cancel()
        cycle.debugAudioRecorder.discard()
        cancelSubtitleAudioEndTimeout(cycle)
        clearActiveSubtitleSession(peripheralID: peripheralID, sessionID: sessionID)
        if !hasActiveSubtitleSession(peripheralID: peripheralID) {
            statusController.showError(message, deviceID: cycle.deviceID) { [weak self] in
                guard let self, !self.hasActiveSubtitleSession(peripheralID: peripheralID) else { return }
                self.sendDisplayState("ready", to: peripheralID)
            }
        }
        subtitleCycles.removeValue(forKey: SubtitleCycleKey(peripheralID: peripheralID, sessionID: sessionID))
    }

    private func cancelSubtitleCycle(_ cycle: SubtitleCycle, reason: String) {
        let peripheralID = cycle.peripheralID
        NSLog("Cancel subtitle cycle VS-\(cycle.deviceID ?? "unknown") reason=\(reason)")
        cycle.asr.cancel()
        cycle.debugAudioRecorder.discard()
        cancelSubtitleAudioEndTimeout(cycle)
        clearActiveSubtitleSession(peripheralID: peripheralID, sessionID: cycle.sessionID)
        if !hasActiveSubtitleSession(peripheralID: peripheralID) {
            statusController.hideOverlay(deviceID: cycle.deviceID)
            sendDisplayState("ready", to: peripheralID)
        }
        subtitleCycles.removeValue(
            forKey: SubtitleCycleKey(peripheralID: peripheralID, sessionID: cycle.sessionID)
        )
    }

    private func finishSubtitleCycle(peripheralID: UUID, sessionID: UInt32, hideOverlay: Bool) {
        guard let cycle = subtitleCycle(peripheralID: peripheralID, sessionID: sessionID) else { return }
        NSLog("Subtitle cycle finish dev=VS-\(cycle.deviceID ?? "unknown") session=\(sessionID) hide_overlay=\(hideOverlay) active=\(activeSubtitleSessions[peripheralID].map(String.init) ?? "nil")")
        if hideOverlay {
            statusController.hideOverlay(deviceID: cycle.deviceID)
        }
        clearActiveSubtitleSession(peripheralID: peripheralID, sessionID: sessionID)
        if !hasActiveSubtitleSession(peripheralID: peripheralID) {
            statusController.setStatus("Ready")
            sendDisplayState("ready", to: peripheralID)
        }
        subtitleCycles.removeValue(forKey: SubtitleCycleKey(peripheralID: peripheralID, sessionID: sessionID))
    }

    private func shouldHideOverlayForFinishedSubtitleCycle(peripheralID: UUID, sessionID: UInt32) -> Bool {
        isActiveSubtitleCycle(peripheralID: peripheralID, sessionID: sessionID) ||
            !hasActiveSubtitleSession(peripheralID: peripheralID)
    }

    private func canUpdateOverlayForSubtitleCycle(peripheralID: UUID, sessionID: UInt32) -> Bool {
        activeSubtitleSessions[peripheralID].map { $0 == sessionID } ?? true
    }

    private func shouldSendSubtitlePartialToDevice(_ cycle: SubtitleCycle) -> Bool {
        guard isActiveSubtitleCycle(peripheralID: cycle.peripheralID, sessionID: cycle.sessionID) else {
            return false
        }
        return cycle.sentFinalAudioChunk
    }

    private func subtitleCycle(peripheralID: UUID, sessionID: UInt32) -> SubtitleCycle? {
        subtitleCycles[SubtitleCycleKey(peripheralID: peripheralID, sessionID: sessionID)]
    }

    private func activeSubtitleCycle(peripheralID: UUID) -> SubtitleCycle? {
        guard let sessionID = activeSubtitleSessions[peripheralID] else { return nil }
        return subtitleCycle(peripheralID: peripheralID, sessionID: sessionID)
    }

    private func isActiveSubtitleCycle(peripheralID: UUID, sessionID: UInt32) -> Bool {
        activeSubtitleSessions[peripheralID] == sessionID
    }

    private func hasActiveSubtitleSession(peripheralID: UUID) -> Bool {
        activeSubtitleSessions[peripheralID] != nil
    }

    private func clearActiveSubtitleSession(peripheralID: UUID, sessionID: UInt32) {
        if activeSubtitleSessions[peripheralID] == sessionID {
            activeSubtitleSessions.removeValue(forKey: peripheralID)
        }
    }

    private func cancelSubtitleCycles(peripheralID: UUID, reason: String) {
        NSLog("Cancel subtitle cycles \(peripheralID) reason=\(reason)")
        activeSubtitleSessions.removeValue(forKey: peripheralID)
        let keys = subtitleCycles.keys.filter { $0.peripheralID == peripheralID }
        for key in keys {
            guard let cycle = subtitleCycles[key] else { continue }
            cycle.asr.cancel()
            cycle.debugAudioRecorder.discard()
            cancelSubtitleAudioEndTimeout(cycle)
            subtitleCycles.removeValue(forKey: key)
        }
        statusController.hideOverlay(deviceID: deviceID(for: peripheralID))
        sendDisplayState("ready", to: peripheralID)
    }

    private func showSubtitleText(
        _ text: String,
        profile: OutputProfile,
        deviceID: String?,
        cycle: SubtitleCycle? = nil,
        completion: ((Bool) -> Void)? = nil
    ) {
        guard let deviceID else {
            completion?(false)
            return
        }
        transformText(text, profile: profile) { [weak self] result in
            guard let self else { return }
            if let cycle,
               self.subtitleCycle(peripheralID: cycle.peripheralID, sessionID: cycle.sessionID) !== cycle {
                return
            }
            switch result {
            case .success(let outputText):
                NSLog("Subtitle show text dev=VS-\(deviceID) text_len=\(outputText.count)")
                self.subtitleController.show(
                    text: outputText,
                    deviceID: deviceID,
                    color: self.config.themeColor(for: deviceID)
                )
                completion?(true)
            case .failure(let error):
                self.statusController.showError(error.localizedDescription, deviceID: deviceID)
                completion?(false)
            }
        }
    }

    private func transformText(
        _ text: String,
        profile: OutputProfile,
        completion: @escaping (Result<String, Error>) -> Void
    ) {
        guard profile.transform != .original else {
            completion(.success(text))
            return
        }
        textClient.transform(
            text,
            profile: profile,
            hotwords: config.asrHotwords
        ) { result in
            DispatchQueue.main.async {
                if case .failure(let error) = result, profile.transform == .polish {
                    NSLog("Text polishing failed: \(error.localizedDescription)")
                    completion(.success(text))
                } else {
                    completion(result)
                }
            }
        }
    }

    private func finishWithASRError(_ message: String, partialText: String = "") {
        NSLog("ASR error: \(message)")
        finishRecognitionCycle()
        asr.cancel()
        pendingPasteState = .idle
        debugAudioRecorder.discard()
        if let peripheralID = activePeripheralID, outputProfile(for: activeDeviceID).target == .focusedApp,
           !partialText.trimmingCharacters(in: .whitespacesAndNewlines).isEmpty {
            rememberInput(partialText)
            enterPausedConfirmation(text: partialText, peripheralID: peripheralID)
            return
        }
        isShowingASRError = true
        errorRecoveryToken += 1
        let token = errorRecoveryToken
        let errorPeripheralID = activePeripheralID
        mainInputState = .error(peripheralID: errorPeripheralID)
        sendUIStateForActiveDevice("error", text: message)
        statusController.showError(message, deviceID: activeDeviceID) { [weak self] in
            guard let self, self.errorRecoveryToken == token else { return }
            self.recoverFromASRError(hideOverlay: false)
        }
    }

    private func presentASRUpgradeAlert(url: URL, message: String) {
        statusController.hideOverlay { [weak self] in
            guard let self else { return }
            self.recoverFromASRError(hideOverlay: false)
            NSApp.activate(ignoringOtherApps: true)

            let alert = NSAlert()
            alert.alertStyle = .warning
            alert.messageText = "VoiceStick Cloud needs attention"
            alert.informativeText = message
            alert.addButton(withTitle: "Open")
            alert.addButton(withTitle: "Cancel")
            if alert.runModal() == .alertFirstButtonReturn {
                NSWorkspace.shared.open(url)
            }
        }
    }

    private func recoverFromASRError(hideOverlay: Bool = true) {
        guard isShowingASRError else { return }
        errorRecoveryToken += 1
        isShowingASRError = false
        if hideOverlay {
            statusController.hideOverlay()
        }
        if pairedDeviceIDs.isEmpty {
            statusController.setStatus("Pair a VoiceStick")
        } else {
            statusController.setStatus("Ready")
            sendUIStateForActiveDevice("ready")
            mainInputState = .ready
        }
    }

    private func sendEditedConfirmation(useCurrentField: Bool) {
        guard case .paused(let id, let target, let overlay, _) = pendingPasteState, !isSendingConfirmation
        else { return }
        let selectedApplication = useCurrentField ? inputInjector.frontmostPasteApplication() : nil
        let needsFocusRestoration = overlay.confirmationTookKeyboardFocus
        guard let text = overlay.takeDraftForSending() else { return }
        isSendingConfirmation = true
        let complete: (InputInjector.PasteTarget?) -> Void = { [weak self] destination in
            guard let self, case .paused(let pendingID, _, let overlay, _) = self.pendingPasteState,
                  pendingID == id
            else { return }
            self.isSendingConfirmation = false
            guard let destination,
                  self.inputInjector.paste(
                    text: text, pressEnter: self.config.autoEnter, target: destination
                  )
            else {
                overlay.showPasteHere()
                if let peripheralID = self.activePeripheralID {
                    self.sendDisplayState("pending_confirmation", to: peripheralID)
                    self.startShakeConfirmation(for: peripheralID)
                }
                return
            }
            self.finishPendingPaste(text: text)
        }
        if let selectedApplication {
            // Let the nonactivating panel relinquish keyboard focus before querying the editor.
            DispatchQueue.main.async { [weak self] in
                complete(self?.inputInjector.selectedPasteTarget(in: selectedApplication))
            }
        } else if !useCurrentField, !needsFocusRestoration {
            complete(target?.windowTarget)
        } else if !useCurrentField, let target {
            inputInjector.restoreFocus(to: target, completion: complete)
        } else {
            complete(nil)
        }
    }

    private func completePendingPaste(text: String) {
        let shouldPressEnter = config.autoEnter
        finishPendingPaste(text: text)
        inputInjector.paste(text: text, pressEnter: shouldPressEnter)
    }

    private func finishPendingPaste(text: String) {
        let peripheralID = activePeripheralID
        stopShakeConfirmation()
        rememberInput(text)
        pendingPasteState = .idle
        finishRecognitionCycle()
        statusController.setStatus("Ready")
        mainInputState = .ready
        if let peripheralID {
            restoreVoiceMode(for: peripheralID)
        }
    }

    private func rememberInput(_ text: String) {
        lastRecoverableText = text
        lastRecoverablePeripheralID = activePeripheralID
        statusController.setHasRecoverableInput(true)
    }

    private var isWaitingForFinalText: Bool {
        mainInputState.isFinalizing &&
            sentFinalAudioChunk &&
            asrStarted &&
            pendingPasteState.isIdle &&
            !pastedFinalText
    }

    func restoreLastInputConfirmation() -> Bool {
        restoreLastInputConfirmation(peripheralID: lastRecoverablePeripheralID)
    }

    private func restoreLastInputConfirmation(peripheralID: UUID?) -> Bool {
        guard
            pendingPasteState.isIdle,
            !mainInputState.isBusy,
            !isWaitingForFinalText,
            let text = lastRecoverableText,
            !text.isEmpty
        else {
            return false
        }

        enterPausedConfirmation(text: text, peripheralID: peripheralID, useCurrentField: true)
        return true
    }

    private func handleFrontButtonDuringPendingPaste(peripheralID: UUID) -> Bool {
        if activePeripheralID == peripheralID, !pendingPasteState.isIdle {
            ble.consumeConfirmationPress(from: peripheralID)
        }
        switch pendingPasteState {
        case .idle:
            return false
        case .waitingToPaste(_, let text):
            guard activePeripheralID == peripheralID else { return true }
            enterPausedConfirmation(text: text, peripheralID: peripheralID)
            return true
        case .paused(_, _, let overlay, _):
            guard activePeripheralID == peripheralID else { return true }
            overlay.sendConfirmationFromDevice()
            return true
        }
    }

    private func cancelPendingPaste(peripheralID: UUID) {
        if activeSessionID != nil {
            if activePeripheralID == peripheralID {
                cancelRecognitionInProgress()
            }
            return
        }
        if isWaitingForFinalText || pendingTextTransformID != nil {
            guard activePeripheralID == peripheralID else { return }
            cancelRecognitionInProgress()
            return
        }
        if pendingPasteState.isIdle {
            switch config.secondaryIdleAction {
            case .restoreLastInput:
                _ = restoreLastInputConfirmation(peripheralID: peripheralID)
            case .switchApp:
                switchToNextSavedApp(peripheralID: peripheralID)
            }
            return
        }
        guard activePeripheralID == peripheralID else { return }
        dismissPendingConfirmation()
    }

    private func dismissPendingConfirmation() {
        guard !pendingPasteState.isIdle else { return }
        if case .paused(_, _, let overlay, _) = pendingPasteState {
            let draft = overlay.confirmationDraft
            if !draft.trimmingCharacters(in: .whitespacesAndNewlines).isEmpty {
                rememberInput(draft)
            }
        }
        let peripheralID = activePeripheralID
        stopShakeConfirmation()
        if case .waitingToPaste = pendingPasteState {
            statusController.hideOverlay(deviceID: activeDeviceID)
        }
        pendingPasteState = .idle
        finishRecognitionCycle()
        statusController.setStatus("Ready")
        mainInputState = .ready
        if let peripheralID {
            restoreVoiceMode(for: peripheralID)
        }
    }

    private func cancelRecognitionInProgress() {
        let peripheralID = activePeripheralID
        abortGestureMonitoring(outcome: "voice_cancelled")
        stopShakeConfirmation()
        cancelAudioEndTimeout()
        asr.cancel()
        pendingPasteState = .idle
        finishRecognitionCycle()
        statusController.hideOverlay()
        statusController.setStatus("Ready")
        mainInputState = .ready
        if let peripheralID {
            restoreVoiceMode(for: peripheralID)
        }
    }

    private func handleDisconnectedCaptures() {
        let disconnectedSubtitleKeys = subtitleCycles.keys.filter { !ble.isConnected($0.peripheralID) }
        for key in disconnectedSubtitleKeys {
            guard let cycle = subtitleCycles[key] else { continue }
            cycle.asr.cancel()
            cycle.debugAudioRecorder.discard()
            statusController.hideOverlay(deviceID: cycle.deviceID)
            clearActiveSubtitleSession(peripheralID: key.peripheralID, sessionID: key.sessionID)
            subtitleCycles.removeValue(forKey: key)
        }
        guard let activePeripheralID, !ble.isConnected(activePeripheralID) else { return }
        switch mainInputState {
        case .recording, .finalizing:
            requiresManualConfirmationAfterDisconnect = true
            if !sentFinalAudioChunk {
                NSLog("Device disconnected; finalizing buffered audio for confirmation")
                sendFinalOggChunkIfNeeded(recordingDuration: captureClock?.durationWithoutEnd ?? 0)
            }
        case .pendingConfirmation:
            if case .waitingToPaste(_, let text) = pendingPasteState {
                enterPausedConfirmation(text: text, peripheralID: activePeripheralID)
            }
        case .error:
            recoverFromASRError()
        case .pausedConfirmation, .ready:
            break
        }
    }

    private func finishRecognitionCycle() {
        cancelAudioEndTimeout()
        captureClock = nil
        requiresManualConfirmationAfterDisconnect = false
        pendingTextTransformID = nil
        asrStarted = false
        sentFinalAudioChunk = false
        pastedFinalText = false
        bufferedOggChunks.removeAll(keepingCapacity: true)
        listeningPCMDecoder = nil
        countdownPasteTarget = nil
    }

    private func updateDeviceFirmwareInfo(
        hardware: String?,
        firmwareVersion: String?,
        buttons: [String]?,
        supportsDisplayPowerControl: Bool,
        requiresUpgrade: Bool,
        peripheralID: UUID
    ) {
        guard let deviceID = ble.deviceID(for: peripheralID) else { return }
        var info = firmwareInfoByDeviceID[deviceID] ?? DeviceFirmwareInfo()
        info.requiresInputFirmware = requiresUpgrade
        info.supportsDisplayPowerControl = supportsDisplayPowerControl
        if hardware != nil, firmwareVersion != nil, ble.isConnected(peripheralID) {
            if firmwareReportingPeripherals[deviceID] != peripheralID || info.requiresInputFirmware {
                info.buttons = nil
            }
            firmwareReportingPeripherals[deviceID] = peripheralID
        }
        if let hardware {
            info.hardware = hardware
        }
        if let buttons {
            info.buttons = buttons
        }
        if let firmwareVersion {
            info.currentVersion = firmwareVersion
        }
        firmwareInfoByDeviceID[deviceID] = info
        if let hardware = info.hardware, let url = AppConfig.firmwareManifestURLs[hardware] {
            checkFirmwareFeed(for: hardware, at: url, force: false)
        }
        refreshFirmwareAvailability()
    }

    private func startFirmwareManifestRefreshTimer() {
        firmwareManifestRefreshTimer?.invalidate()
        firmwareManifestRefreshTimer = Timer.scheduledTimer(withTimeInterval: 60 * 60, repeats: true) { [weak self] _ in
            self?.checkFirmwareUpdatesIfNeeded(force: false)
        }
    }

    private func checkFirmwareUpdatesIfNeeded(force: Bool) {
        for (hardware, url) in AppConfig.firmwareManifestURLs {
            checkFirmwareFeed(for: hardware, at: url, force: force)
        }
        refreshFirmwareAvailability()
    }

    private func checkFirmwareFeed(for hardware: String, at url: URL, force: Bool,
                                   completion: FirmwareFeedCompletion? = nil) {
        var feed = firmwareFeeds[hardware] ?? FirmwareFeed()
        if let completion {
            feed.completions.append(completion)
        }
        if feed.isChecking {
            firmwareFeeds[hardware] = feed
            return
        }
        if !force, let lastChecked = feed.lastChecked,
           Date().timeIntervalSince(lastChecked) < firmwareManifestCacheDuration {
            return
        }
        feed.isChecking = true
        feed.errorMessage = nil
        firmwareFeeds[hardware] = feed
        firmwareManifestClient.fetchManifest(at: url, for: hardware) { [weak self] result in
            DispatchQueue.main.async {
                guard let self, var feed = self.firmwareFeeds[hardware] else { return }
                feed.isChecking = false
                let completions = feed.completions
                feed.completions.removeAll()
                switch result {
                case .success(let manifest):
                    feed.manifest = manifest
                    feed.lastChecked = Date()
                case .failure(let error):
                    NSLog("Firmware manifest check failed for \(hardware): \(error.localizedDescription)")
                    feed.errorMessage = error.localizedDescription
                    if case FirmwareManifestClient.FirmwareManifestError.appUpdateRequired = error {
                        feed.manifest = nil
                        feed.lastChecked = nil
                    }
                }
                self.firmwareFeeds[hardware] = feed
                self.refreshFirmwareAvailability()
                completions.forEach { $0(result) }
            }
        }
    }

    private func refreshFirmwareAvailability() {
        for (deviceID, var info) in firmwareInfoByDeviceID {
            let feed = info.hardware.flatMap { firmwareFeeds[$0] }
            info.isChecking = feed?.isChecking ?? false
            info.errorMessage = feed?.errorMessage
            info.latestVersion = nil
            info.updateAvailable = false
            guard let manifest = feed?.manifest, let currentVersion = info.currentVersion else {
                firmwareInfoByDeviceID[deviceID] = info
                continue
            }
            info.latestVersion = manifest.version
            info.updateAvailable = FirmwareVersion.isVersion(currentVersion, olderThan: manifest.version) &&
                (!info.requiresInputFirmware || FirmwareVersion.meetsMinimum(
                    AppConfig.minimumCompatibleFirmwareVersion, current: manifest.version
                ))
            firmwareInfoByDeviceID[deviceID] = info
            NSLog("Firmware availability VS-\(deviceID) hardware=\(manifest.hardware) current=\(currentVersion) latest=\(manifest.version) update=\(info.updateAvailable)")
        }
        statusController.setFirmwareInfo(firmwareInfoByDeviceID)
        onFirmwareAvailabilityChanged?()
        scheduleFirmwareUpdatePrompt()
    }

    private func scheduleFirmwareUpdatePrompt() {
        guard !firmwareUpdatePromptScheduled else { return }
        firmwareUpdatePromptScheduled = true
        // Connection and input callbacks may still be updating the device state.
        DispatchQueue.main.async { [weak self] in
            guard let self else { return }
            self.firmwareUpdatePromptScheduled = false
            self.showFirmwareUpdatePromptIfReady()
        }
    }

    private func showFirmwareUpdatePromptIfReady() {
        guard !mainInputState.isBusy, subtitleCycles.isEmpty, firmwareUpdateWindowState == .closed,
              !isFirmwareRequirementWindowOpen, !isShowingFirmwareUpdatePrompt, NSApp.modalWindow == nil else { return }

        if let onFirmwareRequirement {
            for deviceID in pairedDeviceIDs {
                guard firmwareRequirement(for: deviceID) != nil,
                      let peripheralID = firmwareReportingPeripherals[deviceID],
                      shownFirmwareRequirements.insert(peripheralID).inserted else { continue }
                onFirmwareRequirement(deviceID)
                return
            }
        }

        guard let onFirmwareUpdatePrompt else { return }

        for deviceID in pairedDeviceIDs {
            guard let info = firmwareInfoByDeviceID[deviceID], !info.requiresInputFirmware, info.updateAvailable,
                  !info.isChecking, info.errorMessage == nil,
                  let currentVersion = info.currentVersion, let latestVersion = info.latestVersion,
                  let peripheralID = firmwareReportingPeripherals[deviceID], ble.isConnected(peripheralID),
                  recordFirmwareReminder(for: peripheralID, version: latestVersion) else { continue }

            isShowingFirmwareUpdatePrompt = true
            onFirmwareUpdatePrompt(deviceID, currentVersion, latestVersion)
            isShowingFirmwareUpdatePrompt = false
            scheduleFirmwareUpdatePrompt()
            return
        }
    }

    @discardableResult
    private func recordFirmwareReminder(for peripheralID: UUID, version: String) -> Bool {
        let defaults = UserDefaults.standard
        let key = Self.firmwareReminderHistoryKey
        var history = defaults.dictionary(forKey: key) as? [String: [String]] ?? [:]
        let deviceKey = peripheralID.uuidString
        guard history[deviceKey]?.contains(version) != true else { return false }
        history[deviceKey, default: []].append(version)
        defaults.set(history, forKey: key)
        return true
    }

    private var activeSessionID: UInt32? {
        mainInputState.sessionID
    }

    private var activePeripheralID: UUID? {
        mainInputState.peripheralID
    }

    private func sendUIStateForActiveDevice(_ state: String, text: String = "") {
        sendDisplayState(state, text: text, to: activePeripheralID)
    }

    private var activeDeviceID: String? {
        activePeripheralID.flatMap { ble.deviceID(for: $0) ?? recordingDeviceID }
    }

    private func outputProfile(for deviceID: String?) -> OutputProfile {
        config.outputProfile(for: deviceID)
    }

    private func shouldUseDefiniteSegments(for profile: OutputProfile) -> Bool {
        profile.target == .subtitle && profile.transform != .polish && cloudTextProfile(for: profile) == nil &&
            config.interactionMode == .clickToTalk
    }

    private func cloudTextProfile(for profile: OutputProfile) -> OutputProfile? {
        guard config.asrProvider == .voiceStickCloud, profile.transform != .original else { return nil }
        return profile
    }

    private func deviceID(for peripheralID: UUID) -> String? {
        ble.deviceID(for: peripheralID)
    }
}
