// The Windows side of include/sap_scripting_setup.h: the SAP GUI security key in HKCU (read and write) and HKLM (read,
// both registry views), the question as a task dialog that answers No by itself after kAnswerWithinSeconds (as the
// desktop approval window does), and the result in a message box on its own thread.
#ifdef _WIN32
#include "include/sap_scripting_setup.h"

#include <windows.h>
#include <commctrl.h>

#include <algorithm>
#include <chrono>
#include <thread>

#include <spdlog/spdlog.h>

#include "include/link/desktop_approval.h"
#include "include/packaging.h"
#include "include/system/sap_gui_process.h"
#include "include/text/utf8.h"
#include "include/tray/tray_win32.h"

namespace fairyfly::scripting {

namespace {

std::wstring w(const std::string& s) { return text::utf8_to_wide_lossy(s); }

class Win32Registry final : public Registry {
public:
    std::optional<std::uint32_t> user_value(const std::string& name) override {
        return read(HKEY_CURRENT_USER, name, 0);
    }
    std::vector<std::uint32_t> machine_values(const std::string& name) override {
        std::vector<std::uint32_t> out;
        // a 32-bit SAP GUI on 64-bit Windows reads WOW6432Node: both views count
        for (const REGSAM view : {static_cast<REGSAM>(KEY_WOW64_64KEY), static_cast<REGSAM>(KEY_WOW64_32KEY)})
            if (const auto v = read(HKEY_LOCAL_MACHINE, name, view)) out.push_back(*v);
        return out;
    }
    bool set_user_value(const std::string& name, std::uint32_t value) override {
        const DWORD data = value;
        // HKEY_CURRENT_USER only; RegSetKeyValueW creates the key when it is missing
        const LSTATUS rc = RegSetKeyValueW(HKEY_CURRENT_USER, w(kSecurityKey).c_str(), w(name).c_str(), REG_DWORD, &data,
                                           sizeof data);
        if (rc != ERROR_SUCCESS) spdlog::warn("SAP GUI Scripting: writing HKCU {} failed ({})", name, static_cast<long>(rc));
        return rc == ERROR_SUCCESS;
    }

private:
    static std::optional<std::uint32_t> read(HKEY root, const std::string& name, REGSAM view) {
        HKEY key = nullptr;
        if (RegOpenKeyExW(root, w(kSecurityKey).c_str(), 0, KEY_QUERY_VALUE | view, &key) != ERROR_SUCCESS) return std::nullopt;
        DWORD data = 0, size = sizeof data;
        const LSTATUS rc = RegGetValueW(key, nullptr, w(name).c_str(), RRF_RT_REG_DWORD, nullptr, &data, &size);
        RegCloseKey(key);
        if (rc != ERROR_SUCCESS) return std::nullopt;
        return static_cast<std::uint32_t>(data);
    }
};

/// SAP GUI is installed for this user or machine: its keys exist (SAP Logon writes HKCU ...\SAPGUI Front, the installer
/// HKLM ...\SAP\SAP Shared or ...\SAPGUI Front in either view). Without SAP GUI nothing is offered: a desktop without it
/// must not get a question about its options.
bool sap_gui_installed() {
    const auto exists = [](HKEY root, const wchar_t* path, REGSAM view) {
        HKEY key = nullptr;
        if (RegOpenKeyExW(root, path, 0, KEY_QUERY_VALUE | view, &key) != ERROR_SUCCESS) return false;
        RegCloseKey(key);
        return true;
    };
    if (exists(HKEY_CURRENT_USER, L"Software\\SAP\\SAPGUI Front", 0)) return true;
    for (const REGSAM view : {static_cast<REGSAM>(KEY_WOW64_64KEY), static_cast<REGSAM>(KEY_WOW64_32KEY)})
        if (exists(HKEY_LOCAL_MACHINE, L"SOFTWARE\\SAP\\SAP Shared", view) ||
            exists(HKEY_LOCAL_MACHINE, L"SOFTWARE\\SAP\\SAPGUI Front", view))
            return true;
    return false;
}

using TaskDialogIndirectFn = HRESULT(WINAPI*)(const TASKDIALOGCONFIG*, int*, int*, BOOL*);

TaskDialogIndirectFn task_dialog() {
    static TaskDialogIndirectFn fn = [] {
        HMODULE m = LoadLibraryW(L"comctl32.dll");
        return m ? reinterpret_cast<TaskDialogIndirectFn>(GetProcAddress(m, "TaskDialogIndirect")) : nullptr;
    }();
    return fn;
}

struct Countdown {
    std::chrono::steady_clock::time_point deadline;
    long long shown = -1;
};

std::wstring footer(long long s) { return L"No change is made if you do not answer within " + std::to_wstring(s) + L" s."; }

HRESULT CALLBACK dialog_events(HWND hwnd, UINT msg, WPARAM, LPARAM, LONG_PTR data) {
    auto* st = reinterpret_cast<Countdown*>(data);
    if (msg == TDN_CREATED) {
        SetWindowPos(hwnd, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE);
        SetForegroundWindow(hwnd);
    } else if (msg == TDN_TIMER) {
        const auto left = std::chrono::duration_cast<std::chrono::seconds>(st->deadline - std::chrono::steady_clock::now()).count();
        if (left <= 0) {
            SendMessageW(hwnd, TDM_CLICK_BUTTON, IDNO, 0);   // nobody answered: No
            return S_OK;
        }
        if (left != st->shown) {
            st->shown = left;
            const std::wstring text = footer(left);
            SendMessageW(hwnd, TDM_UPDATE_ELEMENT_TEXT, TDE_FOOTER, reinterpret_cast<LPARAM>(text.c_str()));
        }
    }
    return S_OK;
}

/// The question: Yes / No (default No; Esc, closing it and no answer in time are No).
bool ask_yes_no(const std::string& title, const std::string& text) {
    auto fn = task_dialog();
    if (!fn) {
        spdlog::warn("SAP GUI Scripting: the question cannot be shown (common controls 6 missing)");
        return false;
    }
    // the first paragraph is the instruction, the rest the content
    const auto split = text.find("\n\n");
    const std::wstring head = w(split == std::string::npos ? text : text.substr(0, split));
    const std::wstring body = w(split == std::string::npos ? std::string() : text.substr(split + 2));
    const std::wstring caption = w(title);
    Countdown st;
    st.deadline = std::chrono::steady_clock::now() + std::chrono::seconds(kAnswerWithinSeconds);
    const std::wstring first_footer = footer(kAnswerWithinSeconds);
    TASKDIALOGCONFIG c{};
    c.cbSize = sizeof c;
    c.hInstance = GetModuleHandleW(nullptr);
    c.dwFlags = TDF_ALLOW_DIALOG_CANCELLATION | TDF_CALLBACK_TIMER | TDF_SIZE_TO_CONTENT;
    c.dwCommonButtons = TDCBF_YES_BUTTON | TDCBF_NO_BUTTON;
    c.nDefaultButton = IDNO;
    c.pszWindowTitle = caption.c_str();
    c.pszMainIcon = TD_INFORMATION_ICON;
    c.pszMainInstruction = head.c_str();
    c.pszContent = body.c_str();
    c.pszFooter = first_footer.c_str();
    c.pszFooterIcon = TD_INFORMATION_ICON;
    c.pfCallback = dialog_events;
    c.lpCallbackData = reinterpret_cast<LONG_PTR>(&st);
    int pressed = 0;
    if (FAILED(fn(&c, &pressed, nullptr, nullptr))) return false;
    return pressed == IDYES;
}

/// A message box on its own thread: the caller (a tool call, the tray start) does not wait for OK.
void inform(const std::string& title, const std::string& text) {
    std::thread([title, text] {
        MessageBoxW(nullptr, w(text).c_str(), w(title).c_str(), MB_OK | MB_ICONINFORMATION | MB_TOPMOST | MB_SETFOREGROUND);
    }).detach();
}

}  // namespace

std::shared_ptr<Offer> process_offer() {
    static const std::shared_ptr<Offer> offer = [] {
        Offer::Services s;
        s.registry = std::make_shared<Win32Registry>();
        s.ask = ask_yes_no;
        s.inform = inform;
        s.settings = std::shared_ptr<tray::TraySettings>(tray::make_win32_tray_settings());
        // the Store package's HKCU writes land in its private hive, which SAP GUI never reads (docs/MSIX.md)
        s.can_write = packaging::kPackage == packaging::Package::Msi;
        return std::make_shared<Offer>(std::move(s));
    }();
    return offer;
}

void offer_at_tray_start() {
    std::thread([] {
        try {
            if (!sap_gui_installed()) {
                spdlog::info("SAP GUI Scripting at the tray start: SAP GUI is not installed, nothing to offer");
                return;
            }
            const auto outcome = process_offer()->offer(Offer::Trigger::TrayStart);
            spdlog::info("SAP GUI Scripting at the tray start: {}", outcome_name(outcome));
        } catch (const std::exception& e) {
            spdlog::warn("SAP GUI Scripting: the check at the tray start failed: {}", e.what());
        }
    }).detach();
}

std::optional<std::string> hint_after_failure(const std::string& code, bool backend_scripting_disabled) {
    try {
        if (backend_scripting_disabled) return server_disabled_hint();
        if (!sap_gui_installed()) return std::nullopt;
        const bool logon_running = code == "SAP_LOGON_NOT_RUNNING" && !system::probe_sap_gui(0).process_ids.empty();
        if (!failure_may_be_scripting(code, logon_running)) return std::nullopt;
        auto offer = process_offer();
        Win32Registry registry;
        const State s = inspect(registry);
        if (!s.needs_fix()) return std::nullopt;
        // the question runs beside the call: the call answers at once and never waits 45 s for it (crew review);
        // AskingScope keeps SAP GUI from being restarted while the person is asked
        std::thread([offer, code] {
            try {
                const link::approval::AskingScope asking;
                const auto outcome = offer->offer(Offer::Trigger::CallFailed);
                spdlog::info("SAP GUI Scripting after {}: {}", code, outcome_name(outcome));
            } catch (const std::exception& e) {
                spdlog::warn("SAP GUI Scripting: the offer after a failed call failed: {}", e.what());
            }
        }).detach();
        const std::string hint = call_hint(s, /*offered=*/true, /*fixed=*/false);
        if (hint.empty()) return std::nullopt;
        return hint;
    } catch (const std::exception& e) {
        spdlog::warn("SAP GUI Scripting: the check after a failed call failed: {}", e.what());
        return std::nullopt;
    }
}

}  // namespace fairyfly::scripting
#endif  // _WIN32
