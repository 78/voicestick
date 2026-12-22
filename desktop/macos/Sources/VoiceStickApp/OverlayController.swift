import AppKit

final class OverlayController {
    private enum Phase {
        case preview, countdown, confirmation
    }

    private let window: EditableOverlayPanel
    private let deviceID: String?
    private let surface = NSView()
    private let container = NSView()
    private let indicator = RecognitionIndicatorView()
    private let centeredWave = CenteredWaveformView()
    private var centeredWaveCenterXConstraint: NSLayoutConstraint?
    private var centeredWaveCenterYConstraint: NSLayoutConstraint?
    private var centeredWaveBottomConstraint: NSLayoutConstraint?
    private var centeredWaveWidthConstraint: NSLayoutConstraint?
    private var centeredWaveHeightConstraint: NSLayoutConstraint?
    private var textLeadingConstraint: NSLayoutConstraint?
    private var isWaveDocked = false
    private var isListeningMode = false
    private let textLabel = NSTextField(labelWithString: "")
    private let hintLabel = NSTextField(labelWithString: "")
    private let deviceStatusLabel = NSTextField(labelWithString: "")
    private let batteryIndicator = BatteryIndicatorView()
    private var outputModeAfterBatteryConstraint: NSLayoutConstraint?
    private let outputModeLabel = NSTextField(labelWithString: "")
    private let draftScroll = NSScrollView()
    private let draftEditor = OverlayTextView(frame: .zero)
    private lazy var confirmationActions = ConfirmationActions(frame: .zero)
    private lazy var confirmationActionsHeight = confirmationActions.heightAnchor.constraint(
        equalToConstant: ConfirmationActions.height
    )
    private var bodyHeight: NSLayoutConstraint?
    private var phase = Phase.preview
    private var hasStartedEditingConfirmation = false
    private var onBeginEditingConfirmation: (() -> Void)?
    private var textCenterYConstraint: NSLayoutConstraint?
    private var hideWorkItem: DispatchWorkItem?
    private var largestVisibleHeight: CGFloat?
    private var pendingHideCompletion: (() -> Void)?
    private var presentationGeneration = 0
    private let horizontalPadding: CGFloat = 32
    private let verticalPadding: CGFloat = 24
    private let indicatorWidth: CGFloat = 34
    private let contentSpacing: CGFloat = 16
    private let minWidth: CGFloat = 360
    private let minHeight: CGFloat = 112
    private let textLineHeightMultiple: CGFloat = 1.1
    private var themeColor: OverlayThemeColor = .white
    private var position: OverlayPosition = .center
    private var stackIndex = 0

    init(deviceID: String?, batteryStatus: DeviceBatteryStatus?) {
        self.deviceID = deviceID
        window = EditableOverlayPanel(
            contentRect: NSRect(x: 0, y: 0, width: 720, height: 132),
            styleMask: [.borderless, .nonactivatingPanel],
            backing: .buffered,
            defer: false
        )
        window.isOpaque = false
        window.backgroundColor = .clear
        window.hasShadow = true
        window.ignoresMouseEvents = true
        window.becomesKeyOnlyIfNeeded = true
        window.hidesOnDeactivate = false
        window.appearance = NSAppearance(named: .aqua)
        window.level = .screenSaver
        window.collectionBehavior = [.canJoinAllSpaces, .fullScreenAuxiliary, .transient]
        window.animationBehavior = .utilityWindow
        window.contentView = surface
        window.alphaValue = 0

        surface.wantsLayer = true
        if let layer = surface.layer {
            layer.backgroundColor = VoiceOverlayStyle.backgroundColor(for: themeColor).cgColor
            layer.cornerRadius = VoiceOverlayStyle.cornerRadius
            layer.cornerCurve = .continuous
            layer.masksToBounds = true
            layer.borderWidth = 0
        }
        container.translatesAutoresizingMaskIntoConstraints = false
        surface.addSubview(container)
        let bodyHeight = container.heightAnchor.constraint(equalToConstant: 132)
        self.bodyHeight = bodyHeight

        textLabel.font = VoiceOverlayStyle.textFont
        textLabel.textColor = VoiceOverlayStyle.textColor
        textLabel.alignment = .center
        textLabel.maximumNumberOfLines = 0
        textLabel.lineBreakMode = .byWordWrapping
        textLabel.usesSingleLineMode = false
        textLabel.translatesAutoresizingMaskIntoConstraints = false

        hintLabel.font = .systemFont(ofSize: 13, weight: .medium)
        hintLabel.textColor = NSColor.black.withAlphaComponent(0.42)
        hintLabel.alignment = .center
        hintLabel.lineBreakMode = .byClipping
        hintLabel.translatesAutoresizingMaskIntoConstraints = false

        deviceStatusLabel.font = .systemFont(ofSize: 10)
        deviceStatusLabel.textColor = BatteryIndicatorView.normalColor
        deviceStatusLabel.alignment = .left
        deviceStatusLabel.lineBreakMode = .byTruncatingTail
        deviceStatusLabel.usesSingleLineMode = true
        deviceStatusLabel.translatesAutoresizingMaskIntoConstraints = false
        deviceStatusLabel.isHidden = deviceID == nil
        deviceStatusLabel.stringValue = deviceID.map { "VS-\($0)" } ?? ""
        deviceStatusLabel.setAccessibilityLabel(deviceID.map { "VS-\($0)" })
        surface.addSubview(deviceStatusLabel)

        batteryIndicator.translatesAutoresizingMaskIntoConstraints = false
        batteryIndicator.isHidden = true
        surface.addSubview(batteryIndicator)
        setBatteryStatus(batteryStatus)

        outputModeLabel.font = .systemFont(ofSize: 10)
        outputModeLabel.textColor = BatteryIndicatorView.normalColor
        outputModeLabel.alignment = .right
        outputModeLabel.lineBreakMode = .byTruncatingTail
        outputModeLabel.usesSingleLineMode = true
        outputModeLabel.translatesAutoresizingMaskIntoConstraints = false
        outputModeLabel.isHidden = true
        surface.addSubview(outputModeLabel)

        draftScroll.borderType = .noBorder
        draftScroll.drawsBackground = false
        draftScroll.hasVerticalScroller = true
        draftScroll.autohidesScrollers = true
        draftScroll.scrollerStyle = .overlay
        draftScroll.translatesAutoresizingMaskIntoConstraints = false
        draftScroll.isHidden = true
        draftEditor.isRichText = false
        draftEditor.importsGraphics = false
        draftEditor.allowsUndo = true
        draftEditor.isEditable = false
        draftEditor.isSelectable = false
        draftEditor.drawsBackground = false
        draftEditor.isVerticallyResizable = true
        draftEditor.autoresizingMask = [.width]
        draftEditor.textContainer?.widthTracksTextView = true
        draftEditor.textContainer?.lineFragmentPadding = 0
        draftEditor.setAccessibilityLabel("Recognized text")
        draftEditor.onBeginEditing = { [weak self] in
            self?.handleConfirmationEditingStarted()
        }
        draftEditor.onChange = { [weak self] text in
            self?.confirmationActions.updateDraft(text)
        }
        draftScroll.documentView = draftEditor
        window.initialFirstResponder = draftEditor
        window.onBecomeKey = { [weak self] in
            self?.handleConfirmationEditingStarted()
        }

        indicator.translatesAutoresizingMaskIntoConstraints = false
        centeredWave.translatesAutoresizingMaskIntoConstraints = false
        centeredWave.isHidden = true
        container.addSubview(indicator)
        container.addSubview(centeredWave)
        container.addSubview(textLabel)
        container.addSubview(hintLabel)
        container.addSubview(draftScroll)

        let textCenterYConstraint = textLabel.centerYAnchor.constraint(equalTo: container.centerYAnchor)
        self.textCenterYConstraint = textCenterYConstraint
        let textLeadingConstraint = textLabel.leadingAnchor.constraint(equalTo: container.leadingAnchor, constant: horizontalPadding)
        self.textLeadingConstraint = textLeadingConstraint
        let waveCenterX = centeredWave.centerXAnchor.constraint(equalTo: container.centerXAnchor)
        let waveCenterY = centeredWave.centerYAnchor.constraint(equalTo: container.centerYAnchor)
        let waveBottom = centeredWave.bottomAnchor.constraint(equalTo: container.bottomAnchor, constant: -4)
        let waveWidth = centeredWave.widthAnchor.constraint(equalToConstant: 184)
        let waveHeight = centeredWave.heightAnchor.constraint(equalToConstant: 46)
        self.centeredWaveCenterXConstraint = waveCenterX
        self.centeredWaveCenterYConstraint = waveCenterY
        self.centeredWaveBottomConstraint = waveBottom
        self.centeredWaveWidthConstraint = waveWidth
        self.centeredWaveHeightConstraint = waveHeight

        let outputModeAfterBattery = outputModeLabel.leadingAnchor.constraint(
            greaterThanOrEqualTo: batteryIndicator.trailingAnchor,
            constant: 8
        )
        outputModeAfterBattery.isActive = !batteryIndicator.isHidden
        self.outputModeAfterBatteryConstraint = outputModeAfterBattery

        let capCenterOffset = -(deviceStatusLabel.font?.capHeight ?? 7.0) / 2.0

        NSLayoutConstraint.activate([
            deviceStatusLabel.leadingAnchor.constraint(equalTo: surface.leadingAnchor, constant: 14),
            deviceStatusLabel.topAnchor.constraint(equalTo: surface.topAnchor, constant: 8),
            batteryIndicator.leadingAnchor.constraint(equalTo: deviceStatusLabel.trailingAnchor, constant: 5),
            batteryIndicator.centerYAnchor.constraint(equalTo: deviceStatusLabel.firstBaselineAnchor, constant: capCenterOffset),
            outputModeLabel.leadingAnchor.constraint(greaterThanOrEqualTo: deviceStatusLabel.trailingAnchor, constant: 8),
            outputModeLabel.trailingAnchor.constraint(equalTo: surface.trailingAnchor, constant: -14),
            outputModeLabel.topAnchor.constraint(equalTo: deviceStatusLabel.topAnchor),
            container.topAnchor.constraint(equalTo: surface.topAnchor),
            container.leadingAnchor.constraint(equalTo: surface.leadingAnchor),
            container.trailingAnchor.constraint(equalTo: surface.trailingAnchor),
            bodyHeight,
            indicator.leadingAnchor.constraint(equalTo: container.leadingAnchor, constant: horizontalPadding),
            indicator.centerYAnchor.constraint(equalTo: container.centerYAnchor),
            indicator.widthAnchor.constraint(equalToConstant: indicatorWidth),
            indicator.heightAnchor.constraint(equalToConstant: indicatorWidth),
            waveCenterX,
            waveCenterY,
            waveWidth,
            waveHeight,
            textLeadingConstraint,
            textLabel.trailingAnchor.constraint(equalTo: container.trailingAnchor, constant: -horizontalPadding),
            textCenterYConstraint,
            hintLabel.leadingAnchor.constraint(equalTo: textLabel.leadingAnchor),
            hintLabel.trailingAnchor.constraint(equalTo: textLabel.trailingAnchor),
            hintLabel.topAnchor.constraint(equalTo: textLabel.bottomAnchor, constant: 8),
            draftScroll.topAnchor.constraint(equalTo: container.topAnchor),
            draftScroll.bottomAnchor.constraint(equalTo: container.bottomAnchor),
            draftScroll.leadingAnchor.constraint(equalTo: textLabel.leadingAnchor),
            draftScroll.trailingAnchor.constraint(equalTo: textLabel.trailingAnchor),
        ])
    }

    func setBatteryStatus(_ status: DeviceBatteryStatus?) {
        guard deviceID != nil else { return }
        batteryIndicator.status = status
        let hasBattery = status != nil
        batteryIndicator.isHidden = !hasBattery
        outputModeAfterBatteryConstraint?.isActive = hasBattery
    }

    func setThemeColor(_ color: OverlayThemeColor) {
        guard themeColor != color else { return }
        themeColor = color
        surface.layer?.backgroundColor = VoiceOverlayStyle.backgroundColor(for: color).cgColor
    }

    func setPosition(_ position: OverlayPosition) {
        guard self.position != position else { return }
        self.position = position
        if window.isVisible && phase != .confirmation {
            reposition(for: textLabel.stringValue)
        }
    }

    func setStackIndex(_ index: Int) {
        guard stackIndex != index else { return }
        stackIndex = index
        if window.isVisible && phase != .confirmation {
            reposition(for: textLabel.stringValue)
        }
    }

    func showListening(text: String, outputMode: (text: String, accessibilityLabel: String)?) {
        let isCenteredWaveOnly = text.isEmpty
        show(
            mode: .listening,
            text: text,
            outputMode: outputMode,
            centeredWaveOnly: isCenteredWaveOnly,
            autoHideAfter: nil
        )
    }

    func updateListeningAudioLevel(_ normalizedLevel: CGFloat) {
        if !centeredWave.isHidden {
            centeredWave.setAudioLevel(normalizedLevel)
        } else if !indicator.isHidden {
            indicator.setAudioLevel(normalizedLevel)
        }
    }

    func updateGesturePull(offset: CGPoint, progress: CGFloat) {
        guard !centeredWave.isHidden, !isWaveDocked else { return }
        let clampedX = max(-16, min(16, offset.x * 16))
        let clampedY = max(-10, min(10, offset.y * 10))
        centeredWaveCenterXConstraint?.constant = clampedX
        centeredWaveCenterYConstraint?.constant = -clampedY
        centeredWave.setPullProgress(progress)
    }

    func showFinal(text: String, duration: TimeInterval, onHidden: (() -> Void)? = nil) {
        show(
            mode: .countdown(duration: duration),
            text: text.isEmpty ? "No speech" : text,
            hint: "",
            autoHideAfter: duration,
            onHidden: onHidden
        )
    }

    func showConfirmation(
        text: String,
        shortcuts: ConfirmationShortcuts,
        onSend: @escaping (Bool) -> Void,
        onCancel: @escaping () -> Void,
        onBeginEditing: (() -> Void)? = nil
    ) {
        hideWorkItem?.cancel()
        hideWorkItem = nil
        pendingHideCompletion = nil
        presentationGeneration += 1
        setOutputMode(nil)

        // Manual confirmation can arrive without an existing countdown.
        if phase != .countdown || !window.isVisible {
            phase = .countdown
            prepareDraft(text)
            reposition(for: text)
            indicator.setMode(.paused)
        }

        indicator.pauseCountdown()
        centeredWave.pauseCountdown()
        NSAnimationContext.runAnimationGroup { context in
            context.duration = 0.16
            centeredWave.animator().alphaValue = 0
        }
        phase = .confirmation
        hasStartedEditingConfirmation = false
        onBeginEditingConfirmation = onBeginEditing
        window.hasTakenKeyboardFocus = window.isKeyWindow
        if window.firstResponder === draftEditor {
            window.makeFirstResponder(nil)
        }
        let actions = confirmationActions
        if actions.superview == nil {
            actions.translatesAutoresizingMaskIntoConstraints = false
            surface.addSubview(actions)
            NSLayoutConstraint.activate([
                actions.topAnchor.constraint(equalTo: container.bottomAnchor),
                actions.leadingAnchor.constraint(equalTo: surface.leadingAnchor),
                actions.trailingAnchor.constraint(equalTo: surface.trailingAnchor),
                confirmationActionsHeight,
            ])
        }
        confirmationActionsHeight.constant = ConfirmationActions.height
        actions.onSend = onSend
        actions.onCancel = onCancel
        actions.reset(shortcuts: shortcuts)
        actions.updateDraft(draftEditor.string)
        actions.isHidden = false
        draftEditor.isSelectable = true
        draftEditor.isEditable = true
        window.ignoresMouseEvents = false
        expandWindowDownward(by: ConfirmationActions.height)
        window.alphaValue = 1
        window.orderFrontRegardless()
    }

    var confirmationDraft: String { draftEditor.string }
    var confirmationTookKeyboardFocus: Bool { window.hasTakenKeyboardFocus }

    private func handleConfirmationEditingStarted() {
        guard phase == .confirmation, !hasStartedEditingConfirmation else { return }
        hasStartedEditingConfirmation = true
        onBeginEditingConfirmation?()
    }

    func updateConfirmationShortcuts(_ shortcuts: ConfirmationShortcuts) {
        guard phase == .confirmation else { return }
        confirmationActions.updateShortcuts(shortcuts)
    }

    func takeDraftForSending() -> String? {
        guard phase == .confirmation else { return nil }
        draftEditor.unmarkText()
        let text = draftEditor.string
        guard !text.trimmingCharacters(in: .whitespacesAndNewlines).isEmpty else { return nil }
        window.orderOut(nil)
        return text
    }

    func sendConfirmationFromDevice() {
        guard phase == .confirmation else { return }
        confirmationActions.send()
    }

    func showPasteHere() {
        guard phase == .confirmation else { return }
        confirmationActions.showPasteHere()
        let extraHeight = ConfirmationActions.pasteHereHeight - confirmationActionsHeight.constant
        if extraHeight > 0 {
            confirmationActionsHeight.constant = ConfirmationActions.pasteHereHeight
            expandWindowDownward(by: extraHeight)
        }
        window.orderFrontRegardless()
    }

    private func expandWindowDownward(by height: CGFloat) {
        let frame = window.frame
        window.setFrame(
            NSRect(x: frame.minX, y: frame.minY - height, width: frame.width, height: frame.height + height),
            display: true
        )
    }

    func showError(_ text: String, onHidden: (() -> Void)? = nil) {
        show(
            mode: .error,
            text: text.isEmpty ? "Unknown ASR error" : text,
            hint: "ASR Error",
            autoHideAfter: 2,
            onHidden: onHidden
        )
    }

    func showOutputModeChange(_ text: String, onHidden: @escaping () -> Void) {
        show(mode: .paused, text: text, autoHideAfter: 1.5, onHidden: onHidden)
    }

    func hide(onHidden: (() -> Void)? = nil) {
        hideWorkItem?.cancel()
        hideWorkItem = nil
        let completion = onHidden ?? pendingHideCompletion
        pendingHideCompletion = nil
        presentationGeneration += 1
        let hideGeneration = presentationGeneration
        window.ignoresMouseEvents = true
        NSAnimationContext.runAnimationGroup { context in
            context.duration = 0.12
            window.animator().alphaValue = 0
        } completionHandler: {
            guard self.presentationGeneration == hideGeneration else { return }
            self.window.orderOut(nil)
            self.indicator.stopListeningAnimation()
            self.centeredWave.setActive(false)
            self.centeredWave.resetVisualState()
            self.centeredWave.isHidden = true
            self.centeredWave.alphaValue = 1
            self.isWaveDocked = false
            self.isListeningMode = false
            self.centeredWaveBottomConstraint?.isActive = false
            self.centeredWaveCenterYConstraint?.isActive = true
            self.centeredWaveCenterXConstraint?.constant = 0
            self.centeredWaveCenterYConstraint?.constant = 0
            self.centeredWaveWidthConstraint?.constant = 184
            self.centeredWaveHeightConstraint?.constant = 46
            self.textLeadingConstraint?.constant = self.horizontalPadding
            self.textLabel.alphaValue = 1
            self.largestVisibleHeight = nil
            self.resetConfirmation()
            self.phase = .preview
            completion?()
        }
    }

    private func show(
        mode: RecognitionIndicatorView.Mode,
        text: String,
        hint: String = "",
        outputMode: (text: String, accessibilityLabel: String)? = nil,
        centeredWaveOnly: Bool = false,
        autoHideAfter delay: TimeInterval?,
        onHidden: (() -> Void)? = nil
    ) {
        let update = {
            self.hideWorkItem?.cancel()
            self.presentationGeneration += 1
            self.pendingHideCompletion = onHidden
            self.indicator.setMode(mode)
            self.resetConfirmation()
            if case .countdown = mode {
                self.phase = .countdown
                self.prepareDraft(text)
            } else {
                self.phase = .preview
            }
            let isListening: Bool
            var countdownDuration: TimeInterval?
            var isErrorMode = false
            switch mode {
            case .listening:
                isListening = true
            case .countdown(let duration):
                isListening = false
                countdownDuration = duration
            case .error:
                isListening = false
                isErrorMode = true
            case .paused:
                isListening = false
            }

            let wasListeningEmpty = self.isListeningMode && !self.isWaveDocked && self.window.isVisible
            self.isListeningMode = isListening
            let useBottomWaveRibbon = isListening && !centeredWaveOnly
            let useBottomCountdown = countdownDuration != nil
            let useBottomError = isErrorMode
            let useBottomBar = useBottomWaveRibbon || useBottomCountdown || useBottomError
            let showWave = centeredWaveOnly || useBottomBar

            // Unified bottom-line design: never show the legacy left icon indicator,
            // so text stays pixel-locked horizontally across Listening -> Countdown -> Confirmation.
            self.indicator.isHidden = true
            self.indicator.stopListeningAnimation()
            self.textLeadingConstraint?.constant = self.horizontalPadding

            self.centeredWave.isHidden = !showWave
            self.centeredWave.alphaValue = 1
            self.centeredWave.setActive(showWave)

            if centeredWaveOnly {
                self.isWaveDocked = false
                self.centeredWave.setWaveMode(docked: false, animated: false)
                self.centeredWaveBottomConstraint?.isActive = false
                self.centeredWaveCenterYConstraint?.isActive = true
                self.centeredWaveWidthConstraint?.constant = 184
                self.centeredWaveHeightConstraint?.constant = 46
                self.textLabel.isHidden = true
                self.textLabel.alphaValue = 1
            } else if useBottomWaveRibbon {
                let firstTransitionToRibbon = !self.isWaveDocked
                self.isWaveDocked = true
                self.centeredWave.setPullProgress(0)
                self.centeredWave.setWaveMode(docked: true, animated: wasListeningEmpty && firstTransitionToRibbon)
                self.centeredWaveCenterXConstraint?.constant = 0
                self.centeredWaveCenterYConstraint?.constant = 0
                self.centeredWaveCenterYConstraint?.isActive = false
                self.centeredWaveBottomConstraint?.isActive = true
                if firstTransitionToRibbon && wasListeningEmpty {
                    self.textLabel.alphaValue = 0
                } else {
                    self.textLabel.alphaValue = 1
                }
            } else if countdownDuration != nil {
                let wasCenteredWave = !self.isWaveDocked && self.window.isVisible
                self.isWaveDocked = true
                self.centeredWave.setPullProgress(0)
                self.centeredWaveCenterXConstraint?.constant = 0
                self.centeredWaveCenterYConstraint?.constant = 0
                self.centeredWaveCenterYConstraint?.isActive = false
                self.centeredWaveBottomConstraint?.isActive = true
                if wasCenteredWave {
                    self.textLabel.alphaValue = 0
                } else {
                    self.textLabel.alphaValue = 1
                }
            } else if useBottomError {
                self.isWaveDocked = true
                self.centeredWave.setPullProgress(0)
                self.centeredWave.setErrorBarMode()
                self.centeredWaveCenterXConstraint?.constant = 0
                self.centeredWaveCenterYConstraint?.constant = 0
                self.centeredWaveCenterYConstraint?.isActive = false
                self.centeredWaveBottomConstraint?.isActive = true
                self.textLabel.alphaValue = 1
            } else {
                self.isWaveDocked = false
                self.centeredWave.resetVisualState()
                self.centeredWaveBottomConstraint?.isActive = false
                self.centeredWaveCenterYConstraint?.isActive = true
                self.centeredWaveCenterXConstraint?.constant = 0
                self.centeredWaveCenterYConstraint?.constant = 0
                self.centeredWaveWidthConstraint?.constant = 184
                self.centeredWaveHeightConstraint?.constant = 46
                self.centeredWave.setPullProgress(0)
                self.textLabel.alphaValue = 1
            }

            self.applyText(text, shouldWrap: true)
            self.hintLabel.stringValue = hint
            self.hintLabel.isHidden = centeredWaveOnly || hint.isEmpty
            if useBottomBar {
                self.textCenterYConstraint?.constant = hint.isEmpty ? -5 : -12
            } else {
                self.textCenterYConstraint?.constant = hint.isEmpty ? 0 : -10
            }
            self.setOutputMode(outputMode)
            self.reposition(for: text)

            if useBottomBar {
                let targetWaveWidth = max(184, self.window.frame.width - 36)
                if self.textLabel.alphaValue < 1 {
                    NSAnimationContext.runAnimationGroup { context in
                        context.duration = 0.22
                        context.timingFunction = CAMediaTimingFunction(name: .easeOut)
                        self.centeredWaveWidthConstraint?.animator().constant = targetWaveWidth
                        self.centeredWaveHeightConstraint?.animator().constant = 18
                        self.textLabel.animator().alphaValue = 1
                        self.container.layoutSubtreeIfNeeded()
                    }
                } else {
                    self.centeredWaveWidthConstraint?.constant = targetWaveWidth
                    self.centeredWaveHeightConstraint?.constant = 18
                }
            }

            if let duration = countdownDuration {
                // Start the countdown clock after text layout and window positioning so
                // synchronous layout work never eats into the first frames of the bar.
                self.centeredWave.startCountdown(duration: duration, morphFromWave: true)
            }

            if !self.window.isVisible {
                self.window.orderFrontRegardless()
            }
            NSAnimationContext.runAnimationGroup { context in
                context.duration = 0.12
                self.window.animator().alphaValue = 1
            }

            if let delay {
                let workItem = DispatchWorkItem { [weak self] in
                    self?.hide()
                }
                self.hideWorkItem = workItem
                DispatchQueue.main.asyncAfter(deadline: .now() + delay, execute: workItem)
            }
        }
        if Thread.isMainThread {
            update()
        } else {
            DispatchQueue.main.async(execute: update)
        }
    }

    private func setOutputMode(_ mode: (text: String, accessibilityLabel: String)?) {
        outputModeLabel.stringValue = mode?.text ?? ""
        outputModeLabel.setAccessibilityLabel(mode?.accessibilityLabel)
        outputModeLabel.isHidden = mode == nil
    }

    private func prepareDraft(_ text: String) {
        draftScroll.isHidden = false
        textLabel.isHidden = true
        hintLabel.isHidden = true
        textCenterYConstraint?.constant = 0
        let attributes = textAttributes(font: VoiceOverlayStyle.textFont, shouldWrap: true)
        draftEditor.textStorage?.setAttributedString(NSAttributedString(string: text, attributes: attributes))
        draftEditor.typingAttributes = attributes
        draftEditor.undoManager?.removeAllActions()
        draftEditor.setSelectedRange(NSRange(location: 0, length: 0))
        draftScroll.contentView.scroll(to: .zero)
    }

    private func resetConfirmation() {
        window.ignoresMouseEvents = true
        hasStartedEditingConfirmation = false
        onBeginEditingConfirmation = nil
        if window.firstResponder === draftEditor {
            window.makeFirstResponder(nil)
        }
        if phase == .confirmation {
            confirmationActions.isHidden = true
            confirmationActions.onSend = nil
            confirmationActions.onCancel = nil
        }
        draftEditor.isEditable = false
        draftEditor.isSelectable = false
        draftScroll.isHidden = true
        textLabel.isHidden = false
    }

    private func reposition(for text: String) {
        guard let screen = NSScreen.main ?? NSScreen.screens.first else { return }
        let visibleFrame = screen.visibleFrame
        let availableMaxWidth = min(VoiceOverlayStyle.maxWidth, visibleFrame.width - 48)
        let measuredTextWidth = measuredSingleLineWidth(
            text: text,
            font: textLabel.font ?? VoiceOverlayStyle.textFont
        )
        let sideChromeWidth = horizontalPadding * 2
        let maxTextWidth = availableMaxWidth - sideChromeWidth
        let desiredTextWidth = min(measuredTextWidth, maxTextWidth)
        let desiredWidth = desiredTextWidth + sideChromeWidth
        let width = min(max(minWidth, desiredWidth), availableMaxWidth)
        let textWidth = min(maxTextWidth, max(1, width - sideChromeWidth))
        let shouldWrap = measuredTextWidth > maxTextWidth || text.contains("\n")
        textLabel.maximumNumberOfLines = shouldWrap ? 0 : 1
        textLabel.lineBreakMode = shouldWrap ? .byWordWrapping : .byClipping
        textLabel.usesSingleLineMode = !shouldWrap
        applyText(text, shouldWrap: shouldWrap)
        textLabel.preferredMaxLayoutWidth = textWidth
        textLabel.invalidateIntrinsicContentSize()

        let font = textLabel.font ?? VoiceOverlayStyle.textFont
        let textHeight = shouldWrap
            ? measuredHeight(text: text, font: font, width: textWidth)
            : ceil(font.boundingRectForFont.height)
        let footerHeight = phase == .countdown ? ConfirmationActions.pasteHereHeight : 0
        let maxHeight = visibleFrame.height - max(120, 2 * VoiceOverlayStyle.screenMargin + footerHeight)
        let hintHeight = hintLabel.isHidden ? 0 : hintLabel.intrinsicContentSize.height + 8
        let desiredHeight = verticalPadding * 2 + max(textHeight + hintHeight, indicatorWidth)
        let measuredHeight = min(max(minHeight, desiredHeight), maxHeight)
        let height = min(maxHeight, max(measuredHeight, largestVisibleHeight ?? 0))
        largestVisibleHeight = height
        bodyHeight?.constant = height
        if phase == .countdown {
            draftEditor.textContainerInset = NSSize(width: 0, height: max(verticalPadding, (height - textHeight) / 2))
        }

        let windowSize = NSSize(width: width, height: height)
        let origin = VoiceOverlayStyle.frameOrigin(
            in: visibleFrame,
            windowSize: windowSize,
            position: position,
            stackIndex: stackIndex
        )
        let x = origin.x
        let y = max(origin.y, visibleFrame.minY + VoiceOverlayStyle.screenMargin + footerHeight)
        let frame = NSRect(origin: NSPoint(x: x, y: y), size: windowSize)
        window.setFrame(frame, display: true)
    }

    private var textLeadingInset: CGFloat {
        horizontalPadding + indicatorWidth + contentSpacing
    }

    private func measuredSingleLineWidth(text: String, font: NSFont) -> CGFloat {
        let attributed = NSAttributedString(string: text.isEmpty ? " " : text, attributes: [.font: font])
        return ceil(attributed.size().width)
    }

    private func applyText(_ text: String, shouldWrap: Bool) {
        let font = textLabel.font ?? VoiceOverlayStyle.textFont
        textLabel.attributedStringValue = NSAttributedString(
            string: text.isEmpty ? " " : text,
            attributes: textAttributes(font: font, shouldWrap: shouldWrap)
        )
    }

    private func measuredHeight(text: String, font: NSFont, width: CGFloat) -> CGFloat {
        let attributed = NSAttributedString(
            string: text.isEmpty ? " " : text,
            attributes: textAttributes(font: font, shouldWrap: true)
        )
        let rect = attributed.boundingRect(
            with: NSSize(width: width, height: .greatestFiniteMagnitude),
            options: [.usesLineFragmentOrigin, .usesFontLeading]
        )
        return ceil(rect.height)
    }

    private func textAttributes(font: NSFont, shouldWrap: Bool) -> [NSAttributedString.Key: Any] {
        let paragraphStyle = NSMutableParagraphStyle()
        paragraphStyle.lineBreakMode = shouldWrap ? .byWordWrapping : .byClipping
        paragraphStyle.alignment = .center
        paragraphStyle.lineSpacing = shouldWrap ? lineSpacing(for: font) : 0
        return [
            .font: font,
            .foregroundColor: textLabel.textColor ?? VoiceOverlayStyle.textColor,
            .paragraphStyle: paragraphStyle
        ]
    }

    private func lineSpacing(for font: NSFont) -> CGFloat {
        let naturalLineHeight = ceil(font.boundingRectForFont.height)
        return max(0, ceil(naturalLineHeight * textLineHeightMultiple) - naturalLineHeight)
    }
}

private final class EditableOverlayPanel: NSPanel {
    var hasTakenKeyboardFocus = false
    var onBecomeKey: (() -> Void)?

    override var canBecomeKey: Bool { !ignoresMouseEvents }

    override func becomeKey() {
        hasTakenKeyboardFocus = true
        super.becomeKey()
        onBecomeKey?()
    }
}

private final class OverlayTextView: NSTextView {
    var onBeginEditing: (() -> Void)?
    var onChange: ((String) -> Void)?

    override var needsPanelToBecomeKey: Bool { isEditable }

    override func becomeFirstResponder() -> Bool {
        let became = super.becomeFirstResponder()
        if became && isEditable && window?.isKeyWindow == true {
            onBeginEditing?()
        }
        return became
    }

    override func setMarkedText(_ string: Any, selectedRange: NSRange, replacementRange: NSRange) {
        super.setMarkedText(string, selectedRange: selectedRange, replacementRange: replacementRange)
        if isEditable {
            onBeginEditing?()
        }
    }

    override func didChangeText() {
        super.didChangeText()
        onBeginEditing?()
        onChange?(string)
    }
}

private final class RecognitionIndicatorView: NSView {
    enum Mode {
        case listening
        case countdown(duration: TimeInterval)
        case paused
        case error
    }

    private let barLayers = (0..<3).map { _ in CALayer() }
    private let ringLayer = CAShapeLayer()
    private let xLayers = (0..<2).map { _ in CAShapeLayer() }
    private var isListeningMode = true
    private var levelTimer: Timer?
    private var lastTick: CFTimeInterval = CACurrentMediaTime()
    private var phase: CGFloat = 0
    private var targetLevel: CGFloat = 0
    private var smoothLevel: CGFloat = 0
    private let restingBarHeights: [CGFloat] = [8, 13, 8]

    override init(frame frameRect: NSRect) {
        super.init(frame: frameRect)
        setup()
    }

    required init?(coder: NSCoder) {
        super.init(coder: coder)
        setup()
    }

    deinit {
        levelTimer?.invalidate()
    }

    override func layout() {
        super.layout()
        layoutBars()
    }

    func setMode(_ mode: Mode) {
        switch mode {
        case .listening:
            showListeningBars()
        case .countdown(let duration):
            showCountdown(duration: duration)
        case .paused:
            showRing()
        case .error:
            showErrorCircle()
        }
    }

    func setAudioLevel(_ level: CGFloat) {
        guard isListeningMode else { return }
        let clamped = max(0, min(1, level))
        targetLevel = clamped
        if clamped > 0.008 || smoothLevel > 0.008 {
            ensureLevelTimerRunning()
        }
    }

    func stopListeningAnimation() {
        levelTimer?.invalidate()
        levelTimer = nil
        targetLevel = 0
        smoothLevel = 0
        applyBarHeights(restingBarHeights)
    }

    func pauseCountdown() {
        let progress = ringLayer.presentation()?.strokeEnd ?? ringLayer.strokeEnd
        ringLayer.removeAnimation(forKey: "countdown")
        ringLayer.strokeEnd = progress
    }

    private func setup() {
        wantsLayer = true
        layer?.masksToBounds = false
        ringLayer.fillColor = NSColor.clear.cgColor
        ringLayer.strokeColor = NSColor.black.withAlphaComponent(0.34).cgColor
        ringLayer.lineCap = .round
        ringLayer.lineWidth = 3
        ringLayer.isHidden = true
        layer?.addSublayer(ringLayer)
        for xLayer in xLayers {
            xLayer.strokeColor = NSColor.black.withAlphaComponent(0.34).cgColor
            xLayer.lineCap = .round
            xLayer.lineWidth = 3
            xLayer.isHidden = true
            layer?.addSublayer(xLayer)
        }
        for bar in barLayers {
            bar.backgroundColor = NSColor.black.withAlphaComponent(0.34).cgColor
            bar.cornerRadius = 2
            layer?.addSublayer(bar)
        }
        layoutBars()
    }

    private func layoutBars() {
        let size = min(bounds.width, bounds.height)
        let ringBounds = CGRect(
            x: bounds.midX - size / 2,
            y: bounds.midY - size / 2,
            width: size,
            height: size
        )
        let ringInset: CGFloat = 5
        ringLayer.frame = bounds
        ringLayer.path = CGPath(
            ellipseIn: ringBounds.insetBy(dx: ringInset, dy: ringInset),
            transform: nil
        )
        for xLayer in xLayers {
            xLayer.frame = bounds
        }
        let xInset = size * 0.34
        let xRect = ringBounds.insetBy(dx: xInset, dy: xInset)
        let firstPath = CGMutablePath()
        firstPath.move(to: CGPoint(x: xRect.minX, y: xRect.minY))
        firstPath.addLine(to: CGPoint(x: xRect.maxX, y: xRect.maxY))
        xLayers[0].path = firstPath

        let secondPath = CGMutablePath()
        secondPath.move(to: CGPoint(x: xRect.minX, y: xRect.maxY))
        secondPath.addLine(to: CGPoint(x: xRect.maxX, y: xRect.minY))
        xLayers[1].path = secondPath

        applyBarHeights(currentBarHeights())
    }

    private func currentBarHeights() -> [CGFloat] {
        guard smoothLevel > 0.008 else { return restingBarHeights }
        let s = smoothLevel
        let h0 = restingBarHeights[0] + s * (6.0 + 4.5 * (0.5 + 0.5 * sin(phase)))
        let h1 = restingBarHeights[1] + s * (8.0 + 4.5 * (0.5 + 0.5 * sin(phase + 1.4)))
        let h2 = restingBarHeights[2] + s * (6.0 + 4.5 * (0.5 + 0.5 * sin(phase + 2.8)))
        return [h0, h1, h2]
    }

    private func applyBarHeights(_ heights: [CGFloat]) {
        let barWidth: CGFloat = 4
        let spacing: CGFloat = 4
        let totalWidth = CGFloat(barLayers.count) * barWidth + CGFloat(barLayers.count - 1) * spacing
        let startX = bounds.midX - totalWidth / 2

        CATransaction.begin()
        CATransaction.setDisableActions(true)
        for (index, bar) in barLayers.enumerated() {
            let height = heights[index]
            let x = startX + CGFloat(index) * (barWidth + spacing)
            bar.opacity = 1
            bar.transform = CATransform3DIdentity
            bar.frame = CGRect(x: x, y: bounds.midY - height / 2, width: barWidth, height: height)
            bar.anchorPoint = CGPoint(x: 0.5, y: 0.5)
        }
        CATransaction.commit()
    }

    private func ensureLevelTimerRunning() {
        guard levelTimer == nil else { return }
        lastTick = CACurrentMediaTime()
        let t = Timer(timeInterval: 1.0 / 60.0, repeats: true) { [weak self] _ in
            self?.stepBars()
        }
        RunLoop.main.add(t, forMode: .common)
        levelTimer = t
    }

    private func stepBars() {
        let now = CACurrentMediaTime()
        let dt = min(0.05, CGFloat(now - lastTick))
        lastTick = now

        let ease: CGFloat = targetLevel > smoothLevel ? 0.36 : 0.16
        smoothLevel += (targetLevel - smoothLevel) * ease
        targetLevel *= 0.88

        if smoothLevel < 0.008 && targetLevel < 0.008 {
            smoothLevel = 0
            targetLevel = 0
            applyBarHeights(restingBarHeights)
            levelTimer?.invalidate()
            levelTimer = nil
            return
        }

        phase += dt * (5.5 + smoothLevel * 5.5)
        applyBarHeights(currentBarHeights())
    }

    private func showListeningBars() {
        isListeningMode = true
        ringLayer.removeAnimation(forKey: "countdown")
        ringLayer.isHidden = true
        setXLayersHidden(true)
        for bar in barLayers {
            bar.isHidden = false
        }
        applyBarHeights(currentBarHeights())
    }

    private func showRing() {
        isListeningMode = false
        stopListeningAnimation()
        for bar in barLayers {
            bar.isHidden = true
        }
        setXLayersHidden(true)

        ringLayer.removeAnimation(forKey: "countdown")
        ringLayer.isHidden = false
        ringLayer.strokeEnd = 1
    }

    private func showCountdown(duration: TimeInterval) {
        showRing()
        let animation = CABasicAnimation(keyPath: "strokeEnd")
        animation.fromValue = 1
        animation.toValue = 0
        animation.duration = duration
        animation.timingFunction = CAMediaTimingFunction(name: .linear)
        animation.fillMode = .forwards
        animation.isRemovedOnCompletion = false
        ringLayer.add(animation, forKey: "countdown")
    }

    private func showErrorCircle() {
        isListeningMode = false
        stopListeningAnimation()
        for bar in barLayers {
            bar.isHidden = true
        }
        ringLayer.removeAnimation(forKey: "countdown")
        ringLayer.isHidden = false
        ringLayer.strokeEnd = 1
        setXLayersHidden(false)
    }

    private func setXLayersHidden(_ isHidden: Bool) {
        for xLayer in xLayers {
            xLayer.isHidden = isHidden
        }
    }
}

final class BatteryIndicatorView: NSView {
    static let lowBatteryThreshold = 20
    static let iconSize = NSSize(width: 16, height: 8)
    static let normalColor = NSColor.black.withAlphaComponent(0.40)
    static let normalTrackColor = NSColor.black.withAlphaComponent(0.18)
    static let lowBatteryColor = NSColor(calibratedRed: 0.90, green: 0.18, blue: 0.16, alpha: 0.92)
    static let lowBatteryTrackColor = NSColor(calibratedRed: 0.90, green: 0.18, blue: 0.16, alpha: 0.24)

    var status: DeviceBatteryStatus? {
        didSet {
            guard oldValue != status else { return }
            updateAccessibility()
            needsDisplay = true
        }
    }

    var isLowBattery: Bool {
        guard let status else { return false }
        return !status.charging && status.percent < Self.lowBatteryThreshold
    }

    var isCharging: Bool {
        status?.charging ?? false
    }

    var fillRatio: CGFloat {
        guard let status else { return 0 }
        let clamped = max(0, min(100, status.percent))
        return CGFloat(clamped) / 100.0
    }

    var tintColor: NSColor {
        isLowBattery ? Self.lowBatteryColor : Self.normalColor
    }

    private var trackColor: NSColor {
        isLowBattery ? Self.lowBatteryTrackColor : Self.normalTrackColor
    }

    override init(frame frameRect: NSRect) {
        super.init(frame: frameRect)
        setAccessibilityElement(true)
        setAccessibilityRole(.levelIndicator)
    }

    required init?(coder: NSCoder) {
        fatalError("init(coder:) has not been implemented")
    }

    override var intrinsicContentSize: NSSize {
        Self.iconSize
    }

    override func draw(_ dirtyRect: NSRect) {
        guard let status, let context = NSGraphicsContext.current?.cgContext else { return }

        let mainColor = tintColor.cgColor
        let bodyRect = CGRect(x: 0.0, y: 0.0, width: 14.0, height: 8.0)
        let capRect = CGRect(x: 14.7, y: 2.5, width: 1.3, height: 3.0)
        let bodyPath = CGPath(roundedRect: bodyRect, cornerWidth: 2.0, cornerHeight: 2.0, transform: nil)

        context.saveGState()
        context.beginTransparencyLayer(auxiliaryInfo: nil)

        // Positive terminal cap
        let capPath = CGPath(roundedRect: capRect, cornerWidth: 0.65, cornerHeight: 0.65, transform: nil)
        context.setFillColor(mainColor)
        context.addPath(capPath)
        context.fillPath()

        if status.charging {
            // Solid battery body with crisp cutout lightning bolt
            context.setFillColor(mainColor)
            context.addPath(bodyPath)
            context.fillPath()

            let boltPath = makeChargingBoltPath()
            context.saveGState()
            context.setBlendMode(.clear)
            context.addPath(boltPath)
            context.fillPath()
            context.restoreGState()
        } else {
            // Solid translucent track + solid proportional fill clipped inside
            context.setFillColor(trackColor.cgColor)
            context.addPath(bodyPath)
            context.fillPath()

            let clampedPercent = max(0, min(100, status.percent))
            if clampedPercent > 0 {
                context.saveGState()
                context.addPath(bodyPath)
                context.clip()
                let fillWidth = max(2.0, bodyRect.width * CGFloat(clampedPercent) / 100.0)
                let fillRect = CGRect(x: bodyRect.minX, y: bodyRect.minY, width: fillWidth, height: bodyRect.height)
                context.setFillColor(mainColor)
                context.fill(fillRect)
                context.restoreGState()
            }
        }

        context.endTransparencyLayer()
        context.restoreGState()
    }

    private func makeChargingBoltPath() -> CGPath {
        let path = CGMutablePath()
        path.move(to: CGPoint(x: 7.8, y: 7.0))
        path.addLine(to: CGPoint(x: 5.0, y: 3.85))
        path.addLine(to: CGPoint(x: 6.85, y: 3.85))
        path.addLine(to: CGPoint(x: 6.2, y: 1.0))
        path.addLine(to: CGPoint(x: 9.0, y: 4.15))
        path.addLine(to: CGPoint(x: 7.15, y: 4.15))
        path.closeSubpath()
        return path
    }

    private func updateAccessibility() {
        guard let status else {
            setAccessibilityLabel(nil)
            return
        }
        if status.charging {
            setAccessibilityLabel("Battery \(status.percent) percent, charging")
        } else if isLowBattery {
            setAccessibilityLabel("Battery \(status.percent) percent, low")
        } else {
            setAccessibilityLabel("Battery \(status.percent) percent")
        }
    }
}

private final class CenteredWaveformView: NSView {
    private enum VisualMode {
        case wave
        case countdown
        case error
    }

    private var timer: Timer?
    private var lastTick: CFTimeInterval = CACurrentMediaTime()
    private var visualMode: VisualMode = .wave
    private var wavePhase: CGFloat = 0
    private var targetAudioLevel: CGFloat = 0
    private var smoothAudioLevel: CGFloat = 0
    private var pullProgress: CGFloat = 0
    private var targetDockProgress: CGFloat = 0
    private var dockProgress: CGFloat = 0
    private var countdownDuration: TimeInterval = 0
    private var countdownStartTime: CFTimeInterval = 0
    private var countdownRemaining: CGFloat = 1
    private var countdownPaused = false
    private var countdownMorphProgress: CGFloat = 0
    private var lastDrawnActivity: CGFloat = 0

    override init(frame frameRect: NSRect) {
        super.init(frame: frameRect)
        wantsLayer = true
    }

    required init?(coder: NSCoder) {
        super.init(coder: coder)
        wantsLayer = true
    }

    deinit {
        timer?.invalidate()
    }

    func setActive(_ active: Bool) {
        if active {
            if timer == nil {
                lastTick = CACurrentMediaTime()
                let t = Timer(timeInterval: 1.0 / 60.0, repeats: true) { [weak self] _ in
                    self?.step()
                }
                RunLoop.main.add(t, forMode: .common)
                timer = t
            }
            needsDisplay = true
        } else {
            timer?.invalidate()
            timer = nil
            targetAudioLevel = 0
            smoothAudioLevel = 0
            pullProgress = 0
            lastDrawnActivity = 0
        }
    }

    func resetVisualState() {
        visualMode = .wave
        targetAudioLevel = 0
        smoothAudioLevel = 0
        pullProgress = 0
        targetDockProgress = 0
        dockProgress = 0
        countdownDuration = 0
        countdownRemaining = 1
        countdownPaused = false
        countdownMorphProgress = 0
        lastDrawnActivity = 0
        needsDisplay = true
    }

    func setAudioLevel(_ level: CGFloat) {
        guard visualMode == .wave else { return }
        targetAudioLevel = max(0, min(1, level))
    }

    func setPullProgress(_ progress: CGFloat) {
        pullProgress = max(0, min(1, progress))
    }

    func setWaveMode(docked: Bool, animated: Bool) {
        visualMode = .wave
        countdownPaused = false
        countdownMorphProgress = 0
        let target: CGFloat = docked ? 1.0 : 0.0
        targetDockProgress = target
        if !animated {
            dockProgress = target
        }
        needsDisplay = true
    }

    func startCountdown(duration: TimeInterval, morphFromWave: Bool) {
        visualMode = .countdown
        targetAudioLevel = 0
        pullProgress = 0
        targetDockProgress = 1.0
        if !morphFromWave {
            dockProgress = 1.0
            smoothAudioLevel = 0
            countdownMorphProgress = 1.0
        } else {
            // Preserve current dockProgress and smoothAudioLevel so the live wave
            // physically settles into a straight line and smoothly morphs into the bar.
            countdownMorphProgress = 0.0
        }
        countdownDuration = max(0.1, duration)
        countdownStartTime = CACurrentMediaTime()
        countdownRemaining = 1.0
        countdownPaused = false
        needsDisplay = true
    }

    func pauseCountdown() {
        countdownPaused = true
        needsDisplay = true
    }

    func setErrorBarMode() {
        visualMode = .error
        targetAudioLevel = 0
        smoothAudioLevel = 0
        targetDockProgress = 1.0
        dockProgress = 1.0
        countdownPaused = false
        needsDisplay = true
    }

    private func step() {
        let now = CACurrentMediaTime()
        let dt = min(0.05, CGFloat(now - lastTick))
        lastTick = now

        let ease: CGFloat = targetAudioLevel > smoothAudioLevel ? 0.36 : 0.20
        smoothAudioLevel += (targetAudioLevel - smoothAudioLevel) * ease
        targetAudioLevel *= 0.88
        if smoothAudioLevel < 0.008 && targetAudioLevel < 0.008 {
            smoothAudioLevel = 0
            targetAudioLevel = 0
        }

        let dockDiff = targetDockProgress - dockProgress
        let dockAnimating = abs(dockDiff) > 0.004
        if dockAnimating {
            dockProgress += dockDiff * 0.22
        } else {
            dockProgress = targetDockProgress
        }

        switch visualMode {
        case .wave:
            let activity = max(smoothAudioLevel, pullProgress * 0.45)
            if activity > 0.001 || dockAnimating {
                if activity > 0.001 {
                    wavePhase += dt * (2.6 + activity * 4.4)
                }
                lastDrawnActivity = activity
                needsDisplay = true
            } else if lastDrawnActivity > 0 {
                lastDrawnActivity = 0
                needsDisplay = true
            }
        case .countdown:
            if countdownMorphProgress < 1.0 {
                countdownMorphProgress = min(1.0, countdownMorphProgress + dt / 0.10)
            }
            if smoothAudioLevel > 0.001 {
                wavePhase += dt * (2.6 + smoothAudioLevel * 4.4)
            }
            if !countdownPaused && countdownDuration > 0 {
                let elapsed = now - countdownStartTime
                let hold = min(0.08, countdownDuration * 0.12)
                let sweepDuration = max(0.05, countdownDuration - hold)
                let sweepElapsed = max(0, elapsed - hold)
                countdownRemaining = max(0, min(1, CGFloat(1.0 - sweepElapsed / sweepDuration)))
                needsDisplay = true
            } else if dockAnimating || countdownMorphProgress < 1.0 || smoothAudioLevel > 0.001 {
                needsDisplay = true
            }
        case .error:
            if dockAnimating {
                needsDisplay = true
            }
        }
    }

    override func draw(_ dirtyRect: NSRect) {
        super.draw(dirtyRect)
        guard let ctx = NSGraphicsContext.current?.cgContext else { return }

        let w = bounds.width
        let h = bounds.height
        let midY = h * 0.5
        let marginX: CGFloat = 10.0
        let span = max(1, w - marginX * 2)

        if visualMode == .error {
            ctx.saveGState()
            ctx.setStrokeColor(NSColor(calibratedRed: 0.88, green: 0.28, blue: 0.28, alpha: 0.68).cgColor)
            ctx.setLineWidth(2.4)
            ctx.setLineCap(.round)
            ctx.move(to: CGPoint(x: marginX, y: midY))
            ctx.addLine(to: CGPoint(x: w - marginX, y: midY))
            ctx.strokePath()
            ctx.restoreGState()
            return
        }

        if visualMode == .countdown {
            let morph = countdownMorphProgress
            let trackAlpha = 0.08 + 0.08 * morph
            let fillAlpha = 0.62 + 0.18 * morph
            let strokeWidth = 2.2 + 0.3 * morph

            // Subtle full-width background track fading in smoothly
            if trackAlpha > 0.005 {
                ctx.saveGState()
                ctx.setStrokeColor(NSColor(calibratedRed: 0.14, green: 0.54, blue: 0.95, alpha: trackAlpha).cgColor)
                ctx.setLineWidth(strokeWidth)
                ctx.setLineCap(.round)
                ctx.move(to: CGPoint(x: marginX, y: midY))
                ctx.addLine(to: CGPoint(x: w - marginX, y: midY))
                ctx.strokePath()
                ctx.restoreGState()
            }

            // Remaining countdown bar — carries any residual voice wave as it flattens out!
            let activeSpan = span * countdownRemaining
            if activeSpan > 0.5 {
                let residualAmp = smoothAudioLevel * 1.65 * (1.0 - 0.68 * dockProgress) * (1.0 - morph) * 10.5
                ctx.saveGState()
                ctx.setStrokeColor(NSColor(calibratedRed: 0.14, green: 0.54, blue: 0.95, alpha: fillAlpha).cgColor)
                ctx.setLineWidth(strokeWidth)
                ctx.setLineCap(.round)
                ctx.setLineJoin(.round)
                if residualAmp <= 0.15 {
                    ctx.move(to: CGPoint(x: marginX, y: midY))
                    ctx.addLine(to: CGPoint(x: marginX + activeSpan, y: midY))
                } else {
                    var first = true
                    var x = marginX
                    let endX = marginX + activeSpan
                    while x <= endX {
                        let t = (x - marginX) / max(1, activeSpan)
                        let env = sin(t * .pi)
                        let y = midY + sin(x * 0.055 - wavePhase) * residualAmp * env * env
                        let pt = CGPoint(x: x, y: y)
                        if first {
                            ctx.move(to: pt)
                            first = false
                        } else {
                            ctx.addLine(to: pt)
                        }
                        x += 2.0
                    }
                }
                ctx.strokePath()
                ctx.restoreGState()
            }
            return
        }

        let activity = max(smoothAudioLevel, pullProgress * 0.45)
        let dock = dockProgress
        let idleAlpha = 0.45 * (1.0 - 0.36 * dock)
        let baseStroke = 2.4 * (1.0 - 0.30 * dock)

        // When silent / thinking, rest as a completely still serene horizontal line.
        if activity <= 0.001 {
            ctx.saveGState()
            ctx.setStrokeColor(NSColor(calibratedRed: 0.14, green: 0.54, blue: 0.95, alpha: idleAlpha).cgColor)
            ctx.setLineWidth(baseStroke)
            ctx.setLineCap(.round)
            ctx.move(to: CGPoint(x: marginX, y: midY))
            ctx.addLine(to: CGPoint(x: w - marginX, y: midY))
            ctx.strokePath()
            ctx.restoreGState()
            return
        }

        let dockAmpMul = 1.0 - 0.68 * dock
        let dockAlphaMul = 1.0 - 0.42 * dock
        let ampScale = activity * 1.65 * dockAmpMul
        let reveal = min(1.0, activity * 3.5)

        struct WaveSpec {
            let amp: CGFloat
            let freq: CGFloat
            let speedMul: CGFloat
            let phase: CGFloat
            let width: CGFloat
            let color: NSColor
        }

        let accentBoost = pullProgress * 0.45
        let specs: [WaveSpec] = [
            WaveSpec(
                amp: 10.5 * ampScale, freq: 0.055, speedMul: 1.0, phase: 0.0, width: baseStroke + (0.6 * (1.0 - 0.5 * dock)) * reveal,
                color: NSColor(
                    calibratedRed: 0.14 - accentBoost * 0.05,
                    green: 0.54 + accentBoost * 0.18,
                    blue: 0.95,
                    alpha: (0.45 + 0.47 * reveal) * dockAlphaMul
                )
            ),
            WaveSpec(
                amp: 7.5 * ampScale, freq: 0.078, speedMul: 1.28, phase: 1.7, width: 2.2 * (1.0 - 0.32 * dock),
                color: NSColor(calibratedRed: 0.38, green: 0.46, blue: 0.96, alpha: 0.55 * reveal * dockAlphaMul)
            ),
            WaveSpec(
                amp: 5.2 * ampScale, freq: 0.095, speedMul: 0.78, phase: 3.1, width: 1.6 * (1.0 - 0.30 * dock),
                color: NSColor(calibratedRed: 0.16, green: 0.76, blue: 0.85, alpha: 0.42 * reveal * dockAlphaMul)
            ),
        ]

        for spec in specs {
            ctx.saveGState()
            ctx.setStrokeColor(spec.color.cgColor)
            ctx.setLineWidth(spec.width)
            ctx.setLineCap(.round)
            ctx.setLineJoin(.round)

            var first = true
            var x = marginX
            while x <= w - marginX {
                let norm = (x - marginX) / span
                let env = sin(norm * .pi)
                let y = midY + sin(x * spec.freq - wavePhase * spec.speedMul + spec.phase) * spec.amp * env * env
                if first {
                    ctx.move(to: CGPoint(x: x, y: y))
                    first = false
                } else {
                    ctx.addLine(to: CGPoint(x: x, y: y))
                }
                x += 2.5
            }
            ctx.strokePath()
            ctx.restoreGState()
        }
    }
}
