#include <CLI/CLI.hpp>
#include "include/config/data_dir.h"
#include "include/config/environment.h"
#include "include/startup_settings.h"
#include "include/text/utf8.h"
#include "include/string_utils.h"
#include <nlohmann/json.hpp>
#include <spdlog/spdlog.h>
#include <spdlog/sinks/stdout_color_sinks.h>
#include <iostream>
#include <fstream>
#include <functional>
#include <string>
#include <memory>
#include <chrono>
#include <sstream>
#include <algorithm>
#include <cstdint>
#include <cstring>
#include <vector>
#include "include/com/utf8.h"
#include "include/core.h"
#include "include/cli_handler.h"
#include "include/cli_entry.h"
#include "include/read_only_guard.h"
#include "include/element_renderers.h"
#include "include/commands/command_registry.h"
#include "include/commands/global_options.h"
#include "include/commands/batch_command.h"
#include "include/commands/link_command.h"
#include "include/commands/proxy_command.h"
#include "include/commands/mcp_command.h"
#include "include/commands/cli_app.h"
#include "include/mcp/run_mcp.h"
#include "include/mcp/http_tray_runner.h"
#include "include/mcp/tool_catalog.h"
#include "include/exceptions.h"
#include "include/build_version.h"
#include "include/version.h"
#include "include/audit_log.h"
#include "include/link/system_proxy.h"
#ifdef _WIN32
#include <windows.h>
#include <comdef.h>
#endif

using json = nlohmann::json;
using namespace fairyfly;
using namespace fairyfly::cli;
using namespace fairyfly::commands;

namespace {
    /// Convert log level string to spdlog::level::level_enum
    spdlog::level::level_enum parse_log_level(const std::string& level_str) {
        const std::string lower = utils::lower_ascii(level_str);

        if (lower == "trace") return spdlog::level::trace;
        if (lower == "debug") return spdlog::level::debug;
        if (lower == "info") return spdlog::level::info;
        if (lower == "warn" || lower == "warning") return spdlog::level::warn;
        if (lower == "error" || lower == "err") return spdlog::level::err;
        if (lower == "critical" || lower == "crit") return spdlog::level::critical;
        if (lower == "off") return spdlog::level::off;

        // Keep invalid environment overrides as quiet as the CLI default.
        return spdlog::level::err;
    }

    /// Setup logging based on log level string
    /// Checks FFLYLOG_LEVEL environment variable first, then uses provided level
    void setup_logging(const std::string& log_level) {
        auto console = spdlog::get("console");
        if (!console) console = spdlog::stderr_color_mt("console");
        spdlog::set_default_logger(console);

        // Check environment variable first
        std::string effective_level = log_level;
        if (const std::string env_level = config::Environment::process().get(config::env::kLogLevel); !env_level.empty())
            effective_level = env_level;

        spdlog::level::level_enum level = parse_log_level(effective_level);
        spdlog::set_level(level);

        if (level == spdlog::level::debug || level == spdlog::level::trace) {
            spdlog::debug("Logging level set to: {}", effective_level);
        }
    }
}

namespace {
    /// Lazily yields the one CommandHandler shared by every command of this process.
    using HandlerProvider = std::function<CommandHandler&()>;

    int run_batch(std::string file, bool stop_on_error, const HandlerProvider& get_handler,
                  const GlobalOptions& batch_opts);

    /// Per-process audit context (set by run_cli). peek_handler never creates the handler,
    /// so --help and parse errors do not initialise COM just to be audited.
    struct AuditContext {
        audit::AuditSink* sink = nullptr;
        std::function<const CommandHandler*()> peek_handler;
    };
    AuditContext g_audit;
    /// Set by the `mcp` server path: the per-invocation audit record of run_one is skipped for it.
    bool g_skip_invocation_audit = false;

    void note_result(audit::AuditRecord& out, const Result& result) {
        if (result.status != Result::Status::Success) {
            if (result.error.is_object() && result.error.contains("code") && result.error["code"].is_string())
                out.error_code = result.error["code"].get<std::string>();
            else if (result.status == Result::Status::NotImplemented)
                out.error_code = "NOT_IMPLEMENTED";
        }
        if (result.data.is_object() && result.data.contains("connection_id")) {
            const auto& id = result.data["connection_id"];
            try {
                if (id.is_number_integer()) out.connection = id.get<int>();
                else if (id.is_string() && !id.get<std::string>().empty()) out.connection = std::stoi(id.get<std::string>());
            } catch (const std::exception&) {}
        }
    }

    /// The audit command is the parsed CLI path ("element click"); it comes from the command table paths.
    void note_command(audit::AuditRecord& out, const CLI::App& app) {
        out.command = invoked_command_path(app);
    }

    /// Fallback for `--connection N` when the result carried no connection id.
    void note_connection_from_argv(audit::AuditRecord& out, const std::vector<std::string>& argv) {
        if (out.connection) return;
        for (size_t i = 1; i + 1 < argv.size(); ++i) {
            if (argv[i] == "--connection") {
                try { out.connection = std::stoi(argv[i + 1]); } catch (const std::exception&) {}
                return;
            }
        }
    }

    /// --guard strict|legacy, else FAIRYFLY_GUARD: set the process-wide guard mode and export it so MCP session
    /// workers and other child processes judge the same way. Neither: strict.
    void apply_guard_option(const std::string& option) {
        const std::string value = option.empty() ? config::Environment::process().get(config::env::kGuard) : option;
        if (value.empty()) return;
        const auto mode = sap::parse_guard_mode(value);
        if (!mode) return;   // CLI11 already refused anything but strict/legacy; an unknown env value stays strict
        sap::set_guard_mode(*mode);
        config::set_process_env(config::env::kGuard, *mode == sap::GuardMode::Legacy ? "legacy" : "strict");
        if (*mode == sap::GuardMode::Legacy)
            spdlog::warn("--guard legacy: the read-only guard uses the old deny list and allows what it cannot classify");
    }

    /// Print one JSON result on a single line (batch protocol).
    void print_compact_json(const json& j) {
        std::cout << j.dump() << std::endl;
    }

    /// Parse and execute one command line (argv[0] is the program name).
    /// The handler is injected lazily so parse-only invocations (--help, usage errors)
    /// never initialise COM. All CLI11/registry state is rebuilt on every call.
    /// batch_mode: one compact JSON object per call, never prints help, rejects nested batch.
    int run_one_impl(const std::vector<std::string>& argv, const HandlerProvider& get_handler,
                     GlobalOptions& global_opts, bool batch_mode, audit::AuditRecord& audit_out) {
    CLI::App app{"fairyfly - LLM-powered SAP GUI automation CLI"};
    app.set_version_flag("--version", fairyfly::display_version());

    add_global_options(app, global_opts);
    build_command_tree(app);

    // Parse arguments
    std::vector<const char*> arg_ptrs;
    arg_ptrs.reserve(argv.size());
    for (const auto& arg : argv) arg_ptrs.push_back(arg.c_str());
    try {
        app.parse(static_cast<int>(arg_ptrs.size()), arg_ptrs.data());
    } catch (const CLI::ParseError& e) {
        note_command(audit_out, app);
        if (!batch_mode) {
            const int exit_code = app.exit(e);
            if (exit_code != 0) audit_out.error_code = "PARSE_ERROR";
            return exit_code;
        }
        std::ostringstream out, err;
        const int code = app.exit(e, out, err);
        Result parse_result;
        if (code == 0) {
            parse_result.status = Result::Status::Success;
            parse_result.data["output"] = out.str();
        } else {
            std::string message = err.str();
            while (!message.empty() && (message.back() == '\n' || message.back() == '\r')) message.pop_back();
            parse_result.set_error("PARSE_ERROR", message);
            audit_out.error_code = "PARSE_ERROR";
        }
        print_compact_json(parse_result.to_json());
        return code == 0 ? 0 : 1;
    }

    if (config::read_only_cap()) global_opts.read_only = true;
    audit_out.read_only = global_opts.read_only;
    apply_guard_option(global_opts.guard);
    note_command(audit_out, app);
    note_connection_from_argv(audit_out, argv);

    // Setup logging
    setup_logging(global_opts.log_level);

    // Initialize element renderers (once per process)
    static bool renderers_registered = false;
    if (!renderers_registered) {
        sap::renderers::register_all_renderers();
        renderers_registered = true;
        spdlog::debug("Element renderers initialized");
    }

    // Execute command
    Result command_result;
    auto requested_output_format = [&]() {
        if (batch_mode) return OutputFormat::Json;
        std::string effective_format = global_opts.output_format;
        if (auto command_format = CommandRegistry::instance().get_active_command_output_format())
            effective_format = *command_format;
        if (effective_format == "markdown") return OutputFormat::Markdown;
        if (effective_format == "text" || effective_format == "plain") return OutputFormat::PlainText;
        if (effective_format == "toon") return OutputFormat::Toon;
        return OutputFormat::Json;
    };
    auto print_result = [&]() {
        std::string text = format_output(command_result, requested_output_format(), global_opts.verbose_errors,
                                         command_table::render_of_path(invoked_command_words(app)));
        if (batch_mode) {
            // Keep the batch protocol strictly one JSON object per line.
            try { text = json::parse(text).dump(); } catch (const std::exception&) {}
        }
        std::cout << text << std::endl;
    };

    try {
        // `batch` runs the shared handler over many lines (see run_batch).
        for (const auto& command : CommandRegistry::instance().all_commands()) {
            auto* batch_command = dynamic_cast<BatchCommand*>(command.get());
            if (!batch_command || !batch_command->was_invoked()) continue;
            if (batch_mode) {
                command_result.set_error("BATCH_NESTED", "batch cannot be nested inside a batch");
                note_result(audit_out, command_result);
                print_result();
                return 1;
            }
            // Copy the options first: run_batch rebuilds the registry, destroying this command.
            return run_batch(batch_command->file(), batch_command->stop_on_error(), get_handler, global_opts);
        }

        // `mcp` is special-cased like `batch`: the server owns stdout for the protocol.
        for (const auto& command : CommandRegistry::instance().all_commands()) {
            auto* mcp_command = dynamic_cast<McpCommand*>(command.get());
            if (!mcp_command || !mcp_command->was_invoked()) continue;
            if (batch_mode) {
                command_result.set_error("MCP_UNAVAILABLE", "mcp cannot run inside a batch");
                note_result(audit_out, command_result);
                print_result();
                return 1;
            }
            if (mcp_command->tools_invoked()) {
                // Pure table output (no SAP access): plain text or Markdown, never JSON-wrapped.
                std::cout << mcp::tool_table_text(mcp_command->tools_markdown()) << std::flush;
                return 0;
            }
            // Copy the options first: nothing may rebuild the registry (and destroy this command) later.
            mcp::ServeOptions serve_options = mcp_command->options();
            std::function<CommandHandler*()> peek = [] {
                return g_audit.peek_handler ? const_cast<CommandHandler*>(g_audit.peek_handler()) : nullptr;
            };
            // `mcp --tray`: the tray owns the process; it runs the HTTP server through this factory. It refers to this
            // function's locals, so it is unregistered again when the command returns.
            tray::runner_factory() = [&get_handler, &global_opts, peek](const mcp::ServeOptions& tray_options) {
                g_skip_invocation_audit = true;
                return mcp::make_http_tray_runner(tray_options, get_handler, global_opts, g_audit.sink, peek);
            };
            struct UnregisterRunnerFactory {
                ~UnregisterRunnerFactory() { tray::runner_factory() = nullptr; }
            } unregister_runner_factory;
            if (const auto handled = run_mcp_extras(mcp_command->extras(), serve_options, get_handler, global_opts))
                return *handled;
            g_skip_invocation_audit = true;
            return mcp::run_mcp(serve_options, get_handler, global_opts, g_audit.sink, peek);
        }

        // `proxy show|set|test|reset` never touch SAP: no shared handler (it would attach to SAP GUI first)
        for (const auto& command : CommandRegistry::instance().all_commands()) {
            auto* proxy_command = dynamic_cast<ProxyCommand*>(command.get());
            if (!proxy_command || !proxy_command->was_invoked()) continue;
            command_result = proxy_command->execute_without_sap();
            note_result(audit_out, command_result);
            print_result();
            return command_result.status == Result::Status::Success ? 0 : 1;
        }

        // `link run` is special-cased like `mcp`: it runs fairyfly's dispatcher for calls from the cloud gateway.
        // The other link verbs run here too, without SAP.
        for (const auto& command : CommandRegistry::instance().all_commands()) {
            auto* link_command = dynamic_cast<LinkCommand*>(command.get());
            if (!link_command || !link_command->was_invoked()) continue;
            if (!link_command->run_invoked()) {
                // pair, status, pause, resume, unpair need no SAP: the shared handler would attach to SAP GUI first
                command_result = link_command->execute_without_sap();
                note_result(audit_out, command_result);
                print_result();
                return command_result.status == Result::Status::Success ? 0 : 1;
            }
            if (batch_mode) {
                command_result.set_error("LINK_UNAVAILABLE", "link run cannot run inside a batch");
                note_result(audit_out, command_result);
                print_result();
                return 1;
            }
            link::LinkOptions link_options = link_command->options();
            link_options.read_only = link_options.read_only || global_opts.read_only;
            std::function<CommandHandler*()> peek = [] {
                return g_audit.peek_handler ? const_cast<CommandHandler*>(g_audit.peek_handler()) : nullptr;
            };
            g_skip_invocation_audit = true;
            if (link_options.tray || link_options.install_autostart || link_options.remove_autostart)
                return link::run_link_tray(link_options, get_handler, global_opts, g_audit.sink, peek);
            return link::run_link(link_options, get_handler, global_opts, g_audit.sink, peek);
        }

        CommandHandler& handler = get_handler();
        handler.set_read_only(global_opts.read_only);
        handler.set_batch_mode(batch_mode);  // credentials set/import-env cannot prompt inside `batch`
        handler.set_doctor_live_proxy_test(!batch_mode && invoked_command_words(app) == std::vector<std::string>{"doctor"});
        const auto* active_spec = command_table::find_by_path(invoked_command_words(app));
        if (active_spec && active_spec->has(command_table::Trait::ScreenBound)) {
            handler.set_automatic_startup([enabled = global_opts.allow_sap_startup] {
                return startup::read_local(false, enabled);
            }, std::make_shared<startup::LoginAttempts>(config::Environment::process().data_dir()),
                command_table::can_continue_after_startup(active_spec->tool_name));
        } else {
            handler.set_automatic_startup({});
        }
        command_result = CommandRegistry::instance().execute_active_command(handler);
        note_result(audit_out, command_result);

        // Check if no command was invoked
        if (command_result.status == Result::Status::Error &&
            command_result.error.contains("code") &&
            command_result.error["code"] == "NO_COMMAND") {
            if (batch_mode) {
                print_result();
                return 1;
            }
            audit_out.error_code.clear();
            std::cout << app.help() << std::endl;
            return 0;
        }

        print_result();

    } catch (const UserError& e) {
        spdlog::error("User error: {}", e.what());
        command_result.set_error("USER_ERROR", e.what());
        note_result(audit_out, command_result);
        print_result();
        return 1;
    } catch (const SystemError& e) {
        spdlog::error("System error: {}", e.what());
        command_result.set_error("SYSTEM_ERROR", e.what());
        note_result(audit_out, command_result);
        print_result();
        return 1;
#ifdef _WIN32
    } catch (const _com_error& e) {
        command_result.status = Result::Status::Error;
        command_result.error["code"] = "COM_ERROR";
        std::ostringstream message;
        message << "COM operation failed (HRESULT 0x" << std::hex << std::uppercase
                << static_cast<unsigned long>(e.Error()) << ')';
        command_result.error["message"] = message.str();
        note_result(audit_out, command_result);
        print_result();
        return 1;
#endif
    } catch (const std::exception& e) {
        spdlog::error("Exception: {}", e.what());
        command_result.set_error("INTERNAL_ERROR", e.what());
        note_result(audit_out, command_result);
        print_result();
        return 1;
    } catch (...) {
        command_result.set_error("INTERNAL_ERROR", "Unknown failure while executing command");
        note_result(audit_out, command_result);
        print_result();
        return 1;
    }

    return command_result.status == Result::Status::Success ? 0 : 1;
    }

    /// Audited entry point: runs the command, then appends one audit record (never throws,
    /// never changes the exit code unless the opt-in --audit-required mode cannot write).
    int run_one(const std::vector<std::string>& argv, const HandlerProvider& get_handler,
                GlobalOptions& global_opts, bool batch_mode) {
        const auto started = std::chrono::steady_clock::now();
        audit::AuditRecord record;
        record.ts = std::chrono::system_clock::now();
        if (argv.size() > 1) record.argv.assign(argv.begin() + 1, argv.end());
        record.batch_line = global_opts.batch_line;

        int exit_code = run_one_impl(argv, get_handler, global_opts, batch_mode, record);

        if (g_audit.sink && g_audit.sink->enabled() && !g_skip_invocation_audit) {
            record.status = exit_code == 0 ? "success" : "error";
            record.exit_code = exit_code;
            record.duration_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - started).count();
            if (g_audit.peek_handler) {
                if (const CommandHandler* handler = g_audit.peek_handler()) {
                    auto facts = handler->audit_facts();
                    if (facts.any()) record.sap = std::move(facts);
                }
            }
            if (!g_audit.sink->append(record) && g_audit.sink->mode() == audit::Mode::Required && exit_code == 0) {
                spdlog::error("AUDIT_UNAVAILABLE: command ran but its audit record could not be written");
                exit_code = 1;
            }
        }
        return exit_code;
    }

    /// Batch loop: one line -> one command -> one compact JSON line, all on the shared handler.
    int run_batch(std::string file, bool stop_on_error, const HandlerProvider& get_handler,
                  const GlobalOptions& batch_opts) {
        std::ifstream file_stream;
        std::istream* in = &std::cin;
        if (!file.empty()) {
            file_stream.open(file);
            if (!file_stream) {
                Result failure;
                failure.set_error("BATCH_FILE_ERROR", "Cannot open batch file: " + file);
                print_compact_json(failure.to_json());
                return 1;
            }
            in = &file_stream;
        }

        int failures = 0;
        size_t line_number = 0;
        std::string line;
        while (std::getline(*in, line)) {
            ++line_number;
            const BatchLine parsed = parse_batch_line(line);
            if (parsed.skip) continue;

            int exit_code = 0;
            if (!parsed.ok) {
                Result failure;
                failure.set_error("BATCH_PARSE_ERROR", parsed.error);
                failure.error["line"] = line_number;
                print_compact_json(failure.to_json());
                exit_code = 1;
            } else {
                // Fresh options per line; only the batch-level guard/verbosity carry over.
                GlobalOptions line_opts;
                line_opts.read_only = batch_opts.read_only;
                line_opts.allow_sap_startup = batch_opts.allow_sap_startup;
                line_opts.verbose_errors = batch_opts.verbose_errors;
                line_opts.log_level = batch_opts.log_level;
                line_opts.batch_line = line_number;
                std::vector<std::string> argv{"fairyfly"};
                argv.insert(argv.end(), parsed.argv.begin(), parsed.argv.end());
                exit_code = run_one(argv, get_handler, line_opts, true);
            }
            if (exit_code != 0) {
                ++failures;
                if (stop_on_error) break;
            }
        }
        return failures == 0 ? 0 : 1;
    }
}

int fairyfly::cli::run_cli(int argc, char** argv) {
    std::unique_ptr<CommandHandler> handler;
    HandlerProvider get_handler = [&handler]() -> CommandHandler& {
        if (!handler) handler = std::make_unique<CommandHandler>();
        return *handler;
    };

    // The data directory moved to %USERPROFILE%\.fairyfly (after 2026.10.28): the first start moves %LOCALAPPDATA%\fairyfly
    // there, before anything (the audit trail first) opens it. A failure leaves the old folder alone; the next start
    // tries again (docs/DATA_DIR.md).
    const config::MigrationResult moved = config::migrate_process_data_dir();
    for (const auto& warning : config::migration_warnings(moved)) std::cerr << "fairyfly: warning: " << warning << std::endl;

    // HTTPS through the Windows proxy settings (WinHTTP: manual proxy, PAC, WPAD; Negotiate/NTLM with the Windows login)
    // for everything libffl sends: the cloud link, pairing, update checks. HTTPS_PROXY / NO_PROXY override (docs/LINK.md).
    fairyfly::link::sysproxy::install_system_proxy();

    // Audit trail: flags are pre-scanned so the sink exists before parsing (parse errors are audited too).
    bool cli_no_audit = false, cli_required = false;
    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i] ? argv[i] : "";
        if (arg == "--no-audit") cli_no_audit = true;
        else if (arg == "--audit-required") cli_required = true;
    }
    audit::AuditSink sink(audit::resolve_config(config::process_env(), cli_no_audit, cli_required,
                                                std::chrono::system_clock::now()));
    struct ContextGuard {
        ~ContextGuard() { g_audit = AuditContext{}; }
    } context_guard;
    g_audit.sink = &sink;
    g_audit.peek_handler = [&handler]() -> const CommandHandler* { return handler.get(); };

    if (const auto refusal = audit::preflight_error(sink.mode(), sink.mode() != audit::Mode::Required || sink.probe())) {
        Result failure;
        failure.set_error(*refusal, "Audit trail is required but cannot be written: " + text::path_utf8(sink.file()) +
                                        (moved.ok() ? std::string() : " (" + moved.error + ")"));
        print_compact_json(failure.to_json());
        return 1;
    }

    GlobalOptions global_opts;
    return run_one(std::vector<std::string>(argv, argv + argc), get_handler, global_opts, false);
}
