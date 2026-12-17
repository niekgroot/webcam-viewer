// Decides which webcam to show, and what to do when one goes away or stops.
// Plain C++: everything that touches Windows goes through Platform, so this
// logic can be tested on its own. All calls happen on the main thread.
#pragma once
#include <functional>
#include <memory>
#include <set>
#include <string>
#include <utility>
#include <vector>
#include "modes.h"

struct Camera {
    std::wstring id, name;
};

enum class OpenResult { ok, failed, blocked };

struct Opened {
    OpenResult result = OpenResult::failed;
    std::vector<Mode> modes; // filled in when known, even on failure
    Mode mode;
};

class Platform {
public:
    virtual ~Platform() = default;
    // These report back later, on the main thread.
    virtual void listCameras(std::function<void(std::vector<Camera>)> done) = 0;
    virtual void open(const Camera& camera, Mode saved, int attempt, bool safeMode, std::function<void(Opened)> done) = 0;
    virtual void after(int ms, std::function<void()> run) = 0;
    // Closes the webcam without waiting for it.
    virtual void close() = 0;
    // Opening is stuck: abandon that thread and use a new one. Returns false if
    // the stuck job was closing the previous webcam, not opening this one.
    virtual bool abandon() = 0;
    virtual long long frameCount() = 0;
    virtual void message(const std::wstring& text, bool canRetry) = 0;
    virtual void changed() = 0; // current webcam or mode changed
    virtual Camera savedCamera() = 0;
    virtual void saveCamera(const Camera& camera) = 0;
    virtual Mode savedMode(const std::wstring& cameraName) = 0;
    virtual void saveMode(const std::wstring& cameraName, Mode mode) = 0;
};

class Controller {
public:
    static constexpr int openTimeout = 15000;                                 // ms; slower means stuck
    static constexpr int retryDelays[] = {500, 1000, 2000, 4000, 8000};       // then give up on that webcam
    static constexpr int maxRetries = sizeof(retryDelays) / sizeof(int);
    static constexpr int safeModeFrom = 3;     // later retries let the webcam pick its mode
    static constexpr int firstFrameTicks = 10; // seconds allowed for the first frame
    static constexpr int stallTicks = 4;       // seconds without a frame = stream stopped
    static constexpr int stableTicks = 30;     // seconds of good video before retries reset

    explicit Controller(Platform& platform) : p(platform) {}

    const std::vector<Camera>& cameras() const { return list; }
    const Camera& current() const { return cam; } // empty id = none
    const std::vector<Mode>& modes() const { return camModes; }
    const Mode& mode() const { return camMode; }

    void start() {
        int gen = ++generation;
        p.listCameras([=](std::vector<Camera> now) {
            if (gen != generation) return;
            list = std::move(now);
            openBest();
        });
    }

    // The menu's Reconnect and the Try Again button: forget failures and start over.
    void reconnect() {
        failed.clear();
        clear();
        start();
    }

    void selectCamera(const Camera& camera) {
        if (!contains(list, camera.id)) return;
        p.saveCamera(camera);
        if (camera.id == cam.id && camMode.valid()) return;
        failed.clear();
        attempts = 0;
        open(camera);
    }

    void selectMode(const Mode& mode) {
        if (cam.id.empty()) return;
        p.saveMode(cam.name, mode);
        if (mode == camMode) return;
        attempts = 0;
        open(cam);
    }

    // A webcam was plugged in or unplugged.
    void devicesChanged() {
        p.listCameras([=](std::vector<Camera> now) {
            std::vector<Camera> before = std::move(list);
            list = std::move(now);
            std::vector<Camera> added;
            for (const Camera& c : list) {
                if (contains(before, c.id)) continue;
                added.push_back(c);
                failed.erase(c.id);
            }
            if (!cam.id.empty()) {
                Camera preferred = preferredCamera();
                if (!contains(list, cam.id)) {
                    openNext(cam.id, before);
                } else if (preferred.id != cam.id && contains(added, preferred.id)) {
                    attempts = 0;
                    open(preferred); // the webcam the user chose is back
                }
            } else if (!added.empty()) {
                openBest();
            } else if (list.empty()) {
                openNext(L"", {}); // updates the message
            }
        });
    }

    // The running stream reported an error.
    void streamFailed() { recover(); }

private:
    Platform& p;
    std::vector<Camera> list;
    Camera cam;
    std::vector<Mode> camModes;
    Mode camMode;
    int attempts = 0;             // failed tries on the current webcam
    std::set<std::wstring> failed; // webcams given up on
    int generation = 0;           // bumped to cancel whatever is in flight
    long long lastFrames = 0;
    int quiet = 0, good = 0;

    static bool contains(const std::vector<Camera>& in, const std::wstring& id) {
        return std::any_of(in.begin(), in.end(), [&](const Camera& c) { return c.id == id; });
    }

    // The webcam the user chose, if connected. Its id can change with the USB
    // port, so fall back to its name.
    Camera preferredCamera() {
        Camera saved = p.savedCamera();
        for (const Camera& c : list) if (c.id == saved.id) return c;
        for (const Camera& c : list) if (!saved.name.empty() && c.name == saved.name) return c;
        return {};
    }

    void openBest() {
        Camera preferred = preferredCamera();
        if (!preferred.id.empty() && !failed.count(preferred.id)) {
            attempts = 0;
            open(preferred);
        } else {
            openNext(preferred.id, list);
        }
    }

    void open(Camera camera) { // by value: may be a copy of `cam`
        int gen = ++generation;
        p.close();
        if (camera.id != cam.id) camModes.clear();
        cam = camera;
        camMode = {};
        if (attempts == 0) p.message(L"Connecting to " + camera.name + L"…", false);
        p.changed();

        auto finished = std::make_shared<bool>(false);
        p.open(camera, p.savedMode(camera.name), attempts, attempts >= safeModeFrom, [=](Opened opened) {
            *finished = true;
            if (gen != generation) return;
            if (!opened.modes.empty()) camModes = opened.modes;
            if (opened.result == OpenResult::ok) {
                camMode = opened.mode;
                lastFrames = 0;
                quiet = good = 0;
                p.changed();
                p.after(1000, [=] { tick(gen); });
            } else if (opened.result == OpenResult::blocked) {
                clear();
                p.message(L"Camera access is blocked.\nTurn on camera access for desktop apps in Settings > Privacy & security > Camera.", true);
            } else {
                recover();
            }
        });
        p.after(openTimeout, [=] {
            if (gen != generation || *finished) return;
            p.close(); // queued behind the stuck job, so it must come before abandon()
            if (p.abandon()) {
                failed.insert(camera.id);
                openNext(camera.id, list);
            } else {
                recover(); // this webcam never got its turn
            }
        });
    }

    // Counts ticks rather than clock time, so waking from sleep isn't mistaken for a stall.
    void tick(int gen) {
        if (gen != generation) return;
        long long frames = p.frameCount();
        if (frames != lastFrames) {
            lastFrames = frames;
            quiet = 0;
            if (++good == stableTicks) attempts = 0;
        } else if (++quiet >= (lastFrames ? stallTicks : firstFrameTicks)) {
            recover();
            return;
        }
        p.after(1000, [=] { tick(gen); });
    }

    // The stream stopped or wouldn't open: retry a few times, then move on.
    void recover() {
        if (cam.id.empty()) return;
        int gen = ++generation;
        p.close();
        camMode = {};
        if (attempts >= maxRetries) {
            failed.insert(cam.id);
            openNext(cam.id, list);
            return;
        }
        int delay = retryDelays[attempts++];
        p.message(cam.name + L" stopped responding.\nReconnecting (" + std::to_wstring(attempts) + L" of " +
                      std::to_wstring(maxRetries) + L")…", false);
        p.changed();
        // If it was unplugged, devicesChanged() moves on before this fires.
        p.after(delay, [=] { if (gen == generation) open(cam); });
    }

    // Opens the next usable webcam after `id` in the list `order`.
    void openNext(const std::wstring& id, std::vector<Camera> order) {
        size_t start = 0;
        for (size_t i = 0; i < order.size(); i++) if (order[i].id == id) start = i + 1;
        std::rotate(order.begin(), order.begin() + start, order.end());
        order.insert(order.end(), list.begin(), list.end());
        for (const Camera& c : order) {
            if (failed.count(c.id) || !contains(list, c.id)) continue;
            attempts = 0;
            open(c);
            return;
        }
        clear();
        if (list.empty()) p.message(L"No webcam found.\nPlug one in and it will appear here.", false);
        else p.message(L"The webcam isn’t responding.\nUnplug it and plug it back in, or close other apps that may be using it.", true);
    }

    void clear() {
        ++generation;
        p.close();
        cam = {};
        camModes.clear();
        camMode = {};
        attempts = 0;
        p.changed();
    }
};
