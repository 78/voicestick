import AppKit
import ApplicationServices
import Foundation

struct SavedFieldFingerprint: Codable, Equatable {
    let role: String
    let subrole: String
    let identifier: String
    let descriptionText: String
    let title: String
}

struct SavedInputTarget: Codable, Equatable {
    let bundleIdentifier: String
    let appName: String
    let windowTitle: String
    let field: SavedFieldFingerprint?
}

final class AppSwitcher {
    enum ToggleResult: Equatable {
        case added(appName: String, capturedField: Bool)
        case removed(appName: String)
        case unavailable
    }

    enum SwitchResult: Equatable {
        case switched(appName: String)
        case alreadyOnlyRunning(appName: String)
        case noRunningTargets
    }

    private struct RuntimeHandle {
        var pid: pid_t
        var window: AXUIElement?
        var element: AXUIElement?
    }

    private static let textRoles: Set<String> = ["AXTextArea", "AXTextField", "AXComboBox"]

    private let storageURL: URL
    private(set) var savedTargets: [SavedInputTarget] = []
    private var runtimeHandles: [String: RuntimeHandle] = [:]
    private var lastSwitchedBundleID: String?

    var onTargetsChanged: (([SavedInputTarget]) -> Void)?

    static var defaultStorageURL: URL {
        AppConfig.configDirectory.appendingPathComponent("saved_input_targets.json")
    }

    init(storageURL: URL = defaultStorageURL) {
        self.storageURL = storageURL
        load()
    }

    struct FrontmostPinState: Equatable {
        let appName: String
        let isPinned: Bool
    }

    func frontmostPinState() -> FrontmostPinState? {
        guard let app = frontmostExternalApplication(),
              let bundleID = app.bundleIdentifier,
              !bundleID.isEmpty else {
            return nil
        }
        let appName = app.localizedName ?? bundleID
        let isPinned = savedTargets.contains { $0.bundleIdentifier == bundleID }
        return FrontmostPinState(appName: appName, isPinned: isPinned)
    }

    func toggleRememberFrontmost() -> ToggleResult {
        guard let app = frontmostExternalApplication(),
              let bundleID = app.bundleIdentifier,
              !bundleID.isEmpty else {
            return .unavailable
        }
        let appName = app.localizedName ?? bundleID

        if let index = savedTargets.firstIndex(where: { $0.bundleIdentifier == bundleID }) {
            let removed = savedTargets.remove(at: index)
            runtimeHandles.removeValue(forKey: bundleID)
            if lastSwitchedBundleID == bundleID {
                lastSwitchedBundleID = nil
            }
            save()
            onTargetsChanged?(savedTargets)
            NSLog("AppSwitcher: removed %@ (%@)", removed.appName, bundleID)
            return .removed(appName: removed.appName)
        }

        let axApp = AXUIElementCreateApplication(app.processIdentifier)
        let windowEl = (axAttribute(axApp, kAXFocusedWindowAttribute) ?? axAttribute(axApp, kAXMainWindowAttribute))
            .map { $0 as! AXUIElement }
        let windowTitle = windowEl.map { axString($0, kAXTitleAttribute) } ?? ""
        let focusedEl = axAttribute(axApp, kAXFocusedUIElementAttribute).map { $0 as! AXUIElement }

        var fingerprint: SavedFieldFingerprint?
        var capturedElement: AXUIElement?
        if let focusedEl {
            let role = axString(focusedEl, kAXRoleAttribute)
            if Self.textRoles.contains(role) {
                capturedElement = focusedEl
                fingerprint = SavedFieldFingerprint(
                    role: role,
                    subrole: axString(focusedEl, kAXSubroleAttribute),
                    identifier: axString(focusedEl, kAXIdentifierAttribute),
                    descriptionText: axString(focusedEl, kAXDescriptionAttribute),
                    title: axString(focusedEl, kAXTitleAttribute)
                )
            }
        }

        let target = SavedInputTarget(
            bundleIdentifier: bundleID,
            appName: appName,
            windowTitle: windowTitle,
            field: fingerprint
        )
        savedTargets.append(target)
        runtimeHandles[bundleID] = RuntimeHandle(
            pid: app.processIdentifier,
            window: windowEl,
            element: capturedElement
        )
        save()
        onTargetsChanged?(savedTargets)
        NSLog("AppSwitcher: saved %@ (%@), capturedField=%@", appName, bundleID, fingerprint != nil ? "true" : "false")
        return .added(appName: appName, capturedField: fingerprint != nil)
    }

    func removeTarget(bundleIdentifier: String) {
        guard let index = savedTargets.firstIndex(where: { $0.bundleIdentifier == bundleIdentifier }) else { return }
        savedTargets.remove(at: index)
        runtimeHandles.removeValue(forKey: bundleIdentifier)
        if lastSwitchedBundleID == bundleIdentifier {
            lastSwitchedBundleID = nil
        }
        save()
        onTargetsChanged?(savedTargets)
    }

    func clearAllTargets() {
        guard !savedTargets.isEmpty else { return }
        savedTargets.removeAll()
        runtimeHandles.removeAll()
        lastSwitchedBundleID = nil
        save()
        onTargetsChanged?(savedTargets)
    }

    func switchToNextRunningTarget() -> SwitchResult {
        let runningTargets: [(SavedInputTarget, NSRunningApplication)] = savedTargets.compactMap { target in
            guard let app = NSRunningApplication.runningApplications(withBundleIdentifier: target.bundleIdentifier).first,
                  !app.isTerminated else {
                return nil
            }
            return (target, app)
        }

        guard !runningTargets.isEmpty else {
            return .noRunningTargets
        }

        let frontBundleID = frontmostExternalApplication()?.bundleIdentifier
        guard let nextBundleID = Self.nextBundleID(
            runningBundleIDs: runningTargets.map { $0.0.bundleIdentifier },
            frontmostBundleID: frontBundleID,
            lastSwitchedBundleID: lastSwitchedBundleID
        ), let chosen = runningTargets.first(where: { $0.0.bundleIdentifier == nextBundleID }) else {
            return .alreadyOnlyRunning(appName: runningTargets[0].0.appName)
        }

        activate(chosen.0, application: chosen.1)
        return .switched(appName: chosen.0.appName)
    }

    static func nextBundleID(
        runningBundleIDs: [String],
        frontmostBundleID: String?,
        lastSwitchedBundleID: String?
    ) -> String? {
        guard !runningBundleIDs.isEmpty else { return nil }
        if let frontmostBundleID, let currentIndex = runningBundleIDs.firstIndex(of: frontmostBundleID) {
            guard runningBundleIDs.count > 1 else { return nil }
            return runningBundleIDs[(currentIndex + 1) % runningBundleIDs.count]
        }
        if let lastSwitchedBundleID, runningBundleIDs.contains(lastSwitchedBundleID) {
            return lastSwitchedBundleID
        }
        return runningBundleIDs[0]
    }

    private func frontmostExternalApplication() -> NSRunningApplication? {
        guard let app = NSWorkspace.shared.frontmostApplication,
              app.processIdentifier != ProcessInfo.processInfo.processIdentifier else {
            return nil
        }
        return app
    }

    private func activate(_ target: SavedInputTarget, application: NSRunningApplication) {
        lastSwitchedBundleID = target.bundleIdentifier
        let axApp = AXUIElementCreateApplication(application.processIdentifier)

        var targetWindow: AXUIElement?
        if let cached = runtimeHandles[target.bundleIdentifier],
           cached.pid == application.processIdentifier,
           let cachedWindow = cached.window,
           !axString(cachedWindow, kAXRoleAttribute).isEmpty {
            targetWindow = cachedWindow
        }
        if targetWindow == nil, let windows = axAttribute(axApp, kAXWindowsAttribute) as? [AXUIElement] {
            targetWindow = windows.first { !target.windowTitle.isEmpty && axString($0, kAXTitleAttribute) == target.windowTitle }
                ?? windows.first
        }

        if let targetWindow, axBool(targetWindow, kAXMinimizedAttribute) {
            AXUIElementSetAttributeValue(targetWindow, kAXMinimizedAttribute as CFString, kCFBooleanFalse)
        }

        _ = application.activate(options: [])
        if let targetWindow {
            AXUIElementPerformAction(targetWindow, kAXRaiseAction as CFString)
        }

        var fieldElement: AXUIElement?
        if let cached = runtimeHandles[target.bundleIdentifier],
           cached.pid == application.processIdentifier,
           let cachedElement = cached.element,
           !axString(cachedElement, kAXRoleAttribute).isEmpty {
            fieldElement = cachedElement
        }
        if fieldElement == nil, let fingerprint = target.field, let targetWindow {
            if let recovered = findMatchingElement(in: targetWindow, fingerprint: fingerprint) {
                fieldElement = recovered
                runtimeHandles[target.bundleIdentifier] = RuntimeHandle(
                    pid: application.processIdentifier,
                    window: targetWindow,
                    element: recovered
                )
            }
        }

        if let fieldElement {
            DispatchQueue.main.asyncAfter(deadline: .now() + 0.04) {
                AXUIElementSetAttributeValue(fieldElement, kAXFocusedAttribute as CFString, kCFBooleanTrue)
            }
        }
    }

    private func load() {
        guard let data = try? Data(contentsOf: storageURL),
              let decoded = try? JSONDecoder().decode([SavedInputTarget].self, from: data) else {
            savedTargets = []
            return
        }
        savedTargets = decoded
    }

    private func save() {
        do {
            try FileManager.default.createDirectory(
                at: storageURL.deletingLastPathComponent(),
                withIntermediateDirectories: true
            )
            let data = try JSONEncoder().encode(savedTargets)
            try data.write(to: storageURL, options: .atomic)
        } catch {
            NSLog("AppSwitcher: failed to save targets: %@", error.localizedDescription)
        }
    }

    private func axAttribute(_ element: AXUIElement, _ attribute: String) -> AnyObject? {
        var value: CFTypeRef?
        return AXUIElementCopyAttributeValue(element, attribute as CFString, &value) == .success ? value : nil
    }

    private func axString(_ element: AXUIElement, _ attribute: String) -> String {
        (axAttribute(element, attribute) as? String) ?? ""
    }

    private func axBool(_ element: AXUIElement, _ attribute: String) -> Bool {
        (axAttribute(element, attribute) as? Bool) ?? false
    }

    private func findMatchingElement(
        in root: AXUIElement,
        fingerprint: SavedFieldFingerprint,
        maxDepth: Int = 12,
        maxNodes: Int = 600
    ) -> AXUIElement? {
        var queue: [(AXUIElement, Int)] = [(root, 0)]
        var visited = 0
        var fallbackRoleMatch: AXUIElement?

        while !queue.isEmpty && visited < maxNodes {
            let (element, depth) = queue.removeFirst()
            visited += 1

            let role = axString(element, kAXRoleAttribute)
            if role == fingerprint.role {
                let identifier = axString(element, kAXIdentifierAttribute)
                let descriptionText = axString(element, kAXDescriptionAttribute)
                if !fingerprint.identifier.isEmpty && identifier == fingerprint.identifier {
                    return element
                }
                if !fingerprint.descriptionText.isEmpty && descriptionText == fingerprint.descriptionText {
                    return element
                }
                if fallbackRoleMatch == nil {
                    var settable: DarwinBoolean = false
                    if AXUIElementIsAttributeSettable(element, kAXFocusedAttribute as CFString, &settable) == .success,
                       settable.boolValue {
                        fallbackRoleMatch = element
                    }
                }
            }

            if depth < maxDepth, let children = axAttribute(element, kAXChildrenAttribute) as? [AXUIElement] {
                for child in children {
                    queue.append((child, depth + 1))
                }
            }
        }
        return fallbackRoleMatch
    }
}
