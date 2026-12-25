// Pure SAP GUI decisions (gui_rules.h): no COM, no Win32.
#include "include/gui_rules.h"
#include "include/string_utils.h"

#include <algorithm>
#include <cctype>
#include <set>

namespace fairyfly::sap {

namespace {

std::string lower(const std::string& s) { return utils::lower_ascii(s); }
std::string trim(const std::string& s) { return utils::trim(s); }

// The id from its window segment on ("/app/con[0]/ses[0]/wnd[0]/tbar[1]" -> "wnd[0]/tbar[1]"), lowercased, so ids
// with and without the session prefix compare equal.
std::string window_relative(const std::string& id) {
    const std::string l = lower(id);
    const size_t at = l.find("wnd[");
    return at == std::string::npos ? l : l.substr(at);
}

// N of a trailing "btn[N]", -1 otherwise.
int button_number(const std::string& id) {
    const size_t open = id.rfind("btn[");
    if (open == std::string::npos || id.empty() || id.back() != ']') return -1;
    int value = 0;
    bool any = false;
    for (size_t i = open + 4; i + 1 < id.size(); ++i) {
        if (!std::isdigit(static_cast<unsigned char>(id[i]))) return -1;
        value = value * 10 + (id[i] - '0');
        any = true;
        if (value > 100000) return -1;
    }
    return any ? value : -1;
}

} // namespace

// ---------------------------------------------------------------------------------------------------------------
// Native dialogs
// ---------------------------------------------------------------------------------------------------------------

std::string connection_host_from_string(const std::string& connection_string) {
    const std::string l = lower(connection_string);
    std::string host;
    for (const char* marker : {"/h/", "/m/"}) {
        for (size_t at = l.find(marker); at != std::string::npos; at = l.find(marker, at + 1)) {
            const size_t start = at + 3;
            const size_t end = l.find_first_of("/&", start);
            std::string candidate = connection_string.substr(start, end == std::string::npos ? std::string::npos
                                                                                            : end - start);
            if (candidate.empty()) continue;
            // A SAProuter chain lists the routers first and the application server last: the last /H/ wins.
            if (std::string(marker) == "/h/") host = candidate;
            else if (host.empty()) host = candidate;
        }
        if (!host.empty() && std::string(marker) == "/h/") break;
    }
    return host;
}

bool is_connection_broken_text(const std::string& text, const std::string& host) {
    const std::string l = lower(text);
    if (l.empty()) return false;
    static const char* kPatterns[] = {
        "connection to partner",      // "Connection to partner '...' broken"
        "partner not reached",
        "connection reset by peer",
        "connection was closed",
        "connection lost",
        "verbindung zum partner",     // "Verbindung zum Partner '...' abgebrochen"
        "partner nicht erreicht",
        "verbindung unterbrochen",
        "verbindung abgebrochen",
        "auto logout",                // "A4H: auto logout (maximum user idle time exceeded)": the server ended it
        "automatic logoff",
        "maximum user idle time",
        "automatische abmeldung",
        "leerlaufzeit",
        "application server shut",    // "A4H: application server shutdown": the instance went down
        "session was closed by the system administrator",   // "A4H: SAP system message: ABAP session was closed by
                                                            // the system administrator" (SM04 log off, seen live)
    };
    for (const char* p : kPatterns)
        if (l.find(p) != std::string::npos) return true;
    const std::string h = lower(trim(host));
    return !h.empty() && l.find(h) != std::string::npos;
}

DialogFinding classify_native_dialogs(const std::vector<DialogFacts>& dialogs,
                                      const std::vector<std::string>& session_window_titles,
                                      const std::string& connection_host, const std::string& system_id) {
    std::set<std::string> own;
    for (const auto& t : session_window_titles) {
        const std::string n = lower(trim(t));
        if (!n.empty()) own.insert(n);
    }
    DialogFinding security;
    DialogFinding blocking;
    for (const auto& d : dialogs) {
        if (d.left <= -4000) continue;                        // parked off-screen
        if (d.owned_by_other_session) continue;               // blocks another session
        const std::string title = lower(trim(d.title));
        if (own.count(title)) continue;                       // one of the session's own SAP windows
        if (title.rfind("sap logon", 0) == 0) continue;       // the SAP Logon window itself
        const bool broken = is_connection_broken_text(d.text, connection_host) ||
                            is_connection_broken_text(d.title, connection_host);
        // an unowned dialog (SAP Logon's, another connection's) concerns this session only when it names its host
        const std::string host = lower(connection_host);
        const bool names_host = !host.empty() && (lower(d.text).find(host) != std::string::npos ||
                                                  lower(d.title).find(host) != std::string::npos);
        // SAP GUI 8.00 shows its box without an owner and names the system ("A4H: auto logout ..."), not the host
        const std::string sid = lower(trim(system_id));
        const std::string text = lower(trim(d.text));
        const bool names_system = !sid.empty() && text.size() > sid.size() && text.compare(0, sid.size(), sid) == 0 &&
                                  text[sid.size()] == ':';
        // SAP GUI's system error box ("A4H: <error>\n... Do you want to see the detailed error description?") for the
        // session's system: whatever the error, the session's connection is gone (auto logout, instance shutdown, ...)
        const bool system_error = names_system && (text.find("detailed error description") != std::string::npos ||
                                                   text.find("ausf\xC3\xBC" "hrliche fehlerbeschreibung") != std::string::npos);
        if ((broken || system_error) && (d.owned_by_this_session || names_host || names_system)) {
            DialogFinding f{DialogVerdict::ConnectionBroken, d.title, d.text};
            f.by_system_only = !d.owned_by_this_session && !names_host;
            return f;
        }
        if (title == "sap gui security") {   // process-wide: no session owns it
            if (security.verdict == DialogVerdict::None)
                security = DialogFinding{DialogVerdict::SecurityPrompt, d.title, d.text};
            continue;
        }
        if (d.owned_by_this_session && blocking.verdict == DialogVerdict::None)
            blocking = DialogFinding{DialogVerdict::Blocking, d.title, d.text};
    }
    return security.verdict != DialogVerdict::None ? security : blocking;
}

DialogFinding attribute_to_connection(DialogFinding finding, int connections_on_system) {
    if (finding.verdict == DialogVerdict::ConnectionBroken && finding.by_system_only && connections_on_system > 1)
        return DialogFinding{};   // any of the connections to that system: it blocks none of them
    return finding;
}

std::string dialog_headline(const std::string& text) {
    const auto line_at = [&](size_t from, size_t& next) {
        const size_t start = text.find_first_not_of("\r\n \t", from);
        if (start == std::string::npos) { next = std::string::npos; return std::string(); }
        const size_t end = text.find_first_of("\r\n", start);
        next = end;
        std::string line = text.substr(start, end == std::string::npos ? std::string::npos : end - start);
        while (!line.empty() && (line.back() == ' ' || line.back() == '\t')) line.pop_back();
        return line;
    };
    size_t next = 0;
    std::string line = line_at(0, next);
    if (!line.empty() && line.back() == ':' && next != std::string::npos) {
        const std::string more = line_at(next, next);
        if (!more.empty()) line += " " + more;
    }
    if (line.size() > 200) {
        size_t cut = 200;
        while (cut > 0 && (static_cast<unsigned char>(line[cut]) & 0xC0) == 0x80) --cut;
        line = line.substr(0, cut) + "...";
    }
    return line;
}

// ---------------------------------------------------------------------------------------------------------------
// Modal popups
// ---------------------------------------------------------------------------------------------------------------

int target_window_index(const std::string& element_or_window) {
    if (element_or_window.empty() || element_or_window.rfind("@active", 0) == 0) return kActiveWindow;
    const std::string l = lower(element_or_window);
    const size_t at = l.find("wnd[");
    if (at == std::string::npos) return -1;
    int value = 0;
    bool any = false;
    size_t i = at + 4;
    while (i < l.size() && std::isdigit(static_cast<unsigned char>(l[i])) && value < 1000) {
        value = value * 10 + (l[i] - '0');
        any = true;
        ++i;
    }
    return any && i < l.size() && l[i] == ']' ? value : -1;
}

std::optional<std::string> popup_block_reason(int active_index, const std::string& active_type, int target_index) {
    if (active_index <= 0 || target_index < 0) return std::nullopt;   // no popup, or the action follows the popup
    if (!active_type.empty() && active_type != "GuiModalWindow") return std::nullopt;   // amodal windows do not block
    if (target_index >= active_index) return std::nullopt;
    return "a modal popup (wnd[" + std::to_string(active_index) + "]) is open over wnd[" +
           std::to_string(target_index) + "]: SAP would ignore an action on the window below it";
}

std::optional<std::string> popup_state_unknown_reason(std::optional<int> active_index) {
    if (!active_index) return "SAP GUI reports no active window";
    if (*active_index < 0) return "the active window's id could not be read";
    return std::nullopt;
}

// ---------------------------------------------------------------------------------------------------------------
// Hidden toolbar buttons
// ---------------------------------------------------------------------------------------------------------------

std::vector<std::string> toolbars_with_more_button(const std::vector<std::string>& ids) {
    std::vector<std::string> out;
    for (const auto& id : ids) {
        const size_t slash = id.find_last_of('/');
        if (slash == std::string::npos) continue;
        if (lower(id.substr(slash + 1)) != "btnvhmore") continue;
        const std::string toolbar = id.substr(0, slash);
        if (std::find(out.begin(), out.end(), toolbar) == out.end()) out.push_back(toolbar);
    }
    return out;
}

std::vector<std::string> hidden_toolbar_buttons(const std::vector<std::string>& listed_ids,
                                                const std::vector<std::string>& probed_ids) {
    std::set<std::string> listed;
    for (const auto& id : listed_ids) listed.insert(window_relative(id));
    std::vector<std::string> out;
    std::set<std::string> seen;
    for (const auto& id : probed_ids) {
        const std::string key = window_relative(id);
        if (listed.count(key) || !seen.insert(key).second) continue;
        out.push_back(id);
    }
    std::stable_sort(out.begin(), out.end(), [](const std::string& a, const std::string& b) {
        return button_number(a) < button_number(b);
    });
    return out;
}

// ---------------------------------------------------------------------------------------------------------------
// Main screen memory
// ---------------------------------------------------------------------------------------------------------------

void MainScreenMemory::remember(const std::string& session_id, MainScreenFacts facts) {
    std::lock_guard<std::mutex> lock(mutex_);
    by_session_[session_id] = std::move(facts);
}

std::optional<MainScreenFacts> MainScreenMemory::recall(const std::string& session_id,
                                                        const std::string& transaction, const std::string& title,
                                                        int usr_child_count) {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto it = by_session_.find(session_id);
    if (it == by_session_.end()) return std::nullopt;
    const auto& f = it->second;
    if (f.transaction != transaction || f.title != title || usr_child_count < 0 || f.usr_child_count != usr_child_count) {
        by_session_.erase(it);
        return std::nullopt;
    }
    return f;
}

void MainScreenMemory::forget(const std::string& session_id) {
    std::lock_guard<std::mutex> lock(mutex_);
    by_session_.erase(session_id);
}

MainScreenMemory& MainScreenMemory::instance() {
    static MainScreenMemory memory;
    return memory;
}

} // namespace fairyfly::sap
