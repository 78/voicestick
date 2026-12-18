import AppKit
import Foundation
import WebKit

/// Fullscreen borderless macOS window hosting VoiceStick Games in the system WKWebView.
/// Enables unblocked Web Audio playback (`mediaTypesRequiringUserActionForPlayback = []`),
/// hides menu bar & Dock while active, and closes cleanly via stick secondary button,
/// Esc (in Lobby), Cmd+W, or the top-right hover close button.
final class GameWindowController: NSObject, WKScriptMessageHandler, WKNavigationDelegate, NSWindowDelegate {
    private static let messageHandlerName = "voicestickGame"

    var onClose: (() -> Void)?
    var onBridgeOpen: ((Int, String, @escaping (String) -> Void, @escaping (Data) -> Void, @escaping () -> Void) -> Void)?
    var onBridgeSend: ((Int, String) -> Void)?
    var onBridgeClose: ((Int) -> Void)?

    private var window: KeyableBorderlessWindow?
    private var webView: WKWebView?
    private var closeButton: NSButton?
    private var previousFrontmostApp: NSRunningApplication?
    private var keyMonitor: Any?
    private var trackingArea: NSTrackingArea?
    private var pendingBinaryEvaluations = 0
    private var queuedBinaryFrames: [String] = []
    private var queuedBinarySocketID: Int = 0
    private var binaryFlushScheduled = false

    var isVisible: Bool {
        window?.isVisible == true
    }

    var isOnLobbyRoot: Bool {
        guard let url = webView?.url else { return true }
        let path = url.path.lowercased()
        return path.isEmpty || path == "/" || path.hasSuffix("/voicestick-games") ||
            path.hasSuffix("/voicestick-games/") || path.hasSuffix("/voicestick-games/index.html")
    }

    func open(url: URL) {
        if let window, window.isVisible {
            NSApp.activate(ignoringOtherApps: true)
            window.makeKeyAndOrderFront(nil)
            if webView?.url?.absoluteString != url.absoluteString {
                webView?.load(URLRequest(url: url))
            }
            return
        }

        let currentFront = NSWorkspace.shared.frontmostApplication
        if currentFront?.bundleIdentifier != Bundle.main.bundleIdentifier {
            previousFrontmostApp = currentFront
        }

        let screen = NSScreen.screens.first(where: { NSMouseInRect(NSEvent.mouseLocation, $0.frame, false) })
            ?? NSScreen.main
            ?? NSScreen.screens.first
        let frame = screen?.frame ?? NSRect(x: 0, y: 0, width: 1440, height: 900)

        let config = WKWebViewConfiguration()
        config.mediaTypesRequiringUserActionForPlayback = []
        config.defaultWebpagePreferences.allowsContentJavaScript = true
        config.preferences.setValue(true, forKey: "fullScreenEnabled")

        let userContent = WKUserContentController()
        let bridgeScript = WKUserScript(
            source: """
            (function() {
              window.__voicestickNativeShell = true;
              window.voicestickCloseGameWindow = function() {
                try {
                  window.webkit.messageHandlers.\(Self.messageHandlerName).postMessage({ action: 'close' });
                } catch (_) {}
              };

              // In-process WebSocket shim for loopback MotionWebBridge (avoids WebKit HTTPS -> ws:// mixed-content block).
              const NativeWS = window.WebSocket;
              const BRIDGE_PREFIX = 'ws://127.0.0.1:47892';
              const sockets = new Map();
              let nextId = Math.floor(Math.random() * 1000000) * 1000 + 1;

              window.__voicestickWSDispatchBatch = function(id, payloads) {
                const ws = sockets.get(id);
                if (!ws || !Array.isArray(payloads)) return;
                for (let k = 0; k < payloads.length; k++) {
                  const raw = atob(payloads[k]);
                  const buf = new ArrayBuffer(raw.length);
                  const view = new Uint8Array(buf);
                  for (let i = 0; i < raw.length; i++) view[i] = raw.charCodeAt(i);
                  const data = ws.binaryType === 'blob' ? new Blob([buf]) : buf;
                  const ev = new MessageEvent('message', { data });
                  if (typeof ws.onmessage === 'function') ws.onmessage(ev);
                  ws.dispatchEvent(ev);
                }
              };

              window.__voicestickWSDispatch = function(id, kind, payload) {
                const ws = sockets.get(id);
                if (!ws) return;
                if (kind === 'open') {
                  ws.readyState = 1;
                  const ev = new Event('open');
                  if (typeof ws.onopen === 'function') ws.onopen(ev);
                  ws.dispatchEvent(ev);
                } else if (kind === 'text') {
                  const ev = new MessageEvent('message', { data: payload });
                  if (typeof ws.onmessage === 'function') ws.onmessage(ev);
                  ws.dispatchEvent(ev);
                } else if (kind === 'bin') {
                  const raw = atob(payload);
                  const buf = new ArrayBuffer(raw.length);
                  const view = new Uint8Array(buf);
                  for (let i = 0; i < raw.length; i++) view[i] = raw.charCodeAt(i);
                  const data = ws.binaryType === 'blob' ? new Blob([buf]) : buf;
                  const ev = new MessageEvent('message', { data });
                  if (typeof ws.onmessage === 'function') ws.onmessage(ev);
                  ws.dispatchEvent(ev);
                } else if (kind === 'close') {
                  ws.readyState = 3;
                  sockets.delete(id);
                  const ev = new CloseEvent('close');
                  if (typeof ws.onclose === 'function') ws.onclose(ev);
                  ws.dispatchEvent(ev);
                }
              };

              class ShimWebSocket extends EventTarget {
                constructor(url, protocols) {
                  const urlStr = String(url);
                  if (!urlStr.startsWith(BRIDGE_PREFIX)) {
                    return protocols !== undefined ? new NativeWS(url, protocols) : new NativeWS(url);
                  }
                  super();
                  this.url = urlStr;
                  this.readyState = 0;
                  this.binaryType = 'blob';
                  this.bufferedAmount = 0;
                  this.extensions = '';
                  this.protocol = '';
                  this.onopen = null;
                  this.onmessage = null;
                  this.onerror = null;
                  this.onclose = null;
                  this._id = nextId++;
                  sockets.set(this._id, this);
                  window.webkit.messageHandlers.\(Self.messageHandlerName).postMessage({
                    action: 'ws_open',
                    id: this._id,
                    origin: window.location.origin
                  });
                }
                send(data) {
                  if (this.readyState !== 1) return;
                  window.webkit.messageHandlers.\(Self.messageHandlerName).postMessage({
                    action: 'ws_send',
                    id: this._id,
                    data: String(data)
                  });
                }
                close() {
                  if (this.readyState >= 2) return;
                  this.readyState = 3;
                  sockets.delete(this._id);
                  window.webkit.messageHandlers.\(Self.messageHandlerName).postMessage({
                    action: 'ws_close',
                    id: this._id
                  });
                  const ev = new CloseEvent('close');
                  if (typeof this.onclose === 'function') this.onclose(ev);
                  this.dispatchEvent(ev);
                }
              }
              ShimWebSocket.CONNECTING = 0;
              ShimWebSocket.OPEN = 1;
              ShimWebSocket.CLOSING = 2;
              ShimWebSocket.CLOSED = 3;
              window.WebSocket = ShimWebSocket;
            })();
            """,
            injectionTime: .atDocumentStart,
            forMainFrameOnly: false
        )
        userContent.addUserScript(bridgeScript)
        userContent.add(self, name: Self.messageHandlerName)
        config.userContentController = userContent

        let webView = WKWebView(frame: NSRect(origin: .zero, size: frame.size), configuration: config)
        webView.autoresizingMask = [.width, .height]
        webView.navigationDelegate = self
        webView.setValue(false, forKey: "drawsBackground")

        let container = NSView(frame: NSRect(origin: .zero, size: frame.size))
        container.wantsLayer = true
        container.layer?.backgroundColor = NSColor(calibratedRed: 0.03, green: 0.05, blue: 0.09, alpha: 1.0).cgColor
        container.addSubview(webView)

        let closeBtn = makeCloseButton(in: frame.size)
        container.addSubview(closeBtn)

        let window = KeyableBorderlessWindow(
            contentRect: frame,
            styleMask: [.borderless, .fullSizeContentView],
            backing: .buffered,
            defer: false
        )
        window.backgroundColor = NSColor(calibratedRed: 0.03, green: 0.05, blue: 0.09, alpha: 1.0)
        window.isOpaque = true
        window.hasShadow = false
        // VoiceStickApp runs as a menu-bar (.accessory) app, so NSApp.presentationOptions
        // alone does not hide another app's menu bar; sit just above mainMenu for true fullscreen.
        window.level = NSWindow.Level(rawValue: Int(CGWindowLevelForKey(.mainMenuWindow)) + 1)
        window.collectionBehavior = [.canJoinAllSpaces, .fullScreenAuxiliary]
        window.isReleasedWhenClosed = false
        window.delegate = self
        window.contentView = container

        self.window = window
        self.webView = webView
        self.closeButton = closeBtn

        installKeyMonitor()
        NSApp.presentationOptions = [.autoHideMenuBar, .autoHideDock]
        NSApp.activate(ignoringOtherApps: true)
        window.makeKeyAndOrderFront(nil)
        window.makeFirstResponder(webView)

        var request = URLRequest(url: url, cachePolicy: .reloadRevalidatingCacheData, timeoutInterval: 20)
        request.cachePolicy = .reloadIgnoringLocalCacheData
        webView.load(request)
    }

    func close() {
        guard window != nil || webView != nil else { return }
        removeKeyMonitor()
        NSApp.presentationOptions = []

        if let webView {
            webView.configuration.userContentController.removeScriptMessageHandler(forName: Self.messageHandlerName)
            webView.stopLoading()
            webView.loadHTMLString("", baseURL: nil)
        }
        window?.delegate = nil
        window?.orderOut(nil)
        window = nil
        webView = nil
        closeButton = nil

        onClose?()

        if let prev = previousFrontmostApp, !prev.isTerminated {
            prev.activate(options: [])
        }
        previousFrontmostApp = nil
    }

    // MARK: - WKScriptMessageHandler

    func userContentController(_ userContentController: WKUserContentController, didReceive message: WKScriptMessage) {
        guard message.name == Self.messageHandlerName,
              let body = message.body as? [String: Any],
              let action = body["action"] as? String else { return }
        switch action {
        case "close":
            DispatchQueue.main.async { [weak self] in
                self?.close()
            }
        case "ws_open":
            guard let id = body["id"] as? Int else { return }
            let origin = body["origin"] as? String ?? ""
            DispatchQueue.main.async { [weak self] in
                guard let self, let webView = self.webView else { return }
                self.pendingBinaryEvaluations = 0
                self.queuedBinaryFrames.removeAll(keepingCapacity: true)
                self.queuedBinarySocketID = id
                self.binaryFlushScheduled = false
                webView.evaluateJavaScript("window.__voicestickWSDispatch(\(id), 'open', null);", completionHandler: nil)
                self.onBridgeOpen?(
                    id,
                    origin,
                    { [weak self, weak webView] text in
                        guard self != nil, let webView,
                              let encoded = try? JSONSerialization.data(withJSONObject: [text]),
                              let arrStr = String(data: encoded, encoding: .utf8) else { return }
                        let jsStringLiteral = String(arrStr.dropFirst().dropLast())
                        webView.evaluateJavaScript("window.__voicestickWSDispatch(\(id), 'text', \(jsStringLiteral));", completionHandler: nil)
                    },
                    { [weak self, weak webView] data in
                        guard let self, webView != nil else { return }
                        if self.queuedBinarySocketID != id {
                            self.queuedBinaryFrames.removeAll(keepingCapacity: true)
                            self.queuedBinarySocketID = id
                        }
                        if self.queuedBinaryFrames.count >= 24 {
                            self.queuedBinaryFrames.removeFirst(self.queuedBinaryFrames.count - 23)
                        }
                        self.queuedBinaryFrames.append(data.base64EncodedString())
                        self.scheduleBinaryFlush()
                    },
                    { [weak webView] in
                        webView?.evaluateJavaScript("window.__voicestickWSDispatch(\(id), 'close', null);", completionHandler: nil)
                    }
                )
            }
        case "ws_send":
            guard let id = body["id"] as? Int, let text = body["data"] as? String else { return }
            DispatchQueue.main.async { [weak self] in
                self?.onBridgeSend?(id, text)
            }
        case "ws_close":
            guard let id = body["id"] as? Int else { return }
            DispatchQueue.main.async { [weak self] in
                self?.onBridgeClose?(id)
            }
        default:
            break
        }
    }

    // MARK: - WKNavigationDelegate

    func webView(_ webView: WKWebView, didFail navigation: WKNavigation!, withError error: Error) {
        NSLog("GameWindowController navigation failed: %@", error.localizedDescription)
    }

    func webView(_ webView: WKWebView, didFailProvisionalNavigation navigation: WKNavigation!, withError error: Error) {
        NSLog("GameWindowController provisional navigation failed: %@", error.localizedDescription)
    }

    // MARK: - NSWindowDelegate

    func windowDidResignKey(_ notification: Notification) {
        if window != nil {
            NSApp.presentationOptions = []
        }
    }

    func windowDidBecomeKey(_ notification: Notification) {
        if window != nil {
            NSApp.presentationOptions = [.autoHideMenuBar, .autoHideDock]
        }
    }

    // MARK: - Helpers

    private func scheduleBinaryFlush() {
        guard !binaryFlushScheduled else { return }
        binaryFlushScheduled = true
        // Coalesce 100-200 Hz IMU frames (1P/2P) into ~100 Hz / 10 ms single JS IPC batches
        // so 2P split-screen WebGL never drops IMU frames or truncates swing peaks.
        DispatchQueue.main.asyncAfter(deadline: .now() + 0.010) { [weak self] in
            self?.flushQueuedBinaryFrames()
        }
    }

    private func flushQueuedBinaryFrames() {
        binaryFlushScheduled = false
        guard let webView, !queuedBinaryFrames.isEmpty else { return }
        if pendingBinaryEvaluations >= 4 {
            scheduleBinaryFlush()
            return
        }
        let id = queuedBinarySocketID
        let batch = queuedBinaryFrames
        queuedBinaryFrames.removeAll(keepingCapacity: true)
        let joined = batch.map { "'\($0)'" }.joined(separator: ",")
        pendingBinaryEvaluations += 1
        webView.evaluateJavaScript("window.__voicestickWSDispatchBatch(\(id), [\(joined)]);") { [weak self] _, _ in
            guard let self else { return }
            self.pendingBinaryEvaluations = max(0, self.pendingBinaryEvaluations - 1)
            if !self.queuedBinaryFrames.isEmpty {
                self.scheduleBinaryFlush()
            }
        }
    }

    private func makeCloseButton(in size: NSSize) -> NSButton {
        let btn = NSButton(frame: NSRect(x: size.width - 54, y: size.height - 54, width: 36, height: 36))
        btn.autoresizingMask = [.minXMargin, .minYMargin]
        btn.title = "×"
        btn.font = NSFont.systemFont(ofSize: 22, weight: .medium)
        btn.isBordered = false
        btn.wantsLayer = true
        btn.layer?.backgroundColor = NSColor(white: 0.12, alpha: 0.55).cgColor
        btn.layer?.cornerRadius = 18
        btn.layer?.borderColor = NSColor(white: 1.0, alpha: 0.18).cgColor
        btn.layer?.borderWidth = 1
        btn.contentTintColor = NSColor(white: 0.92, alpha: 0.85)
        btn.target = self
        btn.action = #selector(closeButtonClicked)
        btn.toolTip = "关闭游戏窗口 (Cmd+W)"
        return btn
    }

    @objc private func closeButtonClicked() {
        close()
    }

    private func installKeyMonitor() {
        removeKeyMonitor()
        keyMonitor = NSEvent.addLocalMonitorForEvents(matching: .keyDown) { [weak self] event in
            guard let self, let window = self.window, window.isKeyWindow else { return event }
            let flags = event.modifierFlags.intersection(.deviceIndependentFlagsMask)
            // Cmd+W closes the game window cleanly without quitting VoiceStickApp
            if flags == .command, event.charactersIgnoringModifiers?.lowercased() == "w" {
                self.close()
                return nil
            }
            // Cmd+R reloads current page
            if flags == .command, event.charactersIgnoringModifiers?.lowercased() == "r" {
                self.webView?.reloadFromOrigin()
                return nil
            }
            // Esc in Lobby closes the game window; inside a game, pass Esc through to pause menu
            if flags.isEmpty, event.keyCode == 53, self.isOnLobbyRoot {
                self.close()
                return nil
            }
            return event
        }
    }

    private func removeKeyMonitor() {
        if let keyMonitor {
            NSEvent.removeMonitor(keyMonitor)
            self.keyMonitor = nil
        }
    }
}

private final class KeyableBorderlessWindow: NSWindow {
    override var canBecomeKey: Bool { true }
    override var canBecomeMain: Bool { true }
}
