// Webcam Viewer for Windows: the window, menu, settings and background threads.
#include <windows.h>
#include <windowsx.h>
#include <dbt.h>
#include <objbase.h>
#include <condition_variable>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <thread>
#include "capture.h"
#include "controller.h"
#include "renderer.h"

#pragma comment(lib, "user32")
#pragma comment(lib, "gdi32")
#pragma comment(lib, "advapi32")
#pragma comment(lib, "ole32")
#pragma comment(lib, "mf")
#pragma comment(lib, "mfplat")
#pragma comment(lib, "mfreadwrite")
#pragma comment(lib, "mfuuid")
#pragma comment(lib, "d3d11")
#pragma comment(lib, "dxgi")
#pragma comment(lib, "d3dcompiler")
#pragma comment(linker, "\"/manifestdependency:type='win32' name='Microsoft.Windows.Common-Controls' version='6.0.0.0' processorArchitecture='*' publicKeyToken='6595b64144ccf1df' language='*'\"")

using Task = std::function<void()>;

constexpr WCHAR appName[] = L"Webcam Viewer";
constexpr WCHAR windowClass[] = L"WebcamViewerWindow";
constexpr WCHAR videoClass[] = L"WebcamViewerVideo";
constexpr WCHAR settingsKey[] = L"Software\\WebcamViewer";
constexpr WCHAR modesKey[] = L"Software\\WebcamViewer\\Modes";

constexpr UINT WM_RUN_TASK = WM_APP + 1;
enum : UINT { idRetry = 10, idReconnect, idFullScreen, idOnTop, idScale, idActualSize, idQuit, idCamera = 1000, idMode = 2000 };
enum : UINT_PTR { timerIdle = 1, timerDevices, timerDevicesLate, timerFirstTask = 100 };

// KSCATEGORY_VIDEO_CAMERA and KSCATEGORY_CAPTURE
constexpr GUID cameraCategories[] = {
    {0xe5323777, 0xf976, 0x4f5b, {0x9b, 0x55, 0xb9, 0x46, 0x99, 0xc4, 0x6e, 0x44}},
    {0x65e8773d, 0x8f56, 0x11d0, {0xa3, 0xb9, 0x00, 0xa0, 0xc9, 0x22, 0x31, 0x96}},
};

// A thread that runs jobs in order. If a webcam driver blocks it for good, it
// can simply be dropped: the thread is left behind and a new Worker takes over.
class Worker {
public:
    Worker() : state(std::make_shared<State>()) {
        std::thread([state = state] {
            HRESULT com = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
            for (;;) {
                Task job;
                {
                    std::unique_lock<std::mutex> hold(state->lock);
                    state->wake.wait(hold, [&] { return state->quit || !state->jobs.empty(); });
                    if (state->jobs.empty()) break;
                    job = std::move(state->jobs.front());
                    state->jobs.pop_front();
                }
                job();
            }
            if (SUCCEEDED(com)) CoUninitialize();
        }).detach();
    }
    ~Worker() {
        std::lock_guard<std::mutex> hold(state->lock);
        state->quit = true;
        state->wake.notify_one();
    }
    void post(Task job) {
        std::lock_guard<std::mutex> hold(state->lock);
        state->jobs.push_back(std::move(job));
        state->wake.notify_one();
    }

private:
    struct State {
        std::mutex lock;
        std::condition_variable wake;
        std::deque<Task> jobs;
        bool quit = false;
    };
    std::shared_ptr<State> state;
};

// Settings live in the registry, under HKEY_CURRENT_USER\Software\WebcamViewer.
std::wstring readSetting(const WCHAR* key, const std::wstring& name) {
    WCHAR text[1024] = {};
    DWORD bytes = sizeof(text);
    LSTATUS status = RegGetValueW(HKEY_CURRENT_USER, key, name.c_str(), RRF_RT_REG_SZ, nullptr, text, &bytes);
    return status == ERROR_SUCCESS ? text : L"";
}
void writeSetting(const WCHAR* key, const std::wstring& name, const std::wstring& value) {
    RegSetKeyValueW(HKEY_CURRENT_USER, key, name.c_str(), REG_SZ, value.c_str(), static_cast<DWORD>((value.size() + 1) * sizeof(WCHAR)));
}

class App : public Platform {
public:
    int run(HINSTANCE instance, int show) {
        if (!createWindow(instance)) return 1;
        renderer = std::make_unique<Renderer>(video);
        ShowWindow(window, show);
        message(L"Looking for webcams…", false);
        controller.start();

        MSG msg;
        while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
            if (msg.message == WM_KEYDOWN && handleKey(msg.wParam)) continue;
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
        // Release the webcam, but don't let a stuck driver keep the app alive.
        close();
        HANDLE released = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        worker->post([=] { SetEvent(released); });
        WaitForSingleObject(released, 2000);
        TerminateProcess(GetCurrentProcess(), 0);
        return 0;
    }

    // ---- Platform: what the controller asks for ----

    void listCameras(std::function<void(std::vector<Camera>)> done) override {
        lister.post([=] {
            std::vector<Camera> found = findCameras();
            post([=] { done(found); });
        });
    }

    void open(const Camera& camera, Mode saved, int attempt, bool safeMode, std::function<void(Opened)> done) override {
        int id = ++captureId;
        auto began = std::make_shared<bool>(false);
        openBegan = began;
        capture.Attach(new Capture(
            *renderer,
            [=] { post([=] { if (id == captureId) showVideo(true); }); },
            [=] { post([=] { if (id == captureId) controller.streamFailed(); }); }));
        ComPtr<Capture> cap = capture;
        bool useGpu = attempt < 2; // in case the graphics driver's decoder is the problem
        worker->post([=] {
            post([=] { *began = true; });
            Opened opened = cap->open(camera, saved, useGpu, safeMode);
            post([=] { done(opened); });
        });
    }

    void close() override {
        ++captureId;
        showVideo(false);
        if (!capture) return;
        capture->silence();
        ComPtr<Capture> old = capture;
        capture.Reset();
        worker->post([=] { old->stop(); });
    }

    bool abandon() override {
        worker = std::make_unique<Worker>();
        return *openBegan;
    }

    void after(int ms, Task task) override {
        UINT_PTR id = nextTimer++;
        timers[id] = std::move(task);
        SetTimer(window, id, static_cast<UINT>(ms), nullptr);
    }

    long long frameCount() override { return capture ? capture->frames.load() : 0; }

    void message(const std::wstring& text, bool canRetry) override {
        messageText = text;
        ShowWindow(retryButton, canRetry ? SW_SHOW : SW_HIDE);
        layout();
        InvalidateRect(window, nullptr, TRUE);
    }

    void changed() override {
        std::wstring title = appName;
        if (!controller.current().id.empty()) {
            title = controller.current().name;
            if (controller.mode().valid()) title += L" – " + modeLabel(controller.mode());
        }
        SetWindowTextW(window, title.c_str());
        fitActualSize();
    }

    Camera savedCamera() override { return {readSetting(settingsKey, L"CameraId"), readSetting(settingsKey, L"CameraName")}; }
    void saveCamera(const Camera& camera) override {
        writeSetting(settingsKey, L"CameraId", camera.id);
        writeSetting(settingsKey, L"CameraName", camera.name);
    }
    Mode savedMode(const std::wstring& cameraName) override {
        Mode m;
        std::wstring text = readSetting(modesKey, cameraName);
        if (swscanf_s(text.c_str(), L"%dx%d@%d", &m.width, &m.height, &m.fps) != 3) return {};
        return m;
    }
    void saveMode(const std::wstring& cameraName, Mode m) override {
        writeSetting(modesKey, cameraName, std::to_wstring(m.width) + L"x" + std::to_wstring(m.height) + L"@" + std::to_wstring(m.fps));
    }

private:
    HWND window = nullptr, video = nullptr, retryButton = nullptr;
    HMENU menuBar = nullptr, cameraMenu = nullptr;
    HFONT font = nullptr;
    std::wstring messageText;
    std::unique_ptr<Renderer> renderer;
    std::unique_ptr<Worker> worker = std::make_unique<Worker>(); // opens and closes webcams
    Worker lister;                                               // looks for webcams
    ComPtr<Capture> capture;
    std::shared_ptr<bool> openBegan = std::make_shared<bool>(false);
    int captureId = 0;
    std::map<UINT_PTR, Task> timers;
    UINT_PTR nextTimer = timerFirstTask;
    std::vector<Camera> menuCameras; // what the open menu shows
    std::vector<Mode> menuModes;
    bool fullScreen = false, onTop = false, actualSize = false;
    bool fitWhenRestored = false;
    ULONGLONG lastSwitch = 0;
    WINDOWPLACEMENT windowedPlacement = {sizeof(WINDOWPLACEMENT)};
    bool cursorHidden = false;
    POINT lastMouse = {-1, -1};
    Controller controller{*this};

    // Runs a task on the main thread. Can be called from any thread.
    void post(Task task) {
        Task* copy = new Task(std::move(task));
        if (!PostMessageW(window, WM_RUN_TASK, 0, reinterpret_cast<LPARAM>(copy))) delete copy;
    }

    bool createWindow(HINSTANCE instance) {
        WNDCLASSEXW c = {sizeof(c)};
        c.hInstance = instance;
        c.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        c.hIcon = LoadIconW(nullptr, IDI_APPLICATION);
        c.hbrBackground = static_cast<HBRUSH>(GetStockObject(BLACK_BRUSH));
        c.style = CS_DBLCLKS | CS_HREDRAW | CS_VREDRAW;
        c.lpfnWndProc = windowProc;
        c.lpszClassName = windowClass;
        RegisterClassExW(&c);
        c.style = 0;
        c.hbrBackground = nullptr;
        c.lpfnWndProc = videoProc;
        c.lpszClassName = videoClass;
        RegisterClassExW(&c);

        menuBar = CreateMenu();
        cameraMenu = CreatePopupMenu();
        HMENU view = CreatePopupMenu();
        AppendMenuW(view, MF_STRING, idFullScreen, L"&Full Screen\tF11");
        AppendMenuW(view, MF_STRING, idOnTop, L"&Always on Top\tCtrl+T");
        AppendMenuW(view, MF_SEPARATOR, 0, nullptr);
        AppendMenuW(view, MF_STRING, idScale, L"&Scale Video to Window");
        AppendMenuW(view, MF_STRING, idActualSize, L"&Lock Window to Video Size (1:1)");
        AppendMenuW(menuBar, MF_POPUP, reinterpret_cast<UINT_PTR>(cameraMenu), L"&Camera");
        AppendMenuW(menuBar, MF_POPUP, reinterpret_cast<UINT_PTR>(view), L"&View");

        const DWORD style = WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN;
        UINT dpi = GetDpiForSystem();
        RECT r = {0, 0, MulDiv(1280, dpi, 96), MulDiv(720, dpi, 96)};
        AdjustWindowRectExForDpi(&r, style, TRUE, 0, dpi);
        window = CreateWindowExW(0, windowClass, appName, style, CW_USEDEFAULT, CW_USEDEFAULT,
                                 r.right - r.left, r.bottom - r.top, nullptr, menuBar, instance, this);
        if (!window) return false;
        video = CreateWindowExW(0, videoClass, L"", WS_CHILD | WS_CLIPSIBLINGS, 0, 0, 1, 1, window, nullptr, instance, this);
        retryButton = CreateWindowExW(0, L"BUTTON", L"Try again", WS_CHILD | BS_PUSHBUTTON, 0, 0, 1, 1, window,
                                      reinterpret_cast<HMENU>(static_cast<UINT_PTR>(idRetry)), instance, nullptr);
        if (!video || !retryButton) return false;
        updateFont();
        setOnTop(readSetting(settingsKey, L"AlwaysOnTop") == L"1");
        setActualSize(readSetting(settingsKey, L"ActualSize") == L"1");

        for (const GUID& category : cameraCategories) {
            DEV_BROADCAST_DEVICEINTERFACE_W filter = {};
            filter.dbcc_size = sizeof(filter);
            filter.dbcc_devicetype = DBT_DEVTYP_DEVICEINTERFACE;
            filter.dbcc_classguid = category;
            RegisterDeviceNotificationW(window, &filter, DEVICE_NOTIFY_WINDOW_HANDLE);
        }
        return true;
    }

    void updateFont() {
        if (font) DeleteObject(font);
        font = CreateFontW(-MulDiv(15, GetDpiForWindow(window), 96), 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                           OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH, L"Segoe UI");
        SendMessageW(retryButton, WM_SETFONT, reinterpret_cast<WPARAM>(font), TRUE);
        layout();
    }

    // ---- Video and message ----

    void showVideo(bool on) { ShowWindow(video, on ? SW_SHOWNA : SW_HIDE); }

    // Where the message goes: centred, above the button.
    RECT messageRect(HDC dc) {
        RECT client;
        GetClientRect(window, &client);
        int dpi = static_cast<int>(GetDpiForWindow(window));
        int width = std::min(static_cast<int>(client.right), MulDiv(440, dpi, 96));
        RECT r = {0, 0, width, 0};
        HGDIOBJ old = SelectObject(dc, font);
        DrawTextW(dc, messageText.c_str(), -1, &r, DT_CENTER | DT_WORDBREAK | DT_NOPREFIX | DT_CALCRECT);
        SelectObject(dc, old);
        int height = r.bottom, left = (client.right - width) / 2, top = (client.bottom - height) / 2;
        return {left, top, left + width, top + height};
    }

    void layout() {
        RECT client;
        GetClientRect(window, &client);
        if (video) MoveWindow(video, 0, 0, client.right, client.bottom, FALSE);
        if (!retryButton || !font) return;
        HDC dc = GetDC(window);
        RECT text = messageRect(dc);
        ReleaseDC(window, dc);
        int dpi = static_cast<int>(GetDpiForWindow(window));
        int width = MulDiv(110, dpi, 96), height = MulDiv(32, dpi, 96);
        MoveWindow(retryButton, (client.right - width) / 2, text.bottom + MulDiv(16, dpi, 96), width, height, TRUE);
    }

    void paint() {
        PAINTSTRUCT ps;
        HDC dc = BeginPaint(window, &ps);
        RECT r = messageRect(dc);
        HGDIOBJ old = SelectObject(dc, font);
        SetTextColor(dc, RGB(221, 221, 221));
        SetBkMode(dc, TRANSPARENT);
        DrawTextW(dc, messageText.c_str(), -1, &r, DT_CENTER | DT_WORDBREAK | DT_NOPREFIX);
        SelectObject(dc, old);
        EndPaint(window, &ps);
    }

    // ---- Full screen ----

    void setFullScreen(bool on) {
        if (on == fullScreen) return;
        LONG_PTR style = GetWindowLongPtrW(window, GWL_STYLE);
        if (on) {
            MONITORINFO monitor = {sizeof(monitor)};
            if (!GetWindowPlacement(window, &windowedPlacement) ||
                !GetMonitorInfoW(MonitorFromWindow(window, MONITOR_DEFAULTTONEAREST), &monitor)) return;
            const RECT& m = monitor.rcMonitor;
            fullScreen = true;
            SetMenu(window, nullptr);
            SetWindowLongPtrW(window, GWL_STYLE, style & ~static_cast<LONG_PTR>(WS_OVERLAPPEDWINDOW));
            SetWindowPos(window, HWND_TOP, m.left, m.top, m.right - m.left, m.bottom - m.top, SWP_NOOWNERZORDER | SWP_FRAMECHANGED);
        } else {
            fullScreen = false;
            SetWindowLongPtrW(window, GWL_STYLE, style | WS_OVERLAPPEDWINDOW);
            SetMenu(window, menuBar);
            SetWindowPlacement(window, &windowedPlacement);
            SetWindowPos(window, nullptr, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOOWNERZORDER | SWP_FRAMECHANGED);
            setActualSize(actualSize);
        }
        lastSwitch = GetTickCount64();
        wakeCursor();
    }

    void setOnTop(bool on) {
        onTop = on;
        SetWindowPos(window, on ? HWND_TOPMOST : HWND_NOTOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
        CheckMenuItem(menuBar, idOnTop, MF_BYCOMMAND | (on ? MF_CHECKED : MF_UNCHECKED));
    }
    void toggleOnTop() {
        setOnTop(!onTop);
        writeSetting(settingsKey, L"AlwaysOnTop", onTop ? L"1" : L"0");
    }

    // At actual size the window can't be resized or maximised by hand.
    void setActualSize(bool on) {
        actualSize = on;
        CheckMenuRadioItem(menuBar, idScale, idActualSize, on ? idActualSize : idScale, MF_BYCOMMAND);
        if (fullScreen) return; // applied on leaving full screen
        if (on && IsZoomed(window)) ShowWindow(window, SW_RESTORE);
        const LONG_PTR resizing = WS_THICKFRAME | WS_MAXIMIZEBOX;
        LONG_PTR style = GetWindowLongPtrW(window, GWL_STYLE);
        SetWindowLongPtrW(window, GWL_STYLE, on ? style & ~resizing : style | resizing);
        SetWindowPos(window, nullptr, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED);
        fitActualSize();
    }
    void chooseActualSize(bool on) {
        setActualSize(on);
        writeSetting(settingsKey, L"ActualSize", on ? L"1" : L"0");
    }

    // Makes the window match the video: one video pixel to one screen pixel.
    // A video too big for the screen gets the largest size that fits.
    void fitActualSize() {
        const Mode& m = controller.mode();
        if (!actualSize || fullScreen || !m.valid()) return;
        fitWhenRestored = IsIconic(window) != FALSE;
        if (fitWhenRestored) return;
        MONITORINFO monitor = {sizeof(monitor)};
        if (!GetMonitorInfoW(MonitorFromWindow(window, MONITOR_DEFAULTTONEAREST), &monitor)) return;
        const RECT& room = monitor.rcWork;

        RECT border = {};
        AdjustWindowRectExForDpi(&border, static_cast<DWORD>(GetWindowLongPtrW(window, GWL_STYLE)), TRUE, 0, GetDpiForWindow(window));
        const int borderW = border.right - border.left, borderH = border.bottom - border.top;
        const double scale = std::min({1.0, static_cast<double>(room.right - room.left - borderW) / m.width,
                                       static_cast<double>(room.bottom - room.top - borderH) / m.height});
        const int width = static_cast<int>(m.width * scale) + borderW, height = static_cast<int>(m.height * scale) + borderH;

        RECT now = {};
        GetWindowRect(window, &now);
        // Already right: leave the window where the user put it.
        if (now.right - now.left == width && now.bottom - now.top == height) return;
        const int x = std::max<int>(room.left, std::min<int>(now.left, room.right - width));
        const int y = std::max<int>(room.top, std::min<int>(now.top, room.bottom - height));
        SetWindowPos(window, nullptr, x, y, width, height, SWP_NOZORDER | SWP_NOOWNERZORDER | SWP_NOACTIVATE);
    }

    // Right after a switch, the rest of a double-click may still be arriving.
    bool justSwitched() const { return GetTickCount64() - lastSwitch < GetDoubleClickTime(); }

    void wakeCursor() {
        if (cursorHidden) {
            cursorHidden = false;
            SetCursor(LoadCursorW(nullptr, IDC_ARROW));
        }
        if (fullScreen) SetTimer(window, timerIdle, 2000, nullptr);
        else KillTimer(window, timerIdle);
    }

    bool handleKey(WPARAM key) {
        if (key == VK_ESCAPE && fullScreen) setFullScreen(false);
        else if (key == VK_F11) setFullScreen(!fullScreen);
        else if (key == 'T' && GetKeyState(VK_CONTROL) < 0) toggleOnTop();
        else if (key == 'R' && GetKeyState(VK_CONTROL) < 0) controller.reconnect();
        else return false;
        return true;
    }

    // ---- Menu ----

    // Rebuilds the Camera menu each time it's about to open.
    void fillCameraMenu() {
        while (DeleteMenu(cameraMenu, 0, MF_BYPOSITION)) {}
        menuCameras = controller.cameras();
        menuModes = controller.modes();

        if (menuCameras.empty()) AppendMenuW(cameraMenu, MF_STRING | MF_GRAYED, 0, L"No webcams found");
        for (size_t i = 0; i < menuCameras.size(); i++) {
            std::wstring name;
            for (WCHAR ch : menuCameras[i].name) name += ch == L'&' ? L"&&" : std::wstring(1, ch);
            UINT tick = menuCameras[i].id == controller.current().id ? MF_CHECKED : MF_UNCHECKED;
            AppendMenuW(cameraMenu, MF_STRING | tick, idCamera + i, name.c_str());
        }
        AppendMenuW(cameraMenu, MF_SEPARATOR, 0, nullptr);

        HMENU more = CreatePopupMenu();
        std::wstring moreTitle = L"More resolutions";
        for (size_t i = 0; i < menuModes.size(); i++) {
            const Mode& m = menuModes[i];
            bool current = m == controller.mode(), main = isMain(m, menuModes);
            AppendMenuW(main ? cameraMenu : more, MF_STRING | (current ? MF_CHECKED : MF_UNCHECKED), idMode + i, modeLabel(m).c_str());
            if (current && !main) moreTitle += L" (" + modeLabel(m) + L")";
        }
        if (GetMenuItemCount(more) > 0) AppendMenuW(cameraMenu, MF_POPUP, reinterpret_cast<UINT_PTR>(more), moreTitle.c_str());
        else DestroyMenu(more);
        if (!menuModes.empty()) AppendMenuW(cameraMenu, MF_SEPARATOR, 0, nullptr);

        AppendMenuW(cameraMenu, MF_STRING, idReconnect, L"&Reconnect\tCtrl+R");
        AppendMenuW(cameraMenu, MF_SEPARATOR, 0, nullptr);
        AppendMenuW(cameraMenu, MF_STRING, idQuit, L"E&xit");
    }

    void command(UINT id) {
        if (id >= idMode && id - idMode < menuModes.size()) controller.selectMode(menuModes[id - idMode]);
        else if (id >= idCamera && id - idCamera < menuCameras.size()) controller.selectCamera(menuCameras[id - idCamera]);
        else if (id == idFullScreen) setFullScreen(!fullScreen);
        else if (id == idOnTop) toggleOnTop();
        else if (id == idScale || id == idActualSize) chooseActualSize(id == idActualSize);
        else if (id == idQuit) DestroyWindow(window);
        else if (id == idReconnect || id == idRetry) {
            SetFocus(window);
            controller.reconnect();
        }
    }

    // ---- Window messages ----

    LRESULT handle(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
        switch (msg) {
        case WM_RUN_TASK: {
            std::unique_ptr<Task> task(reinterpret_cast<Task*>(lParam));
            (*task)();
            return 0;
        }
        case WM_TIMER: {
            KillTimer(hwnd, wParam);
            if (wParam == timerIdle) {
                cursorHidden = fullScreen;
                if (cursorHidden) SetCursor(nullptr);
            } else if (wParam == timerDevices || wParam == timerDevicesLate) {
                controller.devicesChanged();
            } else {
                auto it = timers.find(wParam);
                if (it == timers.end()) return 0;
                Task task = std::move(it->second);
                timers.erase(it);
                task();
            }
            return 0;
        }
        case WM_DEVICECHANGE:
            // These come in bursts, so wait for them to settle. Check again later,
            // as a webcam can take a moment to become usable.
            if (wParam == DBT_DEVICEARRIVAL || wParam == DBT_DEVICEREMOVECOMPLETE) {
                SetTimer(hwnd, timerDevices, 300, nullptr);
                SetTimer(hwnd, timerDevicesLate, 2000, nullptr);
            }
            return TRUE;
        case WM_INITMENUPOPUP:
            if (reinterpret_cast<HMENU>(wParam) == cameraMenu) fillCameraMenu();
            return 0;
        case WM_COMMAND:
            command(LOWORD(wParam));
            return 0;
        case WM_LBUTTONDOWN:
            if (fullScreen && !justSwitched()) setFullScreen(false);
            return 0;
        case WM_LBUTTONDBLCLK:
            if (!justSwitched()) setFullScreen(!fullScreen);
            return 0;
        case WM_MOUSEMOVE: {
            // Windows also sends this when the mouse hasn't moved.
            POINT p = {GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
            if (p.x != lastMouse.x || p.y != lastMouse.y) wakeCursor();
            lastMouse = p;
            return 0;
        }
        case WM_SETCURSOR:
            if (cursorHidden && LOWORD(lParam) == HTCLIENT) {
                SetCursor(nullptr);
                return TRUE;
            }
            break;
        case WM_SIZE:
            layout();
            if (wParam == SIZE_RESTORED && fitWhenRestored) fitActualSize();
            return 0;
        case WM_EXITSIZEMOVE: // it may have been moved to a bigger or smaller screen
            fitActualSize();
            return 0;
        case WM_PAINT:
            paint();
            return 0;
        case WM_DPICHANGED: {
            const RECT* r = reinterpret_cast<const RECT*>(lParam);
            if (!fullScreen) SetWindowPos(hwnd, nullptr, r->left, r->top, r->right - r->left, r->bottom - r->top, SWP_NOZORDER | SWP_NOACTIVATE);
            updateFont();
            fitActualSize();
            return 0;
        }
        case WM_GETMINMAXINFO:
            if (actualSize) break; // small videos can be below the usual minimum
            reinterpret_cast<MINMAXINFO*>(lParam)->ptMinTrackSize = {320, 240};
            return 0;
        case WM_DESTROY:
            PostQuitMessage(0);
            return 0;
        }
        return DefWindowProcW(hwnd, msg, wParam, lParam);
    }

    static App* appFor(HWND hwnd, UINT msg, LPARAM lParam) {
        if (msg == WM_NCCREATE)
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(reinterpret_cast<CREATESTRUCTW*>(lParam)->lpCreateParams));
        return reinterpret_cast<App*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    }

    static LRESULT CALLBACK windowProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
        App* app = appFor(hwnd, msg, lParam);
        // `window` isn't set until CreateWindowEx returns; leave the first messages to Windows.
        return app && app->window ? app->handle(hwnd, msg, wParam, lParam) : DefWindowProcW(hwnd, msg, wParam, lParam);
    }

    // The video sits in its own child window, so it and the message never draw
    // over each other. Mouse clicks pass through to the main window.
    static LRESULT CALLBACK videoProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
        App* app = appFor(hwnd, msg, lParam);
        switch (msg) {
        case WM_NCHITTEST: return HTTRANSPARENT;
        case WM_ERASEBKGND: return 1;
        case WM_PAINT: ValidateRect(hwnd, nullptr); [[fallthrough]];
        case WM_SIZE:
            if (app && app->renderer) app->renderer->redraw();
            return 0;
        }
        return DefWindowProcW(hwnd, msg, wParam, lParam);
    }
};

int WINAPI wWinMain(_In_ HINSTANCE instance, _In_opt_ HINSTANCE, _In_ LPWSTR, _In_ int show) {
    // Only one copy at a time, as they would compete for the webcam.
    CreateMutexW(nullptr, FALSE, L"WebcamViewerRunning");
    if (GetLastError() == ERROR_ALREADY_EXISTS) {
        if (HWND other = FindWindowW(windowClass, nullptr)) {
            if (IsIconic(other)) ShowWindow(other, SW_RESTORE);
            SetForegroundWindow(other);
        }
        return 0;
    }
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    if (FAILED(CoInitializeEx(nullptr, COINIT_MULTITHREADED)) || FAILED(MFStartup(MF_VERSION))) {
        MessageBoxW(nullptr, L"Windows media features could not be started.", appName, MB_ICONERROR);
        return 1;
    }
    static App app;
    return app.run(instance, show);
}
