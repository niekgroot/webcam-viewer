import AVFoundation

enum CaptureError: Error {
    case cannotUseCamera
    case didNotStart
}

/// One run of one webcam. start() and stop() can block, so they are only called
/// on the controller's capture queue, never on the main thread.
final class Capture: NSObject, AVCaptureVideoDataOutputSampleBufferDelegate {
    let session = AVCaptureSession()
    /// Draws straight from the capture pipeline: the lowest-latency path macOS offers.
    let previewLayer: AVCaptureVideoPreviewLayer
    /// Called once, on the main thread.
    var onFirstFrame: (() -> Void)?

    // Main thread only.
    var startBegan = false
    var startFinished = false

    // This output is only used to notice a stream that has silently stopped.
    private let output = AVCaptureVideoDataOutput()
    private let outputQueue = DispatchQueue(label: "webcam-viewer.frames")
    private let lock = NSLock()
    private var count = 0

    override init() {
        previewLayer = AVCaptureVideoPreviewLayer(session: session)
        super.init()
        previewLayer.videoGravity = .resizeAspect
    }

    var frameCount: Int {
        lock.lock()
        defer { lock.unlock() }
        return count
    }

    /// With no option, the camera and system pick the mode.
    func start(_ device: AVCaptureDevice, option: ModeOption?) throws {
        let input = try AVCaptureDeviceInput(device: device)
        session.beginConfiguration()
        guard session.canAddInput(input) else {
            session.commitConfiguration()
            throw CaptureError.cannotUseCamera
        }
        session.addInput(input)
        if session.canAddOutput(output) {
            session.addOutput(output)
            output.videoSettings = [:] // the camera's own format, so no conversion work
            output.alwaysDiscardsLateVideoFrames = true
            output.setSampleBufferDelegate(self, queue: outputQueue)
        }
        session.commitConfiguration()

        if let option = option, device.formats.contains(option.format) {
            try device.lockForConfiguration()
            device.activeFormat = option.format
            device.activeVideoMinFrameDuration = option.frameDuration
            device.activeVideoMaxFrameDuration = option.frameDuration
            // Start before unlocking, or the session replaces the chosen format with its own.
            session.startRunning()
            device.unlockForConfiguration()
        } else {
            session.startRunning()
        }
        guard session.isRunning else { throw CaptureError.didNotStart }
    }

    func stop() {
        session.stopRunning()
    }

    private func countFrame() {
        lock.lock()
        count += 1
        let first = count == 1
        lock.unlock()
        if first {
            DispatchQueue.main.async { self.onFirstFrame?() }
        }
    }

    func captureOutput(_ output: AVCaptureOutput, didOutput sampleBuffer: CMSampleBuffer, from connection: AVCaptureConnection) {
        countFrame()
    }

    func captureOutput(_ output: AVCaptureOutput, didDrop sampleBuffer: CMSampleBuffer, from connection: AVCaptureConnection) {
        countFrame()
    }
}
