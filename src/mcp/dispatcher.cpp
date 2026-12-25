#include "include/mcp/dispatcher.h"

#include "include/sap_identity.h"
#include "include/session_preparation.h"
#include "include/startup_assistant.h"
#include "include/credential_resolver.h"
#include "include/auth/ip.h"
#include "include/connection_launcher.h"
#include <algorithm>
#include <cmath>
#include <memory>
#include <map>
#include <mutex>
#include <stdexcept>
#include <set>

#include <CLI/CLI.hpp>
#include <spdlog/spdlog.h>

#ifdef _WIN32
#include <comdef.h>
#endif

#include "include/auth/authorize.h"
#include "include/auth/crypto.h"
#include "include/command_table.h"
#include "include/commands/cli_app.h"
#include "include/commands/command_registry.h"
#include "include/element_renderers.h"
#include "include/exceptions.h"
#include "include/login_flow.h"
#include "include/mcp/mcp_audit.h"
#include "include/mcp/policy.h"
#include "include/mcp/result_shaper.h"
#include "include/mcp/screen_guard.h"
#include "include/mcp/session_lease_policy.h"
#include "include/mcp/session_route_plan.h"
#include "include/mcp/session_worker_process.h"
#include "include/mcp/tool_catalog.h"

namespace fairyfly::mcp {

namespace {

std::string dump_compact(const json& j) { return j.dump(-1, ' ', false, json::error_handler_t::replace); }

bool owner_boundary_error(const std::string& code) {
    return code == "OWNER_SESSION_UNAVAILABLE" || code == "OWNER_IDENTITY_UNKNOWN" || code == "OWNER_IDENTITY_DENIED" ||
           code == "SESSION_TARGET_UNKNOWN" || code == "SYSTEM_UNKNOWN" || code == "SYSTEM_DENIED" ||
           code == "CONNECTION_DENIED" || code == "SESSION_TARGET_CHANGED";
}

// Multi-owner retry state belongs to the authenticated principal. Another
// owner's successful screen read must never authorize a repeated attempt.
std::string startup_attempt_key(const Policy& policy, const CallContext& ctx, const std::string& connection) {
    return ctx.http && policy.owner_sap_identities.size() > 1
        ? connection + "\nprincipal:" + ctx.principal.id : connection;
}

bool startup_identity_matches(const std::string& expected, const std::string& actual) {
    const auto split = expected.rfind('/');
    const auto other = actual.rfind('/');
    return split != std::string::npos && other != std::string::npos &&
        expected.substr(0, split) == actual.substr(0, other) &&
        sap_user_matches(expected.substr(split + 1), actual.substr(other + 1));
}

ToolResult error_result(const std::string& code, const std::string& message, const std::string& hint = "") {
    ToolResult r;
    r.is_error = true;
    std::string text = "ERROR " + code + ": " + message;
    if (!hint.empty()) text += "\nhint: " + hint;
    text += "\n" + dump_compact(json{{"code", code}, {"message", message}});
    r.content.push_back(json{{"type", "text"}, {"text", text}});
    return r;
}

/// The open SAP GUI sessions of a `session list` result: [{session_id, connection, window_title}].
json open_sessions(const Result& listed) {
    json sessions = json::array();
    const json& conns = listed.data.is_object() && listed.data.contains("connections") ? listed.data["connections"] : json::array();
    if (!conns.is_array()) return sessions;
    for (const auto& c : conns) {
        if (!c.is_object() || !c.contains("sessions") || !c["sessions"].is_array()) continue;
        for (const auto& s : c["sessions"])
            sessions.push_back({{"session_id", s.value("id", "")},
                                {"connection", c.value("description", "")},
                                {"window_title", s.contains("active_window_title") && s["active_window_title"].is_string()
                                                     ? s["active_window_title"] : json("")}});
    }
    return sessions;
}

/// The SAP identity ("SYS/CLIENT/USER") of a `session list` session or a stale connection record; a missing or null
/// field (a busy session, no user logged on, an older connection file) is empty.
std::string identity_field(const json& j, const char* key) {
    return j.is_object() && j.contains(key) && j[key].is_string() ? j[key].get<std::string>() : std::string();
}
std::string sap_identity_of(const json& j) {
    return identity_field(j, "system") + "/" + identity_field(j, "client") + "/" + identity_field(j, "user");
}
bool sap_identity_complete(const json& j) {
    return !identity_field(j, "system").empty() && !identity_field(j, "client").empty() && !identity_field(j, "user").empty();
}
/// What a stale connection record says it was attached to, for the re-attach check: "SYS/CLIENT/USER" when complete,
/// "SYS/CLIENT/" when it was attached before anybody logged on, empty when it records nothing (a file of an older version).
std::string recorded_sap_identity(const json& j) {
    if (sap_identity_complete(j)) return sap_identity_of(j);
    if (!identity_field(j, "system").empty() && !identity_field(j, "client").empty())
        return identity_field(j, "system") + "/" + identity_field(j, "client") + "/";
    return {};
}
/// A tool that only reads SAP (the catalog's readOnlyHint, never a write tool): the only kind of call a stale default
/// connection may be re-attached for without a verified, logged-on SAP user.
bool reads_only(const ToolSpec& spec) {
    return !spec.write_tool && spec.def.annotations.is_object() && spec.def.annotations.value("readOnlyHint", false);
}

/// The `session list` entry of one open session (system, client, user, ...), or null.
json listed_session(const Result& listed, const std::string& session_id) {
    const json& conns = listed.data.is_object() && listed.data.contains("connections") ? listed.data["connections"] : json::array();
    if (!conns.is_array()) return nullptr;
    for (const auto& c : conns) {
        if (!c.is_object() || !c.contains("sessions") || !c["sessions"].is_array()) continue;
        for (const auto& s : c["sessions"])
            if (s.is_object() && s.value("id", "") == session_id) return s;
    }
    return nullptr;
}

/// Errors whose CLI suggestions ("Run 'fairyfly session attach'") mean nothing to an AI assistant get a hint that names
/// a tool or what to ask the person at the desktop.
/// Why a call runs read-only, for the assistant: the call's own grant (over the link: the organisation's switch in the
/// fairyfly web app, or a read-only HTTP token), this desktop's mode (--read-only, FAIRYFLY_READ_ONLY, the MCP tray's
/// "Read-only mode"), or both. Empty when no hint is configured.
std::string read_only_hint(const Policy& policy, bool principal_read_only) {
    std::string grant, desktop;
    if (principal_read_only && !policy.grant_write_hint.empty()) grant = "this call was granted read-only: " + policy.grant_write_hint;
    if (policy.read_only && !policy.allow_write_hint.empty()) desktop = "this desktop runs read-only: " + policy.allow_write_hint;
    // the desktop hint alone when the cause is unknown (no grant hint, e.g. a read-only HTTP token): as before
    if (grant.empty() && desktop.empty() && !principal_read_only && !policy.allow_write_hint.empty())
        desktop = "this desktop runs read-only: " + policy.allow_write_hint;
    if (!grant.empty() && !desktop.empty()) return grant + "; and " + desktop;
    return grant.empty() ? desktop : grant;
}

/// The SAP GUI Scripting check (CommandDispatcher::set_scripting_check): its hint is appended to the error's hint.
std::string scripting_hint(const CommandDispatcher::ScriptingCheck& check, const json& error) {
    if (!check || !error.is_object() || !error.contains("code") || !error["code"].is_string()) return {};
    const bool backend_disabled = error.value("backend_scripting_disabled", false) ||
        (error.contains("detail") && error["detail"].is_string() &&
         error["detail"].get<std::string>().find("backend GUI scripting is disabled") != std::string::npos);
    try {
        if (const auto hint = check(error["code"].get<std::string>(), backend_disabled)) return *hint;
    } catch (...) {}
    return {};
}

void append_scripting_hint(Result& result, const CommandDispatcher::ScriptingCheck& check) {
    const std::string extra = scripting_hint(check, result.error);
    if (extra.empty()) return;
    const std::string hint = result.error.contains("hint") && result.error["hint"].is_string() ? result.error["hint"].get<std::string>() : "";
    result.error["hint"] = hint.empty() ? extra : hint + " " + extra;
}

void add_assistant_hint(Result& result, const Policy& policy, bool principal_read_only) {
    if (!result.error.is_object() || !result.error.contains("code") || !result.error["code"].is_string()) return;
    const std::string code = result.error["code"].get<std::string>();
    std::string hint;
    if (code == "NO_CONNECTIONS")
        hint = "no SAP GUI session is attached: call gui_session_attach (it picks the only open session), or ask the person "
               "at the desktop to open SAP GUI and log on";
    else if (code == "INVALID_CONNECTION")
        hint = "the attached SAP session was closed: call gui_session_list and gui_session_attach, or ask the person at the "
               "desktop to log on again";
    else if (code == "NO_SESSIONS" || code == "SAP_LOGON_NOT_RUNNING")
        hint = "no SAP session is open on this desktop: call gui_screen_read again so fairyfly starts the local default SAP "
               "system (automatic SAP startup is on unless the person switched it off), or ask the person at the desktop to "
               "start SAP Logon and log on, then call the tool again";
    else if (code == "SAP_LOGIN_REQUIRED")
        hint = "SAP waits for a logon or SSO on the desktop: ask the person at the desktop to complete it there, then call "
               "the tool again; never ask for the SAP password in the chat and do not retry the login yourself";
    else if (code == "CREDENTIALS_NOT_FOUND" || code == "CREDENTIALS_INCOMPLETE") {
        const std::string name = result.error.value("connection", std::string());
        hint = "no complete SAP logon details are stored on this desktop" + (name.empty() ? std::string() : " for " + name) +
               ": ask the person at the desktop to log on in SAP themselves, or to store them (the fairyfly tray asks for them "
               "in a window when it starts SAP; at a console: `fairyfly credentials set " +
               (name.empty() ? std::string("NAME") : cred::shell_argument(name)) +
               " --user USER --client CLIENT`); never ask for the SAP password in the chat";
    }
    else if (code == "MULTIPLE_SESSIONS")
        hint = "call gui_session_attach with one session_id; if that tool is not available to you, ask the person at the "
               "desktop which SAP window to use, or to close the others";
    else if (code == "READ_ONLY_REFUSED" || code == "TOOL_UNAVAILABLE_READ_ONLY")
        hint = read_only_hint(policy, principal_read_only);
    if (hint.empty()) return;
    result.error["hint"] = hint;
    result.error.erase("suggestions");  // console commands for a person at a terminal
}

std::string result_error_code(const Result& result) {
    const json full = result.to_json();
    if (full.contains("error") && full["error"].is_object() && full["error"].contains("code") &&
        full["error"]["code"].is_string())
        return full["error"]["code"].get<std::string>();
    return "ERROR";
}

std::optional<int> int_from_json(const json& v) {
    try {
        if (v.is_number_integer()) return v.get<int>();
        if (v.is_string() && !v.get<std::string>().empty()) return std::stoi(v.get<std::string>());
    } catch (const std::exception&) {}
    return std::nullopt;
}

bool login_identity_transition_allowed(const std::string& before, const std::string& after,
                                       bool require_complete = false) {
    const auto first = before.find('|');
    const auto second = before.find('|', first == std::string::npos ? 0 : first + 1);
    const auto next_first = after.find('|');
    const auto next_second = after.find('|', next_first == std::string::npos ? 0 : next_first + 1);
    if (first == std::string::npos || second == std::string::npos ||
        next_first == std::string::npos || next_second == std::string::npos ||
        first != next_first || before.substr(0, first) != after.substr(0, next_first)) return false;
    const bool old_key_empty = second == first + 1;
    const bool new_key_present = next_second > next_first + 1;
    const bool new_generation_present = next_second + 1 < after.size();
    if (before == after) return !require_complete || (new_key_present && new_generation_present);
    return old_key_empty && new_key_present && new_generation_present;
}

std::string session_policy_key(const Principal& principal, const std::string& identity,
                               std::optional<int> connection) {
    const std::string& owner = principal_key(principal);
    if (!identity.empty()) return owner + "\x1fsession:" + policy_session_identity(identity);
    if (connection) return owner + "\x1f" "connection:" + std::to_string(*connection);
    return owner;  // legacy/unknown target: preserve the conservative principal-wide state
}

/// Audit command of an argv: the CLI path from the command table ("element click").
std::string command_of(const std::vector<std::string>& argv) { return command_table::command_of_argv(argv); }

std::string text_of(const ToolResult& r) {
    for (const auto& block : r.content)
        if (block.is_object() && block.value("type", "") == "text" && block.contains("text") && block["text"].is_string())
            return block["text"].get<std::string>();
    return {};
}

bool screen_condition_matches(const json& condition, const json& observation) {
    if (!observation.is_object()) return false;
    for (const char* key : {"title", "transaction"})
        if (condition.contains(key) && (!observation.contains(key) || observation[key] != condition[key])) return false;
    return true;
}

std::string scale_text(double v) {
    if (std::floor(v) == v) return std::to_string(static_cast<long long>(v));
    std::string s = std::to_string(v);
    while (!s.empty() && s.back() == '0') s.pop_back();
    return s;
}

} // namespace

CommandDispatcher::CommandDispatcher(Invoker invoker, Policy policy, AuditHook hook, std::vector<ToolSpec> specs)
    : invoker_(std::move(invoker)), policy_(std::move(policy)), hook_(std::move(hook)),
      specs_(specs.empty() ? all_tool_specs() : std::move(specs)), limiter_(policy_.max_calls_per_minute) {
    rate_gate_ = [this](std::chrono::steady_clock::time_point now) { return limiter_.allow(now); };
}

std::set<std::string> CommandDispatcher::visible_tool_names(const Principal* principal) const {
    std::set<std::string> names;
    for (const auto& spec : specs_)
        if ((principal && auth::selection_input_tool_visible(*principal, spec)) ||
            (tool_visible(spec, policy_) && (!principal || auth::tool_allowed_for(*principal, spec))))
            names.insert(spec.def.name);
    return names;
}

std::vector<ToolDef> CommandDispatcher::list_tools() const {
    const auto visible = visible_tool_names(nullptr);
    std::vector<ToolDef> defs;
    for (const auto& spec : specs_)
        if (visible.count(spec.def.name)) {
            defs.push_back(spec.def);
            defs.back().description = describe_for(spec, visible);
        }
    return defs;
}

std::vector<ToolDef> CommandDispatcher::list_tools_for(const Principal& principal) const {
    const auto visible = visible_tool_names(&principal);
    std::vector<ToolDef> defs;
    for (const auto& spec : specs_)
        if (visible.count(spec.def.name)) {
            defs.push_back(spec.def);
            defs.back().description = describe_for(spec, visible);
            // A read-only token with allow_selection_input sees the narrowed fill tool: no cells, initial screen only.
            if (auth::selection_input_path(principal, spec.def.name, policy_) && auth::selection_input_tool_visible(principal, spec)) {
                defs.back().title = "Type into SAP selection field";
                defs.back().description =
                    "Types a value into a plain input (selection) field of the SAP screen, or clears it. This token is read-only: typing "
                    "is allowed ONLY on the initial screen of the transaction you opened with gui_transaction_start (before any "
                    "navigation; start the transaction again to get back to it) and ONLY into selection fields. Table or grid cells "
                    "(row/column), checkboxes, the command field and password fields are refused, and nothing is saved or posted. "
                    "Enter and F8 EXECUTE the selection (gui_key_send): the operator allowed this token only transactions whose "
                    "execution is read-only. The result echoes the value read back from the control, except for credential "
                    "fields; audit logs never contain the value. Give exactly one of value or clear.";
                if (defs.back().input_schema.is_object() && defs.back().input_schema.contains("properties"))
                    for (const char* key : {"row", "column", "checkbox", "commit"}) defs.back().input_schema["properties"].erase(key);
            }
        }
    return defs;
}

std::optional<json> CommandDispatcher::on_call_deadline(const std::string& tool, long long elapsed_ms) {
    (void)tool;   // the watch knows the armed call
    // A startup window of this process waits for the person at the desktop: the call is not stuck in SAP, so never
    // answer SAP_SERVER_NOT_RESPONDING / "do not repeat" then. (A pending approval keeps its own handling in the watch.)
    if (startup_assistant_ && startup::window_open())
        return json{{"code", "CALL_TIMEOUT"},
                    {"message", "fairyfly is waiting for the person at the desktop to answer a fairyfly window; the call "
                                "did not finish in time."},
                    {"hint", "ask the person at the desktop to answer the fairyfly window (it closes by itself after 45 s), "
                             "then read the screen and retry the call"},
                    {"waiting_for_desktop", true}, {"elapsed_ms", elapsed_ms}};
    return blocked_call_watch_.on_deadline(tool, elapsed_ms);
}

void CommandDispatcher::set_hang_recovery(HangRecovery hooks) {
    hang_recovery_ = std::move(hooks);
    blocked_call_watch_.set_probe(hang_recovery_.frontend ? hang::BlockedCallWatch::Probe(hang_recovery_.frontend)
                                                          : hang::BlockedCallWatch::Probe());
    // Win32 only: the COM objects are dropped on the COM thread after the call (after_external_end)
    blocked_call_watch_.set_end_sap_gui(hang_recovery_.end_sap_gui ? hang::BlockedCallWatch::EndSapGui(hang_recovery_.end_sap_gui)
                                                                   : hang::BlockedCallWatch::EndSapGui());
}

void CommandDispatcher::note_session_listing(const Result& listed) {
    if (!startup_policy_) return;
    const auto forget = [this] {
        other_entries_open_.reset();
        listed_sessions_ = -1;
        listed_for_default_.clear();
    };
    if (listed.status != Result::Status::Success || !listed.data.is_object()) {
        // SAP Logon not running is a fact (nothing open); any other failure leaves what is open unknown
        if (listed.error.is_object() && listed.error.value("code", std::string()) == "SAP_LOGON_NOT_RUNNING") {
            try { listed_for_default_ = startup_policy_().default_connection; } catch (...) { return forget(); }
            other_entries_open_ = false;
            listed_sessions_ = 0;
            return;
        }
        return forget();
    }
    const json connections = listed.data.value("connections", json::array());
    if (!connections.is_array()) return forget();
    std::string default_connection;
    try { default_connection = startup_policy_().default_connection; } catch (...) { return forget(); }
    bool other = false;
    int sessions = 0;
    for (const auto& connection : connections) {
        if (!connection.is_object()) continue;
        if (!sap::ConnectionLauncher::matches_connection_name(default_connection, connection.value("description", std::string())))
            other = true;
        const json listed_sessions = connection.value("sessions", json::array());
        if (listed_sessions.is_array()) sessions += static_cast<int>(listed_sessions.size());
    }
    other_entries_open_ = other;
    listed_sessions_ = sessions;
    listed_for_default_ = default_connection;
}

hang::RestartPermit CommandDispatcher::blocked_call_permit(const json& args, const CallContext& ctx) {
    hang::RestartPermit permit;
    json corrective = json::array();
    std::optional<int> sticky;
    if (const auto target = routing_state_->sticky_target(principal_key(ctx.principal))) sticky = target->connection;
    try {
        permit.reason = restart_refusal(args, ctx, false, false, corrective, sticky, true);
    } catch (...) {
        permit.reason = "restart_unavailable";
    }
    permit.allowed = permit.reason.empty();
    permit.corrective = corrective;
    permit.expected_session_windows = listed_sessions_;
    return permit;
}

void CommandDispatcher::set_client_info(const json& client_info) {
    client_info_ = client_info;
    std::string name, version;
    if (client_info.is_object()) {
        if (client_info.contains("name") && client_info["name"].is_string()) name = client_info["name"].get<std::string>();
        if (client_info.contains("version") && client_info["version"].is_string())
            version = client_info["version"].get<std::string>();
    }
    client_ = version.empty() ? name : name + "/" + version;
    if (client_.size() > 128) client_.resize(128);
}

void CommandDispatcher::set_rate_gate(std::function<bool(std::chrono::steady_clock::time_point)> gate) {
    rate_gate_ = std::move(gate);
}

const ToolSpec* CommandDispatcher::find_spec(const std::string& name) const {
    for (const auto& spec : specs_)
        if (spec.def.name == name) return &spec;
    return nullptr;
}

std::string format_slow_step_message(const std::string& step, const std::string& tool, const std::string& principal,
                                     long long elapsed_ms) {
    return "slow MCP step: step=" + step + " tool=" + tool + " principal=" + principal + " elapsed_ms=" + std::to_string(elapsed_ms);
}

void CommandDispatcher::note_step(const char* step, const std::string& tool, const std::string& principal,
                                  std::chrono::steady_clock::time_point started, long long& out_ms) const {
    const auto elapsed = std::chrono::steady_clock::now() - started;
    out_ms += std::chrono::duration_cast<std::chrono::milliseconds>(elapsed).count();
    if (elapsed < slow_step_threshold_) return;
    const long long ms = std::chrono::duration_cast<std::chrono::milliseconds>(elapsed).count();
    try {
        if (slow_step_reporter_) slow_step_reporter_(step, tool, principal, ms);
        else spdlog::warn("{}", format_slow_step_message(step, tool, principal, ms));
    } catch (...) {}
}

Result CommandDispatcher::invoke(const std::vector<std::string>& argv) {
    try {
        Result result = invoker_(argv);
        if (argv.size() >= 2 && argv[0] == "session" && argv[1] == "list") note_session_listing(result);
        return result;
    } catch (const std::exception& e) {
        return Result::fail("INTERNAL_ERROR", e.what());
    } catch (...) {
        return Result::fail("INTERNAL_ERROR", "Unknown failure while executing command");
    }
}

ToolResult CommandDispatcher::audited(const std::string& tool,
                                      const std::function<ToolResult(McpCallRecord&, std::string&)>& fn,
                                      const CallContext& ctx, std::string* code_out, McpCallRecord* record_out) {
    const auto started = std::chrono::steady_clock::now();
    McpCallRecord record;
    record.tool = tool;
    record.client = client_;
    record.read_only = policy_.read_only || ctx.principal.read_only;
    record.principal = ctx.principal.name;
    record.token_id = ctx.principal.id;
    record.remote_addr = ctx.principal.remote_addr;
    record.transport = transport_label(ctx.http);
    record.era = ctx.http ? (ctx.era == ProtocolEra::Stateless ? "stateless" : "legacy") : "";
    // a string id as it is (the gateway's ids are matched with its cloud audit), a number as its digits
    record.request_id = ctx.request_id.is_null()     ? std::string()
                        : ctx.request_id.is_string() ? ctx.request_id.get<std::string>()
                                                     : dump_compact(ctx.request_id);
    if (record.request_id.size() > 64) record.request_id.resize(64);

    std::string code;
    ToolResult result;
    const bool audit_blocked = policy_.audit_required && (!hook_ || mcp_audit_failed());
    if (audit_blocked) {
        code = "AUDIT_UNAVAILABLE";
        result = error_result(code, "The required audit trail is unavailable; no action was run. Retry after the audit trail recovers.");
    } else {
        try {
            result = fn(record, code);
        } catch (const std::exception& e) {
            result = error_result("INTERNAL_ERROR", e.what());
            code = "INTERNAL_ERROR";
        } catch (...) {
            result = error_result("INTERNAL_ERROR", "unexpected failure");
            code = "INTERNAL_ERROR";
        }
    }
    if (result.is_error && code.empty()) code = "ERROR";
    record.status = result.is_error ? "error" : "success";
    if (result.is_error) {
        if (record.error_code.empty()) record.error_code = code;
    } else {
        record.error_code.clear();
    }
    record.duration_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                             std::chrono::steady_clock::now() - started).count();
    if (hook_) {
        try { hook_(record); } catch (...) {}
        // Required-audit mode: the action already ran, but the model and user must learn that it
        // could not be recorded (mirrors the CLI's exit-code rule for --audit-required).
        if (policy_.audit_required && !audit_blocked && code != "AUDIT_UNAVAILABLE" && mcp_audit_failed()) {
            result = error_result("AUDIT_UNAVAILABLE",
                                  "The action was carried out but could not be recorded in the audit trail "
                                  "(audit is required). Tell the user and do not repeat the action.");
            code = "AUDIT_UNAVAILABLE";
        }
    }
    if (code_out) *code_out = result.is_error ? code : std::string();
    if (record_out) *record_out = record;
    return result;
}

ToolResult CommandDispatcher::run_single(const std::string& name, const json& args, const CallContext& ctx,
                                         std::string* code_out, McpCallRecord* record_out, bool rate_prepaid, bool batch_observation_required) {
    return audited(name, [&](McpCallRecord& record, std::string& code) { return execute_call(name, args, record, code, ctx, rate_prepaid, batch_observation_required); },
                   ctx, code_out, record_out);
}

std::optional<CommandDispatcher::CallRefusal> CommandDispatcher::admission_refusal(
    const ToolSpec* spec, const std::string& name, const json& args, const CallContext& ctx, bool selection_input, bool rate_prepaid) {
    const Principal& principal = ctx.principal;
    const PolicyDecision decision = selection_input ? PolicyDecision{} : check_call(*spec, args, policy_);
    if (!decision.allowed)
        return CallRefusal{decision.code.empty() ? "REFUSED" : decision.code,
                    decision.message.empty() ? "call refused by policy" : decision.message};

    // 2b. token authorization (scope, token read-only, SAP system, T-code); the stdio principal allows everything
    if (!auth::scope_allows(principal, spec->family, name))
        return CallRefusal{"SCOPE_DENIED", "token lacks the required scope for this tool"};
    if (owner_mode(ctx) && !owner_token_bound(policy_, principal))
        return CallRefusal{"OWNER_SESSION_UNAVAILABLE", "the requested SAP session is unavailable"};
    // Refuse exhausted tokens before doing a potentially slow SAP COM lookup.
    // The implicit batch preparation already paid for its first item.
    // Only that private execution path may reuse the allowance.
    if (!rate_prepaid) {
        const bool per_principal = principal.rate_per_minute > 0 || principal.name != "stdio";
        const int budget = principal.rate_per_minute > 0 ? principal.rate_per_minute : policy_.max_calls_per_minute;
        const bool rate_ok = per_principal ? keyed_limiter_->allow(principal_key(principal), budget, std::chrono::steady_clock::now())
                                           : (!rate_gate_ || rate_gate_(std::chrono::steady_clock::now()));
        if (!rate_ok)
            return CallRefusal{"RATE_LIMITED",
                        "too many tool calls (limit " + std::to_string(per_principal ? budget : policy_.max_calls_per_minute) +
                            " per minute)",
                        "wait a few seconds and retry, or combine steps with gui_batch"};
        if (const int family_limit = auth::rate_family_limit(principal, spec->family); family_limit > 0) {
            if (!keyed_limiter_->allow(principal_key(principal) + "|family:" + spec->family, family_limit, std::chrono::steady_clock::now()))
                return CallRefusal{"RATE_LIMITED",
                            "too many '" + spec->family + "' tool calls (family limit " + std::to_string(family_limit) + " per minute)",
                            "wait a few seconds and retry"};
        }
    }
    // These discovery responses contain other sessions/credentials and cannot be vouched for by the currently
    // selected session. Connection and session listings are verified row by row after execution.
    if (owner_mode(ctx) &&
        (name == "gui_credentials_list" ||
         (name == "gui_session_attach" && args.is_object() && !args.contains("session_id"))))
        return CallRefusal{"OWNER_IDENTITY_UNKNOWN", "the SAP identity for this call cannot be verified before execution"};
    if (owner_mode(ctx) && name == "gui_connection_list" &&
        args.is_object() && args.value("cleanup", false))
        return CallRefusal{"OWNER_IDENTITY_UNKNOWN", "connection cleanup is unavailable for owner-mode HTTP"};
    if (owner_mode(ctx) && name == "gui_session_launch") {
        if (policy_.owner_sap_identities.size() > 1 && !routing_state_->prelogin_capacity_available(principal.id))
            return CallRefusal{"OWNER_SESSION_UNAVAILABLE", "the endpoint has too many unfinished SAP logon windows"};
        const std::string requested = args.is_object() && args.contains("name") && args["name"].is_string()
            ? args["name"].get<std::string>() : std::string();
        const bool vouched = !requested.empty() && std::any_of(principal.connections.begin(), principal.connections.end(),
            [&](const std::string& pattern) { return auth::glob_match(pattern, requested); });
        if (!vouched) return CallRefusal{"OWNER_SESSION_UNAVAILABLE", "the SAP Logon entry is unavailable to this token"};
        if (args.is_object() && args.value("allow_sapshcut", false))
            return CallRefusal{"SESSION_CONTROL_UNAVAILABLE", "shortcut launch is unavailable for owner-mode HTTP"};
    }
    return std::nullopt;
}

bool CommandDispatcher::owner_target_visible(const Principal& principal, const auth::SessionTarget& target) const {
    return owner_identity_allowed(policy_, principal, target.identity()) &&
           (principal.sap_systems.empty() || auth::system_allowed(principal.sap_systems, target.system));
}

namespace {
/// Appends `note` as a new line to the first content item when that is text; false when there is none.
bool append_note(ToolResult& shaped, const std::string& note) {
    if (shaped.content.empty() || !shaped.content[0].is_object() || shaped.content[0].value("type", "") != "text") return false;
    shaped.content[0]["text"] = shaped.content[0]["text"].get<std::string>() + "\n" + note;
    return true;
}
}  // namespace

bool CommandDispatcher::recheck_transaction(const Principal& principal, const ToolSpec& spec, const std::string& name,
                                            const Result& result, McpCallRecord& record,
                                            const std::string& policy_state_key) {
    if (principal.tcodes.empty() || !facts_provider_ ||
        !(auth::acts_on_screen(spec.def.name) || name == "gui_transaction_start"))
        return false;
    bool tcode_left = false;
    std::string after;
    std::string after_program, after_screen, after_identity;
    std::optional<int> after_connection;
    // The connection the call ACTUALLY used (its result carries it), not the one resolved before the call: an automatic
    // single-connection resolution leaves record.connection empty.
    std::optional<int> used_connection = record.connection;
    if (result.status == Result::Status::Success && result.data.is_object() && result.data.contains("connection_id"))
        if (auto id = int_from_json(result.data["connection_id"])) used_connection = id;
    const auto facts_started = std::chrono::steady_clock::now();
    try {
        if (auto facts = facts_provider_(used_connection)) {
            after = auth::normalize_tcode(facts->transaction);
            after_program = facts->program;
            after_screen = facts->screen_number;
            after_identity = facts->session_identity;
            after_connection = facts->connection_id;
        }
    } catch (...) {}
    // A racing or misrouted facts lookup must not update another session's policy state.
    // Treat the facts as unknown while retaining the call's connection for conservative
    // initial-screen invalidation on that session.
    if (used_connection && after_connection && *used_connection != *after_connection) {
        after.clear();
        after_program.clear();
        after_screen.clear();
        after_identity.clear();
        after_connection.reset();
    } else if (!used_connection) used_connection = after_connection;
    const std::string post_state_key = !after_identity.empty() || used_connection
        ? session_policy_key(principal, after_identity, used_connection) : policy_state_key;
    note_step("facts_post", name, principal.name, facts_started, record.facts_post_ms);
    if (!after.empty()) {
        const bool allowed = std::any_of(principal.tcodes.begin(), principal.tcodes.end(),
                                         [&](const std::string& pat) { return auth::glob_match(pat, after); });
        if (!allowed) {
            tcode_left = true;
            set_tcode_blocked(post_state_key, true);
            if (used_connection) set_tcode_blocked(session_policy_key(principal, "", used_connection), true);
            record.tcode_left_allowlist = true;
            if (principal.allow_selection_input) set_initial_screen(post_state_key, std::nullopt);
        } else if (name == "gui_transaction_start" && result.status == Result::Status::Success) {
            set_tcode_blocked(post_state_key, false);
            if (used_connection) set_tcode_blocked(session_policy_key(principal, "", used_connection), false);
            // The screen the start ended on is the only one typing is allowed on (selection-input rule). Unknown
            // program/screen records nothing, so typing stays denied until a start with known facts succeeds.
            if (principal.allow_selection_input) {
                auth::InitialScreen screen{after, after_program, after_screen, used_connection, after_identity};
                set_initial_screen(post_state_key, screen.known() ? std::optional<auth::InitialScreen>(screen) : std::nullopt);
            }
        }
    }
    // Typing is only possible right after gui_transaction_start until the first navigation: any later call whose
    // post-call facts are uncertain (empty) or show another transaction/program/screen clears the record, so returning
    // to the initial screen later does NOT re-enable typing until gui_transaction_start runs again.
    if (principal.allow_selection_input && name != "gui_transaction_start") {
        const auto invalid = [&](const auth::InitialScreen& rec) {
            return after.empty() || after_program.empty() || after_screen.empty() ||
                after != rec.transaction || after_program != rec.program || after_screen != rec.screen_number;
        };
        if (auto rec = initial_screen(post_state_key); rec && invalid(*rec))
            set_initial_screen(post_state_key, std::nullopt);
        // A timed-out or misrouted post-call lookup can fall back to a connection key.
        // Invalidate the identity-keyed record checked before the call as well.
        if (post_state_key != policy_state_key)
            if (auto rec = initial_screen(policy_state_key); rec && invalid(*rec))
                set_initial_screen(policy_state_key, std::nullopt);
    }
    return tcode_left;
}

/// Owner mode: a session listing keeps only the sessions whose live identity (resolved again, or from the worker's
/// verified target) is the endpoint's and the token's; anything unverifiable is a refusal, never unfiltered data.
std::optional<CommandDispatcher::CallRefusal> CommandDispatcher::filter_owner_session_listing(
    Result& result, const Principal& principal, const std::function<bool()>& listing_interrupted) {
    if (listing_interrupted())
        return CallRefusal{"OWNER_IDENTITY_UNKNOWN", "the session list could not be verified in time"};
    if (result.status != Result::Status::Success || !result.data.is_object() ||
        !result.data.contains("connections") || !result.data["connections"].is_array() ||
        (!owner_session_listing_provider_ && !target_resolver_))
        return CallRefusal{"OWNER_IDENTITY_UNKNOWN", "the session list could not be verified against the endpoint owner's SAP identity"};
    json kept = json::array();
    long long total_sessions = 0;
    for (const auto& connection : result.data["connections"]) {
        if (listing_interrupted())
            return CallRefusal{"OWNER_IDENTITY_UNKNOWN", "the session list could not be verified in time"};
        if (!connection.is_object() || !connection.contains("sessions") || !connection["sessions"].is_array())
            return CallRefusal{"OWNER_IDENTITY_UNKNOWN", "the session list could not be verified against the endpoint owner's SAP identity"};
        std::map<std::string, json> groups;
        for (const auto& session : connection["sessions"]) {
            if (listing_interrupted())
                return CallRefusal{"OWNER_IDENTITY_UNKNOWN", "the session list could not be verified in time"};
            if (!session.is_object() || !session.contains("id") || !session["id"].is_string()) continue;
            TargetQuery query;
            query.session_id = session["id"].get<std::string>();
            auth::SessionTarget target;
            if (owner_session_listing_provider_) {
                if (!session.contains("verified_target") || !session["verified_target"].is_object()) continue;
                const auto& verified = session["verified_target"];
                if (!verified.contains("system") || !verified["system"].is_string() ||
                    !verified.contains("user") || !verified["user"].is_string() ||
                    !verified.contains("connection_name") || !verified["connection_name"].is_string()) continue;
                target.system = verified["system"].get<std::string>();
                target.user = verified["user"].get<std::string>();
                target.connection_name = verified["connection_name"].get<std::string>();
            } else {
                try { target = target_resolver_(query); } catch (...) { target.ambiguous = true; }
            }
            if (listing_interrupted())
                return CallRefusal{"OWNER_IDENTITY_UNKNOWN", "the session list could not be verified in time"};
            const bool startup_prelogin = preparing_startup_ && target.user.empty() &&
                !preparing_startup_->default_connection.empty() &&
                sap::ConnectionLauncher::matches_connection_name(preparing_startup_->default_connection, target.connection_name);
            if (target.ambiguous || target.system.empty() || (target.user.empty() && !startup_prelogin)) continue;
            if (!startup_prelogin && !owner_target_visible(principal, target)) continue;
            // A foreign, expired or unclaimed login window must not prevent
            // this token from launching its own authorized session. Recheck
            // the exact live generation when using any retained claim below.
            if (startup_prelogin && policy_.owner_sap_identities.size() > 1) {
                const auto claim = routing_state_->owned_prelogin_target(principal.id, query.session_id);
                if (!claim) continue;
                std::optional<audit::SapFacts> live;
                try { if (facts_provider_) live = facts_provider_(claim->connection); } catch (...) {}
                // Prune only a proven replacement. Unknown facts retain the
                // fail-closed selection; never adopt a reused raw SAP id.
                if (live && live->connection_id == claim->connection && !live->session_identity.empty() &&
                    live->session_identity != claim->session_identity) {
                    routing_state_->finish_prelogin(principal.id, claim->connection, claim->session_identity);
                    continue;
                }
            }
            // Enumeration metadata may describe an earlier occupant of a reused SAP session ID.
            // Only return the ID that was resolved and metadata from that live resolution.
            if (!groups.count(target.connection_name)) groups[target.connection_name] = json::array();
            json visible_session = {{"id", query.session_id}};
            // the session's own state from the listing (crew review of #174): the code only, never a dialog's text
            if (session.value("connection_broken", false)) visible_session["connection_broken"] = true;
            if (session.contains("blocked_by") && session["blocked_by"].is_object() && session["blocked_by"].contains("code") &&
                session["blocked_by"]["code"].is_string())
                visible_session["blocked_by"] = {{"code", session["blocked_by"]["code"]}};
            // Internal preparation needs authenticated readiness metadata. Use only
            // the just-verified target; keep ordinary client listings minimal.
            if (preparing_startup_) {
                const auto separator = target.system.find('/');
                if (separator == std::string::npos) continue;
                visible_session["system"] = target.system.substr(0, separator);
                visible_session["client"] = target.system.substr(separator + 1);
                visible_session["user"] = target.user;
            }
            groups[target.connection_name].push_back(std::move(visible_session));
            ++total_sessions;
        }
        for (auto& [connection_name, sessions] : groups) {
            json visible = {{"sessions", std::move(sessions)}};
            visible["session_count"] = visible["sessions"].size();
            if (!connection_name.empty()) visible["description"] = connection_name;
            kept.push_back(std::move(visible));
        }
    }
    if (listing_interrupted())
        return CallRefusal{"OWNER_IDENTITY_UNKNOWN", "the session list could not be verified in time"};
    const auto total_connections = kept.size();
    result.data = {{"connections", std::move(kept)}, {"total_connections", total_connections},
                   {"total_sessions", total_sessions}};
    result.diagnostics = json();
    return std::nullopt;
}

/// Owner mode: a connection listing (and the owner doctor) keeps only the saved connections whose live facts and
/// identity match the endpoint's and the token's, within the listing budget.
std::optional<CommandDispatcher::CallRefusal> CommandDispatcher::filter_owner_connection_listing(
    Result& result, const std::string& name, const Principal& principal, const std::function<bool()>& listing_interrupted) {
    if (listing_interrupted())
        return CallRefusal{"OWNER_IDENTITY_UNKNOWN", "the connection list could not be verified in time"};
    if (result.status != Result::Status::Success || !result.data.is_object() ||
        !result.data.contains("connections") || !result.data["connections"].is_array() ||
        !facts_provider_ || !target_resolver_)
        return CallRefusal{"OWNER_IDENTITY_UNKNOWN", "the connection list could not be verified against the endpoint owner's SAP identity"};
    // A busy SAP window can hold a facts probe for five seconds. The snapshot
    // itself performs no COM validation; this budget covers the full listing.
    json kept = json::array();
    for (const auto& row : result.data["connections"]) {
        if (listing_interrupted())
            return CallRefusal{"OWNER_IDENTITY_UNKNOWN", "the connection list could not be verified in time"};
        if (!row.is_object())
            return CallRefusal{"OWNER_IDENTITY_UNKNOWN", "the connection list could not be verified against the endpoint owner's SAP identity"};
        const auto id = row.contains("id") ? int_from_json(row["id"]) : std::nullopt;
        if (!id || *id < 0 ||
            !row.contains("session_id") || !row["session_id"].is_string() ||
            !row.contains("server_session_key") || !row["server_session_key"].is_string() ||
            !row.contains("cache_generation") || !row["cache_generation"].is_string()) continue;
        const std::string session_id = row["session_id"].get<std::string>();
        const std::string key = row["server_session_key"].get<std::string>();
        const std::string generation = row["cache_generation"].get<std::string>();
        if (session_id.empty() || key.empty() || generation.empty()) continue;
        std::optional<audit::SapFacts> facts;
        auth::SessionTarget target;
        target.ambiguous = true;
        try {
            facts = facts_provider_(*id);
            if (!listing_interrupted())
                target = target_resolver_(TargetQuery{"", "", *id});
        } catch (...) { continue; }
        if (listing_interrupted())
            return CallRefusal{"OWNER_IDENTITY_UNKNOWN", "the connection list could not be verified in time"};
        if (!facts || facts->connection_id != id ||
            facts->session_identity != session_id + "|" + key + "|" + generation ||
            facts->system.empty() || facts->client.empty() || facts->user.empty() ||
            target.ambiguous || target.system != facts->system + "/" + facts->client ||
            target.user != facts->user || target.connection_name.empty()) continue;
        if (!owner_target_visible(principal, target)) continue;
        kept.push_back({{"id", *id}, {"session_id", session_id},
                        {"description", target.connection_name}, {"valid", true}});
    }
    const auto count = kept.size();
    result.data = {{"connections", std::move(kept)}, {"count", count}};
    result.diagnostics = json();
    if (name == "gui_doctor") {
        if (!auth::filter_listing_for_connections(principal, "gui_connection_list", result))
            return CallRefusal{"OWNER_IDENTITY_UNKNOWN", "the owner diagnostic could not be filtered"};
        const auto visible_count = result.data["count"].get<size_t>();
        const bool ready = visible_count > 0;
        result.data = {{"overall_health", ready ? "ok" : "warning"},
                       {"checks", json::array({{{"name", "owner_connections"},
                                                {"status", ready ? "pass" : "warn"},
                                                {"message", ready ? "An allowed SAP connection is ready" :
                                                                    "No allowed SAP connection is ready"},
                                                {"count", visible_count}}})}};
    }
    return std::nullopt;
}

/// stdio and link: a call that finds no saved connection attaches to the only open SAP GUI session and runs again
/// (`retry`), so the first gui_screen_read works without a gui_session_attach. Several or no sessions: an error.
void CommandDispatcher::auto_attach_and_retry(Result& result, const std::string& name, const Principal& principal,
                                              McpCallRecord& record, const std::function<Result()>& retry) {
    const Result listed = invoke({"session", "list"});
    const json sessions = listed.status == Result::Status::Success ? open_sessions(listed) : json::array();
    if (listed.status != Result::Status::Success) {
        // keep NO_CONNECTIONS: SAP GUI could not be asked
    } else if (sessions.empty()) {
        result = Result::fail("NO_SESSIONS", "no SAP GUI session is open on this desktop");
    } else if (sessions.size() > 1) {
        result = Result::fail("MULTIPLE_SESSIONS", std::to_string(sessions.size()) +
                                                     " SAP GUI sessions are open and none is attached. Sessions: " +
                                                     dump_compact(sessions));
    } else {
        const std::string session_id = sessions[0].value("session_id", "");
        Result attached = invoke({"session", "attach", "--session-id", session_id});
        if (attached.status != Result::Status::Success) {
            result = attached;
        } else {
            if (attached.data.is_object() && attached.data.contains("connection_file_id"))
                if (auto id = int_from_json(attached.data["connection_file_id"])) {
                    set_sticky_connection(principal_key(principal), *id, "");
                    record.connection = id;
                }
            spdlog::info("{}: attached to the only open SAP GUI session {}", name, session_id);
            result = retry();
        }
    }
}

namespace {

// The per-call RAII scopes of execute_call: each puts a handler setting in place for one call and back afterwards,
// also when the invocation throws or a CALL_TIMEOUT unwinds it.

struct ReadOnlyScope {
    const CommandDispatcher::ReadOnlyOverride& hook;
    bool server_value;
    bool active;
    ReadOnlyScope(const CommandDispatcher::ReadOnlyOverride& h, bool apply, bool value, bool server)
        : hook(h), server_value(server), active(apply && static_cast<bool>(h)) {
        if (active) hook(value);
    }
    ~ReadOnlyScope() {
        if (active) { try { hook(server_value); } catch (...) {} }
    }
};

struct SelectionScope {
    const CommandDispatcher::SelectionInputOverride& hook;
    bool active;
    SelectionScope(const CommandDispatcher::SelectionInputOverride& h, bool apply, const std::string& program, const std::string& screen)
        : hook(h), active(apply && static_cast<bool>(h)) {
        if (active) hook(true, program, screen);
    }
    ~SelectionScope() {
        if (active) { try { hook(false, std::string(), std::string()); } catch (...) {} }
    }
};

}  // namespace

struct CommandDispatcher::LeaseWriteScope {
    std::shared_ptr<SessionLeases> leases;
    std::string session, token, id;
    bool active = false;
    ~LeaseWriteScope() {
        if (active) leases->end_write(session, token, id, SessionLeases::Clock::now());
    }
};

namespace {

struct OwnerSessionScope {
    const CommandDispatcher::OwnerSessionOverride& hook;
    bool active;
    OwnerSessionScope(const CommandDispatcher::OwnerSessionOverride& h, const std::optional<audit::SapFacts>& facts)
        : hook(h), active(static_cast<bool>(facts) && static_cast<bool>(h)) {
        if (active) hook(facts->session_identity, sap_identity(*facts));
    }
    ~OwnerSessionScope() {
        if (active) { try { hook("", ""); } catch (...) {} }
    }
};

/// Installs a target guard through its override for one call and removes it again.
template <typename Override, typename Guard>
struct GuardScope {
    const Override& hook;
    bool active;
    GuardScope(const Override& override, Guard guard)
        : hook(override), active(static_cast<bool>(override) && static_cast<bool>(guard)) {
        if (active) hook(std::move(guard));
    }
    ~GuardScope() { if (active) { try { hook({}); } catch (...) {} } }
};

}  // namespace

/// execute_call, owner mode, gui_session_login: the target must be a known pre-logon session (owned by this principal
/// when the endpoint has several identities); its window lane is reserved, the probe gate taken, the token
/// re-authorized after the wait and the session re-read unchanged. Sets record.connection, login_pre_facts and
/// login_lane_reservation.
std::optional<CommandDispatcher::CallRefusal> CommandDispatcher::reserve_owner_login(
    const Principal& principal, const std::optional<audit::SapFacts>& live_facts, McpCallRecord& record,
    const CallContext& ctx, std::optional<audit::SapFacts>& login_pre_facts, std::shared_ptr<void>& login_lane_reservation,
    const std::function<bool()>& acquire_control_probe_gate) {
    const bool known = live_facts && live_facts->connection_id && !live_facts->system.empty() &&
        !live_facts->session_identity.empty() && live_facts->user.empty() &&
        (!record.connection || *record.connection == *live_facts->connection_id);
    if (!known) return CallRefusal{"OWNER_SESSION_UNAVAILABLE", "the requested SAP logon session is unavailable"};
    if (policy_.owner_sap_identities.size() > 1 &&
        !routing_state_->owns_prelogin(principal.id, *live_facts->connection_id, live_facts->session_identity))
        return CallRefusal{"OWNER_SESSION_UNAVAILABLE", "the requested SAP logon session is unavailable"};
    record.connection = live_facts->connection_id;
    login_pre_facts = live_facts;
    const std::string lane_key = window_lane_key(live_facts->session_identity);
    if (lane_key.empty() || !login_lane_reserver_)
        return CallRefusal{"OWNER_SESSION_UNAVAILABLE", "the SAP logon session cannot be reserved"};
    try { login_lane_reservation = login_lane_reserver_(lane_key, ctx.cancelled); } catch (...) {}
    if (!login_lane_reservation || (ctx.cancelled && ctx.cancelled()))
        return CallRefusal{"SESSION_ROUTE_UNAVAILABLE", "the SAP logon session is busy or unavailable"};
    if (!acquire_control_probe_gate())
        return CallRefusal{"SESSION_ROUTE_UNAVAILABLE", "SAP admission probes are busy"};
    bool authorized_after_wait = false;
    try { authorized_after_wait = ctx.reauthorize && ctx.reauthorize(); } catch (...) {}
    if (!authorized_after_wait)
        return CallRefusal{"TOKEN_CHANGED", "authorization changed while waiting for the SAP logon session"};
    std::optional<audit::SapFacts> reserved_facts;
    try { reserved_facts = facts_provider_(*record.connection); } catch (...) {}
    if (!reserved_facts || reserved_facts->connection_id != login_pre_facts->connection_id ||
        reserved_facts->session_identity != login_pre_facts->session_identity ||
        reserved_facts->system != login_pre_facts->system || !reserved_facts->user.empty())
        return CallRefusal{"OWNER_SESSION_UNAVAILABLE", "the SAP logon session changed while waiting"};
    if (policy_.owner_sap_identities.size() > 1 &&
        !routing_state_->owns_prelogin(principal.id, *reserved_facts->connection_id,
                                       reserved_facts->session_identity))
        return CallRefusal{"OWNER_SESSION_UNAVAILABLE", "the requested SAP logon session is unavailable"};
    return std::nullopt;
}

/// execute_call, HTTP with several owner identities, gui_session_disconnect close_session=true on a pre-logon session
/// this principal claimed: the session must still be that one, its saved connection allowed for the token and its
/// system granted by an owner identity. Sets current_system to the granted SYSTEM/CLIENT.
std::optional<CommandDispatcher::CallRefusal> CommandDispatcher::admit_prelogin_close(
    const Principal& principal, const std::optional<audit::SapFacts>& live_facts, const McpCallRecord& record,
    std::optional<std::string>& current_system) {
    if (!live_facts || live_facts->connection_id != record.connection ||
        live_facts->system.empty() || !live_facts->user.empty() ||
        live_facts->session_identity.empty() ||
        !routing_state_->owns_prelogin(principal.id, *record.connection, live_facts->session_identity))
        return CallRefusal{"OWNER_SESSION_UNAVAILABLE", "the requested SAP session is unavailable"};
    auth::SessionTarget target;
    target.ambiguous = true;
    try { if (target_resolver_) target = target_resolver_(TargetQuery{"", "", record.connection}); }
    catch (...) {}
    const bool connection_allowed = !target.ambiguous && !target.connection_name.empty() &&
        std::any_of(principal.connections.begin(), principal.connections.end(), [&](const std::string& pattern) {
            return auth::glob_match(pattern, target.connection_name);
        });
    std::string granted_system_client;
    for (const auto& identity : policy_.owner_sap_identities) {
        if (!owner_identity_allowed(policy_, principal, identity) ||
            identity.rfind(live_facts->system + "/", 0) != 0) continue;
        const auto second = identity.find('/', live_facts->system.size() + 1);
        if (second == std::string::npos) continue;
        const std::string candidate = identity.substr(0, second);
        if (!principal.sap_systems.empty() && !auth::system_allowed(principal.sap_systems, candidate)) continue;
        granted_system_client = candidate;
        break;
    }
    if (!connection_allowed || granted_system_client.empty())
        return CallRefusal{"OWNER_SESSION_UNAVAILABLE", "the requested SAP session is unavailable"};
    current_system = granted_system_client;
    return std::nullopt;
}

/// execute_call: gui_session_lease (acquire, renew, release) on the owner session checked before the call; a granted
/// lease is withdrawn again when the session changed meanwhile. `fail` maps and records the refusal codes.
ToolResult CommandDispatcher::run_session_lease(const ToolSpec& spec, const json& args, const Principal& principal,
                                                McpCallRecord& record, const std::optional<audit::SapFacts>& owner_pre_facts,
                                                const CallContext& ctx, const RefuseCall& fail) {
    const std::string name = "gui_session_lease";
    const auto refuse = [&](const std::string& code, const std::string& message) { return fail(code, message, ""); };
    try { (void)spec.build_argv(args, policy_); }
    catch (const std::exception& e) { return refuse("INVALID_ARGUMENT", e.what()); }
    record.command = "session lease";
    if (!owner_mode(ctx) || !owner_pre_facts ||
        principal.id.empty() || !session_leases_)
        return refuse("LEASE_UNAVAILABLE", "session leases require authenticated owner-mode HTTP");
    const std::string action = args.at("action").get<std::string>();
    const std::string id = args.value("lease_id", std::string());
    const std::string& key = owner_pre_facts->session_identity;
    const auto now = SessionLeases::Clock::now();
    if (action == "release") {
        if (!session_leases_->release(key, principal.id, id))
            return refuse("LEASE_NOT_HELD", "the lease is unavailable or no longer held by this token");
        ToolResult out;
        out.structured = json{{"status", "released"}};
        out.content.push_back(json{{"type", "text"}, {"text", out.structured->dump()}});
        return out;
    }
    const LeaseResult lease = action == "acquire" ? session_leases_->acquire(key, principal.id, now)
        : session_leases_->renew(key, principal.id, id, now);
    if (lease.status != LeaseStatus::Granted)
        return refuse(lease.status == LeaseStatus::HeldByOther ? "LEASE_HELD" : "LEASE_NOT_HELD",
                    "the requested SAP session lease is unavailable");
    std::optional<audit::SapFacts> current;
    const auto post_started = std::chrono::steady_clock::now();
    try { current = facts_provider_(record.connection); } catch (...) {}
    note_step("facts_post", name, principal.name, post_started, record.facts_post_ms);
    if (!current || current->connection_id != owner_pre_facts->connection_id ||
        current->session_identity != key || current->system != owner_pre_facts->system ||
        current->client != owner_pre_facts->client || current->user != owner_pre_facts->user) {
        session_leases_->retire_session(key);
        return refuse("OWNER_IDENTITY_UNKNOWN", "the SAP session changed while its lease was being acquired");
    }
    ToolResult out;
    out.structured = json{{"status", "granted"}, {"lease_id", lease.lease_id},
                          {"expires_in_seconds", std::max<long long>(0,
                              std::chrono::duration_cast<std::chrono::seconds>(lease.expires_at - now).count())}};
    out.content.push_back(json{{"type", "text"}, {"text", out.structured->dump()}});
    return out;
}

/// execute_call, owner mode, after a successful gui_session_login: the authenticated session must be the reserved
/// pre-logon one, with the anticipated system, client and user, and still allowed for the token. Sets record.sap and
/// finishes the pre-logon claim.
std::optional<CommandDispatcher::CallRefusal> CommandDispatcher::verify_owner_login_outcome(
    const Principal& principal, const json& args, McpCallRecord& record, const std::optional<audit::SapFacts>& login_pre_facts,
    const std::optional<audit::SapFacts>& anticipated_login) {
    const std::string name = "gui_session_login";
    std::optional<audit::SapFacts> authenticated;
    try { authenticated = facts_provider_(record.connection); } catch (...) {}
    auth::SessionTarget target;
    target.ambiguous = true;
    try { target = target_resolver_(TargetQuery{"", "", record.connection}); } catch (...) {}
    if (!anticipated_login || !authenticated || !authenticated->connection_id ||
        authenticated->connection_id != login_pre_facts->connection_id ||
        !login_identity_transition_allowed(login_pre_facts->session_identity, authenticated->session_identity, true) ||
        authenticated->system != anticipated_login->system ||
        authenticated->client != anticipated_login->client ||
        !sap_user_matches(authenticated->user, anticipated_login->user) ||
        target.ambiguous || target.system != authenticated->system + "/" + authenticated->client ||
        target.user != authenticated->user ||
        !auth::authorize_session_target(principal, name, args, target).allowed)
        return CallRefusal{"OUTCOME_UNKNOWN", "SAP login may have completed, but the authenticated session could not be verified; inspect the session or attach it again before retrying"};
    record.sap = *authenticated;
    if (policy_.owner_sap_identities.size() > 1)
        routing_state_->finish_prelogin(principal.id, *login_pre_facts->connection_id,
                                        login_pre_facts->session_identity);
    return std::nullopt;
}

/// execute_call, owner mode, after gui_session_launch: the new window must be the saved connection's, on the checked
/// system (and client/user), and admitted by the launch guard; a pre-logon window is bound to the token when the
/// endpoint has several identities. A failed verification removes the saved connection again. A launch whose logon
/// did not complete is reported as LOGIN_NOT_COMPLETED / OUTCOME_UNKNOWN with only the saved connection's id.
std::optional<CommandDispatcher::CallRefusal> CommandDispatcher::verify_owner_launch_outcome(
    Result& result, const Principal& principal, McpCallRecord& record,
    const std::optional<audit::SapFacts>& checked_launch_facts, const LaunchTargetGuard& owner_launch_guard) {
    const json& launch_data = result.status == Result::Status::Success ? result.data
        : result.error.is_object() && result.error.contains("launch") ? result.error["launch"] : result.data;
    const auto id = launch_data.is_object() && launch_data.contains("connection_file_id")
        ? int_from_json(launch_data["connection_file_id"]) : std::nullopt;
    const auto rollback = [&] {
        if (id && launch_rollback_override_) {
            try {
                if (!launch_rollback_override_(*id))
                    spdlog::error("owner launch rollback did not remove saved connection {}", *id);
            }
            catch (const std::exception& e) {
                spdlog::error("owner launch rollback failed for saved connection {}: {}", *id, e.what());
            }
            catch (...) { spdlog::error("owner launch rollback failed for saved connection {}", *id); }
        }
    };
    if (result.status != Result::Status::Success && !id) {
        // SAP Logon missing is a fact about this desktop, not about anyone's session: say what to fix.
        if (result.error.is_object() && result.error.value("code", "") == "SAP_LOGON_NOT_RUNNING")
            return CallRefusal{"SAP_LOGON_NOT_RUNNING", result.error.value("message", "SAP Logon is not running"), result.error.value("hint", "")};
        return CallRefusal{"OWNER_SESSION_UNAVAILABLE", "the requested SAP connection is unavailable"};
    }
    const std::string session = launch_data.is_object() && launch_data.contains("session_id") &&
        launch_data["session_id"].is_string() ? launch_data["session_id"].get<std::string>() : std::string();
    if (!id || session.empty() || !checked_launch_facts || !facts_provider_ || !target_resolver_) {
        rollback();
        return CallRefusal{"OUTCOME_UNKNOWN", "the launched SAP window could not be verified; inspect it before retrying"};
    }
    record.connection = id;
    std::optional<audit::SapFacts> launched;
    try { launched = facts_provider_(*id); } catch (...) {}
    auth::SessionTarget target;
    target.ambiguous = true;
    try { target = target_resolver_(TargetQuery{"", "", *id}); } catch (...) {}
    const audit::SapFacts initial = *checked_launch_facts;
    if (!launched || launched->connection_id != id ||
        launched->session_identity.rfind(session + "|", 0) != 0 ||
        launched->system != initial.system ||
        (!initial.client.empty() && launched->client != initial.client &&
         !(initial.user.empty() && initial.client == "000" && initial.transaction == "S000")) ||
        (!initial.user.empty() && launched->user != initial.user) ||
        target.ambiguous || !owner_launch_guard(*launched, target.connection_name)) {
        rollback();
        return CallRefusal{"OUTCOME_UNKNOWN", "the launched SAP window could not be verified; inspect it before retrying"};
    }
    if (policy_.owner_sap_identities.size() > 1) {
        if (launched->user.empty()) {
            if (!routing_state_->bind_prelogin(principal.id, *id, launched->session_identity)) {
                rollback();
                return CallRefusal{"OWNER_SESSION_UNAVAILABLE", "the SAP logon window could not be reserved for this token"};
            }
        } else if (result.status != Result::Status::Success) {
            rollback();
            return CallRefusal{"OUTCOME_UNKNOWN", "the launched SAP login outcome is unknown; inspect it before retrying"};
        }
    }
    record.sap = *launched;
    if (result.status != Result::Status::Success) {
        const std::string prior_code = result.error.is_object() && result.error.contains("code") &&
            result.error["code"].is_string() ? result.error["code"].get<std::string>() : std::string();
        const bool unknown = prior_code == "OUTCOME_UNKNOWN";
        result.error = {{"code", unknown ? "OUTCOME_UNKNOWN" : "LOGIN_NOT_COMPLETED"},
                        {"message", unknown
                            ? "SAP login may have completed; inspect the saved connection before retrying"
                            : "SAP login did not complete; use gui_session_login on the saved connection"},
                        {"connection_file_id", *id}};
        result.data = json::object();
        result.diagnostics = json::object();
    }
    return std::nullopt;
}

/// After a successful single-field gui_element_fill shortly after another one: a hint to pass all fields at once.
void CommandDispatcher::hint_single_fills(Result& result) {
    const long long now = std::chrono::duration_cast<std::chrono::milliseconds>(
                              std::chrono::steady_clock::now().time_since_epoch()).count();
    const long long previous = last_single_fill_ms_.exchange(now);
    if (previous > 0 && now - previous < 120000)
        result.data["hint"] = "to enter several fields, pass them all in ONE gui_element_fill call: "
                              "fields=[{element, value}, ...], optionally then_key enter or f8";
}

/// gui_screen_read changes_only (default true): remember the read per caller, connection and read options and answer
/// the changes since the caller's previous read of the same screen. Fills are noted so their values are not marked
/// set_by_sap. Reads with projection=refs are left alone (their elements become references).
void CommandDispatcher::remember_screen_read(Result& result, const std::string& name, const json& args,
                                             const Principal& principal) {
    if (result.status != Result::Status::Success || !result.data.is_object() || !args.is_object()) return;
    // the connection the call used: the result says it; a result that does not falls back to the call's argument
    const std::string connection = result.data.contains("connection_id") ? result.data["connection_id"].dump()
                                   : args.contains("connection")          ? args["connection"].dump()
                                                                          : std::string();
    const std::string scope = principal_key(principal) + "\n" + connection;   // fills and reads of this caller
    if (name == "gui_element_fill") {
        std::vector<std::string> ids;
        for (const char* key : {"element", "id", "element_id"})
            if (args.contains(key) && args[key].is_string()) ids.push_back(args[key].get<std::string>());
        if (args.contains("fields") && args["fields"].is_array())
            for (const auto& field : args["fields"])
                for (const char* key : {"element", "id", "element_id"})
                    if (field.is_object() && field.contains(key) && field[key].is_string()) ids.push_back(field[key].get<std::string>());
        screen_reads_->note_filled(scope, ids);
        return;
    }
    if (name != "gui_screen_read" || args.value("projection", std::string("full")) == "refs") return;
    json options = args;
    options.erase("changes_only");
    options.erase("connection");
    // The SAP session the read came from, as the read itself names it (system, client, user and the session path of
    // screen_id): a connection id reused for another logon starts over with whole reads. No extra SAP or facts call.
    std::string session = result.data.value("system", std::string()) + "/" + result.data.value("client", std::string()) +
                          "/" + result.data.value("user", std::string());
    const std::string screen_id = result.data.value("screen_id", std::string());
    if (const auto wnd = screen_id.rfind("/wnd["); wnd != std::string::npos) session += "/" + screen_id.substr(0, wnd);
    const bool changes_only = !args.contains("changes_only") || args["changes_only"] != false;
    result.data = screen_reads_->answer(scope, session + "\n" + options.dump(), result.data, changes_only);
}

/// Owner-mode gui_screen_read: when the screen is still the one checked before the call, the result carries its
/// screen guard (the client passes it back as expected_screen_guard).
void CommandDispatcher::attach_screen_guard(ToolResult& shaped, const McpCallRecord& record,
                                            const audit::SapFacts& owner_pre_facts) {
    std::optional<audit::SapFacts> current;
    try { current = facts_provider_(record.connection); } catch (...) {}
    if (current && current->connection_id == owner_pre_facts.connection_id &&
        current->session_identity == owner_pre_facts.session_identity) {
        const std::string guard = screen_guard_for(*current);
        if (!guard.empty() && guard == screen_guard_for(owner_pre_facts)) {
            if (!shaped.structured || !shaped.structured->is_object()) {
                // A text (Markdown) result has no structured part. Clients such as Claude Code hand
                // structuredContent to the model when it is present, so a guard-only object would hide the
                // screen: carry the text along.
                std::string text;
                for (const auto& item : shaped.content)
                    if (item.is_object() && item.value("type", "") == "text") text += item.value("text", "");
                shaped.structured = json::object();
                (*shaped.structured)["text"] = text;
            }
            (*shaped.structured)["screen_guard"] = guard;
        }
    }
}

/// The call ended outside the token's T-code allowlist: say so in the text and the structured result.
void CommandDispatcher::mark_tcode_left(ToolResult& shaped) {
    const std::string warning = "WARNING tcode_left_allowlist: this call ended outside the token's allowed transactions; "
                                "further screen calls are denied until gui_transaction_start opens an allowed transaction.";
    if (!append_note(shaped, warning)) shaped.content.push_back(json{{"type", "text"}, {"text", warning}});
    if (!shaped.structured || !shaped.structured->is_object()) shaped.structured = json::object();
    (*shaped.structured)["tcode_left_allowlist"] = true;
}

/// 8. sticky default connection: an attach or launch makes its saved connection the default of the principal (in
/// owner mode only with a known session identity) and says so.
void CommandDispatcher::remember_sticky_connection(ToolResult& shaped, const Result& result, McpCallRecord& record,
                                                   const CallContext& ctx) {
    // Startup binds its final authenticated identity only after the original task is admitted.
    if (preparing_startup_) return;
    if (auto id = int_from_json(result.data["connection_file_id"])) {
        std::string identity, sap_identity;  // sap_identity: a closed default re-attaches only to this user
        if (facts_provider_) {
            try {
                const auto facts = facts_provider_(*id);
                if (facts && facts->connection_id == *id) {
                    identity = facts->session_identity;
                    if (!facts->system.empty() && !facts->client.empty() && !facts->user.empty())
                        sap_identity = facts->system + "/" + facts->client + "/" + facts->user;
                }
            } catch (...) {}
        }
        const bool stored = !owner_mode(ctx) || !identity.empty();
        if (stored)
            set_sticky_connection(principal_key(ctx.principal), *id, std::move(identity), std::move(sap_identity));
        record.connection = id;
        if (stored) {
            const std::string note = "connection " + std::to_string(*id) +
                                     " is now the default for later calls that omit `connection`.";
            append_note(shaped, note);
        }
    }
}

/// stdio and link (auto_attach): the default connection's session is gone. Attach to the only open SAP GUI session
/// when its system/client/user is `recorded` ("SYS/CLIENT/USER"), make it the default bound to that session and
/// return its connection id; nullopt: nothing attached. Without that verified, logged-on identity (`recorded` empty: a
/// file of an older version; "SYS/CLIENT/": only the system and client must match; or nobody logged on in the
/// session) only a read-only tool re-attaches: a change is refused and `reattach_refused` says so. `reattach_note`
/// is what the result says when a default connection was re-attached.
std::optional<int> CommandDispatcher::reattach_only_session_for(const ToolSpec& spec, const std::string& name,
                                                                const Principal& principal, const std::string& recorded,
                                                                const std::string& stale_id, std::string& reattach_note,
                                                                bool& reattach_refused, std::size_t* open_count,
                                                                const Result* already_listed) {
    const Result listed = already_listed ? *already_listed : invoke({"session", "list"});
    const json sessions = listed.status == Result::Status::Success ? open_sessions(listed) : json::array();
    if (open_count) *open_count = sessions.size();
    if (sessions.size() != 1) {
        spdlog::info("{}: saved connection {} is stale and {} SAP GUI sessions are open; not re-attached",
                     name, stale_id, sessions.size());
        return std::nullopt;
    }
    const std::string session_id = sessions[0].value("session_id", "");
    const json candidate = listed_session(listed, session_id);
    const std::string live = sap_identity_of(candidate);
    const bool recorded_user = !recorded.empty() && recorded.back() != '/';
    if (recorded_user ? live != recorded : (!recorded.empty() && live.rfind(recorded, 0) != 0)) {
        spdlog::warn("{}: saved connection {} ({}) is stale; the only open SAP session {} is {}: not re-attached",
                     name, stale_id, recorded, session_id, live);
        return std::nullopt;
    }
    const bool verified = recorded_user && !identity_field(candidate, "user").empty();
    if (!verified && !reads_only(spec)) {
        spdlog::warn("{}: saved connection {} ({}) is stale; the only open SAP session {} ({}) is not verified as the "
                     "same logged-on SAP user: not re-attached for a change", name, stale_id,
                     recorded.empty() ? "no SAP system/client/user recorded" : recorded, session_id, live);
        reattach_refused = true;
        return std::nullopt;
    }
    if (!verified)
        spdlog::warn("{}: saved connection {} ({}) is stale; re-attaching the only open SAP session {} ({}) "
                     "for a read only", name, stale_id, recorded.empty() ? "no SAP system/client/user recorded" : recorded,
                     session_id, live);
    const Result attached = invoke({"session", "attach", "--session-id", session_id});
    std::optional<int> id;
    if (attached.status == Result::Status::Success && attached.data.is_object() &&
        attached.data.contains("connection_file_id"))
        id = int_from_json(attached.data["connection_file_id"]);
    if (!id) {
        spdlog::warn("{}: re-attaching to SAP session {} failed", name, session_id);
        return std::nullopt;
    }
    std::string session_identity, sap_identity;
    if (facts_provider_) {
        try {
            const auto facts = facts_provider_(*id);
            if (facts && facts->connection_id == *id) {
                session_identity = facts->session_identity;
                if (!facts->system.empty() && !facts->client.empty() && !facts->user.empty())
                    sap_identity = facts->system + "/" + facts->client + "/" + facts->user;
            }
        } catch (...) {}
    }
    set_sticky_connection(principal_key(principal), *id, session_identity, sap_identity);
    spdlog::info("{}: saved connection {} was stale; re-attached to the only open SAP session {} ({}), now connection {}",
                 name, stale_id, session_id, live, *id);
    reattach_note = "note: the saved SAP connection " + stale_id + " had closed; re-attached to the only open SAP session (" +
                    live + "), now connection " + std::to_string(*id) + ".";
    if (!verified)
        reattach_note += " It is not verified as the same logged-on SAP user, so it was re-attached for this read-only "
                         "call only; before changing anything, attach the SAP session again (gui_session_attach).";
    return id;

}

/// 2c. session/connection targets: the SAP-system and saved-connection allowlists also bind the calls that launch, log
/// on, attach, disconnect (or act through an explicit `connection`). The target is resolved read-only, without
/// contacting SAP; when it cannot be determined the call is refused (fail closed). nullopt: allowed.
std::optional<PolicyDecision> CommandDispatcher::session_target_refusal(const std::string& name, const json& call_args,
                                                                        const CallContext& ctx, const Principal& principal,
                                                                        std::optional<int> connection, bool prelogin_close) {
    if (prelogin_close) return std::nullopt; // exact live claim and name were checked above
    // Internal startup uses the launch handler's fresh system/name/owner guard
    // before any cache write, followed by the authenticated identity check.
    // Other windows for this entry (including client 000 login screens) cannot
    // authorize or deny the newly launched window. Preparation runs on the
    // serialized dispatcher executor; these private flags are never client input.
    if (owner_mode(ctx) && name == "gui_session_launch" && preparing_startup_)
        return std::nullopt;
    const bool owner_target = owner_mode(ctx) && name == "gui_session_attach";
    if (owner_mode(ctx) && name == "gui_session_login")
        return std::nullopt; // the handler checks the stored credential and live connection before typing
    if (!owner_target && !auth::needs_session_target(principal, name, call_args)) return std::nullopt;
    TargetQuery query;
    if (name == "gui_session_launch") {
        if (call_args.is_object() && call_args.contains("name") && call_args["name"].is_string())
            query.logon_name = call_args["name"].get<std::string>();
    } else if (name == "gui_session_attach") {
        if (call_args.is_object() && call_args.contains("session_id") && call_args["session_id"].is_string())
            query.session_id = call_args["session_id"].get<std::string>();
    } else {
        query.connection = connection;
    }
    auth::SessionTarget target;
    target.ambiguous = true;  // no resolver / resolver failure: a launch cannot be checked against open sessions -> denied
    if (target_resolver_) {
        try { target = target_resolver_(query); } catch (...) { target = {}; target.ambiguous = true; }
    }
    if (owner_target) {
        if (target.system.empty() || target.user.empty() || target.ambiguous ||
            target.system.find('/') == std::string::npos)
            return PolicyDecision{false, "OWNER_IDENTITY_UNKNOWN", "the target session's SAP identity could not be verified"};
        const std::string identity = target.identity();
        if (!owner_identity_allowed(policy_, principal, identity))
            return PolicyDecision{false, "OWNER_IDENTITY_DENIED", "the target session's SAP identity is not allowed for this endpoint"};
    }
    if (owner_mode(ctx) && name == "gui_session_launch") {
        // A SAP Logon entry can already have windows authenticated as other users.
        // Its live system/client may help constrain launch, but that user's identity
        // says nothing about the new window. The launch/login guards check the new
        // window and its authenticated SAP user before exposing its saved ID.
        target.user.clear();
    }
    auto decision = auth::authorize_session_target(principal, name, call_args, target);
    if (decision.allowed) return std::nullopt;
    return decision;

}

/// Owner mode, a call on an established session: its live SAP identity must be complete, on the call's saved
/// connection and allowed for the endpoint; an implicit connection becomes the one checked here.
std::optional<CommandDispatcher::CallRefusal> CommandDispatcher::admit_owner_identity(
    const Principal& principal, const std::optional<audit::SapFacts>& live_facts, McpCallRecord& record) {
    const bool known = live_facts && !live_facts->system.empty() && !live_facts->client.empty() &&
                       !live_facts->user.empty() && !live_facts->session_identity.empty() &&
                       (!record.connection || (live_facts->connection_id && *record.connection == *live_facts->connection_id));
    if (!known) return CallRefusal{"OWNER_IDENTITY_UNKNOWN", "the target session's SAP identity could not be verified"};
    const std::string identity = sap_identity(*live_facts);
    const bool allowed = owner_identity_allowed(policy_, principal, identity);
    if (!allowed) return CallRefusal{"OWNER_IDENTITY_DENIED", "the target session's SAP identity is not allowed for this endpoint"};
    // Implicit resolution must use the same saved connection that was checked above.
    if (!record.connection) record.connection = live_facts->connection_id;
    return std::nullopt;
}

/// Selection input: the recorded initial screen of this session, ended for good when the call observes another (or
/// an unknown) screen; coming back to it later needs a new gui_transaction_start.
void CommandDispatcher::track_initial_screen(const std::string& name, const std::string& policy_state_key,
                                             std::optional<int> connection, const std::optional<std::string>& current_tcode,
                                             auth::SelectionInputContext& input_context) {
    input_context.initial = initial_screen(policy_state_key);
    if (connection) input_context.connection = connection;
    if (input_context.initial && facts_provider_ && name != "gui_transaction_start" &&
        (!current_tcode || auth::normalize_tcode(*current_tcode) != input_context.initial->transaction ||
         input_context.program != input_context.initial->program ||
         input_context.screen_number != input_context.initial->screen_number)) {
        set_initial_screen(policy_state_key, std::nullopt);
        input_context.initial.reset();
    }
}

/// The token's authorization of this call against the live system and transaction (gui_doctor in owner mode with
/// the connection list cleared: its output is filtered by the original token), then the T-code lock: a token that
/// ended its previous call outside its T-code allowlist stays locked out of screen-acting tools until
/// gui_transaction_start succeeds with an allowed code (nothing navigates back automatically). call_tool runs only on
/// the executor (main) thread, one call at a time, so this check -> invoke -> set_tcode_blocked cannot interleave.
std::optional<CommandDispatcher::CallRefusal> CommandDispatcher::authorization_refusal(
    const ToolSpec& spec, const std::string& name, const json& args, const CallContext& ctx, const Principal& principal,
    const std::optional<std::string>& current_system, const std::optional<std::string>& current_tcode,
    auth::SelectionInputContext& input_context, const std::string& policy_state_key,
    const std::string& policy_fallback_key) {
    Principal scoped_doctor_principal = principal;
    if (owner_mode(ctx) && name == "gui_doctor")
        scoped_doctor_principal.connections.clear(); // output is filtered by the original token below
    const PolicyDecision authz = auth::authorize_call(scoped_doctor_principal, spec, spec.family, args, policy_, current_system,
                                                      current_tcode, [this](const std::string& n) { return find_spec(n); },
                                                      &input_context);
    if (!authz.allowed)
        return CallRefusal{authz.code.empty() ? "REFUSED" : authz.code, authz.message,
                           authz.code == "READ_ONLY" ? read_only_hint(policy_, principal.read_only) : std::string()};
    if (!principal.tcodes.empty() && auth::acts_on_screen(spec.def.name) &&
        (tcode_blocked(policy_state_key) || tcode_blocked(policy_fallback_key)))
        return CallRefusal{"TCODE_DENIED", "an earlier call of token '" + principal.name + "' left its allowed transactions; screen "
                                           "tools stay blocked until gui_transaction_start opens an allowed transaction"};
    return std::nullopt;
}

/// Owner mode with private session workers: the call goes to the worker of its session, with the session's identity,
/// the read-only mode, the screen guard and the selection input; right before sending, the audit, cancellation,
/// token and lease are checked again (also by the gated invoker at the worker's turn).
Result CommandDispatcher::invoke_on_worker(const std::vector<std::string>& selected_argv, const std::string& name,
                                           const json& args, const CallContext& ctx, const Principal& principal,
                                           std::optional<int> connection, const audit::SapFacts& owner_pre_facts,
                                           const std::string& expected_screen_guard, bool selection_input,
                                           const auth::InitialScreen& selection_initial) {
    if (!worker_command_allowed(selected_argv))
        return Result::fail("WORKER_UNSUPPORTED", "the session retry cannot be routed to its private worker");
    WorkerCall worker_call;
    worker_call.connection = *connection;
    worker_call.session_identity = owner_pre_facts.session_identity;
    worker_call.owner_identity = sap_identity(owner_pre_facts);
    worker_call.argv = selected_argv;
    worker_call.read_only = policy_.read_only || principal.read_only;
    worker_call.expected_screen_guard = expected_screen_guard;
    worker_call.selection_input = selection_input;
    if (selection_input) {
        worker_call.selection_program = selection_initial.program;
        worker_call.selection_screen = selection_initial.screen_number;
    }
    const auto before_send = [&] {
        if (policy_.audit_required && mcp_audit_failed())
            throw WorkerTransportError("AUDIT_UNAVAILABLE", "the required audit trail failed before the worker action");
        if (ctx.cancelled && ctx.cancelled())
            throw WorkerTransportError("CANCELLED", "session call was cancelled before the worker action");
        if (ctx.http) {
            if (!ctx.reauthorize)
                throw WorkerTransportError("AUTH_UNAVAILABLE", "worker authorization check is unavailable");
            bool current = false;
            try { current = ctx.reauthorize(); } catch (...) {}
            if (!current)
                throw WorkerTransportError("TOKEN_CHANGED", "authorization changed before the worker action");
        }
        if (owner_mode(ctx) && lease_required_for_call(name, args)) {
            const std::string id = args.value("lease_id", std::string());
            if (!session_leases_ || !session_leases_->permits_write(owner_pre_facts.session_identity,
                    principal.id, id, SessionLeases::Clock::now()))
                throw WorkerTransportError("LEASE_REQUIRED", "session lease changed before the worker action");
        }
    };
    try {
        before_send();
        return session_invoker_with_gate_ ? session_invoker_with_gate_(worker_call, before_send)
                                          : session_invoker_(worker_call);
    }
    catch (const WorkerTransportError& e) { return Result::fail(e.code(), e.what()); }
    catch (...) { return Result::fail("OUTCOME_UNKNOWN", "session worker command outcome is unknown"); }
}

/// After a successful owner-mode disconnect: the session's lease, route and policy state go. The handler may have
/// closed/detached the old GUI window while a new cache generation took its numeric ID: the ID fallback is cleared
/// only when the bound saved record was actually deleted.
void CommandDispatcher::retire_disconnected_session(const Result& result, const json& args,
                                                    const audit::SapFacts& owner_pre_facts) {
    const bool file_deleted = result.data.is_object() && result.data.value("file_deleted", false);
    if (session_leases_) session_leases_->retire_session(owner_pre_facts.session_identity);
    if (routing_state_) routing_state_->retire_session(owner_pre_facts.session_identity);
    if (session_policy_state_ && owner_pre_facts.connection_id) {
        if (args.is_object() && args.value("close_session", false))
            session_policy_state_->retire_session(owner_pre_facts.session_identity, *owner_pre_facts.connection_id,
                                                  file_deleted);
        else if (file_deleted)
            session_policy_state_->retire_connection(*owner_pre_facts.connection_id);
    }
}

/// The owner session checked before the call is still the call's session (identity, system, client, user); its
/// current facts go into the audit record when they still match.
bool CommandDispatcher::owner_session_unchanged(const audit::SapFacts& owner_pre_facts, McpCallRecord& record) {
    std::optional<audit::SapFacts> current;
    try { current = facts_provider_(record.connection); } catch (...) {}
    const auto same_session = [&](const audit::SapFacts& f) {
        return f.session_identity == owner_pre_facts.session_identity && f.system == owner_pre_facts.system &&
               f.client == owner_pre_facts.client && f.user == owner_pre_facts.user;
    };
    if (current && current->connection_id == owner_pre_facts.connection_id && same_session(*current)) record.sap = *current;
    return current && current->connection_id == record.connection && same_session(*current);
}

namespace {
/// The hint when a closed default connection was not re-attached for a change.
constexpr const char* kReattachAgainHint =
    "the saved SAP connection had closed and the open SAP session is not verified as the same logged-on SAP user: "
    "attach the SAP session again (gui_session_attach) and retry";
}  // namespace

/// What crosses from a call's admission to its execution: the tool and its arguments, how the connection was chosen,
/// the re-attach outcome, the policy keys, the owner and login facts, and what must stay held for the whole call (the
/// probe gate, the login lane).
struct CommandDispatcher::CallState {
    std::chrono::steady_clock::time_point started;
    const ToolSpec* spec = nullptr;
    json args;
    bool accepts_connection = false;
    bool rate_prepaid = false;
    bool startup_changed_screen = false;
    bool batch_observation_required = false;
    bool implicit_sticky = false;
    std::optional<SessionRoutingState::StickyTarget> sticky_target;
    bool selection_input = false;
    std::string reattach_note;  ///< said in the result when a default connection was re-attached
    bool reattach_refused = false;
    std::optional<Result> session_listing;  ///< `session list` already run by this call's admission (#171), reused
    std::unique_lock<std::shared_timed_mutex> control_probe_lock;
    std::string policy_state_key;
    std::string policy_fallback_key;
    std::optional<audit::SapFacts> owner_pre_facts;
    std::optional<audit::SapFacts> login_pre_facts;
    std::optional<audit::SapFacts> prelogin_close_facts;
    std::shared_ptr<void> login_lane_reservation;
    auth::InitialScreen selection_initial;  ///< the recorded initial screen an authorized selection-input fill may write on
};

/// execute_call steps 1-2b: the tool, its connection, the admission, the live session (re-attaching a closed default
/// on stdio and link), the owner and login checks and the token's authorization. A value: the call is refused.
/// The process-wide gate of SAP admission probes, held in `state` for the rest of the call; false after 5 s or when the
/// call is cancelled while waiting.
bool CommandDispatcher::acquire_probe_gate(CallState& state, const CallContext& ctx) {
    if (!control_probe_gate_)
        return false;
    state.control_probe_lock = std::unique_lock<std::shared_timed_mutex>(*control_probe_gate_, std::defer_lock);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (!state.control_probe_lock.try_lock_for(std::chrono::milliseconds(50))) {
        if ((ctx.cancelled && ctx.cancelled()) || std::chrono::steady_clock::now() >= deadline)
            return false;
    }
    return true;
}

/// execute_call step 2b: the live facts of the call's session (a closed default re-attaches on stdio and link), the
/// owner checks (logon reservation, pre-logon close, owner identity), the selection-input screen and the token's
/// authorization against the live system and transaction. A value: the call is refused.
std::optional<ToolResult> CommandDispatcher::admit_live_session(const std::string& name, McpCallRecord& record,
                                                                const CallContext& ctx, CallState& state,
                                                                const RefuseCall& refuse) {
    const auto fail = [&](const std::string& c, const std::string& message, const std::string& hint = "") {
        return refuse(c, message, hint);
    };
    const ToolSpec* spec = state.spec;
    const json& args = state.args;
    const auto& sticky_target = state.sticky_target;
    const bool selection_input = state.selection_input;
    const Principal& principal = ctx.principal;
    std::string& policy_state_key = state.policy_state_key;
    std::string& policy_fallback_key = state.policy_fallback_key;
    auto& owner_pre_facts = state.owner_pre_facts;
    auto& login_pre_facts = state.login_pre_facts;
    auto& prelogin_close_facts = state.prelogin_close_facts;
    auto& login_lane_reservation = state.login_lane_reservation;
    auth::InitialScreen& selection_initial = state.selection_initial;
    bool& reattach_refused = state.reattach_refused;
    const std::string reattach_again_hint = kReattachAgainHint;
    std::optional<std::size_t> open_count;  // SAP GUI sessions open, as the re-attach found them
    const auto reattach_only_session = [&](const std::string& recorded, const std::string& stale_id) {
        std::size_t n = 0;
        auto id = reattach_only_session_for(*spec, name, principal, recorded, stale_id, state.reattach_note, reattach_refused, &n,
                                            state.session_listing ? &*state.session_listing : nullptr);
        open_count = n;
        return id;
    };
    const auto acquire_control_probe_gate = [&] { return acquire_probe_gate(state, ctx); };
    std::optional<std::string> current_system, current_tcode;
    auth::SelectionInputContext input_context;
    std::optional<audit::SapFacts> live_facts;
    const bool owner_needs_facts = owner_mode(ctx) &&
                                   name != "gui_session_list" && name != "gui_connection_list" &&
                                   name != "gui_doctor" &&
                                   name != "gui_session_attach" &&
                                   name != "gui_session_launch";
    // the live facts of the connection this call acts on; false: they refer to another saved connection
    const auto apply_live_facts = [&]() -> bool {
        record.sap = *live_facts;
        if (record.connection && live_facts->connection_id && *record.connection != *live_facts->connection_id)
            return false;
        if (!live_facts->system.empty()) current_system = live_facts->system + "/" + live_facts->client;
        if (!live_facts->transaction.empty()) current_tcode = live_facts->transaction;
        input_context.program = live_facts->program;
        input_context.screen_number = live_facts->screen_number;
        input_context.session_identity = live_facts->session_identity;
        // The connection this call acts on: explicit/sticky/default, else the id the facts lookup resolved
        // (automatic single-connection resolution). Two different answers = unknown.
        if (!record.connection)
            input_context.connection = live_facts->connection_id;
        policy_state_key = session_policy_key(principal, live_facts->session_identity,
                                              live_facts->connection_id ? live_facts->connection_id : record.connection);
        policy_fallback_key = session_policy_key(principal, "",
                                                 live_facts->connection_id ? live_facts->connection_id : record.connection);
        return true;
    };
    if ((!principal.sap_systems.empty() || !principal.tcodes.empty() || owner_needs_facts ||
         (sticky_target && !sticky_target->session_identity.empty())) && facts_provider_) {
        const auto started = std::chrono::steady_clock::now();
        try { live_facts = facts_provider_(record.connection); } catch (...) {}
        note_step("facts_pre", name, principal.name, started, record.facts_pre_ms);
        if (live_facts && live_facts->any() && !apply_live_facts())
            return fail("SESSION_TARGET_UNKNOWN", "live SAP facts refer to another saved connection");
    }
    if (sticky_target && !sticky_target->session_identity.empty() &&
        (!live_facts || live_facts->connection_id != sticky_target->connection ||
         live_facts->session_identity != sticky_target->session_identity)) {
        // The default's session is GONE (SAP Logon restarted: no live facts for it), not replaced by another live
        // session: like 5c, the only open session of the same recorded system, client and user takes its place,
        // inside this call. A connection that now names another live session stays SESSION_TARGET_CHANGED.
        const bool target_gone = !live_facts || !live_facts->any();
        std::optional<int> reattached;
        if (policy_.auto_attach && !ctx.http && policy_.owner_sap_identities.empty() && target_gone &&
            !sticky_target->sap_identity.empty() && name.rfind("gui_session_", 0) != 0)
            reattached = reattach_only_session(sticky_target->sap_identity, std::to_string(sticky_target->connection));
        if (!reattached && target_gone && !reattach_refused && open_count && *open_count != 1) {
            // #171: the session ENDED and nothing can take its place (no session, or several to choose from): it is
            // forgotten, so the next call starts like a fresh fairyfly instead of failing until a restart
            routing_state_->clear_sticky(principal_key(ctx.principal));
            spdlog::info("{}: the SAP session of saved connection {} ended and {} SAP GUI sessions are open; forgotten",
                         name, sticky_target->connection, *open_count);
            return fail("SESSION_GONE", "the SAP session this conversation used has ended",
                        *open_count == 0
                            ? "Start SAP and log on at the PC (or allow automatic SAP startup in the fairyfly tray), then retry."
                            : "Several SAP sessions are open: choose one with gui_session_attach, then retry.");
        }
        if (!reattached)
            return fail("SESSION_TARGET_CHANGED", "the saved default connection now identifies another SAP session",
                        reattach_refused ? reattach_again_hint : "");
        record.connection = reattached;
        record.sap = {};
        policy_state_key = policy_fallback_key = session_policy_key(principal, "", record.connection);
        live_facts.reset();
        try { live_facts = facts_provider_(record.connection); } catch (...) {}
        if (live_facts && live_facts->any() && !apply_live_facts())
            return fail("SESSION_TARGET_UNKNOWN", "live SAP facts refer to another saved connection");
    }
    if (owner_mode(ctx) && name == "gui_session_login") {
        if (auto refusal = reserve_owner_login(principal, live_facts, record, ctx, login_pre_facts,
                                               login_lane_reservation, acquire_control_probe_gate))
            return fail(refusal->code, refusal->message);
    } else if (ctx.http && policy_.owner_sap_identities.size() > 1 &&
        name == "gui_session_disconnect" && args.is_object() && args.contains("close_session") &&
        args["close_session"].is_boolean() && args["close_session"].get<bool>() &&
        record.connection && routing_state_->has_prelogin_claim(principal.id, *record.connection)) {
        if (auto refusal = admit_prelogin_close(principal, live_facts, record, current_system))
            return fail(refusal->code, refusal->message);
        prelogin_close_facts = live_facts;
    } else if (owner_mode(ctx) && name != "gui_session_attach" &&
        name != "gui_session_list" && name != "gui_connection_list" &&
        name != "gui_doctor" && name != "gui_session_launch") {
        if (auto refusal = admit_owner_identity(principal, live_facts, record))
            return fail(refusal->code, refusal->message);
        owner_pre_facts = live_facts;
    }
    if (principal.allow_selection_input)
        track_initial_screen(name, policy_state_key, record.connection, current_tcode, input_context);
    if (auto refusal = authorization_refusal(*spec, name, args, ctx, principal, current_system, current_tcode, input_context,
                                             policy_state_key, policy_fallback_key))
        return fail(refusal->code, refusal->message, refusal->hint);
    if (selection_input && input_context.initial) selection_initial = *input_context.initial;
    return std::nullopt;
}

bool CommandDispatcher::at_this_desktop(const CallContext& ctx) {
    if (ctx.link_request || !ctx.http) return true;
    try { return auth::ip_is_loopback(ctx.principal.remote_addr); } catch (...) { return false; }
}

Result CommandDispatcher::prepare_implicit_session(const CallContext& ctx, std::optional<audit::SapFacts>& ready_facts,
                                                    const std::string& expected_identity) {
    Result prepared = prepare_implicit_session_once(ctx, ready_facts, expected_identity);
    // Tray and link: what the startup is missing is asked at the desktop once, then the startup runs again
    // (include/startup_assistant.h). Never for a multi-owner endpoint (remote owners, redacted errors). The window only
    // ever concerns the LOCAL default connection: its name comes from the local setting, never from the request.
    // Only for a caller at this desktop (the link, stdio, an HTTP client on loopback): a remote token holder must never
    // put a window asking for the SAP password on the person's screen (crew review). At most one window per call, so
    // a call never waits for two windows (the transport's deadline); the next call asks for what is still missing.
    if (!startup_assistant_ || owner_mode(ctx) || !at_this_desktop(ctx)) return prepared;
    constexpr int kWindowsPerCall = 1;
    for (int asked = 0; asked < kWindowsPerCall && prepared.status != Result::Status::Success && prepared.error.is_object(); ++asked) {
        const std::string code = prepared.error.value("code", std::string());
        const bool connection_open = prepared.error.value("connection_open", false);
        startup::Resolution resolution;
        if (code == "SAP_AUTOSTART_DEFAULT_MISSING" && !connection_open) {
            resolution = startup_assistant_->choose_default(ctx.cancelled);
        } else if ((code == "CREDENTIALS_NOT_FOUND" || code == "CREDENTIALS_INCOMPLETE") && connection_open) {
            const std::string name = prepared.error.value("connection", std::string());
            std::string local_default;
            try { local_default = startup_policy_().default_connection; } catch (...) {}
            if (name.empty() || local_default.empty() || !sap::ConnectionLauncher::matches_connection_name(local_default, name))
                break;
            resolution = startup_assistant_->ask_credentials(name, ctx.cancelled);
        } else {
            break;
        }
        if (!resolution.resolved) {
            if (!resolution.hints.empty()) {
                json hints = json::array();
                for (const auto& hint : resolution.hints) hints.push_back(hint);
                prepared.error["suggestions"] = std::move(hints);   // the code stays: gateway and assistants rely on it
            }
            return prepared;
        }
        if (ctx.cancelled && ctx.cancelled()) return prepared;
        prepared = prepare_implicit_session_once(ctx, ready_facts, expected_identity);
    }
    return prepared;
}

Result CommandDispatcher::prepare_implicit_session_once(const CallContext& ctx, std::optional<audit::SapFacts>& ready_facts,
                                                         const std::string& expected_identity) {
    auto policy = startup_policy_();
    policy.link_request = ctx.link_request;
    policy.gateway_allowed = ctx.sap_startup_granted;
    preparing_startup_ = policy;
    preparing_identity_ = expected_identity;
    struct Reset {
        std::optional<startup::Policy>& policy;
        std::string& identity;
        ~Reset() { policy.reset(); identity.clear(); }
    } reset{preparing_startup_, preparing_identity_};
    startup::Operations operations;
    operations.cancelled = ctx.cancelled;
    operations.current_policy = [this, &ctx] {
        auto current = startup_policy_();
        current.link_request = ctx.link_request;
        current.gateway_allowed = ctx.sap_startup_granted;
        return current;
    };
    if (startup_attempts_) {
        operations.login_ready = [this, &ctx, &policy, &ready_facts, &expected_identity] {
            if (!expected_identity.empty() && (!ready_facts || !startup_identity_matches(expected_identity, sap_identity(*ready_facts)))) return;
            const bool launch_cleared = startup_attempts_->clear(startup_attempt_key(policy_, ctx, policy.default_connection));
            const bool login_cleared = ready_facts && startup_attempts_->clear(startup::LoginAttempts::credential_key(sap_identity(*ready_facts)));
            if (!launch_cleared || !login_cleared)
                spdlog::warn("Cannot clear the automatic SAP login retry block after verified login");
        };
    }
    ready_facts.reset();
    operations.authenticated = [this, &ready_facts](int id) {
        std::optional<audit::SapFacts> facts;
        try { if (facts_provider_) facts = facts_provider_(id); } catch (...) {}
        const bool ready = facts && facts->connection_id == id && !facts->system.empty() &&
            !facts->client.empty() && !facts->user.empty();
        ready_facts = ready ? facts : std::nullopt;
        return ready;
    };
    operations.invoke = [this, &ctx, &policy](const std::string& tool, const json& args) {
        struct ResetSubmitGuard {
            const LoginSubmitGuardOverride& hook;
            bool installed = false;
            ~ResetSubmitGuard() { if (installed) { try { hook({}); } catch (...) {} } }
        } reset{login_submit_guard_override_};
        if (tool == "gui_session_login") {
            if (!login_submit_guard_override_)
                return Result::fail("SAP_LOGIN_GUARD_UNAVAILABLE", "Automatic login retry protection is unavailable. Log in manually.");
            login_submit_guard_override_([this, &ctx, policy](const std::string& identity) {
                if (ctx.cancelled && ctx.cancelled()) return Result::fail("CANCELLED", "SAP login was cancelled.");
                if (ctx.http && (!ctx.reauthorize || !ctx.reauthorize()))
                    return Result::fail("TOKEN_CHANGED", "Authorization changed before SAP login; retry with valid authorization.");
                auto current = startup_policy_();
                current.link_request = ctx.link_request;
                current.gateway_allowed = ctx.sap_startup_granted;
                if (current.default_connection != policy.default_connection)
                    return Result::fail("SAP_STARTUP_CONFIG_CHANGED", "The default SAP connection changed; retry the task.");
                if (auto denied = startup::check(current)) return *denied;
                return startup_attempts_ ? startup_attempts_->begin_login(identity)
                    : Result::fail("SAP_LOGIN_GUARD_UNAVAILABLE", "Automatic login retry protection is unavailable. Log in manually.");
            });
            reset.installed = true;
        }
        std::string invoked_tool = tool;
        json invoked_args = args;
        struct ResetAdoption {
            CommandDispatcher& dispatcher;
            bool installed = false;
            ~ResetAdoption() {
                if (!installed) return;
                dispatcher.startup_adoption_session_.clear();
                try { dispatcher.startup_adoption_override_(""); } catch (...) {}
            }
        } adoption{*this};
        if (tool == "gui_session_attach" && owner_mode(ctx) && target_resolver_) {
            auth::SessionTarget target;
            try { target = target_resolver_(TargetQuery{"", args.at("session_id").get<std::string>(), {}}); }
            catch (...) { target.ambiguous = true; }
            if (!target.ambiguous && target.user.empty() && !target.system.empty() &&
                sap::ConnectionLauncher::matches_connection_name(policy.default_connection, target.connection_name)) {
                if (!auth::scope_allows(ctx.principal, "session", "gui_session_attach"))
                    return Result::fail("SCOPE_DENIED", "The token cannot attach the existing SAP login window.");
                // A multi-owner endpoint may reuse only this token's exact
                // existing receipt; do not attach or reassign an unclaimed one.
                if (policy_.owner_sap_identities.size() > 1) {
                    const auto claim = routing_state_->owned_prelogin_target(ctx.principal.id,
                        args.at("session_id").get<std::string>());
                    std::optional<audit::SapFacts> live;
                    auth::SessionTarget saved;
                    saved.ambiguous = true;
                    if (claim) {
                        try {
                            if (facts_provider_) live = facts_provider_(claim->connection);
                            saved = target_resolver_(TargetQuery{"", "", claim->connection});
                        } catch (...) { live.reset(); }
                    }
                    std::optional<audit::SapFacts> checked;
                    const json launch_args = {{"name", policy.default_connection}};
                    if (!claim || !live || live->connection_id != claim->connection ||
                        live->session_identity != claim->session_identity || saved.ambiguous ||
                        !routing_state_->owns_prelogin(ctx.principal.id, claim->connection, live->session_identity) ||
                        !sap::ConnectionLauncher::matches_connection_name(policy.default_connection, saved.connection_name) ||
                        !owner_launch_target_allowed(*live, saved.connection_name, ctx.principal, launch_args, ctx, checked))
                        return Result::fail("OWNER_SESSION_UNAVAILABLE", "the requested SAP session is unavailable");
                    return Result::ok({{"connection_file_id", claim->connection}, {"session_id", args.at("session_id")},
                        {"adopted_existing_session", true}});
                }
                if (!startup_adoption_override_)
                    return Result::fail("SAP_STARTUP_UNAVAILABLE", "This endpoint cannot reuse an existing SAP login window.",
                        json::array({"Complete login locally, then retry the task."}));
                startup_adoption_session_ = args.at("session_id").get<std::string>();
                adoption.installed = true;
                startup_adoption_override_(startup_adoption_session_);
                invoked_tool = "gui_session_launch";
                invoked_args = {{"name", policy.default_connection}, {"login", false}};
            }
        }
        std::string code;
        // These bounded internal steps belong to the already-admitted task.
        // Keep scope, target, owner and login checks, without billing a second
        // external call for discovery/launch/login.
        const auto answer = run_single(invoked_tool, invoked_args, ctx, &code, nullptr, true);
        if (answer.structured && answer.structured->is_object()) {
            const auto& doc = *answer.structured;
            if (!answer.is_error && doc.value("status", "") == "success")
                return Result::ok(doc.value("data", json()));
            if (answer.is_error && doc.contains("error") && doc["error"].is_object()) {
                Result failure;
                failure.error = doc["error"];
                return failure;
            }
        }
        std::string message;
        for (const auto& content : answer.content)
            if (content.is_object() && content.value("type", "") == "text")
                message += content.value("text", "");
        return Result::fail(code.empty() ? "SAP_STARTUP_UNAVAILABLE" : code,
            message.empty() ? "SAP session preparation returned no usable result." : message);
    };
    auto prepared = startup::prepare(policy, operations);
    if (prepared.status == Result::Status::Success && !expected_identity.empty() &&
        (!ready_facts || !startup_identity_matches(expected_identity, sap_identity(*ready_facts))))
        return Result::fail("SESSION_TARGET_CHANGED", "The prepared session does not match the saved SAP identity. Attach the intended session explicitly.");
    return prepared;
}

std::optional<ToolResult> CommandDispatcher::admit_call(const std::string& name, const json& raw_args, McpCallRecord& record,
                                                        const CallContext& ctx, CallState& state, const RefuseCall& refuse) {
    const auto fail = [&](const std::string& c, const std::string& message, const std::string& hint = "") {
        return refuse(c, message, hint);
    };
    const ToolSpec*& spec = state.spec;
    json& args = state.args;
    bool& accepts_connection = state.accepts_connection;
    bool& implicit_sticky = state.implicit_sticky;
    auto& sticky_target = state.sticky_target;
    bool& selection_input = state.selection_input;
    std::string& policy_state_key = state.policy_state_key;
    std::string& policy_fallback_key = state.policy_fallback_key;

    // 1. spec
    spec = find_spec(name);
    if (!spec) return fail("TOOL_NOT_FOUND", "unknown tool '" + name + "'", "use tools/list to see the available tools");
    args = raw_args.is_null() ? json::object() : raw_args;
    accepts_connection = spec->def.input_schema.is_object() &&
        spec->def.input_schema.value("properties", json::object()).contains("connection");
    implicit_sticky = accepts_connection && !args.contains("connection") && !policy_.default_connection;
    sticky_target = implicit_sticky ? routing_state_->sticky_target(principal_key(ctx.principal))
                                               : std::nullopt;
    if (args.is_object() && args.contains("connection")) record.connection = int_from_json(args["connection"]);
    else record.connection = accepts_connection
        ? (policy_.default_connection ? policy_.default_connection : sticky_connection(principal_key(ctx.principal)))
        : std::nullopt;

    // 2. policy
    // gui_element_fill of a principal with allow_selection_input is decided by auth::authorize_call (INPUT_* rules) instead of
    // the blanket read-only refusal; every other tool keeps check_call.
    selection_input = auth::selection_input_path(ctx.principal, name, policy_);
    if (auto refused = admission_refusal(spec, name, args, ctx, selection_input, state.rate_prepaid))
        return fail(refused->code, refused->message, refused->hint);
    std::optional<int> prepared_action_connection;
    std::optional<audit::SapFacts> prepared_facts;
    std::string prepared_default;
    if (startup_policy_ && !preparing_startup_ && accepts_connection && !policy_.default_connection &&
        !args.contains("connection") && command_table::tool_has(name, command_table::Trait::ScreenBound)) {
        std::optional<audit::SapFacts> live;
        try { if (facts_provider_) live = facts_provider_(record.connection); } catch (...) {}
        if (!live || live->system.empty() || live->client.empty() || live->user.empty()) {
            std::string expected_identity;
            if (record.connection) {
                auth::SessionTarget saved;
                try { if (target_resolver_) saved = target_resolver_({{}, {}, record.connection}); } catch (...) {}
                const auto configured = startup_policy_();
                const auto saved_name = sticky_target && !sticky_target->startup_default.empty()
                    ? sticky_target->startup_default : saved.connection_name;
                if (sticky_target && !sticky_target->sap_identity.empty() && !saved.ambiguous &&
                    !saved_name.empty() && !configured.default_connection.empty() &&
                    sap::ConnectionLauncher::matches_connection_name(configured.default_connection, saved_name) &&
                    (saved.connection_name.empty() || sap::ConnectionLauncher::matches_connection_name(saved_name, saved.connection_name)) &&
                    (saved.user.empty() || startup_identity_matches(sticky_target->sap_identity, saved.identity())) &&
                    (!live || !live->connection_id || live->connection_id == record.connection) &&
                    (!live || live->session_identity.empty() || live->session_identity == sticky_target->session_identity))
                    expected_identity = sticky_target->sap_identity;
                // #171: the remembered session ENDED (no live facts for its connection) and no session, or several, are
                // open: it can never come back. Forget it and prepare as a freshly started fairyfly would, still
                // expecting the same SAP system, client and user. One open session keeps the re-attach
                // (admit_live_session); a connection naming another live session keeps SESSION_TARGET_CHANGED.
                if (expected_identity.empty() && sticky_target && !sticky_target->session_identity.empty() &&
                    (!live || !live->any()) && policy_.auto_attach && !ctx.http && policy_.owner_sap_identities.empty()) {
                    const Result listed = invoke({"session", "list"});
                    state.session_listing = listed;  // the re-attach below reads the same listing
                    std::optional<std::size_t> open;
                    if (listed.status == Result::Status::Success) open = open_sessions(listed).size();
                    else if (listed.error.is_object() && listed.error.value("code", "") == "SAP_LOGON_NOT_RUNNING") open = 0;
                    if (open && *open != 1) {
                        spdlog::info("{}: the SAP session of saved connection {} ended and {} SAP GUI sessions are open; "
                                     "forgotten, preparing a session", name, *record.connection, *open);
                        routing_state_->clear_sticky(principal_key(ctx.principal));
                        expected_identity = sticky_target->sap_identity;
                        record.connection.reset();
                    }
                }
            }
            // Other saved targets retain the existing identity-checked reattach path.
            if (!record.connection || !expected_identity.empty()) {
            const auto prepared = prepare_implicit_session(ctx, prepared_facts, expected_identity);
            if (prepared.status != Result::Status::Success) {
                const auto error_code = prepared.error.value("code", "SAP_STARTUP_UNAVAILABLE");
                std::string hint;
                if (prepared.error.contains("suggestions") && prepared.error["suggestions"].is_array()) {
                    for (const auto& suggestion : prepared.error["suggestions"])
                        if (suggestion.is_string()) {
                            if (!hint.empty()) hint += " ";
                            hint += suggestion.get<std::string>();
                        }
                }
                // the internal step's own hint (e.g. the SAP GUI Scripting offer, made once in shape_call): never asked twice
                if (prepared.error.contains("hint") && prepared.error["hint"].is_string())
                    hint += (hint.empty() ? "" : " ") + prepared.error["hint"].get<std::string>();
                auto refused = fail(error_code,
                    prepared.error.value("message", "SAP session preparation failed."), hint);
                // Keep the opened connection and recovery details, but never undo owner-boundary redaction.
                if (!(owner_mode(ctx) && owner_boundary_error(error_code)))
                    refused.structured = prepared.to_json();
                return refused;
            }
            record.connection = prepared.data.at("connection_file_id").get<int>();
            prepared_default = prepared.data.value("startup_default", std::string());
            state.startup_changed_screen = prepared.data.value("startup_changed_screen", false);
            if (state.startup_changed_screen && (state.batch_observation_required || !command_table::can_continue_after_startup(name)))
                prepared_action_connection = record.connection;
            // Continue through original target authorization and owner/lease checks.
            // Internal lifecycle calls have independently passed their own admission.
            args["connection"] = *record.connection;
            implicit_sticky = false;
            sticky_target.reset();
            }
        }
    }
    const Principal& principal = ctx.principal;
    // stdio and link (auto_attach): the default connection's session is gone. Attach to the only open SAP GUI session
    // when its system/client/user is `recorded` ("SYS/CLIENT/USER"), make it the default bound to that session and
    // return its connection id; nullopt: nothing attached. Without that verified, logged-on identity (`recorded` empty:
    // a file of an older version; "SYS/CLIENT/": only the system and client must match; or nobody logged on in the
    // session) only a read-only tool re-attaches: a change is refused and `reattach_refused` says so.
    const auto acquire_control_probe_gate = [&] { return acquire_probe_gate(state, ctx); };
    // Launch changes the GUI application. Login only needs the global probe gate
    // after its own window lane is free; holding it while queued would stall all
    // unrelated windows' admission probes.
    if (owner_mode(ctx) && name == "gui_session_launch" &&
        !acquire_control_probe_gate()) {
        return fail("SESSION_ROUTE_UNAVAILABLE", "SAP admission probes are busy");
    }
    // Another launch may have filled the table while this call waited for the
    // process-wide launch gate. Check again while holding that gate.
    if (ctx.http && policy_.owner_sap_identities.size() > 1 && name == "gui_session_launch" &&
        !routing_state_->prelogin_capacity_available(principal.id))
        return fail("OWNER_SESSION_UNAVAILABLE", "the endpoint has too many unfinished SAP logon windows");
    policy_state_key = session_policy_key(principal, "", record.connection);
    policy_fallback_key = policy_state_key;
    if (auto refused = admit_live_session(name, record, ctx, state, refuse)) return refused;
    if (prepared_facts && prepared_facts->connection_id)
        set_sticky_connection(principal_key(ctx.principal), *prepared_facts->connection_id,
            prepared_facts->session_identity, sap_identity(*prepared_facts), prepared_default);
    if (prepared_action_connection) {
        const auto prepared = startup::observation_required(*prepared_action_connection);
        auto refused = fail("SESSION_PREPARED", prepared.error.at("message").get<std::string>(),
            "Read the current SAP screen, then retry the intended action using the observed controls.");
        refused.structured = prepared.to_json();
        return refused;
    }

    return std::nullopt;
}

/// After a successful owner-mode gui_session_attach: the attached session must be the requested one, of an allowed
/// owner identity and available to the token; the saved connection is committed then, rolled back otherwise.
std::optional<CommandDispatcher::CallRefusal> CommandDispatcher::verify_owner_attach_outcome(
    const Result& result, const std::string& name, const json& args, const Principal& principal, McpCallRecord& record) {
    const auto attach_fail = [&](const char* code, const char* message) -> CallRefusal {
        bool rolled_back = false;
        try { rolled_back = attach_finalize_override_(false); } catch (...) {}
        if (!rolled_back)
            return CallRefusal{"OUTCOME_UNKNOWN", "the saved connection could not be rolled back after attach verification failed"};
        return CallRefusal{code, message};
    };
    const auto id = result.data.is_object() && result.data.contains("connection_file_id")
                        ? int_from_json(result.data["connection_file_id"]) : std::nullopt;
    const std::string requested = args.contains("session_id") && args["session_id"].is_string()
                                      ? args["session_id"].get<std::string>() : std::string();
    if (!id || requested.empty() || !result.data.contains("session_id") ||
        !result.data["session_id"].is_string() || result.data["session_id"].get<std::string>() != requested ||
        !facts_provider_)
        return attach_fail("OWNER_IDENTITY_UNKNOWN", "the attached session's SAP identity could not be verified");
    std::optional<audit::SapFacts> attached;
    try { attached = facts_provider_(*id); } catch (...) {}
    if (!attached || attached->system.empty() || attached->client.empty() || attached->user.empty() ||
        attached->connection_id != id || attached->session_identity.rfind(requested + "|", 0) != 0)
        return attach_fail("OWNER_IDENTITY_UNKNOWN", "the attached session's SAP identity could not be verified");
    const std::string identity = sap_identity(*attached);
    if (!owner_identity_allowed(policy_, principal, identity))
        return attach_fail("OWNER_IDENTITY_DENIED", "the attached session's SAP identity is not allowed for this endpoint");
    auth::SessionTarget current_target;
    current_target.ambiguous = true;
    try { current_target = target_resolver_(TargetQuery{"", "", *id}); } catch (...) {}
    if (current_target.ambiguous || current_target.system != attached->system + "/" + attached->client ||
        current_target.user != attached->user ||
        !auth::authorize_session_target(principal, name, args, current_target).allowed)
        return attach_fail("OWNER_SESSION_UNAVAILABLE", "the attached session is unavailable to this token");
    record.sap = *attached;
    bool committed = false;
    try { committed = attach_finalize_override_(true); } catch (...) {}
    if (!committed)
        return CallRefusal{"OUTCOME_UNKNOWN", "the saved connection could not be committed after attach verification"};
    return std::nullopt;
}

/// gui_screen_capture over the image cap: one retry at half scale (still the same owner session afterwards), then
/// IMAGE_TOO_LARGE with a smaller scale to try.
std::optional<CommandDispatcher::CallRefusal> CommandDispatcher::enforce_image_cap(
    Result& result, const std::string& name, const json& args, const ToolSpec& spec, const Policy& effective,
    const Principal& principal, McpCallRecord& record,
    const std::function<Result(const std::vector<std::string>&)>& invoke_selected,
    const std::function<bool()>& owner_unchanged) {
    double current = 1.0;
    if (args.contains("scale") && args["scale"].is_number()) current = args["scale"].get<double>();
    const double halved = current / 2;
    if (halved >= 0.01) {
        json retry_args = args;
        retry_args["scale"] = halved;
        try {
            auto retry_argv = spec.build_argv(retry_args, effective);
            record.argv = retry_argv;
            const auto retry_started = std::chrono::steady_clock::now();
            result = invoke_selected(retry_argv);
            note_step("invoke", name, principal.name, retry_started, record.invoke_ms);
            if (!owner_unchanged())
                return CallRefusal{"OUTCOME_UNKNOWN", "the SAP session changed while the call was running; its result is withheld"};
        } catch (const std::exception&) {}
    }
    if (result.status == Result::Status::Success && image_payload_bytes(result) > policy_.max_image_bytes)
        return CallRefusal{"IMAGE_TOO_LARGE",
                           "screenshot is " + std::to_string(image_payload_bytes(result)) + " bytes, above the " +
                               std::to_string(policy_.max_image_bytes) + " byte limit",
                           "pass a smaller `scale` (e.g. " + scale_text(std::max(halved / 2, 0.05)) +
                               ") or crop with x, y, width, height"};
    return std::nullopt;
}

/// execute_call steps 6-8: hints, the untrusted-data header, the shaped result with the re-attach note, the screen
/// guard, the T-code warning and the sticky default connection; `code` is the result's error code.
ToolResult CommandDispatcher::shape_call(const std::string& name, Result& result, McpCallRecord& record, std::string& code,
                                         const CallContext& ctx, const CallState& state, bool tcode_left) {
    const Principal& principal = ctx.principal;
    if (result.status == Result::Status::Success && !preparing_startup_ && startup_policy_ && startup_attempts_ &&
        facts_provider_ && target_resolver_ && command_table::tool_has(name, command_table::Trait::ScreenBound)) {
        const auto startup_policy = startup_policy_();
        if (startup_attempts_->pending(startup_attempt_key(policy_, ctx, startup_policy.default_connection)) || startup_attempts_->has_login_attempts()) {
            // A manual login can make preparation unnecessary. Clear its block
            // only after an authorized successful call and fresh matching facts.
            // Never queue an ordinary read behind another process's startup.
            const auto guard = startup::acquire_preparation_guard({}, std::chrono::milliseconds(0));
            if (guard.token) {
                try {
                    const auto live = facts_provider_(record.connection);
                    if (live && live->connection_id && (!record.connection || live->connection_id == record.connection) &&
                        !live->system.empty() && !live->client.empty() && !live->user.empty()) {
                        const auto target = target_resolver_(TargetQuery{"", "", live->connection_id});
                        if (!target.ambiguous && target.system == live->system + "/" + live->client &&
                            target.user == live->user && sap::ConnectionLauncher::matches_connection_name(
                                startup_policy.default_connection, target.connection_name) &&
                            (!owner_mode(ctx) || owner_identity_allowed(policy_, principal, sap_identity(*live)))) {
                            const bool launch_cleared = startup_attempts_->clear(startup_attempt_key(policy_, ctx, startup_policy.default_connection));
                            const bool login_cleared = startup_attempts_->clear(startup::LoginAttempts::credential_key(sap_identity(*live)));
                            if (!launch_cleared || !login_cleared)
                                spdlog::warn("Cannot clear the automatic SAP login retry block after verified manual login");
                        }
                    }
                } catch (...) {} // Unknown identity leaves the block intact.
            }
        }
    }
    const std::string reattach_again_hint = kReattachAgainHint;
    if (result.status != Result::Status::Success) add_assistant_hint(result, policy_, principal.read_only);
    // the SAP GUI Scripting offer opens a window on this desktop: only for a caller at this desktop
    if (result.status != Result::Status::Success && at_this_desktop(ctx)) append_scripting_hint(result, scripting_check_);
    if (state.reattach_refused && result_error_code(result) == "INVALID_CONNECTION") result.error["hint"] = reattach_again_hint;
    if (name == "gui_element_fill" && result.status == Result::Status::Success && !state.args.contains("fields") &&
        result.data.is_object())
        hint_single_fills(result);
    const bool projected_refs = name == "gui_screen_read" && state.args.is_object() &&
        state.args.value("projection", std::string("full")) == "refs";
    remember_screen_read(result, name, state.args, principal);
    if (projected_refs && result.status == Result::Status::Success) {
        if (state.args.value("only", std::string()) != "editable" || !result.data.is_object() ||
            !result.data.contains("elements") || !result.data["elements"].is_array()) {
            code = "INVALID_ARGUMENT";
            return error_result(code, "projection=refs requires only=editable and an editable screen result");
        }
        std::optional<audit::SapFacts> facts;
        if (facts_provider_) {
            try { facts = facts_provider_(record.connection); } catch (...) {}
        }
        const std::string guard = facts ? screen_guard_for(*facts) : std::string();
        const std::string read_title = result.data.value("title", std::string());
        if (!facts || guard.empty() || facts->session_identity.empty() || read_title.empty() ||
            facts->window_title != read_title ||
            (state.owner_pre_facts && screen_guard_for(*state.owner_pre_facts) != guard)) {
            code = "SCREEN_IDENTITY_UNAVAILABLE";
            return error_result(code, "screen-scoped references require a verified SAP session and dynpro");
        }
        json fields = json::array();
        for (const auto& element : result.data["elements"]) {
            if (!element.is_object() || !element.value("changeable", false) ||
                !element.contains("id") || !element["id"].is_string()) continue;
            const std::string id = element["id"].get<std::string>();
            if (id.empty()) continue;
            std::string ref;
            {
                std::lock_guard lock(screen_refs_->mutex);
                if (screen_refs_->refs.size() >= 500) screen_refs_->refs.clear();
                do {
                    ref = "@e" + auth::random_hex(
                        [](unsigned char* bytes, std::size_t count) { auth::random_bytes(bytes, count); }, 6);
                } while (screen_refs_->refs.contains(ref));
                screen_refs_->refs[ref] = ScreenRef{id, principal_key(principal), guard,
                                              facts->session_identity, read_title, facts->connection_id};
            }
            json field = {{"ref", ref}};
            for (const char* key : {"name", "label", "type"})
                if (element.contains(key) && element[key].is_string()) field[key] = element[key];
            std::string value = element.contains("text") && element["text"].is_string()
                ? element["text"].get<std::string>() : std::string();
            if (value.size() > 200) {
                std::size_t cut = 200;
                while (cut > 0 && (static_cast<unsigned char>(value[cut]) & 0xC0) == 0x80) --cut;
                value.resize(cut);
            }
            field["value"] = value;
            fields.push_back(std::move(field));
        }
        json projected = {{"title", result.data.value("title", std::string())},
                          {"transaction", result.data.value("transaction", std::string())},
                          {"field_count", fields.size()}, {"fields", std::move(fields)}};
        if (result.data.contains("status_bar")) projected["status_bar"] = result.data["status_bar"];
        if (projected.dump().size() > policy_.max_result_chars) {
            code = "SCREEN_PROJECTION_TOO_LARGE";
            return error_result(code, "the editable screen projection exceeds the result limit; narrow the read");
        }
        result.data = std::move(projected);
    }
    ToolSpec shaped_spec = *state.spec;
    if (projected_refs) shaped_spec.output = ToolOutput::Json;
    if (state.spec->output == ToolOutput::Markdown) {
        std::string format = policy_.default_format;
        if (state.args.contains("format") && state.args["format"].is_string()) format = state.args["format"].get<std::string>();
        if (format == "json") shaped_spec.output = ToolOutput::Json;
    }
    std::optional<int> connection = record.connection;
    const std::string header =
        command_table::tool_has(name, command_table::Trait::ScreenData) ? make_untrusted_header(result, connection) : std::string();
    const std::set<std::string> visible_now = visible_tool_names(&principal);
    const auto format_started = std::chrono::steady_clock::now();
    ToolResult shaped = shape_result(result, shaped_spec, policy_, header, &visible_now);
    record.format_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - format_started).count();
    if (projected_refs && result.status == Result::Status::Success) shaped.structured = result.data;
    if (!state.reattach_note.empty()) shaped.content.push_back(json{{"type", "text"}, {"text", state.reattach_note}});
    if (owner_mode(ctx) && name == "gui_screen_read" &&
        result.status == Result::Status::Success && state.owner_pre_facts && facts_provider_)
        attach_screen_guard(shaped, record, *state.owner_pre_facts);
    if (result.status != Result::Status::Success) code = result_error_code(result);
    else if (result.data.is_object() && result.data.contains("connection_id")) {
        if (auto id = int_from_json(result.data["connection_id"])) record.connection = id;
    }

    if (tcode_left) mark_tcode_left(shaped);

    // 7b. a cleanup removed saved connections: remembered targets on them are gone for good (#171)
    if (result.status == Result::Status::Success && name == "gui_connection_list" && state.args.is_object() &&
        state.args.value("cleanup", false) && result.data.is_object() && result.data.contains("connections") &&
        result.data["connections"].is_array()) {
        std::set<int> existing;
        for (const auto& c : result.data["connections"])
            if (c.is_object() && c.contains("id"))
                if (auto id = int_from_json(c["id"])) existing.insert(*id);
        routing_state_->forget_sticky_not_in(existing);
    }

    // 8. sticky default connection
    if (result.status == Result::Status::Success && (name == "gui_session_attach" || name == "gui_session_launch") &&
        result.data.is_object() && result.data.contains("connection_file_id"))
        remember_sticky_connection(shaped, result, record, ctx);
    return shaped;
}

/// The launch guard of an owner-mode gui_session_launch: the new window's system (and client/user once known) must
/// be one of the endpoint's owner identities allowed for the token, the entry and the window's connection names in the
/// token's connections, the token still valid; the checked facts are kept for verify_owner_launch_outcome.
bool CommandDispatcher::owner_launch_target_allowed(const audit::SapFacts& facts, const std::string& connection_name,
                                                    const Principal& principal, const json& args, const CallContext& ctx,
                                                    std::optional<audit::SapFacts>& checked_launch_facts) {
    if (facts.system.empty() || connection_name.empty() || (ctx.cancelled && ctx.cancelled())) return false;
    bool authorized = false;
    try { authorized = ctx.reauthorize && ctx.reauthorize(); } catch (...) {}
    if (!authorized) return false;
    const std::string requested = args.at("name").get<std::string>();
    const auto name_allowed = [&](const std::string& name) {
        return std::any_of(principal.connections.begin(), principal.connections.end(),
            [&](const std::string& pattern) { return auth::glob_match(pattern, name); });
    };
    if (!name_allowed(requested) || !name_allowed(connection_name)) return false;
    std::string allowed_system_client;
    for (const std::string& owner : policy_.owner_sap_identities) {
        if (!owner_identity_allowed(policy_, principal, owner)) continue;
        const auto first = owner.find('/');
        const auto second = first == std::string::npos ? first : owner.find('/', first + 1);
        if (first == std::string::npos || second == std::string::npos) continue;
        const std::string system = owner.substr(0, first);
        const std::string client = owner.substr(first + 1, second - first - 1);
        const std::string user = owner.substr(second + 1);
        const bool sap_logon_screen = facts.user.empty() && facts.client == "000" &&
                                      facts.transaction == "S000";
        if (facts.system != system || (!facts.client.empty() && facts.client != client && !sap_logon_screen) ||
            (!facts.user.empty() && facts.user != user) ||
            (facts.user.empty() && !facts.client.empty() && facts.client != client && !sap_logon_screen)) continue;
        const std::string candidate = system + "/" + client;
        if (!principal.sap_systems.empty() && !auth::system_allowed(principal.sap_systems, candidate)) continue;
        allowed_system_client = candidate;
        break;
    }
    if (allowed_system_client.empty() || (!facts.user.empty() && facts.client.empty())) return false;
    auth::SessionTarget target;
    target.system = allowed_system_client;
    target.user = facts.user;
    target.connection_name = connection_name;
    if (!auth::authorize_session_target(principal, "gui_session_launch", args, target).allowed) return false;
    checked_launch_facts = facts;
    return true;

}

/// The login guard of an owner-mode gui_session_login (or launch with login): the session must be the reserved
/// pre-logon one (or the checked launch's system), the credentials' identity an allowed owner and target for the
/// token, the token still valid; the anticipated facts are kept for verify_owner_login_outcome.
bool CommandDispatcher::owner_login_target_allowed(const audit::SapFacts& facts, const std::string& connection_name,
                                                   const std::string& name, const Principal& principal, const json& args,
                                                   const CallContext& ctx,
                                                   const std::optional<audit::SapFacts>& login_pre_facts,
                                                   const std::optional<audit::SapFacts>& checked_launch_facts,
                                                   std::optional<audit::SapFacts>& anticipated_login) {
    if (facts.client.empty() || facts.user.empty() || !facts.connection_id)
        return false;
    if (name == "gui_session_login" && (!login_pre_facts ||
        facts.connection_id != login_pre_facts->connection_id ||
        !login_identity_transition_allowed(login_pre_facts->session_identity, facts.session_identity) ||
        facts.system != login_pre_facts->system))
        return false;
    if (name == "gui_session_login" && policy_.owner_sap_identities.size() > 1 &&
        !routing_state_->owns_prelogin(principal.id, *login_pre_facts->connection_id,
                                       login_pre_facts->session_identity)) return false;
    if (name == "gui_session_launch" && (!checked_launch_facts ||
        facts.system != checked_launch_facts->system)) return false;
    if (ctx.cancelled && ctx.cancelled()) return false;
    bool authorized = false;
    try { authorized = ctx.reauthorize && ctx.reauthorize(); } catch (...) {}
    if (!authorized) return false;
    const std::string owner = sap_identity(facts);
    if (!owner_identity_allowed(policy_, principal, owner)) return false;
    auth::SessionTarget target;
    target.system = facts.system + "/" + facts.client;
    target.user = facts.user;
    target.connection_name = connection_name;
    if (!auth::authorize_session_target(principal, "gui_session_login", args, target).allowed)
        return false;
    anticipated_login = facts;
    return true;

}

/// gui_session_attach without session_id: the only open SAP GUI session (as the token may see it) becomes the call's
/// session_id, checked against the token like an explicit one. A value: the call answers here (the list's own error,
/// no session, several sessions, or a refused target).
std::optional<ToolResult> CommandDispatcher::resolve_attach_session(
    const ToolSpec& spec, json& args, std::string& code, const Principal& principal,
    const std::function<std::optional<PolicyDecision>(const json&)>& check_target, const RefuseCall& refuse) {
    const auto fail = [&](const std::string& c, const std::string& message, const std::string& hint = "") {
        return refuse(c, message, hint);
    };
    Result listed = invoke({"session", "list"});
    // A token limited to named connections only ever sees (and can only be offered) its own sessions.
    if (!auth::filter_listing_for_connections(principal, "gui_session_list", listed))
        return fail("RESULT_FILTER_FAILED", "the session list could not be limited to the connections of token '" +
                                             principal.name + "'");
    if (listed.status != Result::Status::Success) {
        code = result_error_code(listed);
        return shape_result(listed, spec, policy_, "", nullptr);
    }
    const json sessions = open_sessions(listed);
    if (sessions.empty())
        return fail("NO_SESSIONS", "no SAP GUI session is open", "start SAP GUI / gui_session_launch, then retry");
    if (sessions.size() > 1)
        return fail("MULTIPLE_SESSIONS",
                    std::to_string(sessions.size()) + " SAP GUI sessions are open; call gui_session_attach again with session_id. "
                    "Sessions: " + dump_compact(sessions));
    args["session_id"] = sessions[0]["session_id"];
    // The session is known now: the token's system/connection allowlists apply to it like to an explicit id.
    if (auto refused = check_target(args)) return fail(refused->code.empty() ? "REFUSED" : refused->code, refused->message);
    return std::nullopt;
}

/// An owner-mode call that changes SAP needs the session's lease: inside a batch the batch's pinned lease must be this
/// one, otherwise the write is begun here and ended by `lease_scope` when the call returns.
std::optional<CommandDispatcher::CallRefusal> CommandDispatcher::begin_owner_lease(
    const json& args, const CallContext& ctx, const Principal& principal,
    const std::optional<audit::SapFacts>& owner_pre_facts, const McpCallRecord& record, LeaseWriteScope& lease_scope) {
    if (!owner_pre_facts || principal.id.empty() || !session_leases_)
        return CallRefusal{"LEASE_UNAVAILABLE", "the session lease cannot be verified"};
    if (!args.is_object() || !args.contains("lease_id") || !args["lease_id"].is_string())
        return CallRefusal{"LEASE_REQUIRED", "acquire a session lease and pass its lease_id"};
    const std::string id = args["lease_id"].get<std::string>();
    if (ctx.batch_lease) {
        const auto& held = *ctx.batch_lease;
        if (held.session_identity != owner_pre_facts->session_identity || held.token_id != principal.id ||
            held.lease_id != id || !record.connection || held.connection != *record.connection)
            return CallRefusal{"LEASE_REQUIRED", "the batch lease does not match this SAP session"};
    } else {
        lease_scope.leases = session_leases_;
        lease_scope.session = owner_pre_facts->session_identity;
        lease_scope.token = principal.id;
        lease_scope.id = id;
        lease_scope.active = session_leases_->begin_write(lease_scope.session, lease_scope.token, lease_scope.id,
                                                         SessionLeases::Clock::now());
        if (!lease_scope.active) return CallRefusal{"LEASE_REQUIRED", "the session lease is missing or expired"};
    }
    return std::nullopt;
}

/// The client's expected_screen_guard (owner-routed sessions only): a 64-character digest that must still match the
/// session and dynpro checked before the call.
std::optional<CommandDispatcher::CallRefusal> CommandDispatcher::check_screen_guard(
    const json& args, const CallContext& ctx, const std::optional<audit::SapFacts>& owner_pre_facts,
    std::string& expected_screen_guard) {
    if (!owner_mode(ctx) || !owner_pre_facts)
        return CallRefusal{"INVALID_ARGUMENT", "a screen guard requires an owner-routed SAP session"};
    expected_screen_guard = args["expected_screen_guard"].get<std::string>();
    if (expected_screen_guard.size() != 64)
        return CallRefusal{"INVALID_ARGUMENT", "expected_screen_guard must be a 64-character digest"};
    if (screen_guard_for(*owner_pre_facts) != expected_screen_guard)
        return CallRefusal{"SCREEN_CHANGED", "the SAP session or dynpro changed since the client's screen read"};
    return std::nullopt;
}

/// 5c: the call failed with INVALID_CONNECTION because the implicit default names a closed session; when the only open
/// session of the stale record's SAP identity is re-attached, the call runs again on it (the same argv with the new
/// default connection).
void CommandDispatcher::retry_after_reattach(
    Result& result, const ToolSpec& spec, const json& args, const Policy& effective, const std::vector<std::string>& argv,
    McpCallRecord& record, const std::function<std::optional<int>(const std::string&, const std::string&)>& reattach,
    const std::function<Result(const std::vector<std::string>&)>& invoke_selected) {
    const json stale = result.error.is_object() && result.error.contains("stale_connection")
                           ? result.error["stale_connection"] : json::object();
    const std::string stale_id = stale.is_object() && stale.contains("id") ? stale["id"].dump() : "?";
    if (const auto id = reattach(recorded_sap_identity(stale), stale_id)) {
        record.connection = id;
        Policy reattached_policy = effective;
        reattached_policy.default_connection = id;
        std::vector<std::string> reattached_argv;
        try { reattached_argv = spec.build_argv(args, reattached_policy); }
        catch (const std::exception&) { reattached_argv = argv; }  // built once already: cannot fail
        record.argv = reattached_argv;
        result = invoke_selected(reattached_argv);
    }
}

/// execute_call from step 5 on: the invocation (owner listings, the worker or the handler, auto-attach and the 5c
/// retry) with the attach/launch/login guards installed, the post-call checks, the image cap and the shaping. Runs
/// inside execute_call, so its read-only, selection, lease and owner-session scopes cover all of it.
/// What run_invocation takes from invoke_and_finish: when the call started, whether it goes to a private worker and
/// how it is invoked, and the guards' findings (references: the guards fill them in during the call).
struct CommandDispatcher::InvocationRun {
    std::chrono::steady_clock::time_point invoke_started;
    bool worker_bound;
    std::function<Result(const std::vector<std::string>&)> invoke_selected;   ///< a copy: its captures are references
    const std::optional<audit::SapFacts>& checked_launch_facts;
    const LaunchTargetGuard& owner_launch_guard;
    const std::optional<audit::SapFacts>& anticipated_login;
};

/// invoke_and_finish's invocation and everything after it, with the guards of invoke_and_finish installed: the owner
/// listings or the call (auto-attach, 5c retry), the disconnect cleanup, the owner checks after the call, the listing
/// filter, the T-code recheck, the image cap and the shaping.
ToolResult CommandDispatcher::run_invocation(const std::string& name, McpCallRecord& record, std::string& code,
                                             const CallContext& ctx, CallState& state, const RefuseCall& refuse,
                                             const std::vector<std::string>& argv, const Policy& effective,
                                             const InvocationRun& run) {
    const auto fail = [&](const std::string& c, const std::string& message, const std::string& hint = "") {
        return refuse(c, message, hint);
    };
    const ToolSpec* spec = state.spec;
    json& args = state.args;
    const bool accepts_connection = state.accepts_connection;
    const bool implicit_sticky = state.implicit_sticky;
    const Principal& principal = ctx.principal;
    std::string& reattach_note = state.reattach_note;
    bool& reattach_refused = state.reattach_refused;
    const auto reattach_only_session = [&](const std::string& recorded, const std::string& stale_id) {
        return reattach_only_session_for(*spec, name, principal, recorded, stale_id, reattach_note, reattach_refused);
    };
    const std::string& policy_state_key = state.policy_state_key;
    auto& owner_pre_facts = state.owner_pre_facts;
    auto& login_pre_facts = state.login_pre_facts;
    auto& prelogin_close_facts = state.prelogin_close_facts;
    const auto invoke_started = run.invoke_started;
    const bool worker_bound = run.worker_bound;
    const auto& invoke_selected = run.invoke_selected;
    const auto& checked_launch_facts = run.checked_launch_facts;
    const auto& owner_launch_guard = run.owner_launch_guard;
    const auto& anticipated_login = run.anticipated_login;

    const bool owner_connection_list = owner_mode(ctx) &&
                                       (name == "gui_connection_list" || name == "gui_doctor");
    const bool owner_session_list = owner_mode(ctx) &&
                                    name == "gui_session_list";
    const auto listing_deadline = std::chrono::steady_clock::now() + owner_listing_budget_;
    if (owner_connection_list && !connection_snapshot_provider_)
        return fail("OWNER_IDENTITY_UNKNOWN", "the connection list cannot be verified");
    Result result;
    if (owner_connection_list) {
        try { result = connection_snapshot_provider_(); }
        catch (...) { return fail("OWNER_IDENTITY_UNKNOWN", "the connection list cannot be verified"); }
    } else if (owner_session_list && owner_session_listing_provider_) {
        try { result = owner_session_listing_provider_(owner_listing_budget_, ctx.cancelled); }
        catch (...) { return fail("OWNER_IDENTITY_UNKNOWN", "the session list cannot be verified"); }
    } else {
        if (name == "gui_session_launch" && preparing_startup_) {
            if (ctx.cancelled && ctx.cancelled()) return fail("CANCELLED", "SAP startup was cancelled.");
            auto current = startup_policy_();
            current.link_request = ctx.link_request;
            current.gateway_allowed = ctx.sap_startup_granted;
            if (auto denied = startup::check(current))
                return fail(denied->error.value("code", "SAP_AUTOSTART_DISABLED"),
                    denied->error.value("message", "SAP startup is disabled."));
            if (!sap_logon_starter_) return fail("SAP_STARTUP_UNAVAILABLE", "SAP startup is unavailable on this endpoint.");
            const auto ready = sap_logon_starter_(current, ctx.cancelled);
            if (ready.status != Result::Status::Success)
                return fail(ready.error.value("code", "SAP_STARTUP_UNAVAILABLE"),
                    ready.error.value("message", "SAP Logon could not be prepared."));
            auto after_wait = startup_policy_();
            after_wait.link_request = ctx.link_request;
            after_wait.gateway_allowed = ctx.sap_startup_granted;
            if (after_wait.default_connection != current.default_connection)
                return fail("SAP_STARTUP_CONFIG_CHANGED", "The default SAP connection changed; retry the task.");
            if (auto denied = startup::check(after_wait))
                return fail(denied->error.value("code", "SAP_AUTOSTART_DISABLED"), denied->error.value("message", "SAP startup is disabled."));
        }
        // Record only after lifecycle admission, current policy and process
        // readiness. Adoption never opens a new window and needs no marker.
        if (name == "gui_session_launch" && preparing_startup_ &&
            startup_adoption_session_.empty() && startup_attempts_) {
            if (ctx.cancelled && ctx.cancelled()) return fail("CANCELLED", "SAP startup was cancelled before opening a session.");
            const auto attempt = startup_attempts_->begin_launch(startup_attempt_key(policy_, ctx, preparing_startup_->default_connection));
            if (attempt.status != Result::Status::Success)
                return fail(attempt.error.value("code", "SAP_STARTUP_REQUIRES_ATTENTION"),
                    attempt.error.value("message", "Inspect SAP and log in manually before retrying."),
                    "Start the intended SAP session and log in manually, then retry the original task.");
        }
        result = invoke_selected(argv);
        // 5b. auto-attach (stdio, link)
        if (policy_.auto_attach && !ctx.http && !worker_bound && accepts_connection && !record.connection &&
            result.status != Result::Status::Success && result_error_code(result) == "NO_CONNECTIONS")
            auto_attach_and_retry(result, name, principal, record, [&] { return invoke_selected(argv); });
        // 5c. re-attach (stdio, link): the implicit default connection names a session that is gone (SAP Logon or
        // the link tray restarted). With exactly one open session of the same SAP system, client and user it is
        // re-attached and the call runs again, inside this call: over the link its desktop approval still holds.
        // An explicit `connection`, the HTTP endpoint, no or several sessions, another identity: refused as before.
        if (policy_.auto_attach && !ctx.http && !worker_bound && implicit_sticky && reattach_note.empty() &&
            name.rfind("gui_session_", 0) != 0 && result.status != Result::Status::Success &&
            result_error_code(result) == "INVALID_CONNECTION") {
            retry_after_reattach(result, *spec, args, effective, argv, record, reattach_only_session, invoke_selected);
        }
        if (result.error.is_object()) result.error.erase("stale_connection");  // internal: never to the caller
        if (blocked_call_watch_.ended_current_call()) {
            // SAP GUI was ended at this call's deadline: its own result (a COM error, or late data) says nothing
            Result restarted = Result::fail(hang::kGuiRestartedCode,
                "SAP GUI was frozen and was restarted while " + name + " ran; unsaved input in its sessions is lost.");
            restarted.error["sap_gui_restarted"] = true;
            restarted.error["unsaved_input_lost"] = true;
            restarted.error["original_operation_run"] = "unknown";
            restarted.error["hint"] = "the effect of " + name + " is unknown: read the screen first (the next call prepares "
                                      "the SAP session again), then decide whether to repeat it.";
            restarted.duration = result.duration;
            result = std::move(restarted);
        } else if (auto restarted = observe_responsiveness(name, args, result, record, ctx, worker_bound, invoke_selected)) {
            return *restarted;
        }
    }
    note_step("invoke", name, principal.name, invoke_started, record.invoke_ms);
    const auto invoke_finished = std::chrono::steady_clock::now();
    record.sap_action_ms = std::max<long long>(0, result.duration.count());
    if (name == "gui_session_disconnect" && result.status == Result::Status::Success && owner_pre_facts)
        retire_disconnected_session(result, args, *owner_pre_facts);
    if (name == "gui_session_disconnect" && result.status == Result::Status::Success && prelogin_close_facts)
        routing_state_->finish_prelogin(principal.id, *prelogin_close_facts->connection_id,
                                        prelogin_close_facts->session_identity);

    // A session can close or be replaced after the owner precheck. Reuse this check after
    // every invocation whose result might be returned, including a screenshot retry.
    const auto owner_unchanged = [&]() {
        return !owner_pre_facts || name == "gui_session_disconnect" || owner_session_unchanged(*owner_pre_facts, record);
    };
    const auto owner_postcheck_started = std::chrono::steady_clock::now();
    const bool owner_still_same = owner_unchanged();
    record.owner_postcheck_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - owner_postcheck_started).count();
    if (!owner_still_same)
        return fail("OUTCOME_UNKNOWN", "the SAP session changed while the call was running; its result is withheld");

    // the owner listings verify row by row within one budget; a cancelled call stops too
    const auto listing_interrupted = [&] {
        return std::chrono::steady_clock::now() >= listing_deadline || (ctx.cancelled && ctx.cancelled());
    };
    if (owner_mode(ctx) && name == "gui_session_list")
        if (auto refused = filter_owner_session_listing(result, principal, listing_interrupted))
            return fail(refused->code, refused->message, refused->hint);
    if (owner_connection_list)
        if (auto refused = filter_owner_connection_listing(result, name, principal, listing_interrupted))
            return fail(refused->code, refused->message, refused->hint);

    // Attaching changes the selected connection. Re-read the saved connection created by the attach and withhold
    // the result if its live session or SAP user differs from the pre-call target. Do this before shaping or sticky state.
    if (owner_mode(ctx) && name == "gui_session_login" &&
        result.status == Result::Status::Success) {
        if (auto refused = verify_owner_login_outcome(principal, args, record, login_pre_facts, anticipated_login))
            return fail(refused->code, refused->message, refused->hint);
    }

    if (owner_mode(ctx) && name == "gui_session_launch")
        if (auto refused = verify_owner_launch_outcome(result, principal, record, checked_launch_facts, owner_launch_guard))
            return fail(refused->code, refused->message, refused->hint);

    if (owner_mode(ctx) && name == "gui_session_attach" &&
        result.status != Result::Status::Success) {
        try { (void)attach_finalize_override_(false); } catch (...) {}
    }
    if (owner_mode(ctx) && name == "gui_session_attach" &&
        result.status == Result::Status::Success)
        if (auto refused = verify_owner_attach_outcome(result, name, args, principal, record))
            return fail(refused->code, refused->message, refused->hint);

    // 5a. tokens limited to named connections only see those in the three listings: filter the structured result
    // before anything is shaped, rendered or audited; an unexpected shape is an error, never unfiltered data.
    if (auth::listing_needs_filter(principal, name) && !auth::filter_listing_for_connections(principal, name, result))
        return fail("RESULT_FILTER_FAILED", "the listing could not be limited to the connections of token '" + principal.name +
                                             "' and is withheld");

    // 5b. post-call re-check of the transaction (same read-only facts provider as before the call). Only for tokens
    // with a T-code allowlist and only for calls that act on the screen or start a transaction. Unknown facts do not
    // flag (the next call fails closed on them anyway); a known transaction outside the allowlist does.
    // Serialised with the blocked-state check above (single executor thread), see docs/MCP_REMOTE.md.
    const bool tcode_left = recheck_transaction(principal, *spec, name, result, record, policy_state_key);

    // gui_screen_capture: enforce the image cap with one retry at half scale.
    if (spec->output == ToolOutput::Image && result.status == Result::Status::Success &&
        image_payload_bytes(result) > policy_.max_image_bytes)
        if (auto refused = enforce_image_cap(result, name, args, *spec, effective, principal, record, invoke_selected,
                                             owner_unchanged))
            return fail(refused->code, refused->message, refused->hint);

    ToolResult shaped = shape_call(name, result, record, code, ctx, state, tcode_left);
    record.post_invoke_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - invoke_finished).count();
    return shaped;
}

std::string CommandDispatcher::restart_refusal(const json& args, const CallContext& ctx, bool worker_bound,
                                               bool check_budget, json& corrective, std::optional<int> connection,
                                               bool without_com) {
    if (!startup_policy_) return "startup_unavailable";
    if ((args.is_object() && args.contains("connection")) || policy_.default_connection) return "explicit_connection";
    if (worker_bound || owner_mode(ctx)) return "owner_session";
    // ending SAP GUI is a state change: never for a read-only call (soft recovery only navigates and stays allowed)
    if (policy_.read_only || ctx.principal.read_only) return "read_only";
    if (!hang_recovery_.end_sap_gui) return "restart_unavailable";
    auto current = startup_policy_();
    // An implicit call may still target a saved connection (sticky, e.g. after gui_session_attach): only one of the
    // local default SAP Logon entry may be restarted. Unknown counts as another entry.
    if (connection) {
        std::string name;
        if (const auto sticky = routing_state_->sticky_target(principal_key(ctx.principal));
            sticky && sticky->connection == *connection && !sticky->startup_default.empty())
            name = sticky->startup_default;
        if (name.empty() && target_resolver_ && !without_com) {
            try {
                const auto saved = target_resolver_({{}, {}, connection});
                if (!saved.ambiguous) name = saved.connection_name;
            } catch (...) {}
        }
        if (name.empty() || !sap::ConnectionLauncher::matches_connection_name(current.default_connection, name))
            return "explicit_connection";
    }
    current.link_request = ctx.link_request;
    current.gateway_allowed = ctx.sap_startup_granted;
    if (auto denied = startup::check(current)) {
        if (denied->error.contains("suggestions")) corrective = denied->error["suggestions"];
        return denied->error.value("code", "SAP_AUTOSTART_DISABLED");
    }
    bool waiting = false;
    try { waiting = hang_recovery_.approval_pending && hang_recovery_.approval_pending(); } catch (...) { waiting = true; }
    if (waiting) return "approval_pending";
    if (check_budget && hang_detector_.restart_used()) return "already_restarted";
    if (without_com) {
        if (!other_entries_open_ ||
            !sap::ConnectionLauncher::matches_connection_name(current.default_connection, listed_for_default_))
            return "other_sessions_unknown";
        return *other_entries_open_ ? "other_sessions_open" : "";
    }
    // Ending SAP GUI ends every session of this desktop: never while one of another SAP Logon entry is open (work
    // fairyfly did not prepare). A listing that fails says nothing (the hang may be why) and does not block.
    const Result listed = invoke({"session", "list"});
    if (listed.status == Result::Status::Success && listed.data.is_object()) {
        const json connections = listed.data.value("connections", json::array());
        if (connections.is_array())
            for (const auto& connection : connections) {
                if (!connection.is_object()) continue;
                const std::string description = connection.value("description", std::string());
                if (!sap::ConnectionLauncher::matches_connection_name(current.default_connection, description))
                    return "other_sessions_open";
            }
    }
    return "";
}

ToolResult CommandDispatcher::run_session_restart(const json& args, McpCallRecord& record, const CallContext& ctx,
    const std::function<ToolResult(const std::string&, const std::string&, const std::string&)>& fail) {
    json corrective = json::array();
    const std::string refusal = restart_refusal(args, ctx, false, false, corrective);
    std::string hint;
    for (const auto& line : corrective)
        if (line.is_string()) hint += (hint.empty() ? "" : " ") + line.get<std::string>();
    if (refusal == "approval_pending")
        return fail("SAP_APPROVAL_PENDING", "A change waits for approval at this desktop; SAP GUI is not restarted now.",
                    "retry after the person answered the open approval");
    if (refusal == "explicit_connection")
        return fail("SAP_RESTART_DEFAULT_ONLY", "Only the local default SAP session is restarted, not a selected connection.", "");
    if (refusal == "owner_session")
        return fail("SAP_RESTART_UNAVAILABLE", "SAP GUI cannot be restarted from an owner-restricted endpoint.", "");
    if (refusal == "read_only")
        return fail("READ_ONLY_REFUSED", "Restarting SAP GUI changes state; this call is read-only.", "");
    if (refusal == "other_sessions_open")
        return fail("SAP_RESTART_OTHER_SESSIONS", "A SAP GUI session of another SAP Logon entry is open; SAP GUI is not ended.",
                    "ask the person at the desktop to close that session or restart SAP Logon themselves");
    if (refusal == "startup_unavailable" || refusal == "restart_unavailable")
        return fail("SAP_RESTART_UNAVAILABLE", "SAP GUI cannot be restarted on this endpoint.", "");
    if (!refusal.empty())
        return fail(refusal, "SAP GUI is not restarted: automatic SAP startup is not allowed.", hint);

    hang_detector_.note_restart();
    Result ended;
    try { ended = hang_recovery_.end_sap_gui(); }
    catch (const std::exception& e) { ended = Result::fail("SAP_GUI_RESTART_FAILED", e.what()); }
    if (ended.status != Result::Status::Success && ended.error.value("code", std::string()) != "SAP_GUI_NOT_FOUND")
        return fail(ended.error.value("code", "SAP_GUI_RESTART_FAILED"),
                    ended.error.value("message", "SAP GUI could not be ended."), "ask the person at the desktop to end SAP Logon");
    try { if (hang_recovery_.after_external_end) hang_recovery_.after_external_end(); } catch (...) {}
    routing_state_->clear_sticky(principal_key(ctx.principal));
    std::optional<audit::SapFacts> ready;
    const Result prepared = prepare_implicit_session(ctx, ready);
    if (prepared.status != Result::Status::Success) {
        std::string prepare_hint;
        if (prepared.error.contains("suggestions") && prepared.error["suggestions"].is_array())
            for (const auto& line : prepared.error["suggestions"])
                if (line.is_string()) prepare_hint += (prepare_hint.empty() ? "" : " ") + line.get<std::string>();
        auto refused = fail(prepared.error.value("code", "SAP_STARTUP_UNAVAILABLE"),
            "SAP GUI was ended but the SAP session could not be prepared again: " +
                prepared.error.value("message", std::string("unknown failure")), prepare_hint);
        json detail = prepared.to_json();
        if (detail.contains("error") && detail["error"].is_object()) detail["error"]["sap_gui_restarted"] = true;
        refused.structured = detail;
        return refused;
    }
    const int connection = prepared.data.at("connection_file_id").get<int>();
    record.connection = connection;
    if (ready && ready->connection_id)
        set_sticky_connection(principal_key(ctx.principal), *ready->connection_id, ready->session_identity,
                              sap_identity(*ready), prepared.data.value("startup_default", std::string()));
    Result out = Result::ok({{"sap_gui_restarted", true}, {"unsaved_input_lost", true}, {"connection_file_id", connection},
                             {"next", "Read the current SAP screen before the next action."}});
    out.duration = ended.duration;
    const ToolSpec* restart_spec = find_spec("gui_session_restart");
    return shape_result(out, *restart_spec, policy_, "", nullptr);
}

std::optional<ToolResult> CommandDispatcher::observe_responsiveness(
    const std::string& name, const json& args, Result& result, McpCallRecord& record, const CallContext& ctx,
    bool worker_bound, const std::function<Result(const std::vector<std::string>&)>& invoke_selected) {
    if (recovering_hang_) return std::nullopt;
    const std::string key = record.connection ? std::to_string(*record.connection) : std::string("implicit");
    if (result.status == Result::Status::Success &&
        (name == "gui_session_launch" || name == "gui_session_login" || name == "gui_session_attach" ||
         name == "gui_session_disconnect")) {
        hang_detector_.reset(key);
        if (preparing_startup_) {
            // the startup path opens the default entry itself: one more session of it, nothing else changed
            if (name == "gui_session_launch" && listed_sessions_ >= 0) ++listed_sessions_;
        } else if (startup_policy_ && !worker_bound && !owner_mode(ctx)) {
            struct Recovering {
                bool& flag;
                explicit Recovering(bool& f) : flag(f) { flag = true; }
                ~Recovering() { flag = false; }
            } quiet(recovering_hang_);
            (void)invoke({"session", "list"});   // what is open now (the watch must not end sessions it does not know)
        }
        return std::nullopt;
    }
    const auto verdict = hang_detector_.observe(key, hang::classify(name, args, result));
    if (!verdict.tripped) return std::nullopt;

    const auto probe = [this]() -> json {
        if (!hang_recovery_.probe) return json::object();
        try {
            json frontend = hang_recovery_.probe();
            return frontend.is_object() ? frontend : json::object();
        } catch (...) { return json::object(); }
    };
    json frontend = probe();

    // Soft recovery (issue #155, step 2): nothing is ended. Each step stops the recovery once the GUI reacts.
    struct Recovering {
        bool& flag;
        explicit Recovering(bool& f) : flag(f) { flag = true; }
        ~Recovering() { flag = false; }
    } recovering(recovering_hang_);
    std::vector<std::string> connection_args;
    if (record.connection) connection_args = {"--connection", std::to_string(*record.connection)};
    const auto run = [&](std::vector<std::string> argv) {
        argv.insert(argv.end(), connection_args.begin(), connection_args.end());
        try { return invoke_selected(argv); }
        catch (const std::exception& e) { return Result::fail("INTERNAL_ERROR", e.what()); }
    };
    const auto screen_changed = [](const Result& r) {
        return r.status == Result::Status::Success && (!r.data.is_object() || r.data.value("screen_changed", true));
    };
    json attempted = json::array();
    std::string recovered_step;
    bool input_lost = false;
    const auto dialogs = frontend.value("native_dialogs", json::array());
    if (dialogs.is_array() && !dialogs.empty() && hang_recovery_.dismiss_native_dialogs) {
        attempted.push_back("native_dialog_cancel");
        int sent = 0;
        try { sent = hang_recovery_.dismiss_native_dialogs(); } catch (...) {}
        if (sent > 0) {
            const json after = probe();
            const auto left = after.value("native_dialogs", json::array());
            if ((!left.is_array() || left.empty()) && after.value("main_window_enabled", true))
                recovered_step = "native_dialog_cancelled";
        }
    }
    if (recovered_step.empty()) {
        attempted.push_back("popup_close");
        const Result closed = run({"popup", "close"});
        if (closed.status == Result::Status::Success) recovered_step = "popup_closed";
    }
    if (recovered_step.empty()) {
        attempted.push_back("command_n");
        if (screen_changed(run({"transaction", "start", "/n"}))) {
            recovered_step = "command_n";
            input_lost = true;
        }
    }
    if (recovered_step.empty()) {
        attempted.push_back("cancel");
        if (screen_changed(run({"key", "send", "F12"}))) recovered_step = "cancel";
    }

    if (!recovered_step.empty()) {
        hang_detector_.reset(key);
        Result recovered = Result::fail(hang::kRecoveredCode,
            "SAP GUI did not react to " + std::to_string(verdict.consecutive_noops) +
            " navigations in a row; it reacts again after " + recovered_step + ".");
        recovered.error["evidence"] = verdict.evidence;
        if (!frontend.empty()) recovered.error["frontend"] = frontend;
        recovered.error["recovery"] = {{"recovered", true}, {"step", recovered_step}, {"attempted", attempted},
                                       {"unsaved_input_lost", input_lost}};
        recovered.error["original_operation_run"] = true;
        recovered.error["hint"] =
            "the SAP GUI was blocked and reacts again; the screen may differ from what you expect: read the screen, "
            "then decide whether to repeat the intended action.";
        recovered.duration = result.duration;
        result = std::move(recovered);
        return std::nullopt;
    }

    // Restart (issue #155, step 3): only for the implicit local default, only with automatic SAP startup allowed (the
    // tray checkbox / --allow-sap-startup, and over the link the gateway's grant), never while a desktop approval
    // waits, and once per stuck episode.
    json corrective = json::array();
    const std::string refusal = restart_refusal(args, ctx, worker_bound, true, corrective, record.connection);
    json restart = {{"allowed", refusal.empty()}};
    if (refusal.empty()) {
        hang_detector_.note_restart();   // an attempt that fails half-way uses the episode's restart too
        blocked_call_watch_.mark_restart_used();
        Result ended;
        try { ended = hang_recovery_.end_sap_gui(); }
        catch (const std::exception& e) { ended = Result::fail("SAP_GUI_RESTART_FAILED", e.what()); }
        if (ended.status == Result::Status::Success) {
            try { if (hang_recovery_.after_external_end) hang_recovery_.after_external_end(); } catch (...) {}
            hang_detector_.reset(key);
            routing_state_->clear_sticky(principal_key(ctx.principal));
            std::string rerun_code;
            ToolResult rerun = run_single(name, args, ctx, &rerun_code, nullptr, true);
            const json restarted = {{"sap_gui_restarted", true}, {"unsaved_input_lost", true},
                                    {"evidence", verdict.evidence}, {"recovery_attempted", attempted}};
            if (rerun.structured && rerun.structured->is_object()) {
                json& body = *rerun.structured;
                json& target = body.contains("error") && body["error"].is_object() ? body["error"] : body["data"];
                if (!target.is_object()) target = json::object();
                for (auto it = restarted.begin(); it != restarted.end(); ++it) target[it.key()] = it.value();
            } else {
                rerun.structured = json{{"status", rerun.is_error ? "error" : "success"}, {"restart", restarted}};
            }
            rerun.content.push_back({{"type", "text"},
                {"text", "note: SAP GUI did not react and was restarted (SAP_GUI_RESTARTED); unsaved input in that "
                         "session is lost. Read the screen before the next action."}});
            record.error_code = rerun.is_error ? rerun_code : std::string();
            return rerun;
        }
        restart["allowed"] = true;
        restart["failed"] = ended.error.value("message", "SAP GUI could not be ended");
    } else {
        restart["reason"] = refusal;
        if (!corrective.empty()) restart["corrective_action"] = corrective;
    }

    Result unresponsive = Result::fail(hang::kUnresponsiveCode,
        "SAP GUI does not react: " + std::to_string(verdict.consecutive_noops) +
        " navigations in a row left the screen unchanged although the session is not busy.");
    unresponsive.error["evidence"] = verdict.evidence;
    if (!frontend.empty()) unresponsive.error["frontend"] = frontend;
    unresponsive.error["recovery"] = {{"recovered", false}, {"attempted", attempted}};
    unresponsive.error["restart"] = restart;
    unresponsive.error["original_operation_run"] = true;
    unresponsive.error["hint"] =
        "the SAP GUI window ignores input (a hung frontend or a native dialog blocking it). Do not retry the same "
        "navigation in a loop: ask the person at the desktop to close any open SAP dialog or restart SAP Logon, or call "
        "gui_session_restart if it is available to you; then read the screen again." +
        std::string(corrective.is_array() && !corrective.empty() && corrective[0].is_string()
            ? " Automatic restart is off: " + corrective[0].get<std::string>() : "");
    unresponsive.duration = result.duration;
    result = std::move(unresponsive);
    return std::nullopt;
}

ToolResult CommandDispatcher::invoke_and_finish(const std::string& name, McpCallRecord& record, std::string& code,
                                                const CallContext& ctx, CallState& state, const RefuseCall& refuse,
                                                const std::vector<std::string>& argv, const Policy& effective,
                                                const std::string& expected_screen_guard,
                                                const std::function<std::optional<PolicyDecision>(const json&)>& check_target) {
    const auto fail = [&](const std::string& c, const std::string& message, const std::string& hint = "") {
        return refuse(c, message, hint);
    };
    json& args = state.args;
    const bool selection_input = state.selection_input;
    const Principal& principal = ctx.principal;
    auto& owner_pre_facts = state.owner_pre_facts;
    auto& login_pre_facts = state.login_pre_facts;
    const auth::InitialScreen& selection_initial = state.selection_initial;

    // 5. invoke
    if (selection_input) record.input_allowed = true;  // authorized above; the typed value is never recorded
    const auto invoke_started = std::chrono::steady_clock::now();
    record.pre_invoke_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
        invoke_started - state.started).count();
    const bool worker_mode = (session_invoker_ || session_invoker_with_gate_) && owner_pre_facts;
    const bool worker_bound = worker_mode && worker_command_allowed(argv);
    if (worker_mode && !worker_bound)
        return fail("WORKER_UNSUPPORTED", "the session command is not supported by the private worker");
    if (worker_bound && !record.connection)
        return fail("OWNER_SESSION_UNAVAILABLE", "the checked SAP session has no saved connection");
    const auto invoke_selected = [&](const std::vector<std::string>& selected_argv) -> Result {
        if (!worker_bound) return invoke(selected_argv);
        return invoke_on_worker(selected_argv, name, args, ctx, principal, record.connection, *owner_pre_facts,
                                expected_screen_guard, selection_input, selection_initial);
    };
    if (owner_mode(ctx) &&
        (name == "gui_session_attach" || name == "gui_session_login" || name == "gui_session_launch")) {
        if (ctx.cancelled && ctx.cancelled())
            return fail("CANCELLED", "session control was cancelled before selecting the SAP session");
        bool current = false;
        try { current = ctx.reauthorize && ctx.reauthorize(); } catch (...) {}
        if (!current)
            return fail("TOKEN_CHANGED", "authorization changed before selecting the SAP session");
        if (name == "gui_session_attach")
            if (auto refused = check_target(args))
                return fail(refused->code.empty() ? "REFUSED" : refused->code, refused->message);
    }
    GuardScope<AttachTargetGuardOverride, AttachTargetGuard> attach_guard_scope(attach_target_guard_override_,
        owner_mode(ctx) && name == "gui_session_attach"
            ? AttachTargetGuard([principal, args](const audit::SapFacts& facts, const std::string& connection_name) {
                if (facts.system.empty() || facts.client.empty() || facts.user.empty()) return false;
                auth::SessionTarget target;
                target.system = facts.system + "/" + facts.client;
                target.user = facts.user;
                target.connection_name = connection_name;
                return auth::authorize_session_target(principal, "gui_session_attach", args, target).allowed;
            }) : AttachTargetGuard{});
    if (owner_mode(ctx) && name == "gui_session_attach" &&
        (!attach_target_guard_override_ || !attach_finalize_override_))
        return fail("OWNER_SESSION_UNAVAILABLE", "the attach target cannot be checked before changing the saved connection");
    std::optional<audit::SapFacts> checked_launch_facts;
    const LaunchTargetGuard owner_launch_guard = [this, &principal, &args, &ctx, &checked_launch_facts]
        (const audit::SapFacts& facts, const std::string& connection_name) {
        return owner_launch_target_allowed(facts, connection_name, principal, args, ctx, checked_launch_facts);
    };
    GuardScope<LaunchTargetGuardOverride, LaunchTargetGuard> launch_guard_scope(launch_target_guard_override_,
        owner_mode(ctx) && name == "gui_session_launch"
            ? owner_launch_guard : LaunchTargetGuard{});
    if (owner_mode(ctx) && name == "gui_session_launch" &&
        (!launch_target_guard_override_ || !launch_rollback_override_))
        return fail("OWNER_SESSION_UNAVAILABLE", "the launched SAP window cannot be verified");
    std::optional<audit::SapFacts> anticipated_login;
    const auto& login_guard_hook = owner_mode(ctx) ? login_target_guard_override_ : login_recovery_guard_override_;
    GuardScope<LoginTargetGuardOverride, LoginTargetGuard> login_guard_scope(login_guard_hook,
        (owner_mode(ctx) || !preparing_identity_.empty()) &&
            (name == "gui_session_login" || (name == "gui_session_launch" && args.is_object() && args.value("login", false)))
            ? LoginTargetGuard([this, &principal, &args, &ctx, &name, &login_pre_facts,
                                &checked_launch_facts, &anticipated_login]
                (const audit::SapFacts& facts, const std::string& connection_name) {
                if (!preparing_identity_.empty() && !startup_identity_matches(preparing_identity_, sap_identity(facts))) return false;
                if (!owner_mode(ctx)) return true;
                return owner_login_target_allowed(facts, connection_name, name, principal, args, ctx, login_pre_facts,
                                                  checked_launch_facts, anticipated_login);
            }) : LoginTargetGuard{});
    if (!preparing_identity_.empty() && name == "gui_session_login" && !login_guard_hook)
        return fail("SAP_LOGIN_GUARD_UNAVAILABLE", "The saved SAP identity cannot be verified before login. Log in manually, then retry.");
    if (owner_mode(ctx) && name == "gui_session_login" &&
        (!login_pre_facts || !login_target_guard_override_))
        return fail("OWNER_SESSION_UNAVAILABLE", "the SAP login target cannot be verified");
    if (owner_mode(ctx) && name == "gui_session_launch" &&
        args.is_object() && args.value("login", false) && !login_target_guard_override_)
        return fail("OWNER_SESSION_UNAVAILABLE", "the launched SAP login cannot be verified");
    if (policy_.audit_required && mcp_audit_failed())
        return fail("AUDIT_UNAVAILABLE", "the required audit trail failed before the action");
    const InvocationRun run{invoke_started, worker_bound, invoke_selected, checked_launch_facts, owner_launch_guard,
                            anticipated_login};
    return run_invocation(name, record, code, ctx, state, refuse, argv, effective, run);
}

ToolResult CommandDispatcher::execute_call(const std::string& name, const json& raw_args, McpCallRecord& record,
                                           std::string& code, const CallContext& ctx, bool rate_prepaid, bool batch_observation_required) {
    const auto execution_started = std::chrono::steady_clock::now();
    auto fail = [&](const std::string& c, const std::string& message, const std::string& hint = "") {
        if (owner_mode(ctx) && owner_boundary_error(c)) {
            record.error_code = c;  // the audit sink may distinguish boundary probes; the caller may not
            code = "OWNER_SESSION_UNAVAILABLE";
            return error_result(code, "the requested SAP session is unavailable");
        }
        code = c;
        return error_result(c, message, hint);
    };

    json prepared_args = raw_args;
    if (name == "gui_element_click" || name == "gui_element_get" ||
        name == "gui_element_f4" || name == "gui_element_fill") {
        if (prepared_args.is_object()) {
            const auto resolve = [&](json& value) -> std::string {
                if (!value.is_string()) return {};
                const std::string ref = value.get<std::string>();
                if (ref.rfind("@e", 0) != 0) return {};
                ScreenRef saved;
                {
                    std::lock_guard lock(screen_refs_->mutex);
                    const auto it = screen_refs_->refs.find(ref);
                    if (it == screen_refs_->refs.end()) return "REF_INVALID";
                    saved = it->second;
                }
                if (saved.principal != principal_key(ctx.principal)) return "REF_INVALID";
                std::optional<audit::SapFacts> current;
                if (facts_provider_) {
                    try { current = facts_provider_(prepared_args.contains("connection")
                        ? std::optional<int>(prepared_args["connection"].get<int>()) : std::nullopt); } catch (...) {}
                }
                if (!current || current->connection_id != saved.connection ||
                    current->session_identity != saved.session || current->window_title != saved.window_title ||
                    screen_guard_for(*current) != saved.guard)
                    return "SCREEN_CHANGED";
                value = saved.element_id;
                if (owner_mode(ctx)) {
                    if (prepared_args.contains("expected_screen_guard") &&
                        prepared_args["expected_screen_guard"] != saved.guard) return "SCREEN_CHANGED";
                    prepared_args["expected_screen_guard"] = saved.guard;
                }
                return {};
            };
            for (const char* key : {"element", "id", "element_id"})
                if (prepared_args.contains(key))
                    if (const std::string error = resolve(prepared_args[key]); !error.empty())
                        return fail(error, "the short field reference is invalid or its SAP screen changed");
            if (prepared_args.contains("fields") && prepared_args["fields"].is_array())
                for (auto& field : prepared_args["fields"])
                    if (field.is_object() && field.contains("element"))
                        if (const std::string error = resolve(field["element"]); !error.empty())
                            return fail(error, "the short field reference is invalid or its SAP screen changed");
        }
    }
    CallState state;
    state.started = execution_started;
    state.rate_prepaid = rate_prepaid;
    state.batch_observation_required = batch_observation_required;
    if (auto refused = admit_call(name, prepared_args, record, ctx, state, fail)) return *refused;
    const ToolSpec* spec = state.spec;
    json& args = state.args;
    const bool selection_input = state.selection_input;
    const Principal& principal = ctx.principal;
    auto& owner_pre_facts = state.owner_pre_facts;
    auto& prelogin_close_facts = state.prelogin_close_facts;
    const auth::InitialScreen& selection_initial = state.selection_initial;

    // 2c. session/connection targets (session_target_refusal)
    const auto check_target = [&](const json& call_args) {
        return session_target_refusal(name, call_args, ctx, principal, record.connection, prelogin_close_facts.has_value());
    };
    const bool attach_needs_resolution = name == "gui_session_attach" && args.is_object() && !args.contains("session_id");
    if (!attach_needs_resolution)
        if (auto refused = check_target(args)) return fail(refused->code.empty() ? "REFUSED" : refused->code, refused->message);

    // Broker-native lease control runs only after the same scope, owner, SAP-system and
    // saved-connection checks as ordinary calls. Its secret never enters CLI argv or audit.
    if (name == "gui_session_lease") return run_session_lease(*spec, args, principal, record, owner_pre_facts, ctx, fail);
    if (name == "gui_session_restart") return run_session_restart(args, record, ctx, fail);

    // A read-only token narrows the server mode for this call only (restored afterwards). An authorized selection-input
    // fill does the opposite for THAT call only: it lifts the handler's read-only guard (so the fill is not refused) and
    // restores the server value afterwards, also when the invocation throws. No other tool ever runs with the guard lifted.
    ReadOnlyScope read_only_scope(read_only_override_,
                      selection_input || (principal.read_only && !policy_.read_only),
                      selection_input ? false : true, policy_.read_only);

    // The same call also switches the handler into selection-input mode: the handler validates the LIVE control (plain
    // changeable text field, no credential id/name/label) and the live screen right before the write. Restored on every
    // path (the destructor runs for exceptions and for CALL_TIMEOUT unwinding as well). Without a hook the lifted guard
    // would be unchecked, so the call is refused.
    SelectionScope selection_scope(selection_input_override_, selection_input, selection_initial.program, selection_initial.screen_number);
    if (selection_input && !selection_input_override_)
        return fail("INPUT_TARGET_DENIED", "the server cannot validate the field before typing (fail closed)");

    // Effective policy: call argument > policy default > sticky default (the argument wins in build_argv).
    Policy effective = policy_;
    if (record.connection) effective.default_connection = record.connection;
    else if (!effective.default_connection) effective.default_connection = sticky_connection(principal_key(ctx.principal));

    // gui_session_attach without session_id: resolve through `list`.
    if (name == "gui_session_attach" && args.is_object() && !args.contains("session_id"))
        if (auto answered = resolve_attach_session(*spec, args, code, principal, check_target, fail))
            return *answered;

    // 4. build argv
    std::vector<std::string> argv;
    try {
        argv = spec->build_argv(args, effective);
    } catch (const std::invalid_argument& e) {
        return fail("INVALID_ARGUMENT", e.what());
    } catch (const std::exception& e) {
        return fail("INVALID_ARGUMENT", std::string("invalid arguments: ") + e.what());
    }
    record.argv = argv;
    record.command = command_of(argv);
    for (std::size_t i = 0; i + 1 < argv.size(); ++i)
        if (argv[i] == "--connection") record.connection = int_from_json(json(argv[i + 1]));

    LeaseWriteScope lease_scope;
    if (owner_mode(ctx) && !prelogin_close_facts &&
        lease_required_for_call(name, args))
        if (auto refused = begin_owner_lease(args, ctx, principal, owner_pre_facts, record, lease_scope))
            return fail(refused->code, refused->message, refused->hint);

    std::string expected_screen_guard;
    if (args.is_object() && args.contains("expected_screen_guard"))
        if (auto refused = check_screen_guard(args, ctx, owner_pre_facts, expected_screen_guard))
            return fail(refused->code, refused->message, refused->hint);

    if ((owner_pre_facts || prelogin_close_facts) && !owner_session_override_)
        return fail("OWNER_IDENTITY_UNKNOWN", "the server cannot bind this call to its checked SAP session");
    if (prelogin_close_facts) {
        bool current = false;
        try { current = ctx.reauthorize && ctx.reauthorize(); } catch (...) {}
        if (!current || !routing_state_->owns_prelogin(principal.id, *prelogin_close_facts->connection_id,
                                                        prelogin_close_facts->session_identity))
            return fail("OWNER_SESSION_UNAVAILABLE", "the requested SAP session is unavailable");
    }
    OwnerSessionScope owner_session_scope(owner_session_override_, owner_pre_facts ? owner_pre_facts : prelogin_close_facts);

    return invoke_and_finish(name, record, code, ctx, state, fail, argv, effective, expected_screen_guard, check_target);
}

/// gui_batch in owner mode: every item a screen-bound call on the batch's one explicit saved connection (set into
/// its arguments, as the lease when one is required), and that connection a session of an allowed owner identity.
/// Sets `connection`, `lease_id`, `needs_lease` and the session's `facts`.
std::optional<CommandDispatcher::CallRefusal> CommandDispatcher::prepare_owner_batch(
    const json& args, const CallContext& ctx, json& items, int& connection, std::string& lease_id, bool& needs_lease,
    std::optional<audit::SapFacts>& facts) {
    if (!args.contains("connection"))
        return CallRefusal{"BATCH_SESSION_REQUIRED", "owner-mode batches need an explicit saved connection"};
    connection = args["connection"].get<int>();
    lease_id = args.value("lease_id", std::string());
    needs_lease = false;
    for (auto& item : items) {
        const std::string name = item["tool"].get<std::string>();
        const ToolSpec* item_spec = find_spec(name);
        if (!item_spec || !command_table::tool_has(name, command_table::Trait::ScreenBound))
            return CallRefusal{"BATCH_SESSION_REQUIRED", "owner-mode batches may contain only calls to one established SAP session"};
        json arguments = item.value("arguments", json::object());
        if (arguments.contains("connection") && arguments["connection"] != connection)
            return CallRefusal{"BATCH_MIXED_SESSIONS", "batch items target different saved connections"};
        arguments["connection"] = connection;
        if (arguments.contains("lease_id") && arguments["lease_id"] != lease_id)
            return CallRefusal{"BATCH_MIXED_LEASES", "batch items present different session leases"};
        if (lease_required_for_call(name, arguments)) {
            needs_lease = true;
            if (lease_id.empty()) return CallRefusal{"LEASE_REQUIRED", "acquire a session lease for this batch"};
            arguments["lease_id"] = lease_id;
        }
        item["arguments"] = std::move(arguments);
    }
    if (facts_provider_) {
        try { facts = facts_provider_(connection); } catch (...) {}
    }
    if (!facts || facts->connection_id != connection || facts->system.empty() || facts->client.empty() ||
        facts->user.empty() || facts->session_identity.empty() ||
        !owner_identity_allowed(policy_, ctx.principal,
            sap_identity(*facts)))
        return CallRefusal{"OWNER_SESSION_UNAVAILABLE", "the requested SAP session is unavailable"};
    return std::nullopt;
}

ToolResult CommandDispatcher::run_batch(const std::string& batch_tool, const json& raw_args, const CallContext& ctx) {
    const ToolSpec* spec = find_spec(batch_tool);
    const bool read_only_batch = batch_tool == "gui_batch_read";
    json args = raw_args.is_null() ? json::object() : raw_args;
    // a refusal of the whole batch: one audit record
    auto batch_fail = [&](const std::string& reason, const std::string& message) {
        return audited(batch_tool, [&](McpCallRecord&, std::string& code) {
            code = reason;
            return error_result(reason, message);
        }, ctx, nullptr);
    };

    // Reject the whole batch while a required audit sink is unavailable. If a
    // denial append repairs the sink, a later request may run; this batch may not.
    if (policy_.audit_required && (!hook_ || mcp_audit_failed()))
        return batch_fail("AUDIT_UNAVAILABLE", "The required audit trail is unavailable; no batch action was run.");

    // gui_batch_read runs only steps that change nothing (Trait::ReadOnlyStep): any other item, a nested batch included,
    // refuses the whole batch before anything runs. Checked before the schema (whose tool enum would say the same as
    // INVALID_ARGUMENT) so that the refusal names its reason.
    if (read_only_batch && args.is_object() && args.contains("items") && args["items"].is_array()) {
        std::size_t index = 0;
        for (const auto& item : args["items"]) {
            ++index;
            if (!item.is_object() || !item.contains("tool") || !item["tool"].is_string()) continue;  // the schema reports it
            const std::string tool = item["tool"].get<std::string>();
            if (command_table::tool_has(tool, command_table::Trait::ReadOnlyStep)) {
                // an allowed tool whose arguments select SAP tabs is no read-only step either (review of #145)
                const json arguments = item.contains("arguments") ? item["arguments"] : json::object();
                const std::string why = command_table::batch_read_tab_selection(tool, arguments);
                if (why.empty()) continue;
                return batch_fail("BATCH_NOT_READ_ONLY",
                                  "batch item " + std::to_string(index) + " (" + tool + "): " + why +
                                      "; in gui_batch_read a screen read must pass no_tabs=true (no tab), and "
                                      "gui_element_get must not activate a tab. No item was run; use gui_batch to select tabs.");
            }
            std::string allowed;
            for (const auto& name : command_table::read_only_step_tools()) allowed += (allowed.empty() ? "" : ", ") + name;
            return batch_fail("BATCH_NOT_READ_ONLY",
                              "batch item " + std::to_string(index) + " (" + tool.substr(0, 64) +
                                  ") is not a read-only step; gui_batch_read runs only " + allowed +
                                  ". No item was run; use gui_batch for steps that can change state.");
        }
    }

    // Validate the whole batch up front (one audit record when it is rejected).
    std::string problem;
    try {
        validate_tool_arguments(args, spec->def.input_schema);
        std::set<std::string> binding_names;
        std::string previous_tool;
        for (const auto& item : args["items"]) {
            const std::string tool = item["tool"].get<std::string>();
            if (command_table::is_batch_tool(tool))
                throw std::invalid_argument(tool + " cannot be nested inside " + batch_tool);
            if (item.contains("expect") && tool != "gui_screen_find")
                throw std::invalid_argument("expect requires gui_screen_find");
            if (item.contains("when") && previous_tool != "gui_screen_find")
                throw std::invalid_argument("when requires an immediately preceding gui_screen_find");
            for (const char* key : {"expect", "when"})
                if (item.contains(key) && item[key].empty())
                    throw std::invalid_argument(std::string(key) + " requires title or transaction");
            if (item.contains("bind")) {
                if (tool != "gui_screen_find") throw std::invalid_argument("bind requires gui_screen_find");
                const std::string name = item["bind"].get<std::string>();
                if (!binding_names.insert(name).second) throw std::invalid_argument("duplicate batch binding name");
            }
            if (item.contains("ref")) {
                if (tool != "gui_element_click" && tool != "gui_element_get" &&
                    tool != "gui_element_fill" && tool != "gui_element_f4")
                    throw std::invalid_argument("ref requires an element tool");
                if (!binding_names.contains(item["ref"].get<std::string>()))
                    throw std::invalid_argument("ref must name an earlier binding");
                const json values = item.value("arguments", json::object());
                if (values.contains("element") || values.contains("id") || values.contains("element_id") ||
                    values.contains("fields"))
                    throw std::invalid_argument("ref cannot be combined with an explicit element or fields");
            }
            previous_tool = tool;
        }
    } catch (const std::exception& e) {
        problem = e.what();
    }
    if (!problem.empty()) return batch_fail("INVALID_ARGUMENT", problem);

    // Token authorization of the whole batch up front (scope "batch" + the static rules of every item; the
    // server's own read-only refusals and the SAP-system rule are applied per item at execution time).
    {
        Policy static_policy = policy_;
        static_policy.read_only = false;
        const PolicyDecision authz = auth::authorize_call(ctx.principal, *spec, spec->family, args, static_policy, std::nullopt,
                                                          std::nullopt, [this](const std::string& n) { return find_spec(n); });
        if (!authz.allowed) return batch_fail(authz.code.empty() ? "REFUSED" : authz.code, authz.message);
    }

    json items = args["items"];
    struct BatchPin {
        std::shared_ptr<SessionLeases> leases;
        std::string session, token, id;
        bool active = false;
        ~BatchPin() {
            if (active) leases->end_write(session, token, id, SessionLeases::Clock::now());
        }
    } pin;
    CallContext item_ctx = ctx;
    bool prepared_implicit = false;
    if (owner_mode(ctx)) {
        if (!args.contains("connection") && (startup_policy_ || policy_.prepare_missing_session)) {
            // Resolve one target before pinning the batch. This admits the first
            // operation but does not execute it or acquire a lease on its behalf.
            for (const auto& item : items) {
                const auto tool = item["tool"].get<std::string>();
                if (!command_table::tool_has(tool, command_table::Trait::ScreenBound) ||
                    item.value("arguments", json::object()).contains("connection"))
                    return batch_fail("BATCH_SESSION_REQUIRED", "Specify one batch connection; implicit startup cannot retarget named connections or lifecycle operations.");
            }
            const auto first_tool = items[0]["tool"].get<std::string>();
            const auto first_args = items[0].value("arguments", json::object());
            const auto* first_spec = find_spec(first_tool);
            if (!first_spec) return batch_fail("TOOL_NOT_FOUND", "The first batch tool is unavailable.");
            try { validate_tool_arguments(first_args, first_spec->def.input_schema); }
            catch (const std::exception& e) { return batch_fail("INVALID_ARGUMENT", e.what()); }
            McpCallRecord preparation;
            CallState preparation_state;
            const RefuseCall refuse_preparation = [&](const std::string& code, const std::string& message, const std::string& hint) {
                if (owner_boundary_error(code)) return batch_fail("OWNER_SESSION_UNAVAILABLE", "the requested SAP session is unavailable");
                return batch_fail(code, message + (hint.empty() ? "" : " " + hint));
            };
            if (auto refused = admit_call(first_tool, first_args, preparation, ctx, preparation_state, refuse_preparation))
                return *refused;
            if (!preparation_state.owner_pre_facts || !preparation_state.owner_pre_facts->connection_id)
                return batch_fail("OWNER_SESSION_UNAVAILABLE", "the requested SAP session is unavailable");
            args["connection"] = *preparation_state.owner_pre_facts->connection_id;
            prepared_implicit = true;
            if (preparation_state.startup_changed_screen && std::any_of(items.begin(), items.end(), [](const json& item) {
                    return !command_table::can_continue_after_startup(item["tool"].get<std::string>());
                })) {
                const auto detail = startup::observation_required(args["connection"].get<int>());
                auto failure = batch_fail("SESSION_PREPARED", detail.error.at("message").get<std::string>());
                failure.structured = detail.to_json();
                return failure;
            }
        }
        int connection = 0;
        std::string lease_id;
        bool needs_lease = false;
        std::optional<audit::SapFacts> facts;
        if (auto refused = prepare_owner_batch(args, ctx, items, connection, lease_id, needs_lease, facts)) {
            auto failure = batch_fail(refused->code, refused->message);
            if (prepared_implicit && (refused->code == "LEASE_REQUIRED" || refused->code == "LEASE_UNAVAILABLE")) {
                auto detail = Result::fail(refused->code, refused->message,
                    json::array({"Acquire a lease for the reported connection and retry the batch. No batch item ran."}));
                detail.error["connection_file_id"] = connection;
                detail.error["original_operation_run"] = false;
                failure.structured = detail.to_json();
            }
            return failure;
        }
        if (needs_lease) {
            if (!session_leases_ || ctx.principal.id.empty())
                return batch_fail("LEASE_UNAVAILABLE", "the session lease cannot be verified");
            pin.leases = session_leases_;
            pin.session = facts->session_identity;
            pin.token = ctx.principal.id;
            pin.id = lease_id;
            pin.active = pin.leases->begin_write(pin.session, pin.token, pin.id, SessionLeases::Clock::now());
            if (!pin.active) return batch_fail("LEASE_REQUIRED", "the session lease is missing or expired");
            item_ctx.batch_lease = CallContext::BatchLease{pin.session, pin.token, pin.id, connection};
        }
    }

    const bool stop_on_error = args.value("stop_on_error", true);
    const bool batch_observation_required = std::any_of(items.begin(), items.end(), [](const json& item) {
        return !command_table::can_continue_after_startup(item["tool"].get<std::string>());
    });
    const bool summary_mode = args.value("result_mode", std::string("full")) == "summary";
    struct BoundElement {
        std::string id;
        std::string guard;
        std::string session;
        std::string window_title;
        std::optional<int> connection;
        std::string error;
    };
    std::map<std::string, BoundElement> bindings;
    json last_observation;
    std::string last_observation_guard, last_observation_session;
    std::string last_observation_title;
    std::optional<int> last_observation_connection;
    const std::optional<int> batch_connection = args.contains("connection")
        ? std::optional<int>(args["connection"].get<int>()) : std::nullopt;
    json summary = json::array();
    std::string body;
    json images = json::array();
    bool any_failed = false, stopped = false, left_allowlist = false, cancelled = false;
    const std::size_t total = items.size();
    std::size_t index = 0;
    for (const auto& item : items) {
        ++index;
        const std::string tool = item["tool"].get<std::string>();
        if (stopped || (ctx.cancelled && ctx.cancelled())) {
            if (!stopped) any_failed = cancelled = true;
            stopped = true;
            summary.push_back({{"tool", tool}, {"ok", false}, {"skipped", true}});
            if (ctx.report_progress) {
                try { ctx.report_progress(static_cast<double>(index), static_cast<double>(total), "batch item skipped"); }
                catch (...) {}
            }
            continue;
        }
        if (item.contains("when") && !screen_condition_matches(item["when"], last_observation)) {
            summary.push_back({{"tool", tool}, {"ok", true}, {"skipped", true}});
            if (ctx.report_progress) {
                try { ctx.report_progress(static_cast<double>(index), static_cast<double>(total), "batch condition skipped item"); }
                catch (...) {}
            }
            continue;
        }
        std::string code;
        const auto item_started = std::chrono::steady_clock::now();
        McpCallRecord item_record;
        json resolved_args = item.contains("arguments") ? item["arguments"] : json::object();
        ToolResult r;
        std::string condition_refusal;
        if (item.contains("when")) {
            std::optional<audit::SapFacts> current;
            if (facts_provider_) {
                try { current = facts_provider_(batch_connection); } catch (...) {}
            }
            if (!current || last_observation_guard.empty() ||
                current->session_identity != last_observation_session ||
                current->connection_id != last_observation_connection ||
                current->window_title != last_observation_title ||
                screen_guard_for(*current) != last_observation_guard)
                condition_refusal = "SCREEN_CHANGED";
            else if (owner_mode(item_ctx)) {
                const ToolSpec* target = find_spec(tool);
                if (target && target->def.input_schema.value("properties", json::object()).contains("expected_screen_guard"))
                    resolved_args["expected_screen_guard"] = last_observation_guard;
            }
        }
        if (!condition_refusal.empty()) {
            r = audited(tool, [&](McpCallRecord&, std::string& out_code) {
                out_code = condition_refusal;
                return error_result(out_code, "the SAP session or dynpro changed since the batch condition was observed");
            }, item_ctx, &code, &item_record);
        } else if (item.contains("ref")) {
            const BoundElement& binding = bindings.at(item["ref"].get<std::string>());
            std::string refusal = binding.error;
            if (refusal.empty()) {
                std::optional<audit::SapFacts> current;
                if (facts_provider_) {
                    try { current = facts_provider_(batch_connection); } catch (...) {}
                }
                if (!current || current->session_identity != binding.session ||
                    current->connection_id != binding.connection ||
                    current->window_title != binding.window_title ||
                    screen_guard_for(*current) != binding.guard)
                    refusal = "SCREEN_CHANGED";
            }
            if (!refusal.empty()) {
                r = audited(tool, [&](McpCallRecord&, std::string& out_code) {
                    out_code = refusal;
                    return error_result(refusal, "the bound element is ambiguous, unavailable, or its SAP screen changed");
                }, item_ctx, &code, &item_record);
            } else {
                resolved_args["element"] = binding.id;
                if (owner_mode(item_ctx)) resolved_args["expected_screen_guard"] = binding.guard;
                r = run_single(tool, resolved_args, item_ctx, &code, &item_record, prepared_implicit && index == 1, batch_observation_required);
            }
        } else {
            if (item.contains("expect")) {
                r = audited(tool, [&](McpCallRecord& record, std::string& out_code) {
                    ToolResult observed = execute_call(tool, resolved_args, record, out_code, item_ctx, prepared_implicit && index == 1, batch_observation_required);
                    if (!observed.is_error && (!observed.structured ||
                        !observed.structured->contains("data") ||
                        !screen_condition_matches(item["expect"], (*observed.structured)["data"]))) {
                        out_code = "SCREEN_ASSERTION_FAILED";
                        return error_result(out_code, "the SAP screen did not match the declared title or transaction");
                    }
                    return observed;
                }, item_ctx, &code, &item_record);
            } else {
                r = run_single(tool, resolved_args, item_ctx, &code, &item_record, prepared_implicit && index == 1, batch_observation_required);
            }
        }
        last_observation = json();
        last_observation_guard.clear();
        last_observation_session.clear();
        last_observation_title.clear();
        last_observation_connection.reset();
        if (tool == "gui_screen_find" && !r.is_error && r.structured && r.structured->contains("data")) {
            last_observation = (*r.structured)["data"];
            if (facts_provider_) {
                try {
                    if (const auto observed = facts_provider_(batch_connection)) {
                        last_observation_guard = screen_guard_for(*observed);
                        last_observation_session = observed->session_identity;
                        last_observation_title = last_observation.value("title", std::string());
                        last_observation_connection = observed->connection_id;
                    }
                } catch (...) {}
            }
        }
        if (item.contains("bind")) {
            BoundElement binding;
            binding.error = "BIND_RESULT_UNAVAILABLE";
            if (!r.is_error && r.structured && r.structured->is_object() &&
                r.structured->contains("data") && (*r.structured)["data"].is_object()) {
                const json& data = (*r.structured)["data"];
                if (data.value("element_count", 0) != 1 || data.value("match_limit_reached", true) ||
                    data.value("scan_limit_reached", true)) {
                    binding.error = "BIND_NOT_UNIQUE";
                } else if (data.contains("elements") && data["elements"].is_array() && data["elements"].size() == 1 &&
                           data["elements"][0].contains("id") && data["elements"][0]["id"].is_string()) {
                    binding.id = data["elements"][0]["id"].get<std::string>();
                    std::optional<audit::SapFacts> facts;
                    if (facts_provider_) {
                        try { facts = facts_provider_(batch_connection); } catch (...) {}
                    }
                    if (facts) {
                        binding.guard = screen_guard_for(*facts);
                        binding.session = facts->session_identity;
                        binding.window_title = data.value("title", std::string());
                        binding.connection = facts->connection_id;
                        if (!binding.id.empty() && !binding.guard.empty() && !binding.session.empty() &&
                            !binding.window_title.empty() && binding.window_title == facts->window_title)
                            binding.error.clear();
                    }
                }
            }
            bindings.emplace(item["bind"].get<std::string>(), std::move(binding));
        }
        json entry = {{"tool", tool}, {"ok", !r.is_error}};
        if (summary_mode) {
            entry["duration_ms"] = std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - item_started).count();
            entry["text_bytes"] = text_of(r).size();
            entry["phases"] = {{"facts_pre_ms", item_record.facts_pre_ms},
                                {"invoke_ms", item_record.invoke_ms},
                                {"facts_post_ms", item_record.facts_post_ms},
                                {"format_ms", item_record.format_ms},
                                {"sap_action_ms", item_record.sap_action_ms},
                                {"pre_invoke_ms", item_record.pre_invoke_ms},
                                {"post_invoke_ms", item_record.post_invoke_ms}};
            entry["phases"]["owner_postcheck_ms"] = item_record.owner_postcheck_ms;
        }
        if (r.structured && r.structured->is_object() && r.structured->contains("tcode_left_allowlist")) {
            entry["tcode_left_allowlist"] = true;
            left_allowlist = true;
        }
        if (r.is_error) {
            entry["error_code"] = code;
            if (summary_mode) {
                std::string message = text_of(r);
                const auto colon = message.find(": ");
                if (message.rfind("ERROR ", 0) == 0 && colon != std::string::npos)
                    message.erase(0, colon + 2);
                message.resize(std::min<std::size_t>(message.find('\n'), 240));
                entry["message"] = message;
            }
            any_failed = true;
            if (stop_on_error || code == "SESSION_PREPARED" || code == hang::kGuiRestartedCode) stopped = true;
        }
        const bool include_result = item.value("include_result", false);
        if (summary_mode && include_result) entry["result"] = text_of(r);
        summary.push_back(entry);
        if (!summary_mode)
            body += "\n--- [" + std::to_string(index) + "/" + std::to_string(total) + "] " + tool + " ---\n" + text_of(r);
        for (const auto& block : r.content)
            if (block.is_object() && block.value("type", "") == "image" && (!summary_mode || include_result)) images.push_back(block);
        if (ctx.report_progress) {
            try { ctx.report_progress(static_cast<double>(index), static_cast<double>(total), "batch item completed"); }
            catch (...) {}
        }
    }

    ToolResult out;
    out.is_error = any_failed;
    json text_summary = summary;
    if (summary_mode)
        for (auto& entry : text_summary) entry.erase("result");
    out.content.push_back(json{{"type", "text"}, {"text", dump_compact(text_summary) + body}});
    for (const auto& image : images) out.content.push_back(image);
    if (summary_mode) out.structured = json{{"items", summary}};
    if (left_allowlist) out.structured = json{{"tcode_left_allowlist", true}};
    if (cancelled) {
        // the caller cancelled (over the link: the gateway's time limit): it reports exactly which steps ran
        if (!out.structured) out.structured = json::object();
        (*out.structured)["cancelled"] = true;
        (*out.structured)["items"] = summary;
    }
    return out;
}

ToolResult CommandDispatcher::call_tool(const std::string& name, const json& args, const CallContext& ctx) {
    // Issue #155, second variant: if this call blocks in SAP GUI, the transport asks the watch at its deadline.
    hang::RestartPermit permit = blocked_call_permit(args, ctx);
    if (!permit.allowed) {
        blocked_call_watch_.set_revalidate({});   // nothing to revalidate: the watch will not end SAP GUI
    } else {
        auto policy = startup_policy_;
        auto approval = hang_recovery_.approval_pending;
        std::string expected_default;
        try { if (policy) expected_default = policy().default_connection; } catch (...) {}
        const bool link_request = ctx.link_request, granted = ctx.sap_startup_granted;
        blocked_call_watch_.set_revalidate([policy, approval, expected_default, link_request, granted]() -> std::string {
            if (!policy) return "startup_unavailable";
            auto current = policy();
            current.link_request = link_request;
            current.gateway_allowed = granted;
            if (auto denied = startup::check(current)) return denied->error.value("code", std::string("SAP_AUTOSTART_DISABLED"));
            if (!sap::ConnectionLauncher::matches_connection_name(expected_default, current.default_connection))
                return "SAP_STARTUP_CONFIG_CHANGED";
            bool waiting = false;
            try { waiting = approval && approval(); } catch (...) { waiting = true; }
            return waiting ? "approval_pending" : "";
        });
    }
    blocked_call_watch_.arm(name, std::move(permit));
    struct Disarm {
        CommandDispatcher& d;
        const CallContext& ctx;
        bool responsive = false;
        ~Disarm() {
            if (d.blocked_call_watch_.disarm()) {
                // SAP GUI was ended while this call blocked: drop its COM objects and targets here, on the COM thread
                try { if (d.hang_recovery_.after_external_end) d.hang_recovery_.after_external_end(); } catch (...) {}
                d.routing_state_->clear_sticky(principal_key(ctx.principal));
                d.hang_detector_ = hang::Detector();
                d.hang_detector_.note_restart();   // one restart per episode, shared by both recoveries
            } else if (responsive) {
                d.blocked_call_watch_.note_responsive();
            }
        }
    } disarm{*this, ctx};
    ToolResult out = call_tool_armed(name, args, ctx);
    // only a call that worked on a SAP screen proves the GUI reacts again (renews the restart)
    disarm.responsive = !out.is_error && command_table::tool_has(name, command_table::Trait::ScreenBound);
    return out;
}

ToolResult CommandDispatcher::call_tool_armed(const std::string& name, const json& args, const CallContext& ctx) {
    std::shared_ptr<void> looked_up;  // held for the whole call (gui_batch: all its steps)
    if (before_call_) {
        try {
            looked_up = before_call_();
        } catch (const std::exception& e) {
            spdlog::warn("Looking up SAP Logon before {} failed: {}", name, e.what());
        }
    }
    if (command_table::is_batch_tool(name) && find_spec(name)) return run_batch(name, args, ctx);
    return run_single(name, args, ctx);
}

// ---------------------------------------------------------------------------------------------
// Registry invoker
// ---------------------------------------------------------------------------------------------
Invoker make_registry_invoker(const std::function<cli::CommandHandler&()>& get_handler) {
    return [get_handler](const std::vector<std::string>& tool_argv) -> Result {
        CLI::App app{"fairyfly"};
        commands::build_command_tree(app);  // registry and CLI tree belong to this worker thread

        static std::once_flag renderers_registered;
        std::call_once(renderers_registered, [] { sap::renderers::register_all_renderers(); });

        std::vector<std::string> full{"fairyfly"};
        full.insert(full.end(), tool_argv.begin(), tool_argv.end());
        std::vector<const char*> ptrs;
        ptrs.reserve(full.size());
        for (const auto& a : full) ptrs.push_back(a.c_str());

        try {
            app.parse(static_cast<int>(ptrs.size()), ptrs.data());  // never app.exit(): it prints
        } catch (const CLI::ParseError& e) {
            return Result::fail("INVALID_ARGUMENT", e.what());
        }

        try {
            return commands::CommandRegistry::instance().execute_active_command(get_handler());
        } catch (const UserError& e) {
            return Result::fail("USER_ERROR", e.what());
        } catch (const SystemError& e) {
            return Result::fail("SYSTEM_ERROR", e.what());
#ifdef _WIN32
        } catch (const _com_error& e) {
            return Result::fail("COM_ERROR", "COM operation failed (HRESULT " + std::to_string(static_cast<unsigned long>(e.Error())) + ")");
#endif
        } catch (const std::exception& e) {
            return Result::fail("INTERNAL_ERROR", e.what());
        } catch (...) {
            return Result::fail("INTERNAL_ERROR", "Unknown failure while executing command");
        }
    };
}

} // namespace fairyfly::mcp
