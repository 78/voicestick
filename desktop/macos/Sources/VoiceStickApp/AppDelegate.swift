import AppKit
import Sparkle

final class AppDelegate: NSObject, NSApplicationDelegate, SPUStandardUserDriverDelegate {
    private var statusController: StatusController?
    private var coordinator: VoiceStickCoordinator?
    private var settingsWindowController: SettingsWindowController?
    private var pairDeviceWindowController: PairDeviceWindowController?
    private var onboardingWindowController: OnboardingWindowController?
    private var firmwareUpdateWindowController: FirmwareUpdateWindowController?
    private var firmwareRequirementWindowController: FirmwareRequirementWindowController?
    private var updaterController: SPUStandardUpdaterController?
    private var dockIconWindowIDs = Set<ObjectIdentifier>()
    private var config = AppConfig.defaults

    func applicationDidFinishLaunching(_ notification: Notification) {
        configureMainMenu()
        configureApplicationIcon()
        if AppConfig.configExists {
            startApp(config: AppConfig.load())
        } else {
            showOnboarding()
        }
    }

    private func configureMainMenu() {
        let mainMenu = NSMenu()
        let appItem = NSMenuItem()
        mainMenu.addItem(appItem)

        let appMenu = NSMenu()
        appMenu.addItem(withTitle: "Quit VoiceStick", action: #selector(NSApplication.terminate(_:)), keyEquivalent: "q")
        appItem.submenu = appMenu

        let editItem = NSMenuItem()
        mainMenu.addItem(editItem)

        let editMenu = NSMenu(title: "Edit")
        editMenu.addItem(withTitle: "Undo", action: Selector(("undo:")), keyEquivalent: "z")
        editMenu.addItem(withTitle: "Redo", action: Selector(("redo:")), keyEquivalent: "Z")
        editMenu.addItem(NSMenuItem.separator())
        editMenu.addItem(withTitle: "Cut", action: #selector(NSText.cut(_:)), keyEquivalent: "x")
        editMenu.addItem(withTitle: "Copy", action: #selector(NSText.copy(_:)), keyEquivalent: "c")
        editMenu.addItem(withTitle: "Paste", action: #selector(NSText.paste(_:)), keyEquivalent: "v")
        editMenu.addItem(withTitle: "Select All", action: #selector(NSText.selectAll(_:)), keyEquivalent: "a")
        editItem.submenu = editMenu

        NSApp.mainMenu = mainMenu
    }

    private func startApp(config: AppConfig) {
        self.config = config
        let statusController = StatusController(
            pairedDeviceIDs: config.pairedDeviceIDs,
            deviceThemeColors: config.deviceThemeColors,
            deviceOverlayPositions: config.deviceOverlayPositions,
            interactionMode: config.interactionMode,
            secondaryIdleAction: config.secondaryIdleAction,
            voiceGestureMenu: config.voiceGestureMenu,
            gestureDebugLog: config.gestureDebugLog,
            autoEnter: config.autoEnter,
            deviceScreenOffIDs: config.deviceScreenOffIDs,
            defaultOutputProfile: config.defaultOutputProfile,
            deviceOutputProfiles: config.deviceOutputProfiles
        )
        let coordinator = VoiceStickCoordinator(config: config, statusController: statusController)

        self.statusController = statusController
        self.coordinator = coordinator

        statusController.onQuit = { NSApp.terminate(nil) }
        statusController.onOpenSettings = { [weak self] in
            let controller = self?.settingsWindowController ?? SettingsWindowController()
            self?.settingsWindowController = controller
            controller.onConfigChanged = { [weak self] config in
                self?.config = config
                self?.statusController?.setPairedDeviceIDs(config.pairedDeviceIDs)
                self?.statusController?.setDeviceThemeColors(config.deviceThemeColors)
                self?.statusController?.setDeviceOverlayPositions(config.deviceOverlayPositions)
                self?.statusController?.setInputOptions(
                    interactionMode: config.interactionMode,
                    autoEnter: config.autoEnter
                )
                self?.statusController?.setSecondaryIdleAction(config.secondaryIdleAction)
                self?.statusController?.setGestureOptions(
                    enabled: config.voiceGestureMenu,
                    debugLog: config.gestureDebugLog
                )
                self?.statusController?.setDeviceScreenOffIDs(config.deviceScreenOffIDs)
                self?.statusController?.setDefaultOutputProfile(config.defaultOutputProfile)
                self?.statusController?.setDeviceOutputProfiles(config.deviceOutputProfiles)
                self?.coordinator?.updateConfig(config)
            }
            self?.showDockIconWhileWindowVisible(controller)
            controller.show()
        }
        statusController.onPairDevice = { [weak self] in
            self?.showPairDeviceWindow()
        }
        statusController.onForgetDevice = { [weak self] deviceID in
            self?.forgetDevice(deviceID)
        }
        statusController.onCheckFirmwareDevice = { [weak self] deviceID in
            self?.checkFirmwareUpdates(for: deviceID)
        }
        statusController.onUpdateFirmwareDevice = { [weak self] deviceID in
            self?.updateFirmwareFromLatest(for: deviceID)
        }
        coordinator.onFirmwareUpdatePrompt = { [weak self] deviceID, currentVersion, latestVersion in
            self?.showFirmwareUpdatePrompt(
                deviceID: deviceID,
                currentVersion: currentVersion,
                latestVersion: latestVersion,
                isBelowMinimum: false
            )
        }
        coordinator.onFirmwareRequirement = { [weak self] deviceID in
            self?.showFirmwareRequirement(for: deviceID)
        }
        coordinator.onFirmwareAvailabilityChanged = { [weak self] in
            self?.refreshFirmwareRequirement()
        }
        statusController.onRestoreLastInput = { [weak self] in
            self?.coordinator?.restoreLastInputConfirmation() ?? false
        }
        statusController.onSetInteractionMode = { [weak self] mode in
            self?.updateInputOptions(interactionMode: mode, autoEnter: nil)
        }
        statusController.onSetSecondaryIdleAction = { [weak self] action in
            self?.updateSecondaryIdleAction(action)
        }
        statusController.onSetVoiceGestureMenu = { [weak self] enabled in
            self?.updateGestureOptions(enabled: enabled, debugLog: nil)
        }
        statusController.onSetGestureDebugLog = { [weak self] debugLog in
            self?.updateGestureOptions(enabled: nil, debugLog: debugLog)
        }
        statusController.onRemoveSavedApp = { [weak self] bundleID in
            self?.coordinator?.appSwitcher.removeTarget(bundleIdentifier: bundleID)
        }
        statusController.onClearSavedApps = { [weak self] in
            self?.coordinator?.appSwitcher.clearAllTargets()
        }
        statusController.onSetAutoEnter = { [weak self] autoEnter in
            self?.updateInputOptions(interactionMode: nil, autoEnter: autoEnter)
        }
        statusController.onSetDeviceScreenOff = { [weak self] deviceID, screenOff in
            self?.updateDeviceScreenOff(deviceID: deviceID, screenOff: screenOff)
        }
        statusController.onSetDefaultOutputProfile = { [weak self] profile in
            self?.updateDefaultOutputProfile(profile)
        }
        statusController.onSetDeviceOutputProfile = { [weak self] deviceID, profile in
            self?.updateDeviceOutputProfile(deviceID: deviceID, profile: profile)
        }
        coordinator.onToggleTranslationMode = { [weak self] deviceID in
            guard let self else { return }
            var profile = self.config.outputProfile(for: deviceID)
            profile.toggleTranslation()
            self.updateDeviceOutputProfile(deviceID: deviceID, profile: profile, announceMode: true)
        }
        statusController.onSetDeviceThemeColor = { [weak self] deviceID, color in
            self?.updateDeviceThemeColor(deviceID: deviceID, color: color)
        }
        statusController.onSetDeviceOverlayPosition = { [weak self] deviceID, position in
            self?.updateDeviceOverlayPosition(deviceID: deviceID, position: position)
        }
        if Self.hasSparklePublicKey {
            let updaterController = SPUStandardUpdaterController(
                startingUpdater: true,
                updaterDelegate: nil,
                userDriverDelegate: self
            )
            self.updaterController = updaterController
            statusController.onCheckForUpdates = {
                NSApp.activate(ignoringOtherApps: true)
                updaterController.checkForUpdates(nil)
            }
        }
        statusController.setStatus(config.pairedDeviceIDs.isEmpty ? "Pair a VoiceStick" : "Ready")
        coordinator.start()
    }

    private func updateInputOptions(interactionMode: InteractionMode?, autoEnter: Bool?) {
        var config = self.config
        if let interactionMode {
            config.interactionMode = interactionMode
        }
        if let autoEnter {
            config.autoEnter = autoEnter
        }
        do {
            try config.save()
            self.config = config
            statusController?.setInputOptions(
                interactionMode: config.interactionMode,
                autoEnter: config.autoEnter
            )
            coordinator?.updateConfig(config)
        } catch {
            statusController?.setStatus("Input save failed")
        }
    }

    private func updateSecondaryIdleAction(_ action: SecondaryIdleAction) {
        var config = self.config
        config.secondaryIdleAction = action
        do {
            try config.save()
            self.config = config
            statusController?.setSecondaryIdleAction(action)
            coordinator?.updateConfig(config)
        } catch {
            statusController?.setStatus("Side button save failed")
        }
    }

    private func updateGestureOptions(enabled: Bool?, debugLog: Bool?) {
        var config = self.config
        if let enabled {
            config.voiceGestureMenu = enabled
        }
        if let debugLog {
            config.gestureDebugLog = debugLog
        }
        do {
            try config.save()
            self.config = config
            statusController?.setGestureOptions(
                enabled: config.voiceGestureMenu,
                debugLog: config.gestureDebugLog
            )
            coordinator?.updateConfig(config)
        } catch {
            statusController?.setStatus("Gesture option save failed")
        }
    }

    private func updateDeviceScreenOff(deviceID: String, screenOff: Bool) {
        let normalized = AppConfig.normalizedDeviceID(deviceID)
        var updated = config
        if screenOff {
            updated.deviceScreenOffIDs.insert(normalized)
        } else {
            updated.deviceScreenOffIDs.remove(normalized)
        }
        do {
            try updated.save()
            self.config = updated
            statusController?.setDeviceScreenOffIDs(updated.deviceScreenOffIDs)
            coordinator?.updateConfig(updated)
        } catch {
            statusController?.setDeviceScreenOffIDs(config.deviceScreenOffIDs)
            statusController?.setStatus("Screen option save failed")
        }
    }

    private func updateDeviceThemeColor(deviceID: String, color: OverlayThemeColor) {
        var config = self.config
        if color == .white {
            config.deviceThemeColors.removeValue(forKey: deviceID)
        } else {
            config.deviceThemeColors[deviceID] = color
        }
        do {
            try config.save()
            self.config = config
            statusController?.setDeviceThemeColors(config.deviceThemeColors)
        } catch {
            statusController?.setStatus("Theme save failed")
        }
    }

    private func updateDefaultOutputProfile(_ profile: OutputProfile) {
        var config = self.config
        config.defaultOutputProfile = profile
        do {
            try config.save()
            self.config = config
            statusController?.setDefaultOutputProfile(profile)
            coordinator?.updateConfig(config)
        } catch {
            statusController?.setStatus("Output save failed")
        }
    }

    private func updateDeviceOutputProfile(deviceID: String, profile: OutputProfile, announceMode: Bool = false) {
        var config = self.config
        config.setDeviceOutputProfile(profile, for: deviceID)
        do {
            try config.save()
            self.config = config
            statusController?.setDeviceOutputProfiles(config.deviceOutputProfiles)
            coordinator?.updateConfig(config)
            if announceMode { statusController?.showOutputModeChange(deviceID: deviceID) }
        } catch {
            statusController?.setStatus("Output save failed")
        }
    }

    private func updateDeviceOverlayPosition(deviceID: String, position: OverlayPosition) {
        var config = self.config
        if position == .center {
            config.deviceOverlayPositions.removeValue(forKey: deviceID)
        } else {
            config.deviceOverlayPositions[deviceID] = position
        }
        do {
            try config.save()
            self.config = config
            statusController?.setDeviceOverlayPositions(config.deviceOverlayPositions)
        } catch {
            statusController?.setStatus("Position save failed")
        }
    }

    private func showOnboarding() {
        let controller = OnboardingWindowController(config: AppConfig.defaults) { [weak self] config in
            self?.onboardingWindowController = nil
            self?.startApp(config: config)
        }
        onboardingWindowController = controller
        showDockIconWhileWindowVisible(controller)
        controller.show()
    }

    private func configureApplicationIcon() {
        if let image = Self.applicationIconImage() {
            NSApp.applicationIconImage = image
            let imageView = NSImageView(frame: NSRect(x: 4, y: 4, width: 120, height: 120))
            imageView.image = image
            imageView.imageScaling = .scaleProportionallyUpOrDown
            let dockView = NSView(frame: NSRect(x: 0, y: 0, width: 128, height: 128))
            dockView.addSubview(imageView)
            NSApp.dockTile.contentView = dockView
            NSApp.dockTile.display()
        }
    }

    private static var hasSparklePublicKey: Bool {
        guard let publicKey = Bundle.main.object(forInfoDictionaryKey: "SUPublicEDKey") as? String else {
            return false
        }
        return !publicKey.isEmpty && !publicKey.hasPrefix("REPLACE_WITH")
    }

    private func showPairDeviceWindow() {
        var config = AppConfig.load()
        let controller = PairDeviceWindowController(existingDeviceIDs: config.pairedDeviceIDs) { [weak self] deviceID in
            if !config.pairedDeviceIDs.contains(deviceID) {
                config.pairedDeviceIDs.append(deviceID)
            }
            do {
                try config.save()
                self?.config = config
                self?.statusController?.setPairedDeviceIDs(config.pairedDeviceIDs)
                self?.statusController?.setDeviceThemeColors(config.deviceThemeColors)
                self?.statusController?.setDeviceOverlayPositions(config.deviceOverlayPositions)
                self?.statusController?.setDeviceScreenOffIDs(config.deviceScreenOffIDs)
                self?.coordinator?.setDeviceScreenOffIDs(config.deviceScreenOffIDs)
                self?.coordinator?.updatePairedDeviceIDs(config.pairedDeviceIDs)
                self?.coordinator?.checkFirmwareAfterPairing()
            } catch {
                self?.statusController?.setStatus("Pair save failed")
            }
        }
        pairDeviceWindowController = controller
        showDockIconWhileWindowVisible(controller)
        controller.show()
    }

    private func checkFirmwareUpdates(for deviceID: String) {
        coordinator?.checkFirmwareUpdatesNow(for: deviceID) { [weak self] result in
            if case .success(let versions) = result,
               FirmwareVersion.isVersion(versions.current, olderThan: versions.latest) {
                self?.showFirmwareUpdatePrompt(
                    deviceID: deviceID,
                    currentVersion: versions.current,
                    latestVersion: versions.latest,
                    isBelowMinimum: versions.required
                )
                return
            }

            let alert = NSAlert()
            switch result {
            case .success(let versions):
                alert.messageText = "No newer firmware available"
                alert.informativeText = "VS-\(deviceID) is running firmware \(versions.current). The latest firmware is \(versions.latest)."
            case .failure(let error):
                alert.alertStyle = .warning
                if case FirmwareManifestClient.FirmwareManifestError.appUpdateRequired = error {
                    alert.messageText = "Update VoiceStick First"
                } else {
                    alert.messageText = "Firmware update check failed"
                }
                alert.informativeText = error.localizedDescription
            }
            alert.addButton(withTitle: "OK")
            NSApp.activate(ignoringOtherApps: true)
            alert.runModal()
        }
    }

    private func updateFirmwareFromLatest(for deviceID: String) {
        if let window = firmwareUpdateWindowController?.window, window.isVisible {
            window.makeKeyAndOrderFront(nil)
            return
        }
        let updateWindow = FirmwareUpdateWindowController(fileName: "VS-\(deviceID)")
        updateWindow.onCancel = { [weak self] in
            self?.coordinator?.cancelFirmwareUpdate()
        }
        firmwareUpdateWindowController = updateWindow
        coordinator?.firmwareUpdateWindowState = .updating
        showDockIconWhileWindowVisible(updateWindow)
        updateWindow.show()

        coordinator?.updateFirmwareFromLatest(for: deviceID, progress: { [weak updateWindow] progress in
            DispatchQueue.main.async {
                updateWindow?.update(progress: progress)
            }
        }, completion: { [weak self, weak updateWindow] result in
            DispatchQueue.main.async {
                guard let self, let updateWindow, self.firmwareUpdateWindowController === updateWindow else { return }
                self.coordinator?.firmwareUpdateWindowState = .showingResult
                updateWindow.finish(result: result)
            }
        })
    }

    private func showFirmwareRequirement(for deviceID: String) {
        guard let coordinator, let info = coordinator.firmwareRequirement(for: deviceID) else { return }
        let controller = FirmwareRequirementWindowController(deviceID: deviceID)
        controller.onUpdate = { [weak self, weak controller] in
            guard let self, let currentInfo = self.coordinator?.firmwareRequirement(for: deviceID),
                  currentInfo.updateAvailable,
                  self.coordinator?.supportsFirmwareUpdate(for: deviceID) == true else { return }
            self.updateFirmwareFromLatest(for: deviceID)
            controller?.close()
        }
        firmwareRequirementWindowController = controller
        coordinator.isFirmwareRequirementWindowOpen = true
        controller.update(info: info, supportsFirmwareUpdate: coordinator.supportsFirmwareUpdate(for: deviceID))
        showDockIconWhileWindowVisible(controller)
        controller.show()
        NSLog("Firmware update required for VS-%@", deviceID)
    }

    private func refreshFirmwareRequirement() {
        guard let controller = firmwareRequirementWindowController else { return }
        let deviceID = controller.deviceID
        guard let coordinator, let info = coordinator.firmwareRequirement(for: deviceID) else {
            controller.close()
            return
        }
        controller.update(info: info, supportsFirmwareUpdate: coordinator.supportsFirmwareUpdate(for: deviceID))
    }

    private func showFirmwareUpdatePrompt(deviceID: String,
                                          currentVersion: String,
                                          latestVersion: String,
                                          isBelowMinimum: Bool) {
        let alert = NSAlert()
        alert.messageText = isBelowMinimum ? "Firmware update required" : "Firmware update available"
        alert.informativeText = "VS-\(deviceID) is running firmware \(currentVersion). The latest firmware is \(latestVersion)."
        if isBelowMinimum {
            alert.informativeText += " Update the device to use voice input and games with this version of VoiceStick."
        }
        let canUpdate = coordinator?.isDeviceConnected(deviceID) == true
        if canUpdate {
            alert.addButton(withTitle: "Update Firmware")
            alert.addButton(withTitle: "Later").keyEquivalent = "\u{1b}"
        } else {
            alert.informativeText += "\n\nConnect VS-\(deviceID) to install the update."
            alert.addButton(withTitle: "OK")
        }
        NSApp.activate(ignoringOtherApps: true)
        if alert.runModal() == .alertFirstButtonReturn, canUpdate {
            updateFirmwareFromLatest(for: deviceID)
        }
    }

    private func showDockIconWhileWindowVisible(_ windowController: NSWindowController) {
        configureApplicationIcon()
        NSApp.setActivationPolicy(.regular)
        configureApplicationIcon()
        guard let window = windowController.window else { return }
        dockIconWindowIDs.insert(ObjectIdentifier(window))

        NotificationCenter.default.addObserver(
            self,
            selector: #selector(windowWillCloseForDockIcon),
            name: NSWindow.willCloseNotification,
            object: window
        )
    }

    @objc private func windowWillCloseForDockIcon(_ notification: Notification) {
        if let window = notification.object as? NSWindow {
            dockIconWindowIDs.remove(ObjectIdentifier(window))
            if window === firmwareUpdateWindowController?.window {
                firmwareUpdateWindowController = nil
                coordinator?.firmwareUpdateWindowState = .closed
            }
            if window === firmwareRequirementWindowController?.window {
                firmwareRequirementWindowController = nil
                coordinator?.isFirmwareRequirementWindowOpen = false
            }
        }
        NotificationCenter.default.removeObserver(
            self,
            name: NSWindow.willCloseNotification,
            object: notification.object
        )
        hideDockIconIfNoWindowsAreVisible()
    }

    private func hideDockIconIfNoWindowsAreVisible() {
        DispatchQueue.main.async {
            if self.dockIconWindowIDs.isEmpty {
                NSApp.setActivationPolicy(.accessory)
            }
        }
    }

    private static func applicationIconImage() -> NSImage? {
        let fileManager = FileManager.default
        let cwd = URL(fileURLWithPath: fileManager.currentDirectoryPath, isDirectory: true)
        let executableDirectory = Bundle.main.executableURL?.deletingLastPathComponent()

        let candidateURLs = [
            Bundle.main.url(forResource: "AppIcon", withExtension: "icns"),
            Bundle.main.resourceURL?.appendingPathComponent("AppIcon.icns"),
            cwd.appendingPathComponent("Resources/AppIcon.icns"),
            cwd.appendingPathComponent("desktop/macos/Resources/AppIcon.icns"),
            executableDirectory?.appendingPathComponent("../../Resources/AppIcon.icns").standardizedFileURL,
            executableDirectory?.appendingPathComponent("../../../Resources/AppIcon.icns").standardizedFileURL,
            executableDirectory?.appendingPathComponent("../../../../Resources/AppIcon.icns").standardizedFileURL
        ]

        for url in candidateURLs.compactMap({ $0 }) where fileManager.fileExists(atPath: url.path) {
            if let image = NSImage(contentsOf: url) {
                return image
            }
        }
        return nil
    }

    private func forgetDevice(_ deviceID: String) {
        let normalized = AppConfig.normalizedDeviceID(deviceID)
        var config = AppConfig.load()
        config.pairedDeviceIDs.removeAll { $0 == deviceID }
        config.deviceThemeColors.removeValue(forKey: deviceID)
        config.deviceOverlayPositions.removeValue(forKey: deviceID)
        config.deviceScreenOffIDs.remove(normalized)
        do {
            try config.save()
            self.config = config
            statusController?.setPairedDeviceIDs(config.pairedDeviceIDs)
            statusController?.setDeviceThemeColors(config.deviceThemeColors)
            statusController?.setDeviceOverlayPositions(config.deviceOverlayPositions)
            statusController?.setDeviceScreenOffIDs(config.deviceScreenOffIDs)
            coordinator?.setDeviceScreenOffIDs(config.deviceScreenOffIDs)
            coordinator?.updatePairedDeviceIDs(config.pairedDeviceIDs)
        } catch {
            statusController?.setStatus("Forget device failed")
        }
    }

    // MARK: - SPUStandardUserDriverDelegate

    func standardUserDriverWillShowModalAlert() {
        NSApp.activate(ignoringOtherApps: true)
    }

    func standardUserDriverWillHandleShowingUpdate(
        _ handleShowingUpdate: Bool,
        forUpdate update: SUAppcastItem,
        state: SPUUserUpdateState
    ) {
        if handleShowingUpdate {
            NSApp.activate(ignoringOtherApps: true)
        }
    }
}
