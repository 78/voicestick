import AppKit
import Foundation
import TOMLKit

enum ASRProvider: String, CaseIterable {
    case voiceStickCloud = "voicestick_cloud"
    case openAI = "openai"

    var displayName: String {
        switch self {
        case .voiceStickCloud:
            return "VoiceStick Cloud"
        case .openAI:
            return "OpenAI Realtime"
        }
    }
}

enum InteractionMode: String {
    case holdToTalk = "hold_to_talk"
    case clickToTalk = "click_to_talk"

    var displayName: String {
        switch self {
        case .holdToTalk:
            return "Hold to Talk"
        case .clickToTalk:
            return "Click to Talk"
        }
    }
}

enum ConfirmationMode: Int, CaseIterable {
    case immediate = 0
    case oneSecond = 1000
    case twoSeconds = 2000
    case threeSeconds = 3000
    case fiveSeconds = 5000
    case tenSeconds = 10000
    case fifteenSeconds = 15000
    case manual = -1

    private static let preferenceKey = "confirmationCountdownMs"

    static var preferred: Self {
        get {
            guard let value = UserDefaults.standard.object(forKey: preferenceKey) as? Int else {
                return .oneSecond
            }
            if value == 4000 { return .fiveSeconds }
            return Self(rawValue: value) ?? .oneSecond
        }
        set {
            UserDefaults.standard.set(newValue.rawValue, forKey: preferenceKey)
        }
    }

    var displayName: String {
        switch self {
        case .immediate: return "Send Immediately"
        case .oneSecond: return "1 Second"
        case .manual: return "Manual Confirmation"
        default: return "\(rawValue / 1000) Seconds"
        }
    }
}

enum OverlayThemeColor: String, CaseIterable {
    case white
    case pink
    case green
    case yellow
    case blue
    case purple

    var displayName: String {
        switch self {
        case .white:
            return "White"
        case .pink:
            return "Pink"
        case .green:
            return "Green"
        case .yellow:
            return "Yellow"
        case .blue:
            return "Blue"
        case .purple:
            return "Purple"
        }
    }
}

enum OverlayPosition: String, CaseIterable {
    case center
    case topLeft = "top_left"
    case topRight = "top_right"
    case bottomLeft = "bottom_left"
    case bottomRight = "bottom_right"

    var displayName: String {
        switch self {
        case .center:
            return "Center"
        case .topLeft:
            return "Top Left"
        case .topRight:
            return "Top Right"
        case .bottomLeft:
            return "Bottom Left"
        case .bottomRight:
            return "Bottom Right"
        }
    }
}

enum OutputTarget: String, CaseIterable {
    case focusedApp = "focused_app"
    case subtitle

    var displayName: String {
        switch self {
        case .focusedApp:
            return "Focused App"
        case .subtitle:
            return "Subtitle"
        }
    }
}

enum TextTransform: String, CaseIterable {
    case original
    case polish
    case translate

    var displayName: String {
        switch self {
        case .original:
            return "Original"
        case .polish:
            return "Refine"
        case .translate:
            return "Translate"
        }
    }
}

struct OutputProfile: Equatable {
    var target: OutputTarget
    var transform: TextTransform
    var translationTarget: String

    static let `default` = OutputProfile(
        target: .focusedApp,
        transform: .original,
        translationTarget: "en"
    )

    var usesSubtitleASR: Bool {
        target == .subtitle
    }

    mutating func toggleTranslation() {
        transform = transform == .translate ? .original : .translate
    }
}

struct AutoEnterDelayTier: Equatable {
    /// Upper exclusive bound in seconds; `nil` represents the catch-all (`*`) tier.
    let maxDurationSeconds: Double?
    let delayMs: Int

    static func parseList(_ raw: String) -> [AutoEnterDelayTier] {
        var bounded: [AutoEnterDelayTier] = []
        var fallback: AutoEnterDelayTier?

        for entry in raw.split(separator: ",") {
            let trimmed = entry.trimmingCharacters(in: .whitespacesAndNewlines)
            guard !trimmed.isEmpty else { continue }
            let parts = trimmed.split(separator: ":", maxSplits: 1).map {
                String($0).trimmingCharacters(in: .whitespacesAndNewlines)
            }
            guard parts.count == 2,
                  let rawDelay = Int(parts[1])
            else { continue }
            let clampedDelay = max(0, min(30_000, rawDelay))
            let boundToken = parts[0].lowercased()
            if boundToken == "*" || boundToken == "+" || boundToken == "default" {
                fallback = AutoEnterDelayTier(maxDurationSeconds: nil, delayMs: clampedDelay)
            } else if let maxSeconds = Double(boundToken), maxSeconds > 0, maxSeconds.isFinite {
                bounded.append(AutoEnterDelayTier(maxDurationSeconds: maxSeconds, delayMs: clampedDelay))
            }
        }

        bounded.sort { ($0.maxDurationSeconds ?? .infinity) < ($1.maxDurationSeconds ?? .infinity) }
        if let fallback {
            bounded.append(fallback)
        }
        return bounded
    }
}

struct ExternalInputConfig: Equatable {
    var enabled: Bool
    var primaryShortcut: String
    var interactionMode: InteractionMode
    var triggerMode: ExternalInputTriggerMode
    var secondarySingleClickShortcut: String
    var secondaryDoubleClickShortcut: String
    var secondaryDoubleClickMs: Int
    var virtualAudioDevice: String
    var audioGain: Double
    var stopDelayMs: Int
    var autoEnter: Bool
    var autoEnterDelayMs: Int
    var autoEnterDelayTiers: String

    static let `default` = ExternalInputConfig(
        enabled: false,
        primaryShortcut: "right_option",
        interactionMode: .clickToTalk,
        triggerMode: .tap,
        secondarySingleClickShortcut: "return",
        secondaryDoubleClickShortcut: "escape",
        secondaryDoubleClickMs: 280,
        virtualAudioDevice: "BlackHole 2ch",
        audioGain: 1.0,
        stopDelayMs: 180,
        autoEnter: false,
        autoEnterDelayMs: 1500,
        autoEnterDelayTiers: ""
    )

    var parsedPrimaryShortcut: ShortcutSpec? {
        ShortcutSpec.parse(primaryShortcut)
    }

    var parsedSecondarySingleClickShortcut: ShortcutSpec? {
        ShortcutSpec.parse(secondarySingleClickShortcut)
    }

    var parsedSecondaryDoubleClickShortcut: ShortcutSpec? {
        ShortcutSpec.parse(secondaryDoubleClickShortcut)
    }

    var resolvedAutoEnterShortcut: ShortcutSpec {
        parsedSecondarySingleClickShortcut ?? ShortcutSpec(rawValue: "return", kind: .key(keyCode: 0x24, modifiers: []))
    }

    var parsedAutoEnterDelayTiers: [AutoEnterDelayTier] {
        AutoEnterDelayTier.parseList(autoEnterDelayTiers)
    }

    func resolvedAutoEnterDelayMs(forUtteranceDuration durationSeconds: TimeInterval) -> Int {
        let tiers = parsedAutoEnterDelayTiers
        guard !tiers.isEmpty else { return autoEnterDelayMs }
        let duration = max(0, durationSeconds)
        for tier in tiers {
            if let maxSeconds = tier.maxDurationSeconds {
                if duration < maxSeconds {
                    return tier.delayMs
                }
            } else {
                return tier.delayMs
            }
        }
        return autoEnterDelayMs
    }

    var routesVirtualAudio: Bool {
        !virtualAudioDevice.trimmingCharacters(in: .whitespacesAndNewlines).isEmpty
    }
}

struct AppConfig {
    static let openAIBaseURL = "https://api.openai.com/v1"

    var asrProvider: ASRProvider
    var voiceStickAPIKey: String
    var voiceStickCloudURL: String
    private var legacyVolcengineAPIKey: String
    var openAIAPIKey: String
    var llmBaseURL: String
    var llmAPIKey: String
    var llmModel: String
    var interactionMode: InteractionMode
    var resourceID: String
    var asrHotwords: [String]
    var pairedDeviceIDs: [String]
    var deviceThemeColors: [String: OverlayThemeColor]
    var deviceOverlayPositions: [String: OverlayPosition]
    var defaultOutputProfile: OutputProfile
    var deviceOutputProfiles: [String: OutputProfile]
    var externalInput: ExternalInputConfig
    var autoEnter: Bool
    var debugAudioCache: Bool
    var debugAudioDirectory: URL

    static var configDirectory: URL {
        FileManager.default
            .homeDirectoryForCurrentUser
            .appendingPathComponent("Library/Application Support/VoiceStick", isDirectory: true)
    }

    static var configURL: URL {
        configDirectory.appendingPathComponent("config.toml")
    }

    static var defaultDebugAudioDirectory: URL {
        configDirectory.appendingPathComponent("DebugAudio", isDirectory: true)
    }

    static let supportedResourceIDs = [
        "volc.seedasr.sauc.duration",
        "volc.seedasr.sauc.concurrent",
        "volc.bigasr.sauc.duration",
        "volc.bigasr.sauc.concurrent"
    ]

    static let defaultVoiceStickCloudURL = "wss://api.xiaozhi.me/voicestick/asr/"
    static let websiteURL = URL(string: "https://78.github.io/voicestick/")!
    static let gamesURL = URL(string: "https://78.github.io/voicestick-games/")!
    static let firmwareManifestURLs: [String: URL] = {
        let base = websiteURL.appendingPathComponent("firmwares", isDirectory: true)
        return [
            "stick_s3": base.appendingPathComponent("m5stack_stick_s3/latest/manifest.json"),
            "voicestick_c3": base.appendingPathComponent("voicestick_c3/latest/manifest.json"),
            "voicestick_sf32": base.appendingPathComponent("voicestick_sf32/latest/manifest.json"),
            "magiclick_2p5": base.appendingPathComponent("magiclick_2p5/latest/manifest.json")
        ]
    }()
    static let minimumCompatibleFirmwareVersion = "0.5.0"

    static var configExists: Bool {
        FileManager.default.fileExists(atPath: configURL.path)
    }

    subscript(apiKey provider: ASRProvider) -> String {
        get {
            switch provider {
            case .voiceStickCloud: return voiceStickAPIKey
            case .openAI: return openAIAPIKey
            }
        }
        set {
            switch provider {
            case .voiceStickCloud: voiceStickAPIKey = newValue
            case .openAI: openAIAPIKey = newValue
            }
        }
    }

    static var defaults: AppConfig {
        AppConfig(
            asrProvider: .voiceStickCloud,
            voiceStickAPIKey: "",
            voiceStickCloudURL: defaultVoiceStickCloudURL,
            legacyVolcengineAPIKey: "",
            openAIAPIKey: "",
            llmBaseURL: openAIBaseURL,
            llmAPIKey: "",
            llmModel: "gpt-5.5",
            interactionMode: .holdToTalk,
            resourceID: supportedResourceIDs[0],
            asrHotwords: [],
            pairedDeviceIDs: [],
            deviceThemeColors: [:],
            deviceOverlayPositions: [:],
            defaultOutputProfile: .default,
            deviceOutputProfiles: [:],
            externalInput: .default,
            autoEnter: true,
            debugAudioCache: false,
            debugAudioDirectory: defaultDebugAudioDirectory
        )
    }

    static func load(from url: URL = configURL) -> AppConfig {
        let defaults = Self.defaults

        guard let text = try? String(contentsOf: url) else {
            return defaults
        }

        guard let file = try? TOMLDecoder().decode(ConfigFile.self, from: TOMLTable(string: text)) else {
            return loadLegacy(text: text, defaults: defaults)
        }

        return AppConfig(
            asrProvider: asrProviderValue(file.asr_provider, default: defaults.asrProvider),
            voiceStickAPIKey: file.voicestick_api_key ?? defaults.voiceStickAPIKey,
            voiceStickCloudURL: file.voicestick_cloud_url ?? defaults.voiceStickCloudURL,
            legacyVolcengineAPIKey: file.volcengine_api_key ?? file.api_key ?? "",
            openAIAPIKey: file.openai_api_key ?? defaults.openAIAPIKey,
            llmBaseURL: file.llm_base_url ?? defaults.llmBaseURL,
            llmAPIKey: file.llm_api_key ?? defaults.llmAPIKey,
            llmModel: file.llm_model ?? defaults.llmModel,
            interactionMode: interactionModeValue(file.interaction_mode, default: defaults.interactionMode),
            resourceID: resourceIDValue(file.resource_id, default: defaults.resourceID),
            asrHotwords: hotwordList(file.asr_hotwords ?? ""),
            pairedDeviceIDs: deviceIDList(file.paired_device_ids ?? ""),
            deviceThemeColors: deviceThemeColorMap(file.device_theme_colors ?? ""),
            deviceOverlayPositions: deviceOverlayPositionMap(file.device_overlay_positions ?? ""),
            defaultOutputProfile: outputProfile(
                target: file.output?.target ?? file.output_target,
                transform: file.output?.transform ?? file.text_transform,
                translationTarget: file.output?.translation_target ?? file.translation_target,
                default: defaults.defaultOutputProfile
            ),
            deviceOutputProfiles: deviceOutputProfileMap(
                file.device,
                defaultProfile: outputProfile(
                    target: file.output?.target ?? file.output_target,
                    transform: file.output?.transform ?? file.text_transform,
                    translationTarget: file.output?.translation_target ?? file.translation_target,
                    default: defaults.defaultOutputProfile
                )
            ),
            externalInput: externalInputConfig(
                file.external_input,
                default: defaults.externalInput
            ),
            autoEnter: file.auto_enter ?? defaults.autoEnter,
            debugAudioCache: file.debug_audio_cache ?? defaults.debugAudioCache,
            debugAudioDirectory: directoryValue(file.debug_audio_dir, default: defaults.debugAudioDirectory)
        )
    }

    func save(to url: URL = configURL) throws {
        try FileManager.default.createDirectory(at: url.deletingLastPathComponent(), withIntermediateDirectories: true)
        // Retain credentials in existing files for users who return to an older build.
        let legacyKeyLine = legacyVolcengineAPIKey.isEmpty
            ? ""
            : "volcengine_api_key = \"\(legacyVolcengineAPIKey.tomlEscaped)\"\n"
        let text = """
        asr_provider = "\(asrProvider.rawValue)"
        voicestick_api_key = "\(voiceStickAPIKey.tomlEscaped)"
        voicestick_cloud_url = "\(voiceStickCloudURL.tomlEscaped)"
        \(legacyKeyLine)openai_api_key = "\(openAIAPIKey.tomlEscaped)"
        llm_base_url = "\(llmBaseURL.tomlEscaped)"
        llm_api_key = "\(llmAPIKey.tomlEscaped)"
        llm_model = "\(llmModel.tomlEscaped)"
        interaction_mode = "\(interactionMode.rawValue)"
        resource_id = "\(resourceID.tomlEscaped)"
        asr_hotwords = "\(asrHotwords.joined(separator: ",").tomlEscaped)"
        paired_device_ids = "\(pairedDeviceIDs.joined(separator: ",").tomlEscaped)"
        device_theme_colors = "\(deviceThemeColorText.tomlEscaped)"
        device_overlay_positions = "\(deviceOverlayPositionText.tomlEscaped)"
        auto_enter = \(autoEnter.tomlValue)
        debug_audio_cache = \(debugAudioCache.tomlValue)
        debug_audio_dir = "\(debugAudioDirectory.path.tomlEscaped)"

        [output]
        target = "\(defaultOutputProfile.target.rawValue)"
        transform = "\(defaultOutputProfile.transform.rawValue)"
        translation_target = "\(defaultOutputProfile.translationTarget.tomlEscaped)"

        [external_input]
        enabled = \(externalInput.enabled.tomlValue)
        primary_shortcut = "\(externalInput.primaryShortcut.tomlEscaped)"
        interaction_mode = "\(externalInput.interactionMode.rawValue)"
        trigger_mode = "\(externalInput.triggerMode.rawValue)"
        secondary_single_click_shortcut = "\(externalInput.secondarySingleClickShortcut.tomlEscaped)"
        secondary_double_click_shortcut = "\(externalInput.secondaryDoubleClickShortcut.tomlEscaped)"
        secondary_double_click_ms = \(externalInput.secondaryDoubleClickMs)
        virtual_audio_device = "\(externalInput.virtualAudioDevice.tomlEscaped)"
        audio_gain = \(externalInput.audioGain)
        stop_delay_ms = \(externalInput.stopDelayMs)
        auto_enter = \(externalInput.autoEnter.tomlValue)
        auto_enter_delay_ms = \(externalInput.autoEnterDelayMs)
        auto_enter_delay_tiers = "\(externalInput.autoEnterDelayTiers.tomlEscaped)"
        """
        let deviceText = deviceOutputProfileText
        let separator = deviceText.isEmpty ? "" : "\n"
        try (text + separator + deviceText + "\n").write(to: url, atomically: true, encoding: .utf8)
    }

    private static func loadLegacy(text: String, defaults: AppConfig) -> AppConfig {
        var values: [String: String] = [:]
        for rawLine in text.split(separator: "\n") {
            let line = rawLine.trimmingCharacters(in: .whitespaces)
            guard !line.isEmpty, !line.hasPrefix("#") else { continue }
            let parts = line.split(separator: "=", maxSplits: 1).map(String.init)
            guard parts.count == 2 else { continue }
            values[parts[0].trimmingCharacters(in: .whitespaces)] =
                parts[1].trimmingCharacters(in: .whitespaces).trimmingCharacters(in: CharacterSet(charactersIn: "\""))
        }

        return AppConfig(
            asrProvider: asrProviderValue(values["asr_provider"], default: defaults.asrProvider),
            voiceStickAPIKey: values["voicestick_api_key"] ?? defaults.voiceStickAPIKey,
            voiceStickCloudURL: values["voicestick_cloud_url"] ?? defaults.voiceStickCloudURL,
            legacyVolcengineAPIKey: values["volcengine_api_key"] ?? values["api_key"] ?? "",
            openAIAPIKey: values["openai_api_key"] ?? defaults.openAIAPIKey,
            llmBaseURL: values["llm_base_url"] ?? defaults.llmBaseURL,
            llmAPIKey: values["llm_api_key"] ?? defaults.llmAPIKey,
            llmModel: values["llm_model"] ?? defaults.llmModel,
            interactionMode: interactionModeValue(values["interaction_mode"], default: defaults.interactionMode),
            resourceID: resourceIDValue(values["resource_id"], default: defaults.resourceID),
            asrHotwords: hotwordList(values["asr_hotwords"] ?? ""),
            pairedDeviceIDs: deviceIDList(values["paired_device_ids"] ?? ""),
            deviceThemeColors: deviceThemeColorMap(values["device_theme_colors"] ?? ""),
            deviceOverlayPositions: deviceOverlayPositionMap(values["device_overlay_positions"] ?? ""),
            defaultOutputProfile: outputProfile(
                target: values["output_target"],
                transform: values["text_transform"],
                translationTarget: values["translation_target"],
                default: defaults.defaultOutputProfile
            ),
            deviceOutputProfiles: [:],
            externalInput: defaults.externalInput,
            autoEnter: boolValue(values["auto_enter"], default: defaults.autoEnter),
            debugAudioCache: boolValue(values["debug_audio_cache"], default: defaults.debugAudioCache),
            debugAudioDirectory: directoryValue(values["debug_audio_dir"], default: defaults.debugAudioDirectory)
        )
    }

    static func openConfigDirectory() {
        try? FileManager.default.createDirectory(at: configDirectory, withIntermediateDirectories: true)
        NSWorkspace.shared.open(configDirectory)
    }

    static func openDebugAudioDirectory(_ directory: URL = defaultDebugAudioDirectory) {
        try? FileManager.default.createDirectory(at: directory, withIntermediateDirectories: true)
        NSWorkspace.shared.open(directory)
    }

    private static func boolValue(_ text: String?, default defaultValue: Bool) -> Bool {
        guard let text else { return defaultValue }
        switch text.lowercased() {
        case "true", "yes", "1", "on":
            return true
        case "false", "no", "0", "off":
            return false
        default:
            return defaultValue
        }
    }

    private static func directoryValue(_ text: String?, default defaultValue: URL) -> URL {
        guard let text, !text.isEmpty else { return defaultValue }
        let expanded = (text as NSString).expandingTildeInPath
        return URL(fileURLWithPath: expanded, isDirectory: true)
    }

    private static func asrProviderValue(_ text: String?, default defaultValue: ASRProvider) -> ASRProvider {
        guard let text, let provider = ASRProvider(rawValue: text) else { return defaultValue }
        return provider
    }

    private static func interactionModeValue(_ text: String?, default defaultValue: InteractionMode) -> InteractionMode {
        guard let text, let mode = InteractionMode(rawValue: text) else { return defaultValue }
        return mode
    }

    private static func externalInputTriggerModeValue(
        _ text: String?,
        default defaultValue: ExternalInputTriggerMode
    ) -> ExternalInputTriggerMode {
        guard let text, let mode = ExternalInputTriggerMode(rawValue: text.lowercased()) else { return defaultValue }
        return mode
    }

    private static func externalInputConfig(
        _ file: ExternalInputConfigFile?,
        default defaultValue: ExternalInputConfig
    ) -> ExternalInputConfig {
        guard let file else { return defaultValue }
        let doubleClickMs = max(100, min(1_000, file.secondary_double_click_ms ?? defaultValue.secondaryDoubleClickMs))
        let gain = max(0.0, min(8.0, file.audio_gain ?? defaultValue.audioGain))
        let stopDelayMs = max(0, min(2_000, file.stop_delay_ms ?? defaultValue.stopDelayMs))
        let autoEnterDelayMs = max(0, min(30_000, file.auto_enter_delay_ms ?? defaultValue.autoEnterDelayMs))
        return ExternalInputConfig(
            enabled: file.enabled ?? defaultValue.enabled,
            primaryShortcut: file.primary_shortcut ?? defaultValue.primaryShortcut,
            interactionMode: interactionModeValue(file.interaction_mode, default: defaultValue.interactionMode),
            triggerMode: externalInputTriggerModeValue(file.trigger_mode, default: defaultValue.triggerMode),
            secondarySingleClickShortcut: file.secondary_single_click_shortcut ?? defaultValue.secondarySingleClickShortcut,
            secondaryDoubleClickShortcut: file.secondary_double_click_shortcut ?? defaultValue.secondaryDoubleClickShortcut,
            secondaryDoubleClickMs: doubleClickMs,
            virtualAudioDevice: file.virtual_audio_device ?? defaultValue.virtualAudioDevice,
            audioGain: gain,
            stopDelayMs: stopDelayMs,
            autoEnter: file.auto_enter ?? defaultValue.autoEnter,
            autoEnterDelayMs: autoEnterDelayMs,
            autoEnterDelayTiers: file.auto_enter_delay_tiers ?? defaultValue.autoEnterDelayTiers
        )
    }

    private static func outputTargetValue(_ text: String?, default defaultValue: OutputTarget) -> OutputTarget {
        guard let text, let target = OutputTarget(rawValue: text) else { return defaultValue }
        return target
    }

    private static func textTransformValue(_ text: String?, default defaultValue: TextTransform) -> TextTransform {
        guard let text, let transform = TextTransform(rawValue: text) else { return defaultValue }
        return transform
    }

    private static func outputProfile(
        target: String?,
        transform: String?,
        translationTarget: String?,
        default defaultValue: OutputProfile
    ) -> OutputProfile {
        OutputProfile(
            target: outputTargetValue(target, default: defaultValue.target),
            transform: textTransformValue(transform, default: defaultValue.transform),
            translationTarget: (translationTarget?.trimmingCharacters(in: .whitespacesAndNewlines)).flatMap {
                $0.isEmpty ? nil : $0
            } ?? defaultValue.translationTarget
        )
    }

    private static func resourceIDValue(_ text: String?, default defaultValue: String) -> String {
        guard let text, supportedResourceIDs.contains(text) else { return defaultValue }
        return text
    }

    static func normalizedDeviceID(_ text: String) -> String {
        let upper = text.trimmingCharacters(in: .whitespacesAndNewlines).uppercased()
        if upper.hasPrefix("VS-") {
            return String(upper.dropFirst(3).prefix(4))
        }
        return String(upper.prefix(4))
    }

    static func deviceIDList(_ text: String) -> [String] {
        text.split(separator: ",")
            .map { normalizedDeviceID(String($0)) }
            .filter { $0.count == 4 && $0.allSatisfy(\.isHexDigit) }
            .reduce(into: []) { ids, id in
                if !ids.contains(id) {
                    ids.append(id)
                }
            }
    }

    static func hotwordList(_ text: String) -> [String] {
        text.split { character in
            character == "," || character == "\n" || character == "\r"
        }
            .map { String($0).trimmingCharacters(in: .whitespacesAndNewlines) }
            .filter { !$0.isEmpty }
            .reduce(into: []) { hotwords, hotword in
                if !hotwords.contains(hotword) {
                    hotwords.append(hotword)
                }
            }
    }

    static func deviceThemeColorMap(_ text: String) -> [String: OverlayThemeColor] {
        text.split(separator: ",").reduce(into: [:]) { colorsByDeviceID, rawPair in
            let parts = rawPair.split(separator: ":", maxSplits: 1).map(String.init)
            guard parts.count == 2 else { return }
            let deviceID = normalizedDeviceID(parts[0])
            let colorName = parts[1].trimmingCharacters(in: .whitespacesAndNewlines).lowercased()
            guard deviceID.count == 4,
                  deviceID.allSatisfy(\.isHexDigit),
                  let color = OverlayThemeColor(rawValue: colorName) else { return }
            colorsByDeviceID[deviceID] = color
        }
    }

    func themeColor(for deviceID: String?) -> OverlayThemeColor {
        guard let deviceID else { return .white }
        return deviceThemeColors[Self.normalizedDeviceID(deviceID)] ?? .white
    }

    static func deviceOverlayPositionMap(_ text: String) -> [String: OverlayPosition] {
        text.split(separator: ",").reduce(into: [:]) { positionsByDeviceID, rawPair in
            let parts = rawPair.split(separator: ":", maxSplits: 1).map(String.init)
            guard parts.count == 2 else { return }
            let deviceID = normalizedDeviceID(parts[0])
            let positionName = parts[1].trimmingCharacters(in: .whitespacesAndNewlines).lowercased()
            guard deviceID.count == 4,
                  deviceID.allSatisfy(\.isHexDigit),
                  let position = OverlayPosition(rawValue: positionName) else { return }
            positionsByDeviceID[deviceID] = position
        }
    }

    func overlayPosition(for deviceID: String?) -> OverlayPosition {
        guard let deviceID else { return .center }
        return deviceOverlayPositions[Self.normalizedDeviceID(deviceID)] ?? .center
    }

    func outputProfile(for deviceID: String?) -> OutputProfile {
        guard let deviceID, let deviceProfile = deviceOutputProfiles[Self.normalizedDeviceID(deviceID)] else {
            return defaultOutputProfile
        }
        return OutputProfile(
            target: defaultOutputProfile.target,
            transform: deviceProfile.transform,
            translationTarget: deviceProfile.translationTarget
        )
    }

    mutating func setDeviceOutputProfile(_ profile: OutputProfile, for deviceID: String) {
        let storedProfile = OutputProfile(
            target: defaultOutputProfile.target,
            transform: profile.transform,
            translationTarget: profile.translationTarget
        )
        deviceOutputProfiles[Self.normalizedDeviceID(deviceID)] = storedProfile == defaultOutputProfile ? nil : storedProfile
    }

    private static func deviceOutputProfileMap(
        _ devices: [String: DeviceConfigFile]?,
        defaultProfile: OutputProfile
    ) -> [String: OutputProfile] {
        guard let devices else { return [:] }
        return devices.reduce(into: [:]) { profiles, pair in
            let deviceID = normalizedDeviceID(pair.key)
            guard deviceID.count == 4, deviceID.allSatisfy(\.isHexDigit), let output = pair.value.output else {
                return
            }
            profiles[deviceID] = outputProfile(
                target: nil,
                transform: output.transform,
                translationTarget: output.translation_target,
                default: defaultProfile
            )
        }
    }

    private var deviceThemeColorText: String {
        deviceThemeColors
            .filter { pairedDeviceIDs.contains($0.key) && $0.value != .white }
            .sorted { $0.key < $1.key }
            .map { "\($0.key):\($0.value.rawValue)" }
            .joined(separator: ",")
    }

    private var deviceOverlayPositionText: String {
        deviceOverlayPositions
            .filter { pairedDeviceIDs.contains($0.key) && $0.value != .center }
            .sorted { $0.key < $1.key }
            .map { "\($0.key):\($0.value.rawValue)" }
            .joined(separator: ",")
    }

    private var deviceOutputProfileText: String {
        deviceOutputProfiles
            .filter { pairedDeviceIDs.contains($0.key) && $0.value != defaultOutputProfile }
            .sorted { $0.key < $1.key }
            .map { deviceID, profile in
                """

                [device.\(deviceID).output]
                transform = "\(profile.transform.rawValue)"
                translation_target = "\(profile.translationTarget.tomlEscaped)"
                """
            }
            .joined(separator: "\n")
    }
}

private struct ConfigFile: Decodable {
    var asr_provider: String?
    var voicestick_api_key: String?
    var voicestick_cloud_url: String?
    var volcengine_api_key: String?
    var openai_api_key: String?
    var api_key: String?
    var llm_base_url: String?
    var llm_api_key: String?
    var llm_model: String?
    var interaction_mode: String?
    var output_target: String?
    var text_transform: String?
    var translation_target: String?
    var resource_id: String?
    var asr_hotwords: String?
    var paired_device_ids: String?
    var device_theme_colors: String?
    var device_overlay_positions: String?
    var auto_enter: Bool?
    var debug_audio_cache: Bool?
    var debug_audio_dir: String?
    var output: OutputConfigFile?
    var external_input: ExternalInputConfigFile?
    var device: [String: DeviceConfigFile]?
}

private struct ExternalInputConfigFile: Decodable {
    var enabled: Bool?
    var primary_shortcut: String?
    var interaction_mode: String?
    var trigger_mode: String?
    var secondary_single_click_shortcut: String?
    var secondary_double_click_shortcut: String?
    var secondary_double_click_ms: Int?
    var virtual_audio_device: String?
    var audio_gain: Double?
    var stop_delay_ms: Int?
    var auto_enter: Bool?
    var auto_enter_delay_ms: Int?
    var auto_enter_delay_tiers: String?
}

private struct OutputConfigFile: Decodable {
    var target: String?
    var transform: String?
    var translation_target: String?
}

private struct DeviceConfigFile: Decodable {
    var output: OutputConfigFile?
}

private extension Bool {
    var tomlValue: String { self ? "true" : "false" }
}

private extension String {
    var tomlEscaped: String {
        replacingOccurrences(of: "\\", with: "\\\\")
            .replacingOccurrences(of: "\"", with: "\\\"")
    }
}
