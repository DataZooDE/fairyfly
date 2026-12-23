// Cloud-side authorization rules and the grants carried in a call assertion. The same tool-matching function is
// used by the desktop agent so both sides agree.
#pragma once
#include <nlohmann/json.hpp>
#include <string>
#include <vector>

namespace ffy::policy {

// Never matched by "*" or by a family; a policy has to name them exactly.
bool is_dangerous(const std::string& tool);
// gui_batch or gui_batch_read: a call whose `items` are calls of other tools, each checked as a step.
bool is_batch(const std::string& tool);
// Never a batch item, whatever the policy grants: the dangerous tools and gui_screen_capture (the gateway offers no
// screenshot tool; a batch must run only tools that are exposed on their own).
bool batch_item_refused(const std::string& tool);
// A step gui_batch_read may run: changes nothing in SAP or on the PC whatever its arguments (fairyfly's command table
// Trait::ReadOnlyStep): gui_session_list, gui_screen_read, gui_screen_find, gui_screen_capture, gui_menu_list,
// gui_element_get, gui_credentials_list (still dangerous as a step), gui_doctor. The tool alone; see tab_selection.
bool read_only_step(const std::string& tool);
// The step's arguments select no SAP tab (fairyfly's lease_required_for_call): gui_element_get without
// activate_tab=true, gui_screen_read only with no_tabs=true (a named tab is selected when it is not the current one).
// Empty when fine, else why not.
std::string tab_selection(const std::string& tool, const nlohmann::json& args);

struct Grants {
    std::vector<std::string> tools, tcodes, systems;
    bool allow_write = false, screenshots = false;
    bool allow_sap_startup = false;  // independent of writes; absent old assertions deny startup
    std::string approval = "device";  // "device": confirm on the desktop; "none"
    nlohmann::json to_json() const;
    static Grants from_json(const nlohmann::json& j);
};

struct Identity {
    std::string email, client;
    std::vector<std::string> groups;
};

struct Allow {
    std::vector<std::string> tools, tcodes, systems;
    bool allow_write = false, screenshots = false;
    bool allow_sap_startup = false;
    std::string approval;
};
struct Match {
    std::vector<std::string> emails, domains, groups, clients;
    bool matches(const Identity& id) const;
};
struct Rule {
    std::string name;
    Match match;
    Allow allow;
};

class Engine {
public:
    static Engine load(const std::string& yaml);  // empty text -> conservative built-in default; throws ffy::Error
    static Engine load_file(const std::string& path);
    Grants grants(const Identity& id) const;
    bool is_admin(const std::string& email) const;
    bool can_publish_catalog(const std::string& email) const;
    bool can_enrol(const std::string& email) const;
    int max_devices() const { return max_devices_; }
    // No policy text at all: the built-in default. It allows writes only where a tenant switch caps them (SaaS tenants,
    // read-only unless the tenant allows writes); a gateway without tenants keeps it read-only.
    bool builtin_default() const { return builtin_; }

private:
    Allow def_;
    bool builtin_ = false;
    std::vector<Rule> rules_;
    std::vector<std::string> admins_, publishers_, enrol_domains_, enrol_emails_;
    int max_devices_ = 5;
};

// "*", exact "gui_screen_read", family "screen", verb "screen.read".
bool tool_allowed(const std::vector<std::string>& patterns, const std::string& tool);
bool tcode_allowed(const std::vector<std::string>& allowed, const std::string& code);  // empty list = unrestricted

// What one tools/call does beyond its name, checked the same way by the gateway and the desktop: the steps of a
// gui_batch or gui_batch_read (each granted, none dangerous or nested, transactions allowed; gui_batch_read: only
// read_only_step tools, any other refuses the call with BATCH_NOT_READ_ONLY), typing into the command field while
// transactions are restricted (also in a multi-field fill), screenshots. `tools` lists the step tools of a batch.
struct CallCheck {
    std::string code, message;
    std::vector<std::string> tools;
    std::vector<std::string> steps;  // every step tool of a batch, in order (for the audit record)
    bool writes = false;  // a gui_element_fill, on its own or as a step
    bool read_only_refused = false;  // a step fairyfly's read-only guard refuses (keys, popups, menus, buttons): needs a write grant
    // every step the mirror refuses may only answer a popup (a popup's button, Enter on a popup): a desktop whose guard
    // judges the popup on its screen (proto::kCapPopupGuard) decides those under a read-only grant (needs_write_grant).
    // Still a change (read_only_refused): under a write grant the person is asked as before.
    bool popup_judged_on_desktop = false;
    bool ok() const { return code.empty(); }
};
constexpr std::size_t kMaxBatchItems = 20;
CallCheck check_call(const Grants& g, const std::string& tool, const nlohmann::json& args);

// A fill, or a step fairyfly's read-only guard refuses, runs only under a write grant; except, on a desktop whose guard
// judges popups on the screen (fairyfly 2026.12.17, proto::kCapPopupGuard), steps refused only because they may answer
// a popup: that desktop runs them with its read-only guard on and refuses what the popup does not allow (the list
// export's format and file dialogs are allowed, any other popup's Yes is not).
bool needs_write_grant(const CallCheck& c, bool desktop_judges_popups);

// fairyfly's --tcode key rule: keys that stay in the open transaction (Enter, F4, F8, the page keys, as names or VKeys)
bool tcode_safe_key(const std::string& key);
// The call (or one of its batch steps, checked.tools) acts on the SAP screen (screen, element, key, popup, menu) while
// a transaction list applies: only a desktop that enforces the list itself (proto::kCapTcodes) may run it.
bool needs_desktop_tcodes(const Grants& g, const std::string& tool, const CallCheck& checked);

}  // namespace ffy::policy
