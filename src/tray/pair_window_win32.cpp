// The link tray's pairing window (include/tray/pair_window.h): plain Win32 controls in the system's message font, as
// the "Network / proxy..." window. The pairing (link::link_pair, HTTP with waits of seconds) runs on a worker thread
// and posts what it shows back to the window; the worker never touches a window handle. Closing the window cancels the
// pairing (link_pair's stop flag): nothing is saved before the person confirms the account here.
#include "include/tray/pair_window.h"

#include <windows.h>
#include <commctrl.h>  // EM_SETCUEBANNER

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>

#include "include/link/link_console.h"
#include "include/text/utf8.h"
#include "tray_resource.h"

namespace fairyfly::tray {

namespace {

constexpr UINT kContactingMessage = WM_APP + 51;  // lParam: new std::string, the gateway
constexpr UINT kShownMessage = WM_APP + 52;       // lParam: new link::PairShown
constexpr UINT kConfirmMessage = WM_APP + 53;     // lParam: new std::shared_ptr<Confirm>
constexpr UINT kDoneMessage = WM_APP + 54;        // lParam: new Result
constexpr wchar_t kClass[] = L"fairyfly_pair_window";
constexpr wchar_t kTitle[] = L"fairyfly - Pair with the fairyfly cloud";
constexpr int kQrBorder = 4;  // quiet zone in modules

std::wstring w(const std::string& s) { return text::utf8_to_wide_lossy(s); }
std::string u(const std::wstring& s) { return text::wide_to_utf8_lossy(s); }

/// The worker's question to the window: the account check, answered on the UI thread.
struct Confirm {
    std::string text;
    std::mutex mu;
    std::condition_variable cv;
    bool answered = false;
    bool yes = false;
    void answer(bool value) {
        {
            std::lock_guard<std::mutex> l(mu);
            if (answered) return;
            answered = true;
            yes = value;
        }
        cv.notify_all();
    }
};

/// One pairing run: the worker and the window share it; the window may be gone when the worker finishes.
struct Attempt {
    std::atomic<bool> stop{false};
    std::shared_ptr<std::atomic<HWND>> alive;
    int generation = 0;
};

struct Window {
    PairWindowServices services;
    PairWindowModel model;
    HWND hwnd = nullptr;
    HFONT font = nullptr;
    HFONT big_font = nullptr;
    bool modal_done = false;
    std::shared_ptr<std::atomic<HWND>> alive = std::make_shared<std::atomic<HWND>>(nullptr);
    std::shared_ptr<Attempt> attempt;     // the running pairing, if any
    std::shared_ptr<Confirm> confirming;  // the open question, if any
    int generation = 0;
    RECT qr{};                            // where the QR code is painted
};

Window* g_open = nullptr;  // the one open window of this process (UI thread only)

HWND item(HWND h, int id) { return GetDlgItem(h, id); }

int scale(HWND h, int px) {
    const UINT dpi = h ? GetDpiForWindow(h) : GetDpiForSystem();
    return MulDiv(px, static_cast<int>(dpi ? dpi : 96), 96);
}

std::string text_of(HWND h, int id) {
    HWND c = item(h, id);
    const int n = GetWindowTextLengthW(c);
    std::wstring s(static_cast<size_t>(n) + 1, L'\0');
    GetWindowTextW(c, s.data(), n + 1);
    s.resize(static_cast<size_t>(n));
    return u(s);
}

template <typename T>
void post(const std::shared_ptr<std::atomic<HWND>>& alive, UINT msg, int generation, T* payload) {
    HWND h = alive->load();
    if (!h || !PostMessageW(h, msg, static_cast<WPARAM>(generation), reinterpret_cast<LPARAM>(payload))) delete payload;
}

void show(HWND h, int id, bool on) { ShowWindow(item(h, id), on ? SW_SHOWNA : SW_HIDE); }

/// The controls as the model says.
void render(Window& win) {
    HWND h = win.hwnd;
    const PairWindowModel& m = win.model;
    const bool shown = m.stage == PairStage::Showing || m.stage == PairStage::Confirming;
    SetWindowTextW(item(h, kPairStatusText), w(pair_status_text(m)).c_str());
    EnableWindow(item(h, kPairAddressEdit), m.stage == PairStage::Address || m.stage == PairStage::Failed);
    show(h, kPairStartButton, m.stage == PairStage::Address);
    show(h, kPairRetryButton, m.stage == PairStage::Failed);
    show(h, kPairCodeText, shown);
    show(h, kPairNumberText, shown);
    show(h, kPairHintText, shown);
    if (shown) {
        SetWindowTextW(item(h, kPairCodeText), w(pair_code_text(m.shown)).c_str());
        SetWindowTextW(item(h, kPairNumberText), w(pair_number_text(m.shown)).c_str());
        SetWindowTextW(item(h, kPairHintText), w(pair_hint_text(m.shown)).c_str());
    }
    SetWindowTextW(item(h, kPairCancelButton), m.stage == PairStage::Failed || m.stage == PairStage::Address ? L"Close" : L"Cancel");
    InvalidateRect(h, &win.qr, TRUE);
}

void cancel_attempt(Window& win) {
    if (win.attempt) win.attempt->stop = true;
    if (win.confirming) win.confirming->answer(false);
    win.attempt.reset();
    win.confirming.reset();
}

/// "Pair" / "Try again": checks the address and starts link_pair on a worker thread.
void start(Window& win) {
    if (auto problem = win.model.start(text_of(win.hwnd, kPairAddressEdit))) {
        MessageBoxW(win.hwnd, w(*problem).c_str(), kTitle, MB_OK | MB_ICONWARNING);
        return;
    }
    SetWindowTextW(item(win.hwnd, kPairAddressEdit), w(win.model.address).c_str());
    cancel_attempt(win);
    auto attempt = std::make_shared<Attempt>();
    attempt->alive = win.alive;
    attempt->generation = ++win.generation;
    win.attempt = attempt;
    render(win);
    std::thread([pair = win.services.pair, gateway = win.model.address, attempt] {
        std::ostringstream console;   // the console's text: the window shows its own
        std::istringstream none;
        link::PairIo io;
        io.out = &console;
        io.in = &none;
        io.stop = &attempt->stop;
        const int gen = attempt->generation;
        io.on_contacting = [attempt, gen](const std::string& g) { post(attempt->alive, kContactingMessage, gen, new std::string(g)); };
        io.on_shown = [attempt, gen](const link::PairShown& s) { post(attempt->alive, kShownMessage, gen, new link::PairShown(s)); };
        io.confirm = [attempt, gen](const std::string& text) {
            auto question = std::make_shared<Confirm>();
            question->text = text;
            post(attempt->alive, kConfirmMessage, gen, new std::shared_ptr<Confirm>(question));
            std::unique_lock<std::mutex> l(question->mu);
            // the window answers; closing it (stop) or its end counts as no
            while (!question->answered) {
                if (attempt->stop || !attempt->alive->load()) return false;
                question->cv.wait_for(l, std::chrono::milliseconds(100));
            }
            return question->yes;
        };
        Result result;
        try {
            result = pair ? pair(gateway, io) : Result::fail("PAIRING_FAILED", "pairing is not available here");
        } catch (const std::exception& e) {
            result = Result::fail("PAIRING_FAILED", e.what());
        }
        post(attempt->alive, kDoneMessage, gen, new Result(std::move(result)));
    }).detach();
}

void paint_qr(Window& win, HDC dc) {
    const auto& m = win.model.shown.qr;
    if (!(win.model.stage == PairStage::Showing || win.model.stage == PairStage::Confirming) || m.size <= 0) return;
    const int width = win.qr.right - win.qr.left;
    const int modules = m.size + 2 * kQrBorder;
    const int unit = width / modules;
    if (unit <= 0) return;
    const int side = unit * modules;
    const int x0 = win.qr.left + (width - side) / 2, y0 = win.qr.top;
    RECT all{x0, y0, x0 + side, y0 + side};
    FillRect(dc, &all, static_cast<HBRUSH>(GetStockObject(WHITE_BRUSH)));
    HBRUSH black = static_cast<HBRUSH>(GetStockObject(BLACK_BRUSH));
    for (int y = 0; y < m.size; ++y)
        for (int x = 0; x < m.size; ++x)
            if (m.at(x, y)) {
                RECT r{x0 + (x + kQrBorder) * unit, y0 + (y + kQrBorder) * unit, x0 + (x + kQrBorder + 1) * unit,
                       y0 + (y + kQrBorder + 1) * unit};
                FillRect(dc, &r, black);
            }
}

void create_controls(Window& win) {
    HWND h = win.hwnd;
    const HINSTANCE inst = GetModuleHandleW(nullptr);
    int y = scale(h, 12);
    const int x = scale(h, 14), width = scale(h, 460), line = scale(h, 22), gap = scale(h, 8);
    auto add = [&](const wchar_t* cls, const std::wstring& text, DWORD style, int id, int cx, int cy, int dx = 0, HFONT font = nullptr) {
        HWND c = CreateWindowExW(0, cls, text.c_str(), WS_CHILD | WS_VISIBLE | style, x + dx, y, cx, cy, h,
                                 reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)), inst, nullptr);
        SendMessageW(c, WM_SETFONT, reinterpret_cast<WPARAM>(font ? font : win.font), TRUE);
        return c;
    };
    const int label = scale(h, 120), button = scale(h, 90);
    add(L"STATIC", L"fairyfly service:", SS_LEFT, kPairAddressLabel, label, line);
    add(L"EDIT", w(win.model.address), ES_AUTOHSCROLL | WS_TABSTOP | WS_BORDER, kPairAddressEdit,
        width - label - button - scale(h, 12), line, label);
    add(L"BUTTON", L"&Pair", BS_DEFPUSHBUTTON | WS_TABSTOP, kPairStartButton, button, line + scale(h, 4), width - button);
    y += line + gap * 2;
    add(L"STATIC", L"", SS_LEFT | SS_NOPREFIX, kPairStatusText, width, line * 3);
    y += line * 3 + gap;
    const int qr_side = scale(h, 280);
    win.qr = RECT{x + (width - qr_side) / 2, y, x + (width - qr_side) / 2 + qr_side, y + qr_side};
    y += qr_side + gap;
    add(L"STATIC", L"", SS_CENTER | SS_NOPREFIX, kPairNumberText, width, scale(h, 40), 0, win.big_font);
    y += scale(h, 40) + gap;
    add(L"STATIC", L"", SS_CENTER | SS_NOPREFIX, kPairCodeText, width, line);
    y += line + gap / 2;
    add(L"STATIC", L"", SS_CENTER | SS_NOPREFIX, kPairHintText, width, line);
    y += line + gap * 2;
    const int bh = scale(h, 28);
    add(L"BUTTON", L"&Try again", BS_PUSHBUTTON | WS_TABSTOP, kPairRetryButton, button, bh, width - 2 * button - scale(h, 8));
    add(L"BUTTON", L"Cancel", BS_PUSHBUTTON | WS_TABSTOP, kPairCancelButton, button, bh, width - button);
    y += bh + scale(h, 14);

    RECT r{0, 0, width + 2 * x, y};
    AdjustWindowRectExForDpi(&r, GetWindowLongW(h, GWL_STYLE), FALSE, GetWindowLongW(h, GWL_EXSTYLE), GetDpiForWindow(h));
    SetWindowPos(h, nullptr, 0, 0, r.right - r.left, r.bottom - r.top, SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
    SendMessageW(item(h, kPairAddressEdit), EM_SETCUEBANNER, TRUE, reinterpret_cast<LPARAM>(L"https://fairyfly.io"));
    render(win);
}

LRESULT CALLBACK proc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
    auto* win = reinterpret_cast<Window*>(GetWindowLongPtrW(h, GWLP_USERDATA));
    switch (msg) {
    case WM_NCCREATE: {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lp);
        win = static_cast<Window*>(cs->lpCreateParams);
        win->hwnd = h;
        SetWindowLongPtrW(h, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(win));
        break;
    }
    case WM_CREATE: {
        NONCLIENTMETRICSW m{};
        m.cbSize = sizeof m;
        SystemParametersInfoForDpi(SPI_GETNONCLIENTMETRICS, sizeof m, &m, 0, GetDpiForWindow(h));
        win->font = CreateFontIndirectW(&m.lfMessageFont);
        LOGFONTW big = m.lfMessageFont;
        big.lfHeight *= 2;
        big.lfWeight = FW_BOLD;
        win->big_font = CreateFontIndirectW(&big);
        win->alive->store(h);
        create_controls(*win);
        return 0;
    }
    case WM_PAINT: {
        PAINTSTRUCT ps;
        HDC dc = BeginPaint(h, &ps);
        if (win) paint_qr(*win, dc);
        EndPaint(h, &ps);
        return 0;
    }
    case WM_COMMAND: {
        if (!win) break;
        const int id = LOWORD(wp);
        const int code = HIWORD(wp);
        if (code != BN_CLICKED) return 0;
        if (id == kPairStartButton || id == IDOK) {
            if (win->model.stage == PairStage::Address) start(*win);
            else if (win->model.stage == PairStage::Failed) {
                win->model.retry();
                start(*win);
            }
        } else if (id == kPairRetryButton) {
            win->model.retry();
            start(*win);
        } else if (id == kPairCancelButton || id == IDCANCEL) {
            DestroyWindow(h);
        }
        return 0;
    }
    case kContactingMessage: {
        std::unique_ptr<std::string> g(reinterpret_cast<std::string*>(lp));
        if (win && static_cast<int>(wp) == win->generation) {
            win->model.contacting(*g);
            render(*win);
        }
        return 0;
    }
    case kShownMessage: {
        std::unique_ptr<link::PairShown> s(reinterpret_cast<link::PairShown*>(lp));
        if (win && static_cast<int>(wp) == win->generation) {
            win->model.showing(*s);
            render(*win);
        }
        return 0;
    }
    case kConfirmMessage: {
        std::unique_ptr<std::shared_ptr<Confirm>> q(reinterpret_cast<std::shared_ptr<Confirm>*>(lp));
        if (!win || static_cast<int>(wp) != win->generation) {
            (*q)->answer(false);
            return 0;
        }
        win->confirming = *q;
        win->model.confirming((*q)->text);
        render(*win);
        // default No: Enter does not give an account control over this desktop
        const int answer = MessageBoxW(h, w((*q)->text + "\n\nIs this your own account and organisation?").c_str(), kTitle,
                                       MB_YESNO | MB_ICONQUESTION | MB_DEFBUTTON2);
        (*q)->answer(answer == IDYES);
        if (win->confirming == *q) win->confirming.reset();
        return 0;
    }
    case kDoneMessage: {
        std::unique_ptr<Result> r(reinterpret_cast<Result*>(lp));
        if (!win || static_cast<int>(wp) != win->generation) return 0;
        win->attempt.reset();
        win->model.finished(*r);
        if (win->model.stage == PairStage::Done) {
            if (win->services.paired) win->services.paired(win->model.paired_text);
            DestroyWindow(h);
            return 0;
        }
        render(*win);
        return 0;
    }
    case WM_CLOSE: DestroyWindow(h); return 0;
    case WM_DESTROY:
        if (win) {
            win->alive->store(nullptr);
            cancel_attempt(*win);   // nothing is saved: the pairing stops before the account check
            win->modal_done = true;
        }
        return 0;
    case WM_NCDESTROY:  // after the children: their fonts can go now
        SetWindowLongPtrW(h, GWLP_USERDATA, 0);
        if (win) {
            if (win->font) DeleteObject(win->font);
            if (win->big_font) DeleteObject(win->big_font);
            win->font = nullptr;
            win->big_font = nullptr;
            if (win->hwnd == h) win->hwnd = nullptr;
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

HWND create(Window& win) {
    if (!register_class()) return nullptr;
    const DWORD style = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_CLIPCHILDREN;
    HWND h = CreateWindowExW(WS_EX_DLGMODALFRAME | WS_EX_CONTROLPARENT, kClass, kTitle, style, CW_USEDEFAULT, CW_USEDEFAULT,
                             scale(nullptr, 520), scale(nullptr, 640), nullptr, nullptr, GetModuleHandleW(nullptr), &win);
    if (!h) return nullptr;
    RECT wr{}, area{};
    GetWindowRect(h, &wr);
    SystemParametersInfoW(SPI_GETWORKAREA, 0, &area, 0);
    SetWindowPos(h, HWND_TOP, area.left + ((area.right - area.left) - (wr.right - wr.left)) / 2,
                 area.top + ((area.bottom - area.top) - (wr.bottom - wr.top)) / 2, 0, 0, SWP_NOSIZE);
    return h;
}

}  // namespace

void show_pair_window(const PairWindowServices& services) {
    if (g_open && g_open->hwnd) {
        SetForegroundWindow(g_open->hwnd);
        return;
    }
    Window win;
    win.services = services;
    win.model.address = services.initial_address.empty() ? std::string(link::kDefaultGateway) : services.initial_address;
    if (!create(win)) return;
    g_open = &win;
    ShowWindow(win.hwnd, SW_SHOW);
    SetForegroundWindow(win.hwnd);
    SetFocus(item(win.hwnd, kPairStartButton));
    MSG m;
    while (!win.modal_done) {
        const BOOL got = GetMessageW(&m, nullptr, 0, 0);
        if (got == 0) {  // the tray's Quit: close (cancels the pairing) and pass it on to the tray's own loop
            if (win.hwnd) DestroyWindow(win.hwnd);
            PostQuitMessage(static_cast<int>(m.wParam));
            break;
        }
        if (got < 0) break;
        if (win.hwnd && IsDialogMessageW(win.hwnd, &m)) continue;
        TranslateMessage(&m);
        DispatchMessageW(&m);
    }
    g_open = nullptr;
}

void* create_pair_window(const PairWindowServices& services) {
    auto* win = new Window;  // owned by the test process until it ends (a test helper)
    win->services = services;
    win->model.address = services.initial_address.empty() ? std::string(link::kDefaultGateway) : services.initial_address;
    HWND h = create(*win);
    if (!h) {
        delete win;
        return nullptr;
    }
    ShowWindow(h, SW_SHOWNOACTIVATE);
    UpdateWindow(h);
    return h;
}

}  // namespace fairyfly::tray
