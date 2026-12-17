#include "include/system/sap_gui_process.h"

#include <algorithm>
#include <cctype>
#include <iterator>

#include "include/system/unique_handle.h"
#include "include/system/window_owner.h"

#ifdef _WIN32
#include <windows.h>
#include <tlhelp32.h>
#endif

namespace fairyfly::system {

bool is_sap_gui_image(const std::string& file_name) {
    std::string lower = file_name;
    std::transform(lower.begin(), lower.end(), lower.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return lower == "saplogon.exe" || lower == "sapgui.exe" || lower == "saplgpad.exe";
}

nlohmann::json probe_json(const SapGuiProbe& probe) {
    nlohmann::json dialogs = nlohmann::json::array();
    for (const auto& d : probe.native_dialogs)
        dialogs.push_back({{"title", d.title}, {"class", d.class_name}, {"process", d.image}, {"pid", d.process_id}});
    nlohmann::json out = {{"sap_gui_processes", probe.process_ids.size()}, {"native_dialogs", dialogs}};
    if (probe.main_window_enabled) out["main_window_enabled"] = *probe.main_window_enabled;
    if (probe.main_window_hung) out["main_window_hung"] = *probe.main_window_hung;
    return out;
}

#ifdef _WIN32
namespace {

std::string narrow(const wchar_t* text) {
    if (!text || !*text) return {};
    const int size = WideCharToMultiByte(CP_UTF8, 0, text, -1, nullptr, 0, nullptr, nullptr);
    if (size <= 1) return {};
    std::string out(static_cast<std::size_t>(size - 1), '\0');
    WideCharToMultiByte(CP_UTF8, 0, text, -1, out.data(), size, nullptr, nullptr);
    return out;
}

struct SapProcess {
    std::uint32_t pid = 0;
    std::string image;
};

/// SAP GUI processes of this logon session, saplogon.exe first.
std::vector<SapProcess> own_sap_processes() {
    std::vector<SapProcess> found;
    UniqueHandle snapshot(CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0));
    if (!snapshot || snapshot.get() == INVALID_HANDLE_VALUE) return found;
    PROCESSENTRY32W entry{};
    entry.dwSize = sizeof(entry);
    for (BOOL more = Process32FirstW(snapshot.get(), &entry); more; more = Process32NextW(snapshot.get(), &entry)) {
        const std::string image = narrow(entry.szExeFile);
        if (!is_sap_gui_image(image)) continue;
        if (!process_owned_by_current_logon(entry.th32ProcessID)) continue;
        found.push_back({entry.th32ProcessID, image});
    }
    std::stable_partition(found.begin(), found.end(), [](const SapProcess& p) { return _stricmp(p.image.c_str(), "saplogon.exe") == 0; });
    return found;
}

struct DialogScan {
    const std::vector<SapProcess>* processes;
    std::vector<NativeDialog> dialogs;
};

constexpr std::size_t kMaxDialogText = 8 * 1024;
constexpr int kMaxDialogs = 32;

/// WM_GETTEXT with a timeout: GetWindowText cannot read another process's child controls, and a hung SAP GUI must
/// not hang the caller.
std::string window_text_with_timeout(HWND window) {
    wchar_t buffer[2048] = {};
    DWORD_PTR copied = 0;
    if (!SendMessageTimeoutW(window, WM_GETTEXT, static_cast<WPARAM>(std::size(buffer)), reinterpret_cast<LPARAM>(buffer),
                             SMTO_ABORTIFHUNG | SMTO_BLOCK, 200, &copied))
        return {};
    buffer[std::size(buffer) - 1] = L'\0';
    return narrow(buffer);
}

/// The texts of a dialog's Static and Edit controls (the message of a message box), joined by newlines.
std::string dialog_text(HWND dialog) {
    struct Collect {
        std::string text;
    } collect;
    EnumChildWindows(dialog, [](HWND child, LPARAM state) -> BOOL {
        auto* collect = reinterpret_cast<Collect*>(state);
        if (collect->text.size() >= kMaxDialogText) return FALSE;
        wchar_t class_name[32] = {};
        GetClassNameW(child, class_name, 32);
        if (_wcsicmp(class_name, L"Static") != 0 && _wcsicmp(class_name, L"Edit") != 0) return TRUE;
        std::string text = window_text_with_timeout(child);
        if (text.empty()) return TRUE;
        if (!collect->text.empty()) collect->text.push_back('\n');
        collect->text += text;
        if (collect->text.size() > kMaxDialogText) {
            std::size_t cut = kMaxDialogText;   // never inside a UTF-8 sequence: the text goes into JSON
            while (cut > 0 && (static_cast<unsigned char>(collect->text[cut]) & 0xC0) == 0x80) --cut;
            collect->text.resize(cut);
        }
        return TRUE;
    }, reinterpret_cast<LPARAM>(&collect));
    return collect.text;
}

}  // namespace

SapGuiProbe probe_sap_gui(std::uintptr_t main_window) noexcept {
    SapGuiProbe probe;
    try {
        const auto processes = own_sap_processes();
        for (const auto& p : processes) probe.process_ids.push_back(p.pid);
        DialogScan scan{&processes, {}};
        EnumWindows([](HWND window, LPARAM state) -> BOOL {
            auto* scan = reinterpret_cast<DialogScan*>(state);
            if (!IsWindowVisible(window)) return TRUE;
            wchar_t class_name[64] = {};
            GetClassNameW(window, class_name, 64);
            if (wcscmp(class_name, L"#32770") != 0) return TRUE;
            DWORD pid = 0;
            GetWindowThreadProcessId(window, &pid);
            const auto owner = std::find_if(scan->processes->begin(), scan->processes->end(),
                                            [&](const SapProcess& p) { return p.pid == pid; });
            if (owner == scan->processes->end()) return TRUE;
            if (static_cast<int>(scan->dialogs.size()) >= kMaxDialogs) return FALSE;
            wchar_t title[256] = {};
            GetWindowTextW(window, title, 256);
            NativeDialog dialog{reinterpret_cast<std::uintptr_t>(window), pid, owner->image, narrow(title),
                                narrow(class_name)};
            dialog.text = dialog_text(window);
            RECT rect{};
            if (GetWindowRect(window, &rect)) dialog.left = rect.left;
            HWND root = GetAncestor(window, GA_ROOTOWNER);
            dialog.root_owner = reinterpret_cast<std::uintptr_t>(root ? root : window);
            if (root && root != window) {
                wchar_t root_class[64] = {};
                GetClassNameW(root, root_class, 64);
                dialog.root_owner_is_session_window = wcscmp(root_class, L"SAP_FRONTEND_SESSION") == 0;
            }
            scan->dialogs.push_back(std::move(dialog));
            return TRUE;
        }, reinterpret_cast<LPARAM>(&scan));
        probe.native_dialogs = std::move(scan.dialogs);
        if (main_window && window_owned_by_current_logon(main_window)) {
            HWND hwnd = reinterpret_cast<HWND>(main_window);
            probe.main_window_enabled = IsWindowEnabled(hwnd) != FALSE;
            probe.main_window_hung = IsHungAppWindow(hwnd) != FALSE;
        }
    } catch (...) {
    }
    return probe;
}

int dismiss_native_dialogs(const std::vector<NativeDialog>& dialogs) noexcept {
    int sent = 0;
    try {
        for (const auto& d : dialogs) {
            HWND window = reinterpret_cast<HWND>(d.window);
            if (!IsWindow(window) || !window_owned_by_current_logon(d.window)) continue;
            DWORD pid = 0;
            GetWindowThreadProcessId(window, &pid);
            if (pid != d.process_id) continue;   // the handle was reused by another window
            if (PostMessageW(window, WM_COMMAND, MAKEWPARAM(IDCANCEL, BN_CLICKED), 0)) ++sent;
        }
    } catch (...) {
    }
    return sent;
}

FrontendResponse sap_gui_frontend_response(std::chrono::milliseconds answer_within) noexcept {
    FrontendResponse response;
    try {
        const auto processes = own_sap_processes();
        response.running = !processes.empty();
        if (!response.running) return response;
        struct Scan {
            const std::vector<SapProcess>* processes;
            std::vector<HWND> windows;
        } scan{&processes, {}};
        EnumWindows([](HWND window, LPARAM state) -> BOOL {
            auto* scan = reinterpret_cast<Scan*>(state);
            if (!IsWindowVisible(window)) return TRUE;
            DWORD pid = 0;
            GetWindowThreadProcessId(window, &pid);
            for (const auto& p : *scan->processes)
                if (p.pid == pid) {
                    scan->windows.push_back(window);
                    break;
                }
            return TRUE;
        }, reinterpret_cast<LPARAM>(&scan));
        // Windows' own verdict first (no message sent, instant); only then ask the session windows, and stop at the first
        // that does not answer: one is enough, and every unanswered WM_NULL costs `answer_within`.
        std::vector<HWND> sessions;
        for (HWND window : scan.windows) {
            ++response.windows;
            wchar_t class_name[64] = {};
            GetClassNameW(window, class_name, 64);
            if (wcscmp(class_name, L"SAP_FRONTEND_SESSION") == 0) sessions.push_back(window);
            if (IsHungAppWindow(window)) ++response.hung_windows;
        }
        response.session_windows = static_cast<int>(sessions.size());
        if (response.hung_windows == 0) {
            for (HWND window : sessions) {
                DWORD_PTR ignored = 0;
                SetLastError(0);
                if (SendMessageTimeoutW(window, WM_NULL, 0, 0, SMTO_ABORTIFHUNG | SMTO_BLOCK,
                                        static_cast<UINT>(answer_within.count()), &ignored) != 0)
                    continue;
                // only a timeout means "does not answer"; another failure (the window just closed) proves nothing
                if (GetLastError() == ERROR_TIMEOUT && IsWindow(window)) {
                    ++response.hung_windows;
                    break;
                }
            }
        }
        response.hung = response.hung_windows > 0;
    } catch (...) {
    }
    return response;
}

TerminateOutcome terminate_sap_gui_processes(std::chrono::milliseconds wait) noexcept {
    TerminateOutcome outcome;
    try {
        // Open every candidate first and check THAT handle (image and logon session): a process id reused after an
        // earlier SAP process ended can then never be hit, because the handle keeps the checked process.
        struct Held {
            std::uint32_t pid = 0;
            std::string image;
            UniqueHandle process;
        };
        std::vector<Held> held;
        for (const auto& p : own_sap_processes()) {
            UniqueHandle process(OpenProcess(PROCESS_TERMINATE | SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, p.pid));
            if (!process) {
                if (GetLastError() == ERROR_INVALID_PARAMETER) continue;   // gone already
                outcome.found.push_back(p.pid);
                if (outcome.error.empty()) outcome.error = "cannot open " + p.image + " (pid " + std::to_string(p.pid) + ")";
                continue;
            }
            wchar_t path[MAX_PATH] = {};
            DWORD length = MAX_PATH;
            if (!QueryFullProcessImageNameW(process.get(), 0, path, &length)) continue;
            const wchar_t* file = wcsrchr(path, L'\\');
            const std::string image = narrow(file ? file + 1 : path);
            if (!is_sap_gui_image(image) || !process_handle_owned_by_current_logon(process.get(), p.pid)) continue;
            outcome.found.push_back(p.pid);
            held.push_back({p.pid, image, std::move(process)});
        }
        for (auto& h : held) {   // saplogon.exe first (own_sap_processes order)
            DWORD code = 0;
            if (GetExitCodeProcess(h.process.get(), &code) && code != STILL_ACTIVE) {
                outcome.ended.push_back(h.pid);
                continue;
            }
            if (!TerminateProcess(h.process.get(), 1) && outcome.error.empty())
                outcome.error = "cannot end " + h.image + " (pid " + std::to_string(h.pid) + ")";
            if (WaitForSingleObject(h.process.get(), static_cast<DWORD>(wait.count())) == WAIT_OBJECT_0)
                outcome.ended.push_back(h.pid);
            else if (outcome.error.empty())
                outcome.error = h.image + " (pid " + std::to_string(h.pid) + ") did not end in time";
        }
    } catch (...) {
        if (outcome.error.empty()) outcome.error = "unexpected failure while ending SAP GUI";
    }
    return outcome;
}

#else
SapGuiProbe probe_sap_gui(std::uintptr_t) noexcept { return {}; }
int dismiss_native_dialogs(const std::vector<NativeDialog>&) noexcept { return 0; }
TerminateOutcome terminate_sap_gui_processes(std::chrono::milliseconds) noexcept { return {}; }
FrontendResponse sap_gui_frontend_response(std::chrono::milliseconds) noexcept { return {}; }
#endif

}  // namespace fairyfly::system
