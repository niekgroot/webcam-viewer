import AppKit

final class AppDelegate: NSObject, NSApplicationDelegate, NSWindowDelegate, NSMenuDelegate, NSMenuItemValidation {
    private let controller = CameraController()
    private let cameraMenu = NSMenu(title: "Camera")
    private let videoView = VideoView(frame: NSRect(x: 0, y: 0, width: 1280, height: 720))
    private var window: NSWindow!
    private var fullScreen = false
    private var switchingFullScreen = false
    private var pipPanel: NSPanel?          // set while in Picture in Picture
    private var pipAfterFullScreen = false  // enter it once full screen has closed
    private var keepOnTop = UserDefaults.standard.bool(forKey: "keepOnTop")
    private var actualSize = UserDefaults.standard.bool(forKey: "actualSize")

    func applicationDidFinishLaunching(_ notification: Notification) {
        NSApp.mainMenu = makeMainMenu()

        window = NSWindow(contentRect: videoView.frame,
                          styleMask: [.titled, .closable, .miniaturizable, .resizable],
                          backing: .buffered, defer: false)
        window.isReleasedWhenClosed = false
        window.title = "Webcam Viewer"
        window.backgroundColor = .black
        window.contentMinSize = NSSize(width: 320, height: 180)
        window.collectionBehavior = [.fullScreenPrimary]
        window.tabbingMode = .disallowed
        window.acceptsMouseMovedEvents = true
        window.delegate = self
        window.contentView = videoView
        window.center()
        window.setFrameAutosaveName("main")
        window.makeFirstResponder(videoView)
        applyKeepOnTop()
        window.makeKeyAndOrderFront(nil)
        NSApp.activate(ignoringOtherApps: true)

        videoView.onRetry = { [weak self] in self?.controller.reconnect() }
        videoView.onEscape = { [weak self] in self?.setFullScreen(false) }
        videoView.onClick = { [weak self] count in
            guard let self = self else { return }
            if self.pipPanel != nil { self.leavePictureInPicture(); return }
            if self.fullScreen { self.setFullScreen(false) } else if count == 2 { self.setFullScreen(true) }
        }
        videoView.onHover = { [weak self] inside in
            self?.pipPanel?.standardWindowButton(.closeButton)?.isHidden = !inside
        }
        videoView.makeContextMenu = { [weak self] in self?.makeContextMenu() ?? NSMenu() }
        controller.onPreview = { [weak self] layer in self?.videoView.setPreview(layer) }
        controller.onMessage = { [weak self] text, canRetry in self?.videoView.setMessage(text, canRetry: canRetry) }
        controller.onTitle = { [weak self] title in
            self?.window.title = title
            self?.fitPictureInPicture()
            self?.fitActualSize()
        }
        controller.start()
    }

    func applicationShouldTerminateAfterLastWindowClosed(_ sender: NSApplication) -> Bool { pipPanel == nil }
    func applicationSupportsSecureRestorableState(_ app: NSApplication) -> Bool { true }

    // MARK: Full screen

    /// Ignored while macOS is animating, which also swallows the second click of
    /// a double-click that leaves full screen.
    private func setFullScreen(_ on: Bool) {
        if on != fullScreen && !switchingFullScreen { window.toggleFullScreen(nil) }
    }

    func windowWillEnterFullScreen(_ notification: Notification) {
        switchingFullScreen = true
        window.level = .normal // put back by fullScreenChanged
    }
    func windowWillExitFullScreen(_ notification: Notification) { switchingFullScreen = true }
    func windowDidEnterFullScreen(_ notification: Notification) { fullScreenChanged(true) }
    func windowDidExitFullScreen(_ notification: Notification) { fullScreenChanged(false) }
    func windowDidFailToEnterFullScreen(_ window: NSWindow) { fullScreenChanged(false) }
    func windowDidFailToExitFullScreen(_ window: NSWindow) { fullScreenChanged(true) }

    private func fullScreenChanged(_ on: Bool) {
        fullScreen = on
        switchingFullScreen = false
        videoView.hidesIdleCursor = on
        if !on {
            applyKeepOnTop()
            fitActualSize()
        }
        if pipAfterFullScreen {
            pipAfterFullScreen = false
            if !on { enterPictureInPicture() }
        }
    }

    // MARK: Keep on top

    private func applyKeepOnTop() {
        window.level = keepOnTop ? .floating : .normal
        // Floating windows are otherwise left out of Mission Control and Spaces.
        window.collectionBehavior = [.fullScreenPrimary, .managed, .participatesInCycle]
    }

    @objc private func toggleKeepOnTop(_ sender: Any?) {
        keepOnTop.toggle()
        UserDefaults.standard.set(keepOnTop, forKey: "keepOnTop")
        if !fullScreen && !switchingFullScreen { applyKeepOnTop() }
    }

    // MARK: Window size

    @objc private func scaleToWindow(_ sender: Any?) { setActualSize(false) }
    @objc private func useActualSize(_ sender: Any?) { setActualSize(true) }

    private func setActualSize(_ on: Bool) {
        actualSize = on
        UserDefaults.standard.set(on, forKey: "actualSize")
        window.contentMinSize = NSSize(width: 320, height: 180)
        fitActualSize()
    }

    /// At actual size, makes the window match the video: one video pixel to one
    /// screen pixel. A video too big for the screen gets the largest size that fits.
    private func fitActualSize() {
        guard actualSize, !fullScreen, !switchingFullScreen, pipPanel == nil, let mode = controller.mode,
              let screen = window.screen ?? NSScreen.main else { return }
        let video = NSSize(width: CGFloat(mode.width) / screen.backingScaleFactor,
                           height: CGFloat(mode.height) / screen.backingScaleFactor)
        let titleBar = window.frameRect(forContentRect: NSRect(origin: .zero, size: video)).height - video.height
        let room = screen.visibleFrame
        let scale = min(1, room.width / video.width, (room.height - titleBar) / video.height)

        var frame = window.frame
        let size = NSSize(width: video.width * scale, height: video.height * scale + titleBar)
        // Already right: leave the window where the user put it.
        if abs(frame.width - size.width) < 1 && abs(frame.height - size.height) < 1 { return }
        frame.origin.y += frame.height - size.height // keep the top edge in place
        frame.size = size
        frame.origin.x = max(room.minX, min(frame.origin.x, room.maxX - size.width))
        frame.origin.y = max(room.minY, min(frame.origin.y, room.maxY - size.height))
        window.contentMinSize = NSSize(width: 1, height: 1) // small videos can be below the usual minimum
        window.setFrame(frame, display: true)
    }

    /// Dragging the window's edges does nothing at actual size.
    func windowWillResize(_ sender: NSWindow, to frameSize: NSSize) -> NSSize {
        let locked = actualSize && sender === window && !fullScreen && !switchingFullScreen
        return locked ? sender.frame.size : frameSize
    }

    // Another screen can have a different pixel density or more room.
    func windowDidChangeScreen(_ notification: Notification) { screenChanged(notification) }
    func windowDidChangeBackingProperties(_ notification: Notification) { screenChanged(notification) }

    private func screenChanged(_ notification: Notification) {
        guard notification.object as? NSWindow === window else { return }
        DispatchQueue.main.async { self.fitActualSize() }
    }

    // MARK: Picture in Picture

    // This is the app's own floating window, not the system's. The system one
    // (AVPictureInPictureController) crops live video on recent macOS versions
    // (Apple feedback FB22411168), and adds another layer of processing.

    @objc private func togglePictureInPicture(_ sender: Any?) {
        if pipPanel != nil {
            leavePictureInPicture()
        } else if fullScreen {
            pipAfterFullScreen = true
            setFullScreen(false)
        } else if !switchingFullScreen {
            enterPictureInPicture()
        }
    }

    private func enterPictureInPicture() {
        let visible = (window.screen ?? NSScreen.main)?.visibleFrame ?? window.frame
        let width = max(320, (visible.width / 4).rounded())
        let height = (width * 9 / 16).rounded()
        let corner = NSRect(x: visible.maxX - width - 20, y: visible.minY + 20, width: width, height: height)

        let panel = NSPanel(contentRect: corner,
                            styleMask: [.titled, .closable, .resizable, .fullSizeContentView, .nonactivatingPanel],
                            backing: .buffered, defer: false)
        panel.isReleasedWhenClosed = false
        panel.titleVisibility = .hidden
        panel.titlebarAppearsTransparent = true
        panel.standardWindowButton(.miniaturizeButton)?.isHidden = true
        panel.standardWindowButton(.zoomButton)?.isHidden = true
        panel.standardWindowButton(.closeButton)?.isHidden = true // shown while the mouse is over the picture
        panel.backgroundColor = .black
        panel.hidesOnDeactivate = false
        panel.isFloatingPanel = true
        panel.level = .floating
        // Follow the user to every desktop, including other apps' full-screen ones.
        panel.collectionBehavior = [.canJoinAllSpaces, .fullScreenAuxiliary]
        panel.contentMinSize = NSSize(width: 160, height: 90)
        panel.delegate = self
        panel.setFrameUsingName("pictureInPicture") // the last size and place, if any
        pipPanel = panel

        window.contentView = NSView()
        videoView.isPictureInPicture = true
        panel.contentView = videoView
        fitPictureInPicture()
        panel.orderFrontRegardless()
        window.orderOut(nil)
    }

    private func leavePictureInPicture() {
        guard let panel = pipPanel else { return }
        panel.saveFrame(usingName: "pictureInPicture")
        pipPanel = nil
        panel.contentView = NSView()
        videoView.isPictureInPicture = false
        window.contentView = videoView
        window.makeFirstResponder(videoView)
        window.makeKeyAndOrderFront(nil)
        panel.orderOut(nil)
        fitActualSize()
        NSApp.activate(ignoringOtherApps: true)
    }

    /// Keeps the Picture in Picture window the same shape as the video.
    private func fitPictureInPicture() {
        guard let panel = pipPanel, let mode = controller.mode else { return }
        let shape = NSSize(width: mode.width, height: mode.height)
        panel.contentAspectRatio = shape
        var frame = panel.frame
        let height = (frame.width * shape.height / shape.width).rounded()
        frame.origin.y += frame.height - height // keep the top edge in place
        frame.size.height = height
        panel.setFrame(frame, display: true)
        if let screen = panel.screen, !screen.visibleFrame.contains(frame) {
            frame.origin.y = max(frame.origin.y, screen.visibleFrame.minY)
            panel.setFrameOrigin(frame.origin)
        }
    }

    func windowShouldClose(_ sender: NSWindow) -> Bool {
        guard sender === pipPanel else { return true }
        leavePictureInPicture()
        return false
    }

    func windowShouldZoom(_ window: NSWindow, toFrame newFrame: NSRect) -> Bool {
        window !== pipPanel && !actualSize
    }

    /// Clicking the Dock icon brings the normal window back.
    func applicationShouldHandleReopen(_ sender: NSApplication, hasVisibleWindows flag: Bool) -> Bool {
        leavePictureInPicture()
        return true
    }

    func applicationWillTerminate(_ notification: Notification) {
        pipPanel?.saveFrame(usingName: "pictureInPicture")
    }

    // MARK: Menus

    private func makeMainMenu() -> NSMenu {
        let main = NSMenu()
        func add(_ menu: NSMenu) {
            let item = NSMenuItem(title: menu.title, action: nil, keyEquivalent: "")
            item.submenu = menu
            main.addItem(item)
        }

        let app = NSMenu(title: "Webcam Viewer")
        app.addItem(withTitle: "About Webcam Viewer", action: #selector(NSApplication.orderFrontStandardAboutPanel(_:)), keyEquivalent: "")
        app.addItem(.separator())
        app.addItem(withTitle: "Hide Webcam Viewer", action: #selector(NSApplication.hide(_:)), keyEquivalent: "h")
        app.addItem(.separator())
        app.addItem(withTitle: "Quit Webcam Viewer", action: #selector(NSApplication.terminate(_:)), keyEquivalent: "q")
        add(app)

        cameraMenu.delegate = self // filled in by menuNeedsUpdate
        add(cameraMenu)

        let view = NSMenu(title: "View")
        addViewItems(to: view)
        view.addItem(.separator())
        let fullScreenItem = view.addItem(withTitle: "Enter Full Screen", action: #selector(NSWindow.toggleFullScreen(_:)), keyEquivalent: "f")
        fullScreenItem.keyEquivalentModifierMask = [.command, .control]
        add(view)

        let windowMenu = NSMenu(title: "Window")
        windowMenu.addItem(withTitle: "Minimize", action: #selector(NSWindow.performMiniaturize(_:)), keyEquivalent: "m")
        windowMenu.addItem(withTitle: "Close", action: #selector(NSWindow.performClose(_:)), keyEquivalent: "w")
        add(windowMenu)
        NSApp.windowsMenu = windowMenu
        return main
    }

    private func addViewItems(to menu: NSMenu) {
        let pip = menu.addItem(withTitle: "Picture in Picture", action: #selector(togglePictureInPicture(_:)), keyEquivalent: "p")
        pip.keyEquivalentModifierMask = [.command, .shift]
        pip.target = self
        menu.addItem(withTitle: "Keep on Top", action: #selector(toggleKeepOnTop(_:)), keyEquivalent: "t").target = self
        menu.addItem(.separator())
        menu.addItem(withTitle: "Scale Video to Window", action: #selector(scaleToWindow(_:)), keyEquivalent: "").target = self
        menu.addItem(withTitle: "Lock Window to Video Size (1:1)", action: #selector(useActualSize(_:)), keyEquivalent: "").target = self
    }

    /// The right-click menu.
    private func makeContextMenu() -> NSMenu {
        let menu = NSMenu()
        addViewItems(to: menu)
        return menu
    }

    func validateMenuItem(_ menuItem: NSMenuItem) -> Bool {
        if menuItem.action == #selector(togglePictureInPicture(_:)) {
            menuItem.title = pipPanel == nil ? "Enter Picture in Picture" : "Exit Picture in Picture"
        } else if menuItem.action == #selector(toggleKeepOnTop(_:)) {
            menuItem.state = keepOnTop ? .on : .off
            return pipPanel == nil // Picture in Picture is always on top
        } else if menuItem.action == #selector(scaleToWindow(_:)) {
            menuItem.state = actualSize ? .off : .on
            return pipPanel == nil // Picture in Picture always scales
        } else if menuItem.action == #selector(useActualSize(_:)) {
            menuItem.state = actualSize ? .on : .off
            return pipPanel == nil
        }
        return true
    }

    /// Rebuilds the Camera menu each time it's about to open.
    func menuNeedsUpdate(_ menu: NSMenu) {
        guard menu === cameraMenu else { return }
        menu.removeAllItems()

        if controller.cameras.isEmpty {
            menu.addItem(NSMenuItem(title: "No Webcams Found", action: nil, keyEquivalent: ""))
        }
        for camera in controller.cameras {
            let item = NSMenuItem(title: camera.localizedName, action: #selector(chooseCamera(_:)), keyEquivalent: "")
            item.target = self
            item.representedObject = camera.uniqueID
            item.state = camera.uniqueID == controller.current?.uniqueID ? .on : .off
            menu.addItem(item)
        }
        menu.addItem(.separator())

        let modes = controller.options.map { $0.mode }
        let more = NSMenu(title: "More Resolutions")
        var moreTitle = "More Resolutions"
        for mode in modes {
            let item = NSMenuItem(title: mode.label, action: #selector(chooseMode(_:)), keyEquivalent: "")
            item.target = self
            item.representedObject = mode
            item.state = mode == controller.mode ? .on : .off
            if isMain(mode, in: modes) {
                menu.addItem(item)
            } else {
                more.addItem(item)
                if mode == controller.mode { moreTitle += " (\(mode.label))" }
            }
        }
        if more.numberOfItems > 0 {
            let item = NSMenuItem(title: moreTitle, action: nil, keyEquivalent: "")
            item.submenu = more
            menu.addItem(item)
        }
        if !modes.isEmpty { menu.addItem(.separator()) }

        let reconnect = NSMenuItem(title: "Reconnect", action: #selector(reconnect(_:)), keyEquivalent: "r")
        reconnect.target = self
        menu.addItem(reconnect)
    }

    @objc private func chooseCamera(_ sender: NSMenuItem) {
        if let id = sender.representedObject as? String { controller.select(cameraID: id) }
    }

    @objc private func chooseMode(_ sender: NSMenuItem) {
        if let mode = sender.representedObject as? Mode { controller.select(mode: mode) }
    }

    @objc private func reconnect(_ sender: Any?) { controller.reconnect() }
}

let app = NSApplication.shared
let delegate = AppDelegate()
app.delegate = delegate
app.setActivationPolicy(.regular)
app.run()
