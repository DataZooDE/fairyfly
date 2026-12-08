#include "include/commands/mcp_command.h"

#include <memory>

#include "include/command_table.h"
#include "include/config/mcp_config.h"

namespace fairyfly {
namespace commands {

namespace {
/// The help text with the key table's default, so --help, `mcp config show` and the template cannot disagree.
std::string with_default(const std::string& text, const char* key) {
    const config::KeySpec* spec = config::find_key(key);
    return spec && spec->def ? text + " (default " + config::default_text(*spec) + ")" : text;
}
/// The values the key table allows.
CLI::IsMember allowed(const char* key) { return CLI::IsMember(config::find_key(key)->allowed); }
}  // namespace

CLI::App* McpCommand::setup_cli(CLI::App& app) {
    cmd_ = noun_app(app, "mcp");
    cmd_->footer(R"HELP(Usage notes:
Starts an MCP server; this is a long-running command.
For agents using MCP, inspect tools/list and their schemas. Tool families can be filtered.
Write mode is the server default (since 2026.12); --read-only or FAIRYFLY_READ_ONLY=1 switch it off.
HTTP requires token/config setup.
Examples:
  fairyfly mcp --tools session,connection,screen,element,transaction
  fairyfly mcp tools --markdown
)HELP");
    cmd_->add_flag("--read-only", options_.read_only,
                   "Read-only guard mode: state-changing actions are refused, write tools are hidden (otherwise write mode); FAIRYFLY_READ_ONLY=1 forces it");
    cmd_->add_flag("--allow-write", options_.allow_write,
                   with_default("No effect since 2026.12: write mode is on unless --read-only (kept for old command lines)",
                                "mode.allow_write"));
    cmd_->add_option("--default-connection", default_connection_,
                     "Connection index used when a tool call omits 'connection'");
    cmd_->add_option("--format", options_.format, with_default("Text format of tool results: markdown or json", "format"))
        ->check(allowed("format"));
    cmd_->add_option("--max-result-chars", options_.max_result_chars,
                     with_default("Truncate text results beyond this many characters", "limits.max_result_chars"));
    cmd_->add_option("--max-image-bytes", options_.max_image_bytes,
                     with_default("Refuse images larger than this many bytes", "limits.max_image_bytes"));
    cmd_->add_option("--max-calls-per-minute", options_.max_calls_per_minute,
                     with_default("Rate limit for tool calls", "limits.max_calls_per_minute"));
    cmd_->add_option("--call-timeout-ms", options_.call_timeout_ms,
                     with_default("Soft timeout per tool call in milliseconds", "limits.call_timeout_ms"));
    cmd_->add_option("--transport", options_.transport, with_default("Transport: stdio or http (same as --http)", "server.transport"))
        ->check(allowed("server.transport"));
    cmd_->add_flag("--http", http_flag_,
                   "Serve MCP over HTTP or HTTPS (http.sys) instead of stdio");
    cmd_->add_option("--mcp-host", options_.host, with_default("HTTP bind address", "server.host"));
    cmd_->add_option("--mcp-port,--port", options_.port, with_default("HTTP port", "server.port"));
    cmd_->add_flag("--tls,!--no-tls", options_.tls,
                   "HTTP only: serve HTTPS; http.sys terminates TLS with the certificate bound by 'fairyfly mcp setup'");
    cmd_->add_option("--allow-ip", options_.allow_ip,
                     with_default("HTTP only: accept clients only from these addresses or CIDR blocks (comma separated; "
                                  "loopback is exempt unless --allow-ip-include-loopback)", "server.allow_ip"))
        ->delimiter(',');
    cmd_->add_flag("--allow-ip-include-loopback", options_.allow_ip_include_loopback,
                   "HTTP only: require loopback peers to match a nonempty --allow-ip list too");
    cmd_->add_flag("--insecure-http", options_.insecure_http,
                   "HTTP only: allow plain HTTP on a non-loopback host (dangerous; flag only, never from config)");
    cmd_->add_option("--allowed-hosts", options_.allowed_hosts,
                     with_default("Extra Host header values accepted besides loopback (comma separated; DNS-rebinding defence)",
                                  "server.allowed_hosts"))
        ->delimiter(',');
    cmd_->add_option("--cors-origin", options_.cors_origins,
                     with_default("Origin values accepted (comma separated or repeated); requests with another Origin are rejected",
                                  "server.cors_origins"))
        ->delimiter(',');
    cmd_->add_flag("--insecure-no-auth", options_.insecure_no_auth,
                   "HTTP only: disable authentication (dangerous; for local experiments)");
    cmd_->add_flag("--sse,!--no-sse", options_.sse, with_default("HTTP only: allow SSE streaming for tools/call", "server.sse"));
    cmd_->add_option("--tools", tools_filter_,
                     with_default("Only expose the tools of these families (comma or space separated), e.g. "
                                  "\"session,screen,element\". Families: " + [] {
                                      std::string out;
                                      for (const auto& family : command_table::families()) out += (out.empty() ? "" : ", ") + family;
                                      return out;
                                  }(), "tools.families"));
    cmd_->add_option("--audit-retention-days", audit_retention_days_,
                     "Delete whole monthly audit files of the data directory once their month ended this many days ago "
                     "(0 = keep forever, else at least 7; never the current month; also audit.retention_days)");

    tools_cmd_ = add_leaf(app, {"mcp", "tools"});
    tools_cmd_->footer(R"HELP(Usage notes:
Prints the registered MCP tool catalog without starting a server.
Example: fairyfly mcp tools --markdown
)HELP");
    tools_cmd_->add_flag("--markdown", tools_markdown_, "Print the tool table as Markdown");
    setup_mcp_extras(*cmd_, extras_);
    return cmd_;
}

Result McpCommand::execute(cli::CommandHandler& handler) {
    (void)handler;
    // cli_entry.cpp calls mcp::run_mcp() for this command; reaching here means the registry
    // was executed directly, which is not a supported entry point.
    return Result::fail("MCP_UNAVAILABLE", "MCP server is not available through this entry point");
}

mcp::ServeOptions McpCommand::options() const {
    mcp::ServeOptions out = options_;
    out.http = http_flag_ || options_.transport == "http";
    if (out.http) out.transport = "http";
    if (default_connection_ >= 0) out.default_connection = default_connection_;
    out.families = command_table::parse_family_list(tools_filter_);
    return out;
}

// Factory function
std::unique_ptr<CommandBase> create_mcp_command() {
    return std::make_unique<McpCommand>();
}

} // namespace commands
} // namespace fairyfly
