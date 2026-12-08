#include "include/build_version.h"
#include "include/text/utf8.h"
#include "include/tray/tray_win32.h"
#include "include/tray/tray_contract.h"

#include <windows.h>
#include <shellapi.h>

#include <algorithm>
#include <atomic>
#include <cstring>
#include <deque>
#include <iostream>
#include <mutex>
#include <spdlog/sinks/rotating_file_sink.h>
#include <spdlog/spdlog.h>

#include "include/com/utf8.h"
#include "include/config/data_dir.h"
#include "include/config/mcp_config.h"
#include "include/packaging.h"
#include "include/system/process_probe.h"
#include "tray_resource.h"

namespace fairyfly::tray {

namespace {

// Display text (tooltips, balloons, menu labels, message boxes) never throws on a cut or invalid UTF-8 sequence;
// command lines, environment blocks, registry names/values and mutex names stay strict (com::utf8_to_wide).
std::wstring display_wide(std::string_view s) { return text::utf8_to_wide_lossy(s); }
using com::utf8_to_wide;

constexpr UINT kTrayCallback = WM_APP + 1;
constexpr UINT kMsgRefresh = WM_APP + 2;
constexpr UINT kMsgBalloon = WM_APP + 3;
constexpr UINT kMsgQuit = WM_APP + 4;
constexpr UINT_PTR kTimerId = 1;
constexpr UINT kTickMs = 2000;
constexpr int kIconGiveUpTicks = 30;   // 60 s without a taskbar: tell the person once
constexpr int kFirstCommandId = 1000;
// Another process (a second start, fairyfly-tray.exe --close from the installer) talks to a running tray through these.
using contract::kQuitMessage;
using contract::kShowMenuMessage;
using contract::kWindowClass;

const wchar_t* window_title(TrayKind kind) { return kind == TrayKind::Link ? L"fairyfly link tray" : L"fairyfly MCP tray"; }

void copy_wide(wchar_t* dest, size_t capacity, const std::wstring& src) {
    wcsncpy_s(dest, capacity, src.c_str(), _TRUNCATE);
}

/// Draws a filled circle icon (fallback when the .rc resource is not linked, e.g. in test binaries).
HICON draw_circle_icon(COLORREF color) {
    const int n = 32;
    BITMAPV5HEADER bi{};
    bi.bV5Size = sizeof(bi);
    bi.bV5Width = n;
    bi.bV5Height = -n;
    bi.bV5Planes = 1;
    bi.bV5BitCount = 32;
    bi.bV5Compression = BI_BITFIELDS;
    bi.bV5RedMask = 0x00FF0000;
    bi.bV5GreenMask = 0x0000FF00;
    bi.bV5BlueMask = 0x000000FF;
    bi.bV5AlphaMask = 0xFF000000;
    void* bits = nullptr;
    HDC dc = GetDC(nullptr);
    HBITMAP color_bmp = CreateDIBSection(dc, reinterpret_cast<BITMAPINFO*>(&bi), DIB_RGB_COLORS, &bits, nullptr, 0);
    ReleaseDC(nullptr, dc);
    if (!color_bmp || !bits) return nullptr;
    auto* px = static_cast<DWORD*>(bits);
    for (int y = 0; y < n; ++y)
        for (int x = 0; x < n; ++x) {
            const double dx = x - (n - 1) / 2.0, dy = y - (n - 1) / 2.0;
            const bool inside = dx * dx + dy * dy <= (n / 2.0 - 1) * (n / 2.0 - 1);
            px[y * n + x] = inside ? (0xFF000000u | (GetRValue(color) << 16) | (GetGValue(color) << 8) | GetBValue(color)) : 0u;
        }
    HBITMAP mask = CreateBitmap(n, n, 1, 1, nullptr);
    ICONINFO info{};
    info.fIcon = TRUE;
    info.hbmColor = color_bmp;
    info.hbmMask = mask;
    HICON icon = CreateIconIndirect(&info);
    DeleteObject(color_bmp);
    DeleteObject(mask);
    return icon;
}

/// True when the taskbar uses the light theme (Windows 10 1903+). Missing value: dark, the older default.
bool taskbar_is_light() {
    DWORD value = 0, size = sizeof(value);
    const LONG rc = RegGetValueW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
                                 L"SystemUsesLightTheme", RRF_RT_REG_DWORD, nullptr, &value, &size);
    return rc == ERROR_SUCCESS && value != 0;
}

HICON load_state_icon(TrayKind kind, IconState state, bool light) {
    // resource ids: MCP 10x (dark) / 11x (light), link 12x / 13x; x = running 1, warning 2, stopped 3, error 4
    const int base = (kind == TrayKind::Link ? IDI_LINK_RUNNING : IDI_TRAY_RUNNING) + (light ? 10 : 0);
    int id = base + 2;
    COLORREF color = RGB(140, 140, 140);
    switch (state) {
    case IconState::Running: id = base; color = kind == TrayKind::Link ? RGB(37, 180, 147) : RGB(124, 92, 230); break;
    case IconState::Warning: id = base + 1; color = RGB(224, 168, 0); break;
    case IconState::Error: id = base + 3; color = RGB(214, 48, 49); break;
    case IconState::Stopped: break;
    }
    HICON icon = static_cast<HICON>(LoadImageW(GetModuleHandleW(nullptr), MAKEINTRESOURCEW(id), IMAGE_ICON,
                                               GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON), 0));
    if (!icon) icon = draw_circle_icon(color);
    if (!icon) icon = LoadIconW(nullptr, IDI_APPLICATION);
    return icon;
}

// ---- Tray host ----------------------------------------------------------------------------------
class Win32TrayHost : public TrayHost {
public:
    explicit Win32TrayHost(TrayKind kind) : kind_(kind) {}

    bool run(TrayListener& listener, const std::function<void(bool)>& ready) override {
        listener_ = &listener;
        taskbar_created_ = RegisterWindowMessageW(L"TaskbarCreated");
        show_menu_message_ = RegisterWindowMessageW(kShowMenuMessage);
        quit_message_ = RegisterWindowMessageW(kQuitMessage);

        WNDCLASSW wc{};
        wc.lpfnWndProc = &Win32TrayHost::wnd_proc;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.lpszClassName = kWindowClass;
        RegisterClassW(&wc);
        // A real (hidden) top-level window: message-only windows do not receive the TaskbarCreated broadcast. Its
        // title tells a second start which tray it is.
        HWND hwnd = CreateWindowExW(WS_EX_TOOLWINDOW, wc.lpszClassName, window_title(kind_), WS_POPUP, 0, 0, 0, 0,
                                    nullptr, nullptr, wc.hInstance, this);
        if (!hwnd) {
            ready(false);
            return false;
        }
        // a second start and the installer run unelevated like the tray; this only matters for an elevated tray
        ChangeWindowMessageFilterEx(hwnd, show_menu_message_, MSGFLT_ALLOW, nullptr);
        ChangeWindowMessageFilterEx(hwnd, quit_message_, MSGFLT_ALLOW, nullptr);
        hwnd_ = hwnd;
        // No taskbar yet (an autostart right after logon, Explorer restarting): keep running and add the icon on a
        // later tick or on TaskbarCreated instead of ending the tray.
        icon_added_ = add_icon();
        if (icon_added_) note_icon_added();
        else
            spdlog::warn("tray: the notification icon could not be added yet (error {}, taskbar window {}); retrying",
                         GetLastError(), FindWindowW(L"Shell_TrayWnd", nullptr) ? "present" : "missing");
        spdlog::default_logger()->flush();
        SetTimer(hwnd, kTimerId, kTickMs, nullptr);
        ready(true);
        if (quit_requested_) PostMessageW(hwnd, kMsgQuit, 0, 0);

        MSG msg;
        while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
        hwnd_ = nullptr;
        for (auto& set : icons_)
            for (auto& icon : set) icon = nullptr;
        return true;
    }

    void post_quit() override {
        quit_requested_ = true;
        if (HWND hwnd = hwnd_) PostMessageW(hwnd, kMsgQuit, 0, 0);
    }
    void refresh() override {
        if (HWND hwnd = hwnd_) PostMessageW(hwnd, kMsgRefresh, 0, 0);
    }
    void balloon(const std::string& title, const std::string& text) override {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            balloons_.emplace_back(title, text);
        }
        if (HWND hwnd = hwnd_) PostMessageW(hwnd, kMsgBalloon, 0, 0);
    }
    bool confirm(const std::string& title, const std::string& text) override {
        return MessageBoxW(hwnd_, display_wide(text).c_str(), display_wide(title).c_str(),
                           MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON2 | MB_SETFOREGROUND | MB_TOPMOST) == IDYES;
    }
    void message_box(const std::string& title, const std::string& text) override {
        MessageBoxW(hwnd_, display_wide(text).c_str(), display_wide(title).c_str(),
                    MB_OK | MB_ICONINFORMATION | MB_SETFOREGROUND | MB_TOPMOST);
    }
    bool show_running_instance() override {
        // every window of this tray kind: up to 2026.10.24 all trays were titled "fairyfly MCP tray" and ignore the
        // message, so the first one found may be an old link tray
        struct Search {
            const wchar_t* title;
            UINT message;
            int asked = 0;
        } search{window_title(kind_), RegisterWindowMessageW(kShowMenuMessage)};
        EnumWindows(
            [](HWND hwnd, LPARAM param) -> BOOL {
                auto* s = reinterpret_cast<Search*>(param);
                wchar_t cls[64] = {}, title[64] = {};
                if (!GetClassNameW(hwnd, cls, 64) || wcscmp(cls, kWindowClass) != 0) return TRUE;
                if (!GetWindowTextW(hwnd, title, 64) || wcscmp(title, s->title) != 0) return TRUE;
                DWORD pid = 0;
                GetWindowThreadProcessId(hwnd, &pid);
                // started by the person (Start menu): hand the foreground on, so the menu gets the focus
                if (pid) AllowSetForegroundWindow(pid);
                if (PostMessageW(hwnd, s->message, 0, 0)) ++s->asked;
                return TRUE;
            },
            reinterpret_cast<LPARAM>(&search));
        return search.asked > 0;
    }

private:
    static LRESULT CALLBACK wnd_proc(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam) {
        Win32TrayHost* self = reinterpret_cast<Win32TrayHost*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
        if (msg == WM_NCCREATE) {
            auto* create = reinterpret_cast<CREATESTRUCTW*>(lparam);
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(create->lpCreateParams));
            return DefWindowProcW(hwnd, msg, wparam, lparam);
        }
        if (!self) return DefWindowProcW(hwnd, msg, wparam, lparam);
        return self->handle(hwnd, msg, wparam, lparam);
    }

    LRESULT handle(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam) {
        if (msg == show_menu_message_ && show_menu_message_ != 0) {
            if (icon_added_) show_menu(hwnd, true);
            return 0;
        }
        if (msg == quit_message_ && quit_message_ != 0) {
            // the installer closes the tray before it replaces or removes the files
            spdlog::info("tray: asked to quit by another process (installer)");
            EndMenu();
            listener_->on_action(TrayAction::Quit);
            return 0;
        }
        if (msg == taskbar_created_ && taskbar_created_ != 0) {
            // Explorer (re)started: the icon is gone, add it again. Also broadcast in other cases (the icon still
            // exists, NIM_ADD then fails): a successful NIM_MODIFY means it is there.
            const bool was_added = icon_added_;
            icon_added_ = add_icon() || (was_added && modify_icon());
            if (icon_added_ && !was_added) note_icon_added();
            return 0;
        }
        switch (msg) {
        case kTrayCallback:
            // either button opens the menu; its first line is the status
            if (LOWORD(lparam) == WM_LBUTTONUP || LOWORD(lparam) == WM_RBUTTONUP || LOWORD(lparam) == WM_CONTEXTMENU)
                show_menu(hwnd, false);
            return 0;
        case WM_TIMER:
            if (wparam == kTimerId) {
                if (!icon_added_) {
                    icon_added_ = add_icon();
                    if (icon_added_) note_icon_added();
                    else if (++ticks_without_icon_ == kIconGiveUpTicks) {
                        // still no taskbar: say so once instead of running on invisibly (Quit from the box is not
                        // possible; the log and Task Manager are)
                        spdlog::warn("tray: still no notification icon after {} s", kIconGiveUpTicks * kTickMs / 1000);
                        spdlog::default_logger()->flush();
                        MessageBoxW(hwnd, L"fairyfly is running but could not add its icon to the notification area "
                                          L"(no taskbar). It keeps trying; to end it, use Task Manager.",
                                    L"fairyfly", MB_OK | MB_ICONWARNING | MB_SETFOREGROUND | MB_TOPMOST);
                    }
                }
                listener_->on_tick();
                update_icon();
            }
            return 0;
        case kMsgRefresh: update_icon(); return 0;
        case WM_SETTINGCHANGE:
            // Taskbar switched between light and dark: swap to the matching icon set.
            if (lparam && wcscmp(reinterpret_cast<const wchar_t*>(lparam), L"ImmersiveColorSet") == 0 &&
                taskbar_is_light() != light_taskbar_) {
                light_taskbar_ = !light_taskbar_;
                update_icon(true);
            }
            return 0;
        case kMsgBalloon: {
            if (!icon_added_) return 0;   // kept until the icon exists (note_icon_added posts this again)
            std::deque<std::pair<std::string, std::string>> pending;
            {
                std::lock_guard<std::mutex> lock(mutex_);
                pending.swap(balloons_);
            }
            for (const auto& b : pending) show_balloon(b.first, b.second);
            return 0;
        }
        case WM_CLOSE:
            // `taskkill` without /f and other tools that close a program politely: the same as the menu's Quit. The
            // default (DestroyWindow) only ended this UI thread, and the link ran on without a tray (live 2026-10-29).
            spdlog::info("tray: asked to close (WM_CLOSE)");
            EndMenu();
            listener_->on_action(TrayAction::Quit);
            return 0;
        case kMsgQuit: DestroyWindow(hwnd); return 0;
        case WM_DESTROY:
            KillTimer(hwnd, kTimerId);
            remove_icon();
            PostQuitMessage(0);
            return 0;
        default: break;
        }
        return DefWindowProcW(hwnd, msg, wparam, lparam);
    }

    void note_icon_added() {
        spdlog::info("tray: notification icon added");
        spdlog::default_logger()->flush();
        if (HWND hwnd = hwnd_) PostMessageW(hwnd, kMsgBalloon, 0, 0);   // notices queued while there was no icon
    }

    bool modify_icon() {
        NOTIFYICONDATAW nid = base_data();
        nid.uFlags = NIF_TIP;
        copy_wide(nid.szTip, ARRAYSIZE(nid.szTip), display_wide(current_tip_));
        return Shell_NotifyIconW(NIM_MODIFY, &nid) == TRUE;
    }

    NOTIFYICONDATAW base_data() const {
        NOTIFYICONDATAW nid{};
        nid.cbSize = sizeof(nid);
        nid.hWnd = hwnd_;
        nid.uID = 1;
        return nid;
    }

    HICON icon_for_state(IconState state) {
        HICON& slot = icons_[light_taskbar_ ? 1 : 0][static_cast<size_t>(state)];
        if (!slot) slot = load_state_icon(kind_, state, light_taskbar_);
        return slot;
    }

    bool add_icon() {
        light_taskbar_ = taskbar_is_light();
        const TrayView view = listener_->view();
        NOTIFYICONDATAW nid = base_data();
        nid.uFlags = NIF_ICON | NIF_MESSAGE | NIF_TIP;
        nid.uCallbackMessage = kTrayCallback;
        nid.hIcon = icon_for_state(view.icon);
        copy_wide(nid.szTip, ARRAYSIZE(nid.szTip), display_wide(view.tooltip));
        current_icon_ = view.icon;
        current_tip_ = view.tooltip;
        return Shell_NotifyIconW(NIM_ADD, &nid) == TRUE;
    }

    void update_icon(bool force = false) {
        const TrayView view = listener_->view();
        if (!force && view.icon == current_icon_ && view.tooltip == current_tip_) return;
        NOTIFYICONDATAW nid = base_data();
        nid.uFlags = NIF_ICON | NIF_TIP;
        nid.hIcon = icon_for_state(view.icon);
        copy_wide(nid.szTip, ARRAYSIZE(nid.szTip), display_wide(view.tooltip));
        Shell_NotifyIconW(NIM_MODIFY, &nid);
        current_icon_ = view.icon;
        current_tip_ = view.tooltip;
    }

    void remove_icon() {
        NOTIFYICONDATAW nid = base_data();
        Shell_NotifyIconW(NIM_DELETE, &nid);
    }

    void show_balloon(const std::string& title, const std::string& text) {
        NOTIFYICONDATAW nid = base_data();
        nid.uFlags = NIF_INFO;
        nid.dwInfoFlags = NIIF_INFO;
        copy_wide(nid.szInfoTitle, ARRAYSIZE(nid.szInfoTitle), display_wide(title));
        copy_wide(nid.szInfo, ARRAYSIZE(nid.szInfo), display_wide(text));
        Shell_NotifyIconW(NIM_MODIFY, &nid);
    }

    HMENU build_native(const std::vector<MenuItem>& items, std::vector<TrayAction>& ids) {
        HMENU menu = CreatePopupMenu();
        for (const auto& item : items) {
            if (item.separator) {
                AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
                continue;
            }
            UINT flags = MF_STRING;
            if (!item.enabled) flags |= MF_GRAYED;
            if (item.checked) flags |= MF_CHECKED;
            const std::wstring label = display_wide(item.label);
            if (!item.children.empty()) {
                HMENU sub = build_native(item.children, ids);
                AppendMenuW(menu, flags | MF_POPUP, reinterpret_cast<UINT_PTR>(sub), label.c_str());
            } else {
                ids.push_back(item.action);
                AppendMenuW(menu, flags, static_cast<UINT_PTR>(kFirstCommandId + ids.size() - 1), label.c_str());
            }
        }
        return menu;
    }

    void show_menu(HWND hwnd, bool at_icon) {
        const TrayMenuModel model = listener_->menu();
        std::vector<TrayAction> ids;
        HMENU menu = build_native(model.items, ids);
        if (!model.items.empty() && !model.items.front().separator) SetMenuDefaultItem(menu, 0, TRUE);   // status in bold
        POINT pt;
        GetCursorPos(&pt);
        NOTIFYICONIDENTIFIER icon{};
        icon.cbSize = sizeof(icon);
        icon.hWnd = hwnd;
        icon.uID = 1;
        RECT rect{};
        if (at_icon && SUCCEEDED(Shell_NotifyIconGetRect(&icon, &rect))) {   // opened by a second start, not a click
            pt.x = (rect.left + rect.right) / 2;
            pt.y = (rect.top + rect.bottom) / 2;
        }
        SetForegroundWindow(hwnd);   // required so the menu closes when clicking elsewhere
        const UINT cmd = static_cast<UINT>(TrackPopupMenu(menu, TPM_RETURNCMD | TPM_RIGHTBUTTON | TPM_NONOTIFY,
                                                          pt.x, pt.y, 0, hwnd, nullptr));
        PostMessageW(hwnd, WM_NULL, 0, 0);
        DestroyMenu(menu);
        if (cmd >= static_cast<UINT>(kFirstCommandId) && cmd - kFirstCommandId < ids.size())
            listener_->on_action(ids[cmd - kFirstCommandId]);
    }

    TrayKind kind_;
    TrayListener* listener_ = nullptr;
    std::atomic<HWND> hwnd_{nullptr};
    UINT show_menu_message_ = 0;
    UINT quit_message_ = 0;
    std::atomic<bool> quit_requested_{false};
    UINT taskbar_created_ = 0;
    bool icon_added_ = false;   // the notification icon is in the taskbar (retried on every tick until it is)
    int ticks_without_icon_ = 0;
    HICON icons_[2][4] = {};   // [dark, light taskbar][IconState]
    bool light_taskbar_ = false;
    IconState current_icon_ = IconState::Stopped;
    std::string current_tip_;
    std::mutex mutex_;
    std::deque<std::pair<std::string, std::string>> balloons_;
};

// ---- Small OS helpers ---------------------------------------------------------------------------
class Win32FileOpener : public FileOpener {
public:
    bool open(const std::filesystem::path& path) override {
        const auto result = reinterpret_cast<INT_PTR>(
            ShellExecuteW(nullptr, L"open", path.wstring().c_str(), nullptr, nullptr, SW_SHOWNORMAL));
        return result > 32;
    }
};

std::wstring build_environment_block(const std::vector<std::pair<std::string, std::string>>& extra) {
    std::wstring block;
    wchar_t* env = GetEnvironmentStringsW();
    if (env) {
        for (const wchar_t* p = env; *p;) {
            const size_t len = wcslen(p);
            block.append(p, len + 1);
            p += len + 1;
        }
        FreeEnvironmentStringsW(env);
    }
    for (const auto& kv : extra) block += utf8_to_wide(kv.first) + L"=" + utf8_to_wide(kv.second) + L'\0';
    block += L'\0';
    return block;
}

class Win32ProcessLauncher : public ProcessLauncher {
public:
    std::optional<std::uint32_t> launch(const LaunchRequest& request) override {
        std::wstring command = utf8_to_wide(request.command_line);
        command.push_back(L'\0');
        DWORD flags = CREATE_UNICODE_ENVIRONMENT;
        if (request.detached) flags |= CREATE_NO_WINDOW | DETACHED_PROCESS;
        if (request.new_console) flags |= CREATE_NEW_CONSOLE;
        std::wstring env;
        if (!request.extra_env.empty()) env = build_environment_block(request.extra_env);
        STARTUPINFOW si{};
        si.cb = sizeof(si);
        PROCESS_INFORMATION pi{};
        if (!CreateProcessW(nullptr, command.data(), nullptr, nullptr, FALSE, flags,
                            env.empty() ? nullptr : env.data(), nullptr, &si, &pi))
            return std::nullopt;
        const std::uint32_t pid = pi.dwProcessId;
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
        return pid;
    }
};

class Win32RunKey : public RegistryRunKey {
public:
    bool set(const std::string& name, const std::string& command) override {
        HKEY key = nullptr;
        if (RegCreateKeyExW(HKEY_CURRENT_USER, kSubKey, 0, nullptr, 0, KEY_SET_VALUE, nullptr, &key, nullptr) != ERROR_SUCCESS)
            return false;
        const std::wstring value = utf8_to_wide(command);
        const LONG rc = RegSetValueExW(key, utf8_to_wide(name).c_str(), 0, REG_SZ,
                                       reinterpret_cast<const BYTE*>(value.c_str()),
                                       static_cast<DWORD>((value.size() + 1) * sizeof(wchar_t)));
        RegCloseKey(key);
        return rc == ERROR_SUCCESS;
    }
    bool remove(const std::string& name) override {
        HKEY key = nullptr;
        if (RegOpenKeyExW(HKEY_CURRENT_USER, kSubKey, 0, KEY_SET_VALUE, &key) != ERROR_SUCCESS) return true;   // nothing to remove
        const LONG rc = RegDeleteValueW(key, utf8_to_wide(name).c_str());
        RegCloseKey(key);
        return rc == ERROR_SUCCESS || rc == ERROR_FILE_NOT_FOUND;
    }
    std::optional<std::string> get(const std::string& name) override {
        HKEY key = nullptr;
        if (RegOpenKeyExW(HKEY_CURRENT_USER, kSubKey, 0, KEY_QUERY_VALUE, &key) != ERROR_SUCCESS) return std::nullopt;
        wchar_t buffer[2048];
        DWORD size = sizeof(buffer) - sizeof(wchar_t), type = 0;
        const LONG rc = RegQueryValueExW(key, utf8_to_wide(name).c_str(), nullptr, &type, reinterpret_cast<BYTE*>(buffer), &size);
        RegCloseKey(key);
        if (rc != ERROR_SUCCESS || type != REG_SZ) return std::nullopt;
        buffer[size / sizeof(wchar_t)] = L'\0';
        return com::wide_to_utf8(buffer);
    }

private:
    static constexpr const wchar_t* kSubKey = contract::kRunKey;
};

class Win32TraySettings : public TraySettings {
public:
    std::optional<std::string> get(const std::string& name) override {
        wchar_t buffer[512];
        DWORD size = sizeof(buffer);
        if (RegGetValueW(HKEY_CURRENT_USER, kSubKey, utf8_to_wide(name).c_str(), RRF_RT_REG_SZ, nullptr, buffer, &size) != ERROR_SUCCESS)
            return std::nullopt;
        return com::wide_to_utf8(buffer);
    }
    SettingRead read(const std::string& name) override {
        wchar_t buffer[512];
        DWORD size = sizeof(buffer);
        const LSTATUS rc = RegGetValueW(HKEY_CURRENT_USER, kSubKey, utf8_to_wide(name).c_str(), RRF_RT_REG_SZ, nullptr, buffer, &size);
        if (rc == ERROR_SUCCESS) return {SettingRead::State::Value, com::wide_to_utf8(buffer)};
        if (rc == ERROR_FILE_NOT_FOUND || rc == ERROR_PATH_NOT_FOUND) return {};
        return {SettingRead::State::Unreadable, {}};   // access denied, another value type, too long
    }
    bool set(const std::string& name, const std::string& value) override {
        const std::wstring v = utf8_to_wide(value);
        return RegSetKeyValueW(HKEY_CURRENT_USER, kSubKey, utf8_to_wide(name).c_str(), REG_SZ, v.c_str(),
                               static_cast<DWORD>((v.size() + 1) * sizeof(wchar_t))) == ERROR_SUCCESS;
    }

private:
    static constexpr const wchar_t* kSubKey = contract::kSettingsKey;
};

class Win32SingleInstance : public SingleInstance {
public:
    explicit Win32SingleInstance(std::string name) : name_(std::move(name)) {}
    ~Win32SingleInstance() override {
        if (handle_) CloseHandle(handle_);
    }
    bool acquire() override {
        if (handle_) return true;
        HANDLE h = CreateMutexW(nullptr, FALSE, utf8_to_wide(name_).c_str());
        if (!h) return false;
        if (GetLastError() == ERROR_ALREADY_EXISTS) {
            CloseHandle(h);
            return false;
        }
        handle_ = h;
        return true;
    }
    bool exists() override {
        if (handle_) return false;
        HANDLE h = OpenMutexW(SYNCHRONIZE, FALSE, utf8_to_wide(name_).c_str());
        if (!h) return GetLastError() == ERROR_ACCESS_DENIED;   // held by an elevated process: it exists
        CloseHandle(h);
        return true;
    }

private:
    std::string name_;
    HANDLE handle_ = nullptr;
};

} // namespace

namespace {
/// The tray windows of one kind (class and title, as show_running_instance finds them), any process.
std::vector<std::pair<HWND, DWORD>> tray_windows(TrayKind kind) {
    struct Search {
        const wchar_t* title;
        std::vector<std::pair<HWND, DWORD>> found;
    } search{window_title(kind), {}};
    EnumWindows(
        [](HWND hwnd, LPARAM param) -> BOOL {
            auto* s = reinterpret_cast<Search*>(param);
            wchar_t cls[64] = {}, title[64] = {};
            if (!GetClassNameW(hwnd, cls, 64) || wcscmp(cls, kWindowClass) != 0) return TRUE;
            if (!GetWindowTextW(hwnd, title, 64) || wcscmp(title, s->title) != 0) return TRUE;
            DWORD pid = 0;
            if (GetWindowThreadProcessId(hwnd, &pid) && pid) s->found.emplace_back(hwnd, pid);
            return TRUE;
        },
        reinterpret_cast<LPARAM>(&search));
    return search.found;
}

class Win32TrayInstances : public TrayInstances {
public:
    explicit Win32TrayInstances(TrayKind kind) : kind_(kind) {}
    std::vector<RunningTray> running() override {
        std::vector<RunningTray> out;
        for (const auto& [hwnd, pid] : tray_windows(kind_)) {
            if (std::any_of(out.begin(), out.end(), [pid = pid](const RunningTray& t) { return t.pid == pid; })) continue;
            RunningTray t;
            t.pid = pid;
            if (const auto found = system::os_process_probe().find(pid)) t.image = found->image;
            out.push_back(std::move(t));
        }
        return out;
    }
    bool ask_to_quit(std::uint32_t pid) override {
        const UINT quit = RegisterWindowMessageW(kQuitMessage);
        bool asked = false;
        for (const auto& [hwnd, owner] : tray_windows(kind_))
            if (owner == pid && PostMessageW(hwnd, quit, 0, 0)) asked = true;
        return asked;
    }

private:
    TrayKind kind_;
};
}  // namespace

std::unique_ptr<TrayInstances> make_win32_tray_instances(TrayKind kind) { return std::make_unique<Win32TrayInstances>(kind); }
std::unique_ptr<TrayHost> make_win32_tray_host(TrayKind kind) { return std::make_unique<Win32TrayHost>(kind); }
std::unique_ptr<TraySettings> make_win32_tray_settings() { return std::make_unique<Win32TraySettings>(); }
std::unique_ptr<FileOpener> make_win32_file_opener() { return std::make_unique<Win32FileOpener>(); }
std::unique_ptr<ProcessLauncher> make_win32_process_launcher() { return std::make_unique<Win32ProcessLauncher>(); }
std::unique_ptr<RegistryRunKey> make_win32_run_key() { return std::make_unique<Win32RunKey>(); }
std::unique_ptr<SingleInstance> make_win32_single_instance(const std::string& name) {
    return std::make_unique<Win32SingleInstance>(name);
}

std::string current_exe_path() {
    wchar_t buffer[MAX_PATH * 4];
    const DWORD n = GetModuleFileNameW(nullptr, buffer, ARRAYSIZE(buffer));
    return com::wide_to_utf8(std::wstring_view(buffer, n));
}

std::vector<std::string> current_args() {
    std::vector<std::string> out;
    int argc = 0;
    LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    if (!argv) return out;
    for (int i = 1; i < argc; ++i) out.push_back(com::wide_to_utf8(argv[i]));
    LocalFree(argv);
    return out;
}

bool process_has_console() { return GetConsoleWindow() != nullptr; }

unsigned console_process_count() {
    DWORD ids[8];
    return static_cast<unsigned>(GetConsoleProcessList(ids, ARRAYSIZE(ids)));   // 0 without a console
}

bool startup_error_needs_dialog_here() {
    return startup_error_needs_dialog(is_tray_child_process(), process_has_console(), console_process_count());
}

bool is_tray_child_process() { return config::process_env()(config::env::kTrayChild) == "1"; }

bool is_tray_launched_process() { return is_tray_child_process() && config::process_env()(config::env::kTrayLaunched) == "1"; }

bool is_tray_com_start_process() { return is_tray_child_process() && config::process_env()(config::env::kTrayComStart) == "1"; }

bool path_exists(const std::filesystem::path& path) {
    std::error_code ec;
    return std::filesystem::is_regular_file(path, ec);
}

bool file_not_missing(const std::filesystem::path& path) {
    if (GetFileAttributesW(path.wstring().c_str()) != INVALID_FILE_ATTRIBUTES) return true;
    const DWORD error = GetLastError();
    return error != ERROR_FILE_NOT_FOUND && error != ERROR_PATH_NOT_FOUND;
}

void detach_console() { FreeConsole(); }

void clear_tray_child_marker() {
    config::unset_process_env(config::env::kTrayChild);
    config::unset_process_env(config::env::kTrayLaunched);
    config::unset_process_env(config::env::kTrayComStart);
}

std::string route_logging_to_file(const std::string& file_name) {
    const auto dir = log_directory(config::process_env());
    if (dir.empty()) return {};   // no data directory: the logger stays as it is
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    const auto file = dir / file_name;
    try {
        auto sink = std::make_shared<spdlog::sinks::rotating_file_sink_mt>(file.string(), 5 * 1024 * 1024, 3);
        auto logger = std::make_shared<spdlog::logger>("fairyfly", sink);
        logger->set_level(spdlog::level::info);
        logger->flush_on(spdlog::level::warn);
        spdlog::set_default_logger(logger);
        spdlog::info("{}", build_description());   // which build wrote this log (a development build: its commit)
        // the start's data directory move (stderr has nobody reading it in a tray): failures and every conflict
        if (const auto moved = config::last_migration())
            for (const auto& warning : config::migration_warnings(*moved)) spdlog::warn("{}", warning);
    } catch (const std::exception&) {
    }
    return file.string();
}

TrayStart prepare_tray_start(const std::string& mutex_name) {
    TrayStart start;
    start.entry.tray_requested = true;
    start.entry.is_child = is_tray_child_process();
    start.entry.has_console = process_has_console();
    start.entry.exe = current_exe_path();
    start.entry.args = current_args();   // the detached child (and the autostart) get the same arguments
    // the Run value starts fairyfly-tray.exe when it is installed: no console window at logon
    start.program = tray_start_program(start.entry.exe, path_exists);
    start.entry.run_key_autostart = packaging::run_key_autostart(packaging::kPackage);   // MSIX: its StartupTask
    start.registry = make_win32_run_key();
    start.launcher = make_win32_process_launcher();
    start.guard = make_win32_single_instance(mutex_name);
    return start;
}

std::optional<int> settle_tray_start(TrayStart& start, TrayKind kind, const std::string& title) {
    TrayEntryServices services;
    services.registry = start.registry.get();
    services.launcher = start.launcher.get();
    services.guard = start.guard.get();
    services.print = [](const std::string& line) { std::cout << line << std::endl; };
    const TrayEntryResult decided = decide_tray_entry(start.entry, services);
    if (decided.outcome == TrayEntryOutcome::Failed && startup_error_needs_dialog_here())
        make_win32_tray_host()->message_box(title, decided.message);   // nobody reads this console
    if (decided.outcome == TrayEntryOutcome::AlreadyRunning) {
        auto other = make_win32_tray_host(kind);
        if (!other->show_running_instance() && startup_error_needs_dialog_here())
            other->message_box(title, "The " + start.entry.name + " is already running: its icon is in the notification area.");
    }
    if (decided.outcome != TrayEntryOutcome::RunHere) return decided.exit_code;
    // From here on this process is the tray: no console, logs to a file.
    if (start.entry.is_child) detach_console();
    start.launched = is_tray_launched_process();
    start.com_start = is_tray_com_start_process();
    clear_tray_child_marker();   // consoles and processes started from the tray are not tray children
    return std::nullopt;
}

} // namespace fairyfly::tray
