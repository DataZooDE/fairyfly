#include "include/com/control_views.h"
#include "include/com/tree_view.h"
#include "include/tree_navigation.h"
#include "include/com/invoke.h"
#include "include/com/utf8.h"
#include "include/com/wrapper_helpers.h"
#include "include/cli_handler.h"
#include "include/sap_identity.h"
#include "include/string_utils.h"
#include "include/read_only_guard.h"
#include "include/sensitive_data.h"
#include "include/connection_launcher.h"
#include "include/sap_gui_scripting.h"
#include "include/com/wrapper.h"
#include "include/action_status.h"
#include "include/server_clock.h"
#include "include/action_argument_checks.h"
#include "include/login_flow.h"
#include "include/credential_resolver.h"
#include "include/session_preparation.h"
#include "include/table_data_extractor.h"
#include "include/constants.h"
#include <spdlog/spdlog.h>
#include <fmt/format.h>
#include <chrono>
#include <iomanip>
#include <sstream>
#include <map>
#include <set>
#include <unordered_set>
#include <climits>
#include <algorithm>
#include <fstream>
#include <iostream>
#include <thread>

#ifdef _WIN32
#include <windows.h>
#include <tlhelp32.h>
#include <psapi.h>
#include <winreg.h>
#endif

namespace fairyfly {
namespace cli {

bool owner_bound_session_matches(const Connection& saved, const audit::SapFacts& live,
                                 const std::string& expected_session, const std::string& expected_owner) {
    if (!live.connection_id || *live.connection_id != saved.id || expected_session.empty() ||
        live.session_identity != expected_session || live.system.empty() || live.client.empty() ||
        expected_owner != sap_identity(live)) return false;
    if (!saved.server_session_key.empty()) return true;
    if (!live.user.empty() || live.transaction != "S000" || saved.cache_generation.empty()) return false;
    const std::string prefix = saved.session_id + "||" + saved.cache_generation + "|hwnd:";
    if (live.session_identity.rfind(prefix, 0) != 0) return false;
    const std::string handle = live.session_identity.substr(prefix.size());
    return !handle.empty() && handle != "0" &&
        std::all_of(handle.begin(), handle.end(), [](unsigned char c) { return c >= '0' && c <= '9'; });
}

std::string CommandHandler::concrete_window(const std::string& id) const {
    const bool active = id.empty() || id.rfind("@active", 0) == 0;
    if (!active) return id;
    const int index = engine_->get_active_window_id().get_index();
    if (index < 0) return id.empty() ? std::string() : id;   // unknown: the popup check refuses it under --read-only
    const std::string window = "wnd[" + std::to_string(index) + "]";
    return id.empty() ? window : window + id.substr(7);
}

std::string CommandHandler::expand_active(const std::string& path) const {
    if (path.rfind("@active", 0) != 0) return path;  // asks SAP for the active window only when needed
    return sap::expand_active_window_prefix(path, engine_->get_active_window_id().id);
}

std::string CommandHandler::element_type_of(const std::string& element_id)
{
    auto* com_engine = engine_->scripting();
    if (!com_engine) return {};
    try {
        auto session = com_engine->unchecked_session();
        if (!session) return {};
        if (auto element = session->find_element_by_id(expand_active(element_id))) return element->get_type();
    } catch (const std::exception& e) {
        spdlog::debug("element_type_of|{}|error={}", element_id, e.what());
    }
    return {};
}

void CommandHandler::describe_element(const std::string& element_id, std::string& type,
                                       std::string& text, std::string& tooltip)
{
    auto* com_engine = engine_->scripting();
    if (!com_engine) return;
    try {
        auto session = com_engine->unchecked_session();
        if (!session) return;
        const std::string full_path = expand_active(element_id);
        auto element = session->find_element_by_id(full_path);
        if (!element) return;
        try { type = element->get_type(); } catch (const std::exception&) {}
        if (type == "GuiLabel") {
            // a click on a hotspot or list label selects it with F2 (AT LINE-SELECTION): the guard judges an action
            bool hotspot = false;
            try { hotspot = element->get_property_bool(L"IsHotspot") || element->get_property_bool(L"IsListElement"); }
            catch (const std::exception&) {}
            if (hotspot) type = "GuiLabelHotspot";
        }
        // Never read the text of input elements (a GuiPasswordField holds a secret): the guard
        // ignores their text anyway and the refusal must not be able to echo it.
        const bool input_type = type == "GuiPasswordField" || type == "GuiTextField" ||
                                type == "GuiCTextField" || type == "GuiComboBox" ||
                                type == "GuiComboBoxControl" || type == "GuiTextedit" ||
                                sap::is_sensitive_input_field(type, element_id, "");
        if (!input_type) {
            try { text = element->get_text(); } catch (const std::exception&) {}
            try { tooltip = element->get_tooltip(); } catch (const std::exception&) {}
        }
    } catch (const std::exception& e) {
        spdlog::debug("Read-only guard could not inspect {}: {}", element_id, e.what());
    }
}

std::optional<Result> CommandHandler::action_preconditions(const std::string& target, bool popup_check)
{
    const auto* scripting = engine_->scripting();
    if (!scripting) return std::nullopt;
    auto blocked = scripting->check_action_preconditions(target, popup_check);
    // the active window could not be read: under --read-only the guard cannot know which window it judges, so the
    // action is refused; in write mode it runs as before
    if (blocked && !read_only_ && blocked->error.value("code", std::string()) == "POPUP_STATE_UNKNOWN") return std::nullopt;
    return blocked;
}

sap::GuardContext CommandHandler::guard_context()
{
    if (const auto* scripting = engine_->scripting()) return scripting->read_guard_context();
    sap::GuardContext context;
    context.mode = sap::guard_mode();
    return context;
}

std::optional<Result> CommandHandler::guard_element(const std::string& element_id)
{
    if (!read_only_) return std::nullopt;
    const sap::GuardContext context = guard_context();
    std::string type, text, tooltip;
    std::string rule;
    const auto btn_pos = element_id.rfind("/btn_");
    if (element_id.find("/shell/btn_") != std::string::npos && btn_pos != std::string::npos) {
        // Synthetic toolbar button (.../shell/btn_XXX): not a COM element, so read its tooltip/text
        // through the shell's toolbar APIs before pressing. If that fails, the id rules decide.
        type = "GuiButton";
        try {
            auto* com_engine = engine_->scripting();
            auto session = com_engine ? com_engine->unchecked_session() : nullptr;
            if (session) {
                const std::string toolbar_path = expand_active(element_id.substr(0, btn_pos));
                auto shell = session->find_element_by_id(toolbar_path);
                if (shell) {
                    // judged with the expanded id: @active/... on a popup is a popup's button
                    rule = sap::read_only_toolbar_button_rule(*shell, element_id.substr(btn_pos + 5),
                                                              expand_active(element_id), text, tooltip, context);
                    if (rule.empty()) return std::nullopt;
                    return sap::make_read_only_refusal(element_id, type, text, tooltip, rule);
                }
            }
        } catch (const std::exception& e) {
            spdlog::debug("Read-only guard could not inspect toolbar button {}: {}", element_id, e.what());
        }
        type.clear();
    } else {
        describe_element(element_id, type, text, tooltip);
    }
    std::string judged_id = element_id;
    try {
        judged_id = expand_active(element_id);
    } catch (const std::exception& e) {
        spdlog::debug("Read-only guard could not resolve the active window for {}: {}", element_id, e.what());
    }
    rule = sap::matched_read_only_rule(type, text, tooltip, judged_id, context);
    if (rule.empty()) return std::nullopt;
    return sap::make_read_only_refusal(element_id, type, text, tooltip, rule);
}

CommandHandler::CommandHandler(std::unique_ptr<cred::CredentialStore> store)
    : CommandHandler(std::move(store), AutomationEngine::create(), std::make_unique<ConnectionManager>()) {}

CommandHandler::CommandHandler(std::unique_ptr<cred::CredentialStore> store, std::unique_ptr<AutomationEngine> engine,
                               std::unique_ptr<ConnectionManager> connections)
    : engine_(std::move(engine)),
      conn_mgr_(std::move(connections)),
      credential_store_(store ? std::move(store) : cred::make_default_store())
{
    spdlog::debug("CommandHandler initialized");
}

void CommandHandler::set_owner_window_guard(bool enabled) {
    if (auto* com = engine_->scripting())
        com->set_owner_window_guard(enabled);
}

void CommandHandler::set_attach_owner_identities(std::vector<std::string> identities) {
    attach_owner_identities_ = std::move(identities);
    set_owner_window_guard(!attach_owner_identities_.empty());
}

std::optional<Result> CommandHandler::sap_logon_missing() const
{
    if (!engine_) return std::nullopt;
    const EngineStatus status = engine_->engine_status();
    if (status.sap_logon_running) return std::nullopt;
    Result missing = Result::fail("SAP_LOGON_NOT_RUNNING",
                                  status.detail.empty() ? "SAP Logon (saplogon.exe) is not running on this desktop"
                                                        : status.detail);
    missing.error["hint"] = "Start SAP Logon in the interactive Windows session (it can stay minimized) and log on, "
                            "then call again; a running fairyfly finds it without a restart.";
    return missing;
}

std::shared_ptr<void> CommandHandler::refresh_sap_gui_for_call()
{
    refresh_sap_gui();  // may throw: then nothing is held
    ++refresh_holds_;
    return std::shared_ptr<int>(new int(0), [this](int* token) {
        delete token;
        --refresh_holds_;
    });
}

std::vector<int> CommandHandler::prune_dead_entries()
{
    std::vector<int> removed;
    if (sap_logon_missing()) return removed;  // every session looks dead without SAP Logon
    auto all = conn_mgr_->list_connections();
    if (all.size() < 2) return removed;

    const auto parts = partition_connections(all, [this](const Connection& conn) {
        try {
            return engine_->validate_session_for_cleanup(conn.session_id, conn.server_session_key);
        } catch (const std::exception& e) {
            spdlog::debug("Cannot confirm connection {} is gone, keeping: {}", conn.id, e.what());
            return true;
        }
    });
    for (const auto& conn : parts.stale) {
        if (conn_mgr_->delete_connection_if_unchanged(conn)) {
            spdlog::info("Removed stale connection {} ({})", conn.id, conn.session_id);
            removed.push_back(conn.id);
        }
    }
    return removed;
}

ResultT<Connection> CommandHandler::resolve_and_validate_connection(std::optional<int> explicit_conn_id,
                                                                    bool update_cache)
{
    if (!explicit_conn_id && automatic_startup_ && !preparing_session_) {
        const auto existing = conn_mgr_->resolve_connection(std::nullopt);
        const bool saved = existing.status == ResultT<Connection>::Status::Success;
        // Ambiguous saved targets require an explicit choice, even if SAP is closed.
        if (!saved && existing.error.value("code", "") != "NO_CONNECTIONS") return existing;
        const auto live = saved ? audit_facts_for_connection(existing.value.id) : audit::SapFacts{};
        if (sap_logon_missing() || !saved || live.system.empty() || live.client.empty() || live.user.empty()) {
            const auto policy = automatic_startup_();
            if (saved && !policy.default_connection.empty() &&
                !sap::ConnectionLauncher::matches_connection_name(policy.default_connection, existing.value.connection_description)) {
                ResultT<Connection> refused;
                refused.status = ResultT<Connection>::Status::Error;
                refused.error = {{"code", "SESSION_TARGET_CHANGED"},
                    {"message", "The saved SAP target differs from the configured startup default. Attach the intended session explicitly before retrying."}};
                return refused;
            }
            const auto prepared = prepare_default_session(policy);
            if (prepared.status != Result::Status::Success) {
                ResultT<Connection> refused;
                refused.status = ResultT<Connection>::Status::Error;
                refused.error = prepared.error;
                return refused;
            }
            explicit_conn_id = prepared.data.at("connection_file_id").get<int>();
            if (prepared.data.value("startup_changed_screen", false) && !continue_after_startup_) {
                ResultT<Connection> refused;
                refused.status = ResultT<Connection>::Status::Error;
                refused.error = startup::observation_required(*explicit_conn_id).error;
                return refused;
            }
        }
    }
    if (auto missing = sap_logon_missing()) {
        ResultT<Connection> refused;
        refused.status = ResultT<Connection>::Status::Error;
        refused.error = missing->error;
        return refused;
    }

    if (update_cache && !explicit_conn_id.has_value()) {
        prune_dead_entries();
    }

    // Resolve connection (auto-detect or explicit)
    auto conn_result = conn_mgr_->resolve_connection(explicit_conn_id);
    if (conn_result.status != ResultT<Connection>::Status::Success) {
        return conn_result;  // Return error as-is
    }

    Connection conn = conn_result.value;

    // Validate that the session still exists
    if (!engine_->select_session(conn.session_id, conn.server_session_key)) {
        spdlog::warn("Connection {} has invalid session {}, deleting", conn.id, conn.session_id);
        if (update_cache) conn_mgr_->delete_connection_if_unchanged(conn);

        ResultT<Connection> result;
        result.status = ResultT<Connection>::Status::Error;
        result.error["code"] = "INVALID_CONNECTION";
        result.error["message"] = fmt::format("Connection {} session no longer exists", conn.id);
        result.error["session_id"] = conn.session_id;
        // what the record says it was attached to: the MCP dispatcher re-attaches an implicit default connection
        // only to the one open session of the same system, client and user
        result.error["stale_connection"] = {{"id", conn.id},
                                            {"session_id", conn.session_id},
                                            {"system", conn.identity.system},
                                            {"client", conn.identity.client},
                                            {"user", conn.identity.user}};
        result.error["suggestions"] = json::array({
            "The SAP session was closed or connection lost",
            "Run 'fairyfly session attach' to create a new connection"
        });
        return result;
    }

    // A saved connection without a SAP server session key names its session only by position (/app/con[0]/ses[0]).
    // When SAP Logon was replaced since this process last used the entry (restarted, or closed and started again),
    // the session at that position may be another one: keep it only when it is provably the same SAP system, client
    // and user (as the automatic re-attach requires), otherwise ask for a new attach. Nothing is deleted.
    const std::uint64_t generation = engine_->application_generation();
    if (conn.server_session_key.empty()) {
        const auto seen = validated_generation_.find(conn.id);
        if (seen != validated_generation_.end() && seen->second != generation) {
            const auto* com = engine_->scripting();
            const audit::SapFacts live = com ? com->peek_session_facts(conn.session_id, "") : audit::SapFacts{};
            const bool same = conn.identity.complete() && live.system == conn.identity.system &&
                              live.client == conn.identity.client && live.user == conn.identity.user;
            if (!same) {
                spdlog::warn("Connection {}: SAP Logon was replaced and the entry has no session key; not re-binding "
                             "{} by position", conn.id, conn.session_id);
                ResultT<Connection> changed;
                changed.status = ResultT<Connection>::Status::Error;
                changed.error = {{"code", "SESSION_TARGET_CHANGED"},
                                 {"message", fmt::format("SAP Logon was restarted since connection {} was last used, and "
                                                         "the session now at {} cannot be shown to be the same one",
                                                         conn.id, conn.session_id)},
                                 {"hint", "attach the SAP session again (gui_session_attach / fairyfly session attach) "
                                          "and retry"}};
                return changed;
            }
            spdlog::info("Connection {}: SAP Logon was replaced; {} is the same SAP system, client and user", conn.id,
                         conn.session_id);
        }
    }

    // The dispatcher checked this exact saved connection before invoking the command. Recheck
    // after selecting it and before any SAP action or cache touch; a closed/reused GUI index or
    // changed cache generation must not silently redirect a queued MCP call.
    if (!expected_mcp_session_.empty()) {
        const audit::SapFacts live = audit_facts_for_connection(conn.id);
        if (!owner_bound_session_matches(conn, live, expected_mcp_session_, expected_mcp_owner_)) {
            ResultT<Connection> denied;
            denied.status = ResultT<Connection>::Status::Error;
            denied.error = {{"code", "OWNER_SESSION_UNAVAILABLE"}, {"message", "the requested SAP session is unavailable"}};
            return denied;
        }
    }

    // Update last_validated timestamp
    if (!update_cache) {
        // Owner-mode login must authorize the credential identity before altering saved state.
    } else if (conn.server_session_key.empty()) {
        const auto key = engine_->current_server_session_key();
        if (!key.empty()) {
            conn = conn_mgr_->set_session_key(conn, key);
        } else {
            conn_mgr_->touch_connection(conn);
        }
    } else {
        conn_mgr_->touch_connection(conn);
    }

    validated_generation_[conn.id] = generation;
    ResultT<Connection> result;
    result.status = ResultT<Connection>::Status::Success;
    result.value = conn;
    return result;
}

Result& CommandHandler::confirm_session_after_action(const Connection& conn, Result& result)
{
    if (defer_session_check_) {   // fill with `fields`: checked once, after the call's last step
        deferred_session_check_ = conn;
        return result;
    }
    const auto inconclusive = [&](const std::string& why) -> Result& {
        spdlog::warn("Connection {}: {}", conn.id, why);
        json& target = result.status == Result::Status::Success ? result.data : result.error;
        target["session_check"] = "inconclusive";
        if (!target.contains("warnings") || !target["warnings"].is_array()) target["warnings"] = json::array();
        target["warnings"].push_back(why);
        return result;
    };
    std::optional<std::string> live;
    try {
        live = engine_->live_session_key(conn.session_id);
    } catch (const std::exception& e) {
        return inconclusive(fmt::format("the SAP session after the action could not be confirmed ({})", e.what()));
    }
    if (!live) {
        // Gone: the action may have closed it itself (/nex, log off). Its outcome stands; say that the session is gone.
        if (result.status == Result::Status::Success) {
            result.data["session_closed"] = true;
            result.data["session_note"] = fmt::format("the SAP session of connection {} closed during the action", conn.id);
        }
        return result;
    }
    const auto confirmed = [&]() -> Result& {
        if (result.status != Result::Status::Success || !automatic_startup_ || !startup_attempts_ || preparing_session_)
            return result;
        const auto policy = automatic_startup_();
        if (!startup_attempts_->pending(policy.default_connection) && !startup_attempts_->has_login_attempts()) return result;
        // Never clear another process's in-flight attempt or wait behind it.
        const auto guard = startup::acquire_preparation_guard({}, std::chrono::milliseconds(0));
        if (!guard.token) return result;
        const auto target = peek_session_target("", "", conn.id);
        if (!policy.default_connection.empty() && !target.ambiguous &&
            !target.facts.system.empty() && !target.facts.client.empty() && !target.facts.user.empty() &&
            sap::ConnectionLauncher::matches_connection_name(policy.default_connection, target.connection_name)) {
            const bool launch_cleared = startup_attempts_->clear(policy.default_connection);
            const bool login_cleared = startup_attempts_->clear(startup::LoginAttempts::credential_key(
                target.facts.system + "/" + target.facts.client + "/" + target.facts.user));
            if (!launch_cleared || !login_cleared) spdlog::warn("Cannot clear SAP startup retry protection after confirmed recovery");
        }
        return result;
    };
    if (conn.server_session_key.empty()) return confirmed();   // live positional session; no key to compare
    if (live->empty())
        return inconclusive("the SAP session after the action could not be confirmed (its server session key is not "
                            "readable: a round trip or a logoff in progress)");
    if (*live == conn.server_session_key) return confirmed();

    // Another SAP session sits at the saved path now (SAP was ended and logged on again): the action may have gone to
    // the old, closed session, whose COM objects can still answer S_OK. Never report that as success.
    spdlog::warn("Connection {}: the SAP session at {} was replaced while the action ran", conn.id, conn.session_id);
    Result changed;
    changed.set_error("SESSION_CHANGED",
                      fmt::format("The SAP session of connection {} ({}) was replaced while the action ran (SAP "
                                  "ended and logged on again); whether the action reached SAP is unknown",
                                  conn.id, conn.session_id));
    changed.error["session_id"] = conn.session_id;
    changed.error["connection_id"] = conn.id;
    changed.error["hint"] = "read the screen first (gui_screen_read; it re-attaches a closed default connection), "
                            "then repeat the action only if it did not happen";
    changed.error["action_result"] = result.to_json();   // what the action answered (e.g. a status bar) is evidence
    changed.duration = result.duration;
    result = std::move(changed);
    return result;
}

Result CommandHandler::ensure_sap_logon(const startup::Policy& policy, const std::function<bool()>& cancelled) {
    if (cancelled && cancelled()) return Result::fail("CANCELLED", "SAP startup was cancelled.");
    engine_->refresh_application();
    const auto status = engine_->engine_status();
    if (status.available) return Result::ok();
    if (!status.sap_logon_running)
        if (auto denied = startup::check(policy)) return *denied;
    // Waiting for an existing process is allowed without startup permission.
    // The engine must not create a replacement if that process disappears.
    auto started = engine_->start_sap_logon(!status.sap_logon_running, cancelled);
    if (started.status != Result::Status::Success) return started;
    engine_->refresh_application();
    if (!engine_->engine_status().available)
        return Result::fail("SAP_STARTUP_NOT_READY", "SAP Logon started but its scripting interface is not ready.",
            json::array({"Check the local SAP Logon window and any SAP GUI Security prompt, then retry."}));
    return Result::ok();
}

Result CommandHandler::prepare_default_session(const startup::Policy& policy) {
    if (preparing_session_)
        return Result::fail("SAP_STARTUP_IN_PROGRESS", "SAP session preparation is already in progress.");
    struct PreparationGuard {
        bool& active;
        explicit PreparationGuard(bool& value) : active(value) { active = true; }
        ~PreparationGuard() { active = false; }
    } guard(preparing_session_);
    startup::Operations operations;
    std::string ready_identity;
    operations.current_policy = automatic_startup_;
    if (startup_attempts_) {
        operations.login_ready = [this, &policy, &ready_identity] {
            const bool launch_cleared = startup_attempts_->clear(policy.default_connection);
            const bool login_cleared = startup_attempts_->clear(startup::LoginAttempts::credential_key(ready_identity));
            if (!launch_cleared || !login_cleared)
                spdlog::warn("Cannot clear the automatic SAP login retry block after verified login");
        };
    }
    operations.invoke = [this, &policy](const std::string& name, const json& args) {
        if (name == "gui_session_list") {
            engine_->refresh_application();
            return handle_list_all();
        }
        if (name == "gui_session_attach")
            return handle_attach(0, args.at("session_id").get<std::string>());
        if (name == "gui_session_launch") {
            const auto ready = ensure_sap_logon(policy);
            if (ready.status != Result::Status::Success) return ready;
            const auto current = automatic_startup_ ? automatic_startup_() : policy;
            if (current.default_connection != policy.default_connection)
                return Result::fail("SAP_STARTUP_CONFIG_CHANGED", "The default SAP connection changed; retry the task.");
            if (auto denied = startup::check(current)) return *denied;
            if (startup_attempts_) {
                const auto attempt = startup_attempts_->begin_launch(policy.default_connection);
                if (attempt.status != Result::Status::Success) return attempt;
            }
            return handle_launch(args.at("name").get<std::string>(), false, false);
        }
        if (name == "gui_session_login") {
            struct RestoreSubmitGuard {
                std::function<Result(const std::string&)>& slot;
                std::function<Result(const std::string&)> previous;
                ~RestoreSubmitGuard() { slot = std::move(previous); }
            } restore{login_submit_guard_, std::move(login_submit_guard_)};
            login_submit_guard_ = [this, policy](const std::string& identity) {
                const auto current = automatic_startup_ ? automatic_startup_() : policy;
                if (current.default_connection != policy.default_connection)
                    return Result::fail("SAP_STARTUP_CONFIG_CHANGED", "The default SAP connection changed; retry the task.");
                if (auto denied = startup::check(current)) return *denied;
                return startup_attempts_ ? startup_attempts_->begin_login(identity)
                    : Result::fail("SAP_LOGIN_GUARD_UNAVAILABLE", "Automatic login retry protection is unavailable. Log in manually.");
            };
            return handle_login("", args.at("connection").get<int>(), false, "", "fail");
        }
        return Result::fail("SAP_STARTUP_UNAVAILABLE", "Unsupported session preparation operation.");
    };
    operations.authenticated = [this, &ready_identity](int id) {
        const auto facts = audit_facts_for_connection(id);
        const bool ready = !facts.system.empty() && !facts.client.empty() && !facts.user.empty();
        ready_identity = ready ? facts.system + "/" + facts.client + "/" + facts.user : std::string();
        return ready;
    };
    return startup::prepare(policy, operations);
}

Result CommandHandler::handle_attach(int timeout_seconds, std::optional<std::string> session_id)
{
    pending_owner_attach_.reset();
    if (auto missing = sap_logon_missing()) return *missing;
    try {
    if (session_id) {
        spdlog::info("Attaching to SAP GUI session {}", *session_id);
    } else {
        spdlog::info("Starting window attachment mode (timeout: {}s)", timeout_seconds);
    }
    auto result = session_id ? engine_->attach_by_session_id(*session_id)
                             : engine_->attach_by_click(timeout_seconds);

    if (result.status == Result::Status::Success) {
        spdlog::info("Successfully attached to SAP window");

        // Extract connection info from result
        std::string attached_session_id = result.data.value("session_id", "");
        std::string connection_id = result.data.value("connection_id", "");
        std::string window_title = result.data.value("window_title", "");
        std::string checked_server_key;
        audit::SapFacts checked_facts;
        auto owner_attach_unavailable = [&]() {
            // attach_by_session_id already selected the target in the engine. Drop that
            // local binding so a denied foreign session cannot appear in later audit facts.
            // disconnect() here does not close the SAP GUI window.
            if (auto* com = engine_->scripting())
                (void)engine_->disconnect();
            result.status = Result::Status::Error;
            result.data = json::object();
            result.error = {{"code", "OWNER_SESSION_UNAVAILABLE"}, {"message", "the requested SAP session is unavailable"}};
            return result;
        };

        // The MCP endpoint's owner rule must run before create_or_update_connection.
        // The later dispatcher postcheck conditionally removes this generation if it changes.
        if (!attach_owner_identities_.empty()) {
            auto* com = engine_->scripting();
            checked_server_key = com ? engine_->current_server_session_key() : std::string();
            const audit::SapFacts facts = com && !attached_session_id.empty() && !checked_server_key.empty()
                ? com->peek_session_facts(attached_session_id, checked_server_key) : audit::SapFacts{};
            const std::string identity = sap_identity(facts);
            const bool allowed = !facts.system.empty() && !facts.client.empty() && !facts.user.empty() &&
                (!session_id || *session_id == attached_session_id) &&
                identity_listed(attach_owner_identities_, identity);
            if (!allowed) return owner_attach_unavailable();
        }

        // Get connection metadata if available
        auto app_info = engine_->get_application_info();
        std::string description = "";
        std::string connection_string = "";

        if (app_info.contains("connections") && app_info["connections"].is_array()) {
            for (const auto& candidate : app_info["connections"]) {
                if (candidate.value("id", "") == connection_id) {
                    description = candidate.value("description", "");
                    connection_string = candidate.value("connection_string", "");
                    break;
                }
            }
        }

        if (!attach_owner_identities_.empty()) {
            auto* com = engine_->scripting();
            checked_facts = com && engine_->current_server_session_key() == checked_server_key
                ? com->peek_session_facts(attached_session_id, checked_server_key) : audit::SapFacts{};
            const std::string identity = sap_identity(checked_facts);
            if (checked_facts.system.empty() || checked_facts.client.empty() || checked_facts.user.empty() ||
                !identity_listed(attach_owner_identities_, identity))
                return owner_attach_unavailable();
            bool token_allowed = false;
            try { token_allowed = attach_target_guard_ && attach_target_guard_(checked_facts, description); }
            catch (...) {}
            if (!token_allowed) return owner_attach_unavailable();
        }

        // The SAP identity the connection belongs to: a stale default connection is re-attached later only to a
        // session of the same system, client and user (mcp dispatcher, auto_attach).
        const audit::SapFacts attached_facts = attach_owner_identities_.empty() ? audit_facts() : checked_facts;
        const ConnectionIdentity identity{attached_facts.system, attached_facts.client, attached_facts.user};

        // Create or update connection file
        Connection conn = conn_mgr_->create_or_update_connection(
            attached_session_id,
            connection_id,
            description,
            connection_string,
            window_title,
            attach_owner_identities_.empty() ? engine_->current_server_session_key() : checked_server_key,
            identity
        );
        if (!attach_owner_identities_.empty()) pending_owner_attach_ = conn;
        notify_connection_changed(conn.id);

        result.data["connection_file_id"] = conn.id;
        result.data["connection_file"] = conn.get_file_path();
        result.data["pruned_stale"] = attach_owner_identities_.empty()
            ? conn_mgr_->prune_other_entries_for_path(conn, engine_->current_server_session_key())
            : 0;  // do not prune other users' entries during an owner-mode attach race
        result.data["message"] = fmt::format("Attached to SAP GUI session (connection: {})", conn.id);
        {
            const json clock = sap::server_time_fields();
            for (const auto& [key, value] : clock.items()) result.data[key] = value;
            result.data["server_time_summary"] = sap::server_time_summary(clock);
        }

        spdlog::info("Created/updated connection file: {}", conn.get_file_path());
    } else {
        result.error["suggestions"] = session_id
            ? json::array({"Run 'fairyfly session list' to find an accessible exact session ID"})
            : json::array({
                "Ensure you clicked on an active SAP transaction window (not just SAP Logon)",
                "The window must contain an active SAP session with a transaction loaded",
                "Try running 'fairyfly doctor' to check SAP GUI status"
            });
    }

    return result;
    } catch (...) {
        if (!attach_owner_identities_.empty()) {
            if (pending_owner_attach_) {
                try { (void)finalize_owner_attach(false); }
                catch (...) { try { (void)engine_->disconnect(); } catch (...) {} }
            } else {
                try { (void)engine_->disconnect(); } catch (...) {}
            }
        }
        throw;
    }
}

Result compose_launch_login_result(Result launch, const Result& login)
{
    if (login.status == Result::Status::Success) {
        json info = {{"transaction", login.data.value("transaction", "")},
                     {"credential_source", login.data.value("credential_source", "")}};
        if (login.data.contains("warnings")) info["warnings"] = login.data["warnings"];
        if (login.data.contains("multiple_logon")) info["multiple_logon"] = login.data["multiple_logon"];
        launch.data["login"] = std::move(info);
        return launch;
    }
    Result failed = login;
    if (!failed.error.is_object()) failed.error = json::object();
    if (!failed.error.contains("connection_open")) failed.error["connection_open"] = true;
    failed.error["launch"] = launch.data;
    return failed;
}

Result CommandHandler::handle_launch(const std::string& connection_name, bool allow_sapshcut,
                                     bool login, const std::string& credential_name,
                                     const std::string& multiple_logon)
{
    pending_owner_launch_.reset();
    spdlog::info("Launching SAP connection: {}", connection_name);
    const bool adopting = !startup_adoption_session_.empty();
    if (adopting && (attach_owner_identities_.empty() || !launch_target_guard_))
        return Result::fail("SAP_STARTUP_UNAVAILABLE", "Existing-window startup requires a verified owner guard.");
    auto result = adopting ? engine_->attach_by_session_id(startup_adoption_session_)
                           : engine_->launch_connection(connection_name, allow_sapshcut);

    if (result.status == Result::Status::Success) {
        spdlog::info("Successfully {} SAP connection: {}", adopting ? "selected existing" : "launched", connection_name);

        // Extract connection info from result
        std::string session_id = result.data.value("session_id", "");
        std::string connection_id = result.data.value("connection_id", "");

        // Owner-mode HTTP launches may open a prelogin window with no SAP user yet.
        // Check the exact new live window before writing any saved connection.
        auto owner_launch_unavailable = [&]() {
            if (auto* com = engine_->scripting())
                (void)engine_->disconnect();  // detach Fairyfly; leave the SAP window for operator inspection
            result.status = Result::Status::Error;
            result.data = json::object();
            result.diagnostics = json::object();
            result.error = {{"code", "OWNER_SESSION_UNAVAILABLE"},
                            {"message", "the requested SAP connection is unavailable"}};
            return result;
        };
        if (adopting && session_id != startup_adoption_session_) return owner_launch_unavailable();
        std::string checked_server_key;
        std::string checked_description;
        if (!attach_owner_identities_.empty()) {
            auto* com = engine_->scripting();
            checked_server_key = com ? engine_->current_server_session_key() : std::string();
            const auto selected = com ? com->unchecked_session() : nullptr;
            bool selected_matches = false;
            try { selected_matches = selected && selected->is_alive() && selected->get_id() == session_id; }
            catch (...) {}
            const audit::SapFacts live = com && selected_matches
                ? com->peek_session_facts(session_id, checked_server_key) : audit::SapFacts{};
            checked_description = com ? com->peek_session_connection_description(session_id) : std::string();
            bool allowed = false;
            try {
                allowed = !session_id.empty() && !connection_id.empty() && !live.system.empty() &&
                    sap::ConnectionLauncher::matches_connection_name(connection_name, checked_description) &&
                    launch_target_guard_ && launch_target_guard_(live, checked_description);
            } catch (...) {}
            if (!allowed) return owner_launch_unavailable();
        }

        // Get connection metadata
        std::string description = connection_name;
        std::string connection_string = "";
        if (!attach_owner_identities_.empty()) {
            description = checked_description;
        } else {
            auto app_info = engine_->get_application_info();
            if (app_info.contains("connections") && app_info["connections"].is_array()) {
                for (const auto& candidate : app_info["connections"]) {
                    if (candidate.value("id", "") == connection_id) {
                        description = candidate.value("description", connection_name);
                        connection_string = candidate.value("connection_string", "");
                        break;
                    }
                }
            }
        }

        // Create or update connection file
        // Adoption updates the existing saved receipt for this exact path;
        // opening a new owner window still always creates a fresh receipt.
        Connection conn = (attach_owner_identities_.empty() || adopting) ? conn_mgr_->create_or_update_connection(
            session_id,
            connection_id,
            description,
            connection_string,
            "",  // No window title for launch
            attach_owner_identities_.empty() ? engine_->current_server_session_key() : checked_server_key
        ) : conn_mgr_->create_new_connection(
            session_id, connection_id, description, connection_string, "", checked_server_key);
        if (!attach_owner_identities_.empty()) pending_owner_launch_ = conn;
        notify_connection_changed(conn.id);

        result.data["connection_file_id"] = conn.id;
        result.data["connection_file"] = conn.get_file_path();
        result.data["message"] = fmt::format("{} SAP connection '{}' (connection: {})",
            adopting ? "Reused" : "Launched", connection_name, conn.id);
        if (adopting) result.data["adopted_existing_session"] = true;

        spdlog::info("Created/updated connection file: {}", conn.get_file_path());

        // --login: authenticate through the scripting API (never a sapshcut command line),
        // also after the --allow-sapshcut fallback. Allowed under --read-only on purpose:
        // logging on is authentication, not a change of business state. On failure the
        // connection stays open and the launch data is returned with the login error.
        if (login) {
            Result login_result;
            try { login_result = handle_login("", conn.id, false, credential_name, multiple_logon); }
            catch (const std::exception& e) {
                spdlog::error("SAP login after launch failed unexpectedly: {}", e.what());
                login_result.set_error("OUTCOME_UNKNOWN", "SAP login outcome is unknown; inspect the launched session before retrying");
            } catch (...) {
                spdlog::error("SAP login after launch failed unexpectedly");
                login_result.set_error("OUTCOME_UNKNOWN", "SAP login outcome is unknown; inspect the launched session before retrying");
            }
            return compose_launch_login_result(std::move(result), login_result);
        }
    }

    return result;
}

bool CommandHandler::finalize_owner_attach(bool accepted) {
    if (!pending_owner_attach_) return false;
    const Connection written = *pending_owner_attach_;
    pending_owner_attach_.reset();
    if (accepted) {
        bool unchanged = false;
        try { unchanged = conn_mgr_->matches_connection_generation(written); } catch (...) {}
        if (unchanged) return true;
        try { (void)engine_->disconnect(); } catch (...) {}
        return false;
    }
    // The postcheck withheld this attach. The old cache generation, if any,
    // was replaced by the attach; deleting only our generation is safer than
    // leaving a session that failed verification addressable by its saved ID.
    try { (void)engine_->disconnect(); }
    catch (const std::exception& e) { spdlog::error("owner attach detach failed: {}", e.what()); }
    catch (...) { spdlog::error("owner attach detach failed"); }
    const bool removed = conn_mgr_->delete_connection_if_unchanged(written);
    if (removed) notify_connection_changed(written.id);
    return removed;
}

bool CommandHandler::rollback_owner_launch(int connection_id) {
    if (!pending_owner_launch_ || pending_owner_launch_->id != connection_id) return false;
    const Connection written = *pending_owner_launch_;
    pending_owner_launch_.reset();
    // The launch may have selected a window that failed the owner's postcheck.
    // Drop the tray's COM binding even if the conditional cache delete fails.
    try { (void)engine_->disconnect(); }
    catch (const std::exception& e) { spdlog::error("owner launch detach failed: {}", e.what()); }
    catch (...) { spdlog::error("owner launch detach failed"); }
    const bool removed = conn_mgr_->delete_connection_if_unchanged(written);
    if (removed) notify_connection_changed(connection_id);
    return removed;
}

/// session login under an owner guard: the selected session is still the one saved, unambiguous, and the guard admits
/// the logon of `credentials` on it. true without a guard.
bool CommandHandler::owner_login_permitted(const Connection& selected, const LoginCredentials& credentials) {
    if (!login_target_guard_) return true;
    const audit::SapFacts live = audit_facts_for_connection(selected.id);
    const std::string expected_identity = selected.session_id + "|" +
        selected.server_session_key + "|" + selected.cache_generation;
    const std::string learned_identity = selected.session_id + "|" +
        engine_->current_server_session_key() + "|" + selected.cache_generation;
    const bool identity_matches = live.session_identity == expected_identity ||
        (selected.server_session_key.empty() &&
         !engine_->current_server_session_key().empty() &&
         live.session_identity == learned_identity);
    const auto target = peek_session_target("", "", selected.id);
    audit::SapFacts anticipated = live;
    anticipated.client = credentials.client;
    anticipated.user = credentials.username;
    bool allowed = false;
    try {
        allowed = live.connection_id == selected.id && identity_matches &&
            !live.system.empty() &&
            (live.user.empty() || sap_user_matches(live.user, credentials.username)) &&
            (live.client.empty() || live.client == credentials.client ||
             (live.user.empty() && live.client == "000" && live.transaction == "S000")) &&
            !target.ambiguous &&
            !target.connection_name.empty() &&
            login_target_guard_(anticipated, target.connection_name);
    } catch (...) {}
    return allowed;
}

/// The owner refusal of a logon; a password already typed is cleared first (a revocation can arrive after it).
Result CommandHandler::refuse_owner_login(Result result, bool password_typed) {
    if (password_typed) {
        try { engine_->fill_field(ElementId("@active/usr/pwdRSYST-BCODE"), ""); } catch (...) {}
    }
    if (login_guard_redacts_errors_)
        result.set_error("OWNER_SESSION_UNAVAILABLE", "the requested SAP logon is unavailable");
    else
        result.set_error("SESSION_TARGET_CHANGED", "The local credentials do not match the saved SAP target. Correct the local credentials or log in manually, then retry.");
    return result;
}

void CommandHandler::notify_connection_changed(int connection_id) {
    if (!connection_changed_hook_) return;
    try { connection_changed_hook_(connection_id); }
    catch (const std::exception& e) { spdlog::error("saved connection notification failed: {}", e.what()); }
    catch (...) { spdlog::error("saved connection notification failed"); }
}

/// session login: answer SAP's multiple-logon dialog (wnd[1]) when it is open, as --multiple-logon says. A value
/// means the logon ends here with that result; otherwise `info` may carry the annotation for the success.
std::optional<Result> CommandHandler::answer_multiple_logon_dialog(const sap::ComGuiSessionPtr& session,
                                                                   const Connection& selected,
                                                                   const LoginCredentials& credentials,
                                                                   const std::string& multiple_logon, Result& result,
                                                                   json& info) {
    const auto dialog_prefix = selected.session_id + "/wnd[1]/";
    const auto dialog_element_exists = [&](const std::string& suffix) {
        return sap::find_element_if_present(session, dialog_prefix + suffix) != nullptr;
    };
    const bool multiple_logon_dialog = dialog_element_exists("usr/radMULTI_LOGON_OPT2") ||
                                       dialog_element_exists("usr/txtMULTI_LOGON_TEXT");
    if (multiple_logon_dialog) {
        const auto plan = plan_multiple_logon(multiple_logon, true, read_only_);
        using Action = MultipleLogonPlan::Action;
        if (plan.action == Action::Refuse) {
            result.set_error(plan.error_code.value_or("INVALID_ARGUMENT"), "--multiple-logon end is refused under --read-only");
            return result;
        }
        if (plan.action == Action::Fail) {
            const auto read_text = [&](const std::string& suffix) {
                try {
                    return session->find_element_by_id(dialog_prefix + suffix)->get_text();
                } catch (const std::exception&) {
                    return std::string();
                }
            };
            result.status = Result::Status::Error;
            result.error = make_multiple_logon_fail_error(read_text("usr/txtMULTI_LOGON_TEXT"),
                                                          read_text("usr/txtMULTI_LOGON_TEXT2"));
            result.error["transaction"] = session->get_transaction_code();
            result.error["password_change_detected"] = false;
            return result;
        }
        if (plan.action == Action::Select) {
            if (!owner_login_permitted(selected, credentials)) return refuse_owner_login(result, true);
            result = engine_->click_element(ElementId("@active/" + plan.radio_suffix));
            if (result.status != Result::Status::Success) return result;
            if (!owner_login_permitted(selected, credentials)) return refuse_owner_login(result, true);
            result = engine_->click_element(ElementId("@active/tbar[0]/btn[0]"));
            if (result.status != Result::Status::Success) return result;
            if (plan.choice == "terminate") {
                result = {};
                result.status = Result::Status::Error;
                result.error = {{"code", "MULTIPLE_LOGON_TERMINATED"},
                                {"message", "The user is already logged on; this logon was terminated as requested "
                                            "(--multiple-logon terminate). SAP closed the session."},
                                {"connection_open", false}};
                return result;
            }
            info = make_multiple_logon_annotation(plan.choice);
        }
    }
    return std::nullopt;
}

/// session login under an owner guard: after SAP authenticated the user, the session must still be the owner's and
/// keep its saved identity; a session key learned now is saved. false: `result` holds the OUTCOME_UNKNOWN error.
bool CommandHandler::confirm_owner_logon(Result& result, const Connection& selected,
                                         const LoginCredentials& credentials) {
    const audit::SapFacts authenticated = audit_facts_for_connection(selected.id);
    if (authenticated.system.empty() || authenticated.client != credentials.client ||
        !sap_user_matches(authenticated.user, credentials.username) || !owner_login_permitted(selected, credentials)) {
        result.set_error("OUTCOME_UNKNOWN", "SAP logon may have completed but its owner cannot be verified; inspect or attach before retry");
        return false;
    }
    const std::string key = engine_->current_server_session_key();
    if (key.empty() || (!selected.server_session_key.empty() &&
                        selected.server_session_key != key)) {
        result.set_error("OUTCOME_UNKNOWN", "SAP logon completed but its saved session identity changed; attach it again");
        return false;
    }
    if (selected.server_session_key.empty()) {
        try {
            const Connection updated = conn_mgr_->set_session_key(selected, key);
            if (pending_owner_launch_ && pending_owner_launch_->id == selected.id &&
                pending_owner_launch_->cache_generation == selected.cache_generation)
                pending_owner_launch_ = updated;
        }
        catch (...) {
            result.set_error("OUTCOME_UNKNOWN", "SAP logon completed but its saved session could not be updated");
            return false;
        }
        notify_connection_changed(selected.id);
    }
    return true;
}

Result CommandHandler::handle_login(const std::string& credentials_file,
                                    std::optional<int> connection_id, bool from_stdin,
                                    const std::string& credential_name,
                                    const std::string& multiple_logon)
{
    Result result;

    // Refuse before touching SAP: unknown values, and `end` (ends the user's other logons)
    // under --read-only.
    if (const auto early = plan_multiple_logon(multiple_logon, true, read_only_); early.error_code) {
        result.status = Result::Status::Error;
        result.error = {{"code", *early.error_code},
                        {"message", *early.error_code == "READ_ONLY_REFUSED"
                            ? "--multiple-logon end ends the user's other logons and is refused under --read-only"
                            : "--multiple-logon must be one of fail, keep, end, terminate"},
                        {"rule", "login:multiple-logon-end"}};
        return result;
    }

    auto selected = resolve_and_validate_connection(connection_id, !login_target_guard_);
    if (selected.status != ResultT<Connection>::Status::Success) {
        return result_from_error(selected);
    }

    cred::LoginSource source;
    if (!credentials_file.empty()) source.credentials_file = credentials_file;
    source.from_stdin = from_stdin;
    if (!credential_name.empty()) source.credential_name = credential_name;
    auto resolved = cred::resolve_login_credentials(
        source, selected.value.connection_description, credential_store(), std::cin,
        [](const std::string& path) -> std::unique_ptr<std::istream> {
            auto file = std::make_unique<std::ifstream>(path, std::ios::binary);
            if (!*file) return nullptr;
            return file;
        });
    if (resolved.status != ResultT<cred::ResolvedLogin>::Status::Success) {
        spdlog::warn("SAP login refused before filling the logon screen: {}", resolved.error.value("code", ""));
        result.status = Result::Status::Error;
        result.error = login_target_guard_ && login_guard_redacts_errors_
            ? json{{"code", "OWNER_SESSION_UNAVAILABLE"},
                   {"message", "the requested SAP logon is unavailable"}}
            : resolved.error;
        return result;
    }
    LoginCredentials credentials = std::move(resolved.value.credentials);
    // Scrub the plaintext secrets on every exit path.
    struct CredentialScrubber {
        LoginCredentials& credentials;
        ~CredentialScrubber() { cred::scrub_login_credentials(credentials); }
    } scrubber{credentials};
    for (const auto& warning : resolved.value.warnings) spdlog::warn("{}", warning);
    // Every source must name the client: filling an empty one blanks the screen's client field.
    if (!valid_sap_user(credentials.username) || !valid_sap_client(credentials.client)) {
        spdlog::warn("SAP login refused before filling the logon screen: CREDENTIALS_INCOMPLETE");
        result.status = Result::Status::Error;
        result.error = login_target_guard_ && login_guard_redacts_errors_
            ? json{{"code", "OWNER_SESSION_UNAVAILABLE"}, {"message", "the requested SAP logon is unavailable"}}
            : json{{"code", "CREDENTIALS_INCOMPLETE"},
                   {"message", "The login credentials have no SAP user or three-digit client"},
                   {"connection", cred::trim_connection_name(credentials.connection.empty()
                                                                 ? selected.value.connection_description
                                                                 : credentials.connection)},
                   {"suggestions", json::array({"fairyfly credentials set <CONNECTION> --user <USER> --client <CLIENT>"})}};
        return result;
    }

    const auto owner_login_allowed = [&] { return owner_login_permitted(selected.value, credentials); };
    bool password_typed = false;
    const auto deny_owner_login = [&] { return refuse_owner_login(result, password_typed); };
    if (login_target_guard_) {
        const audit::SapFacts live = audit_facts_for_connection(selected.value.id);
        if (!live.user.empty() || !owner_login_allowed()) {
            return deny_owner_login();
        }
    }

    auto* com_engine = engine_->scripting();
    if (!com_engine || !com_engine->unchecked_session()) {
        result.set_error("ENGINE_TYPE_MISMATCH", "SAP GUI logon requires the COM automation engine");
        return result;
    }
    const auto session = com_engine->unchecked_session();
    const auto password_path = selected.value.session_id + "/wnd[0]/usr/pwdRSYST-BCODE";
    const auto snapshot = [&]() {
        json screen = {{"transaction", session->get_transaction_code()}, {"elements", json::array()}};
        if (sap::find_element_if_present(session, password_path)) screen["elements"].push_back({{"id", password_path}});
        return screen;
    };
    if (!is_sap_logon_screen(snapshot())) {
        result.set_error("NOT_LOGON_SCREEN", "Selected session is not on the SAP logon screen");
        return result;
    }

    for (const auto& field : {
             std::pair{"@active/usr/txtRSYST-MANDT", credentials.client},
             std::pair{"@active/usr/txtRSYST-BNAME", credentials.username},
             std::pair{"@active/usr/txtRSYST-LANGU", credentials.language},
             std::pair{"@active/usr/pwdRSYST-BCODE", credentials.password}}) {
        result = engine_->fill_field(ElementId(field.first), field.second);
        if (result.status != Result::Status::Success) {
            engine_->fill_field(ElementId("@active/usr/pwdRSYST-BCODE"), "");
            return result;
        }
    }
    password_typed = true;

    if (!owner_login_allowed()) return deny_owner_login();
    if (login_submit_guard_) {
        Result permission;
        try {
            const auto live = audit_facts_for_connection(selected.value.id);
            permission = login_submit_guard_(live.system + "/" + credentials.client + "/" + credentials.username);
        }
        catch (...) { permission = Result::fail("SAP_LOGIN_GUARD_UNAVAILABLE", "Automatic login retry protection failed. Log in manually."); }
        if (permission.status != Result::Status::Success) {
            spdlog::warn("Automatic SAP login refused before submission: {}", permission.error.value("code", ""));
            engine_->fill_field(ElementId("@active/usr/pwdRSYST-BCODE"), "");
            return permission;
        }
    }
    result = engine_->click_element(ElementId("@active/tbar[0]/btn[0]"));
    if (result.status != Result::Status::Success) {
        engine_->fill_field(ElementId("@active/usr/pwdRSYST-BCODE"), "");
        return result;
    }
    notify_connection_changed(selected.value.id);

    // Multiple-logon dialog (user already logged on): handled before the password change check.
    json multiple_logon_info;
    if (auto ended = answer_multiple_logon_dialog(session, selected.value, credentials, multiple_logon, result,
                                                  multiple_logon_info))
        return *ended;

    const auto new_password_path = selected.value.session_id + "/wnd[1]/usr/pwdRSYST-NCODE";
    const bool password_change_required = sap::find_element_if_present(session, new_password_path) != nullptr;
    if (password_change_required) {
        if (credentials.new_password.empty()) {
            result.set_error("PASSWORD_CHANGE_REQUIRED", "SAP requires a new password; provide New Password in the credential input");
            return result;
        }
        for (const auto* field : {"@active/usr/pwdRSYST-NCODE", "@active/usr/pwdRSYST-NCOD2"}) {
            result = engine_->fill_field(ElementId(field), credentials.new_password);
            if (result.status != Result::Status::Success) return result;
        }
        if (!owner_login_allowed()) return deny_owner_login();
        result = engine_->click_element(ElementId("@active/tbar[0]/btn[0]"));
        if (result.status != Result::Status::Success) return result;
    }

    std::string authenticated_user = session->get_user();
    for (int attempt = 0; attempt < 10 &&
         !sap_user_matches(authenticated_user, credentials.username); ++attempt) {
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        authenticated_user = session->get_user();
    }
    if (!sap_user_matches(authenticated_user, credentials.username)) {
        engine_->fill_field(ElementId("@active/usr/pwdRSYST-BCODE"), "");
        result.status = Result::Status::Error;
        result.error = {{"code", "LOGON_NOT_COMPLETED"},
                        {"message", "SAP did not authenticate the requested user"},
                        {"transaction", session->get_transaction_code()},
                        {"password_change_detected", password_change_required}};
        return result;
    }

    if (login_target_guard_ && !confirm_owner_logon(result, selected.value, credentials)) return result;

    result = {};
    result.status = Result::Status::Success;
    result.data = {{"connection_id", selected.value.id},
                   {"session_id", selected.value.session_id},
                   {"transaction", session->get_transaction_code()},
                   {"message", "SAP GUI logon completed"},
                   {"credential_source", resolved.value.source}};
    if (!resolved.value.warnings.empty()) result.data["warnings"] = resolved.value.warnings;
    if (!multiple_logon_info.is_null()) result.data["multiple_logon"] = multiple_logon_info;
    return result;
}

Result CommandHandler::handle_disconnect(std::optional<int> connection_id, bool close_session)
{
    Result result;

    // Resolve which connection to disconnect
    if (!connection_id.has_value()) {
        // No explicit ID - drop confirmed-dead entries, then check for a single one
        prune_dead_entries();
        auto connections = conn_mgr_->list_connections();

        if (connections.empty()) {
            result.set_error("NO_CONNECTIONS", "No connection files found");
            return result;
        }

        if (connections.size() > 1) {
            result.set_error("MULTIPLE_CONNECTIONS", fmt::format("Found {} connections, specify which one to disconnect", connections.size()), json::array({
                "Use --connection <id> to specify which connection to disconnect",
                "Run 'fairyfly connection list' to see all connections"
            }));
            return result;
        }

        connection_id = connections[0].id;
    }

    // Load the connection
    auto conn = conn_mgr_->load_connection(connection_id.value());
    if (!conn.has_value()) {
        result.set_error("CONNECTION_NOT_FOUND", fmt::format("Connection {} not found", connection_id.value()));
        return result;
    }

    if (close_session || !expected_mcp_session_.empty()) {
        auto selected = resolve_and_validate_connection(connection_id);
        if (selected.status != ResultT<Connection>::Status::Success) {
            return result_from_error(selected);
        }
        if (close_session) {
            auto closed = engine_->close_current_session();
            if (closed.status != Result::Status::Success) {
                return closed;
            }
        }
        conn = selected.value;
    }

    // A replacement cache entry must survive even if the close action completed.
    bool deleted = conn_mgr_->delete_connection_if_unchanged(*conn);

    result.status = Result::Status::Success;
    result.data["connection_id"] = connection_id.value();
    result.data["session_id"] = conn.value().session_id;
    result.data["file_deleted"] = deleted;
    result.data["session_closed"] = close_session;
    result.data["message"] = deleted
        ? (close_session
            ? fmt::format("Closed SAP GUI session and removed saved connection {}", connection_id.value())
            : fmt::format("Removed saved connection {}; SAP GUI session remains open", connection_id.value()))
        : (close_session
            ? fmt::format("Closed SAP GUI session; saved connection {} changed and was retained", connection_id.value())
            : fmt::format("Saved connection {} changed and was retained; SAP GUI session remains open", connection_id.value()));

    spdlog::info("Disconnected connection {} (saved file removed: {})", connection_id.value(), deleted);

    return result;
}

Result CommandHandler::handle_connections_list(bool cleanup, bool validate)
{
    Result result;

    auto connections = conn_mgr_->list_connections();

    if (cleanup) {
        // Cleanup invalid connections
        int deleted = conn_mgr_->cleanup_invalid_connections(
            [this](const Connection& conn) {
                return engine_->validate_session_for_cleanup(conn.session_id, conn.server_session_key);
            }
        );

        result.data["cleaned_up"] = deleted;
        spdlog::info("Cleaned up {} invalid connection(s)", deleted);

        // Reload connections after cleanup
        connections = conn_mgr_->list_connections();
    }

    // Build connection list with validation status
    json conn_list = json::array();
    for (const auto& conn : connections) {
        bool valid = validate && engine_->validate_session(conn.session_id, conn.server_session_key);

        conn_list.push_back({
            {"id", conn.id},
            {"file", conn.get_file_path()},
            {"session_id", conn.session_id},
            {"connection_id", conn.connection_id},
            {"description", conn.connection_description},
            {"connection_string", conn.connection_string},
            {"window_title", conn.window_title},
            {"created_at", conn.created_at},
            {"last_validated", conn.last_validated},
            {"server_session_key", conn.server_session_key},
            {"cache_generation", conn.cache_generation},
            {"valid", valid}
        });
    }

    result.status = Result::Status::Success;
    result.data["connections"] = conn_list;
    result.data["count"] = connections.size();

    return result;
}

Result CommandHandler::handle_transaction(const std::string& tcode, std::optional<int> connection_id)
{
    // Resolve and validate connection
    auto conn_result = resolve_and_validate_connection(connection_id);
    if (conn_result.status != ResultT<Connection>::Status::Success) {
        return result_from_error(conn_result);
    }
    if (auto blocked = action_preconditions("", false)) return *blocked;

    spdlog::info("Executing transaction: {} on connection {}", tcode, conn_result.value.id);

    auto result = engine_->execute_transaction(tcode);

    // Nothing happened: SAP GUI may show only now, when the call tried to reach the server, that the session's
    // connection is gone (its box "auto logout", "connection to partner broken"). Say that instead.
    if (result.status != Result::Status::Success && result.error.is_object() &&
        result.error.value("code", std::string()) == "TRANSACTION_NOT_STARTED" &&
        result.error.value("screen_changed", true) == false) {
        if (auto blocked = action_preconditions("", false)) {
            const std::string code = blocked->error.value("code", std::string());
            if (code == "SAP_CONNECTION_BROKEN") {
                blocked->error["replaces"] = "TRANSACTION_NOT_STARTED";
                blocked->error["tcode"] = tcode;
                blocked->duration = result.duration;
                return *blocked;
            }
            if (!code.empty()) {
                // the same shape as session list's blocked_by, and what the person can do about it
                result.error["blocked_by"] = {{"code", code},
                                              {"dialog", blocked->error.value("dialog", json::object()).value("title", std::string())}};
                if (blocked->error.contains("suggestions") && blocked->error["suggestions"].is_array()) {
                    if (!result.error.contains("suggestions") || !result.error["suggestions"].is_array())
                        result.error["suggestions"] = json::array();
                    for (const auto& hint : blocked->error["suggestions"]) result.error["suggestions"].push_back(hint);
                }
            }
        }
    }

    if (result.status == Result::Status::Success) {
        result.data["transaction"] = tcode;
        result.data["connection_id"] = conn_result.value.id;
    }

    return confirm_session_after_action(conn_result.value, result);
}

/// element click --node-key: select, expand, collapse, double-click or a context-menu item of a tree node.
namespace {
/// What a person would notice after an action on a tree node (tree_navigation.h nothing_changed).
sap::ActionFingerprint action_fingerprint(const std::shared_ptr<sap::ComGuiSession>& session_ptr,
                                          sap::ComGuiElement& tree, const std::string& node_key) {
    const sap::ComGuiSession& session = *session_ptr;
    sap::ActionFingerprint print;
    try {
        if (IDispatchPtr info = session.get_dispatch_property(L"Info")) {
            sap::SapGuiObject facts(info);
            try { print.round_trips = facts.get_int_property(L"RoundTrips"); } catch (...) {}
            try { print.flushes = facts.get_int_property(L"Flushes"); } catch (...) {}
        }
    } catch (...) {}
    try { print.program = session.get_program(); } catch (...) {}
    try { print.screen_number = session.get_screen_number(); } catch (...) {}
    try { if (auto window = session.get_active_window()) print.title = window->get_title(); } catch (...) {}
    try { print.status_text = sap::read_action_status(session_ptr).text; } catch (...) {}
    print.expanded = as_tree(tree).is_folder_expanded(node_key);
    return print;
}

/// A tree of the session for resolve_tree_path: found again for every step, because ExpandNode makes a round trip
/// after which the old control object may be stale.
class SessionTreeSource : public sap::TreeSource {
public:
    SessionTreeSource(std::shared_ptr<sap::ComGuiSession> session, std::string path)
        : session_(std::move(session)), path_(std::move(path)) {}

    std::vector<sap::TreeChild> children(const std::string& parent) override {
        std::vector<sap::TreeChild> out;
        auto tree = session_->find_element_by_id(path_);
        if (!tree) throw sap::ComException("Element not found: " + path_);
        std::vector<std::string> keys;
        if (parent.empty()) {
            const auto all = as_tree(*tree).get_all_node_keys();
            for (size_t i = 0; i < all.size() && i < kMaxTopScan; ++i)
                if (as_tree(*tree).get_parent(all[i]).empty()) keys.push_back(all[i]);
        } else {
            keys = as_tree(*tree).get_sub_node_keys(parent);
        }
        sap::TreeNodeTexts texts(*tree);
        for (const auto& key : keys) {
            std::string text;
            try { text = texts.text(key); } catch (const std::exception&) {}
            out.push_back({key, text});
        }
        return out;
    }

    void expand(const std::string& key) override {
        auto tree = session_->find_element_by_id(path_);
        if (!tree) throw sap::ComException("Element not found: " + path_);
        const auto open = as_tree(*tree).is_folder_expanded(key);
        if (open && *open) return;   // already open: no round trip
        try {
            as_tree(*tree).expand_node(key);
        } catch (const std::exception& e) {
            spdlog::debug("tree path: expand {} failed (a leaf?): {}", key, e.what());
            return;
        }
        session_->wait_for_completion(500);
    }

private:
    static constexpr size_t kMaxTopScan = 5000;
    std::shared_ptr<sap::ComGuiSession> session_;
    std::string path_;
};
} // namespace

Result CommandHandler::resolve_tree_path_key(const std::string& element_id, const std::string& tree_path)
{
    auto* com_engine = engine_->scripting();
    if (!com_engine) return Result::fail("ENGINE_TYPE_MISMATCH", "Tree paths require the COM automation engine");
    auto session = com_engine->unchecked_session();
    if (!session) return Result::fail("NO_SESSION", "No active session");
    const std::string full_path = expand_active(ElementId(element_id).path);
    try {
        SessionTreeSource source(session, full_path);
        const auto walked = sap::resolve_tree_path(source, sap::split_tree_path(tree_path));
        if (!walked.error_code.empty()) {
            Result result = Result::fail(walked.error_code, walked.message);
            result.error["tree_path"] = tree_path;
            result.error["segment"] = walked.failed_segment;
            result.error["candidates"] = walked.candidates;
            result.error["walked_keys"] = walked.walked;
            result.error["suggestions"] = json::array(
                {"Use one of the candidates' texts for that segment",
                 fmt::format("List the nodes: fairyfly element get {} --list-nodes", element_id)});
            return result;
        }
        return Result::ok({{"node_key", walked.key}, {"tree_path", tree_path}, {"walked_keys", walked.walked}});
    } catch (const std::exception& e) {
        return Result::fail("TREE_ACTION_FAILED", fmt::format("Tree path '{}' failed: {}", tree_path, e.what()));
    }
}

Result CommandHandler::press_toolbar_menu(const std::string& toolbar_path, const std::string& button_id,
                                          const std::string& wanted)
{
    auto* com_engine = engine_->scripting();
    if (!com_engine) return Result::fail("ENGINE_TYPE_MISMATCH", "Toolbar menus require the COM automation engine");
    auto session = com_engine->unchecked_session();
    if (!session) return Result::fail("NO_SESSION", "No active session");
    const std::string full_path = expand_active(toolbar_path);
    try {
        auto shell = session->find_element_by_id(full_path);
        if (!shell) return Result::fail("ELEMENT_NOT_FOUND", fmt::format("Element not found: {}", full_path));
        // Only a menu button (ALV Export, Layout, Views) opens a dropdown: GuiGridView answers
        // GetToolbarButtonType, GuiToolbarControl GetButtonType. A plain button is never pressed from here.
        std::string button_type;
        for (const wchar_t* method : {L"GetToolbarButtonType", L"GetButtonType"}) {
            try {
                const _variant_t type = shell->invoke_checked("press_toolbar_menu", method, DISPATCH_METHOD,
                                                              [&] { return sap::bstr_arg(button_id); });
                if (type.vt == VT_BSTR && type.bstrVal) {
                    button_type = com::bstr_to_utf8(type.bstrVal);
                    break;
                }
            } catch (const std::exception&) {}
        }
        if (!button_type.empty() && !sap::is_menu_button_type(button_type))
            return Result::fail("TOOLBAR_BUTTON_NOT_MENU",
                                fmt::format("Toolbar button '{}' is a {}, not a menu: click it without menu_item", button_id,
                                            button_type));
        if (button_type.empty() && read_only_)   // fail closed: nothing proves the press only opens a menu
            return sap::make_read_only_refusal(full_path + "/btn_" + button_id, "GuiButton", "", "",
                                               "unclassified:button type unknown");
        shell->call(L"PressToolbarContextButton", {sap::bstr_arg(button_id)}, "PressToolbarContextButton not available",
                    "PressToolbarContextButton failed");
        session->wait_for_completion(500);
        if (auto again = session->find_element_by_id(full_path)) shell = again;
        std::vector<std::string> labels;
        if (IDispatchPtr menu = shell->get_dispatch_property(L"CurrentContextMenu")) {
            for (const auto& item : sap::collection_member_items(menu, L"Children", DISPATCH_PROPERTYGET, 200)) {
                if (item.vt != VT_DISPATCH || !item.pdispVal) continue;
                try { labels.push_back(sap::SapGuiObject(IDispatchPtr(item.pdispVal)).get_string_property(L"Text")); }
                catch (const std::exception&) {}
            }
        }
        if (labels.empty() && read_only_)   // fail closed: the entry that would run cannot be read
            return sap::make_read_only_refusal(full_path + "/btn_" + button_id, "GuiMenu", wanted, "",
                                               "unclassified:menu unreadable");
        std::string chosen = wanted;
        if (!labels.empty()) {
            const auto match = sap::match_label(labels, wanted);
            if (match.kind == sap::LabelMatchKind::None || match.kind == sap::LabelMatchKind::Ambiguous) {
                Result result = Result::fail(match.kind == sap::LabelMatchKind::None ? "MENU_ITEM_NOT_FOUND" : "MENU_ITEM_AMBIGUOUS",
                                             fmt::format("The menu of toolbar button '{}' has no single entry '{}'", button_id, wanted));
                result.error["candidates"] = match.candidates;
                return result;
            }
            chosen = labels[static_cast<size_t>(match.index)];
        }
        if (read_only_) {
            // the entry that really runs is judged, not the text that was asked for
            // judged on its own text: the button's function code proves nothing about its entries
            const auto rule = sap::matched_read_only_rule("GuiMenu", chosen, "", "", guard_context());
            if (!rule.empty()) return sap::make_read_only_refusal(full_path + "/btn_" + button_id, "GuiMenu", chosen, "", rule);
        }
        shell->call(L"SelectContextMenuItemByText", {sap::bstr_arg(chosen)}, "SelectContextMenuItemByText not available",
                    "SelectContextMenuItemByText failed");
        session->wait_for_completion(500);
        Result result = Result::ok({{"action", "toolbar_menu"}, {"element", full_path + "/btn_" + button_id},
                                    {"menu_item", chosen}});
        return result;
    } catch (const std::exception& e) {
        return Result::fail("TOOLBAR_MENU_FAILED", fmt::format("Toolbar menu '{}' of button '{}' failed: {}", wanted, button_id, e.what()));
    }
}

Result CommandHandler::select_table_control_row(const std::string& element_id, int row)
{
    auto* com_engine = engine_->scripting();
    if (!com_engine) return Result::fail("ENGINE_TYPE_MISMATCH", "Table rows require the COM automation engine");
    auto session = com_engine->unchecked_session();
    if (!session) return Result::fail("NO_SESSION", "No active session");
    const std::string full_path = expand_active(ElementId(element_id).path);
    try {
        auto table = session->find_element_by_id(full_path);
        if (!table) return Result::fail("ELEMENT_NOT_FOUND", fmt::format("Element not found: {}", full_path));
        const int row_count = table->get_int_property(L"RowCount");
        const int visible = table->get_int_property(L"VisibleRowCount");
        IDispatchPtr scrollbar = table->get_dispatch_property(L"VerticalScrollbar");
        const int position = scrollbar ? sap::SapGuiObject(scrollbar).get_int_property(L"Position") : 0;
        const auto plan = sap::table_row_plan(row, position, visible, row_count);
        if (!plan.valid)
            return Result::fail("ROW_OUT_OF_RANGE", fmt::format("Row {} is outside the table (0..{})", row, row_count - 1));
        if (plan.scroll && scrollbar) {
            sap::SapGuiObject(scrollbar).set_int_property(L"Position", plan.scroll_to);
            session->wait_for_completion(500);
            if (auto again = session->find_element_by_id(full_path)) table = again;   // scrolling makes a round trip
        }
        const _variant_t absolute = table->invoke_checked("select_table_control_row", L"GetAbsoluteRow", DISPATCH_METHOD,
                                                           [row] { return _variant_t(static_cast<long>(row)); });
        if (absolute.vt != VT_DISPATCH || !absolute.pdispVal)
            return Result::fail("TABLE_ROW_FAILED", fmt::format("GetAbsoluteRow({}) returned no row", row));
        sap::SapGuiObject(IDispatchPtr(absolute.pdispVal)).set_bool_property(L"Selected", true);
        return Result::ok({{"action", "select_table_row"}, {"element", full_path}, {"row", row},
                           {"scrolled_to", plan.scroll ? json(plan.scroll_to) : json(nullptr)}});
    } catch (const std::exception& e) {
        return Result::fail("TABLE_ROW_FAILED", fmt::format("Selecting row {} of {} failed: {}", row, full_path, e.what()));
    }
}

Result CommandHandler::click_tree_node(const ElementId& elem, const std::string& element_id, const std::string& node_key,
                                       const std::string& tree_action, const std::string& menu_item, int connection_id) {
    Result result;
    if (tree_action == "contextmenu" && menu_item.empty()) {
        result.set_error("MENU_ITEM_REQUIRED", "--menu-item is required for tree context-menu actions");
        return result;
    }
    spdlog::info("Tree operation requested: action='{}', node_key='{}'", tree_action, node_key);

    try {
        const Stopwatch timer;

        // Get the ComAutomationEngine to access session
        auto* com_engine = engine_->scripting();
        if (!com_engine) {
            result.set_error("ENGINE_TYPE_MISMATCH", "Tree operations require COM automation engine (stub mode active)");
            return result;
        }

        auto session = com_engine->unchecked_session();
        if (!session) {
            result.set_error("NO_SESSION", "No active session");
            return result;
        }

        const std::string full_path = expand_active(elem.path);

        // Find element by ID
        auto tree_elem = session->find_element_by_id(full_path);
        if (!tree_elem) {
            result.set_error("ELEMENT_NOT_FOUND", fmt::format("Element not found: {}", full_path));
            return result;
        }

        // Check if element is a tree (optional - will fail gracefully if not)
        std::string elem_type = tree_elem->get_type();
        const auto before_status = sap::read_action_status(session);

        // Execute the tree action
        if (tree_action == "select") {
            as_tree(*tree_elem).select_node(node_key);
        } else if (tree_action == "expand") {
            as_tree(*tree_elem).expand_node(node_key);
        } else if (tree_action == "collapse") {
            as_tree(*tree_elem).collapse_node(node_key);
        } else if (tree_action == "contextmenu") {
            as_tree(*tree_elem).select_node_context_item(node_key, menu_item);
        } else { // doubleclick (default)
            const auto before = action_fingerprint(session, *tree_elem, node_key);
            as_tree(*tree_elem).doubleclick_node(node_key);
            session->wait_for_completion(500);
            if (auto again = session->find_element_by_id(full_path)) tree_elem = again;
            if (sap::nothing_changed(before, action_fingerprint(session, *tree_elem, node_key))) {
                // A column tree may react only to its items (OVA2, SE80 lists): the first column with text, a link by
                // ClickLink. Under read-only that item's text is judged first (the node text judged above may be empty).
                const auto columns = as_tree(*tree_elem).get_tree_column_names();
                const auto texts = as_tree(*tree_elem).item_texts(node_key, columns, false);
                const auto item = sap::fallback_item_column(columns, texts);
                std::string refused;
                if (!item.empty() && read_only_) {
                    // the item is clicked like a hotspot: its own text has to prove it safe
                    std::string item_text;
                    for (size_t i = 0; i < columns.size() && i < texts.size(); ++i)
                        if (columns[i] == item) item_text = texts[i];
                    refused = sap::matched_read_only_rule("GuiLabelHotspot", item_text, "", full_path, guard_context());
                    if (!refused.empty()) {
                        result.data["fallback_refused"] = refused;   // the double-click ran; its retry does not
                        result.data["fallback_item"] = item;
                    }
                }
                if (!item.empty() && refused.empty()) {
                    if (as_tree(*tree_elem).get_item_type(node_key, item) == sap::kTreeItemLink) {
                        as_tree(*tree_elem).click_link(node_key, item);
                        result.data["fallback"] = "click_link";
                    } else {
                        as_tree(*tree_elem).double_click_item(node_key, item);
                        result.data["fallback"] = "double_click_item";
                    }
                    result.data["fallback_item"] = item;
                }
            }
        }
        session->wait_for_completion(500);
        const auto after_status = sap::read_action_status(session);
        if (auto rejection = sap::classify_action_status(before_status,
                after_status, full_path,
                tree_action == "contextmenu" || tree_action == "doubleclick")) {
            sap::attach_status_bar(*rejection, before_status, after_status);
            rejection->error["node_key"] = node_key;
            rejection->error["tree_action"] = tree_action;
            rejection->duration = timer.elapsed();
            return *rejection;
        }

        const auto duration = timer.elapsed();

        result.status = Result::Status::Success;
        result.data["action"] = tree_action + "_node";
        result.data["node_key"] = node_key;
        if (tree_action == "contextmenu") result.data["menu_item"] = menu_item;
        result.data["element"] = full_path;
        result.data["element_type"] = elem_type;
        result.data["connection_id"] = connection_id;
        sap::attach_status_bar(result, before_status, after_status);
        result.duration = duration;

        spdlog::info("Executed tree action '{}' on node '{}' (duration: {}ms)",
                    tree_action, node_key, duration.count());

        return result;

    } catch (const std::exception& e) {
        result.set_error("TREE_ACTION_FAILED", fmt::format("Tree action '{}' failed: {}", tree_action, e.what()));
        result.error["node_key"] = node_key;
        result.error["tree_action"] = tree_action;
        result.error["suggestions"] = json::array({
            fmt::format("List nodes: fairyfly element get {} --list-nodes", element_id),
            "Ensure element is a tree control (GuiShell or GuiTree)",
            "Verify node key exists in tree"
        });
        return result;
    }
}

/// After a click with --wait-for-window: wait until the window OR the screen content changes (SAP often updates in
/// place, same window id), at most `timeout_ms`; what changed goes into result.data and the wait into its duration.
void CommandHandler::wait_for_screen_change(Result& result, const WindowId& window_before,
                                            const sap::ScreenSnapshot& snapshot_before, SapGuiScripting* snapshot_engine,
                                            int timeout_ms) {
    const auto start = std::chrono::steady_clock::now();
    bool window_changed = false;
    bool screen_changed = false;
    WindowId new_window = window_before;

    while (true) {
        new_window = engine_->get_active_window_id();
        window_changed = new_window.id != window_before.id;
        if (snapshot_engine) {
            screen_changed = sap::screen_snapshot_changed(
                snapshot_before, snapshot_engine->capture_screen_snapshot());
        } else {
            screen_changed = window_changed;
        }
        if (window_changed || screen_changed) break;

        const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - start);
        if (elapsed.count() >= timeout_ms) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }

    const auto waited = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - start);
    result.data["waited_ms"] = waited.count();
    result.data["window_changed"] = window_changed;
    result.data["screen_changed"] = screen_changed;
    result.duration += waited;

    if (window_changed) {
        result.data["window_before"] = window_before.id;
        result.data["window_after"] = new_window.id;
        result.data["new_window"] = new_window.id;  // For easy access
        spdlog::info("New window detected after click: {} -> {}", window_before.id, new_window.id);
    } else if (screen_changed) {
        spdlog::info("Screen changed in place after click (waited {}ms)", waited.count());
    } else {
        spdlog::debug("No screen change detected after click (waited {}ms)", waited.count());
    }
}

Result CommandHandler::handle_click(const std::string& element_id, std::optional<int> connection_id,
                                     bool wait_for_window, int timeout_ms,
                                     const std::string& node_key_raw, const std::string& tree_action,
                                     const std::string& menu_item_raw, std::optional<int> row,
                                     const std::string& column, bool doubleclick, const std::string& tree_path)
{
    // Tool-call transports may deliver "PROG&lt;SYST&gt;" for the key "PROG<SYST>".
    std::string node_key = utils::unescape_html_entities(node_key_raw);
    const std::string menu_item = utils::unescape_html_entities(menu_item_raw);
    if (auto invalid = sap::check_doubleclick_options(doubleclick, row, column)) return *invalid;
    if (!tree_path.empty() && (!node_key.empty() || row.has_value() || !column.empty() || doubleclick))
        return Result::fail("INVALID_ARGUMENT", "tree_path names the node itself: give it without node_key, row or column");
    // Resolve and validate connection
    auto conn_result = resolve_and_validate_connection(connection_id);
    if (conn_result.status != ResultT<Connection>::Status::Success) {
        return result_from_error(conn_result);
    }
    // Under --read-only the click goes to the window the guard judges: @active is resolved once (crew review
    // 2026-12-23), so a later resolution cannot land on a popup the guard did not see
    if (read_only_ && element_id.rfind("@active", 0) == 0) {
        const std::string concrete = concrete_window(element_id);
        if (concrete.rfind("@active", 0) != 0)
            return handle_click(concrete, connection_id, wait_for_window, timeout_ms, node_key_raw, tree_action,
                                menu_item_raw, row, column, doubleclick);
    }
    if (auto blocked = action_preconditions(element_id)) return *blocked;

    // "A > B > C": open the folders on the way; the node found then goes through everything a node_key does,
    // the read-only guard included
    json tree_walk;
    if (!tree_path.empty()) {
        const Result resolved = resolve_tree_path_key(element_id, utils::unescape_html_entities(tree_path));
        if (resolved.status != Result::Status::Success) return resolved;
        node_key = resolved.data.value("node_key", std::string());
        if (node_key.empty())
            return Result::fail("TREE_PATH_NOT_FOUND", fmt::format("Tree path '{}' names no node", tree_path));
        tree_walk = {{"tree_path", resolved.data["tree_path"]}, {"walked_keys", resolved.data["walked_keys"]}};
    }

    ElementId elem(element_id);
    if (!elem.is_valid()) {
        return Result::fail("INVALID_ELEMENT", fmt::format("Invalid element ID: {}", element_id), json::array({
            "Element IDs should start with 'wnd' or '@active' (e.g., wnd[0]/usr/btn[3] or @active/usr/btn[3])"
        }));
    }

    // Check if this is a synthetic toolbar button (pattern: .../shell/btn_XXXX)
    std::string element_path = elem.path;
    bool is_synthetic_button = element_path.find("/shell/btn_") != std::string::npos;

    // Read-only guard. Grid row select / double-click and tree select/expand/collapse/doubleclick stay allowed.
    if (read_only_ && !row.has_value() && column.empty()) {
        if (node_key.empty() && is_synthetic_button && !menu_item.empty()) {
            // A toolbar menu button only opens its dropdown: the entry decides, judged on its own text (no id: the
            // button's function code proves nothing about its entries), and again once resolved
            const auto rule = sap::matched_read_only_rule("GuiMenu", menu_item, "", "", guard_context());
            if (!rule.empty())
                return sap::make_read_only_refusal(expand_active(element_id), "GuiMenu", menu_item, "", rule);
        } else if (node_key.empty()) {
            if (auto refusal = guard_element(element_id)) return *refusal;
        } else if (tree_action == "contextmenu") {
            const auto rule = sap::matched_read_only_rule("GuiMenu", menu_item, "", element_id, guard_context());
            if (!rule.empty())
                return sap::make_read_only_refusal(element_id, "GuiMenu", menu_item, "", rule);
        }
    }

    // Read-only: double-click stays allowed (it opens ST22 dumps) but its target is inspected: the
    // grid/tree element plus the addressed cell/node text go through the word rules. Residual risk:
    // a double-click on a hotspot can still trigger an application action the guard cannot see.
    if (read_only_ && !is_synthetic_button &&
        ((doubleclick && row.has_value() && !column.empty()) ||
         (!node_key.empty() && tree_action == "doubleclick"))) {
        std::string type, text, tooltip, target_text;
        describe_element(element_id, type, text, tooltip);
        try {
            if (auto* com_engine = engine_->scripting()) {
                if (auto session = com_engine->unchecked_session()) {
                    const std::string full_path = expand_active(elem.path);
                    if (auto target = session->find_element_by_id(full_path))
                        target_text = node_key.empty() ? as_grid(*target).get_cell_value(*row, column)
                                                       : as_tree(*target).get_node_text_by_key(node_key);
                }
            }
        } catch (const std::exception& e) {
            spdlog::debug("Read-only guard could not read the double-click target: {}", e.what());
        }
        const auto rule = sap::read_only_doubleclick_rule(type, text, tooltip, element_id, target_text,
                                                          guard_context());
        if (!rule.empty()) return sap::make_read_only_refusal(element_id, type, target_text, tooltip, rule);
    }

    // Get current active window before click (if monitoring for new windows)
    WindowId window_before;
    sap::ScreenSnapshot snapshot_before;
    auto* snapshot_engine = engine_->scripting();
    if (wait_for_window) {
        if (snapshot_engine) snapshot_before = snapshot_engine->capture_screen_snapshot();
        window_before = engine_->get_active_window_id();
        spdlog::info("Clicking element: {} on connection {} (monitoring for new window, current={})",
                     element_id, conn_result.value.id, window_before.id);
    } else {
        spdlog::info("Clicking element: {} on connection {}", element_id, conn_result.value.id);
    }

    Result result;

    if (row.has_value() && column.empty() && !doubleclick && node_key.empty() && !is_synthetic_button &&
        element_type_of(element_id) == "GuiTableControl") {
        result = select_table_control_row(element_id, *row);
        if (result.status == Result::Status::Success) result.data["connection_id"] = conn_result.value.id;
        return confirm_session_after_action(conn_result.value, result);
    }

    if (row.has_value() || !column.empty()) {
        if (!row.has_value() || *row < 0 || column.empty() || !node_key.empty() || is_synthetic_button) {
            result.set_error("GRID_ROW_OPTIONS_REQUIRED", "GridView selection requires --row >= 0 and --column on a grid element");
            return result;
        }
        auto* com_engine = engine_->scripting();
        if (!com_engine) {
            result.set_error("ENGINE_TYPE_MISMATCH", "GridView row selection requires the COM automation engine");
            return result;
        }
        result = doubleclick ? com_engine->doubleclick_grid_cell(elem, *row, column)
                             : com_engine->select_grid_row(elem, *row, column);
        if (result.status == Result::Status::Success)
            result.data["connection_id"] = conn_result.value.id;
        return confirm_session_after_action(conn_result.value, result);
    }

    // Check if node_key is provided - if so, this is a tree operation
    if (!node_key.empty()) {
        result = click_tree_node(elem, element_id, node_key, tree_action, menu_item, conn_result.value.id);
        if (result.status == Result::Status::Success && tree_walk.is_object()) result.data.update(tree_walk);
        return confirm_session_after_action(conn_result.value, result);
    }

    // Handle synthetic toolbar buttons differently
    if (is_synthetic_button) {
        // Extract toolbar path and button ID from synthetic button path
        size_t btn_pos = element_path.rfind("/btn_");
        std::string toolbar_path = element_path.substr(0, btn_pos);
        std::string button_id = element_path.substr(btn_pos + 5); // Skip "/btn_"

        spdlog::debug("Detected synthetic button - toolbar: {}, button_id: {}", toolbar_path, button_id);

        // A menu button with menu_item opens its dropdown and selects the entry; otherwise PressButton
        result = menu_item.empty() ? engine_->press_toolbar_button(ElementId(toolbar_path), button_id)
                                   : press_toolbar_menu(toolbar_path, button_id, menu_item);
    } else {
        // Regular click for real COM elements
        result = engine_->click_element(elem);
    }

    if (result.status == Result::Status::Success) {
        result.data["connection_id"] = conn_result.value.id;

        // If requested, wait until the window OR the screen content changes.
        // SAP often updates in place (same window id), so a window-only check
        // would always wait for the full timeout.
        if (wait_for_window) wait_for_screen_change(result, window_before, snapshot_before, snapshot_engine, timeout_ms);
    }

    return confirm_session_after_action(conn_result.value, result);
}

Result CommandHandler::handle_press_f4(const std::string& element_id, std::optional<int> connection_id)
{
    // Resolve and validate connection
    auto conn_result = resolve_and_validate_connection(connection_id);
    if (conn_result.status != ResultT<Connection>::Status::Success) {
        return result_from_error(conn_result);
    }
    if (auto blocked = action_preconditions(element_id)) return *blocked;

    ElementId elem(element_id);
    if (!elem.is_valid()) {
        return Result::fail("INVALID_ELEMENT", fmt::format("Invalid element ID: {}", element_id), json::array({
            "Element IDs should start with 'wnd' or '@active' (e.g., wnd[0]/usr/ctxtFIELD or @active/usr/ctxtFIELD)"
        }));
    }

    spdlog::info("Pressing F4 for element: {} on connection {}", element_id, conn_result.value.id);

    // Call the automation engine's press_f4 method
    Result result = engine_->press_f4(elem);

    if (result.status == Result::Status::Success) {
        result.data["connection_id"] = conn_result.value.id;
        result.data["element_id"] = element_id;
        result.data["message"] = "F4 search help opened successfully";
    }

    return confirm_session_after_action(conn_result.value, result);
}

Result CommandHandler::handle_fill(const std::string& element_id, const std::string& value,
                                   std::optional<int> connection_id, std::optional<int> row,
                                   const std::string& column, bool checkbox, bool commit, bool allow_fill)
{
    if (read_only_ && !allow_fill) {
        // The value is deliberately not echoed (it may be a password).
        std::string type, text, tooltip;
        describe_element(element_id, type, text, tooltip);
        return sap::make_read_only_refusal(element_id, type, text, tooltip, "fill:disabled-in-read-only");
    }
    // Resolve and validate connection
    auto conn_result = resolve_and_validate_connection(connection_id);
    if (conn_result.status != ResultT<Connection>::Status::Success) {
        return result_from_error(conn_result);
    }
    if (auto blocked = action_preconditions(element_id)) return *blocked;

    ElementId elem(element_id);
    if (!elem.is_valid()) {
        return Result::fail("INVALID_ELEMENT", fmt::format("Invalid element ID: {}", element_id));
    }

    const bool grid_requested = row.has_value() || !column.empty() || checkbox || commit;
    Result result;
    // Selection-input mode: only a plain text field, validated live by the engine right before the write. The policy
    // is cleared again on every exit path (RAII), so it can never leak into a later fill.
    struct SelectionPolicyScope {
        AutomationEngine& engine;
        bool active = false;
        ~SelectionPolicyScope() { if (active) { try { engine.set_selection_input_policy({}); } catch (...) {} } }
    } selection_scope{*engine_};
    if (selection_input_only_) {
        if (grid_requested) {
            result.set_error("INPUT_TARGET_DENIED", "typing is only allowed into plain selection fields, not into table or grid cells");
            return result;
        }
        sap::SelectionInputPolicy policy;
        policy.active = true;
        policy.program = selection_program_;
        policy.screen_number = selection_screen_;
        selection_scope.active = true;
        if (!engine_->set_selection_input_policy(policy)) {
            result.set_error("INPUT_TARGET_DENIED", "the automation engine cannot validate the field before typing (fail closed)");
            return result;
        }
    }
    if (grid_requested) {
        if (!row.has_value() || *row < 0 || column.empty()) {
            result.set_error("GRID_CELL_OPTIONS_REQUIRED", "GridView fill requires --row >= 0 and --column");
            return result;
        }
        auto* com_engine = engine_->scripting();
        if (!com_engine) {
            result.set_error("ENGINE_TYPE_MISMATCH", "GridView editing requires the COM automation engine");
            return result;
        }
        result = com_engine->fill_grid_cell(elem, *row, column, value, checkbox, commit);
    } else {
        spdlog::info("Filling element: {} on connection {}", element_id, conn_result.value.id);
        result = engine_->fill_field(elem, value);
    }

    if (result.status == Result::Status::Success) {
        result.data["connection_id"] = conn_result.value.id;
    }

    return confirm_session_after_action(conn_result.value, result);
}

Result CommandHandler::handle_fill_fields(const std::vector<sap::FillField>& fields, const std::string& then_key,
                                          bool stop_on_error, std::optional<int> connection_id, bool allow_fill)
{
    // The single fills and the key check their session once, after the last step, not once per step.
    struct DeferScope {
        CommandHandler& handler;
        explicit DeferScope(CommandHandler& h) : handler(h) {
            handler.defer_session_check_ = true;
            handler.deferred_session_check_.reset();
        }
        ~DeferScope() { handler.defer_session_check_ = false; }
    };
    Result result;
    std::optional<Connection> acted_on;
    {
        DeferScope defer(*this);
        result = fill_fields_steps(fields, then_key, stop_on_error, connection_id, allow_fill);
        acted_on = deferred_session_check_;
        deferred_session_check_.reset();
    }
    if (acted_on) confirm_session_after_action(*acted_on, result);
    return result;
}

Result CommandHandler::fill_fields_steps(const std::vector<sap::FillField>& fields, const std::string& then_key,
                                         bool stop_on_error, std::optional<int> connection_id, bool allow_fill)
{
    Result result;
    std::optional<int> then_vkey;
    if (!then_key.empty()) {
        then_vkey = sap::fill_then_vkey(then_key);
        if (!then_vkey) {
            result.set_error("INVALID_ARGUMENT", "then_key must be enter or f8; save, back and cancel are separate calls");
            return result;
        }
    }
    if (fields.empty()) {
        result.set_error("INVALID_ARGUMENT", "at least one field is required");
        return result;
    }

    // Every field takes exactly the single-field path (read-only guard, selection-input rules, grid cells, read-back).
    json entries = json::array();
    std::size_t filled = 0;
    std::optional<std::size_t> failed_at;
    json first_error;
    json last_ok;
    for (std::size_t i = 0; i < fields.size(); ++i) {
        const auto& f = fields[i];
        if (failed_at && stop_on_error) {
            entries.push_back({{"element", f.element}, {"ok", false}, {"skipped", true}});
            continue;
        }
        Result one = handle_fill(f.element, f.clear ? std::string() : f.value, connection_id, f.row, f.column, f.checkbox,
                                 f.commit, allow_fill);
        json entry = {{"element", f.element}, {"ok", one.status == Result::Status::Success}};
        if (one.status == Result::Status::Success) {
            ++filled;
            for (const char* key : {"value", "value_redacted", "selected", "key", "display_value"})
                if (one.data.contains(key)) entry[key] = one.data[key];
            last_ok = one.data;
        } else {
            entry["error_code"] = one.error.value("code", std::string("ERROR"));
            entry["message"] = one.error.value("message", std::string());
            if (!failed_at) {
                failed_at = i;
                first_error = one.error;
            }
        }
        entries.push_back(std::move(entry));
    }

    result.data["action"] = "fill_fields";
    result.data["fields"] = entries;
    result.data["filled"] = filled;
    result.data["total"] = fields.size();
    if (last_ok.contains("connection_id")) result.data["connection_id"] = last_ok["connection_id"];
    if (last_ok.contains("window")) result.data["window"] = last_ok["window"];

    if (failed_at) {
        result.status = Result::Status::Error;
        result.error = first_error;
        result.error["message"] = fmt::format("field {} of {} ({}) failed: {}{}", *failed_at + 1, fields.size(),
                                              fields[*failed_at].element, first_error.value("message", std::string()),
                                              then_vkey ? "; the key was not pressed" : "");
        result.error["failed_at"] = *failed_at;
        result.error["filled"] = filled;
        result.error["fields"] = entries;
        return result;
    }
    if (!then_vkey) {
        result.status = Result::Status::Success;
        if (last_ok.contains("statusbar")) result.data["statusbar"] = last_ok["statusbar"];
        return result;
    }

    // The key goes to the main window only: on a popup, Enter could confirm a save or delete dialog.
    auto* com_engine = engine_->scripting();
    const std::string active = com_engine ? engine_->get_active_window_id().id : std::string();
    if (!com_engine || WindowId(active).get_index() != 0) {
        result.set_error("THEN_KEY_NOT_ON_MAIN_WINDOW", fmt::format("all {} fields were filled, but a popup ({}) is open, so {} was not pressed",
                                              fields.size(), active.empty() ? "unknown window" : active, then_key));
        result.error["hint"] = "read the popup, then answer it with gui_popup_close or gui_key_send";
        result.error["filled"] = filled;
        result.error["fields"] = entries;
        return result;
    }
    Result key = handle_send_key(then_key, "wnd[0]", connection_id);
    if (key.status != Result::Status::Success) {
        result.status = Result::Status::Error;
        result.error = key.error;
        result.error["message"] = fmt::format("all {} fields were filled, but {} failed: {}", fields.size(), then_key,
                                              key.error.value("message", std::string()));
        result.error["filled"] = filled;
        result.error["fields"] = entries;
        return result;
    }
    result.status = Result::Status::Success;
    result.data["then_key"] = then_key;
    for (auto it = key.data.begin(); it != key.data.end(); ++it)
        if (it.key() != "key" && it.key() != "connection_id" && !result.data.contains(it.key())) result.data[it.key()] = it.value();
    return result;
}

Result CommandHandler::handle_read_field(const std::string& element_id, std::optional<int> connection_id, bool list_nodes,
                                         bool activate_tab)
{
    // Resolve and validate connection
    auto conn_result = resolve_and_validate_connection(connection_id);
    if (conn_result.status != ResultT<Connection>::Status::Success) {
        return result_from_error(conn_result);
    }

    ElementId elem(element_id);
    if (!elem.is_valid()) {
        return Result::fail("INVALID_ELEMENT", fmt::format("Invalid element ID: {}", element_id));
    }

    // Handle tree node listing
    if (list_nodes) {
        spdlog::info("Listing tree nodes: {} on connection {}", element_id, conn_result.value.id);

        try {
            // Get the actual element COM object
            auto* com_engine = engine_->scripting();
            if (!com_engine) {
                return Result::fail("ENGINE_TYPE_MISMATCH", "Tree operations require COM automation engine (stub mode active)");
            }

            // Check for modal dialog blocking access to main window
            auto dialog_info = com_engine->detect_modal_dialog();
            if (!dialog_info.empty()) {
                Result result;
                result.set_error("MODAL_DIALOG_ACTIVE", "Cannot access element - modal dialog is active");
                result.error["dialog"] = dialog_info;
                result.error["suggestions"] = json::array({
                    fmt::format("Close the dialog first: fairyfly element click '@active/tbar[0]/btn[0]'"),
                    fmt::format("Or use main window explicitly: fairyfly element get '@main{}' --list-nodes", elem.path.substr(7))
                });
                result.error["requested_element"] = element_id;
                result.error["active_window"] = dialog_info["window_id"];
                result.error["main_window"] = "wnd[0]";
                spdlog::warn("Modal dialog blocking access: {} ({})",
                            dialog_info.value("window_id", "unknown"),
                            dialog_info.value("title", "Unknown"));
                return result;
            }

            auto session = com_engine->unchecked_session();
            if (!session) {
                return Result::fail("NO_SESSION", "No active session");
            }

            const std::string full_path = expand_active(elem.path);

            // Find element by ID
            auto tree_elem = session->find_element_by_id(full_path);
            if (!tree_elem) {
                return Result::fail("ELEMENT_NOT_FOUND", fmt::format("Element not found: {}", full_path));
            }

            // Check if element is a tree
            std::string elem_type = tree_elem->get_type();
            if (elem_type != "GuiShell" && elem_type != "GuiTree") {
                Result result;
                result.set_error("NOT_A_TREE", fmt::format("Element is not a tree control (type: {})", elem_type));
                result.error["element"] = full_path;
                result.error["element_type"] = elem_type;
                return result;
            }

            // Get all node keys
            const Stopwatch timer;
            auto node_keys = as_tree(*tree_elem).get_all_node_keys();

            // Build nodes array with keys and text
            json nodes = json::array();
            sap::TreeNodeTexts node_texts(*tree_elem);
            for (const auto& key : node_keys) {
                json node;
                node["key"] = key;
                node["text"] = node_texts.text(key);
                nodes.push_back(node);
            }

            const auto duration = timer.elapsed();

            Result result;
            result.status = Result::Status::Success;
            result.data["element"] = full_path;
            result.data["element_type"] = elem_type;
            result.data["nodes"] = nodes;
            result.data["node_count"] = nodes.size();
            result.data["connection_id"] = conn_result.value.id;
            result.duration = duration;

            spdlog::info("Listed {} tree nodes (duration: {}ms)", nodes.size(), duration.count());

            return result;

        } catch (const std::exception& e) {
            return Result::fail("TREE_LIST_FAILED", fmt::format("Failed to list tree nodes: {}", e.what()));
        }
    }

    // Regular field reading
    spdlog::info("Reading field: {} on connection {}", element_id, conn_result.value.id);
    auto* com_read_engine = engine_->scripting();
    auto result = (activate_tab && com_read_engine) ? com_read_engine->read_field(elem, true)
                                                    : engine_->read_field(elem);

    if (result.status == Result::Status::Success) {
        result.data["connection_id"] = conn_result.value.id;
    }

    return result;
}

Result CommandHandler::handle_screen_read(bool include_children, std::optional<int> connection_id,
                                           bool expand_tabs, const ScreenFilterOptions& filters,
                                           bool skip_trees, bool compact, int max_rows,
                                           const std::string& only_tab, bool probe_all, int row_offset,
                                           const std::string& tree_reader)
{
    // Resolve and validate connection
    auto conn_result = resolve_and_validate_connection(connection_id);
    if (conn_result.status != ResultT<Connection>::Status::Success) {
        return result_from_error(conn_result);
    }

    spdlog::info("Reading screen structure (include_children={}, expand_tabs={}, skip_trees={}) on connection {}",
                 include_children, expand_tabs, skip_trees, conn_result.value.id);

    engine_->set_probe_all(probe_all);
    engine_->set_tree_reader(tree_reader);
    engine_->set_row_offset(row_offset);
    engine_->set_grid_rows_needed(screen_filters_need_grid_rows(filters));
    Result result;
    if (expand_tabs) {
        result = engine_->read_screen_with_tabs(skip_trees, max_rows, only_tab);
    } else {
        result = engine_->read_screen(include_children, skip_trees, max_rows);
    }

    if (result.status == Result::Status::Success) {
        result.data["connection_id"] = conn_result.value.id;
        result.data["compact"] = compact;

        apply_screen_filters(result.data, filters);
        if (result.data.contains("filter_stats")) {
            const auto& stats = result.data["filter_stats"];
            spdlog::info("Applied filters: {} checked -> {} elements found",
                         stats.value("total_elements_checked", 0),
                         stats.value("filtered_element_count", 0));
        }
    }

    // A successful read is enough to confirm manual login recovery. Keep the
    // ordinary no-marker read path free of additional SAP probes.
    if (result.status == Result::Status::Success && automatic_startup_ && startup_attempts_ &&
        (startup_attempts_->pending(automatic_startup_().default_connection) || startup_attempts_->has_login_attempts()))
        return confirm_session_after_action(conn_result.value, result);
    return result;
}

Result CommandHandler::handle_object_tree_dump(std::optional<int> connection_id, const std::string& id,
                                               const std::vector<std::string>& props)
{
    auto conn_result = resolve_and_validate_connection(connection_id);
    if (conn_result.status != ResultT<Connection>::Status::Success) {
        return result_from_error(conn_result);
    }
    auto result = engine_->dump_object_tree(id, props);
    if (result.status == Result::Status::Success) {
        result.data["connection_id"] = conn_result.value.id;
    }
    return result;
}

Result CommandHandler::handle_screen_find(const sap::ScreenFindOptions& query,
                                          std::optional<int> connection_id)
{
    auto conn_result = resolve_and_validate_connection(connection_id);
    if (conn_result.status != ResultT<Connection>::Status::Success) {
        return result_from_error(conn_result);
    }
    auto result = engine_->find_screen(query);
    if (result.status == Result::Status::Success) {
        result.data["connection_id"] = conn_result.value.id;
    }
    return result;
}

Result CommandHandler::handle_screenshot(std::optional<int> connection_id, const ScreenshotOptions& options)
{
    // Resolve and validate connection
    auto conn_result = resolve_and_validate_connection(connection_id);
    if (conn_result.status != ResultT<Connection>::Status::Success) {
        return result_from_error(conn_result);
    }

    spdlog::info("Capturing screenshot on connection {}", conn_result.value.id);
    auto result = engine_->capture_screenshot(options);

    if (result.status == Result::Status::Success) {
        result.data["connection_id"] = conn_result.value.id;
    }

    return result;
}

Result CommandHandler::handle_list_all()
{
    spdlog::info("Listing all SAP GUI connections, sessions, and windows");
    
    Result result;
    result.status = Result::Status::Success;
    
    if (auto missing = sap_logon_missing()) return *missing;

    try {
        // Get application info
        json info = engine_->get_application_info();
        result.data = info;
        if (info.contains("error")) {
            result.set_error("ENUMERATION_FAILED", info["error"]);
            return result;
        }
        
        // Log summary
        int total_conns = info["total_connections"].get<int>();
        int total_sess = info["total_sessions"].get<int>();
        spdlog::info("Found {} connection(s) with {} total session(s)", total_conns, total_sess);
        
    } catch (const std::exception& e) {
        result.set_error("ENUMERATION_FAILED", e.what());
        spdlog::error("Failed to enumerate SAP GUI: {}", e.what());
    }
    
    return result;
}

}  // namespace cli
}  // namespace fairyfly
