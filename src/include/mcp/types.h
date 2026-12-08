#pragma once
// FROZEN shared contract of the MCP server (Phase 0). Three modules are implemented in parallel
// against this header; change it only through the orchestrator.

#include <cstddef>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <nlohmann/json.hpp>

#include "include/core.h"  // fairyfly::Result
#include "include/audit_log.h"
#include "include/mcp/constants.h"
#include "include/mcp/principal.h"

namespace fairyfly::mcp {

using json = nlohmann::json;
using fairyfly::Result;

// ---- JSON-RPC 2.0 / MCP error codes ---------------------------------------------------------
inline constexpr int kParseError = -32700;           ///< line is not valid JSON
inline constexpr int kInvalidRequest = -32600;       ///< valid JSON but not a valid JSON-RPC message
inline constexpr int kMethodNotFound = -32601;       ///< unknown method (also used for server/discover)
inline constexpr int kInvalidParams = -32602;        ///< bad params (unknown tool, malformed arguments)
inline constexpr int kInternalError = -32603;        ///< unexpected server failure
inline constexpr int kServerNotInitialized = -32002; ///< request before initialize/initialized
inline constexpr int kServerBusy = -32000;           ///< call queue full (max_queue) or timed out

// ---- Transport ------------------------------------------------------------------------------
/// One newline-delimited JSON message per line. Implementations: StdioTransport, StringTransport.
class Transport {
public:
    virtual ~Transport() = default;
    /// Reads one line (without the trailing '\n' / '\r\n'). Returns false on EOF.
    virtual bool read_line(std::string& line) = 0;
    /// Thread-safe: writes `line` + '\n' atomically w.r.t. other writers and flushes.
    virtual void write_line(std::string_view line) = 0;
};

// ---- Tool model -----------------------------------------------------------------------------
/// What tools/list advertises for one tool.
struct ToolDef {
    std::string name;         ///< e.g. "gui_screen_read" (all tools are prefixed gui_)
    std::string title;        ///< human readable title
    std::string description;  ///< model-facing description
    json input_schema;        ///< JSON Schema object for the arguments
    json annotations;         ///< MCP annotations (readOnlyHint, destructiveHint, ...); null = none
    json meta;                ///< optional _meta object; null = none
};

/// What a tool call returns (mapped to the MCP tools/call result).
struct ToolResult {
    json content = json::array();   ///< MCP content blocks ({"type":"text","text":...}, image, ...)
    std::optional<json> structured; ///< structuredContent, when present
    bool is_error = false;          ///< tool-level failure (NOT a JSON-RPC error)
};

/// Per-call context handed to the provider by the server.
struct CallContext {
    struct BatchLease {
        std::string session_identity;
        std::string token_id;
        std::string lease_id;
        int connection = -1;
    };
    json request_id;                       ///< JSON-RPC id of the tools/call request
    std::optional<json> progress_token;    ///< params._meta.progressToken when supplied
    std::function<bool()> cancelled;       ///< polled by long calls; true after notifications/cancelled
    /// HTTP worker handoff: refreshes the bearer token immediately before each
    /// private worker action (including screenshot retries). Empty fails closed.
    std::function<bool()> reauthorize;
    Principal principal;                   ///< caller identity (default: local stdio principal)
    ProtocolEra era = ProtocolEra::Legacy; ///< protocol era of this request
    bool http = false;                     ///< transport: false = stdio
    bool link_request = false;             ///< signed gateway call, independent of HTTP transport
    bool sap_startup_granted = false;      ///< verified gateway grant; never a tool argument
    std::optional<BatchLease> batch_lease; ///< broker-only pin for a single-session batch
    /// Optional progress reporter (added for the HTTP/SSE transport, additive): emits a
    /// notifications/progress event when the client supplied a progressToken. Empty = no reporting.
    /// Providers may call it from the main thread between GUI steps; it never blocks.
    std::function<void(double progress, std::optional<double> total, const std::string& message)> report_progress;
};

/// Backend of the server: exposes tools and runs them. Called ONLY from the main (COM) thread,
/// one call at a time.
class ToolProvider {
public:
    virtual ~ToolProvider() = default;
    virtual std::vector<ToolDef> list_tools() const = 0;
    /// tools/list as seen by one caller (remote HTTP: hides tools outside the token's scopes). Additive; the
    /// default is the unfiltered list (stdio has no tokens).
    virtual std::vector<ToolDef> list_tools_for(const Principal& principal) const {
        (void)principal;
        return list_tools();
    }
    /// True when `name` is a tool this provider can answer for, even if it is currently hidden from
    /// list_tools() (for example write tools in read-only mode). The server answers unknown names
    /// with the protocol error -32602; known-but-hidden names reach call_tool(), which returns a
    /// model-readable isError result (TOOL_UNAVAILABLE_READ_ONLY). Default: listed tools only.
    /// Issue #155: called on the transport's watchdog thread when the running tools/call reached its deadline.
    /// nullopt: answer the generic CALL_TIMEOUT. Otherwise the error object {code, message, hint, ...} to answer
    /// with (a frozen SAP GUI, possibly restarted). Must not touch COM. Default: nothing to say.
    virtual std::optional<json> on_call_deadline(const std::string& tool, long long elapsed_ms) {
        (void)tool;
        (void)elapsed_ms;
        return std::nullopt;
    }
    virtual bool has_tool(const std::string& name) const {
        for (const auto& tool : list_tools())
            if (tool.name == name) return true;
        return false;
    }
    virtual ToolResult call_tool(const std::string& name, const json& args, const CallContext& ctx) = 0;
    /// Receives initialize.params.clientInfo (for auditing). Default: ignore.
    virtual void set_client_info(const json& client_info) { (void)client_info; }
};

/// Protocol-level server settings.
struct ServerOptions {
    std::string name = "fairyfly";
    std::string version;       ///< server version reported in initialize
    std::string instructions;  ///< initialize.instructions
    /// Newest first; the server echoes the client's version when supported, else its newest.
    std::vector<std::string> protocol_versions = stdio_protocol_versions();
    std::size_t max_queue = 16;      ///< max queued tools/call requests (beyond: kServerBusy)
    int call_timeout_ms = 120000;    ///< soft per-call timeout
};

/// Effective runtime policy used by the dispatcher/policy/shaper (after env cap and flags).
struct Policy {
    bool read_only = true;                   ///< write tools hidden and refused
    bool allow_write = false;                ///< the effective write mode (!read_only); fail-safe struct default
    std::optional<int> default_connection;   ///< used when a tool call omits "connection"
    std::string default_format = "markdown"; ///< "markdown" | "json" for text-y tools
    std::size_t max_result_chars = 60000;    ///< truncation cap for text results
    std::size_t max_image_bytes = 2 * 1024 * 1024; ///< cap for base64-decoded image payloads
    int max_calls_per_minute = 120;          ///< RateLimiter budget
    /// --audit-required / FAIRYFLY_AUDIT=required: a tool call whose audit record could not be
    /// written is reported as AUDIT_UNAVAILABLE (the action itself already ran).
    bool audit_required = false;
    /// Exact SID/CLIENT/USER identities that remote clients may operate; empty disables this opt-in gate.
    std::vector<std::string> owner_sap_identities;
    /// stdio and link: a call that finds no saved connection attaches to the only open SAP GUI session and runs again.
    bool auto_attach = false;
    /// How the person at the desktop allows changes, in read-only refusals (empty: restart with `mcp --allow-write`).
    std::string allow_write_hint;
    /// link: how changes are allowed when the call itself was granted read-only (the organisation's switch in the
    /// fairyfly web app, not this desktop); empty: no such hint.
    std::string grant_write_hint;
    bool prepare_missing_session = false; ///< route unbound requests to the authorized startup dispatcher
};

/// Parsed options of `fairyfly mcp` (raw CLI values, before the env cap is applied).
struct ServeOptions {
    bool startup_tray_mode = false; ///< internal: use shared local startup checkbox instead of headless CLI opt-in
    bool read_only = false;   ///< --read-only / mode.read_only: the only switch that turns write mode off
    /// --allow-write / mode.allow_write: no effect since 2026.12 (write mode is the default); kept so old command
    /// lines and mcp.yaml files keep working (false, so `mcp config show` does not present it as active).
    bool allow_write = false;
    std::optional<int> default_connection;
    std::string format = "markdown";
    std::size_t max_result_chars = 60000;
    std::size_t max_image_bytes = 2097152;
    int max_calls_per_minute = 120;
    int call_timeout_ms = 120000;
    std::string transport = "stdio"; ///< only "stdio" is implemented
    int port = 0;                    ///< reserved for a future http transport
    /// `--tools` (added in 0.2.0, additive): expose only tools of these families; empty = all.
    std::vector<std::string> families;
    // ---- remote MCP over HTTP (added in the protocol-core phase, additive) ----
    bool http = false;                       ///< --http (or --transport http)
    std::string host = "127.0.0.1";          ///< --mcp-host
    std::vector<std::string> allowed_hosts;  ///< --allowed-hosts: extra Host header values accepted
    std::vector<std::string> cors_origins;   ///< --cors-origin: accepted Origin values ("" = none)
    bool insecure_no_auth = false;           ///< --insecure-no-auth: AllowAllAuthenticator
    bool sse = true;                         ///< --sse / --no-sse
    // ---- http.sys listener (additive) ----
    /// Serve HTTPS (TLS terminated in-kernel by http.sys with the certificate bound by `mcp setup`).
    bool tls = false;
    /// Client allow-list (IPv4/IPv6 addresses or CIDR blocks). Empty = no restriction.
    std::vector<std::string> allow_ip;
    bool allow_ip_include_loopback = false; ///< Also require loopback peers to match a nonempty allow-list.
    /// Permit plain HTTP on a non-loopback host (flag only; never read from the config file).
    bool insecure_http = false;
    /// Exact SID/CLIENT/USER identities allowed through this HTTP endpoint; empty disables owner filtering.
    std::vector<std::string> owner_sap_identities;
    /// mcp.yaml / FAIRYFLY_MCP_AUDIT_*: below FAIRYFLY_AUDIT* and --no-audit/--audit-required (audit::resolve_config).
    audit::AuditFileSettings audit_file;
};

/// How a tool renders its result.
enum class ToolOutput { Text, Markdown, Json, Image };

/// Catalog entry: tool definition + how to turn arguments into a CLI invocation.
struct ToolSpec {
    ToolDef def;
    std::string family;                 ///< tool family = the CLI noun ("element", "session", ...; added in 0.2.0)
    bool write_tool = false;            ///< state-changing: hidden and refused in read-only mode
    ToolOutput output = ToolOutput::Json;
    /// Returns the FULL CLI argv WITHOUT the leading program name, e.g. {"screen","read","--tab","t"}.
    /// Throws std::invalid_argument with a model-readable message for bad arguments.
    std::function<std::vector<std::string>(const json& args, const Policy&)> build_argv;
};

/// Outcome of a policy check for one call.
struct PolicyDecision {
    bool allowed = true;
    std::string code;     ///< machine code when refused (e.g. READ_ONLY, RATE_LIMITED)
    std::string message;  ///< model-readable reason when refused
};

/// One audited MCP tool call (mapped onto audit::AuditRecord by mcp_audit).
struct McpCallRecord {
    std::string tool;                  ///< MCP tool name
    std::string command;               ///< CLI subcommand it ran ("" if refused before running)
    std::vector<std::string> argv;     ///< argv without program name (redacted downstream)
    std::optional<int> connection;
    std::optional<audit::SapFacts> sap; ///< checked live target facts for audit, especially private worker lanes
    std::string status;                ///< "success" | "error" | "refused"
    std::string error_code;            ///< machine code only, never messages
    std::string client;                ///< "name/version" of the MCP client
    std::string request_id;            ///< JSON-RPC id rendered as text
    long long duration_ms = 0;
    bool read_only = true;
    std::string principal;             ///< token name ("stdio" locally)
    std::string token_id;              ///< non-secret issuance ID; distinguishes rotated tokens with the same name
    std::string remote_addr;           ///< client address for HTTP, "" for stdio
    std::string transport = "stdio";   ///< "stdio" | "http"
    std::string era;                   ///< "legacy" | "stateless" | ""
    bool tcode_left_allowlist = false; ///< post-call re-check found the transaction outside the token's T-code allowlist
    bool input_allowed = false;        ///< a read-only token typed into a selection field through allow_selection_input (audited only when true; never the value)
    /// Step timing of the call (additive; 0 = step not run). facts_pre: SAP facts lookup before the authorization, invoke: the
    /// CLI invocation, facts_post: the facts re-check after it. Audited only when > 0.
    long long facts_pre_ms = 0;
    long long invoke_ms = 0;
    long long facts_post_ms = 0;
    long long format_ms = 0;         ///< Result rendering in the dispatcher (0 when not reached)
    long long sap_action_ms = 0;     ///< worker/CLI Result.duration, when supplied (not a queue measurement)
    long long pre_invoke_ms = 0;     ///< dispatcher checks and preparation before worker/CLI invocation
    long long post_invoke_ms = 0;    ///< dispatcher checks and shaping after worker/CLI invocation
    long long owner_postcheck_ms = 0; ///< owner session identity verification after invocation
};

/// Receives one record per tools/call. Never throws.
using AuditHook = std::function<void(const McpCallRecord&)>;

/// Runs one CLI invocation (argv WITHOUT program name) through the command registry and returns
/// its Result. Main thread only.
using Invoker = std::function<Result(const std::vector<std::string>& argv)>;

} // namespace fairyfly::mcp
