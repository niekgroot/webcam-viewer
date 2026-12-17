// Tests the switching and retry rules with pretend webcams and a pretend clock.
//   Windows: cl /std:c++17 /EHsc /utf-8 /I. test\controller_test.cpp && controller_test
//   Others:  g++ -std=c++17 -I. test/controller_test.cpp -o controller_test && ./controller_test
#include <cstdio>
#include <cstdlib>
#include <map>
#include "../controller.h"

#define CHECK(x) do { if (!(x)) { printf("FAILED line %d: %s\n", __LINE__, #x); exit(1); } } while (0)

struct Fake : Platform {
    std::vector<Camera> plugged{{L"a", L"A"}, {L"b", L"B"}, {L"c", L"C"}};
    std::set<std::wstring> dead, hung, frozen;
    bool blocked = false, closeStuck = false;
    Camera camera;
    std::map<std::wstring, Mode> savedModes;
    std::multimap<long long, std::function<void()>> timers;
    long long now = 0;
    std::wstring running, text;
    bool retry = false;
    long long openedAt = 0, stoppedAt = -1;
    int opens = 0, abandons = 0;
    std::vector<Mode> modes{{1920, 1080, 60}, {1920, 1080, 30}, {1280, 720, 60}, {640, 480, 30}};

    void after(int ms, std::function<void()> f) override { timers.emplace(now + ms, f); }
    void listCameras(std::function<void(std::vector<Camera>)> f) override { after(5, [=] { f(plugged); }); }
    void open(const Camera& c, Mode saved, int, bool safe, std::function<void(Opened)> done) override {
        opens++;
        if (hung.count(c.id) || closeStuck) return;
        after(50, [=] {
            Opened o;
            bool present = false;
            for (auto& x : plugged) present |= x.id == c.id;
            if (blocked) o.result = OpenResult::blocked;
            else if (present && !dead.count(c.id)) {
                o = {OpenResult::ok, modes, safe ? modes.back() : chooseMode(modes, saved)};
                running = c.id; openedAt = now; stoppedAt = -1;
            }
            done(o);
        });
    }
    void close() override { running.clear(); }
    bool abandon() override { abandons++; bool wasClose = closeStuck; closeStuck = false; return !wasClose; }
    long long frameCount() override {
        if (running.empty() || frozen.count(running)) return 0;
        return ((stoppedAt >= 0 ? stoppedAt : now) - openedAt) / 16;
    }
    void message(const std::wstring& t, bool r) override { text = t; retry = r; }
    void changed() override {}
    Camera savedCamera() override { return camera; }
    void saveCamera(const Camera& c) override { camera = c; }
    Mode savedMode(const std::wstring& n) override { return savedModes[n]; }
    void saveMode(const std::wstring& n, Mode m) override { savedModes[n] = m; }

    void run(long long ms) {
        long long end = now + ms;
        while (!timers.empty() && timers.begin()->first <= end) {
            auto it = timers.begin();
            now = it->first;
            auto f = it->second;
            timers.erase(it);
            f();
        }
        now = end;
    }
    void unplug(const std::wstring& id) {
        std::vector<Camera> keep;
        for (auto& c : plugged) if (c.id != id) keep.push_back(c);
        plugged = keep;
    }
};

int main() {
    { // first run, then choosing a camera and mode
        Fake f; Controller c(f); c.start(); f.run(1000);
        CHECK(f.running == L"a" && c.mode() == (Mode{1920, 1080, 60}));
        c.selectCamera({L"b", L"B"}); f.run(1000);
        CHECK(f.running == L"b" && f.camera.id == L"b");
        c.selectMode({1280, 720, 60}); f.run(1000);
        CHECK(c.mode() == (Mode{1280, 720, 60}) && f.savedModes[L"B"].width == 1280);
        // unplug: next one opens and the choice is kept; replug: it returns
        f.unplug(L"b"); c.streamFailed(); f.run(100); c.devicesChanged(); f.run(1000);
        CHECK(f.running == L"c" && f.camera.id == L"b");
        f.plugged.push_back({L"b2", L"B"}); c.devicesChanged(); f.run(1000); // other port, new id
        CHECK(f.running == L"b2" && c.mode().width == 1280);
        // everything unplugged, then one comes back
        f.plugged.clear(); c.devicesChanged(); f.run(1000);
        CHECK(f.running.empty() && f.text.find(L"No webcam") == 0);
        f.plugged = {{L"a", L"A"}}; c.devicesChanged(); f.run(1000);
        CHECK(f.running == L"a");
    }
    { // saved camera missing at start
        Fake f; f.camera = {L"x", L"X"}; Controller c(f); c.start(); f.run(1000);
        CHECK(f.running == L"a" && f.camera.id == L"x");
    }
    { // stall is noticed and retried; a long good run resets the count
        Fake f; Controller c(f); c.start(); f.run(5000);
        for (int i = 0; i < 8; i++) { f.stoppedAt = f.now; f.run(7000); CHECK(f.running == L"a"); f.run(40000); }
    }
    { // dead camera: six tries, then the next
        Fake f; f.dead = {L"a"}; Controller c(f); c.start(); f.run(30000);
        CHECK(f.running == L"b" && f.opens == 7);
    }
    { // all dead or frozen: bounded, then idle; Try Again works
        for (int frozen = 0; frozen < 2; frozen++) {
            Fake f; (frozen ? f.frozen : f.dead) = {L"a", L"b", L"c"}; Controller c(f); c.start(); f.run(600000);
            CHECK(f.opens == 18 && f.retry && f.running.empty() && f.timers.empty());
            f.dead.clear(); f.frozen.clear(); c.reconnect(); f.run(1000);
            CHECK(f.running == L"a");
        }
    }
    { // opening never returns
        Fake f; f.hung = {L"a", L"b"}; Controller c(f); c.start(); f.run(31000);
        CHECK(f.running == L"c" && f.abandons == 2);
        Fake g; g.hung = {L"a", L"b", L"c"}; Controller d(g); d.start(); g.run(600000);
        CHECK(g.opens == 3 && g.retry && g.timers.empty());
    }
    { // previous camera stuck closing: the new one isn't blamed
        Fake f; Controller c(f); c.start(); f.run(1000);
        f.closeStuck = true; c.selectCamera({L"b", L"B"}); f.run(17000);
        CHECK(f.running == L"b" && f.abandons == 1);
    }
    { // camera access turned off in Windows settings
        Fake f; f.blocked = true; Controller c(f); c.start(); f.run(60000);
        CHECK(f.opens == 1 && f.retry && f.text.find(L"Camera access") == 0);
    }
    { // rapid switching ends on the last choice
        Fake f; Controller c(f); c.start(); f.run(500);
        for (int i = 0; i < 20; i++) { c.selectCamera(f.plugged[i % 3]); f.run(i * 5); }
        f.run(1000); CHECK(f.running == L"b");
    }
    { // menu placement
        std::vector<Mode> all{{3840, 2160, 60}, {3840, 2160, 30}, {3840, 2160, 24}, {2560, 1440, 15}, {2560, 1440, 10}, {1920, 1080, 60}, {1920, 1080, 24}, {640, 480, 30}};
        bool want[] = {1, 1, 0, 1, 0, 1, 0, 0};
        for (size_t i = 0; i < all.size(); i++) CHECK(isMain(all[i], all) == want[i]);
        CHECK(modeLabel(all[0]) == L"4K60" && modeLabel(all[5]) == L"1080p60");
        CHECK(chooseMode(all, {1920, 1080, 50}) == all[5] && chooseMode(all, {}) == all[5] && !chooseMode({}, {}).valid());
    }
    puts("All tests passed");
}
