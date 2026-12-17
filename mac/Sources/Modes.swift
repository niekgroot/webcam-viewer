import AVFoundation

/// A resolution and frame rate, as shown in the menu and saved in settings.
struct Mode: Hashable {
    let width: Int
    let height: Int
    let fps: Int

    /// "720p", "1080p", "1200p", "1440p" or "4K"; nil for any other size.
    var sizeName: String? {
        switch (width, height) {
        case (1280, 720): return "720p"
        case (1920, 1080): return "1080p"
        case (1920, 1200): return "1200p"
        case (2560, 1440): return "1440p"
        case (3840, 2160): return "4K"
        default: return nil
        }
    }

    var label: String {
        if let name = sizeName { return "\(name)\(fps)" }
        return "\(width) × \(height) @ \(fps) fps"
    }

    var saved: [String: Int] { ["width": width, "height": height, "fps": fps] }

    init(width: Int, height: Int, fps: Int) {
        self.width = width
        self.height = height
        self.fps = fps
    }

    init?(saved: [String: Int]?) {
        guard let s = saved, let w = s["width"], let h = s["height"], let f = s["fps"] else { return nil }
        self.init(width: w, height: h, fps: f)
    }
}

/// A mode together with what the camera needs to be told to use it.
struct ModeOption {
    let mode: Mode
    let format: AVCaptureDevice.Format
    let frameDuration: CMTime
}

/// Every mode the camera offers, largest first, then fastest first.
func findModes(_ device: AVCaptureDevice) -> [ModeOption] {
    var found: [Mode: (option: ModeOption, uncompressed: Bool)] = [:]
    for format in device.formats {
        let size = CMVideoFormatDescriptionGetDimensions(format.formatDescription)
        let type = CMFormatDescriptionGetMediaSubType(format.formatDescription)
        let uncompressed = type == kCVPixelFormatType_422YpCbCr8 || type == kCVPixelFormatType_422YpCbCr8_yuvs

        for range in format.videoSupportedFrameRateRanges {
            for (fps, duration) in rates(in: range) {
                let mode = Mode(width: Int(size.width), height: Int(size.height), fps: fps)
                // The same mode can come in several pixel formats. Uncompressed needs no decoding.
                if let existing = found[mode], existing.uncompressed || !uncompressed { continue }
                found[mode] = (ModeOption(mode: mode, format: format, frameDuration: duration), uncompressed)
            }
        }
    }
    return found.values.map { $0.option }.sorted {
        let a = $0.mode, b = $1.mode
        return (a.width * a.height, a.width, a.fps) > (b.width * b.height, b.width, b.fps)
    }
}

/// USB webcams usually list each rate as its own range. Others, such as built-in
/// cameras, give one wide range; offer its top rate and the usual ones below it.
private func rates(in range: AVFrameRateRange) -> [(Int, CMTime)] {
    let top = Int(range.maxFrameRate.rounded())
    guard top > 0 else { return [] }
    var result = [(top, range.minFrameDuration)]
    for fps in [60, 50, 30, 25, 24] where fps < top && Double(fps) >= range.minFrameRate {
        result.append((fps, CMTime(value: 1, timescale: CMTimeScale(fps))))
    }
    return result
}

/// Whether a mode goes in the main menu rather than "More Resolutions".
/// Main: 4K60 and 4K30, and 720p, 1080p, 1200p and 1440p at 30 fps or faster.
/// If one of those four can't reach 30 fps, its fastest rate is shown instead.
func isMain(_ mode: Mode, in modes: [Mode]) -> Bool {
    guard let name = mode.sizeName else { return false }
    if name == "4K" { return mode.fps == 60 || mode.fps == 30 }
    if mode.fps >= 30 { return true }
    return !modes.contains { $0.width == mode.width && $0.height == mode.height && $0.fps > mode.fps }
}

/// The saved mode if the camera has it, else the same size, else a good default.
func chooseMode(_ options: [ModeOption], saved: Mode?) -> ModeOption? {
    func size(_ w: Int, _ h: Int) -> ModeOption? {
        options.first { $0.mode.width == w && $0.mode.height == h }
    }
    if let saved = saved {
        if let exact = options.first(where: { $0.mode == saved }) { return exact }
        if let sameSize = size(saved.width, saved.height) { return sameSize }
    }
    return size(1920, 1080) ?? size(1280, 720) ?? options.first
}
