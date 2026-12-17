// Pure read-only guard rules: no COM, unit-tested on every platform.
#include "include/read_only_guard.h"
#include "include/menu_label.h"
#include "include/string_utils.h"

#include <algorithm>
#include <cctype>
#include <vector>

namespace fairyfly::sap {

namespace {

std::vector<std::string> words_of(const std::string& text) {
    std::vector<std::string> words;
    std::string current;
    for (unsigned char c : utils::lower_ascii(text)) {
        if (std::isalnum(c)) {
            current.push_back(static_cast<char>(c));
        } else if (!current.empty()) {
            words.push_back(current);
            current.clear();
        }
    }
    if (!current.empty()) words.push_back(current);
    return words;
}

bool has(const std::vector<std::string>& words, const char* w) {
    return std::find(words.begin(), words.end(), w) != words.end();
}

bool is_data_type(const std::string& type) {
    static const char* kData[] = {"GuiTextField", "GuiCTextField", "GuiPasswordField", "GuiLabel",
                                  "GuiTextedit", "GuiSimpleContainer"};
    for (const char* t : kData) if (type == t) return true;
    return false;
}

std::string rule_for_label(const std::string& label) {
    const auto words = words_of(label);
    if (words.empty()) return {};
    static const char* kDenyWords[] = {"save", "delete", "release", "stop", "post", "activate",
                                       "lock", "unlock", "create"};
    for (const char* w : kDenyWords) {
        if (has(words, w)) return std::string("word:") + w;
    }
    if (has(words, "cancel") && has(words, "job")) return "phrase:cancel job";
    if (has(words, "execute") && has(words, "background")) return "phrase:execute in background";
    if (has(words, "password") && (has(words, "change") || has(words, "reset")))
        return "phrase:change password";
    for (size_t i = 0; i < words.size(); ++i) {
        if (words[i] != "change") continue;
        const std::string next = i + 1 < words.size() ? words[i + 1] : "";
        if (next == "layout" || next == "view" || next == "variant" || next == "display") continue;
        return "word:change";
    }
    return {};
}

// Index N of the first "wnd[N]" segment of a (possibly relative) element id; -1 when there is none.
int window_index_of(const std::string& lower_id) {
    const auto pos = lower_id.find("wnd[");
    if (pos == std::string::npos) return -1;
    size_t i = pos + 4;
    int value = 0;
    bool any = false;
    while (i < lower_id.size() && std::isdigit(static_cast<unsigned char>(lower_id[i]))) {
        value = value * 10 + (lower_id[i] - '0');
        any = true;
        ++i;
    }
    return any && i < lower_id.size() && lower_id[i] == ']' ? value : -1;
}

// Answer buttons of a popup are judged as a whole: a "Yes" or "OK" confirms whatever question the
// dialog asks (found live: Yes on the SU01 Delete Users dialog deleted the user under --read-only),
// and its label carries no deny word. Only dismissing and navigating buttons are allowed.
bool is_safe_popup_label(const std::string& label) {
    const auto words = words_of(label);
    if (words.empty()) return false;
    static const char* kSafe[] = {"no", "nein", "cancel", "abbrechen", "close", "schliessen", "back", "zurueck",
                                  "help", "details", "detail"};
    for (const char* s : kSafe) if (has(words, s)) return true;
    return false;
}

} // namespace

std::string expand_active_window_prefix(const std::string& element_id, const std::string& active_window_id) {
    if (active_window_id.empty() || element_id.rfind("@active", 0) != 0) return element_id;
    return active_window_id + element_id.substr(7);
}

std::string matched_read_only_rule(const std::string& element_type, const std::string& text,
                                   const std::string& tooltip, const std::string& element_id) {
    const std::string id = utils::lower_ascii(element_id);
    for (const char* frag : {"&delete", "&save", "&release"}) {
        if (id.find(frag) != std::string::npos) return std::string("id:") + frag;
    }
    static const std::string kSave = "tbar[0]/btn[11]";
    for (size_t pos = id.find(kSave); pos != std::string::npos; pos = id.find(kSave, pos + 1)) {
        const size_t end = pos + kSave.size();
        if (end >= id.size() || !std::isdigit(static_cast<unsigned char>(id[end]))) return "id:tbar[0]/btn[11]";
    }
    if (is_data_type(element_type)) return {};
    if (auto r = rule_for_label(text); !r.empty()) return r;
    if (auto r = rule_for_label(tooltip); !r.empty()) return r;
    if (element_type == "GuiButton" && window_index_of(id) > 0) {
        static const std::string kCancel = "tbar[0]/btn[12]";   // the standard Cancel (F12) of a popup
        const size_t cancel_at = id.find(kCancel);
        const bool standard_cancel = cancel_at != std::string::npos &&
            (cancel_at + kCancel.size() >= id.size() || !std::isdigit(static_cast<unsigned char>(id[cancel_at + kCancel.size()])));
        if (standard_cancel || is_safe_popup_label(text) || (text.empty() && is_safe_popup_label(tooltip)))
            return {};
        const auto words = words_of(!text.empty() ? text : tooltip);
        return "popup-button:" + (words.empty() ? std::string("unlabelled") : words.front());
    }
    return {};
}

bool is_state_changing_action(const std::string& element_type, const std::string& text,
                              const std::string& tooltip, const std::string& element_id) {
    return !matched_read_only_rule(element_type, text, tooltip, element_id).empty();
}

std::string read_only_vkey_rule(int vkey, int active_window_index) {
    // Allowlist (everything else is refused): F1 help, F3 back, F4 value help, F7 display,
    // F8 execute/refresh, F12 cancel, Shift+F3 exit (15), page keys (raw 80-83), and Enter (0)
    // only on the main window: on a popup Enter may confirm a Save/Delete confirmation.
    switch (vkey) {
    case 1: case 3: case 4: case 7: case 8: case 12: case 15:
    case 80: case 81: case 82: case 83:
        return {};
    case 0:
        if (active_window_index <= 0) return {};
        return "vkey:0";
    default:
        return "vkey:" + std::to_string(vkey);
    }
}

bool is_state_changing_vkey(int vkey) {
    return !read_only_vkey_rule(vkey, 0).empty();
}

std::string read_only_doubleclick_rule(const std::string& element_type, const std::string& element_text,
                                       const std::string& element_tooltip, const std::string& element_id,
                                       const std::string& target_text) {
    if (auto r = matched_read_only_rule(element_type, element_text, element_tooltip, element_id); !r.empty())
        return r;
    // The addressed cell/node text is judged like an action label (word rules).
    return matched_read_only_rule("GuiButton", target_text, "", "");
}

std::string normalize_menu_segment(const std::string& segment) {
    // the same label the menu match uses ("Save..." is the entry "Save")
    return sap::normalize_menu_label(segment);
}

Result make_read_only_refusal(const std::string& element_id, const std::string& element_type,
                              const std::string& text, const std::string& tooltip,
                              const std::string& rule) {
    Result result;
    result.set_error("READ_ONLY_REFUSED", "Refused in read-only mode: action would change SAP state (rule " + rule + ")");
    result.error["element_id"] = element_id;
    result.error["element_type"] = element_type;
    // Never echo the text of input elements: it can hold a password or other credential.
    const bool input_type = element_type == "GuiPasswordField" || element_type == "GuiTextField" ||
                            element_type == "GuiCTextField" || element_type == "GuiComboBox" ||
                            element_type == "GuiComboBoxControl" || element_type == "GuiTextedit" ||
                            element_type == "GuiSimpleContainer";
    if (!input_type) {
        result.error["text"] = text;
        result.error["tooltip"] = tooltip;
    }
    result.error["rule"] = rule;
    result.error["suggestions"] = nlohmann::json::array(
        {"Run without --read-only / FAIRYFLY_READ_ONLY to perform this action"});
    return result;
}


// --- strict mode API (stubs) ---
std::optional<GuardMode> parse_guard_mode(const std::string&) { return std::nullopt; }
GuardMode guard_mode() { return GuardMode::Legacy; }
void set_guard_mode(GuardMode) {}
GuardLanguage guard_language_from_sap(const std::string&) { return GuardLanguage::Unknown; }
bool is_selection_screen(const std::vector<std::string>&) { return false; }
bool is_display_title(const std::string&, GuardLanguage) { return false; }
std::string matched_read_only_rule(const std::string& element_type, const std::string& text,
                                   const std::string& tooltip, const std::string& element_id,
                                   const GuardContext&) {
    return matched_read_only_rule(element_type, text, tooltip, element_id);
}
std::string read_only_vkey_rule(int vkey, int active_window_index, const GuardContext&) {
    return read_only_vkey_rule(vkey, active_window_index);
}
std::string read_only_menu_path_rule(const std::vector<std::string>&, const GuardContext&) { return {}; }
std::string read_only_doubleclick_rule(const std::string& element_type, const std::string& element_text,
                                       const std::string& element_tooltip, const std::string& element_id,
                                       const std::string& target_text, const GuardContext&) {
    return read_only_doubleclick_rule(element_type, element_text, element_tooltip, element_id, target_text);
}

} // namespace fairyfly::sap
