#include <catch2/catch_test_macros.hpp>

#include <CLI/CLI.hpp>
#include <algorithm>
#include <filesystem>
#include <fstream>
#include <set>
#include <sstream>

#include "include/command_table.h"
#include "include/commands/cli_app.h"
#include "include/commands/global_options.h"
#include "include/mcp/dispatcher.h"
#include "include/mcp/run_mcp.h"
#include "include/mcp/tool_catalog.h"
#include "policy.hpp"  // libffl (vendored): the link's own list of read-only batch steps

using namespace fairyfly;
namespace ct = fairyfly::command_table;
using Argv = std::vector<std::string>;

namespace {

struct DryParse {
    bool ok = false;
    bool help = false;
    std::string error;
    std::string path;
    commands::GlobalOptions global;
    std::string help_text;
};

/// Parses `args` (no program name) against the real CLI11 tree, without executing anything.
DryParse dry_parse(const Argv& args) {
    DryParse out;
    CLI::App app{"fairyfly"};
    commands::add_global_options(app, out.global);
    commands::build_command_tree(app);
    Argv full{"fairyfly"};
    full.insert(full.end(), args.begin(), args.end());
    std::vector<const char*> ptrs;
    for (const auto& a : full) ptrs.push_back(a.c_str());
    try {
        app.parse(static_cast<int>(ptrs.size()), ptrs.data());
        out.ok = true;
    } catch (const CLI::CallForHelp&) {
        out.ok = true;
        out.help = true;
    } catch (const CLI::ParseError& e) {
        out.error = e.what();
    }
    out.path = commands::invoked_command_path(app);
    out.help_text = app.help();
    return out;
}

std::string join(const Argv& parts, const std::string& sep) {
    std::string out;
    for (const auto& p : parts) out += (out.empty() ? "" : sep) + p;
    return out;
}

} // namespace

TEST_CASE("command table: every entry resolves to a registered CLI path", "[command_table]") {
    for (const auto& spec : ct::all_commands()) {
        if (spec.mcp_only) continue;
        INFO(spec.path_string());
        Argv args = spec.path;
        args.push_back("--help");
        const auto parsed = dry_parse(args);
        CHECK(parsed.ok);
        CHECK(parsed.help);
        CHECK(parsed.path == spec.path_string());
    }
}

TEST_CASE("CLI accepts startup opt in and local default configuration", "[command_table][startup]") {
    CHECK(dry_parse({"--allow-sap-startup", "screen", "read"}).ok);
    CHECK(dry_parse({"mcp", "--allow-sap-startup"}).ok);
    CHECK(dry_parse({"link", "run", "--allow-sap-startup"}).ok);
    CHECK(dry_parse({"session", "default", "Bigfox"}).ok);
    CHECK(dry_parse({"session", "default"}).ok);
}

TEST_CASE("CLI: automatic SAP startup is on by default, --no-sap-startup switches it off", "[command_table][startup][defaults]") {
    CHECK(dry_parse({"screen", "read"}).global.allow_sap_startup);
    CHECK(dry_parse({"--allow-sap-startup", "screen", "read"}).global.allow_sap_startup);   // kept for old command lines
    const auto off = dry_parse({"--no-sap-startup", "screen", "read"});
    CHECK(off.ok);
    CHECK_FALSE(off.global.allow_sap_startup);
    CHECK_FALSE(dry_parse({"screen", "read", "--no-sap-startup"}).global.allow_sap_startup);   // also after the verb
    CHECK_FALSE(dry_parse({"mcp", "--no-sap-startup"}).global.allow_sap_startup);
    CHECK_FALSE(dry_parse({"link", "run", "--no-sap-startup"}).global.allow_sap_startup);
}

TEST_CASE("command table: tool names, families and uniqueness", "[command_table]") {
    std::set<std::string> paths, tools;
    std::set<std::string> known_families;
    for (const auto& spec : ct::all_commands()) {
        INFO(spec.path_string());
        CHECK(paths.insert(spec.path_string()).second);
        CHECK_FALSE(spec.summary.empty());
        if (spec.path.size() == 1 && spec.path.front() != "mcp") {
            CHECK(spec.help_group == "SYSTEM");  // root verbs: doctor, batch
        } else {
            REQUIRE(ct::find_group(spec.path.front()) != nullptr);
            CHECK(spec.help_group == ct::find_group(spec.path.front())->help_group);
        }
        if (!spec.is_tool()) {
            CHECK(spec.family.empty());
            continue;
        }
        CHECK(tools.insert(spec.tool_name).second);
        CHECK(spec.tool_name == ct::derived_tool_name(spec.path));  // no exceptions to the derivation rule
        CHECK(spec.tool_name == "gui_" + join(spec.path, "_"));
        if (spec.path.front() == "doctor") CHECK(spec.family == "system");
        else if (spec.path.front() == "batch" || spec.path.front() == "batch_read") CHECK(spec.family == "batch");
        else CHECK(spec.family == spec.path.front());
        known_families.insert(spec.family);
        CHECK(ct::find_by_tool(spec.tool_name) == &spec);
        CHECK(ct::find_by_path(spec.path) == &spec);
    }
    const auto families = ct::families();
    CHECK(std::set<std::string>(families.begin(), families.end()) == known_families);
    CHECK(families.size() == known_families.size());
    CHECK(ct::find_by_tool("sap_click") == nullptr);
    CHECK(ct::find_by_tool("") == nullptr);
}

TEST_CASE("command table: catalog and table agree", "[command_table][mcp]") {
    const auto specs = mcp::all_tool_specs();
    std::set<std::string> catalog_names;
    for (const auto& spec : specs) {
        INFO(spec.def.name);
        catalog_names.insert(spec.def.name);
        const auto* command = ct::find_by_tool(spec.def.name);
        REQUIRE(command != nullptr);
        CHECK(spec.family == command->family);
    }
    std::set<std::string> table_names;
    for (const auto& spec : ct::all_commands())
        if (spec.is_tool()) table_names.insert(spec.tool_name);
    CHECK(catalog_names == table_names);
    // Old names are gone.
    for (const auto& spec : specs) CHECK(spec.def.name.rfind("sap_", 0) != 0);
}

TEST_CASE("root help lists every registered group and the global flags", "[command_table][help]") {
    const auto parsed = dry_parse({"--help"});
    REQUIRE(parsed.help);
    const std::string& help = parsed.help_text;
    for (const auto& section : ct::help_sections()) {
        INFO(section);
        CHECK(help.find("\n" + section + ":") != std::string::npos);
    }
    CHECK(help.find("GLOBAL FLAGS:") != std::string::npos);
    for (const auto& group : ct::groups()) {
        INFO(group.noun);
        CHECK(help.find("\n  " + group.noun + " ") != std::string::npos);
    }
    CHECK(help.find("\n  doctor ") != std::string::npos);
    CHECK(help.find("\n  batch ") != std::string::npos);
    // Sections appear in the documented order.
    std::size_t last = 0;
    for (const auto& section : ct::help_sections()) {
        const auto pos = help.find("\n" + section + ":");
        REQUIRE(pos != std::string::npos);
        CHECK(pos >= last);
        last = pos;
    }
}

TEST_CASE("screen read --only accepts exactly the MCP tool's values", "[command_table][cli][only]") {
    for (const char* value : {"buttons", "fields", "editable", "f4_fields", "tables"}) {
        const auto parsed = dry_parse({"screen", "read", "--only", value});
        CHECK(parsed.ok);
        CHECK(parsed.path == "screen read");
    }
    CHECK_FALSE(dry_parse({"screen", "read", "--only", "grids"}).ok);
    CHECK_FALSE(dry_parse({"screen", "read", "--only"}).ok);
    // one selector: --only does not combine with the older --only-* flags
    CHECK_FALSE(dry_parse({"screen", "read", "--only", "tables", "--only-buttons"}).ok);
    CHECK(dry_parse({"screen", "read", "--only-tables"}).ok);  // still accepted
    const auto help = dry_parse({"screen", "read", "--help"});
    CHECK(help.help);
}

TEST_CASE("global options also work after the noun/verb", "[command_table][cli]") {
    auto parsed = dry_parse({"screen", "read", "--read-only"});
    REQUIRE(parsed.ok);
    CHECK(parsed.path == "screen read");
    CHECK(parsed.global.read_only);

    parsed = dry_parse({"element", "click", "wnd[0]/usr/btn", "--read-only", "--log-level", "debug", "--no-audit"});
    REQUIRE(parsed.ok);
    CHECK(parsed.path == "element click");
    CHECK(parsed.global.read_only);
    CHECK(parsed.global.log_level == "debug");
    CHECK(parsed.global.no_audit);

    parsed = dry_parse({"menu", "list", "--verbose-errors", "--output", "toon"});
    REQUIRE(parsed.ok);
    CHECK(parsed.global.verbose_errors);
    CHECK(parsed.global.output_format == "toon");

    parsed = dry_parse({"--read-only", "menu", "list"});
    REQUIRE(parsed.ok);
    CHECK(parsed.global.read_only);

    parsed = dry_parse({"doctor", "--read-only"});
    REQUIRE(parsed.ok);
    CHECK(parsed.global.read_only);

    parsed = dry_parse({"element", "fill", "wnd[0]/usr/txtX", "value", "--connection", "2", "--read-only"});
    REQUIRE(parsed.ok);
    CHECK(parsed.global.read_only);
}

TEST_CASE("old flat command names are gone", "[command_table][cli]") {
    for (const char* old : {"list", "attach", "launch", "login", "disconnect", "connections", "click", "fill", "get",
                            "press_f4", "send-key", "close", "tcode", "serve"}) {
        INFO(old);
        const auto parsed = dry_parse({old});
        CHECK_FALSE(parsed.ok);
        CHECK(parsed.error.find("not expected") != std::string::npos);
    }
    CHECK_FALSE(dry_parse({"screen", "menu"}).ok);          // split into `menu list` / `menu select`
    CHECK_FALSE(dry_parse({"credentials"}).ok);              // a noun alone needs a verb
    CHECK_FALSE(dry_parse({"session"}).ok);
}

TEST_CASE("menu list and menu select keep their options", "[command_table][cli]") {
    auto parsed = dry_parse({"menu", "list", "--window", "@active", "--connection", "1"});
    REQUIRE(parsed.ok);
    CHECK(parsed.path == "menu list");
    parsed = dry_parse({"menu", "select", "Runtime Errors/Display", "--window", "@active", "--connection", "1"});
    REQUIRE(parsed.ok);
    CHECK(parsed.path == "menu select");
    CHECK_FALSE(dry_parse({"menu", "select"}).ok);  // the path is required
}

TEST_CASE("mcp is a command with an optional subcommand", "[command_table][cli]") {
    auto parsed = dry_parse({"mcp"});
    REQUIRE(parsed.ok);
    CHECK(parsed.path == "mcp");
    parsed = dry_parse({"mcp", "--allow-write", "--tools", "session,screen", "--format", "json"});
    REQUIRE(parsed.ok);
    CHECK(parsed.path == "mcp");
    parsed = dry_parse({"mcp", "tools", "--markdown"});
    REQUIRE(parsed.ok);
    CHECK(parsed.path == "mcp tools");
}

TEST_CASE("family list parsing and command_of_argv", "[command_table]") {
    CHECK(ct::parse_family_list("session,screen") == Argv{"session", "screen"});
    CHECK(ct::parse_family_list(" Session  screen,, ELEMENT ") == Argv{"session", "screen", "element"});
    CHECK(ct::parse_family_list("screen,screen") == Argv{"screen"});
    CHECK(ct::parse_family_list("").empty());
    CHECK(ct::unknown_families({"screen", "nope", "system"}) == Argv{"nope"});
    CHECK(ct::unknown_families({}).empty());

    CHECK(ct::command_of_argv({"element", "click", "wnd[0]/x"}) == "element click");
    CHECK(ct::command_of_argv({"element", "fill", "--", "e", "v"}) == "element fill");
    CHECK(ct::command_of_argv({"doctor"}) == "doctor");
    CHECK(ct::command_of_argv({"batch", "--file", "x"}) == "batch");
    CHECK(ct::command_of_argv({"mcp", "tools"}) == "mcp tools");
    CHECK(ct::command_of_argv({"mcp", "--allow-write"}) == "mcp");
    CHECK(ct::command_of_argv({"credentials", "list"}) == "credentials list");
    CHECK(ct::command_of_argv({"unknown", "thing"}) == "unknown");
    CHECK(ct::command_of_argv({}).empty());
}

TEST_CASE("mcp --tools filter removes tools from list and call", "[command_table][mcp]") {
    const auto filtered = mcp::retain_families(mcp::all_tool_specs(), {"screen", "system"});
    REQUIRE_FALSE(filtered.empty());
    for (const auto& spec : filtered) CHECK((spec.family == "screen" || spec.family == "system"));
    CHECK(mcp::retain_families(mcp::all_tool_specs(), {}).size() == mcp::all_tool_specs().size());

    mcp::Policy policy;
    policy.read_only = false;
    policy.allow_write = true;
    int invoked = 0;
    mcp::CommandDispatcher dispatcher(
        [&invoked](const Argv&) {
            ++invoked;
            Result r;
            r.status = Result::Status::Success;
            return r;
        },
        policy, nullptr, filtered);

    std::set<std::string> listed;
    for (const auto& def : dispatcher.list_tools()) listed.insert(def.name);
    CHECK(listed == std::set<std::string>{"gui_screen_read", "gui_screen_find", "gui_screen_capture", "gui_doctor"});
    CHECK(dispatcher.has_tool("gui_screen_read"));
    CHECK_FALSE(dispatcher.has_tool("gui_element_click"));
    CHECK_FALSE(dispatcher.has_tool("gui_element_fill"));  // write tools of other families are gone entirely
    CHECK_FALSE(dispatcher.has_tool("gui_batch"));
    CHECK_FALSE(dispatcher.has_tool("sap_screen_read"));  // legacy names are not accepted

    mcp::CallContext ctx;
    const auto refused = dispatcher.call_tool("gui_element_click", mcp::json{{"element", "wnd[0]/usr/btn"}}, ctx);
    CHECK(refused.is_error);
    CHECK(refused.content.at(0).at("text").get<std::string>().find("TOOL_NOT_FOUND") != std::string::npos);
    CHECK(invoked == 0);
}

TEST_CASE("run_mcp rejects an unknown family with exit code 99", "[command_table][mcp]") {
    mcp::ServeOptions options;
    options.families = {"screen", "bogus"};
    bool handler_requested = false;
    const int code = mcp::run_mcp(
        options,
        [&handler_requested]() -> cli::CommandHandler& {
            handler_requested = true;
            throw std::logic_error("must not be called");
        },
        commands::GlobalOptions{});
    CHECK(code == 99);
    CHECK_FALSE(handler_requested);
}

TEST_CASE("run_mcp link wires live SAP facts before a scoped action", "[mcp][link][latency]") {
    mcp::ServeOptions options;
    options.transport = "link";
    bool facts_requested = false;
    mcp::HttpRunHooks hooks;
    hooks.link_loop = [&](mcp::ToolProvider& provider, const std::function<bool(bool)>&) {
        mcp::CallContext ctx;
        ctx.principal.name = "link:test/user";
        ctx.principal.authenticated = true;
        ctx.principal.sap_systems = {"A4H/001"};
        const auto result = provider.call_tool("gui_element_get", {{"connection", 4}, {"element", "wnd[0]/usr/field"}}, ctx);
        CHECK(result.is_error); // unavailable facts still fail closed
        return 0;
    };
    CHECK(mcp::run_mcp(options, [&]() -> cli::CommandHandler& {
        facts_requested = true;
        throw std::runtime_error("facts unavailable in fixture");
    }, commands::GlobalOptions{}, nullptr, {}, &hooks) == 0);
    CHECK(facts_requested);
}

TEST_CASE("run_mcp: mcp.yaml's audit.required reaches the audit sink and refuses to start when it cannot write", "[command_table][mcp][audit]") {
    // review 2026-10-25: the sink was reconfigured before mcp.yaml was applied, so audit.required did nothing
    namespace fs = std::filesystem;
    const fs::path blocker = fs::temp_directory_path() / "fairyfly_audit_blocker.txt";
    { std::ofstream(blocker) << "a file, not a directory"; }
    const fs::path unwritable = blocker / "audit" / "2026-10.jsonl";  // under a file: cannot be created
    audit::AuditSink sink(audit::AuditConfig{audit::Mode::Disabled, unwritable});
    mcp::ServeOptions options;
    options.audit_file.required = true;
    options.audit_file.file = unwritable.string();
    bool handler_requested = false;
    const int code = mcp::run_mcp(
        options,
        [&handler_requested]() -> cli::CommandHandler& {
            handler_requested = true;
            throw std::logic_error("must not be called");
        },
        commands::GlobalOptions{}, &sink);
    CHECK(code == 2);
    CHECK(sink.mode() == audit::Mode::Required);
    CHECK_FALSE(handler_requested);
    std::error_code ec;
    fs::remove(blocker, ec);
}

TEST_CASE("mcp tools table lists every tool and matches docs/MCP.md", "[command_table][mcp][docs]") {
    const std::string markdown = mcp::tool_table_text(true);
    const std::string plain = mcp::tool_table_text(false);
    for (const auto& spec : ct::all_commands()) {
        if (!spec.is_tool()) continue;
        INFO(spec.tool_name);
        CHECK(markdown.find("`" + spec.tool_name + "`") != std::string::npos);
        CHECK(plain.find(spec.tool_name) != std::string::npos);
        if (spec.mcp_only) CHECK(markdown.find("| `" + spec.tool_name + "` | " + spec.family + " | MCP only |") != std::string::npos);
        else CHECK(markdown.find("`fairyfly " + spec.path_string() + "`") != std::string::npos);
    }
    CHECK(markdown.find("sap_") == std::string::npos);
    CHECK(markdown.find("| `gui_element_fill` | element | `fairyfly element fill` | yes |") != std::string::npos);

    // docs/MCP.md embeds the generated table verbatim between two markers.
    const std::filesystem::path doc = std::filesystem::path(__FILE__).parent_path() / ".." / ".." / "docs" / "MCP.md";
    std::ifstream in(doc, std::ios::binary);
    REQUIRE(in.good());
    std::stringstream buffer;
    buffer << in.rdbuf();
    std::string text = buffer.str();
    text.erase(std::remove(text.begin(), text.end(), '\r'), text.end());
    const std::string begin_marker = "<!-- tool-table:begin -->\n";
    const std::string end_marker = "<!-- tool-table:end -->";
    const auto begin = text.find(begin_marker);
    const auto end = text.find(end_marker);
    REQUIRE(begin != std::string::npos);
    REQUIRE(end != std::string::npos);
    CHECK(text.substr(begin + begin_marker.size(), end - begin - begin_marker.size()) == markdown);
}

namespace {
std::set<std::string> tools_with(ct::Trait trait) {
    std::set<std::string> out;
    for (const auto& spec : ct::all_commands())
        if (spec.is_tool() && spec.has(trait)) out.insert(spec.tool_name);
    return out;
}
}  // namespace

TEST_CASE("command table: tool classification has one source", "[command_table][traits]") {
    // review 2026-10-25: these sets were hand-written lists in seven files (route plan, HTTP endpoint, authorize,
    // dispatcher batch, lease policy, worker protocol), and two of them already disagreed
    using S = std::set<std::string>;
    CHECK(tools_with(ct::Trait::GlobalControl) ==
          S{"gui_session_list", "gui_connection_list", "gui_credentials_list", "gui_doctor", "gui_session_lease",
            "gui_session_attach", "gui_session_login", "gui_session_launch", "gui_session_restart"});
    CHECK(tools_with(ct::Trait::Targetless) ==
          S{"gui_session_list", "gui_connection_list", "gui_credentials_list", "gui_doctor", "gui_batch", "gui_batch_read"});
    CHECK(tools_with(ct::Trait::Listing) == S{"gui_session_list", "gui_connection_list", "gui_credentials_list"});
    CHECK(tools_with(ct::Trait::SessionSystem) ==
          S{"gui_session_launch", "gui_session_login", "gui_session_attach", "gui_session_lease", "gui_session_restart"});
    CHECK(tools_with(ct::Trait::LeaseCapable) ==
          S{"gui_element_click", "gui_element_fill", "gui_element_f4", "gui_element_get", "gui_key_send", "gui_menu_select",
            "gui_popup_close", "gui_screen_read", "gui_transaction_start", "gui_session_disconnect"});
    CHECK(tools_with(ct::Trait::WorkerBound) ==
          S{"gui_screen_read", "gui_screen_find", "gui_screen_capture", "gui_menu_list", "gui_menu_select", "gui_element_get",
            "gui_element_click", "gui_element_fill", "gui_element_f4", "gui_key_send", "gui_popup_close",
            "gui_transaction_start", "gui_session_disconnect"});
    // one established session's screen: batch items in owner mode
    CHECK(tools_with(ct::Trait::ScreenBound) ==
          S{"gui_screen_read", "gui_screen_find", "gui_screen_capture", "gui_menu_list", "gui_menu_select", "gui_element_get",
            "gui_element_click", "gui_element_fill", "gui_element_f4", "gui_key_send", "gui_popup_close",
            "gui_transaction_start"});
    // runs inside the transaction open now (T-code allowlists); starting a transaction is checked by its argument
    CHECK(tools_with(ct::Trait::ActsOnScreen) ==
          S{"gui_screen_read", "gui_screen_find", "gui_screen_capture", "gui_menu_list", "gui_menu_select", "gui_element_get",
            "gui_element_click", "gui_element_fill", "gui_element_f4", "gui_key_send", "gui_popup_close"});
    // returns SAP screen content: the result gets the "untrusted data" header
    CHECK(tools_with(ct::Trait::ScreenData) == S{"gui_screen_read", "gui_screen_find", "gui_element_get", "gui_menu_list"});
    // changes nothing in SAP or on the PC, whatever its arguments: the only steps gui_batch_read runs (owner decision
    // 2026-11-07). Not navigation (transaction start, F4, attach), not gui_connection_list (cleanup deletes files).
    CHECK(tools_with(ct::Trait::ReadOnlyStep) ==
          S{"gui_session_list", "gui_screen_read", "gui_screen_find", "gui_screen_capture", "gui_menu_list", "gui_element_get",
            "gui_credentials_list", "gui_doctor"});
    CHECK(ct::read_only_step_tools() ==
          std::vector<std::string>{"gui_session_list", "gui_screen_read", "gui_screen_find", "gui_screen_capture", "gui_menu_list",
                                   "gui_element_get", "gui_credentials_list", "gui_doctor"});
    // review of #145 (F2): the link (libffl, vendored from the gateway) checks gui_batch_read with its own list; it
    // must name exactly these tools, in both directions
    for (const auto& spec : ct::all_commands()) {
        if (!spec.is_tool()) continue;
        INFO(spec.tool_name);
        CHECK(ffy::policy::read_only_step(spec.tool_name) == spec.has(ct::Trait::ReadOnlyStep));
    }
    for (const auto& tool : ct::read_only_step_tools()) CHECK(ffy::policy::read_only_step(tool));
    CHECK_FALSE(ffy::policy::read_only_step("gui_no_such_tool"));
    CHECK(ffy::policy::is_batch("gui_batch_read") == ct::is_batch_tool("gui_batch_read"));
    CHECK(ct::is_batch_tool("gui_batch"));
    CHECK(ct::is_batch_tool("gui_batch_read"));
    CHECK_FALSE(ct::is_batch_tool("gui_screen_read"));
    CHECK(ct::find_by_tool("gui_batch_read")->mcp_only);
    CHECK(ct::tool_has("gui_screen_read", ct::Trait::WorkerBound));
    CHECK_FALSE(ct::tool_has("gui_no_such_tool", ct::Trait::WorkerBound));
    CHECK(ct::path_has({"screen", "read"}, ct::Trait::WorkerBound));
    CHECK_FALSE(ct::path_has({"credentials", "set"}, ct::Trait::WorkerBound));
}

TEST_CASE("command table: how a command's result is rendered is part of its row", "[command_table][render]") {
    // review 2026-10-25: format_output guessed the renderer from the keys of the result
    CHECK(ct::find_by_path({"screen", "read"})->render == ct::Render::ScreenRead);
    CHECK(ct::find_by_path({"screen", "find"})->render == ct::Render::ScreenFind);
    CHECK(ct::find_by_path({"doctor"})->render == ct::Render::Doctor);
    CHECK(ct::find_by_path({"element", "click"})->render == ct::Render::Generic);
    CHECK(ct::render_of_tool("gui_screen_read") == ct::Render::ScreenRead);
    CHECK(ct::render_of_tool("gui_no_such_tool") == ct::Render::Generic);
}

TEST_CASE("format_output: the renderer comes from the command, not from the keys of the result", "[command_table][render]") {
    Result doctor_like = Result::ok(nlohmann::json{{"overall_health", "ok"}, {"checks", nlohmann::json::array()}});
    const std::string generic = cli::format_output(doctor_like, cli::OutputFormat::Markdown);
    CHECK(generic.find("Environment Diagnostics") == std::string::npos);  // a result of another command
    CHECK(generic.find("# ") != std::string::npos);
    const std::string doctor = cli::format_output(doctor_like, cli::OutputFormat::Markdown, false, ct::Render::Doctor);
    CHECK(doctor.find("Environment Diagnostics: Healthy") != std::string::npos);
    // an error of `screen read` is rendered as an error
    const std::string failed = cli::format_output(Result::fail("NO_SESSION", "x"), cli::OutputFormat::Markdown, false, ct::Render::ScreenRead);
    CHECK(failed.find("NO_SESSION") != std::string::npos);
}

TEST_CASE("format_output: a command's renderer applies only to the result shape it renders", "[command_table][render]") {
    // codex 2026-10-25: `screen read --dump-object-tree` (FAIRYFLY_DIAG) and `screen read --no-children` return
    // other data than a screen hierarchy; the generic Markdown keeps their fields instead of an empty screen report
    const Result dump = Result::ok(nlohmann::json{{"object_tree", {{"Id", "/app/con[0]"}}}});
    const std::string dumped = cli::format_output(dump, cli::OutputFormat::Markdown, false, ct::Render::ScreenRead);
    CHECK(dumped.find("object_tree") != std::string::npos);
    const Result shallow = Result::ok(nlohmann::json{{"screen_id", "SAPLSMTR_NAVIGATION/0100"}, {"child_count", 7},
                                                     {"connection_id", 3}});
    const std::string flat = cli::format_output(shallow, cli::OutputFormat::Markdown, false, ct::Render::ScreenRead);
    CHECK(flat.find("child_count") != std::string::npos);
    CHECK(flat.find("connection_id") != std::string::npos);
    // a doctor or find result without its fields is shown as it is
    const Result partial = Result::ok(nlohmann::json{{"note", "probe skipped"}});
    CHECK(cli::format_output(partial, cli::OutputFormat::Markdown, false, ct::Render::Doctor).find("probe skipped") != std::string::npos);
    CHECK(cli::format_output(partial, cli::OutputFormat::Markdown, false, ct::Render::ScreenFind).find("probe skipped") != std::string::npos);
    // the screen report itself is still chosen for a hierarchy
    const Result screen = Result::ok(nlohmann::json{{"screen_id", "X/1"}, {"hierarchy", nlohmann::json::object()}});
    CHECK(cli::format_output(screen, cli::OutputFormat::Markdown, false, ct::Render::ScreenRead).find("```json") == std::string::npos);
}

namespace {
/// run_mcp with `options` and a handler that must not be needed: the exit code and the refusal's code (stderr JSON).
std::pair<int, std::string> refused_start(mcp::ServeOptions options) {
    std::ostringstream err;
    auto* previous = std::cerr.rdbuf(err.rdbuf());
    bool handler_requested = false;
    const int code = mcp::run_mcp(
        options,
        [&handler_requested]() -> cli::CommandHandler& {
            handler_requested = true;
            throw std::logic_error("must not be called");
        },
        commands::GlobalOptions{});
    std::cerr.rdbuf(previous);
    CHECK_FALSE(handler_requested);
    const auto j = nlohmann::json::parse(err.str(), nullptr, false);
    return {code, j.is_object() && j.contains("error") ? j["error"].value("code", std::string()) : std::string()};
}
}  // namespace

TEST_CASE("run_mcp refuses contradictory or invalid start options without asking for a handler", "[command_table][mcp]") {
    // review 2026-10-25: the refusal codes of run_mcp were untested
    mcp::ServeOptions both;
    both.read_only = true;
    both.allow_write = true;
    CHECK(refused_start(both) == std::pair<int, std::string>{2, "INVALID_ARGUMENT"});

    mcp::ServeOptions loopback_only;
    loopback_only.transport = "http";
    loopback_only.allow_ip_include_loopback = true;
    CHECK(refused_start(loopback_only) == std::pair<int, std::string>{2, "INVALID_ARGUMENT"});

    mcp::ServeOptions bad_cidr;
    bad_cidr.transport = "http";
    bad_cidr.allow_ip = {"10.0.0.0/33"};
    CHECK(refused_start(bad_cidr) == std::pair<int, std::string>{2, "INVALID_ARGUMENT"});

    mcp::ServeOptions link;
    link.transport = "link";   // only `fairyfly link run` starts it, with its loop
    CHECK(refused_start(link) == std::pair<int, std::string>{2, "INVALID_ARGUMENT"});
}
