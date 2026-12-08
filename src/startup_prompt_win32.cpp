// The windows of include/startup_assistant.h: "Which SAP system should fairyfly start?" and "Sign in to <system>",
// plain Win32 controls in the system's message font (as the tray's "Network / proxy..." window), topmost, with a
// countdown: nobody answers within the time, the window closes (as the approval window). Shown on the thread of the
// call that needs them (modal message loop); one at a time (startup::Assistant). The typed password is read once into a
// SecretBuffer, the control is emptied, and nothing here logs a typed value.
#include "include/startup_assistant.h"

#ifdef _WIN32

#include <windows.h>

#include <algorithm>
#include <chrono>
#include <optional>
#include <string>
#include <vector>

#include <spdlog/spdlog.h>

#include "include/config/environment.h"
#include "include/credential_store.h"
#include "include/link/desktop_approval.h"
#include "include/link/desktop_approval_win32.h"
#include "include/sap_logon_entries.h"
#include "include/startup_settings.h"
#include "include/text/utf8.h"
#include "include/tray/tray.h"
#include "include/tray/tray_win32.h"
#include "tray/tray_resource.h"

namespace fairyfly::startup {

namespace {

using Clock = std::chrono::steady_clock;

constexpr wchar_t kClass[] = L"fairyfly_startup_prompt";
constexpr UINT_PTR kTimer = 1;
constexpr int kHeadingId = 1900, kTextId = 1901, kProblemId = 1902, kCountdownId = 1903, kFieldBase = 2000;

std::wstring w(const std::string& s) { return text::utf8_to_wide_lossy(s); }
std::string u(const std::wstring& s) { return text::wide_to_utf8_lossy(s); }

struct Field {
    enum class Kind { Edit, Password, Combo };
    std::wstring label;
    Kind kind = Kind::Edit;
    std::vector<std::wstring> choices;
    std::wstring value;
    int limit = 0;
};

struct Form {
    std::wstring title, heading, text;
    std::vector<Field> fields;
    std::wstring ok_label;
    /// The first problem of the typed values in words; nullopt: OK closes the window. Never logs the values.
    std::function<std::optional<std::wstring>(const std::vector<std::wstring>&)> problem;
    Clock::time_point deadline;
    std::function<bool()> stop;
    // results
    Answer answer = Answer::Declined;
    std::vector<std::wstring> values;
    // the window
    HWND hwnd = nullptr;
    HFONT font = nullptr, heading_font = nullptr;
    bool done = false;
};

int scale(HWND h, int px) {
    const UINT dpi = h ? GetDpiForWindow(h) : GetDpiForSystem();
    return MulDiv(px, static_cast<int>(dpi ? dpi : 96), 96);
}

std::wstring read_text(HWND c) {
    const int n = GetWindowTextLengthW(c);
    std::wstring s(static_cast<size_t>(n) + 1, L'\0');
    const int got = GetWindowTextW(c, s.data(), n + 1);
    s.resize(static_cast<size_t>(std::max(0, got)));
    return s;
}

int text_height(HWND h, HFONT font, const std::wstring& text, int width) {
    HDC dc = GetDC(h);
    HGDIOBJ old = SelectObject(dc, font);
    RECT r{0, 0, width, 0};
    DrawTextW(dc, text.c_str(), -1, &r, DT_CALCRECT | DT_WORDBREAK | DT_NOPREFIX);
    SelectObject(dc, old);
    ReleaseDC(h, dc);
    return r.bottom - r.top;
}

std::wstring countdown_text(const Form& f) {
    const auto left = std::chrono::duration_cast<std::chrono::seconds>(f.deadline - Clock::now()).count();
    return L"This window closes in " + std::to_wstring(std::max<long long>(0, left)) +
           L" s if nobody answers; the assistant then gets the error and can ask again.";
}

void create_controls(Form& f) {
    HWND h = f.hwnd;
    const HINSTANCE inst = GetModuleHandleW(nullptr);
    const int x = scale(h, 16), width = scale(h, 460), line = scale(h, 24), gap = scale(h, 8);
    int y = scale(h, 14);
    auto add = [&](const wchar_t* cls, const std::wstring& text, DWORD style, int id, int dx, int cx, int cy, HFONT font,
                   DWORD ex = 0) {
        HWND c = CreateWindowExW(ex, cls, text.c_str(), WS_CHILD | WS_VISIBLE | style, x + dx, y, cx, cy, h,
                                 reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)), inst, nullptr);
        SendMessageW(c, WM_SETFONT, reinterpret_cast<WPARAM>(font), TRUE);
        return c;
    };
    const int heading_h = text_height(h, f.heading_font, f.heading, width);
    add(L"STATIC", f.heading, SS_LEFT | SS_NOPREFIX, kHeadingId, 0, width, heading_h, f.heading_font);
    y += heading_h + gap;
    const int text_h = text_height(h, f.font, f.text, width);
    add(L"STATIC", f.text, SS_LEFT | SS_NOPREFIX, kTextId, 0, width, text_h, f.font);
    y += text_h + gap;
    const int label_w = scale(h, 120), field_w = width - label_w;
    for (size_t i = 0; i < f.fields.size(); ++i) {
        const Field& field = f.fields[i];
        const int id = kFieldBase + static_cast<int>(i);
        add(L"STATIC", field.label, SS_LEFT | SS_NOPREFIX, -1, 0, label_w, line, f.font);
        HWND c = nullptr;
        if (field.kind == Field::Kind::Combo) {
            // editable: the person can also type an entry SAP Logon's files did not list
            c = add(L"COMBOBOX", L"", CBS_DROPDOWN | CBS_AUTOHSCROLL | WS_VSCROLL | WS_TABSTOP | (i == 0 ? WS_GROUP : 0), id,
                    label_w, field_w, scale(h, 220), f.font);
            for (const auto& choice : field.choices)
                SendMessageW(c, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(choice.c_str()));
            SetWindowTextW(c, field.value.c_str());
        } else {
            DWORD style = ES_AUTOHSCROLL | WS_TABSTOP | WS_BORDER | (i == 0 ? WS_GROUP : 0);
            if (field.kind == Field::Kind::Password) style |= ES_PASSWORD;
            c = add(L"EDIT", field.value, style, id, label_w, field_w, line, f.font, WS_EX_CLIENTEDGE);
            if (field.limit > 0) SendMessageW(c, EM_SETLIMITTEXT, static_cast<WPARAM>(field.limit), 0);
        }
        y += line + gap;
    }
    add(L"STATIC", L"", SS_LEFT | SS_NOPREFIX, kProblemId, 0, width, line, f.font);
    y += line;
    add(L"STATIC", countdown_text(f), SS_LEFT | SS_NOPREFIX, kCountdownId, 0, width, line * 2, f.font);
    y += line * 2 + gap;
    const int bw = scale(h, 170), bh = scale(h, 30);
    add(L"BUTTON", f.ok_label, BS_DEFPUSHBUTTON | WS_TABSTOP | WS_GROUP, IDOK, width - bw - scale(h, 100), bw, bh, f.font);
    add(L"BUTTON", L"Cancel", BS_PUSHBUTTON | WS_TABSTOP, IDCANCEL, width - scale(h, 90), scale(h, 90), bh, f.font);
    y += bh + scale(h, 16);

    RECT r{0, 0, width + 2 * x, y};
    AdjustWindowRectExForDpi(&r, GetWindowLongW(h, GWL_STYLE), FALSE, GetWindowLongW(h, GWL_EXSTYLE), GetDpiForWindow(h));
    RECT area{};
    SystemParametersInfoW(SPI_GETWORKAREA, 0, &area, 0);
    const int ww = r.right - r.left, wh = r.bottom - r.top;
    SetWindowPos(h, HWND_TOPMOST, area.left + ((area.right - area.left) - ww) / 2, area.top + ((area.bottom - area.top) - wh) / 2,
                 ww, wh, SWP_NOACTIVATE);
    // the first empty field gets the focus (the password when client and user are known)
    for (size_t i = 0; i < f.fields.size(); ++i)
        if (f.fields[i].value.empty() || i + 1 == f.fields.size()) {
            SetFocus(GetDlgItem(h, kFieldBase + static_cast<int>(i)));
            break;
        }
}

void finish(Form& f, Answer answer) {
    if (f.done) return;
    f.answer = answer;
    if (f.hwnd) DestroyWindow(f.hwnd);
}

/// Reads the fields; empties password controls at once, so the typed password stays in one buffer only.
std::vector<std::wstring> take_values(Form& f) {
    std::vector<std::wstring> values;
    values.reserve(f.fields.size());   // no reallocation: no unscrubbed copy of the password left in freed memory
    for (size_t i = 0; i < f.fields.size(); ++i) {
        HWND c = GetDlgItem(f.hwnd, kFieldBase + static_cast<int>(i));
        values.push_back(read_text(c));
        if (f.fields[i].kind == Field::Kind::Password) SetWindowTextW(c, L"");
    }
    return values;
}

void scrub(std::vector<std::wstring>& values) {
    for (auto& v : values) cred::scrub_string(v);
    values.clear();
}

LRESULT CALLBACK proc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
    auto* f = reinterpret_cast<Form*>(GetWindowLongPtrW(h, GWLP_USERDATA));
    switch (msg) {
    case WM_NCCREATE: {
        f = static_cast<Form*>(reinterpret_cast<CREATESTRUCTW*>(lp)->lpCreateParams);
        f->hwnd = h;
        SetWindowLongPtrW(h, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(f));
        break;
    }
    case WM_CREATE: {
        NONCLIENTMETRICSW m{};
        m.cbSize = sizeof m;
        SystemParametersInfoForDpi(SPI_GETNONCLIENTMETRICS, sizeof m, &m, 0, GetDpiForWindow(h));
        f->font = CreateFontIndirectW(&m.lfMessageFont);
        LOGFONTW bold = m.lfMessageFont;
        bold.lfWeight = FW_SEMIBOLD;
        bold.lfHeight = MulDiv(bold.lfHeight, 5, 4);
        f->heading_font = CreateFontIndirectW(&bold);
        create_controls(*f);
        SetTimer(h, kTimer, 250, nullptr);
        return 0;
    }
    case WM_TIMER:
        if (f && wp == kTimer) {
            bool stopped = false;
            try { stopped = f->stop && f->stop(); } catch (...) { stopped = true; }
            if (stopped) finish(*f, Answer::Stopped);
            else if (Clock::now() >= f->deadline) finish(*f, Answer::TimedOut);
            else SetWindowTextW(GetDlgItem(h, kCountdownId), countdown_text(*f).c_str());
        }
        return 0;
    case WM_COMMAND: {
        if (!f) break;
        const int id = LOWORD(wp);
        if (id == IDOK && HIWORD(wp) == BN_CLICKED) {
            auto values = take_values(*f);
            std::optional<std::wstring> problem;
            try { problem = f->problem ? f->problem(values) : std::nullopt; } catch (...) { problem = L"Check the values."; }
            if (problem) {
                scrub(values);
                SetWindowTextW(GetDlgItem(h, kProblemId), problem->c_str());
                MessageBeep(MB_ICONWARNING);
                return 0;
            }
            f->values = std::move(values);
            finish(*f, Answer::Given);
        } else if (id == IDCANCEL) {
            finish(*f, Answer::Declined);
        }
        return 0;
    }
    case WM_CLOSE:
        if (f) finish(*f, Answer::Declined);
        return 0;
    case WM_DESTROY:
        KillTimer(h, kTimer);
        if (f) f->done = true;
        return 0;
    case WM_NCDESTROY:
        SetWindowLongPtrW(h, GWLP_USERDATA, 0);
        if (f) {
            if (f->font) DeleteObject(f->font);
            if (f->heading_font) DeleteObject(f->heading_font);
            f->font = f->heading_font = nullptr;
            f->hwnd = nullptr;
        }
        break;
    default: break;
    }
    return DefWindowProcW(h, msg, wp, lp);
}

bool register_class() {
    static const bool ok = [] {
        WNDCLASSEXW wc{};
        wc.cbSize = sizeof wc;
        wc.lpfnWndProc = proc;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        wc.hbrBackground = GetSysColorBrush(COLOR_BTNFACE);
        wc.lpszClassName = kClass;
        wc.hIcon = LoadIconW(GetModuleHandleW(nullptr), MAKEINTRESOURCEW(IDI_APP));
        return RegisterClassExW(&wc) != 0 || GetLastError() == ERROR_CLASS_ALREADY_EXISTS;
    }();
    return ok;
}

/// Shows the form modally on this thread until it is answered, stopped or timed out.
Answer run(Form& f) {
    if (!link::approval::desktop_can_ask()) return Answer::Unavailable;   // locked, disconnected, no interactive session
    if (!register_class()) return Answer::Unavailable;
    const link::approval::AskingScope asking;   // no SAP GUI restart while the person is asked
    HWND h = CreateWindowExW(WS_EX_DLGMODALFRAME | WS_EX_CONTROLPARENT | WS_EX_TOPMOST, kClass, f.title.c_str(),
                             WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU, CW_USEDEFAULT, CW_USEDEFAULT, scale(nullptr, 520),
                             scale(nullptr, 400), nullptr, nullptr, GetModuleHandleW(nullptr), &f);
    if (!h) {
        spdlog::warn("startup: the window could not be created (error {})", GetLastError());
        return Answer::Unavailable;
    }
    ShowWindow(h, SW_SHOW);
    SetForegroundWindow(h);
    FLASHWINFO flash{};
    flash.cbSize = static_cast<UINT>(sizeof(flash));
    flash.hwnd = h;
    flash.dwFlags = FLASHW_ALL | FLASHW_TIMERNOFG;
    flash.uCount = 3;
    FlashWindowEx(&flash);
    MSG m;
    while (!f.done) {
        const BOOL got = GetMessageW(&m, nullptr, 0, 0);
        if (got == 0) {   // the process is quitting: close and pass the quit on
            if (f.hwnd) DestroyWindow(f.hwnd);
            f.answer = Answer::Stopped;
            PostQuitMessage(static_cast<int>(m.wParam));
            break;
        }
        if (got < 0) break;
        if (f.hwnd && IsDialogMessageW(f.hwnd, &m)) continue;
        TranslateMessage(&m);
        DispatchMessageW(&m);
    }
    if (f.answer != Answer::Given) scrub(f.values);
    return f.answer;
}

std::string trimmed(const std::string& s) {
    const auto first = s.find_first_not_of(" \t\r\n");
    if (first == std::string::npos) return {};
    return s.substr(first, s.find_last_not_of(" \t\r\n") - first + 1);
}

class Win32Prompter final : public Prompter {
public:
    Answer choose_connection(const std::vector<std::string>& entries, std::chrono::seconds within,
                             const std::function<bool()>& stop, std::string& chosen) override {
        Form f;
        f.title = L"fairyfly – start SAP";
        f.heading = L"Which SAP system should fairyfly start?";
        f.text = L"An AI assistant asked fairyfly for an SAP screen, and no SAP session is open. Choose the SAP Logon entry "
                 L"that fairyfly starts and logs on to whenever it needs SAP. It is saved for your Windows user, as "
                 L"\"fairyfly session default NAME\" does; change it later with that command. "
                 L"\"Allow automatic SAP startup\" in the fairyfly tray switches automatic starts off.";
        if (entries.empty())
            f.text += L"\n\nNo SAP Logon entries were found: type the name exactly as SAP Logon shows it.";
        Field system;
        system.label = L"SAP system:";
        system.kind = Field::Kind::Combo;
        for (const auto& e : entries) system.choices.push_back(w(e));
        if (entries.size() == 1) system.value = w(entries.front());
        f.fields.push_back(std::move(system));
        f.ok_label = L"Save and start SAP";
        f.problem = [](const std::vector<std::wstring>& v) -> std::optional<std::wstring> {
            const std::string name = trimmed(u(v.at(0)));
            if (name.empty()) return std::wstring(L"Choose or type the SAP Logon entry.");
            if (name.size() > 512) return std::wstring(L"The name is too long.");
            return std::nullopt;
        };
        f.deadline = Clock::now() + within;
        f.stop = stop;
        const Answer answer = run(f);
        if (answer == Answer::Given) chosen = trimmed(u(f.values.at(0)));
        f.values.clear();
        return answer;
    }

    Answer ask_credentials(const std::string& connection, const CredentialAnswer& known, std::chrono::seconds within,
                           const std::function<bool()>& stop, CredentialAnswer& answer) override {
        Form f;
        f.title = L"fairyfly – SAP logon";
        f.heading = L"Sign in to " + w(connection);
        f.text = L"fairyfly is starting SAP for an AI assistant and needs your SAP logon details for \"" + w(connection) +
                 L"\". They are stored only in the Windows Credential Manager of your Windows user (as \"fairyfly "
                 L"credentials set\" does) and used to fill the SAP logon screen on this computer. They are never sent to "
                 L"the assistant or the fairyfly cloud. Never type your password into a chat.";
        f.fields.push_back(Field{L"Client:", Field::Kind::Edit, {}, w(known.client), 3});
        f.fields.push_back(Field{L"User:", Field::Kind::Edit, {}, w(known.user), 40});
        f.fields.push_back(Field{L"Password:", Field::Kind::Password, {}, L"", 256});
        f.fields.push_back(Field{L"Language:", Field::Kind::Edit, {}, w(known.language.empty() ? "EN" : known.language), 2});
        f.ok_label = L"Save and sign in";
        f.problem = [](const std::vector<std::wstring>& v) -> std::optional<std::wstring> {
            const auto problem = credential_form_problem(trimmed(u(v.at(0))), trimmed(u(v.at(1))), trimmed(u(v.at(3))),
                                                         v.at(2).empty());
            if (problem) return w(*problem);
            return std::nullopt;
        };
        f.deadline = Clock::now() + within;
        f.stop = stop;
        const Answer outcome = run(f);
        if (outcome == Answer::Given) {
            answer.client = trimmed(u(f.values.at(0)));
            answer.user = trimmed(u(f.values.at(1)));
            answer.password = cred::SecretBuffer(std::move(f.values.at(2)));   // scrubs the moved-from string
            answer.language = trimmed(u(f.values.at(3)));
        }
        scrub(f.values);
        return outcome;
    }
};

}  // namespace

std::shared_ptr<Assistant> make_desktop_assistant() {
    AssistantServices services;
    services.logon_entries = [] { return sap::logon_entry_names(config::Environment::process()); };
    services.current_default = [] {
        return tray::make_win32_tray_settings()->get(tray::kSapDefaultConnectionSetting).value_or("");
    };
    services.save_default = [](const std::string& name) {
        auto settings = tray::make_win32_tray_settings();
        return configure_default(*settings, name);
    };
    std::shared_ptr<cred::CredentialStore> store = cred::make_default_store();
    services.store = [store] { return store.get(); };
    return std::make_shared<Assistant>(std::make_shared<Win32Prompter>(), std::move(services));
}

}  // namespace fairyfly::startup

#endif  // _WIN32
