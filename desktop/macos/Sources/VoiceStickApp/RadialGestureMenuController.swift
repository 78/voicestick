import AppKit
import QuartzCore

struct GestureMenuContext: Equatable {
    var frontmostAppName: String? = nil
    var isFrontmostPinned: Bool = false
}

/// Non-activating translucent 1D horizontal glass dock HUD for shake-to-open voice-button gestures.
final class RadialGestureMenuController {
    private let panel: NSPanel
    private let horizontalCanvas: HorizontalDockCanvasView
    private var dismissGeneration = 0

    var isVisible: Bool { panel.isVisible }

    init(actions: [RadialGestureAction] = GestureTracker.defaultActions) {
        let slotCount = actions.count + 1
        let width = max(800, CGFloat(slotCount) * 144 + 100)
        let size = NSSize(width: width, height: 316)
        panel = NSPanel(
            contentRect: NSRect(origin: .zero, size: size),
            styleMask: [.borderless, .nonactivatingPanel],
            backing: .buffered,
            defer: false
        )
        panel.isOpaque = false
        panel.backgroundColor = .clear
        panel.hasShadow = false
        panel.ignoresMouseEvents = true
        panel.hidesOnDeactivate = false
        panel.level = .screenSaver
        panel.collectionBehavior = [.canJoinAllSpaces, .fullScreenAuxiliary, .transient]
        panel.animationBehavior = .none

        horizontalCanvas = HorizontalDockCanvasView(
            frame: NSRect(origin: .zero, size: size),
            actions: actions
        )
        panel.contentView = horizontalCanvas
    }

    func show(
        pointerNormalized: CGPoint,
        selectedIndex: Int?,
        context: GestureMenuContext = GestureMenuContext()
    ) {
        dismissGeneration += 1
        positionOnActiveScreen()
        horizontalCanvas.beginPresentation(
            pointerNormalized: pointerNormalized,
            selectedIndex: selectedIndex,
            context: context
        )
        panel.alphaValue = 1
        if !panel.isVisible {
            panel.orderFrontRegardless()
        }
    }

    func update(pointerNormalized: CGPoint, selectedIndex: Int?) {
        guard panel.isVisible else { return }
        horizontalCanvas.update(pointerNormalized: pointerNormalized, selectedIndex: selectedIndex)
    }

    func dismiss(confirming selectedIndex: Int? = nil) {
        guard panel.isVisible else { return }
        dismissGeneration += 1
        let generation = dismissGeneration
        horizontalCanvas.beginDismiss(confirming: selectedIndex)
        let delay: TimeInterval = selectedIndex != nil ? 0.20 : 0.12
        DispatchQueue.main.asyncAfter(deadline: .now() + delay) { [weak self] in
            guard let self, self.dismissGeneration == generation else { return }
            self.horizontalCanvas.stopLoop()
            self.panel.orderOut(nil)
        }
    }

    func hideImmediately() {
        dismissGeneration += 1
        horizontalCanvas.stopLoop()
        panel.orderOut(nil)
    }

    private func positionOnActiveScreen() {
        let mouseLocation = NSEvent.mouseLocation
        let screen = NSScreen.screens.first(where: { NSMouseInRect(mouseLocation, $0.frame, false) })
            ?? NSScreen.main
            ?? NSScreen.screens.first
        guard let screen else { return }
        let frame = screen.visibleFrame
        let size = panel.frame.size
        let origin = NSPoint(
            x: round(frame.midX - size.width * 0.5),
            y: round(frame.midY - size.height * 0.5)
        )
        panel.setFrameOrigin(origin)
    }
}

private extension RadialGestureAction {
    func displayTitle(in context: GestureMenuContext) -> String {
        if self == .toggleRememberApp && context.isFrontmostPinned {
            return "Unpin App"
        }
        return title
    }

    func displaySubtitle(in context: GestureMenuContext) -> String {
        if self == .toggleRememberApp {
            if context.isFrontmostPinned {
                return context.frontmostAppName.map { "Remove \($0)" } ?? "Remove Saved"
            }
            return context.frontmostAppName.map { "Save \($0)" } ?? "Save Current"
        }
        return subtitle
    }

    func displaySymbolName(in context: GestureMenuContext) -> String {
        if self == .toggleRememberApp && context.isFrontmostPinned {
            return "pin.slash.circle"
        }
        return symbolName
    }

    func displayAccentColor(in context: GestureMenuContext) -> NSColor {
        if self == .toggleRememberApp && context.isFrontmostPinned {
            return NSColor(calibratedRed: 0.96, green: 0.42, blue: 0.42, alpha: 1)
        }
        return accentColor
    }

    var accentColor: NSColor {
        switch self {
        case .openGames:
            return NSColor(calibratedRed: 0.98, green: 0.56, blue: 0.24, alpha: 1)
        case .switchApp:
            return NSColor(calibratedRed: 0.20, green: 0.83, blue: 0.60, alpha: 1)
        case .toggleTranslate:
            return NSColor(calibratedRed: 0.75, green: 0.52, blue: 0.99, alpha: 1)
        case .restoreLastInput:
            return NSColor(calibratedRed: 0.98, green: 0.75, blue: 0.14, alpha: 1)
        case .toggleRememberApp:
            return NSColor(calibratedRed: 0.22, green: 0.74, blue: 0.97, alpha: 1)
        case .openChrome:
            return NSColor(calibratedRed: 0.28, green: 0.56, blue: 0.98, alpha: 1)
        }
    }
}

private final class HorizontalDockCanvasView: NSView {
    private let actions: [RadialGestureAction]

    private let tileSize = NSSize(width: 126, height: 126)
    private let tileSpacing: CGFloat = 144
    private let trackY: CGFloat = 78

    private var timer: Timer?
    private var targetPointerX: CGFloat = 0
    private var currentPointerX: CGFloat = 0
    private var selectedIndex: Int?
    private var confirmedIndex: Int?
    private var openProgress: CGFloat = 0
    private var targetOpenProgress: CGFloat = 0
    private var menuContext = GestureMenuContext()

    // Symmetric slots around center Cancel: [0..<half] = left actions, [half] = Cancel, [half+1...] = right actions
    private var slotViews: [DockSlotTileView] = []
    private var slotScales: [CGFloat] = []
    private var slotAlphas: [CGFloat] = []
    private var slotLiftY: [CGFloat] = []

    private let headerLabel = NSTextField(labelWithString: "◀   MOVE LEFT / RIGHT   ▶")
    private let footerLabel = NSTextField(labelWithString: "")

    init(frame frameRect: NSRect, actions: [RadialGestureAction]) {
        self.actions = actions
        super.init(frame: frameRect)
        wantsLayer = true
        layer?.masksToBounds = false

        headerLabel.font = .systemFont(ofSize: 13.5, weight: .bold)
        headerLabel.textColor = NSColor.white.withAlphaComponent(0.65)
        headerLabel.alignment = .center
        headerLabel.translatesAutoresizingMaskIntoConstraints = false

        footerLabel.font = .systemFont(ofSize: 21, weight: .bold)
        footerLabel.textColor = NSColor.white.withAlphaComponent(0.95)
        footerLabel.alignment = .center
        footerLabel.translatesAutoresizingMaskIntoConstraints = false

        addSubview(headerLabel)
        addSubview(footerLabel)
        NSLayoutConstraint.activate([
            headerLabel.topAnchor.constraint(equalTo: topAnchor, constant: 18),
            headerLabel.centerXAnchor.constraint(equalTo: centerXAnchor),
            footerLabel.bottomAnchor.constraint(equalTo: bottomAnchor, constant: -20),
            footerLabel.centerXAnchor.constraint(equalTo: centerXAnchor),
        ])

        buildSlotViews()
    }

    required init?(coder: NSCoder) { fatalError() }

    deinit {
        stopLoop()
    }

    private func buildSlotViews() {
        let half = actions.count / 2
        var views: [DockSlotTileView] = []
        for i in 0..<half {
            views.append(DockSlotTileView(action: actions[i], isCancel: false))
        }
        views.append(DockSlotTileView(action: nil, isCancel: true))
        for i in half..<actions.count {
            views.append(DockSlotTileView(action: actions[i], isCancel: false))
        }
        for v in views {
            v.frame = NSRect(origin: .zero, size: tileSize)
            addSubview(v)
        }
        slotViews = views
        slotScales = Array(repeating: 0.72, count: views.count)
        slotAlphas = Array(repeating: 0.0, count: views.count)
        slotLiftY = Array(repeating: 0.0, count: views.count)
    }

    private func visualSlotIndex(for actionIndex: Int?) -> Int {
        let half = actions.count / 2
        guard let idx = actionIndex, actions.indices.contains(idx) else { return half }
        return idx < half ? idx : (idx + 1)
    }

    func beginPresentation(
        pointerNormalized: CGPoint,
        selectedIndex: Int?,
        context: GestureMenuContext
    ) {
        self.menuContext = context
        self.targetPointerX = max(-1, min(1, pointerNormalized.x))
        self.currentPointerX = targetPointerX * 0.5
        self.selectedIndex = selectedIndex
        self.confirmedIndex = nil
        self.openProgress = 0.08
        self.targetOpenProgress = 1.0
        for i in 0..<slotViews.count {
            slotScales[i] = 0.72
            slotAlphas[i] = 0.0
            slotLiftY[i] = -8.0
            slotViews[i].applyContext(context)
        }
        updateCopy()
        startLoop()
    }

    func update(pointerNormalized: CGPoint, selectedIndex: Int?) {
        self.targetPointerX = max(-1, min(1, pointerNormalized.x))
        if self.selectedIndex != selectedIndex {
            self.selectedIndex = selectedIndex
            updateCopy()
        }
    }

    func beginDismiss(confirming selectedIndex: Int?) {
        self.confirmedIndex = selectedIndex
        self.targetOpenProgress = 0.0
    }

    func stopLoop() {
        timer?.invalidate()
        timer = nil
    }

    private func startLoop() {
        guard timer == nil else { return }
        let t = Timer(timeInterval: 1.0 / 60.0, repeats: true) { [weak self] _ in
            self?.stepAnimation()
        }
        RunLoop.main.add(t, forMode: .common)
        timer = t
    }

    private func updateCopy() {
        if let idx = selectedIndex, actions.indices.contains(idx) {
            let action = actions[idx]
            let title = action.displayTitle(in: menuContext)
            let subtitle = action.displaySubtitle(in: menuContext)
            let accent = action.displayAccentColor(in: menuContext)
            footerLabel.stringValue = "Release  →  \(title) · \(subtitle)"
            footerLabel.textColor = accent.blended(withFraction: 0.35, of: .white) ?? .white
        } else {
            footerLabel.stringValue = "Release to Cancel  ·  Move Left or Right"
            footerLabel.textColor = NSColor.white.withAlphaComponent(0.76)
        }
    }

    private func stepAnimation() {
        let openEase: CGFloat = targetOpenProgress > openProgress ? 0.30 : 0.32
        openProgress += (targetOpenProgress - openProgress) * openEase
        currentPointerX += (targetPointerX - currentPointerX) * 0.36

        headerLabel.alphaValue = openProgress
        footerLabel.alphaValue = openProgress

        let activeVisual = visualSlotIndex(for: selectedIndex)
        let confirmedVisual = confirmedIndex.map { visualSlotIndex(for: $0) }
        let half = actions.count / 2
        let cx = bounds.midX
        let baseY: CGFloat = 182

        for i in 0..<slotViews.count {
            let isConfirmed = (confirmedVisual == i)
            let isSelected = (activeVisual == i) && confirmedVisual == nil
            let isCancelSlot = (i == half)

            let desiredScale: CGFloat
            let desiredAlpha: CGFloat
            let desiredLift: CGFloat
            if isConfirmed {
                desiredScale = 1.28
                desiredAlpha = max(0, openProgress)
                desiredLift = 14
            } else if targetOpenProgress < 0.5 {
                desiredScale = 0.72
                desiredAlpha = 0
                desiredLift = -8
            } else if isSelected {
                desiredScale = isCancelSlot ? 1.10 : 1.18
                desiredAlpha = 1.0
                desiredLift = isCancelSlot ? 4 : 10
            } else {
                desiredScale = 0.92
                desiredAlpha = isCancelSlot ? 0.66 : 0.64
                desiredLift = 0
            }

            slotScales[i] += (desiredScale - slotScales[i]) * 0.28
            slotAlphas[i] += (desiredAlpha - slotAlphas[i]) * 0.26
            slotLiftY[i] += (desiredLift - slotLiftY[i]) * 0.28

            let offsetIndex = CGFloat(i - half)
            let tx = cx + offsetIndex * tileSpacing * (0.86 + 0.14 * openProgress)
            let ty = baseY + slotLiftY[i]

            let view = slotViews[i]
            view.frame = NSRect(
                x: tx - tileSize.width * 0.5,
                y: ty - tileSize.height * 0.5,
                width: tileSize.width,
                height: tileSize.height
            )
            view.alphaValue = slotAlphas[i]
            view.setHighlighted(isSelected || isConfirmed, scale: slotScales[i])
        }

        needsDisplay = true
    }

    override func draw(_ dirtyRect: NSRect) {
        super.draw(dirtyRect)
        guard openProgress > 0.01, let ctx = NSGraphicsContext.current?.cgContext else { return }

        let alpha = openProgress
        let insetX: CGFloat = 16
        let insetY: CGFloat = 10
        let containerRect = bounds.insetBy(dx: insetX, dy: insetY)
        let cornerRadius: CGFloat = 38

        // 1. Frosted dark glass dock backdrop
        ctx.saveGState()
        let bgPath = CGPath(roundedRect: containerRect, cornerWidth: cornerRadius, cornerHeight: cornerRadius, transform: nil)
        ctx.addPath(bgPath)
        ctx.setFillColor(NSColor(calibratedRed: 0.05, green: 0.08, blue: 0.16, alpha: 0.88 * alpha).cgColor)
        ctx.fillPath()

        ctx.addPath(bgPath)
        ctx.setStrokeColor(NSColor.white.withAlphaComponent(0.24 * alpha).cgColor)
        ctx.setLineWidth(1.5)
        ctx.strokePath()
        ctx.restoreGState()

        // 2. Horizontal sliding rail + slot ticks + glowing live pointer dot
        let half = max(1, actions.count / 2)
        let halfTrack = CGFloat(half) * tileSpacing
        let cx = bounds.midX
        let leftX = cx - halfTrack
        let rightX = cx + halfTrack

        ctx.saveGState()
        ctx.setStrokeColor(NSColor.white.withAlphaComponent(0.20 * alpha).cgColor)
        ctx.setLineWidth(4.5)
        ctx.setLineCap(.round)
        ctx.move(to: CGPoint(x: leftX, y: trackY))
        ctx.addLine(to: CGPoint(x: rightX, y: trackY))
        ctx.strokePath()

        for i in -half...half {
            let tickX = cx + CGFloat(i) * tileSpacing
            let tickH: CGFloat = (i == 0) ? 11.0 : 7.0
            ctx.setStrokeColor(NSColor.white.withAlphaComponent((i == 0 ? 0.55 : 0.30) * alpha).cgColor)
            ctx.setLineWidth(i == 0 ? 2.5 : 1.75)
            ctx.move(to: CGPoint(x: tickX, y: trackY - tickH * 0.5))
            ctx.addLine(to: CGPoint(x: tickX, y: trackY + tickH * 0.5))
            ctx.strokePath()
        }

        let accent = selectedIndex.flatMap {
            actions.indices.contains($0) ? actions[$0].displayAccentColor(in: menuContext) : nil
        } ?? NSColor.white.withAlphaComponent(0.88)
        let dotX = cx + currentPointerX * halfTrack
        if abs(dotX - cx) > 3 {
            ctx.setStrokeColor(accent.withAlphaComponent(0.82 * alpha).cgColor)
            ctx.setLineWidth(5.5)
            ctx.move(to: CGPoint(x: cx, y: trackY))
            ctx.addLine(to: CGPoint(x: dotX, y: trackY))
            ctx.strokePath()
        }

        let glowR: CGFloat = 16
        ctx.setFillColor(accent.withAlphaComponent(0.42 * alpha).cgColor)
        ctx.fillEllipse(in: CGRect(x: dotX - glowR, y: trackY - glowR, width: glowR * 2, height: glowR * 2))
        let dotR: CGFloat = 8
        ctx.setFillColor(NSColor.white.withAlphaComponent(0.98 * alpha).cgColor)
        ctx.fillEllipse(in: CGRect(x: dotX - dotR, y: trackY - dotR, width: dotR * 2, height: dotR * 2))
        ctx.restoreGState()
    }
}

private final class DockSlotTileView: NSView {
    private let action: RadialGestureAction?
    private let isCancel: Bool
    private let iconView = NSImageView()
    private let titleLabel = NSTextField(labelWithString: "")
    private var currentAccentColor: NSColor?
    private var isHighlighted = false

    init(action: RadialGestureAction?, isCancel: Bool) {
        self.action = action
        self.isCancel = isCancel
        super.init(frame: NSRect(x: 0, y: 0, width: 126, height: 126))
        wantsLayer = true
        layer?.cornerRadius = isCancel ? 63 : 28
        layer?.masksToBounds = false
        layer?.borderWidth = 2.0
        layer?.backgroundColor = NSColor(calibratedRed: 0.09, green: 0.13, blue: 0.24, alpha: 0.78).cgColor
        layer?.borderColor = NSColor.white.withAlphaComponent(0.24).cgColor

        currentAccentColor = action?.accentColor
        let symbolName = isCancel ? "xmark" : (action?.symbolName ?? "circle")
        let symConfig = NSImage.SymbolConfiguration(pointSize: isCancel ? 30 : 34, weight: .bold)
        let img = NSImage(systemSymbolName: symbolName, accessibilityDescription: action?.title ?? "Cancel")?
            .withSymbolConfiguration(symConfig)
        img?.isTemplate = true
        iconView.image = img
        iconView.contentTintColor = isCancel ? NSColor.white.withAlphaComponent(0.88) : .white
        iconView.translatesAutoresizingMaskIntoConstraints = false

        titleLabel.stringValue = isCancel ? "Cancel" : (action?.title ?? "")
        titleLabel.font = .systemFont(ofSize: 16, weight: .bold)
        titleLabel.textColor = NSColor.white.withAlphaComponent(0.96)
        titleLabel.alignment = .center
        titleLabel.lineBreakMode = .byTruncatingTail
        titleLabel.translatesAutoresizingMaskIntoConstraints = false

        addSubview(iconView)
        addSubview(titleLabel)
        NSLayoutConstraint.activate([
            iconView.centerXAnchor.constraint(equalTo: centerXAnchor),
            iconView.centerYAnchor.constraint(equalTo: centerYAnchor, constant: -15),
            iconView.widthAnchor.constraint(equalToConstant: 44),
            iconView.heightAnchor.constraint(equalToConstant: 44),
            titleLabel.topAnchor.constraint(equalTo: iconView.bottomAnchor, constant: 8),
            titleLabel.leadingAnchor.constraint(equalTo: leadingAnchor, constant: 6),
            titleLabel.trailingAnchor.constraint(equalTo: trailingAnchor, constant: -6),
        ])
    }

    required init?(coder: NSCoder) { fatalError() }

    func applyContext(_ context: GestureMenuContext) {
        guard let action, !isCancel else { return }
        let title = action.displayTitle(in: context)
        let symbolName = action.displaySymbolName(in: context)
        let accent = action.displayAccentColor(in: context)
        currentAccentColor = accent
        titleLabel.stringValue = title
        let symConfig = NSImage.SymbolConfiguration(pointSize: 34, weight: .bold)
        let img = (NSImage(systemSymbolName: symbolName, accessibilityDescription: title)
            ?? NSImage(systemSymbolName: "pin.slash", accessibilityDescription: title))?
            .withSymbolConfiguration(symConfig)
        img?.isTemplate = true
        iconView.image = img
        if isHighlighted {
            applyHighlightStyle(highlighted: true)
        }
    }

    private func applyHighlightStyle(highlighted: Bool) {
        if highlighted {
            if let accent = currentAccentColor {
                layer?.backgroundColor = accent
                    .blended(withFraction: 0.56, of: NSColor(calibratedRed: 0.05, green: 0.08, blue: 0.16, alpha: 1))?
                    .withAlphaComponent(0.94).cgColor
                layer?.borderColor = accent.cgColor
                layer?.shadowColor = accent.cgColor
                layer?.shadowOpacity = 0.65
                layer?.shadowRadius = 16
                layer?.shadowOffset = .zero
            } else {
                layer?.backgroundColor = NSColor.white.withAlphaComponent(0.18).cgColor
                layer?.borderColor = NSColor.white.withAlphaComponent(0.65).cgColor
                layer?.shadowColor = NSColor.white.cgColor
                layer?.shadowOpacity = 0.25
                layer?.shadowRadius = 12
                layer?.shadowOffset = .zero
            }
        } else {
            layer?.backgroundColor = NSColor(calibratedRed: 0.09, green: 0.13, blue: 0.24, alpha: 0.78).cgColor
            layer?.borderColor = NSColor.white.withAlphaComponent(0.20).cgColor
            layer?.shadowColor = NSColor.black.cgColor
            layer?.shadowOpacity = 0.20
            layer?.shadowRadius = 8
            layer?.shadowOffset = CGSize(width: 0, height: -3)
        }
    }

    func setHighlighted(_ highlighted: Bool, scale: CGFloat) {
        if isHighlighted != highlighted {
            isHighlighted = highlighted
            applyHighlightStyle(highlighted: highlighted)
        }
        guard let layer else { return }
        let cx = bounds.midX
        let cy = bounds.midY
        var t = CATransform3DIdentity
        t = CATransform3DTranslate(t, cx, cy, 0)
        t = CATransform3DScale(t, scale, scale, 1)
        t = CATransform3DTranslate(t, -cx, -cy, 0)
        CATransaction.begin()
        CATransaction.setDisableActions(true)
        layer.transform = t
        CATransaction.commit()
    }
}
