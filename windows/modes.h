// Camera modes: naming, sorting and choosing. Plain C++, no Windows code.
#pragma once
#include <algorithm>
#include <string>
#include <vector>

struct Mode {
    int width = 0, height = 0, fps = 0;
    bool operator==(const Mode& o) const { return width == o.width && height == o.height && fps == o.fps; }
    bool sameSize(const Mode& o) const { return width == o.width && height == o.height; }
    bool valid() const { return width > 0 && height > 0 && fps > 0; }
};

// "720p", "1080p", "1200p", "1440p" or "4K"; empty for any other size.
inline std::wstring sizeName(const Mode& m) {
    if (m.width == 1280 && m.height == 720) return L"720p";
    if (m.width == 1920 && m.height == 1080) return L"1080p";
    if (m.width == 1920 && m.height == 1200) return L"1200p";
    if (m.width == 2560 && m.height == 1440) return L"1440p";
    if (m.width == 3840 && m.height == 2160) return L"4K";
    return L"";
}

inline std::wstring modeLabel(const Mode& m) {
    std::wstring name = sizeName(m);
    if (!name.empty()) return name + std::to_wstring(m.fps);
    return std::to_wstring(m.width) + L" × " + std::to_wstring(m.height) + L" @ " + std::to_wstring(m.fps) + L" fps";
}

// Largest first, then fastest first.
inline bool modeBefore(const Mode& a, const Mode& b) {
    long long areaA = 1LL * a.width * a.height, areaB = 1LL * b.width * b.height;
    if (areaA != areaB) return areaA > areaB;
    if (a.width != b.width) return a.width > b.width;
    return a.fps > b.fps;
}

// Whether a mode goes in the main menu rather than "More Resolutions".
// Main: 4K60 and 4K30, and 720p, 1080p, 1200p and 1440p at 30 fps or faster.
// If one of those four can't reach 30 fps, its fastest rate is shown instead.
inline bool isMain(const Mode& m, const std::vector<Mode>& all) {
    std::wstring name = sizeName(m);
    if (name.empty()) return false;
    if (name == L"4K") return m.fps == 60 || m.fps == 30;
    if (m.fps >= 30) return true;
    return std::none_of(all.begin(), all.end(), [&](const Mode& o) { return o.sameSize(m) && o.fps > m.fps; });
}

// The saved mode if the camera has it, else the same size, else a good default.
// `modes` must be sorted with modeBefore. Returns an invalid mode if it's empty.
inline Mode chooseMode(const std::vector<Mode>& modes, const Mode& saved) {
    for (const Mode& m : modes) if (m == saved) return m;
    for (const Mode& wanted : {saved, Mode{1920, 1080, 0}, Mode{1280, 720, 0}})
        for (const Mode& m : modes) if (m.sameSize(wanted)) return m;
    return modes.empty() ? Mode{} : modes.front();
}
