import AppKit
import AVFoundation

/// Shows the video, or a message when there is none.
final class VideoView: NSView {
    var onClick: ((_ clickCount: Int) -> Void)?
    var onEscape: (() -> Void)?
    var onRetry: (() -> Void)?
    var onHover: ((_ inside: Bool) -> Void)?
    var makeContextMenu: (() -> NSMenu)?
    var hidesIdleCursor = false { didSet { restartCursorTimer() } }
    /// In the Picture in Picture window, dragging anywhere moves the window.
    var isPictureInPicture = false

    private let videoHost = NSView()
    private let label = NSTextField(wrappingLabelWithString: "")
    private let button = NSButton(title: "Try Again", target: nil, action: nil)
    private let stack = NSStackView()
    private var preview: AVCaptureVideoPreviewLayer?
    private var pressed = false // the mouse went down here, in the normal window

    override init(frame: NSRect) {
        super.init(frame: frame)
        wantsLayer = true
        layer?.backgroundColor = NSColor.black.cgColor

        videoHost.wantsLayer = true
        videoHost.frame = bounds
        videoHost.autoresizingMask = [.width, .height]
        addSubview(videoHost)

        label.alignment = .center
        label.textColor = NSColor(white: 0.87, alpha: 1)
        label.font = .systemFont(ofSize: 15)
        label.isSelectable = false
        label.preferredMaxLayoutWidth = 420
        button.bezelStyle = .rounded
        button.appearance = NSAppearance(named: .darkAqua)
        button.target = self
        button.action = #selector(retryClicked)

        stack.orientation = .vertical
        stack.spacing = 16
        stack.addArrangedSubview(label)
        stack.addArrangedSubview(button)
        stack.translatesAutoresizingMaskIntoConstraints = false
        addSubview(stack)
        NSLayoutConstraint.activate([
            stack.centerXAnchor.constraint(equalTo: centerXAnchor),
            stack.centerYAnchor.constraint(equalTo: centerYAnchor),
            label.widthAnchor.constraint(lessThanOrEqualToConstant: 420),
            stack.leadingAnchor.constraint(greaterThanOrEqualTo: leadingAnchor, constant: 12),
        ])
        label.setContentCompressionResistancePriority(.defaultLow, for: .horizontal)
        addTrackingArea(NSTrackingArea(rect: .zero, options: [.mouseEnteredAndExited, .activeAlways, .inVisibleRect],
                                       owner: self, userInfo: nil))
        stack.isHidden = true
    }

    required init?(coder: NSCoder) { fatalError("not used") }

    func setPreview(_ newPreview: AVCaptureVideoPreviewLayer?) {
        preview?.removeFromSuperlayer()
        preview = newPreview
        if let newPreview = newPreview { videoHost.layer?.addSublayer(newPreview) }
        layoutPreview()
    }

    /// Pass nil to hide the message and show only video.
    func setMessage(_ text: String?, canRetry: Bool) {
        label.stringValue = text ?? ""
        button.isHidden = !canRetry
        stack.isHidden = text == nil
    }

    override func layout() {
        super.layout()
        layoutPreview()
    }

    private func layoutPreview() {
        CATransaction.begin()
        CATransaction.setDisableActions(true) // no resize animation
        preview?.frame = videoHost.bounds
        CATransaction.commit()
    }

    @objc private func retryClicked() { onRetry?() }

    // MARK: Mouse and keyboard

    override var acceptsFirstResponder: Bool { true }

    /// Clicks anywhere except the button belong to this view.
    override func hitTest(_ point: NSPoint) -> NSView? {
        guard let hit = super.hitTest(point) else { return nil }
        return hit is NSButton ? hit : self
    }

    override func mouseDown(with event: NSEvent) {
        pressed = false
        if event.modifierFlags.contains(.control) {
            super.mouseDown(with: event) // Control-click opens the context menu
        } else if isPictureInPicture {
            // Dragging swallows the mouse-up, so double-clicks are caught here.
            if event.clickCount == 2 { onClick?(2) } else { window?.performDrag(with: event) }
        } else {
            pressed = true
        }
    }

    override func mouseUp(with event: NSEvent) {
        if pressed { onClick?(event.clickCount) }
        pressed = false
    }

    /// Lets the Picture in Picture window be dragged while another app is in front.
    override func acceptsFirstMouse(for event: NSEvent?) -> Bool { isPictureInPicture }

    override func menu(for event: NSEvent) -> NSMenu? { makeContextMenu?() }

    override func mouseEntered(with event: NSEvent) { onHover?(true) }
    override func mouseExited(with event: NSEvent) { onHover?(false) }

    override func keyDown(with event: NSEvent) {
        if event.keyCode == 53 { onEscape?() } else { super.keyDown(with: event) }
    }

    override func mouseMoved(with event: NSEvent) { restartCursorTimer() }

    private func restartCursorTimer() {
        NSObject.cancelPreviousPerformRequests(withTarget: self, selector: #selector(hideCursor), object: nil)
        if hidesIdleCursor { perform(#selector(hideCursor), with: nil, afterDelay: 2) }
    }

    @objc private func hideCursor() { NSCursor.setHiddenUntilMouseMoves(true) }
}
