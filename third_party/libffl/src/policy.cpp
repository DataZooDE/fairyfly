#include "policy.hpp"

#include <yaml-cpp/yaml.h>

#include <algorithm>
#include <cctype>
#include <optional>
#include <fstream>
#include <sstream>

#include "util.hpp"

namespace ffy::policy {

bool is_dangerous(const std::string& tool) {
    // gui_session_restart (#338): ends SAP GUI on the desktop, unsaved input in every session there is lost
    static const char* d[] = {"gui_batch", "gui_credentials_list", "gui_session_launch", "gui_session_login", "gui_session_disconnect", "gui_session_lease",
                              "gui_session_restart"};
    const std::string t = lower(tool);  // whatever its spelling: tool_allowed matches names case-insensitively
    for (auto x : d)
        if (t == x) return true;
    return false;
}

bool is_batch(const std::string& tool) { return tool == "gui_batch" || tool == "gui_batch_read"; }

bool batch_item_refused(const std::string& tool) { return is_dangerous(tool) || lower(tool) == "gui_screen_capture"; }

bool read_only_step(const std::string& tool) {
    static const char* r[] = {"gui_session_list", "gui_screen_read", "gui_screen_find", "gui_screen_capture",
                              "gui_menu_list",    "gui_element_get", "gui_credentials_list", "gui_doctor"};
    for (auto x : r)
        if (tool == x) return true;
    return false;
}

std::string tab_selection(const std::string& tool, const nlohmann::json& args) {
    if (tool == "gui_element_get" && args.is_object() && args.contains("activate_tab") &&
        !(args["activate_tab"].is_boolean() && !args["activate_tab"].get<bool>()))
        return "activate_tab selects the element's SAP tab";
    if (tool == "gui_screen_read") {
        const bool no_tabs = args.is_object() && args.contains("no_tabs") && args["no_tabs"].is_boolean() && args["no_tabs"].get<bool>();
        if (args.is_object() && args.contains("tab")) return "a screen read of a named tab selects that tab when it is not the current one";
        if (!no_tabs) return "a screen read without no_tabs=true selects every SAP tab";
    }
    return "";
}

nlohmann::json Grants::to_json() const {
    return {{"tools", tools}, {"tcodes", tcodes}, {"systems", systems}, {"allow_write", allow_write}, {"screenshots", screenshots}, {"approval", approval}, {"allow_sap_startup", allow_sap_startup}};
}

Grants Grants::from_json(const nlohmann::json& j) {
    Grants g;
    auto list = [&](const char* k) {
        std::vector<std::string> v;
        if (j.contains(k) && j[k].is_array())
            for (auto& x : j[k])
                if (x.is_string()) v.push_back(x);
        return v;
    };
    g.tools = list("tools"); g.tcodes = list("tcodes"); g.systems = list("systems");
    g.allow_write = j.value("allow_write", false);
    g.allow_sap_startup = j.value("allow_sap_startup", false);
    g.screenshots = j.value("screenshots", false);
    g.approval = j.value("approval", std::string("device"));
    return g;
}

static bool any_of_ci(const std::string& have, const std::vector<std::string>& want) { return contains_ci(want, have); }

bool Match::matches(const Identity& id) const {
    if (!emails.empty() && !any_of_ci(id.email, emails)) return false;
    if (!domains.empty() && !any_of_ci(domain_of(id.email), domains)) return false;
    if (!clients.empty() && !any_of_ci(id.client, clients)) return false;
    if (!groups.empty()) {
        bool ok = false;
        for (auto& g : id.groups)
            if (any_of_ci(g, groups)) ok = true;
        if (!ok) return false;
    }
    return true;
}

static std::vector<std::string> ylist(const YAML::Node& n) {
    std::vector<std::string> v;
    if (n && n.IsSequence())
        for (auto x : n) v.push_back(x.as<std::string>());
    return v;
}

static Allow yallow(const YAML::Node& n) {
    Allow a;
    if (!n) return a;
    a.tools = ylist(n["tools"]); a.tcodes = ylist(n["tcodes"]); a.systems = ylist(n["systems"]);
    a.allow_write = n["allow_write"] ? n["allow_write"].as<bool>() : false;
    a.allow_sap_startup = n["allow_sap_startup"] ? n["allow_sap_startup"].as<bool>() : false;
    a.screenshots = n["screenshots"] ? n["screenshots"].as<bool>() : false;
    a.approval = n["approval"] ? n["approval"].as<std::string>() : "";
    return a;
}

Engine Engine::load(const std::string& text) {
    Engine e;
    try {
        YAML::Node root = trim(text).empty() ? YAML::Node() : YAML::Load(text);
        e.def_ = yallow(root["default"]);
        if (root["rules"])
            for (auto r : root["rules"]) {
                Rule rule;
                rule.name = r["name"] ? r["name"].as<std::string>() : "";
                if (r["match"]) {
                    rule.match.emails = ylist(r["match"]["emails"]); rule.match.domains = ylist(r["match"]["domains"]);
                    rule.match.groups = ylist(r["match"]["groups"]); rule.match.clients = ylist(r["match"]["clients"]);
                }
                rule.allow = yallow(r["allow"]);
                e.rules_.push_back(std::move(rule));
            }
        e.admins_ = ylist(root["admin_emails"]);
        e.publishers_ = ylist(root["catalog_publishers"]);
        if (root["enrol"]) {
            e.enrol_domains_ = ylist(root["enrol"]["domains"]);
            e.enrol_emails_ = ylist(root["enrol"]["emails"]);
            if (root["enrol"]["max_devices"]) e.max_devices_ = root["enrol"]["max_devices"].as<int>();
        }
    } catch (const YAML::Exception& ex) {
        throw Error(std::string("policy: ") + ex.what());
    }
    // Without default tools the agent may read and navigate (attach, start a transaction, click, keys, menus, popups,
    // F4) and batch reads (gui_batch_read) but not write: allow_write stays false and gui_element_fill, screenshots and
    // the dangerous tools (credentials, launch, login, gui_batch) are not granted.
    if (e.def_.tools.empty())
        e.def_.tools = {"session.list", "session.attach", "connection.list", "screen.read", "screen.find", "element.get",
                        "element.click", "element.f4", "menu.list", "menu.select", "key.send", "popup.close",
                        "transaction.start", "gui_doctor", "batch.read"};
    // No policy text at all (the SaaS edition): also fill fields and run batches, and writes are allowed, but only
    // where a tenant switch caps them (builtin_default(): a tenant is read-only unless it allows writes; a gateway
    // without tenants stays read-only). Every write still needs the desktop's write mode and an approval.
    if (trim(text).empty()) {
        e.builtin_ = true;
        e.def_.tools.push_back("element.fill");
        e.def_.tools.push_back("gui_batch");
        // a hung SAP GUI restarted on request (#338): a change (asks at the desktop) under the startup grant
        e.def_.tools.push_back("gui_session_restart");
        e.def_.allow_write = true;
        e.def_.allow_sap_startup = true;  // capped by tenant and local opt-in
    }
    if (e.def_.approval.empty()) e.def_.approval = "device";
    return e;
}

Engine Engine::load_file(const std::string& path) {
    std::ifstream f(path);
    if (!f) throw Error("cannot read policy file " + path);
    std::stringstream ss;
    ss << f.rdbuf();
    return load(ss.str());
}

static void merge(std::vector<std::string>& dst, const std::vector<std::string>& src) {
    for (auto& s : src)
        if (std::find(dst.begin(), dst.end(), s) == dst.end()) dst.push_back(s);
}

Grants Engine::grants(const Identity& id) const {
    Grants g;
    g.tools = def_.tools; g.tcodes = def_.tcodes; g.systems = def_.systems;
    g.allow_write = def_.allow_write; g.screenshots = def_.screenshots; g.approval = def_.approval;
    g.allow_sap_startup = def_.allow_sap_startup;
    for (auto& r : rules_) {
        if (!r.match.matches(id)) continue;
        merge(g.tools, r.allow.tools); merge(g.tcodes, r.allow.tcodes); merge(g.systems, r.allow.systems);
        g.allow_write = g.allow_write || r.allow.allow_write;
        g.allow_sap_startup = g.allow_sap_startup || r.allow.allow_sap_startup;
        g.screenshots = g.screenshots || r.allow.screenshots;
        if (r.allow.approval == "device") g.approval = "device";  // strictest wins
    }
    return g;
}

bool Engine::is_admin(const std::string& e) const { return contains_ci(admins_, e); }
bool Engine::can_publish_catalog(const std::string& e) const { return contains_ci(publishers_, e); }
bool Engine::can_enrol(const std::string& e) const { return contains_ci(enrol_emails_, e) || contains_ci(enrol_domains_, domain_of(e)); }

bool tool_allowed(const std::vector<std::string>& patterns, const std::string& tool) {
    std::string t = lower(tool);
    for (auto& praw : patterns) {
        std::string p = lower(praw);
        if (p == t) return true;
        if (is_dangerous(t)) continue;
        if (p == "*") return true;
        if (t.rfind("gui_" + p + "_", 0) == 0) return true;
        if (p.find('.') != std::string::npos) {
            std::string q = p;
            std::replace(q.begin(), q.end(), '.', '_');
            if (t == "gui_" + q) return true;
        }
    }
    return false;
}

bool tcode_allowed(const std::vector<std::string>& allowed, const std::string& code) {
    if (allowed.empty()) return true;
    std::string c = trim(code);
    if (c.size() >= 2 && c[0] == '/' && (c[1] == 'n' || c[1] == 'N')) c = c.substr(2);
    for (auto& a : allowed)
        if (iequals(a, c)) return true;
    return false;
}

namespace {

// the command field, however its id is spelled (case, surrounding whitespace, with or without the session path)
bool is_okcd(const std::string& id) {
    std::string l = lower(trim(id));
    return l == "okcd" || (l.size() >= 5 && l.compare(l.size() - 5, 5, "/okcd") == 0);
}

// A tool's name as fairyfly spells it. Anything else (another case, whitespace, punctuation) is refused outright:
// matching is case-insensitive while the step checks compare exact names, and the two must never disagree.
bool valid_tool_name(const std::string& t) {
    if (t.empty() || t.size() > 64) return false;
    for (char c : t)
        if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_')) return false;
    return true;
}

CallCheck deny(const char* code, std::string message) {
    CallCheck r;
    r.code = code;
    r.message = std::move(message);
    return r;
}

// The arguments this check (and the approval summary) reads have the types of fairyfly's schema; a wrong type is
// refused here instead of throwing further down. Returns the problem, empty if none.
std::string argument_problem(const nlohmann::json& args) {
    if (!args.is_object()) return "the arguments must be an object";
    for (const char* k : {"code", "element", "id", "element_id", "key", "then_key", "path", "menu_item", "tree_path", "window"})
        if (args.contains(k) && !args[k].is_string()) return std::string("'") + k + "' must be a string";
    if (args.contains("vkey") && !args["vkey"].is_number_integer()) return "'vkey' must be a whole number";
    if (args.contains("fields")) {
        if (!args["fields"].is_array()) return "'fields' must be a list of fields";
        std::size_t n = 0;
        for (auto& f : args["fields"]) {
            ++n;
            if (!f.is_object()) return "field " + std::to_string(n) + " must be an object";
            for (const char* k : {"element", "id", "element_id"})
                if (f.contains(k) && !f[k].is_string()) return "field " + std::to_string(n) + ": '" + k + "' must be a string";
        }
    }
    return "";
}

// ---- fairyfly's read-only guard, as far as it can be judged from the arguments (fairyfly: src/read_only_guard.cpp,
// src/include/vkey.h, src/cli_handler_window_actions.cpp). A call under a read-only grant runs on the desktop with
// that guard on; what it would refuse is refused here already (WRITE_DENIED), instead of being sent, metered and
// refused there. Where the guard looks at the screen (the active window for Enter, a popup button's label), this
// side cannot see it and refuses: Enter only to an explicitly named main window, popups closed by gui_popup_close.

std::optional<int> parse_vkey(const std::string& text) {  // fairyfly's sap::parse_vkey
    std::string key;
    for (unsigned char c : text)
        if (!std::isspace(c)) key.push_back(static_cast<char>(std::tolower(c)));
    if (key.empty()) return std::nullopt;
    if (std::all_of(key.begin(), key.end(), [](unsigned char c) { return std::isdigit(c) != 0; }))
        return key.size() > 2 ? std::nullopt : std::optional<int>(std::stoi(key));
    std::string name;
    for (char c : key)
        if (c != '_' && c != '-') name.push_back(c);
    static const std::pair<const char*, int> named[] = {
        {"enter", 0}, {"return", 0}, {"pageup", 81}, {"pgup", 81}, {"pagedown", 82}, {"pgdn", 82}, {"pgdown", 82},
        {"pagetop", 80}, {"pgtop", 80}, {"firstpage", 80}, {"ctrl+pageup", 80}, {"ctrl+pgup", 80},
        {"pagebottom", 83}, {"pgbottom", 83}, {"lastpage", 83}, {"ctrl+pagedown", 83}, {"ctrl+pgdn", 83}};
    for (auto& [n, v] : named)
        if (name == n) return v;
    int base = 0;
    std::string fk = name;
    if (name.rfind("shift+", 0) == 0) { base = 12; fk = name.substr(6); }
    else if (name.rfind("shift", 0) == 0 && name.size() > 5 && name[5] == 'f') { base = 12; fk = name.substr(5); }
    if (fk.size() >= 2 && fk.size() <= 3 && fk[0] == 'f' && std::all_of(fk.begin() + 1, fk.end(), [](unsigned char c) { return std::isdigit(c) != 0; })) {
        int n = std::stoi(fk.substr(1));
        if (n >= 1 && n <= 12) return base + n;
    }
    return std::nullopt;
}

// fairyfly's vkey_safe_strict (2026.12.17): F1, F3, F4, F12, Shift+F3, find (71), the page keys; F8 only on the main
// window (the desktop also needs a selection screen there); Enter only on the main window (a popup's Enter is judged
// by the desktop that sees the popup, popup_judged_on_desktop). F7 is no longer safe.
bool vkey_read_only_ok(int vkey, int window_index) {
    switch (vkey) {
        case 1: case 3: case 4: case 12: case 15: case 71: case 80: case 81: case 82: case 83: return true;
        case 8: return window_index <= 0;
        case 0: return window_index == 0;
        default: return false;
    }
}

// index N of the first "wnd[N]" of an element or window id; -1 if none
int window_index(const std::string& lower_id) {
    auto p = lower_id.find("wnd[");
    if (p == std::string::npos) return -1;
    std::size_t i = p + 4;
    int v = 0;
    bool any = false;
    for (; i < lower_id.size() && std::isdigit(static_cast<unsigned char>(lower_id[i])); ++i) {
        v = v * 10 + (lower_id[i] - '0');
        any = true;
        if (v > 1000) return -1;
    }
    return any && i < lower_id.size() && lower_id[i] == ']' ? v : -1;
}

// fairyfly's fold: lower case, '&' accelerators dropped, German umlauts and sharp s in their ASCII spelling (Ä -> ae,
// ß -> ss), so "Löschen" and "Loeschen" are one word; other UTF-8 bytes stay word characters
std::string fold(const std::string& text) {
    std::string out;
    for (std::size_t i = 0; i < text.size(); ++i) {
        const auto c = static_cast<unsigned char>(text[i]);
        if (c == '&') continue;
        if (c == 0xC3 && i + 1 < text.size()) {
            const char* repl = nullptr;
            switch (static_cast<unsigned char>(text[i + 1])) {
                case 0x84: case 0xA4: repl = "ae"; break;
                case 0x96: case 0xB6: repl = "oe"; break;
                case 0x9C: case 0xBC: repl = "ue"; break;
                case 0x9F: repl = "ss"; break;
                default: break;
            }
            if (repl) { out += repl; ++i; continue; }
        }
        out.push_back(c < 0x80 ? static_cast<char>(std::tolower(c)) : static_cast<char>(c));
    }
    return out;
}

std::vector<std::string> words_of(const std::string& text) {
    std::vector<std::string> w;
    std::string cur;
    for (unsigned char c : fold(text)) {
        if (std::isalnum(c) || c >= 0x80) cur.push_back(static_cast<char>(c));
        else if (!cur.empty()) { w.push_back(cur); cur.clear(); }
    }
    if (!cur.empty()) w.push_back(cur);
    return w;
}

bool has_word(const std::vector<std::string>& w, const char* x) { return std::find(w.begin(), w.end(), x) != w.end(); }
// German compounds end in their verb or noun ("Sofortbuchen"): a German entry matches a whole word or its end
bool has_de(const std::vector<std::string>& w, const std::string& x) {
    return std::any_of(w.begin(), w.end(), [&](const std::string& v) { return v.size() >= x.size() && v.compare(v.size() - x.size(), x.size(), x) == 0; });
}

// fairyfly's commit_rule_for_label: the words that name a state-changing action, in English and German (they hold in
// every logon language)
bool label_changes(const std::string& label) {
    const auto w = words_of(label);
    for (const char* x : {"save", "delete", "release", "stop", "post", "activate", "lock", "unlock", "create", "approve", "reject",
                          "reverse", "book", "update", "submit", "generate", "send", "transfer", "schedule", "complete", "confirm",
                          "settle", "bill", "deliver", "archive", "import", "copy", "start", "run"})
        if (has_word(w, x)) return true;
    for (const char* x : {"sichern", "speichern", "verbuchen", "buchen", "loeschen", "anlegen", "erfassen", "freigeben", "genehmigen",
                          "entsperren", "sperren", "stornieren", "aktivieren", "ablehnen", "senden", "versenden", "ausgeben", "drucken",
                          "starten", "einplanen", "abschliessen", "bestaetigen", "uebernehmen", "kopieren", "abrechnen", "fakturieren", "umbuchen"})
        if (has_de(w, x)) return true;
    if (has_word(w, "print") && !has_word(w, "preview")) return true;  // output leaves the system
    if ((has_word(w, "cancel") && has_word(w, "job")) || (has_word(w, "execute") && has_word(w, "background")) || has_word(w, "hintergrund") ||
        (has_word(w, "password") && (has_word(w, "change") || has_word(w, "reset"))) ||
        (has_de(w, "kennwort") && (has_de(w, "aendern") || has_word(w, "zuruecksetzen"))))
        return true;
    for (std::size_t i = 0; i < w.size(); ++i) {
        if (w[i] != "change") continue;
        const std::string next = i + 1 < w.size() ? w[i + 1] : "";
        if (next != "layout" && next != "view" && next != "variant" && next != "display") return true;
    }
    return has_de(w, "aendern") && !has_de(w, "layout") && !has_de(w, "ansicht") && !has_de(w, "variante");
}

// fairyfly's is_export_entry, in either language (the logon language is on the desktop): a list export to a file on
// the PC ("Spreadsheet...", "Local File", "Tabellenkalkulation", "Lokale Datei"), which changes nothing in SAP
bool is_export_entry(const std::string& label) {
    const auto w = words_of(label);
    return has_word(w, "spreadsheet") || has_word(w, "download") || (has_word(w, "local") && has_word(w, "file")) ||
           has_de(w, "tabellenkalkulation") || has_de(w, "herunterladen") || (has_word(w, "lokale") && has_word(w, "datei"));
}

// fairyfly's is_hint_token: key hints that are no content ("Save (F11)", "Strg+Shift+F1")
bool is_hint_word(const std::string& w) {
    if (w == "ctrl" || w == "strg" || w == "shift" || w == "umsch" || w == "alt") return true;
    return w.size() >= 2 && w.size() <= 3 && w[0] == 'f' && std::all_of(w.begin() + 1, w.end(), [](unsigned char c) { return std::isdigit(c) != 0; });
}

// fairyfly's shortcut_rule_for_label: a label naming the Save shortcut ("(Ctrl+S)", "(Strg + S)", "(F11)")
bool names_save_shortcut(const std::string& label) {
    std::string squeezed;
    for (unsigned char c : fold(label))
        if (!std::isspace(c)) squeezed.push_back(static_cast<char>(c));
    for (const char* key : {"ctrl+s", "strg+s"})
        for (auto at = squeezed.find(key); at != std::string::npos; at = squeezed.find(key, at + 1)) {
            const auto end = at + 6;
            const bool start_ok = at == 0 || !std::isalnum(static_cast<unsigned char>(squeezed[at - 1]));
            const bool end_ok = end >= squeezed.size() || !std::isalnum(static_cast<unsigned char>(squeezed[end]));
            if (start_ok && end_ok) return true;
        }
    return has_word(words_of(label), "f11");
}

// a label the desktop refuses by its words or its shortcut, whatever the screen
bool label_or_shortcut_changes(const std::string& label) { return label_changes(label) || names_save_shortcut(label); }

std::vector<std::string> segments(const std::string& path, char sep) {
    std::vector<std::string> out;
    for (std::size_t a = 0; a <= path.size();) {
        auto b = path.find(sep, a);
        if (b == std::string::npos) b = path.size();
        if (auto seg = trim(path.substr(a, b - a)); !seg.empty()) out.push_back(seg);  // empty segments are dropped
        a = b + 1;
    }
    return out;
}

// fairyfly's read_only_menu_path_rule: every segment by the commit words and the Save shortcut, except a bare Save
// (key hints aside) before a list export ("List > Save > Local File", "Liste > Sichern (Strg+S) > Lokale Datei")
bool menu_path_changes(const std::string& path) {
    const auto segs = segments(path, '/');
    const bool exports = !segs.empty() && is_export_entry(segs.back());
    for (std::size_t i = 0; i < segs.size(); ++i) {
        std::vector<std::string> content;
        for (auto& w : words_of(segs[i]))
            if (!is_hint_word(w)) content.push_back(w);
        const bool bare_save = content.size() == 1 && (content[0] == "save" || content[0] == "sichern" || content[0] == "speichern");
        if (exports && i + 1 < segs.size() && bare_save) continue;
        if (label_or_shortcut_changes(segs[i])) return true;
    }
    return false;
}

// a tree path "Sales > Orders > Delete": its node texts are labels like any other (fairyfly judges the opened item)
bool tree_path_changes(const std::string& path) {
    for (const auto& seg : segments(path, '>'))
        if (label_or_shortcut_changes(seg)) return true;
    return false;
}

// `what` occurs in the (lower-case) id, not followed by another digit
bool id_has(const std::string& id, const std::string& what) {
    for (auto p = id.find(what); p != std::string::npos; p = id.find(what, p + 1))
        if (p + what.size() >= id.size() || !std::isdigit(static_cast<unsigned char>(id[p + what.size()]))) return true;
    return false;
}

// an element id lower-cased and trimmed, its bracket indices as numbers: whitespace inside brackets dropped and a
// number's leading zeros too ("tbar[ 00 ]/btn[011]" -> "tbar[0]/btn[11]"), so a spelling cannot slip past a match
std::string canonical_id(const std::string& raw) {
    const std::string id = lower(trim(raw));
    std::string out;
    for (std::size_t i = 0; i < id.size(); ++i) {
        if (id[i] != '[') { out.push_back(id[i]); continue; }
        auto close = id.find(']', i);
        if (close == std::string::npos) { out.append(id, i, std::string::npos); break; }
        std::string inner;
        for (std::size_t j = i + 1; j < close; ++j)
            if (!std::isspace(static_cast<unsigned char>(id[j]))) inner.push_back(id[j]);
        if (!inner.empty() && std::all_of(inner.begin(), inner.end(), [](unsigned char c) { return std::isdigit(c) != 0; })) {
            const auto nz = inner.find_first_not_of('0');
            inner = nz == std::string::npos ? "0" : inner.substr(nz);
        }
        out += "[" + inner + "]";
        i = close;
    }
    return out;
}

// the system toolbar's standard Save button (Ctrl+S) in any window, with or without the /app/con[x]/ses[y]/ or
// @active/ prefix; an application's own save buttons (application toolbar, screen) cannot be told from the id
bool is_save_button(const std::string& raw) { return id_has(canonical_id(raw), "tbar[0]/btn[11]"); }

// an item of a window's menu bar (a path segment "mbar"): fairyfly's gui_element_click selects a GuiMenu, so a click
// there is a menu selection (System/Services/..., Save in the menu) and can leave the transaction like gui_menu_select
bool is_menu_bar_item(const std::string& raw) {
    const std::string id = canonical_id(raw);
    for (std::size_t a = 0; a <= id.size();) {
        auto b = id.find('/', a);
        if (b == std::string::npos) b = id.size();
        if (id.compare(a, b - a, "mbar") == 0) return true;
        a = b + 1;
    }
    return false;
}

// What the mirror refuses, and whether only because the step may answer a popup (a button of a popup window, Enter on
// a popup): a desktop whose guard judges the popup on the screen (proto::kCapPopupGuard) decides those itself.
struct Refusal {
    bool refused = false;
    bool popup_only = false;
};
Refusal refuse(bool popup_only) { return Refusal{true, popup_only}; }

// matched_read_only_rule on the id alone (the element's type and label are on the screen)
Refusal element_id_refusal(const std::string& raw) {
    const std::string id = lower(trim(raw));
    for (const char* frag : {"&delete", "&save", "&release"})
        if (id.find(frag) != std::string::npos) return refuse(false);
    auto at = [&](const std::string& what) { return id_has(id, what); };
    const bool popup = window_index(canonical_id(id)) > 0;
    // the standard Save button; on a popup the same position is an answer (Replace in SAP GUI's file dialog)
    if (is_save_button(id)) return refuse(popup);
    // a button of a popup: Yes/OK confirm whatever the dialog asks; only the standard Cancel is known to be safe here
    const auto leaf = id.substr(id.find_last_of('/') == std::string::npos ? 0 : id.find_last_of('/') + 1);
    if (popup && leaf.rfind("btn", 0) == 0 && !at("tbar[0]/btn[12]")) return refuse(true);
    return {};
}

bool element_id_changes(const std::string& raw) { return element_id_refusal(raw).refused; }

Refusal read_only_refusal(const std::string& tool, const nlohmann::json& args) {
    auto str = [&](const char* k) { return args.contains(k) && args[k].is_string() ? args[k].get<std::string>() : std::string(); };
    if (tool == "gui_key_send") {
        auto v = parse_vkey(str("key"));
        if (!v) return {};  // not a key: fairyfly refuses it as an invalid argument
        const std::string w = lower(trim(str("window")));
        const int index = w.empty() || w == "@active" ? -1 : window_index(w);
        if (vkey_read_only_ok(*v, index)) return {};
        // Enter to the active window or a popup: the desktop sees which. Shift+F8 (20) to a popup: Export to... of the
        // list export's "Export as" dialog, which fairyfly allows there only (2026.12.23)
        return refuse((*v == 0 || *v == 20) && index != 0);
    }
    // cleanup deletes the saved connection files fairyfly considers stale: anything but an explicit false deletes
    if (tool == "gui_connection_list") {
        if (args.contains("cleanup") && !(args["cleanup"].is_boolean() && !args["cleanup"].get<bool>())) return refuse(false);
        return {};
    }
    if (tool == "gui_popup_close") {  // always acts on a popup: Enter there confirms
        // fairyfly judges this tool without the popup's title (default context), so its Enter is refused there on every
        // popup, the list export's included: no step for the desktop to decide (its export takes the buttons or Enter)
        const int64_t v = args.contains("vkey") ? args["vkey"].get<int64_t>() : 12;
        if (v >= 0 && v <= 99 && vkey_read_only_ok(int(v), 1)) return {};
        return refuse(false);
    }
    if (tool == "gui_menu_select") return menu_path_changes(str("path")) ? refuse(false) : Refusal{};
    if (tool == "gui_element_click") {
        // a grid toolbar menu entry (fairyfly 2026.12.17) or a tree context menu entry, by its text or function code
        if (label_or_shortcut_changes(str("menu_item"))) return refuse(false);
        if (tree_path_changes(str("tree_path"))) return refuse(false);
        Refusal r;
        for (const char* k : {"element", "id", "element_id"}) {
            const auto one = element_id_refusal(str(k));
            if (!one.refused) continue;
            r.popup_only = r.refused ? r.popup_only && one.popup_only : one.popup_only;
            r.refused = true;
        }
        return r;
    }
    return {};
}

bool read_only_refuses(const std::string& tool, const nlohmann::json& args) { return read_only_refusal(tool, args).refused; }

// One step: the call itself, or one item of a batch.
CallCheck check_step(const Grants& g, const std::string& tool, const nlohmann::json& args) {
    if (auto p = argument_problem(args); !p.empty()) return deny("ARGUMENT_INVALID", tool + ": " + p);
    CallCheck r;
    const auto refusal = read_only_refusal(tool, args);
    r.read_only_refused = refusal.refused;
    r.popup_judged_on_desktop = refusal.refused && refusal.popup_only;
    if (tool == "gui_transaction_start" && !tcode_allowed(g.tcodes, args.value("code", std::string()))) {
        r.code = "TCODE_DENIED";
        r.message = "this transaction is not allowed for you";
    } else if (tool == "gui_screen_capture" && !g.screenshots) {
        r.code = "POLICY_DENIED";
        r.message = "screenshots are not enabled for this user";
    } else if (!g.tcodes.empty() && (tool == "gui_menu_select" || tool == "gui_key_send" || tool == "gui_popup_close")) {
        // fairyfly's --tcode rules for menus and keys (src/auth/authorize.cpp): they could leave the listed transactions
        std::string why;
        if (tool == "gui_menu_select") why = "menu paths can start other transactions; use gui_transaction_start";
        else if (tool == "gui_key_send") {
            const auto key = args.is_object() && args.contains("key") && args["key"].is_string() ? args["key"].get<std::string>() : std::string();
            if (!tcode_safe_key(key)) why = "key '" + key + "' can leave the transaction (allowed: enter, f4, f8 and the page keys)";
        } else if (args.is_object() && args.contains("vkey")) {
            const auto& v = args["vkey"];  // the popup's own default (F12, sent to the popup only) or a safe VKey number
            if (!v.is_number_integer() || (v.get<long long>() != 12 && !tcode_safe_key(std::to_string(v.get<long long>()))))
                why = "vkey " + v.dump() + " can leave the transaction (allowed: 12, the default, and 0, 4, 8, 80-83)";
        }
        if (!why.empty()) {
            r.code = "TCODE_DENIED";
            r.message = tool + " is not allowed while your transactions are restricted: " + why;
        }
    } else if (!g.tcodes.empty() && tool == "gui_element_click") {
        // owner 2026-11-08: under a list, Ctrl+S is refused as a key, so its button is too (a standing approval would
        // otherwise let the click save); application-specific save buttons are not detected (docs/THREAT_MODEL.md)
        for (const char* k : {"element", "id", "element_id"})
            if (args.contains(k) && args[k].is_string() && is_save_button(args[k].get<std::string>())) {
                r.code = "TCODE_DENIED";
                r.message = "gui_element_click is not allowed while your transactions are restricted: saving is not allowed for "
                            "this account's transaction list; save in SAP yourself";
            }
        // review of #251: a click on a menu bar item selects it, the route gui_menu_select is refused for
        for (const char* k : {"element", "id", "element_id"})
            if (args.contains(k) && args[k].is_string() && is_menu_bar_item(args[k].get<std::string>())) {
                r.code = "TCODE_DENIED";
                r.message = "gui_element_click is not allowed while your transactions are restricted: menu bar items can start "
                            "other transactions or save; use gui_transaction_start";
            }
    } else if (tool == "gui_session_restart") {
        // #338: a change (unsaved input is lost), and the desktop logs on again afterwards: the startup grant too
        r.writes = true;
        if (!g.allow_sap_startup) {
            r.code = "POLICY_DENIED";
            r.message = "restarting SAP GUI needs the SAP startup grant (allow_sap_startup) for your account";
        }
    } else if (tool == "gui_element_fill") {
        r.writes = true;
        if (!g.tcodes.empty()) {
            // typing a transaction into the command field would get around the transaction list: the call's own
            // element and every field of a multi-field fill
            std::vector<const nlohmann::json*> targets{&args};
            if (args.contains("fields"))
                for (auto& f : args["fields"]) targets.push_back(&f);
            for (auto* t : targets)
                for (const char* k : {"element", "id", "element_id"})
                    if (t->contains(k) && is_okcd((*t)[k].get<std::string>())) {
                        r.code = "TCODE_DENIED";
                        r.message = "typing into the command field is not allowed while your transactions are restricted; "
                                    "use gui_transaction_start";
                    }
        }
    }
    return r;
}

}  // namespace

CallCheck check_call(const Grants& g, const std::string& tool, const nlohmann::json& args) {
    if (!valid_tool_name(tool)) return deny("TOOL_NAME_INVALID", "'" + tool.substr(0, 64) + "' is not a tool name (tool names are lower case)");
    if (!is_batch(tool)) return check_step(g, tool, args);
    const bool reads_only = tool == "gui_batch_read";
    CallCheck r;
    bool hard_refusal = false;  // a step the mirror refuses for more than a possible popup answer
    auto bad = [&](const std::string& msg) { return deny("BATCH_INVALID", msg); };
    if (!args.is_object() || !args.contains("items") || !args["items"].is_array() || args["items"].empty() ||
        args["items"].size() > kMaxBatchItems)
        return bad(tool + " needs 'items': 1 to " + std::to_string(kMaxBatchItems) + " tool calls");
    std::size_t n = 0;
    for (auto& item : args["items"]) {
        ++n;
        const std::string at = "batch item " + std::to_string(n) + ": ";
        if (!item.is_object() || !item.contains("tool") || !item["tool"].is_string() || item["tool"].get<std::string>().empty())
            return bad(at + "needs a 'tool' name");
        // fairyfly's batch item has exactly `tool` and `arguments`; any other key (`ref`, `bind`, `when`, ...) could name a
        // target or a condition the checks below never see (element, command field, read-only guard): refused here
        for (auto& [key, _] : item.items())
            if (key != "tool" && key != "arguments")
                return bad(at + "'" + key.substr(0, 32) + "' cannot be checked by the gateway; give each item only 'tool' and 'arguments'");
        const std::string t = item["tool"];
        if (!valid_tool_name(t)) return deny("TOOL_NAME_INVALID", at + "'" + t.substr(0, 64) + "' is not a tool name (tool names are lower case)");
        const nlohmann::json a = item.contains("arguments") ? item["arguments"] : nlohmann::json::object();
        if (!a.is_object()) return bad(at + "'arguments' must be an object");
        if (reads_only && !read_only_step(t))  // also a nested batch: the whole call is refused, nothing runs
            return deny("BATCH_NOT_READ_ONLY", at + t + " is not a read-only step; gui_batch_read runs only gui_session_list, "
                                                   "gui_screen_read, gui_screen_find, gui_menu_list, gui_element_get and gui_doctor; "
                                                   "use gui_batch for steps that can change state");
        if (reads_only)  // an allowed tool that would select SAP tabs: no read-only step either
            if (const auto why = tab_selection(t, item.contains("arguments") ? item["arguments"] : nlohmann::json::object()); !why.empty())
                return deny("BATCH_NOT_READ_ONLY", at + t + ": " + why + "; in gui_batch_read a screen read must pass no_tabs=true "
                                                       "(no tab), and gui_element_get must not activate a tab");
        if (is_batch(t)) return bad(at + t + " cannot be nested");
        if (batch_item_refused(t) || !tool_allowed(g.tools, t)) return deny("POLICY_DENIED", at + t + " is not permitted for this user");
        auto step = check_step(g, t, a);
        if (!step.ok()) return deny(step.code.c_str(), at + step.message);
        r.writes = r.writes || step.writes;
        r.read_only_refused = r.read_only_refused || step.read_only_refused;
        hard_refusal = hard_refusal || (step.read_only_refused && !step.popup_judged_on_desktop);
        r.steps.push_back(t);
        if (std::find(r.tools.begin(), r.tools.end(), t) == r.tools.end()) r.tools.push_back(t);
    }
    r.popup_judged_on_desktop = r.read_only_refused && !hard_refusal;
    return r;
}

bool needs_write_grant(const CallCheck& c, bool desktop_judges_popups) {
    return c.writes || (c.read_only_refused && !(desktop_judges_popups && c.popup_judged_on_desktop));
}

bool tcode_safe_key(const std::string& key) {
    // fairyfly's tcode_safe_key (src/auth/authorize.cpp) on the one key parser both rule sets use (parse_vkey, fairyfly's
    // src/include/vkey.h): Enter, F4, F8 and the page keys stay in the open transaction
    const auto v = parse_vkey(key);
    return v && (*v == 0 || *v == 4 || *v == 8 || (*v >= 80 && *v <= 83));
}

bool needs_desktop_tcodes(const Grants& g, const std::string& tool, const CallCheck& checked) {
    if (g.tcodes.empty()) return false;
    auto on_screen = [](const std::string& t) {  // fairyfly's acts_on_screen: the families screen, element, key, popup, menu
        for (const char* f : {"gui_screen_", "gui_element_", "gui_key_", "gui_popup_", "gui_menu_"})
            if (t.rfind(f, 0) == 0) return true;
        return false;
    };
    if (on_screen(tool)) return true;
    return std::any_of(checked.tools.begin(), checked.tools.end(), on_screen);
}

}  // namespace ffy::policy
