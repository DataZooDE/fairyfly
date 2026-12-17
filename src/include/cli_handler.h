#pragma once
#include "include/read_only_guard.h"

#include "core.h"
#include "command_table.h"
#include "automation_engine.h"
#include "connection_manager.h"
#include "credential_store.h"
#include "audit_log.h"
#include "fill_fields.h"
#include "screen_only.h"
#include "screen_snapshot.h"
#include "login_flow.h"
#include "session_startup.h"
#include "startup_coordination.h"
#include <string>
#include <cstdint>
#include <map>
#include <functional>
#include <memory>
#include <optional>
#include <vector>

namespace fairyfly::sap {
class ComGuiSession;
using ComGuiSessionPtr = std::shared_ptr<ComGuiSession>;
}

namespace fairyfly {
namespace cli {

/// Output format for responses
enum class OutputFormat {
    Json,
    Markdown,
    PlainText,
    Toon
};

/// Compose the result of `launch --login` from the (successful) launch result and the
/// login result. Success: launch data plus a `login` object (transaction, credential_source,
/// warnings). Login failure: the login error, carrying the launch data under error.launch
/// and `connection_open: true` so the caller knows the connection is still open.
Result compose_launch_login_result(Result launch, const Result& login);

/// The keyless prelogin exception requires a live window handle in the facts
/// identity. Authenticated owner calls still require a server session key.
bool owner_bound_session_matches(const Connection& saved, const audit::SapFacts& live,
                                 const std::string& expected_session, const std::string& expected_owner);

/// Screenshot capture options
struct ScreenshotOptions {
    std::string output_file;       ///< Output file path (empty = auto-generate, "-" = stdout)
    std::string format = "png";    ///< Output format: png, base64
    std::string scale;             ///< Scale factor (0.0-1.0 float or width in pixels as int)
    std::optional<int> crop_x;     ///< X position for subsection capture
    std::optional<int> crop_y;     ///< Y position for subsection capture
    std::optional<int> crop_width; ///< Width for subsection capture
    std::optional<int> crop_height;///< Height for subsection capture
    bool show = false;             ///< Display screenshot in window after capture
};

/// Screen read filter options
struct ScreenFilterOptions {
    bool only_buttons = false;                ///< Show only GuiButton elements
    bool only_fields = false;                 ///< Show only changeable GuiTextField, GuiCTextField, GuiPasswordField
    bool only_editable = false;               ///< Show only changeable=true fields
    bool only_f4_fields = false;              ///< Show only fields with has_f4_help=true
    bool only_tables = false;                 ///< Show only grids / table controls (with their rows)
    std::optional<std::string> text_contains; ///< Filter by text/tooltip containing string (case-insensitive)
    std::optional<std::string> id_contains;   ///< Filter by element ID containing string
    std::optional<std::string> type_filter;   ///< Filter by exact element type
    bool first_match_only = false;            ///< Return only first matching element
};

/// Sets the selector `value` (one of only_selector_values) in `filters`; false for any other value (nothing set).
bool select_only(ScreenFilterOptions& filters, const std::string& value);

/// Applies the filters to a screen read. With `text_contains` on a screen that has tabs it also adds
/// `tabs_searched` (names), `tabs_skipped` ([{tab_id, tab_name, reason}]: not_expanded, not_requested,
/// busy_timeout, not_found, error) and, when tabs were skipped or nothing matched, `text_filter_note`
/// ("0 matches in tabs [A, B]; tabs not expanded: [C] (use tab=...)"), so a miss is never silently empty.
void apply_screen_filters(nlohmann::json& screen_data, const ScreenFilterOptions& filters);

/// Which tabs of an (unfiltered) screen read were searched and which were not. {} when the screen has no tabs.
/// Pure: reads `elements`, `hierarchy`, `tabs_content`, `tabs_failed` and `tabs_expanded` of the read result.
nlohmann::json describe_tab_coverage(const nlohmann::json& screen_data);

/// Adds tabs_searched / tabs_skipped / text_filter_note to a FILTERED read (see apply_screen_filters).
/// `matches` is the number of elements the filter kept across the screen and the expanded tabs.
void annotate_text_filter_coverage(nlohmann::json& screen_data, const nlohmann::json& coverage, size_t matches);

/// Whether grid/table cells can reach the output under these filters. The only_buttons / only_fields /
/// only_editable / only_f4_fields selectors never keep a grid (only its synthetic toolbar buttons), so
/// reading its cells would be wasted COM round trips.
bool screen_filters_need_grid_rows(const ScreenFilterOptions& filters);

/// CLI command handler with integration to automation engine
class CommandHandler {
private:
    std::unique_ptr<AutomationEngine> engine_;
    std::unique_ptr<ConnectionManager> conn_mgr_;
    SessionId current_session_;
    bool read_only_ = false;  ///< --read-only guard: refuse state-changing actions
    bool selection_input_only_ = false;  ///< see set_selection_input_only
    std::string selection_program_, selection_screen_;
    bool batch_mode_ = false; ///< inside `batch`: stdin belongs to the batch file, no prompts
    bool doctor_live_proxy_test_ = false; ///< `fairyfly doctor` in a console: the proxy check runs a real connection test
    std::vector<std::string> attach_owner_identities_;  ///< HTTP endpoint owner guard, checked before cache writes
    std::function<void(int)> connection_changed_hook_;
    std::function<bool(const audit::SapFacts&, const std::string&)> attach_target_guard_;
    std::function<bool(const audit::SapFacts&, const std::string&)> login_target_guard_;
    bool login_guard_redacts_errors_ = true;
    std::function<bool(const audit::SapFacts&, const std::string&)> launch_target_guard_;
    std::string startup_adoption_session_; ///< trusted internal startup selection, never a CLI argument
    std::optional<Connection> pending_owner_launch_;
    std::optional<Connection> pending_owner_attach_;
    std::string expected_mcp_session_, expected_mcp_owner_;  ///< one MCP call, checked after selecting the live session
    std::unique_ptr<cred::CredentialStore> credential_store_;
    std::function<startup::Policy()> automatic_startup_;
    bool continue_after_startup_ = false;
    std::shared_ptr<startup::LoginAttempts> startup_attempts_;
    std::function<Result(const std::string&)> login_submit_guard_;
    bool preparing_session_ = false;

    /// Look up type/text/tooltip of an element (best effort, empty on failure).
    // the parts of handle_login (cli_handler.cpp)
    bool owner_login_permitted(const Connection& selected, const LoginCredentials& credentials);
    Result refuse_owner_login(Result result, bool password_typed);
    std::optional<Result> answer_multiple_logon_dialog(const sap::ComGuiSessionPtr& session, const Connection& selected,
                                                       const LoginCredentials& credentials,
                                                       const std::string& multiple_logon, Result& result, json& info);
    bool confirm_owner_logon(Result& result, const Connection& selected, const LoginCredentials& credentials);
    /// connection_changed_hook_ for a saved connection; a failing hook is logged, never thrown.
    void notify_connection_changed(int connection_id);
    // the parts of handle_click (cli_handler.cpp)
    Result click_tree_node(const ElementId& elem, const std::string& element_id, const std::string& node_key,
                           const std::string& tree_action, const std::string& menu_item, int connection_id);
    void wait_for_screen_change(Result& result, const WindowId& window_before, const sap::ScreenSnapshot& snapshot_before,
                                SapGuiScripting* snapshot_engine, int timeout_ms);
    /// Under --read-only: "" or "@active..." as the concrete wnd[N] of the active window now, so the guard and the
    /// action address the same window. Unchanged when the active window is unknown or the id names a window.
    std::string concrete_window(const std::string& id) const;
    /// `@active...` with the active window's id in front; any other path unchanged.
    std::string expand_active(const std::string& path) const;
    void describe_element(const std::string& element_id, std::string& type, std::string& text, std::string& tooltip);
    /// The element's SAP type ("" when there is no session, no element or no scripting engine).
    std::string element_type_of(const std::string& element_id);

    /// In read-only mode: READ_ONLY_REFUSED result when the element's action changes SAP state.
    std::optional<Result> guard_element(const std::string& element_id);
    /// The read-only guard's view of the current screen (language, selection screen, display screen); the
    /// default context (only the mode) when no COM session is attached.
    sap::GuardContext guard_context();
    /// "A > B > C" in the tree `element_id`: the node key (data.node_key, walked_keys), opening folders on the way;
    /// TREE_PATH_NOT_FOUND / TREE_PATH_AMBIGUOUS with the candidates of the failing segment.
    Result resolve_tree_path_key(const std::string& element_id, const std::string& tree_path);
    /// A grid toolbar menu button: PressToolbarContextButton, then the entry matching `wanted` (exact, prefix,
    /// contains; MENU_ITEM_NOT_FOUND / MENU_ITEM_AMBIGUOUS with the candidates). Under read-only the resolved entry
    /// is judged by the guard's menu rule.
    Result press_toolbar_menu(const std::string& toolbar_path, const std::string& button_id, const std::string& wanted);
    /// A GuiTableControl row: scroll it into view (VerticalScrollbar.Position) and set GetAbsoluteRow(n).Selected.
    Result select_table_control_row(const std::string& element_id, int row);
    /// Native SAP GUI dialogs that block the session and (popup_check) a target below an open modal popup: the
    /// error to return instead of acting (SapGuiScripting::check_action_preconditions), or nullopt.
    std::optional<Result> action_preconditions(const std::string& target, bool popup_check = true);

    /// Resolve and validate connection before command execution
    /// \param explicit_conn_id Optional connection ID from --connection flag
    /// \return Connection if successful, error Result otherwise
    ResultT<Connection> resolve_and_validate_connection(std::optional<int> explicit_conn_id,
                                                        bool update_cache = true);

    /// After an action on `conn` (key, transaction, click, fill, F4, popup, menu): the session it acted on must still
    /// be the one resolve_and_validate_connection checked. Another session at the same path (SAP ended and logged on
    /// again) turns `result` into SESSION_CHANGED; a session that is gone (the action may have closed it, /nex) keeps
    /// the outcome and adds `session_closed`; an unreadable key keeps it with `session_check: "inconclusive"` and a
    /// warning. SESSION_CHANGED only for a readable key that differs; it carries the action's own `action_result`.
    Result& confirm_session_after_action(const Connection& conn, Result& result);
    bool defer_session_check_ = false;                    ///< inside handle_fill_fields: remember, check at the end
    std::optional<Connection> deferred_session_check_;    ///< the connection the deferred steps acted on
    /// handle_fill_fields' steps (the fills and then_key), run with the session check deferred.
    Result fill_fields_steps(const std::vector<sap::FillField>& fields, const std::string& then_key,
                             bool stop_on_error, std::optional<int> connection_id, bool allow_fill);

    /// When several cache files exist, delete those whose SAP session is
    /// confirmed gone so auto-detect is not blocked by stale files.
    /// Entries whose liveness cannot be determined are kept.
    std::vector<int> prune_dead_entries();
    /// SAP_LOGON_NOT_RUNNING (with the engine's detail and a hint) when the engine knows SAP Logon is not running;
    /// nullopt otherwise. Checked before anything reads or prunes saved connections: without SAP Logon every saved
    /// session looks dead, and that is no reason to forget it.
    std::optional<Result> sap_logon_missing() const;
    /// SAP Logon generation (AutomationEngine::application_generation) at which each saved connection was last
    /// validated in this process: a keyless entry must not be re-bound by position after SAP Logon was replaced.
    std::map<int, std::uint64_t> validated_generation_;
    int refresh_holds_ = 0;  ///< > 0: inside one MCP call / gui_batch that already looked SAP Logon up

public:
    explicit CommandHandler(std::unique_ptr<cred::CredentialStore> store = nullptr);
    /// With an injected engine and connection store (tests: a fake engine and a temporary directory).
    CommandHandler(std::unique_ptr<cred::CredentialStore> store, std::unique_ptr<AutomationEngine> engine,
                   std::unique_ptr<ConnectionManager> connections);

    /// Credential store used by login and the credentials command (Windows Credential Manager by default).
    cred::CredentialStore& credential_store() { return *credential_store_; }

    /// Batch mode disables interactive/stdin secret prompts (credentials set / import-env).
    void set_batch_mode(bool batch_mode) { batch_mode_ = batch_mode; }
    /// Only the console `fairyfly doctor` (not gui_doctor over MCP, not `batch`): the proxy check connects to the gateway
    /// and names the route; otherwise it says only configured / direct / failing (fast, no internal host names).
    void set_doctor_live_proxy_test(bool on) { doctor_live_proxy_test_ = on; }
    bool batch_mode() const { return batch_mode_; }

    void set_attach_owner_identities(std::vector<std::string> identities);
    void set_owner_window_guard(bool enabled);
    void set_connection_changed_hook(std::function<void(int)> hook) {
        connection_changed_hook_ = std::move(hook);
    }
    void set_attach_target_guard(std::function<bool(const audit::SapFacts&, const std::string&)> guard) {
        attach_target_guard_ = std::move(guard);
    }
    void set_login_target_guard(std::function<bool(const audit::SapFacts&, const std::string&)> guard,
                                bool redact_errors = true) {
        login_target_guard_ = std::move(guard);
        login_guard_redacts_errors_ = redact_errors;
    }
    void set_launch_target_guard(std::function<bool(const audit::SapFacts&, const std::string&)> guard) {
        launch_target_guard_ = std::move(guard);
    }
    void set_startup_adoption_session(const std::string& session_id) {
        startup_adoption_session_ = session_id;
    }
    /// Remove only the exact cache generation written by this tray launch.
    bool rollback_owner_launch(int connection_id);
    /// Commit a verified attach, or remove only its exact saved generation and detach the COM binding.
    bool finalize_owner_attach(bool accepted);
    void set_expected_mcp_session(std::string session_identity, std::string sap_identity) {
        expected_mcp_session_ = std::move(session_identity);
        expected_mcp_owner_ = std::move(sap_identity);
    }
    /// The session (and owner) one MCP call expects; empty outside such a call.
    const std::string& expected_mcp_session() const { return expected_mcp_session_; }
    const std::string& expected_mcp_owner() const { return expected_mcp_owner_; }

    /// Enable or disable the read-only guard (refuses saves, deletes, releases, ...).
    void set_read_only(bool read_only) { read_only_ = read_only; }
    bool read_only() const { return read_only_; }

    /// Selection-input mode, set by the MCP dispatcher for ONE authorized gui_element_fill call (together with the lifted
    /// read-only guard) and cleared afterwards on every path: handle_fill then refuses grid/table cells and lets the engine
    /// validate the LIVE control (plain changeable text field, no credential id/name/label) and the live screen
    /// (program + screen number must equal the recorded initial screen) right before the write.
    void set_selection_input_only(bool on, std::string program = {}, std::string screen_number = {}) {
        selection_input_only_ = on;
        selection_program_ = on ? std::move(program) : std::string();
        selection_screen_ = on ? std::move(screen_number) : std::string();
    }
    bool selection_input_only() const { return selection_input_only_; }

    /// Non-secret facts about the current SAP session for the audit trail (empty when none).
    audit::SapFacts audit_facts() const noexcept;

    /// Facts of the session a call with this `connection` argument would really use (explicit id, or the single
    /// cached connection). Side-effect free: no attach, no session switch, no cache file change. Empty when the
    /// connection cannot be resolved (missing, ambiguous, session gone) - callers must treat that as unknown.
    audit::SapFacts audit_facts_for_connection(std::optional<int> connection) const noexcept;

    /// What a session/connection call would act on, for token allowlists: SAP system/client and the saved
    /// connection / SAP Logon entry name. Exactly one selector is used: `logon_name` (a launch: the facts of an
    /// already open session of that entry, if any), `session_id` (an attach: the live session, name = the LIVE
    /// connection's description, never a saved record) or `connection` (a saved connection, validated against the
    /// live session by id and server session key; the name is the live description). Read-only: no attach,
    /// no session switch, no cache change, no SAP traffic. Fields stay empty when not determinable.
    struct SessionTargetInfo {
        audit::SapFacts facts;
        std::string connection_name;
        bool ambiguous = false;  ///< launch: open sessions of that entry name run on different systems
    };
    SessionTargetInfo peek_session_target(const std::string& logon_name, const std::string& session_id,
                                          std::optional<int> connection) const noexcept;

    // Connection management - two modes
    Result ensure_sap_logon(const startup::Policy& policy, const std::function<bool()>& cancelled = {});
    void set_login_submit_guard(std::function<Result(const std::string&)> guard) { login_submit_guard_ = std::move(guard); }
    Result prepare_default_session(const startup::Policy& policy);
    void set_automatic_startup(std::function<startup::Policy()> policy,
                              std::shared_ptr<startup::LoginAttempts> attempts = {}, bool continue_after_startup = false) {
        automatic_startup_ = std::move(policy);
        startup_attempts_ = std::move(attempts);
        continue_after_startup_ = continue_after_startup;
    }
    Result handle_attach(int timeout_seconds, std::optional<std::string> session_id = std::nullopt);
    /// With `login`, runs the same logon path as `login` after the launch succeeded
    /// (credential_name empty = Credential Manager entry keyed by the connection name).
    Result handle_launch(const std::string& connection_name, bool allow_sapshcut = false,
                         bool login = false, const std::string& credential_name = {},
                         const std::string& multiple_logon = "fail");
    Result handle_login(const std::string& credentials_file, std::optional<int> connection_id,
                        bool from_stdin = false, const std::string& credential_name = "",
                        const std::string& multiple_logon = "fail");
    Result handle_disconnect(std::optional<int> connection_id, bool close_session = false);

    // Connection listing and management
    Result handle_connections_list(bool cleanup, bool validate = true);

    // Transaction execution
    Result handle_transaction(const std::string& tcode, std::optional<int> connection_id);

    // Element interactions
    Result handle_click(const std::string& element_id, std::optional<int> connection_id,
                        bool wait_for_window = false, int timeout_ms = 5000,
                        const std::string& node_key = "", const std::string& tree_action = "doubleclick",
                        const std::string& menu_item = "", std::optional<int> row = std::nullopt,
                        const std::string& column = "", bool doubleclick = false,
                        const std::string& tree_path = "");
    Result handle_fill(const std::string& element_id, const std::string& value,
                       std::optional<int> connection_id, std::optional<int> row = std::nullopt,
                       const std::string& column = "", bool checkbox = false, bool commit = false,
                       bool allow_fill = false);
    /// Several fields of one screen in one call (each exactly like handle_fill), then optionally one key (Enter or F8,
    /// only on the main window and only when every field succeeded). `stop_on_error` skips the rest after a failure.
    Result handle_fill_fields(const std::vector<sap::FillField>& fields, const std::string& then_key,
                              bool stop_on_error, std::optional<int> connection_id, bool allow_fill = false);
    Result handle_read_field(const std::string& element_id, std::optional<int> connection_id, bool list_nodes = false,
                             bool activate_tab = false);
    Result handle_press_f4(const std::string& element_id, std::optional<int> connection_id);

    // Screen operations
    Result handle_screen_read(bool include_children, std::optional<int> connection_id, bool expand_tabs = false,
                             const ScreenFilterOptions& filters = {}, bool skip_trees = false,
                             bool compact = false, int max_rows = 20,
                             const std::string& only_tab = "", bool probe_all = false,
                             int row_offset = 0, const std::string& tree_reader = "");
    /// Diagnostic only (FAIRYFLY_DIAG=1, checked by the command): raw object tree dump of `id`.
    Result handle_object_tree_dump(std::optional<int> connection_id, const std::string& id,
                                   const std::vector<std::string>& props);
    Result handle_screen_find(const sap::ScreenFindOptions& query,
                              std::optional<int> connection_id);
    Result handle_screenshot(std::optional<int> connection_id, const ScreenshotOptions& options);

    // Window-level actions (implemented in cli_handler_window_actions.cpp)
    Result handle_send_key(const std::string& key, const std::string& window,
                           std::optional<int> connection_id);
    Result handle_close(int vkey, std::optional<int> connection_id);
    Result handle_screen_menu(const std::string& select_path, const std::string& window,
                              std::optional<int> connection_id);

    // Credential store commands (implemented in cli_handler_credentials.cpp)
    Result handle_credentials_set(const std::string& connection, const std::string& user,
                                  const std::string& client, const std::string& language,
                                  bool password_stdin);
    Result handle_credentials_list();
    Result handle_credentials_delete(const std::string& connection);
    Result handle_credentials_import_env(const std::string& path, const std::string& connection,
                                         bool delete_file);

    // Diagnostic and enumeration
    Result handle_list_all();
    Result handle_doctor();
    /// Before every call: look up the running SAP Logon again and drop what is cached from an earlier one
    /// (AutomationEngine::refresh_application). CommandRegistry::execute_active_command and the MCP dispatcher call it.
    void refresh_sap_gui() { if (engine_ && refresh_holds_ == 0) engine_->refresh_application(); }
    /// After SAP GUI was ended on purpose (issue #155): drop its COM objects now, also inside a call's refresh hold.
    void forget_sap_gui() { if (engine_) engine_->refresh_application(); }
    /// Looks SAP Logon up now and suppresses refresh_sap_gui until the returned token is released: one lookup per
    /// MCP call, also for a whole gui_batch (CommandDispatcher::set_before_call). No batch step can (re)start SAP Logon;
    /// a step that needs it while none is held looks it up itself (ComAutomationEngine::require_application).
    std::shared_ptr<void> refresh_sap_gui_for_call();

    // Getters
    const SessionId& get_current_session() const { return current_session_; }
    /// The attached SAP GUI session (the audit trail of `fairyfly link run` reads its screen); nullptr when none.
    std::shared_ptr<sap::ComGuiSession> attached_com_session() const { return engine_ ? engine_->attached_com_session() : nullptr; }
    ConnectionManager* get_connection_manager() { return conn_mgr_.get(); }
};

/// Convert result to different output formats
/// @param result The result to format
/// @param format The output format
/// @param verbose_errors If true, include detailed error suggestions; if false, show compact errors (default)
/// `render`: how the command that produced `result` renders as Markdown (command_table::Render; the command table
/// knows it per command), so a result is never guessed from its keys.
std::string format_output(const Result& result, OutputFormat format, bool verbose_errors = false,
                          command_table::Render render = command_table::Render::Generic);

}  // namespace cli
}  // namespace fairyfly
