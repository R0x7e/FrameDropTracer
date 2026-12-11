// window_focus.cpp - 窗口/焦点/显示模式采集实现
#include "window_focus.h"

#include <vector>
#include <string>

#include "util.h"

namespace {

// 判定窗口是否覆盖整个主屏幕（作为"全屏"的启发式）
bool isFullscreenWindow(HWND hwnd) {
    if (!hwnd) return false;
    LONG style = GetWindowLongW(hwnd, GWL_STYLE);
    if ((style & WS_CHILD) != 0) return false;  // 子窗口不算
    RECT r;
    if (!GetWindowRect(hwnd, &r)) return false;
    int sw = GetSystemMetrics(SM_CXSCREEN);
    int sh = GetSystemMetrics(SM_CYSCREEN);
    return (r.left <= 0 && r.top <= 0 && r.right >= sw && r.bottom >= sh);
}

} // namespace

bool WindowFocusCollector::init(const std::string& filePath, ProcessNameCache* nameCache, std::string& err) {
    name_cache_ = nameCache;
    err.clear();

    std::vector<std::string> header = {
        "elapsed_ms", "wallclock",
        "fg_pid", "fg_process", "fg_title",
        "fullscreen", "dwm_composed",
        "screen_width", "screen_height", "refresh_rate"
    };
    if (!writer_.open(filePath, header)) {
        err = "无法打开输出文件: " + filePath;
        return false;
    }

    // DwmIsCompositionEnabled（dwmapi.dll，尽力而为）
    dwm_lib_ = LoadLibraryW(L"dwmapi.dll");
    if (dwm_lib_) {
        fn_dwm_is_composed_ = reinterpret_cast<HRESULT(WINAPI*)(BOOL*)>(
            reinterpret_cast<void*>(GetProcAddress(dwm_lib_, "DwmIsCompositionEnabled")));
    }
    return true;
}

void WindowFocusCollector::sample(uint64_t start100ns) {
    uint64_t now = util::nowFileTime100ns();

    // 前台窗口
    uint32_t fgPid = 0;
    std::string fgProcess;
    std::string fgTitle;
    bool fullscreen = false;

    HWND hwnd = GetForegroundWindow();
    if (hwnd) {
        DWORD pid = 0;
        GetWindowThreadProcessId(hwnd, &pid);
        fgPid = pid;
        fgProcess = name_cache_ ? name_cache_->get(pid) : std::string();
        wchar_t title[512] = { 0 };
        if (GetWindowTextW(hwnd, title, 511) > 0) {
            fgTitle = util::w2u8(title);
        }
        fullscreen = isFullscreenWindow(hwnd);
    }

    // DWM 是否合成
    bool dwmComposed = false;
    BOOL enabled = FALSE;
    if (fn_dwm_is_composed_ && SUCCEEDED(fn_dwm_is_composed_(&enabled))) {
        dwmComposed = (enabled == TRUE);
    }

    // 当前显示模式（分辨率/刷新率）
    int width = 0, height = 0, refresh = 0;
    DEVMODEW dm;
    ZeroMemory(&dm, sizeof(dm));
    dm.dmSize = sizeof(dm);
    if (EnumDisplaySettingsW(nullptr, ENUM_CURRENT_SETTINGS, &dm)) {
        width = (int)dm.dmPelsWidth;
        height = (int)dm.dmPelsHeight;
        refresh = (int)dm.dmDisplayFrequency;
    }

    std::vector<std::string> cells;
    cells.push_back(std::to_string(util::elapsedMs(now, start100ns)));
    cells.push_back(util::formatWallclock(now));
    cells.push_back(std::to_string(fgPid));
    cells.push_back(fgProcess);
    cells.push_back(fgTitle);
    cells.push_back(fullscreen ? "1" : "0");
    cells.push_back(dwmComposed ? "1" : "0");
    cells.push_back(std::to_string(width));
    cells.push_back(std::to_string(height));
    cells.push_back(std::to_string(refresh));
    writer_.writeRow(cells);
}

void WindowFocusCollector::shutdown() {
    if (dwm_lib_) { FreeLibrary(dwm_lib_); dwm_lib_ = nullptr; }
    fn_dwm_is_composed_ = nullptr;
    writer_.close();
}