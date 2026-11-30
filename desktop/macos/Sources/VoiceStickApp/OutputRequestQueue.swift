// Each peripheral can have one output or link-state RPC awaiting a reply.
struct OutputRequestQueue<Request> {
    enum Kind { case windowStart, display, windowStop }

    private var display: Request?
    private var window: (kind: Kind, request: Request)?
    private var inFlight = false

    mutating func enqueue(_ request: Request, as kind: Kind) {
        switch kind {
        case .display: display = request
        case .windowStart, .windowStop: window = (kind, request)
        }
    }

    mutating func takeNext() -> Request? {
        guard !inFlight else { return nil }
        if let window, window.kind == .windowStart || display == nil {
            self.window = nil
            inFlight = true
            return window.request
        }
        guard let display else { return nil }
        self.display = nil
        inFlight = true
        return display
    }

    mutating func finish() {
        inFlight = false
    }
}
