#include "include/com/control_views.h"
#include "include/shell_kind.h"
#include "include/com_automation_engine.h"
#include "include/element_errors.h"
#include "include/object_tree_diag.h"
#include "include/session_facts.h"
#include "include/session_info.h"
#include "include/table_data_extractor.h"
#include "include/connection_launcher.h"
#include "include/action_status.h"
#include "include/field_fill_info.h"
#include "include/tab_guard.h"
#include "include/server_clock.h"
#include "include/collection_id_lookup.h"
#include "include/sensitive_data.h"
#include "include/html_viewer_reader.h"
#include "include/com/raii_helpers.h"
#include "include/com/wrapper_helpers.h"
#include "include/constants.h"
#include "include/trace.h"
#include "include/screen_element_collector.h"
#include "include/cli_handler.h"
#include "include/string_utils.h"
#include "include/system/window_owner.h"
#include "include/system/sap_gui_process.h"
#include "include/gui_rules.h"
#include "include/base64.h"
#include <spdlog/spdlog.h>
#include <chrono>
#include <thread>
#include <sstream>
#include <stdexcept>
#include <algorithm>
#include <cctype>
#include <fstream>
#include <regex>
#include <map>
#include <vector>
#include <fmt/format.h>
#ifdef _WIN32
#include <cstdio>
#include <errno.h>
#endif

// CImg for image processing
// Force Windows GDI display (not X11)
#ifdef _WIN32
    #ifndef cimg_display
        #define cimg_display 2  // CIMG_DISPLAY_GDI value
    #endif
#else
    #ifndef cimg_display
        #define cimg_display 0  // Disable display on non-Windows
    #endif
#endif
#include <CImg.h>

namespace fairyfly {
namespace sap {

using utils::TraceGuard;

/// State of a tab page for the inactive-tab check: whether it exists, its caption and whether it is the strip's
/// SelectedTab. Any COM failure reads as "unknown" (not found), so the check never turns into a new error.
static TabPageLookup make_tab_lookup(const ComGuiSessionPtr& session) {
    return [session](const TabPageRef& ref) {
        TabPageState state;
        try {
            auto page = find_element_if_present(session, ref.page_id);
            if (!page) return state;
            state.found = true;
            try { state.text = page->get_string_property(L"Text"); } catch (const std::exception&) {}
            auto strip = find_element_if_present(session, ref.strip_id);
            if (!strip) { state.found = false; return state; }
            auto selected = strip->get_dispatch_property(L"SelectedTab");
            state.selected = selected && ComGuiElement::create(selected)->get_id() == ref.page_id;
        } catch (const std::exception&) {
            state = TabPageState{};
        }
        return state;
    };
}

/// ELEMENT_ON_INACTIVE_TAB when `path` is missing because a tab page above it is not selected.
static std::optional<Result> inactive_tab_error(const ComGuiSessionPtr& session, const std::string& path,
                                                bool offer_activate_tab) {
    try {
        return classify_element_on_inactive_tab(path, make_tab_lookup(session), offer_activate_tab);
    } catch (const std::exception&) {
        return std::nullopt;
    }
}

ComAutomationEngine::ComAutomationEngine()
    : ComAutomationEngine(ApplicationSource([] { return ComGuiApplication::create(); })) {}

ComAutomationEngine::ComAutomationEngine(ComGuiApplicationPtr app)
    : ComAutomationEngine(ApplicationSource([app]() -> ComGuiApplicationPtr {
          if (!app) throw SapLogonNotRunningException("No SAP GUI application was given");
          return app;
      })) {}

ComAutomationEngine::ComAutomationEngine(ApplicationSource source) : source_(std::move(source)) {
    // SAP Logon not running yet is not an error: every call looks it up again (refresh_application).
    refresh_application();
    spdlog::debug("ComAutomationEngine initialized ({})", status_.available ? "SAP Logon found" : status_.detail);
}

void ComAutomationEngine::refresh_application() {
    ComGuiApplicationPtr fresh;
    try {
        fresh = source_ ? source_() : nullptr;
        if (!fresh) throw SapLogonNotRunningException("SAP Logon (saplogon.exe) is not running on this desktop");
    } catch (const ComInitializationException&) {
        throw;  // a broken apartment cannot recover
    } catch (const SapLogonNotRunningException& e) {
        status_ = {false, false, e.what()};
    } catch (const ComException& e) {
        status_ = {false, true, e.what()};
    }
    if (!fresh) {
        if (app_) {
            spdlog::info("SAP Logon is no longer reachable; dropping its scripting objects ({})", status_.detail);
            drop_application();
        } else {
            spdlog::debug("SAP GUI not available: {}", status_.detail);
        }
        return;
    }
    status_ = {true, true, ""};
    if (app_ && app_->same_object(*fresh)) return;  // the same SAP Logon: keep the bound session (fresh is released)
    if (app_)
        spdlog::info("SAP GUI scripting engine changed (SAP Logon was restarted); dropping the old one and its session");
    else
        spdlog::info("SAP GUI scripting engine found (SAP Logon is running)");
    drop_application();
    adopt_application(std::move(fresh));
}

void ComAutomationEngine::adopt_application(ComGuiApplicationPtr app) {
    app_ = std::move(app);
    ++generation_;
    connection_launcher_ = std::make_unique<ConnectionLauncher>(app_);
    try {
        // Bind the first session when there is one (as a new process would).
        if (app_->get_connection_count() > 0) {
            auto connection = app_->get_connection(0);
            if (connection && connection->get_session_count() > 0) {
                bind_session(connection, connection->get_session(0));
                spdlog::debug("Found existing connection and session");
            } else {
                current_connection_ = connection;
            }
        }
    } catch (const ComInitializationException&) {
        throw;
    } catch (const ComException& e) {
        spdlog::warn("SAP GUI connections not readable: {}", e.what());
    }
}

void ComAutomationEngine::drop_application() {
    // Dependents first: every one of them holds proxies into the old SAP Logon.
    screenshot_handler_.reset();
    screen_reader_.reset();
    current_session_ = nullptr;
    current_connection_ = nullptr;
    connection_launcher_.reset();
    app_.reset();
}

const ComGuiApplicationPtr& ComAutomationEngine::require_application() {
    if (!app_) refresh_application();
    if (!app_) {
        if (!status_.sap_logon_running) throw SapLogonNotRunningException(status_.detail);
        throw ComException(status_.detail);
    }
    return app_;
}

void ComAutomationEngine::initialize_services() {
    if (current_session_) {
        auto screenshot_handler = std::make_unique<ScreenshotHandler>(current_session_);
        auto screen_reader = std::make_unique<ScreenReader>(current_session_);
        screenshot_handler_ = std::move(screenshot_handler);
        screen_reader_ = std::move(screen_reader);
        spdlog::debug("Service classes initialized");
    }
}

void ComAutomationEngine::bind_session(ComGuiConnectionPtr connection, ComGuiSessionPtr session) {
    if (!connection || !session) {
        throw ComException("Cannot attach an unavailable SAP session");
    }
    auto screenshot_handler = std::make_unique<ScreenshotHandler>(session);
    auto screen_reader = std::make_unique<ScreenReader>(session);
    current_connection_ = std::move(connection);
    current_session_ = std::move(session);
    screenshot_handler_ = std::move(screenshot_handler);
    screen_reader_ = std::move(screen_reader);
}

ComGuiConnectionPtr ComAutomationEngine::ensure_connection() {
    if (!current_connection_) {
        if (!app_ || app_->get_connection_count() == 0) {
            throw ComException("No SAP connections available");
        }
        current_connection_ = app_->get_connection(0);
    }
    return current_connection_;
}

ComGuiSessionPtr ComAutomationEngine::ensure_session() {
    if (!current_session_) {
        auto conn = ensure_connection();
        if (conn->get_session_count() == 0) {
            throw ComException("No sessions available in connection");
        }
        auto session = conn->get_session(0);
        if (!owner_window_allowed(session))
            throw ComException("SAP GUI window is unavailable to this Windows logon");
        bind_session(conn, std::move(session));
    }
    if (!owner_window_allowed(current_session_))
        throw ComException("SAP GUI window is unavailable to this Windows logon");
    return current_session_;
}

bool ComAutomationEngine::owner_window_allowed(const ComGuiSessionPtr& session) const noexcept {
    if (!owner_window_guard_) return true;
    try {
        if (!session) return false;
        const auto window = session->get_active_window();
        if (!window) return false;
        // SAP's Handle is a signed COM Long; Windows sign-extends user handles.
        const auto raw = window->get_int_property(L"Handle");
        const auto handle = system::sap_com_long_to_window_handle(raw);
        return system::window_owned_by_current_logon(handle);
    } catch (...) { return false; }
}

Result ComAutomationEngine::attach_by_click(int timeout_seconds) {
    const Stopwatch timer;
    Result result;

    try {
        require_application();

        spdlog::info("Starting window selection (timeout: {}s)", timeout_seconds);

        // Get user to click on SAP window
        HWND selected_hwnd = select_window_by_mouse_click(timeout_seconds);

        spdlog::info("Window selected, searching for matching SAP session...");

        // Find the connection/session that matches this HWND
        SAPGuiWindow window = app_->find_window_by_hwnd(selected_hwnd);

        if (!window.is_valid()) {
            result.set_error("WINDOW_NOT_FOUND", "Selected window is not an active SAP GUI session", json::array({
                "Ensure the window you clicked is a SAP transaction window (not just SAP Logon)",
                "The window must have an active SAP session with a transaction open"
            }));
            return result;
        }

        // Use found connection and session
        auto connection = app_->get_connection(window.connection_idx);
        bind_session(connection, connection->get_session(window.session_idx));

        result.status = Result::Status::Success;
        result.data["window_title"] = window.title;
        result.data["connection_id"] = current_connection_->get_id();
        result.data["session_id"] = current_session_->get_id();

        result.duration = timer.elapsed();
        spdlog::info("Attached to SAP session via window click (duration: {}ms)", result.duration.count());

    } catch (const ComException& e) {
        result.set_error("ATTACH_FAILED", e.what());
        spdlog::error("Window selection failed: {}", e.what());
    }

    return result;
}

Result ComAutomationEngine::attach_by_session_id(const std::string& session_id) {
    Result result;
    if (!select_session(session_id)) {
        result.set_error("SESSION_NOT_FOUND", "The exact SAP GUI session ID is not accessible");
        result.error["session_id"] = session_id;
        return result;
    }

    result.status = Result::Status::Success;
    result.data["connection_id"] = current_connection_->get_id();
    result.data["session_id"] = current_session_->get_id();
    try {
        auto window = current_session_->get_active_window();
        result.data["window_title"] = window ? window->get_title() : "";
    } catch (const std::exception&) {
        result.data["window_title"] = "";
    }
    return result;
}

/// Step 1 of a launch: SAP GUI's own OpenConnection (fast, in-process, no sapshcut security prompt), bound when it
/// yields a session within two seconds.
ComAutomationEngine::NativeOpen ComAutomationEngine::open_native_connection(const std::string& connection_name, json& trace) {
    NativeOpen out;
    try {
        require_application();
        if (app_) {
            spdlog::info("Attempting native COM OpenConnection('{}')", connection_name);
            auto conn = app_->open_connection(connection_name, true, false);
            out.opened = conn != nullptr;
            if (conn) {
                try {
                    out.scripting_disabled = conn->get_bool_property(L"DisabledByServer");
                } catch (const ComException&) {
                    // Older SAP GUI versions may not expose this property.
                }
                const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
                while (!out.scripting_disabled && conn->get_session_count() == 0 &&
                       std::chrono::steady_clock::now() < deadline) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(constants::SESSION_WAIT_INTERVAL_MS));
                }
            }
            if (conn && conn->get_session_count() > 0) {
                bind_session(conn, conn->get_session(0));
                out.session_created = true;
                spdlog::info("Native COM OpenConnection established session: {}", current_session_->get_id());
                trace.push_back({
                    {"step", "native_open_connection"},
                    {"success", true},
                    {"session_id", current_session_->get_id()}
                });
            }
        }
    } catch (const SapLogonNotRunningException& e) {
        out.logon_missing = true;
        out.error = e.what();
        spdlog::warn("Launch refused: {}", out.error);
    } catch (const std::exception& e) {
        out.error = e.what();
        spdlog::debug("Native COM OpenConnection attempt failed: {}", out.error);
    }
    return out;
}

/// Every session SAP GUI has open now (a launch must yield a new one; an existing session on the same SAP Logon
/// entry is no evidence that it worked).
std::vector<ConnectionLauncher::ExistingSession> ComAutomationEngine::open_sessions_now() const {
    std::vector<ConnectionLauncher::ExistingSession> existing_sessions;
    for (int c = 0; c < app_->get_connection_count(); ++c) {
        auto existing_connection = app_->get_connection(c);
        if (!existing_connection) continue;
        for (int s = 0; s < existing_connection->get_session_count(); ++s) {
            auto existing_session = existing_connection->get_session(s);
            if (existing_session) {
                existing_sessions.push_back({existing_session->get_id(), existing_session->get_server_session_key(),
                                             existing_session});
            }
        }
    }
    return existing_sessions;
}

/// The explicit opt-in fallback when native COM did not open a connection: sapshcut, then wait for a NEW session of
/// that entry (an existing one is not evidence that this launch succeeded) and bind it. true: a session is bound.
bool ComAutomationEngine::launch_by_sapshcut(const std::string& connection_name, json& trace) {
    // A launched session must be new; an existing session on the same
    // SAP Logon entry is not evidence that this launch succeeded.
    if (!app_) throw std::runtime_error("Cannot inspect SAP sessions before launch");
    connection_launcher_ = std::make_unique<ConnectionLauncher>(app_);
    const std::vector<ConnectionLauncher::ExistingSession> existing_sessions = open_sessions_now();

    bool launch_success = ConnectionLauncher::launch_sapshcut(connection_name);
    trace.push_back({
        {"step", "launch_sapshcut"},
        {"success", launch_success}
    });

    if (!launch_success) {
        throw std::runtime_error("Failed to launch sapshcut.exe");
    }

    // Step 3: Wait for session to be created
    auto [connection, session] = connection_launcher_->wait_for_session(
        connection_name, constants::SESSION_CREATION_TIMEOUT_SEC, existing_sessions);
    const bool session_created = (connection != nullptr && session != nullptr);

    if (session_created) {
        bind_session(connection, session);
    }
    trace.push_back({
        {"step", "wait_for_session"},
        {"success", session_created},
        {"timeout_seconds", constants::SESSION_CREATION_TIMEOUT_SEC}
    });
    return session_created;
}

/// No session after the launch: SAP_GUI_SECURITY_PROMPT when sapshcut's connection waits for the SAP GUI Security
/// dialog, SESSION_TIMEOUT otherwise.
void ComAutomationEngine::no_session_error(Result& result, bool used_sapshcut) const {
    result.status = Result::Status::Error;
    if (used_sapshcut && connection_launcher_ &&
        connection_launcher_->wait_failure() == ConnectionLauncher::WaitFailure::SecurityPrompt) {
        result.error["code"] = "SAP_GUI_SECURITY_PROMPT";
        result.error["message"] = "SAP GUI Security is waiting for a decision on the shortcut connection";
        result.error["suggestions"] = json::array({
            "Review the SAP GUI Security dialog for this connection",
            "Use native SAP GUI launch when available"
        });
    } else {
        result.error["code"] = "SESSION_TIMEOUT";
        result.error["message"] = "Session was not created within timeout period";
        result.error["suggestions"] = json::array({
            "Verify the SAP Logon entry is configured and reachable",
            "Check that SAP GUI scripting is enabled",
            "Ensure SAP system is accessible and responding",
            "Try increasing timeout or manual login first"
        });
    }
}

Result ComAutomationEngine::start_sap_logon(bool allow_process_start, const std::function<bool()>& cancelled) {
    const auto cancelled_result = [] {
        return Result::fail("CANCELLED", "SAP startup was cancelled; inspect SAP Logon before retrying.");
    };
    if (cancelled && cancelled()) return cancelled_result();
    // Serialize startup across CLI, tray and MCP processes in this Windows session.
    HANDLE mutex = CreateMutexW(nullptr, FALSE, L"Local\\fairyfly.sap-logon-startup");
    if (!mutex) return Result::fail("SAP_STARTUP_LOCK_FAILED", "Cannot coordinate SAP Logon startup; retry the task.");
    struct Lock {
        HANDLE handle;
        bool acquired = false;
        ~Lock() { if (acquired) ReleaseMutex(handle); CloseHandle(handle); }
    } lock{mutex};
    const auto lock_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
    do {
        if (cancelled && cancelled()) return cancelled_result();
        const DWORD wait = WaitForSingleObject(mutex, 50);
        lock.acquired = wait == WAIT_OBJECT_0 || wait == WAIT_ABANDONED;
        if (lock.acquired || wait == WAIT_FAILED) break;
    } while (std::chrono::steady_clock::now() < lock_deadline);
    if (!lock.acquired)
        return Result::fail("SAP_STARTUP_BUSY", "Another Fairyfly process is starting SAP Logon; retry shortly.");
    refresh_application();
    if (cancelled && cancelled()) return cancelled_result();
    if (engine_status().available) return Result::ok();
    if (!engine_status().sap_logon_running) {
        if (!allow_process_start)
            return Result::fail("SAP_LOGON_NOT_RUNNING", "SAP Logon closed while waiting. Start it manually or enable automatic SAP startup.");
        auto started = sap::ConnectionLauncher::launch_sap_logon();
        if (started.status != Result::Status::Success) return started;
    }
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
    do {
        if (cancelled && cancelled()) return cancelled_result();
        refresh_application();
        if (engine_status().available) return Result::ok();
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    } while (std::chrono::steady_clock::now() < deadline);
    return Result::fail("SAP_STARTUP_NOT_READY", "SAP Logon did not expose its scripting interface within 20 seconds.",
        json::array({"Check SAP Logon and any SAP GUI Security prompt on this desktop, then retry."}));
}

Result ComAutomationEngine::launch_connection(const std::string& connection_name, bool allow_sapshcut) {
    const Stopwatch timer;
    Result result;
    json trace = json::array();  // Diagnostic trace

    try {
        trace.push_back({{"step", "initialize"}, {"message", "Starting native SAP connection"}});

        spdlog::info("Launching SAP connection using native COM: {}", connection_name);
        trace.push_back({{"step", "launch_start"}, {"connection_name", connection_name}});

        // Step 1: Try native COM OpenConnection first (fast, in-process, avoids sapshcut security prompt)
        const NativeOpen native = open_native_connection(connection_name, trace);
        bool session_created = native.session_created;
        const bool native_connection_opened = native.opened;
        const bool backend_scripting_disabled = native.scripting_disabled;
        const bool sap_logon_missing = native.logon_missing;
        const std::string& native_error = native.error;
        bool used_sapshcut = false;

        if (!session_created && (native_connection_opened || !allow_sapshcut || sap_logon_missing)) {
            const char* code = native_connection_opened ? "SESSION_NOT_READY"
                               : sap_logon_missing      ? "SAP_LOGON_NOT_RUNNING"
                                                        : "CONNECTION_OPEN_FAILED";
            const char* message = native_connection_opened ? "SAP connection opened but no session is available"
                                  : sap_logon_missing ? "SAP Logon (saplogon.exe) is not running on this desktop; start it, then retry"
                                                      : "Native SAP connection did not open";
            result.set_error(code, message);
            result.error["connection_name"] = connection_name;
            if (backend_scripting_disabled) {
                result.error["detail"] = "SAP reports that backend GUI scripting is disabled for this connection";
            }
            if (sap_logon_missing) {
                result.error["hint"] = "Start SAP Logon in the interactive Windows session that runs this server "
                                       "(it can stay minimized), then call the launch again.";
            }
            if (!native_error.empty()) result.error["native_error"] = native_error;
            result.duration = timer.elapsed();
            result.diagnostics["trace"] = trace;
            return result;
        }

        if (!session_created) {
            // Step 2: Explicit opt-in fallback when native COM did not open a connection.
            used_sapshcut = true;
            session_created = launch_by_sapshcut(connection_name, trace);
        }

        if (!session_created) {
            no_session_error(result, used_sapshcut);
            result.duration = timer.elapsed();
            result.diagnostics["trace"] = trace;
            return result;
        }

        // Step 4: Session found! Capture details
        // COM IDs already use the same zero-based indices as the application collection.
        std::string conn_id = current_connection_ ? current_connection_->get_id() : "";
        std::string sess_id = current_session_ ? current_session_->get_id() : "";

        trace.push_back({
            {"step", "session_attached"},
            {"connection_id", conn_id},
            {"session_id", sess_id},
            {"status", "success"}
        });

        result.status = Result::Status::Success;
        result.data["connection_name"] = connection_name;
        result.data["connection_id"] = conn_id;
        result.data["session_id"] = sess_id;
        result.data["message"] = fmt::format("Launched SAP connection '{}' using {}", connection_name,
                                               used_sapshcut ? "sapshcut" : "native COM");

        result.duration = timer.elapsed();
        result.diagnostics["trace"] = trace;
        result.diagnostics["timing_ms"] = result.duration.count();

        trace.push_back({
            {"step", "complete"},
            {"duration_ms", result.duration.count()}
        });

        spdlog::info("Successfully launched SAP connection '{}' (duration: {}ms)", connection_name, result.duration.count());

    } catch (const std::exception& e) {

        trace.push_back({
            {"step", "exception"},
            {"type", "std::exception"},
            {"message", e.what()}
        });

        result.set_error("LAUNCH_FAILED", e.what(), json::array({
            "Verify the SAP Logon entry is configured and reachable",
            "Verify sapshcut.exe is installed (part of SAP GUI)",
            "Check SAP GUI scripting is enabled (Options → Accessibility & Scripting)",
            fmt::format("Verify connection '{}' is configured in SAP Logon", connection_name)
        }));
        result.duration = timer.elapsed();
        result.diagnostics["trace"] = trace;
        result.diagnostics["timing_ms"] = result.duration.count();

        spdlog::error("Launch connection failed: {}", e.what());
    }

    return result;
}

Result ComAutomationEngine::disconnect() {
    const Stopwatch timer;
    Result result;

    try {
        screenshot_handler_.reset();
        screen_reader_.reset();
        current_session_ = nullptr;
        current_connection_ = nullptr;
        // Note: app_ is kept alive for potential reconnection

        result.status = Result::Status::Success;
        result.data["message"] = "Disconnected from SAP";

        result.duration = timer.elapsed();
        spdlog::info("Disconnected from SAP");

    } catch (const std::exception& e) {
        result.set_error("EXCEPTION", e.what());
    }

    return result;
}

bool session_present_checked(const ComGuiApplicationPtr& app,
                             const std::string& session_id,
                             const std::string& server_key) {
    if (!app) throw ComException("SAP GUI application is unavailable");
    const auto separator = session_id.find("/ses[");
    if (separator == std::string::npos)
        throw ComException("Selected SAP GUI session ID is invalid");
    const std::string connection_id = session_id.substr(0, separator);

    auto connections = app->get_dispatch_property(L"Connections");
    if (!connections) connections = app->get_dispatch_property(L"Children");
    if (!connections) throw ComException("SAP GUI connections could not be enumerated");
    const int connection_count = get_collection_count_checked(connections);
    SapGuiCollection<ComGuiConnection> connection_items(connections);
    for (int index = 0; index < connection_count; ++index) {
        auto connection = connection_items.item(index);
        if (!connection) throw ComException("A SAP GUI connection could not be inspected");
        const std::string live_connection_id = connection->get_id();
        if (live_connection_id.empty()) throw ComException("A SAP GUI connection ID is unavailable");
        if (live_connection_id != connection_id) continue;
        if (connection->get_bool_property(L"DisabledByServer"))
            throw ComException("SAP GUI scripting is disabled for the selected connection");

        auto sessions = connection->get_dispatch_property(L"Children");
        if (!sessions) sessions = connection->get_dispatch_property(L"Sessions");
        if (!sessions) throw ComException("SAP GUI sessions could not be enumerated");
        const int session_count = get_collection_count_checked(sessions);
        SapGuiCollection<ComGuiSession> session_items(sessions);
        for (int child = 0; child < session_count; ++child) {
            auto session = session_items.item(child);
            if (!session) throw ComException("A SAP GUI session could not be inspected");
            const std::string live_session_id = session->get_id();
            if (live_session_id.empty()) throw ComException("A SAP GUI session ID is unavailable");
            if (live_session_id != session_id) continue;
            if (server_key.empty()) return true;
            const std::string live_key = session->get_server_session_key();
            if (live_key.empty()) throw ComException("SAP GUI server session key is unavailable");
            return live_key == server_key;
        }
        return false;
    }
    return false;
}

Result ComAutomationEngine::close_current_session() {
    Result result;
    try {
        auto session = ensure_session();
        auto connection = ensure_connection();
        const std::string session_id = session->get_id();
        const std::string server_key = session->get_server_session_key();
        connection->invoke_method_with_string(L"CloseSession", session_id);

        bool uncertain = false;
        std::string observation_error;
        for (int attempt = 0; attempt < 20; ++attempt) {
            try {
                if (!session_present_checked(app_, session_id, server_key)) {
                    disconnect();
                    result.status = Result::Status::Success;
                    result.data["session_id"] = session_id;
                    return result;
                }
            } catch (const std::exception& e) {
                uncertain = true;
                observation_error = e.what();
            }
            if (attempt < 19) std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }

        result.status = Result::Status::Error;
        result.error = uncertain
            ? json{{"code", "SESSION_CLOSE_UNVERIFIED"},
                   {"message", "Could not verify that SAP GUI closed the selected session: " + observation_error}}
            : json{{"code", "SESSION_STILL_OPEN"},
                   {"message", "SAP GUI did not close the selected session"}};
        return result;
    } catch (const std::exception& e) {
        result.set_error("SESSION_CLOSE_FAILED", e.what());
        return result;
    }
}

bool ComAutomationEngine::is_connected() const {
    return current_session_ != nullptr && current_session_->is_alive();
}

std::pair<ComGuiConnectionPtr, ComGuiSessionPtr> ComAutomationEngine::find_session_by_id(
    const std::string& session_id) const {
    if (!app_) return {};
    static const std::regex pattern(R"(^/app/con\[(\d+)\]/ses\[(\d+)\]$)");
    std::smatch match;
    if (!std::regex_match(session_id, match, pattern)) return {};
    const std::string connection_id = "/app/con[" + match[1].str() + "]";
    const auto connection_index = find_collection_index_by_id(
        app_->get_connection_count(), connection_id, [this](int index) {
            auto connection = app_->get_connection(index);
            return connection ? connection->get_id() : std::string{};
        });
    if (!connection_index) return {};
    auto conn = app_->get_connection(*connection_index);
    const auto session_index = find_collection_index_by_id(
        conn->get_session_count(), session_id, [&conn](int index) {
            auto session = conn->get_session(index);
            return session ? session->get_id() : std::string{};
        });
    if (!session_index) return {};
    auto sess = conn->get_session(*session_index);
    if (!sess || sess->get_id() != session_id || !sess->is_alive()) return {};
    return {conn, sess};
}

audit::SapFacts ComAutomationEngine::peek_session_facts(const std::string& session_id,
                                                        const std::string& server_session_key) const noexcept {
    audit::SapFacts facts;
    try {
        auto sess = find_session_by_id(session_id).second;
        if (!sess) return facts;
        if (!owner_window_allowed(sess)) return facts;
        if (!server_session_key.empty() && sess->get_server_session_key() != server_session_key) return facts;
        bool timed_out = false;
        facts = read_facts_bounded(
            [&] { return sess->is_busy(); },
            [&] {
                audit::SapFacts read;
                read.system = sess->get_system_name();
                read.client = sess->get_client();
                read.user = sess->get_user();
                read.transaction = sess->get_transaction_code();
                read.program = sess->get_program();
                read.screen_number = sess->get_screen_number();
                try {
                    if (const auto window = sess->get_active_window()) read.window_title = window->get_title();
                } catch (...) {}
                return read;
            },
            FactsBudget{}, FactsClock{}, &timed_out);
        if (timed_out)
            spdlog::warn("peek_session_facts: session {} stayed busy for 5 s, facts unknown", session_id);
        if (!owner_window_allowed(sess)) return audit::SapFacts{};
    } catch (...) {
        return audit::SapFacts{};
    }
    return facts;
}

std::string ComAutomationEngine::peek_session_connection_description(const std::string& session_id) const noexcept {
    try {
        auto found = find_session_by_id(session_id);
        if (!found.first || !found.second) return {};
        if (!owner_window_allowed(found.second)) return {};
        return found.first->get_description();
    } catch (...) {
        return {};
    }
}

std::uintptr_t ComAutomationEngine::peek_session_window_handle(const std::string& session_id) const noexcept {
    try {
        auto sess = find_session_by_id(session_id).second;
        if (!sess || !owner_window_allowed(sess)) return 0;
        auto window = sess->get_active_window();
        if (!window) return 0;
        const auto handle = system::sap_com_long_to_window_handle(window->get_int_property(L"Handle"));
        return system::window_owned_by_current_logon(handle) ? handle : 0;
    } catch (...) { return 0; }
}

bool ComAutomationEngine::validate_session(const std::string& session_id,
                                           const std::string& server_session_key) const {
    try {
        auto session = find_session_by_id(session_id).second;
        return session && owner_window_allowed(session) && (server_session_key.empty() ||
                           session->get_server_session_key() == server_session_key);
    } catch (const std::exception& e) {
        spdlog::debug("Cannot validate session {}: {}", session_id, e.what());
        return false;
    }
}

std::optional<std::string> ComAutomationEngine::live_session_key(const std::string& session_id) const {
    // COM errors propagate: the caller cannot tell then (inconclusive), unlike validate_session's false
    auto session = find_session_by_id(session_id).second;
    if (!session || !owner_window_allowed(session)) return std::nullopt;
    return session->get_server_session_key();
}

bool ComAutomationEngine::validate_session_for_cleanup(
    const std::string& session_id, const std::string& server_session_key) const {
    return session_present_checked(app_, session_id, server_session_key);
}

bool ComAutomationEngine::select_session(const std::string& session_id,
                                         const std::string& server_session_key) {
    try {
        auto [conn, sess] = find_session_by_id(session_id);
        if (!sess) return false;
        if (!owner_window_allowed(sess)) return false;
        if (!server_session_key.empty() &&
            sess->get_server_session_key() != server_session_key) return false;
        bind_session(std::move(conn), std::move(sess));
        return true;
    } catch (const std::exception& e) {
        spdlog::debug("Cannot select session {}: {}", session_id, e.what());
        return false;
    }
}

std::string ComAutomationEngine::current_server_session_key() const {
    return current_session_ ? current_session_->get_server_session_key() : "";
}

Result ComAutomationEngine::execute_transaction(const std::string& tcode) {
    const Stopwatch timer;
    Result result;

    try {
        auto session = ensure_session();
        const auto request = normalize_transaction_request(tcode);
        if (!request.valid) {
            result.set_error(request.error_code, request.error_message);
            result.error["tcode"] = tcode;
            result.duration = timer.elapsed();
            return result;
        }
        const std::string& expected_tcode = request.expected_tcode;

        // 1. Snapshot previous statusbar state to guard against stale messages
        const ActionStatus prev_status = read_action_status(session);
        // Issue #155: an idle session whose screen stays the same after the command is the mark of a hung GUI.
        const ScreenSnapshot screen_before = snapshot_of(session);
        bool busy_before = false;
        try { busy_before = session->is_busy(); } catch (const std::exception&) {}
        const std::string prev_sbar_text = prev_status.text;
        const std::string prev_sbar_type = prev_status.type;

        if (request.use_send_command) {
            // StartTransaction prepends "/n" itself, so "/nXYZ" must go via SendCommand.
            session->invoke_method_with_string(L"SendCommand", request.command);
        } else {
            session->start_transaction(request.command);
        }

        // Wait briefly for transaction to start
        session->wait_for_completion(500);

        // SAP can set Transaction to the requested code while reporting that
        // startup failed in an information dialog instead of the status bar.
        // The active window is fetched once here and reused for the post-action status read.
        std::string active_window_id;
        bool window_known = false;
        try {
            auto window = session->get_active_window();
            if (window) {
                active_window_id = window->get_id();
                window_known = true;
            }
            if (window && active_window_id.find("wnd[1]") != std::string::npos) {
                auto message = session->find_element_by_id("wnd[1]/usr/txtMESSTXT1");
                if (message) {
                    if (auto rejection = classify_transaction_modal(active_window_id,
                                                                     message->get_text(), expected_tcode)) {
                        rejection->duration = timer.elapsed();
                        return *rejection;
                    }
                }
            }
        } catch (const ComException&) {
            // Other transaction dialogs do not necessarily have a message field.
        }

        // 2. Check for error or abort messages on statusbar
        const ActionStatus post_status = window_known ? read_action_status(session, active_window_id)
                                                      : read_action_status(session);
        const std::string post_sbar_type = post_status.type;
        const std::string post_sbar_text = post_status.text;
        if (!post_sbar_text.empty()) {
            const bool is_new_message = (post_sbar_text != prev_sbar_text || post_sbar_type != prev_sbar_type);
            if (post_sbar_type == "E" || post_sbar_type == "A") {
                if (is_new_message) {
                    result.set_error((post_sbar_type == "A") ? "TRANSACTION_ABORTED" : "TRANSACTION_FAILED", post_sbar_text);
                    result.error["tcode"] = tcode;
                    result.error["message_type"] = post_sbar_type;
                    attach_status_bar(result, prev_status, post_status);

                    result.duration = timer.elapsed();
                    spdlog::warn("Transaction {} failed with statusbar error [{}]: {}", tcode, post_sbar_type, post_sbar_text);
                    return result;
                }
            } else if (is_new_message && post_sbar_type == "W") {
                attach_status_message(result.data, prev_status, post_status);
            } else if (is_new_message) {
                result.data["statusbar"] = post_sbar_text;
            }
        }

        // 3. Record actual active transaction code
        std::string actual_tcode = session->get_transaction_code();
        auto same_tcode = [](std::string left, std::string right) {
            std::transform(left.begin(), left.end(), left.begin(),
                           [](unsigned char ch) { return static_cast<char>(std::toupper(ch)); });
            std::transform(right.begin(), right.end(), right.begin(),
                           [](unsigned char ch) { return static_cast<char>(std::toupper(ch)); });
            return left == right;
        };
        // Bare "/n" returns to the Easy Access menu; the reported code varies.
        const bool bare_n = request.use_send_command && request.command == "/n";
        if (!bare_n && !same_tcode(actual_tcode, expected_tcode)) {
            // A slow screen can briefly report the old or an empty transaction
            // after COM returns. Wait for the requested transaction itself.
            for (int attempt = 0; attempt < 10; ++attempt) {
                std::this_thread::sleep_for(std::chrono::milliseconds(100));
                actual_tcode = session->get_transaction_code();
                if (same_tcode(actual_tcode, expected_tcode)) break;
            }
            if (!same_tcode(actual_tcode, expected_tcode)) {
                result.set_error("TRANSACTION_NOT_STARTED", "Requested transaction did not become active");
                attach_status_bar(result, prev_status, post_status);
                if (!post_sbar_text.empty() && (post_sbar_type == "E" || post_sbar_type == "A")) {
                    // The same message may be a repeated rejection or a stale
                    // rejection from an earlier command. Preserve it without
                    // claiming that this attempt produced a new SAP error.
                    result.error["statusbar_message"] = post_sbar_text;
                    result.error["message_type"] = post_sbar_type;
                    result.error["statusbar_unchanged"] =
                        post_sbar_text == prev_sbar_text && post_sbar_type == prev_sbar_type;
                }
                result.error["tcode"] = tcode;
                result.error["actual_tcode"] = actual_tcode;
                bool busy_now = false;
                try { busy_now = session->is_busy(); } catch (const std::exception&) {}
                result.error["session_busy"] = busy_before || busy_now;
                result.error["screen_changed"] = screen_snapshot_changed(screen_before, snapshot_of(session));
                result.duration = timer.elapsed();
                return result;
            }
        }
        result.data["actual_tcode"] = actual_tcode;
        result.data["screen_changed"] = screen_snapshot_changed(screen_before, snapshot_of(session));

        result.status = Result::Status::Success;
        result.data["tcode"] = tcode;
        result.data["message"] = "Transaction started";
        attach_status_bar(result, prev_status, post_status);

        result.duration = timer.elapsed();
        spdlog::info("Executed transaction {} (duration: {}ms)", tcode, result.duration.count());

    } catch (const ComException& e) {
        result.set_error("TRANSACTION_FAILED", e.what());
        result.error["tcode"] = tcode;
        result.duration = timer.elapsed();
        spdlog::error("Transaction {} failed: {}", tcode, e.what());
    } catch (const std::exception& e) {
        result.set_error("EXCEPTION", e.what());
        result.duration = timer.elapsed();
    }

    return result;
}

ScreenSnapshot ComAutomationEngine::capture_screen_snapshot() const { return snapshot_of(current_session_); }

ScreenSnapshot ComAutomationEngine::snapshot_of(const ComGuiSessionPtr& session) {
    ScreenSnapshot snapshot;
    try {
        if (!session) return snapshot;
        bool window_known = false;
        if (auto window = session->get_active_window()) {
            snapshot.window_id = window->get_id();
            window_known = true;
            try { snapshot.title = window->get_title(); } catch (const std::exception&) {}
        }
        try { snapshot.transaction = session->get_transaction_code(); } catch (const std::exception&) {}
        snapshot.program = session->get_program();
        snapshot.screen_number = session->get_screen_number();
        snapshot.statusbar_text = (window_known ? read_action_status(session, snapshot.window_id)
                                                : read_action_status(session)).text;
    } catch (const std::exception&) {
        // A partially readable snapshot is still useful for change detection.
    }
    return snapshot;
}

Result ComAutomationEngine::click_element(const ElementId& element) {
    const Stopwatch timer;
    Result result;

    try {
        if (!element.is_valid()) {
            result.set_error("INVALID_ELEMENT", "Invalid element ID format");
            result.error["element"] = element.path;
            return result;
        }

        // Resolve @active to actual window ID
        ElementId resolved_element = resolve_element_path(element);
        auto session = ensure_session();
        auto elem = find_element_if_present(session, resolved_element.path);

        if (!elem) {
            if (auto inactive = inactive_tab_error(session, resolved_element.path, false)) return *inactive;
            const std::string active_window = get_active_window_id().id;
            set_element_not_found(result, resolved_element, active_window, "element click");
            spdlog::warn("Element not found: {}|window_mismatch={}", resolved_element.path,
                         result.error.contains("window_mismatch"));
            return result;
        }

        if (!elem->is_enabled()) {
            result.set_error("ELEMENT_DISABLED", "Element is disabled and cannot be clicked");
            result.error["element"] = resolved_element.path;
            return result;
        }

        const auto before_status = read_action_status(session);

        // ABAP list hotspots and modal list-picker rows expose only SetFocus,
        // not Press. Focusing the label and sending F2 activates the row.
        const int target_window_index = WindowId(resolved_element.path).get_index();
        const std::string elem_type = elem->get_type();
        const bool is_hotspot = elem_type == "GuiLabel" &&
            elem->get_property_bool(L"IsHotspot");
        const bool is_list_element = elem_type == "GuiLabel" &&
            elem->get_property_bool(L"IsListElement");
        const bool activate_list_label = should_activate_positioned_label(
            elem_type, resolved_element.path, target_window_index, is_hotspot, is_list_element);
        std::string list_label_text_before;
        std::string list_window_before;
        std::string list_title_before;
        if (activate_list_label) {
            auto window = session->get_active_window();
            if (!window) throw ComException("No active window for list selection");
            if (WindowId(window->get_id()).get_index() != target_window_index) {
                result.set_error("WINDOW_MISMATCH", "List row is not in the active popup");
                result.error["element"] = resolved_element.path;
                return result;
            }
            list_label_text_before = elem->get_text();
            list_window_before = window->get_id();
            list_title_before = window->get_title();
            elem->set_focus();
            window->send_vkey(2);
        } else if (elem_type == "GuiLabel") {
            result.set_error("ELEMENT_NOT_CLICKABLE", "Label is not an interactive hotspot");
            result.error["element"] = resolved_element.path;
            return result;
        } else {
            elem->press();
        }
        session->wait_for_completion(500);

        const auto after_status = read_action_status(session);
        if (auto rejection = classify_action_status(before_status, after_status, resolved_element.path,
                elem_type == "GuiButton" || activate_list_label)) {
            attach_status_bar(*rejection, before_status, after_status);
            rejection->duration = timer.elapsed();
            return *rejection;
        }
        if (activate_list_label) {
            bool same_label = true;
            bool same_window = true;
            bool same_title = true;
            try {
                auto refreshed = session->find_element_by_id(resolved_element.path);
                same_label = refreshed && refreshed->get_text() == list_label_text_before;
            } catch (const std::exception&) {
                // If the screen cannot be checked, do not claim a verified action.
            }
            try {
                auto current_window = session->get_active_window();
                same_window = current_window && current_window->get_id() == list_window_before;
                same_title = current_window && current_window->get_title() == list_title_before;
            } catch (const std::exception&) {
                // Treat an unreadable post-action window as unverified.
            }
            if (auto unchanged = classify_list_label_outcome(
                    same_label, same_window, same_title, before_status, after_status,
                    resolved_element.path)) {
                attach_status_bar(*unchanged, before_status, after_status);
                unchanged->duration = timer.elapsed();
                return *unchanged;
            }
        }
        result.status = Result::Status::Success;
        result.data["element"] = resolved_element.path;
        if (element.path != resolved_element.path) {
            result.data["element_requested"] = element.path;  // Show original @active path
        }
        result.data["action"] = "click";
        result.data["element_type"] = elem->get_type();
        if (elem_type == "GuiCheckBox" || elem_type == "GuiRadioButton") {
            if (const auto selected = elem->get_selected()) result.data["selected"] = *selected;
        }
        result.data["window"] = resolved_element.get_window().id;
        attach_status_bar(result, before_status, after_status);

        result.duration = timer.elapsed();
        spdlog::info("Clicked element {} (duration: {}ms)", resolved_element.path, result.duration.count());

    } catch (const ComException& e) {
        result.set_error("COM_ERROR", e.what());
        result.error["element"] = element.path;
        spdlog::error("Click failed for {}: {}", element.path, e.what());
    } catch (const std::exception& e) {
        result.set_error("EXCEPTION", e.what());
    }

    return result;
}

Result ComAutomationEngine::press_f4(const ElementId& element) {
    const Stopwatch timer;
    Result result;

    try {
        if (!element.is_valid()) {
            result.set_error("INVALID_ELEMENT", "Invalid element ID format");
            result.error["element"] = element.path;
            return result;
        }

        // Resolve @active to actual window ID
        ElementId resolved_element = resolve_element_path(element);
        auto session = ensure_session();
        auto elem = find_element_if_present(session, resolved_element.path);

        if (!elem) {
            set_element_not_found(result, resolved_element, "", "");  // F4: no window analysis
            spdlog::warn("Element not found: {}", resolved_element.path);
            return result;
        }

        // Check if element type supports F4 (GuiCTextField)
        std::string elem_type = elem->get_type();
        if (elem_type != "GuiCTextField") {
            result.set_error("F4_NOT_SUPPORTED", "Element does not support F4 search help");
            result.error["element"] = resolved_element.path;
            result.error["element_type"] = elem_type;
            result.error["suggestions"] = json::array({
                "F4 search help is only available for GuiCTextField elements",
                "This element is of type " + elem_type,
                "Run 'screen read' to find fields with F4 help (marked with (F4 Search))"
            });
            spdlog::warn("F4 not supported for element type: {}", elem_type);
            return result;
        }

        if (!elem->is_enabled()) {
            result.set_error("ELEMENT_DISABLED", "Element is disabled and F4 cannot be pressed");
            result.error["element"] = resolved_element.path;
            return result;
        }

        auto window = session->get_active_window();
        if (!window) {
            result.set_error("NO_ACTIVE_WINDOW", "Could not get active window for sending F4");
            return result;
        }
        if (auto mismatch = classify_f4_target_window(window->get_id(), resolved_element.path)) {
            return *mismatch;
        }
        const int active_window_index = WindowId(window->get_id()).get_index();

        // Step 1: Set focus on the element
        elem->press_f4();  // Now sets focus instead of calling PressF4

        // Step 2: Get the active window and send F4 virtual key (VKey 4)
        window->send_vkey(4);  // F4 = VKey 4

        // Step 3: Wait for a new modal after the active window, not an existing modal.
        auto f4_dialog = session->wait_for_element(f4_dialog_path(active_window_index), 2000);

        if (!f4_dialog) {
            auto outcome = classify_f4_outcome(false, read_action_status(session), resolved_element.path);
            result = *outcome;
            result.duration = timer.elapsed();
            spdlog::warn("F4 dialog did not open for {}: {}", resolved_element.path,
                         result.error.value("message", ""));
            return result;
        }

        result.status = Result::Status::Success;
        result.data["element"] = resolved_element.path;
        if (element.path != resolved_element.path) {
            result.data["element_requested"] = element.path;  // Show original @active path
        }
        result.data["action"] = "press_f4";
        result.data["element_type"] = elem_type;
        result.data["window"] = resolved_element.get_window().id;
        result.data["f4_dialog_opened"] = (f4_dialog != nullptr);

        result.duration = timer.elapsed();
        spdlog::info("Pressed F4 for element {} (duration: {}ms)", resolved_element.path, result.duration.count());

    } catch (const ComException& e) {
        result.set_error("COM_ERROR", e.what());
        result.error["element"] = element.path;
        spdlog::error("Press F4 failed for {}: {}", element.path, e.what());
    } catch (const std::exception& e) {
        result.set_error("EXCEPTION", e.what());
    }

    return result;
}

Result ComAutomationEngine::press_toolbar_button(const ElementId& toolbar_element, const std::string& button_id) {
    const Stopwatch timer;
    Result result;

    try {
        if (!toolbar_element.is_valid()) {
            result.set_error("INVALID_ELEMENT", "Invalid toolbar element ID format");
            result.error["element"] = toolbar_element.path;
            return result;
        }

        // Resolve @active to actual window ID
        ElementId resolved_element = resolve_element_path(toolbar_element);
        auto session = ensure_session();
        auto elem = session->find_element_by_id(resolved_element.path);

        if (!elem) {
            result.set_error("ELEMENT_NOT_FOUND", "Toolbar element not found at path: " + resolved_element.path);
            result.error["element"] = resolved_element.path;
            result.error["suggestions"] = json::array({
                "Verify toolbar path is correct",
                "Run 'screen read' to see available elements",
                "Toolbar must be a GuiShell element with SubType='Toolbar'"
            });
            spdlog::warn("Toolbar element not found: {}", resolved_element.path);
            return result;
        }

        // Verify element is a GuiShell toolbar
        std::string elem_type = elem->get_type();
        if (elem_type != "GuiShell") {
            result.set_error("WRONG_ELEMENT_TYPE", "Element is not a GuiShell toolbar (type: " + elem_type + ")");
            result.error["element"] = resolved_element.path;
            result.error["element_type"] = elem_type;
            return result;
        }

        const auto before_status = read_action_status(session);

        // Press the toolbar button
        as_toolbar(*elem).press_button(button_id);
        session->wait_for_completion(500);
        const auto after_status = read_action_status(session);
        if (auto rejection = classify_action_status(before_status, after_status,
                                             resolved_element.path + "/btn_" + button_id, true)) {
            attach_status_bar(*rejection, before_status, after_status);
            rejection->duration = timer.elapsed();
            return *rejection;
        }

        result.status = Result::Status::Success;
        result.data["toolbar"] = resolved_element.path;
        result.data["button_id"] = button_id;
        result.data["action"] = "press_button";
        if (toolbar_element.path != resolved_element.path) {
            result.data["toolbar_requested"] = toolbar_element.path;  // Show original @active path
        }
        attach_status_bar(result, before_status, after_status);

        result.duration = timer.elapsed();
        spdlog::info("Pressed toolbar button {} on {} (duration: {}ms)",
                    button_id, resolved_element.path, result.duration.count());

    } catch (const ComException& e) {
        result.set_error("COM_ERROR", e.what());
        result.error["toolbar"] = toolbar_element.path;
        result.error["button_id"] = button_id;
        spdlog::error("Press toolbar button failed for {} / {}: {}", toolbar_element.path, button_id, e.what());
    } catch (const std::exception& e) {
        result.set_error("EXCEPTION", e.what());
    }

    return result;
}

namespace {

std::vector<std::string> source_lines(const std::string& text) {
    std::vector<std::string> lines;
    std::string line;
    for (size_t i = 0; i < text.size(); ++i) {
        if (text[i] == '\r' || text[i] == '\n') {
            if (text[i] == '\r' && i + 1 < text.size() && text[i + 1] == '\n') ++i;
            lines.push_back(line);
            line.clear();
        } else {
            line += text[i];
        }
    }
    lines.push_back(line);
    for (auto& l : lines) {
        while (!l.empty() && (l.back() == ' ' || l.back() == '\t')) l.pop_back();   // the editor keeps no trailing blanks
    }
    while (lines.size() > 1 && lines.back().empty()) lines.pop_back();   // a final line end adds no line
    return lines;
}

/// Does the ABAP editor show `written`? Line ends, a final line end and trailing blanks do not count. A read cut
/// short by its size cap must match line by line as far as it goes and have the written number of lines.
bool source_matches(const AbapEditorContent& shown, const std::string& written) {
    auto expected = source_lines(written);
    auto read = source_lines(shown.text);
    if (!shown.truncated) return read == expected;
    if (read.size() > expected.size() || !std::equal(read.begin(), read.end(), expected.begin())) return false;
    return shown.total_lines >= static_cast<int>(expected.size()) && shown.total_lines <= static_cast<int>(expected.size()) + 1;
}

/// The first `max` lines of a read-back source, and whether more followed.
std::pair<std::string, bool> first_source_lines(const std::string& text, int max) {
    size_t at = 0;
    for (int line = 0; line < max; ++line) {
        at = text.find('\n', at);
        if (at == std::string::npos) return {text, false};
        ++at;
    }
    return {text.substr(0, at ? at - 1 : 0), true};
}

}  // namespace

Result ComAutomationEngine::fill_field(const ElementId& element, const std::string& value) {
    const Stopwatch timer;
    Result result;

    try {
        if (!element.is_valid()) {
            result.set_error("INVALID_ELEMENT", "Invalid element ID format");
            return result;
        }

        // Resolve @active to actual window ID
        ElementId resolved_element = resolve_element_path(element);
        auto session = ensure_session();
        auto elem = find_element_if_present(session, resolved_element.path);

        if (!elem) {
            if (auto inactive = inactive_tab_error(session, resolved_element.path, false)) return *inactive;
            const std::string active_window = get_active_window_id().id;
            set_element_not_found(result, resolved_element, active_window, "element fill", " \"<value>\"");
            spdlog::warn("Element not found: {}|window_mismatch={}", resolved_element.path,
                         result.error.contains("window_mismatch"));
            return result;
        }

        if (!elem->is_enabled()) {
            result.set_error("ELEMENT_DISABLED", "Element is disabled");
            result.error["element"] = resolved_element.path;
            return result;
        }

        // Selection-input mode: validate the LIVE control and the live screen right before the write (the dispatcher's
        // decision used the element id and the screen read before the call). Nothing is read from the field first.
        if (selection_input_policy_.active) {
            sap::SelectionInputProbe live;
            live.id = resolved_element.path;
            // Strict reads: a failed read of Type/Id/Name/Changeable/label/tooltip refuses (it must not look like an empty value).
            const ControlPropertyReader reader = [&](const std::string& property) -> PropertyRead {
                const auto dot = property.find('.');
                const std::wstring first = std::wstring(property.begin(), property.begin() + (dot == std::string::npos ? property.size() : dot));
                if (dot != std::string::npos) {
                    const std::wstring second(property.begin() + dot + 1, property.end());
                    return elem->read_object_text_strict(first.c_str(), second.c_str());
                }
                if (property == "Changeable") return elem->read_bool_property_strict(first.c_str());
                return elem->read_string_property_strict(first.c_str());
            };
            if (auto refusal = collect_selection_probe(reader, live)) {
                result.set_error(refusal->code, refusal->message);
                result.error["element"] = resolved_element.path;
                return result;
            }
            const auto screen = read_facts_bounded(
                [&] { return session->is_busy(); },
                [&] {
                    audit::SapFacts read;
                    read.program = session->get_program();
                    read.screen_number = session->get_screen_number();
                    return read;
                },
                FactsBudget{std::chrono::milliseconds(2000), std::chrono::milliseconds(100)});
            live.program = screen.program;
            live.screen_number = screen.screen_number;
            if (auto refusal = evaluate_selection_input(live, selection_input_policy_)) {
                result.set_error(refusal->code, refusal->message);
                result.error["element"] = resolved_element.path;
                return result;
            }
        }

        // Probe the field first: the credential decision needs type, id and label before any text is read.
        FieldProbe probe;
        probe.type = elem->get_type();
        probe.id = resolved_element.path;
        try { probe.name = elem->get_name(); } catch (const std::exception&) {}
        try { probe.label = elem->get_label(); } catch (const std::exception&) {}
        const bool credential_field =
            !sensitive_input_field_reason(probe.type, probe.id, probe.label).empty();
        // The ABAP editor: its Text property is the control's class name, not the source (read with GetLineText).
        const bool abap_editor = probe.type == "GuiShell" && elem->get_subtype() == "AbapEditor";
        if (abap_editor) {
            // In display mode the control still says Changeable and takes text, which SAP discards later: the window's
            // Save function (disabled in display mode) tells whether the source can be changed.
            // Unknown counts as display mode: text written there looks applied and is lost later.
            const std::string save_id = resolved_element.get_window().id + "/tbar[0]/btn[11]";
            PropertyRead changeable;
            try {
                if (auto save = find_element_if_present(session, save_id)) changeable = save->read_bool_property_strict(L"Changeable");
            } catch (const std::exception&) {}
            if (changeable.status != PropertyStatus::Ok || changeable.value != "true") {
                const bool known = changeable.status == PropertyStatus::Ok;
                result.set_error("ELEMENT_READ_ONLY",
                                 known ? "The ABAP editor is in display mode (Save is not available): the source cannot be changed"
                                       : "The ABAP editor's mode cannot be told (no Save function in this window): the source is not written");
                result.error["element"] = resolved_element.path;
                result.error["element_subtype"] = "AbapEditor";
                result.error["hint"] = "switch to change mode first (Display <-> Change, Ctrl+F1), then fill the source again";
                return result;
            }
        }
        if (!credential_field && !abap_editor) {
            try { probe.text_before = elem->get_text(); } catch (const std::exception&) {}
            try { probe.max_length = elem->get_property_int(L"MaxLength"); } catch (const std::exception&) {}
            try { probe.numerical = elem->get_property_bool(L"Numerical"); } catch (const std::exception&) {}
            try { probe.required = elem->get_property_bool(L"Required"); } catch (const std::exception&) {}
        }

        // Set the text. SetText is local to the GUI front end (no server round trip until Enter), so a status bar
        // read right after it still shows the previous action's message: report it only when it changed.
        const auto before_status = read_action_status(session);
        const auto outcome = elem->fill_value(value);
        const auto after_status = read_action_status(session);
        if (outcome.status == ComGuiElement::FillOutcome::Status::InvalidArgument) {
            result.set_error("INVALID_ARGUMENT", outcome.message);
            result.error["element"] = resolved_element.path;
            return result;
        }
        if (outcome.status == ComGuiElement::FillOutcome::Status::ReadOnly) {
            result.set_error("ELEMENT_READ_ONLY", "Element is not changeable on the current SAP screen");
            result.error["element"] = resolved_element.path;
            attach_fresh_status_bar(result, before_status, after_status);
            return result;
        }
        if (outcome.status == ComGuiElement::FillOutcome::Status::Unsupported) {
            result.set_error("UNSUPPORTED_CONTROL", outcome.message);
            result.error["element"] = resolved_element.path;
            result.error["element_type"] = probe.type;
            result.error["element_subtype"] = outcome.subtype;
            result.error["hint"] = "read the control with gui_element_get; use the screen's own buttons or keys to change it";
            return result;
        }
        // A combo box or radio button choice can run a server round trip that replaces the written object (it answers
        // E_NOTIMPL from then on): read the result from the element found again by its id.
        ComGuiElementPtr after = elem;
        try {
            if (auto again = find_element_if_present(session, resolved_element.path)) after = again;
        } catch (const std::exception&) { /* keep the written object */ }
        std::optional<AbapEditorContent> source_after;
        if (abap_editor) {
            // Every written line is read back (not only a read page); only the read's 1 MiB cap can cut it short.
            const int expected_lines = static_cast<int>(source_lines(value).size());
            try { source_after = after->get_abap_editor_content(std::max(expected_lines + 2, constants::MAX_REQUESTED_TABLE_ROWS)); }
            catch (const std::exception& e) { spdlog::warn("ABAP editor read-back failed: {}", e.what()); }
            if (!source_after || !source_matches(*source_after, value)) {
                result.set_error("FILL_NOT_APPLIED", source_after
                                                         ? "The ABAP editor does not show the source that was written"
                                                         : "The ABAP editor source could not be read back after the write");
                result.error["element"] = resolved_element.path;
                result.error["element_subtype"] = "AbapEditor";
                if (source_after) result.error["source_total_lines"] = source_after->total_lines;
                result.error["hint"] = "read the editor with gui_element_get, then decide whether to fill it again";
                attach_fresh_status_bar(result, before_status, after_status);
                return result;
            }
        }
        std::optional<bool> selected = outcome.selected;
        // a failed read is "unknown", not an empty key (get_string_property answers "" on failure)
        const auto strict_text = [](const ComGuiElementPtr& from, const wchar_t* property) -> std::optional<std::string> {
            try {
                const auto read = from->read_string_property_strict(property);
                if (read.status == PropertyStatus::Ok) return read.value;
            } catch (const std::exception&) {}
            return std::nullopt;
        };
        std::optional<std::string> key;
        std::optional<std::string> display_value;
        if (probe.type == "GuiComboBox") {
            key = strict_text(after, L"Key");
            display_value = strict_text(after, L"Value");
            if (!key && after != elem) key = strict_text(elem, L"Key");
            if (!display_value && after != elem) display_value = strict_text(elem, L"Value");
        }
        const bool choice = probe.type == "GuiCheckBox" || probe.type == "GuiRadioButton";
        if (after != elem) {
            if (choice) {
                if (auto again = after->get_selected()) selected = again;
            }
        }
        if (choice && !selected) {   // a Selected that is not a strict VT_BOOL: the lenient read the element read uses
            try { selected = after->get_property_bool(L"Selected"); } catch (const std::exception&) {}
        }
        constexpr std::string_view kBlanks = " \t\r\n";
        if (outcome.written_key && (!key || utils::trim(*key, kBlanks) != utils::trim(*outcome.written_key, kBlanks))) {
            // not shown, or not readable: a write SAP did not confirm is not a success
            const std::string written = credential_field ? std::string("[REDACTED]") : *outcome.written_key;
            const std::string shown = !key ? std::string() : credential_field ? std::string("[REDACTED]") : utils::trim(*key, kBlanks);
            result.set_error("FILL_NOT_APPLIED",
                             key ? "The combo box does not show the chosen entry after the write (key '" + written +
                                       "' was written, '" + shown + "' is shown)"
                                 : "The combo box key could not be read back after the write, so the choice is not confirmed");
            result.error["element"] = resolved_element.path;
            result.error["written_key"] = written;
            if (key) result.error["read_back_key"] = shown;
            result.error["read_back_available"] = key.has_value();
            result.error["hint"] = "open the list with gui_element_f4 or read the screen: the entry may not be allowed here";
            attach_fresh_status_bar(result, before_status, after_status);
            return result;
        }
        if (outcome.wanted_selected && (!selected || *selected != *outcome.wanted_selected)) {
            result.set_error("FILL_NOT_APPLIED", selected ? std::string("The control does not show the state that was written (") +
                                                                (*outcome.wanted_selected ? "selected" : "not selected") +
                                                                " was written)"
                                                          : "The Selected state could not be read back after the write");
            result.error["element"] = resolved_element.path;
            result.error["wanted_selected"] = *outcome.wanted_selected;
            if (selected) result.error["selected"] = *selected;
            result.error["read_back_available"] = selected.has_value();
            result.error["hint"] = "read the screen: SAP may not allow this choice here";
            attach_fresh_status_bar(result, before_status, after_status);
            return result;
        }
        if (!credential_field && !abap_editor) {
            try {
                probe.text_after = after->get_text();
                probe.text_after_known = true;
            } catch (const std::exception&) { /* echo the typed value instead */ }
        }

        result.status = Result::Status::Success;
        result.data["element"] = resolved_element.path;
        if (element.path != resolved_element.path) {
            result.data["element_requested"] = element.path;  // Show original @active path
        }
        bool value_redacted = false;
        if (source_after) {
            // the answer shows at most a read page of the source (all of it was compared)
            const auto echo = first_source_lines(source_after->text, constants::MAX_REQUESTED_TABLE_ROWS);
            result.data["value"] = redact_sensitive_abap_source(echo.first);
            result.data["element_subtype"] = "AbapEditor";
            result.data["source_total_lines"] = source_after->total_lines;
            if (echo.second || source_after->truncated) result.data["source_truncated"] = true;
        } else {
            result.data["value"] = fill_value_echo(probe, value, value_redacted);
        }
        if (value_redacted) result.data["value_redacted"] = true;
        result.data["action"] = "fill";
        result.data["window"] = resolved_element.get_window().id;
        result.data["field"] = build_fill_field_info(probe, value);
        if (selected) result.data["selected"] = *selected;
        if (key) result.data["key"] = credential_field ? std::string("[REDACTED]") : utils::trim(*key, kBlanks);
        if (display_value)
            result.data["display_value"] = credential_field ? std::string("[REDACTED]") : utils::trim(*display_value, kBlanks);
        attach_fresh_status_bar(result, before_status, after_status);

        result.duration = timer.elapsed();
        spdlog::info("Filled field {} (duration: {}ms)", resolved_element.path, result.duration.count());

    } catch (const ComException& e) {
        result.set_error("COM_ERROR", e.what());
        spdlog::error("Fill failed for {}: {}", element.path, e.what());
    } catch (const std::exception& e) {
        result.set_error("EXCEPTION", e.what());
    }

    return result;
}

Result ComAutomationEngine::fill_grid_cell(const ElementId& element, int row,
                                            const std::string& column, const std::string& value,
                                            bool checkbox, bool commit) {
    const Stopwatch timer;
    Result result;
    try {
        ElementId resolved = resolve_element_path(element);
        auto session = ensure_session();
        auto grid = session->find_element_by_id(resolved.path);
        if (!grid) {
            result.set_error("ELEMENT_NOT_FOUND", "GridView not found: " + resolved.path);
            return result;
        }
        if (grid->get_type() != "GuiShell" && grid->get_type() != "GuiGridView") {
            result.set_error("WRONG_ELEMENT_TYPE", "Element is not a GridView");
            return result;
        }
        const auto before_status = read_action_status(session);
        auto grid_view = as_grid(*grid);
        // The echo is the cell as the grid now shows it, redacted only by the rules a screen read of this row applies
        // (2026-11-08: a fixed "[REDACTED]" hid every ALV cell, MATNR/MENGE/WERKS/EEIND in ME21N, like a password).
        // Only the cells the decision needs are read, before and after the edit; a failed read or a moved row fails closed.
        GridAccess access;
        access.column_order = [&] { return grid_view.get_column_order(); };
        access.cell = [&](int r, const std::string& c) { return grid_view.try_get_cell_value(r, c); };
        access.title = [&](const std::string& c) { return grid_view.displayed_column_title(c); };
        access.modify = [&] { grid_view.modify_grid_cell(row, column, value, checkbox, commit); };
        const auto echo = fill_grid_cell_echo(access, row, column, value);
        const auto after_status = read_action_status(session);
        result.status = Result::Status::Success;
        result.data["action"] = "modify_grid_cell";
        result.data["element"] = resolved.path;
        result.data["row"] = row;
        result.data["column"] = column;
        result.data["value"] = echo.value;
        if (echo.redacted) result.data["value_redacted"] = true;
        result.data["checkbox"] = checkbox;
        result.data["committed"] = commit;
        attach_status_bar(result, before_status, after_status);
        result.duration = timer.elapsed();
    } catch (const ComException& e) {
        result.set_error("COM_ERROR", e.what());
    } catch (const std::exception& e) {
        result.set_error("EXCEPTION", e.what());
    }
    return result;
}

Result ComAutomationEngine::select_grid_row(const ElementId& element, int row,
                                             const std::string& column) {
    const Stopwatch timer;
    Result result;
    try {
        ElementId resolved = resolve_element_path(element);
        auto session = ensure_session();
        auto grid = session->find_element_by_id(resolved.path);
        if (!grid) {
            result.set_error("ELEMENT_NOT_FOUND", "GridView not found: " + resolved.path);
            return result;
        }
        const std::string type = grid->get_type();
        if (type != "GuiGridView" &&
            (type != "GuiShell" || !is_grid_shell(grid->get_string_property(L"SubType")))) {
            result.set_error("WRONG_ELEMENT_TYPE", "Element is not a GridView");
            return result;
        }
        const auto before_status = read_action_status(session);
        as_grid(*grid).select_grid_row(row, column);
        const auto after_status = read_action_status(session);
        result.status = Result::Status::Success;
        result.data["action"] = "select_grid_row";
        result.data["element"] = resolved.path;
        result.data["row"] = row;
        result.data["column"] = column;
        attach_status_bar(result, before_status, after_status);
        result.duration = timer.elapsed();
    } catch (const ComException& e) {
        result.set_error("COM_ERROR", e.what());
    } catch (const std::exception& e) {
        result.set_error("EXCEPTION", e.what());
    }
    return result;
}

json read_element_value(const ComGuiElementPtr& element) {
    json data = json::object();
    const auto type = element->get_type();
    if (type == "GuiShell" && element->get_subtype() == "AbapEditor") {
        const auto content = element->get_abap_editor_content(constants::MAX_REQUESTED_TABLE_ROWS);
        data["value"] = redact_sensitive_abap_source(content.text);
        data["element_subtype"] = "AbapEditor";
        data["source_total_lines"] = content.total_lines;
        data["source_lines_read"] = content.lines_read;
        data["source_truncated"] = content.truncated;
    } else if (type == "GuiShell" && element->get_subtype() == "HTMLViewer") {
        const auto page = read_html_viewer_text(element->get_property_int(L"Handle"));
        data["value"] = redact_sensitive_response_text(page.text);
        data["element_subtype"] = "HTMLViewer";
        data["content_available"] = !page.text.empty();
        if (page.truncated) data["content_truncated"] = true;
    } else {
        data["value"] = element->get_text_for_direct_read();
        if (type == "GuiCheckBox" || type == "GuiRadioButton") {
            try { data["selected"] = element->get_property_bool(L"Selected"); }
            catch (const std::exception&) { /* State unavailable; keep value only. */ }
            try {
                const auto label = element->get_label();
                if (!label.empty()) data["label"] = label;
                else if (data.contains("value") && data["value"].is_string() &&
                         !data["value"].get<std::string>().empty()) {
                    data["label"] = data["value"];  // caption is the label
                }
            } catch (const std::exception&) { /* Optional label. */ }
        }
    }
    return data;
}

Result ComAutomationEngine::read_field(const ElementId& element) {
    return read_field(element, false);
}

Result ComAutomationEngine::read_field(const ElementId& element, bool activate_tab) {
    const Stopwatch timer;
    Result result;

    // Tabs activated for the read are put back on EVERY exit path (success, error result, exception): the guard records the
    // previous tab before each selection and restores in its destructor if the code below unwinds.
    ComGuiSessionPtr tab_session;
    TabActivationGuard tab_guard([&tab_session](const std::string& page_id) {
        if (!tab_session) return false;
        auto page = find_element_if_present(tab_session, page_id);
        if (!page) return false;
        page->select();
        tab_session->wait_for_completion(2000);
        return true;
    });

    try {
        if (!element.is_valid()) {
            result.set_error("INVALID_ELEMENT", "Invalid element ID format");
            return result;
        }

        // Resolve @active to actual window ID
        ElementId resolved_element = resolve_element_path(element);
        auto session = ensure_session();
        tab_session = session;
        auto elem = find_element_if_present(session, resolved_element.path);

        // The content of an inactive tab page does not exist for the scripting API: tell that apart from a bad id.
        if (!elem) {
            if (!activate_tab) {
                if (auto inactive = inactive_tab_error(session, resolved_element.path, true)) return *inactive;
            } else {
                const auto lookup = make_tab_lookup(session);
                for (int round = 0; round < 4; ++round) {  // nested tab strips: outermost page first
                    auto inactive = find_inactive_tab_page(resolved_element.path, lookup);
                    if (!inactive) break;
                    ActivatedTab entry{inactive->first.page_id, inactive->second.text, ""};
                    try {
                        auto strip = find_element_if_present(session, inactive->first.strip_id);
                        if (strip) {
                            auto selected = strip->get_dispatch_property(L"SelectedTab");
                            if (selected) entry.previous_id = ComGuiElement::create(selected)->get_id();
                        }
                    } catch (const std::exception&) {}
                    auto page = find_element_if_present(session, inactive->first.page_id);
                    if (!page) break;
                    tab_guard.record(std::move(entry));  // recorded BEFORE selecting: a failing select is restored too
                    page->select();
                    session->wait_for_completion(2000);
                }
                elem = find_element_if_present(session, resolved_element.path);
            }
        }
        if (!elem) throw ComException("Element not found: " + resolved_element.path);

        const std::string element_type = elem->get_type();
        result.data = read_element_value(elem);
        result.status = Result::Status::Success;
        result.data["element"] = resolved_element.path;
        if (element.get_window().is_active_selector()) {
            result.data["element_requested"] = element.path;  // Show original @active path
        }
        result.data["element_type"] = element_type;
        result.data["window"] = resolved_element.get_window().id;
        if (type_shows_tooltip(element_type)) {
            std::string tooltip, text;
            try { tooltip = elem->get_tooltip(); } catch (const std::exception&) {}
            if (!tooltip.empty()) {
                try { text = elem->get_text(); } catch (const std::exception&) {}
                attach_tooltip_fields(result.data, element_type, tooltip, text);
            }
        }
        attach_status_bar(result, read_action_status(session));

        result.duration = timer.elapsed();
        spdlog::info("Read field {} (duration: {}ms)", resolved_element.path, result.duration.count());

    } catch (const ComException& e) {
        result.set_error(error_code_for_com_message(e.what()), e.what());
        spdlog::error("Read failed for {}: {}", element.path, e.what());
    } catch (const std::exception& e) {
        result.set_error("EXCEPTION", e.what());
    }

    // A read is observational: put the tabs back as they were (innermost first), whatever the read returned.
    if (!tab_guard.entries().empty()) {
        tab_guard.restore();
        json tabs = json::array();
        for (const auto& entry : tab_guard.entries()) tabs.push_back({{"tab_id", entry.tab_id}, {"tab_text", entry.tab_text}});
        json& target = result.status == Result::Status::Success ? result.data : result.error;
        target["tabs_activated"] = tabs;
        target["tabs_restored"] = tab_guard.restored();
        if (!tab_guard.restored()) target["restore_error"] = tab_guard.restore_error();
    }

    return result;
}

Result ComAutomationEngine::read_screen(bool include_structure, bool skip_trees, int max_rows) {
        auto session = ensure_session();
    if (!screen_reader_) {
        initialize_services();
    }
    if (!screen_reader_) {
        Result result;
        result.set_error("NO_SESSION", "Unable to initialize screen reader - no session");
    return result;
}
    screen_reader_->set_probe_all(probe_all_);
    screen_reader_->set_tree_reader_mode(parse_tree_reader_mode(tree_reader_));
    screen_reader_->set_row_offset(row_offset_);
    screen_reader_->set_grid_rows_needed(grid_rows_needed_);
    return screen_reader_->read(include_structure, skip_trees, max_rows);
        }

Result ComAutomationEngine::read_screen_with_tabs(bool skip_trees, int max_rows,
                                                   const std::string& only_tab) {
    if (!screen_reader_) {
        auto session = ensure_session();
        initialize_services();
    }
    if (!screen_reader_) {
        Result result;
        result.set_error("NO_SESSION", "Unable to initialize screen reader - no session");
    return result;
}
    screen_reader_->set_probe_all(probe_all_);
    screen_reader_->set_tree_reader_mode(parse_tree_reader_mode(tree_reader_));
    screen_reader_->set_row_offset(row_offset_);
    screen_reader_->set_grid_rows_needed(grid_rows_needed_);
    return screen_reader_->read_with_tabs(skip_trees, max_rows, only_tab);
}

Result ComAutomationEngine::find_screen(const ScreenFindOptions& query) {
    if (!screen_reader_) {
        auto session = ensure_session();
        initialize_services();
    }
    if (!screen_reader_) {
        return Result::fail("NO_SESSION", "Unable to initialize screen reader - no session");
    }
    screen_reader_->set_probe_all(probe_all_ || query.probe_all);
    return screen_reader_->find(query);
}

Result ComAutomationEngine::dump_object_tree(const std::string& id, const std::vector<std::string>& props) {
    Result result;
    try {
        auto session = ensure_session();
        std::string target = id;
        if (target.empty()) {
            auto window = session->get_active_window();
            if (!window) throw ComException("No active window");
            target = window->get_id();
        }
        result.data = diag::build_object_tree_diagnostic(
            target, props, [&session](const std::string& tree_id, const std::vector<std::string>& tree_props) {
                return session->get_object_tree(tree_id, tree_props);
            });
        result.status = Result::Status::Success;
    } catch (const std::exception& e) {
        result.set_error("COM_ERROR", e.what());
    }
    return result;
}

namespace {
std::optional<Result> blocking_dialog_error(const ComGuiSessionPtr& session, const ComGuiConnectionPtr& connection,
                                            const ComGuiApplicationPtr& app,
                                            std::optional<system::SapGuiProbe>* shared_probe = nullptr);
} // namespace

Result ComAutomationEngine::capture_screenshot(const cli::ScreenshotOptions& options) {
    if (!screenshot_handler_) {
        auto session = ensure_session();
        initialize_services();
    }
    if (!screenshot_handler_) return Result::fail("NO_SESSION", "Unable to initialize screenshot handler - no session");
    return screenshot_handler_->capture(options);
}

std::shared_ptr<sap::ComGuiSession> ComAutomationEngine::attached_com_session() const {
    if (!current_session_ || !owner_window_allowed(current_session_)) return nullptr;
    return current_session_;
}

nlohmann::json ComAutomationEngine::get_application_info() const
{
    json info;
    info["connections"] = json::array();
    info["total_connections"] = 0;
    info["total_sessions"] = 0;
    info["backend_scripting_disabled"] = false;
    info["connection_enumeration_errors"] = 0;
    info["session_enumeration_errors"] = 0;
    
    if (!app_) {
        info["error"] = status_.detail.empty() ? "No SAP GUI application available. Is SAP Logon running?" : status_.detail;
        info["sap_logon_running"] = status_.sap_logon_running;
        return info;
    }
    
    try {
        int conn_count = app_->get_connection_count();
        info["total_connections"] = conn_count;
        
        json connections_array = json::array();
        // SAP GUI's native dialogs are the same for every session: probed once per listing, on first need
        std::optional<system::SapGuiProbe> listing_probe;

        for (int c = 0; c < conn_count; ++c) {
            json conn_obj;
            conn_obj["index"] = c;
            try {
                auto connection = app_->get_connection(c);
                if (!connection) throw std::runtime_error("Connection object unavailable");

                conn_obj["id"] = connection->get_id();
                conn_obj["description"] = connection->get_description();
                conn_obj["type"] = connection->get_type();
                conn_obj["type_as_number"] = connection->get_type_as_number();
                conn_obj["connection_string"] = connection->get_connection_string();
                try {
                    bool disabled = connection->get_bool_property(L"DisabledByServer");
                    conn_obj["backend_scripting_disabled"] = disabled;
                    if (disabled) info["backend_scripting_disabled"] = true;
                } catch (const std::exception&) {
                    conn_obj["backend_scripting_disabled"] = nullptr;
                }

                int sess_count = connection->get_session_count();
                json sessions_array = json::array();
                conn_obj["reported_session_count"] = sess_count;
                conn_obj["session_errors"] = json::array();

                for (int s = 0; s < sess_count; ++s) {
                    try {
                        auto session = connection->get_session(s);
                        if (!session) throw std::runtime_error("Session object unavailable");

                        json sess_obj;
                        sess_obj["index"] = s;
                        sess_obj["id"] = session->get_id();
                        sess_obj["name"] = session->get_name();
                        sess_obj["type"] = session->get_type();
                        sess_obj["type_as_number"] = session->get_type_as_number();
                        sess_obj["busy"] = session->is_busy();
                        sess_obj["alive"] = session->is_alive();
                        // system/client/user/transaction/language/app_server (GuiSessionInfo) + description
                        sess_obj.update(session_list_info(*session, conn_obj.value("description", "")));
                        sess_obj["server_session_key_available"] =
                            !session->get_server_session_key().empty();
                        // The scripting API has no server clock; see server_clock.h for the top-level fallback.
                        sess_obj["server_time"] = nullptr;
                        sess_obj["server_time_source"] = "unavailable";

                        try {
                            auto active_window = session->get_active_window();
                            if (active_window) sess_obj["active_window_title"] = active_window->get_title();
                        } catch (const std::exception&) {
                            sess_obj["active_window_title"] = nullptr;
                        }
                        // "alive" is only what scripting says: a SAP GUI box can tell that the session's connection
                        // is gone (auto logout, partner broken) or that an answer on the desktop blocks it
                        try {
                            if (auto blocked = blocking_dialog_error(session, connection, app_, &listing_probe)) {
                                const std::string code = blocked->error.value("code", std::string());
                                sess_obj["blocked_by"] = {{"code", code},
                                                          {"dialog", blocked->error.value("dialog", json::object())
                                                                         .value("title", std::string())}};
                                if (code == "SAP_CONNECTION_BROKEN") sess_obj["connection_broken"] = true;
                            }
                        } catch (const std::exception&) {}

                        sessions_array.push_back(sess_obj);
                    } catch (const std::exception& e) {
                        conn_obj["session_errors"].push_back({{"index", s}, {"message", e.what()}});
                        info["session_enumeration_errors"] = info["session_enumeration_errors"].get<int>() + 1;
                    }
                }

                conn_obj["sessions"] = sessions_array;
                conn_obj["session_count"] = sessions_array.size();
                connections_array.push_back(conn_obj);
                info["total_sessions"] = info["total_sessions"].get<int>() + static_cast<int>(sessions_array.size());
            } catch (const std::exception& e) {
                conn_obj["error"] = e.what();
                conn_obj["sessions"] = json::array();
                conn_obj["session_count"] = 0;
                connections_array.push_back(conn_obj);
                info["connection_enumeration_errors"] = info["connection_enumeration_errors"].get<int>() + 1;
            }
        }
        
        info["connections"] = connections_array;
        // keep the json alive: iterating server_time_fields().items() would dangle (the temporary dies after the range-init)
        const json server_clock = server_time_fields();
        for (const auto& [key, value] : server_clock.items()) info[key] = value;
        info["server_time_summary"] = server_time_summary(info);

    } catch (const std::exception& e) {
        info["error"] = e.what();
    }

    return info;
}

namespace {
/// The first non-empty line of a dialog text, at most 200 bytes (never splitting a UTF-8 sequence).
std::string first_line(const std::string& text) {
    size_t start = text.find_first_not_of("\r\n \t");
    if (start == std::string::npos) return {};
    size_t end = text.find_first_of("\r\n", start);
    std::string line = text.substr(start, end == std::string::npos ? std::string::npos : end - start);
    if (line.size() > 200) {
        size_t cut = 200;
        while (cut > 0 && (static_cast<unsigned char>(line[cut]) & 0xC0) == 0x80) --cut;
        line = line.substr(0, cut) + "...";
    }
    return line;
}

/// Native SAP GUI dialogs that block this session: the error to return, or nullopt.
/// Open connections whose session reports `system_id` (SAP GUI's box names only the system, not the connection).
int connections_on_system(const ComGuiApplicationPtr& app, const std::string& system_id)
{
    if (!app || system_id.empty()) return 0;
    const auto upper = [](std::string v) {
        for (auto& ch : v) ch = static_cast<char>(std::toupper(static_cast<unsigned char>(ch)));
        return v;
    };
    const std::string sid = upper(system_id);
    int n = 0;
    try {
        const int count = app->get_connection_count();
        for (int c = 0; c < count; ++c) {
            try {
                auto connection = app->get_connection(c);
                if (!connection || connection->get_session_count() == 0) continue;
                auto first = connection->get_session(0);
                if (first && upper(first->get_system_name()) == sid) ++n;
            } catch (const std::exception&) {}
        }
    } catch (const std::exception&) {}
    return n;
}

std::optional<Result> blocking_dialog_error(const ComGuiSessionPtr& session, const ComGuiConnectionPtr& connection,
                                            const ComGuiApplicationPtr& app,
                                            std::optional<system::SapGuiProbe>* shared_probe)
{
    std::vector<std::uintptr_t> handles;
    std::vector<std::string> titles;
    const std::string session_id = session->get_id();
    for (int i = 0; i < 8; ++i) {
        ComGuiElementPtr window;
        try { window = session->find_element_by_id(session_id + "/wnd[" + std::to_string(i) + "]"); }
        catch (const std::exception&) { window.reset(); }
        if (!window) break;
        try { handles.push_back(system::sap_com_long_to_window_handle(window->get_int_property(L"Handle"))); }
        catch (const std::exception&) {}
        try { titles.push_back(window->get_text()); } catch (const std::exception&) {}
    }
    if (handles.empty()) return std::nullopt;
    std::optional<system::SapGuiProbe> own_probe;
    auto* probe_slot = shared_probe ? shared_probe : &own_probe;
    if (!*probe_slot) *probe_slot = system::probe_sap_gui(handles.front());
    const auto& probe = **probe_slot;
    if (probe.native_dialogs.empty()) return std::nullopt;
    std::vector<DialogFacts> dialogs;
    for (const auto& d : probe.native_dialogs) {
        DialogFacts facts;
        facts.title = d.title;
        facts.text = d.text;
        facts.left = d.left;
        facts.owned_by_other_session = d.root_owner_is_session_window &&
            std::find(handles.begin(), handles.end(), d.root_owner) == handles.end();
        facts.owned_by_this_session =
            std::find(handles.begin(), handles.end(), d.root_owner) != handles.end();
        dialogs.push_back(std::move(facts));
    }
    std::string host;
    try { if (connection) host = connection_host_from_string(connection->get_connection_string()); }
    catch (const std::exception&) {}
    std::string system_id;
    try { system_id = session->get_system_name(); } catch (const std::exception&) {}
    auto finding = classify_native_dialogs(dialogs, titles, host, system_id);
    // a box that names only the system: which connection, when several to that system are open, is unknown
    if (finding.by_system_only) finding = attribute_to_connection(finding, connections_on_system(app, system_id));
    if (finding.verdict == DialogVerdict::None) return std::nullopt;
    Result result;
    switch (finding.verdict) {
    case DialogVerdict::ConnectionBroken:
        result.set_error("SAP_CONNECTION_BROKEN",
                         "The SAP session is no longer connected to the SAP system (SAP GUI's box '" + finding.title +
                             "' is open: " + first_line(finding.text) +
                             "). Scripting still shows the last screen; nothing would reach SAP.",
                         json::array({"Close the box in SAP GUI on the desktop, then log on again "
                                      "(fairyfly session launch <connection> --login)",
                                      "Or, over MCP and only with the person's agreement: gui_session_restart ends every "
                                      "SAP GUI window on this desktop (unsaved input there is lost) and logs on again; "
                                      "it may be refused (startup off, read-only, another SAP Logon entry open)"}));
        break;
    case DialogVerdict::SecurityPrompt:
        result.set_error("SAP_GUI_SECURITY_PROMPT",
                         "SAP GUI Security asks on the desktop whether a script may attach; the session waits for it.",
                         json::array({"Allow the connection in SAP GUI on the desktop, then retry"}));
        break;
    default:
        result.set_error("SAP_GUI_DIALOG_BLOCKING",
                         "A SAP GUI dialog ('" + finding.title + "') waits for an answer on the desktop and blocks the session.",
                         json::array({"Answer or close the dialog on the desktop, then retry"}));
        break;
    }
    result.error["dialog"] = {{"title", finding.title}, {"text", finding.text}};
    spdlog::warn("check_action_preconditions|{}|title={}", result.error["code"].get<std::string>(), finding.title);
    return result;
}
} // namespace

namespace {
// The popup check could not tell which window is active: whether the action lands below a popup is unknown.
Result popup_state_unknown(const std::string& target, const std::string& why)
{
    Result result;
    result.set_error("POPUP_STATE_UNKNOWN", "Refused under read-only: SAP GUI could not say which window is active (" + why + ").",
                     json::array({"Read the screen, then try again"}));
    result.error["target"] = target;
    return result;
}
} // namespace

std::optional<Result> ComAutomationEngine::check_action_preconditions(const std::string& target, bool popup_check) const
{
    if (!current_session_) return std::nullopt;
    try {
        if (auto blocked = blocking_dialog_error(current_session_, current_connection_, app_)) return blocked;
        if (!popup_check) return std::nullopt;
        const int target_index = target_window_index(target);
        // read for every target: "" and @active follow the active window, so an unreadable one leaves the guard
        // not knowing which window it judges
        auto active = current_session_->get_active_window();
        const std::optional<int> read_index =
            active ? std::optional<int>(WindowId(active->get_id()).get_index()) : std::nullopt;
        if (auto why = popup_state_unknown_reason(read_index)) return popup_state_unknown(target, *why);
        if (target_index < 0) return std::nullopt;
        const int active_index = *read_index;
        std::string type;
        try { type = active->get_type(); } catch (const std::exception&) {}
        const auto reason = popup_block_reason(active_index, type, target_index);
        if (!reason) return std::nullopt;
        std::string title;
        try { title = active->get_title(); } catch (const std::exception&) {}
        Result result;
        result.set_error("POPUP_OPEN", "Refused: " + *reason + ".",
                         json::array({"Answer or close the popup first (screen read shows it; popup close or element "
                                      "click @active/...)",
                                      "Address the popup's own elements with @active/... or wnd[" +
                                          std::to_string(active_index) + "]/..."}));
        result.error["popup"] = {{"window", "wnd[" + std::to_string(active_index) + "]"}, {"title", title}};
        result.error["target"] = target;
        return result;
    } catch (const std::exception& e) {
        spdlog::debug("check_action_preconditions|failed|error={}", e.what());
        // the caller decides: refused under --read-only, ignored in write mode (CommandHandler::action_preconditions)
        if (popup_check) return popup_state_unknown(target, e.what());
        return std::nullopt;
    }
}

GuardContext ComAutomationEngine::read_guard_context() const
{
    GuardContext context;
    context.mode = guard_mode();
    if (context.mode == GuardMode::Legacy || !current_session_) return context;
    try {
        const auto info = read_session_info_fields(*current_session_, true);
        context.language = guard_language_from_sap(info.value("language", std::string()));
    } catch (const std::exception& e) {
        spdlog::debug("read_guard_context|language unreadable|error={}", e.what());
    }
    std::string title;
    try {
        if (auto main = current_session_->find_element_by_id(resolve_element_path(ElementId("wnd[0]")).path))
            title = main->get_text();
    } catch (const std::exception& e) {
        spdlog::debug("read_guard_context|title unreadable|error={}", e.what());
    }
    // A screen that is not a selection screen (a classic list: hundreds of labels under wnd[0]/usr) is remembered
    // per dynpro; a yes is proven live every time (crew review 2026-12-23). Info describes the active window's
    // dynpro, so the memory is used only while wnd[0] is the active window.
    bool main_active = false;
    try {
        if (const auto active = current_session_->get_active_window())
            main_active = WindowId(active->get_id()).get_index() == 0;
    } catch (const std::exception& e) {
        spdlog::debug("read_guard_context|active window unreadable|error={}", e.what());
    }
    std::string screen_key;
    if (main_active) {
        try {
            IDispatchPtr info = current_session_->get_dispatch_property(L"Info");
            if (info) {
                SapGuiObject fields(info);
                auto read = [&](const wchar_t* member) {
                    try { return fields.get_string_property(member); } catch (const std::exception&) { return std::string(); }
                };
                // ScreenNumber is an integer: get_screen_number(), not a string read ("" for a VT_I4)
                screen_key = selection_screen_key(read(L"SystemName"), read(L"Client"), read(L"Program"),
                                                  current_session_->get_screen_number(), title);
            }
        } catch (const std::exception& e) {
            spdlog::debug("read_guard_context|screen unreadable|error={}", e.what());
        }
    }
    if (const auto known = selection_memory_.recall(screen_key)) {   // only ever a remembered no
        context.selection_screen = *known;
    } else {
        bool selection = false;
        bool complete = false;   // every child of wnd[0]/usr was read: only then is a no remembered
        try {
            if (auto usr = current_session_->find_element_by_id(resolve_element_path(ElementId("wnd[0]/usr")).path)) {
                const auto children = usr->children();
                bool unreadable = false;
                auto look = [&](const ComGuiElementPtr& child) {   // false stops the walk: a selection field is found
                    try {
                        const std::string id = child ? child->get_id() : std::string();
                        if (id.empty()) unreadable = true;   // get_id() answers "" when the read fails
                        else if (is_selection_id(id)) {
                            selection = true;
                            return false;
                        }
                    } catch (const std::exception&) {
                        unreadable = true;
                    }
                    return true;
                };
                bool walked = false;
                try {
                    walked = children.for_each(look);   // one IEnumVARIANT walk, stopped at the first selection field
                } catch (const std::exception&) {
                    walked = false;
                }
                if (!walked) {   // no enumerator, or it failed midway: discard what it saw and index instead
                    selection = false;
                    unreadable = false;
                    const auto items = enumerate_collection(children, 500);
                    for (const auto& child : items)
                        if (!look(child)) break;
                    if (!selection && children.count() > static_cast<int>(items.size())) unreadable = true;
                }
                complete = !unreadable;
            }
        } catch (const std::exception& e) {
            spdlog::debug("read_guard_context|usr unreadable|error={}", e.what());
        }
        context.selection_screen = selection;
        if (complete && !selection) selection_memory_.remember(screen_key, false);   // an unreadable screen is asked again
    }
    context.display_screen = is_display_title(title, context.language);
    context.title = title;
    try {   // a popup on top: its title names which export dialog to look for, its own controls prove it
        if (const auto active = current_session_->get_active_window()) {
            const std::string popup_id = active->get_id();
            if (WindowId(popup_id).get_index() > 0) {
                context.popup_title = active->get_title();
                // GuiSessionInfo describes the active window's dynpro: the popup's program and screen number
                try {
                    if (IDispatchPtr info = current_session_->get_dispatch_property(L"Info")) {
                        SapGuiObject fields(info);
                        context.popup_program = fields.get_string_property(L"Program");
                    }
                } catch (const std::exception& e) {
                    spdlog::debug("read_guard_context|popup program unreadable|error={}", e.what());
                }
                context.popup_screen = current_session_->get_screen_number();   // an integer property
                // only the few ids that program or title asks for (none for other popups): one FindById each
                for (const auto& relative :
                     export_popup_probe_ids(context.popup_title, context.language, context.popup_program)) {
                    try {
                        if (const auto control = current_session_->find_element_by_id(popup_id + "/" + relative))
                            context.popup_controls.emplace_back(relative, control->get_text());
                    } catch (const std::exception&) {}   // not on this popup
                }
            }
        }
    } catch (const std::exception& e) {
        spdlog::debug("read_guard_context|popup unreadable|error={}", e.what());
    }
    spdlog::debug("read_guard_context|language={}|selection={}|display={}|title={}",
                  static_cast<int>(context.language), context.selection_screen, context.display_screen, title);
    return context;
}

WindowId ComAutomationEngine::get_active_window_id() const
{
    if (!current_session_) {
        return WindowId("wnd[0]");  // Default to main window if no session
    }

    try {
        auto active_window = current_session_->get_active_window();
        if (!active_window) {
            return WindowId("wnd[0]");
        }

        std::string window_id = active_window->get_id();
        spdlog::debug("get_active_window_id|window_id={}", window_id);
        return WindowId(window_id);
    } catch (const std::exception& e) {
        spdlog::warn("get_active_window_id|failed|error={}|defaulting_to_wnd[0]", e.what());
        return WindowId("wnd[0]");
    }
}

ElementId ComAutomationEngine::resolve_element_path(const ElementId& element) const
{
    if (!element.is_valid()) {
        return element;  // Return as-is if invalid
    }

    WindowId window = element.get_window();

    // Check if it's a special selector that needs resolution
    if (window.is_main_selector()) {
        // @main always resolves to wnd[0] (main window), regardless of active window
        WindowId main_window("wnd[0]");
        ElementId resolved = element.with_window(main_window);
        spdlog::debug("resolve_element_path|original={}|resolved={}|selector=@main",
                      element.path, resolved.path);
        return resolved;
    }

    if (window.is_active_selector()) {
        // @active resolves to current active window (may be modal dialog)
        WindowId active_window = get_active_window_id();
        ElementId resolved = element.with_window(active_window);
        spdlog::debug("resolve_element_path|original={}|resolved={}|selector=@active",
                      element.path, resolved.path);
        return resolved;
    }

    // Already has explicit window, no resolution needed
    return element;
}

nlohmann::json ComAutomationEngine::detect_modal_dialog() const
{
    nlohmann::json dialog_info;

    try {
        WindowId active_window = get_active_window_id();

        // If active window path contains wnd[0], no modal dialog is present
        // Handles both "wnd[0]" and "/app/con[X]/ses[0]/wnd[0]" formats
        if (active_window.id.find("wnd[0]") != std::string::npos) {
            return dialog_info;  // Empty json = no dialog
        }

        // Modal dialog detected - extract metadata
        dialog_info["window_id"] = active_window.id;
        dialog_info["is_modal_dialog"] = true;

        // Get the actual window object to extract details
        if (!current_session_) {
            return dialog_info;  // Return basic info if no session
        }

        auto window = current_session_->get_active_window();
        if (!window) {
            return dialog_info;
        }

        // Extract window properties
        try {
            dialog_info["title"] = window->get_title();  // Window title
        } catch (const std::exception& e) {
            spdlog::debug("Could not get dialog title: {}", e.what());
            dialog_info["title"] = "Unknown";
        }

        try {
            std::string window_type = window->get_type();
            dialog_info["type"] = window_type;
        } catch (const std::exception& e) {
            spdlog::debug("Could not get dialog type: {}", e.what());
            dialog_info["type"] = "Unknown";
        }

        spdlog::debug("Modal dialog detected: {} ({})",
                     active_window.id,
                     dialog_info.value("title", "Unknown"));

    } catch (const std::exception& e) {
        spdlog::warn("detect_modal_dialog|failed|error={}", e.what());
    }

    return dialog_info;
}


} // namespace sap
} // namespace fairyfly
