import AVFoundation

/// Decides which webcam to show, and what to do when one goes away or stops.
/// Everything here runs on the main thread, except the blocks sent to `queue`.
final class CameraController {
    private let openTimeout = 15.0                          // a camera that takes longer is stuck
    private let retryDelays = [0.5, 1.0, 2.0, 4.0, 8.0]     // then give up on that camera
    private let safeModeFrom = 3                            // later retries let the camera pick its mode
    private let firstFrameTicks = 10                        // seconds allowed for the first frame
    private let stallTicks = 4                              // seconds without a frame = stream stopped
    private let stableTicks = 30                            // seconds of good video before retries reset

    // Set by the app.
    var onPreview: ((AVCaptureVideoPreviewLayer?) -> Void)?
    var onMessage: ((_ text: String?, _ canRetry: Bool) -> Void)?
    var onTitle: ((String) -> Void)?

    private(set) var cameras: [AVCaptureDevice] = []
    private(set) var current: AVCaptureDevice?
    private(set) var mode: Mode?
    private(set) var options: [ModeOption] = []

    private let discovery: AVCaptureDevice.DiscoverySession
    private var discoveryObservation: NSKeyValueObservation?
    private var errorObserver: NSObjectProtocol?
    private var queue = DispatchQueue(label: "webcam-viewer.capture")
    private var capture: Capture?
    private var watchdog: Timer?
    private var lastFrames = 0
    private var quietTicks = 0
    private var goodTicks = 0
    private var attempts = 0            // failed tries on the current webcam
    private var failed = Set<String>()  // webcams given up on
    private var generation = 0          // bumped to cancel whatever is in flight
    private var changeGeneration = 0

    init() {
        let types: [AVCaptureDevice.DeviceType]
        if #available(macOS 14.0, *) {
            types = [.builtInWideAngleCamera, .external, .continuityCamera]
        } else {
            types = [.builtInWideAngleCamera, .externalUnknown]
        }
        discovery = AVCaptureDevice.DiscoverySession(deviceTypes: types, mediaType: .video, position: .unspecified)
    }

    // MARK: Starting

    func start() {
        onMessage?("Waiting for camera permission…", false)
        AVCaptureDevice.requestAccess(for: .video) { granted in
            DispatchQueue.main.async {
                if granted { self.begin() } else { self.showBlocked() }
            }
        }
    }

    private func begin() {
        if discoveryObservation == nil {
            discoveryObservation = discovery.observe(\.devices) { [weak self] _, _ in
                guard let self = self else { return }
                DispatchQueue.main.async { self.devicesChanged() }
            }
        }
        cameras = discovery.devices
        openBest()
    }

    /// The menu's Reconnect and the Try Again button: forget failures and start over.
    func reconnect() {
        failed.removeAll()
        cancelCurrent()
        start()
    }

    private func showBlocked() {
        cancelCurrent()
        onMessage?("Camera access is blocked.\nAllow Webcam Viewer in System Settings > Privacy & Security > Camera, then reopen the app.", true)
    }

    // MARK: Choices from the menu

    func select(cameraID: String) {
        guard let camera = cameras.first(where: { $0.uniqueID == cameraID }) else { return }
        Settings.saveCamera(id: camera.uniqueID, name: camera.localizedName)
        if camera.uniqueID == current?.uniqueID && mode != nil { return }
        failed.removeAll()
        attempts = 0
        open(camera)
    }

    func select(mode newMode: Mode) {
        guard let camera = current else { return }
        Settings.saveMode(newMode, camera: camera.localizedName)
        if newMode == mode { return }
        attempts = 0
        open(camera)
    }

    // MARK: Opening

    private func open(_ camera: AVCaptureDevice) {
        closeCapture()
        generation += 1
        let gen = generation
        current = camera
        mode = nil
        options = findModes(camera)
        if attempts == 0 { onMessage?("Connecting to \(camera.localizedName)…", false) }
        updateTitle()

        // Retries from `safeModeFrom` on drop the chosen mode, in case that's the problem.
        let wanted = attempts < safeModeFrom
            ? chooseMode(options, saved: Settings.mode(camera: camera.localizedName)) : nil

        let cap = Capture()
        capture = cap
        cap.onFirstFrame = { [weak self] in
            guard let self = self, gen == self.generation else { return }
            self.onMessage?(nil, false)
        }
        errorObserver = NotificationCenter.default.addObserver(
            forName: Notification.Name("AVCaptureSessionRuntimeErrorNotification"),
            object: cap.session, queue: .main
        ) { [weak self] _ in
            guard let self = self, gen == self.generation, cap.startFinished else { return }
            self.recover()
        }
        onPreview?(cap.previewLayer)

        queue.async {
            DispatchQueue.main.async { cap.startBegan = true }
            let failure: Error?
            do {
                try cap.start(camera, option: wanted)
                failure = nil
            } catch {
                failure = error
            }
            DispatchQueue.main.async {
                cap.startFinished = true
                guard gen == self.generation else { return }
                if let failure = failure {
                    NSLog("Could not open webcam: %@", String(describing: failure))
                    self.recover()
                } else {
                    self.opened(cap, camera: camera, wanted: wanted, gen: gen)
                }
            }
        }
        DispatchQueue.main.asyncAfter(deadline: .now() + openTimeout) {
            if gen == self.generation && !cap.startFinished { self.openTimedOut(cap, camera: camera) }
        }
    }

    private func opened(_ cap: Capture, camera: AVCaptureDevice, wanted: ModeOption?, gen: Int) {
        if let wanted = wanted {
            mode = wanted.mode
        } else {
            let size = CMVideoFormatDescriptionGetDimensions(camera.activeFormat.formatDescription)
            let seconds = CMTimeGetSeconds(camera.activeVideoMinFrameDuration)
            let fps = seconds > 0 ? Int((1 / seconds).rounded()) : 30
            mode = Mode(width: Int(size.width), height: Int(size.height), fps: fps)
        }
        // Show the true picture, not a mirror image.
        if let connection = cap.previewLayer.connection, connection.isVideoMirroringSupported {
            connection.automaticallyAdjustsVideoMirroring = false
            connection.isVideoMirrored = false
        }
        updateTitle()
        startWatchdog(cap, gen: gen)
    }

    /// The capture queue is stuck inside the camera driver. Abandon that queue, so
    /// the app stays responsive and other webcams can still open.
    private func openTimedOut(_ cap: Capture, camera: AVCaptureDevice) {
        closeCapture() // its stop() must wait on the stuck queue, not the new one
        queue = DispatchQueue(label: "webcam-viewer.capture")
        if cap.startBegan {
            failed.insert(camera.uniqueID)
            openNext(after: camera, in: cameras)
        } else {
            recover() // the previous webcam was stuck closing; this one never got its turn
        }
    }

    private func closeCapture() {
        watchdog?.invalidate()
        watchdog = nil
        if let observer = errorObserver { NotificationCenter.default.removeObserver(observer) }
        errorObserver = nil
        guard let old = capture else { return }
        capture = nil
        onPreview?(nil)
        queue.async { old.stop() }
    }

    private func cancelCurrent() {
        generation += 1
        closeCapture()
        current = nil
        mode = nil
        options = []
        attempts = 0
        updateTitle()
    }

    // MARK: Recovering

    /// Counts ticks rather than clock time, so waking from sleep isn't mistaken for a stall.
    private func startWatchdog(_ cap: Capture, gen: Int) {
        lastFrames = 0
        quietTicks = 0
        goodTicks = 0
        let timer = Timer(timeInterval: 1, repeats: true) { [weak self] timer in
            guard let self = self, gen == self.generation else { timer.invalidate(); return }
            self.checkFrames(cap.frameCount)
        }
        RunLoop.main.add(timer, forMode: .common)
        watchdog = timer
    }

    private func checkFrames(_ frames: Int) {
        if frames != lastFrames {
            lastFrames = frames
            quietTicks = 0
            goodTicks += 1
            if goodTicks == stableTicks { attempts = 0 }
        } else {
            quietTicks += 1
            if quietTicks >= (lastFrames > 0 ? stallTicks : firstFrameTicks) { recover() }
        }
    }

    /// The stream stopped or wouldn't open: retry a few times, then move on.
    private func recover() {
        guard let camera = current else { return }
        generation += 1
        let gen = generation
        closeCapture()
        mode = nil
        updateTitle()

        guard discovery.devices.contains(where: { $0.uniqueID == camera.uniqueID }) else {
            openNext(after: camera, in: cameras)
            return
        }
        guard attempts < retryDelays.count else {
            failed.insert(camera.uniqueID)
            openNext(after: camera, in: cameras)
            return
        }
        let delay = retryDelays[attempts]
        attempts += 1
        onMessage?("\(camera.localizedName) stopped responding.\nReconnecting (\(attempts) of \(retryDelays.count))…", false)
        DispatchQueue.main.asyncAfter(deadline: .now() + delay) {
            if gen == self.generation { self.open(camera) }
        }
    }

    /// Opens the next usable webcam after `camera` in the list `order`.
    private func openNext(after camera: AVCaptureDevice?, in order: [AVCaptureDevice]) {
        let start = (order.firstIndex { $0.uniqueID == camera?.uniqueID } ?? -1) + 1
        let available = discovery.devices
        let candidates = Array(order[start...]) + Array(order[..<start]) + available
        for candidate in candidates where !failed.contains(candidate.uniqueID) {
            if let next = available.first(where: { $0.uniqueID == candidate.uniqueID }) {
                attempts = 0
                open(next)
                return
            }
        }
        cancelCurrent()
        if available.isEmpty {
            onMessage?("No webcam found.\nPlug one in and it will appear here.", false)
        } else {
            onMessage?("The webcam isn’t responding.\nUnplug it and plug it back in, or close other apps that may be using it.", true)
        }
    }

    private func openBest() {
        let preferred = preferredCamera()
        if let camera = preferred, !failed.contains(camera.uniqueID) {
            attempts = 0
            open(camera)
        } else {
            openNext(after: preferred, in: cameras)
        }
    }

    /// The webcam the user chose, if connected. Its id can change with the USB
    /// port, so fall back to its name.
    private func preferredCamera() -> AVCaptureDevice? {
        guard let saved = Settings.camera else { return nil }
        return cameras.first { $0.uniqueID == saved.id } ?? cameras.first { $0.localizedName == saved.name }
    }

    /// Plugging or unplugging can fire several changes in a burst; wait for it to settle.
    private func devicesChanged() {
        changeGeneration += 1
        let change = changeGeneration
        DispatchQueue.main.asyncAfter(deadline: .now() + 0.3) {
            if change == self.changeGeneration { self.applyDeviceChange() }
        }
    }

    private func applyDeviceChange() {
        let before = cameras
        cameras = discovery.devices
        let added = cameras.filter { camera in !before.contains { $0.uniqueID == camera.uniqueID } }
        for camera in added { failed.remove(camera.uniqueID) }

        if let camera = current {
            if !cameras.contains(where: { $0.uniqueID == camera.uniqueID }) {
                openNext(after: camera, in: before)
            } else if let preferred = preferredCamera(), preferred.uniqueID != camera.uniqueID,
                      added.contains(where: { $0.uniqueID == preferred.uniqueID }) {
                attempts = 0
                open(preferred) // the webcam the user chose is back
            }
        } else if !added.isEmpty {
            openBest()
        } else if cameras.isEmpty {
            openNext(after: nil, in: []) // updates the message
        }
    }

    private func updateTitle() {
        guard let camera = current else { onTitle?("Webcam Viewer"); return }
        onTitle?(camera.localizedName + (mode.map { " – \($0.label)" } ?? ""))
    }
}

/// Saved choices. The resolution is remembered separately for each webcam.
enum Settings {
    private static let store = UserDefaults.standard

    static var camera: (id: String, name: String)? {
        guard let id = store.string(forKey: "cameraID"), let name = store.string(forKey: "cameraName") else { return nil }
        return (id, name)
    }

    static func saveCamera(id: String, name: String) {
        store.set(id, forKey: "cameraID")
        store.set(name, forKey: "cameraName")
    }

    static func mode(camera: String) -> Mode? {
        let all = store.dictionary(forKey: "modes") as? [String: [String: Int]]
        return Mode(saved: all?[camera])
    }

    static func saveMode(_ mode: Mode, camera: String) {
        var all = store.dictionary(forKey: "modes") as? [String: [String: Int]] ?? [:]
        all[camera] = mode.saved
        store.set(all, forKey: "modes")
    }
}
