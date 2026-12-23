// Pure read-only guard rules: no COM, unit-tested on every platform.
//
// Two modes (read_only_guard.h GuardMode). Legacy is the deny list in use until 2026-12-17, kept unchanged as an
// escape hatch. Strict FAILS CLOSED: an action control runs only when something proves it safe.
#include "include/read_only_guard.h"
#include "include/menu_label.h"
#include "include/string_utils.h"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <mutex>
#include <optional>
#include <vector>

namespace fairyfly::sap {

namespace {

// ---------------------------------------------------------------------------------------------------------------
// Shared helpers
// ---------------------------------------------------------------------------------------------------------------

bool has(const std::vector<std::string>& words, const char* w) {
    return std::find(words.begin(), words.end(), w) != words.end();
}

bool is_data_type(const std::string& type) {
    static const char* kData[] = {"GuiTextField", "GuiCTextField", "GuiPasswordField", "GuiLabel",
                                  "GuiTextedit", "GuiSimpleContainer"};
    for (const char* t : kData) if (type == t) return true;
    return false;
}

// Index N of the first "wnd[N]" segment of a (possibly relative) element id; -1 when there is none.
int window_index_of(const std::string& lower_id) {
    if (lower_id.rfind("@main", 0) == 0) return 0;   // resolve_element_path: @main is always wnd[0]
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

// The id rules of both modes: write function codes and the standard Save button.
std::string id_rule(const std::string& id) {
    for (const char* frag : {"&delete", "&save", "&release"}) {
        if (id.find(frag) != std::string::npos) return std::string("id:") + frag;
    }
    static const std::string kSave = "tbar[0]/btn[11]";
    for (size_t pos = id.find(kSave); pos != std::string::npos; pos = id.find(kSave, pos + 1)) {
        const size_t end = pos + kSave.size();
        if (end >= id.size() || !std::isdigit(static_cast<unsigned char>(id[end]))) return "id:tbar[0]/btn[11]";
    }
    return {};
}

bool is_standard_popup_cancel(const std::string& id) {
    static const std::string kCancel = "tbar[0]/btn[12]";   // the standard Cancel (F12) of a popup
    const size_t at = id.find(kCancel);
    return at != std::string::npos &&
           (at + kCancel.size() >= id.size() || !std::isdigit(static_cast<unsigned char>(id[at + kCancel.size()])));
}

// ---------------------------------------------------------------------------------------------------------------
// Legacy mode (unchanged behaviour before 2026-12-17)
// ---------------------------------------------------------------------------------------------------------------

std::vector<std::string> legacy_words_of(const std::string& text) {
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

std::string legacy_rule_for_label(const std::string& label) {
    const auto words = legacy_words_of(label);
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

// Answer buttons of a popup are judged as a whole: a "Yes" or "OK" confirms whatever question the
// dialog asks (found live: Yes on the SU01 Delete Users dialog deleted the user under --read-only),
// and its label carries no deny word. Only dismissing and navigating buttons are allowed.
bool legacy_is_safe_popup_label(const std::string& label) {
    const auto words = legacy_words_of(label);
    if (words.empty()) return false;
    static const char* kSafe[] = {"no", "nein", "cancel", "abbrechen", "close", "schliessen", "back", "zurueck",
                                  "help", "details", "detail"};
    for (const char* s : kSafe) if (has(words, s)) return true;
    return false;
}

std::string legacy_rule(const std::string& element_type, const std::string& text, const std::string& tooltip,
                        const std::string& element_id) {
    const std::string id = utils::lower_ascii(element_id);
    if (auto r = id_rule(id); !r.empty()) return r;
    if (is_data_type(element_type)) return {};
    if (auto r = legacy_rule_for_label(text); !r.empty()) return r;
    if (auto r = legacy_rule_for_label(tooltip); !r.empty()) return r;
    if (element_type == "GuiButton" && window_index_of(id) > 0) {
        if (is_standard_popup_cancel(id) || legacy_is_safe_popup_label(text) ||
            (text.empty() && legacy_is_safe_popup_label(tooltip)))
            return {};
        const auto words = legacy_words_of(!text.empty() ? text : tooltip);
        return "popup-button:" + (words.empty() ? std::string("unlabelled") : words.front());
    }
    return {};
}

std::string legacy_vkey_rule(int vkey, int active_window_index) {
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

// ---------------------------------------------------------------------------------------------------------------
// Strict mode
// ---------------------------------------------------------------------------------------------------------------

// Lowercase, '&' accelerators removed, German umlauts and sharp s folded to their ASCII spelling (Ä -> ae,
// ß -> ss) so "Löschen" and "Loeschen" match one table entry. Other UTF-8 bytes stay word characters.
std::string fold(const std::string& text) {
    std::string out;
    out.reserve(text.size() + 8);
    for (size_t i = 0; i < text.size(); ++i) {
        const auto c = static_cast<unsigned char>(text[i]);
        if (c == '&') continue;
        if (c == 0xC3 && i + 1 < text.size()) {
            const auto d = static_cast<unsigned char>(text[i + 1]);
            const char* repl = nullptr;
            switch (d) {
            case 0x84: case 0xA4: repl = "ae"; break;   // Ä ä
            case 0x96: case 0xB6: repl = "oe"; break;   // Ö ö
            case 0x9C: case 0xBC: repl = "ue"; break;   // Ü ü
            case 0x9F: repl = "ss"; break;              // ß
            default: break;
            }
            if (repl) {
                out += repl;
                ++i;
                continue;
            }
        }
        out.push_back(c < 0x80 ? static_cast<char>(std::tolower(c)) : static_cast<char>(c));
    }
    return out;
}

bool is_word_char(unsigned char c) { return std::isalnum(c) || c >= 0x80; }

std::vector<std::string> tokens(const std::string& text) {
    std::vector<std::string> words;
    std::string current;
    for (unsigned char c : fold(text)) {
        if (is_word_char(c)) {
            current.push_back(static_cast<char>(c));
        } else if (!current.empty()) {
            words.push_back(current);
            current.clear();
        }
    }
    if (!current.empty()) words.push_back(current);
    return words;
}

bool ends_with(const std::string& s, const std::string& suffix) {
    return s.size() >= suffix.size() && s.compare(s.size() - suffix.size(), suffix.size(), suffix) == 0;
}

// German compounds carry the verb or noun at the end ("Sofortbuchen", "Detailanzeige"): German table entries
// match the whole word or its end.
bool has_de(const std::vector<std::string>& words, const char* entry) {
    for (const auto& w : words)
        if (w == entry || ends_with(w, entry)) return true;
    return false;
}

// Key hints that do not count as content ("Cancel (F12)", "Strg+Shift+F1").
bool is_hint_token(const std::string& w) {
    if (w == "ctrl" || w == "strg" || w == "shift" || w == "umsch" || w == "alt") return true;
    if (w.size() >= 2 && w.size() <= 3 && w[0] == 'f' && std::isdigit(static_cast<unsigned char>(w[1])) &&
        (w.size() == 2 || std::isdigit(static_cast<unsigned char>(w[2]))))
        return true;
    return false;
}

// A commit word in a label: "word:<w>" or "phrase:<p>", "" when none. Commit words hold in every logon language.
std::string commit_rule_for_label(const std::string& label) {
    const auto words = tokens(label);
    if (words.empty()) return {};
    static const char* kEnglish[] = {"save", "delete", "release", "stop", "post", "activate", "lock", "unlock",
                                     "create", "approve", "reject", "reverse", "book", "update", "submit",
                                     "generate", "send", "transfer", "schedule", "complete", "confirm", "settle",
                                     "bill", "deliver", "archive", "import", "copy", "start", "run"};
    for (const char* w : kEnglish)
        if (has(words, w)) return std::string("word:") + w;
    // Exact German entries first so "Verbuchen" and "Entsperren" name themselves, then compound endings.
    static const char* kGerman[] = {"sichern", "speichern", "verbuchen", "buchen", "loeschen", "anlegen",
                                    "erfassen", "freigeben", "genehmigen", "entsperren", "sperren", "stornieren",
                                    "aktivieren", "ablehnen", "senden", "versenden", "ausgeben", "drucken",
                                    "starten", "einplanen", "abschliessen", "bestaetigen", "uebernehmen",
                                    "kopieren", "abrechnen", "fakturieren", "umbuchen"};
    for (const char* w : kGerman)
        if (has(words, w)) return std::string("word:") + w;
    for (const char* w : kGerman)
        if (has_de(words, w)) return std::string("word:") + w;
    if (has(words, "print") && !has(words, "preview")) return "word:print";   // output leaves the system
    if (has(words, "cancel") && has(words, "job")) return "phrase:cancel job";
    if (has(words, "execute") && has(words, "background")) return "phrase:execute in background";
    if (has(words, "hintergrund")) return "phrase:im hintergrund";
    if (has(words, "password") && (has(words, "change") || has(words, "reset"))) return "phrase:change password";
    if (has_de(words, "kennwort") && (has_de(words, "aendern") || has(words, "zuruecksetzen")))
        return "phrase:kennwort aendern";
    for (size_t i = 0; i < words.size(); ++i) {
        if (words[i] != "change") continue;
        const std::string next = i + 1 < words.size() ? words[i + 1] : "";
        if (next == "layout" || next == "view" || next == "variant" || next == "display") continue;
        return "word:change";
    }
    if (has_de(words, "aendern") && !has_de(words, "layout") && !has_de(words, "ansicht") &&
        !has_de(words, "variante"))
        return "word:aendern";
    return {};
}

// A Save shortcut named in a label: "(Ctrl+S)", "(Strg + S)", "(F11)".
std::string shortcut_rule_for_label(const std::string& label) {
    std::string squeezed;
    for (unsigned char c : fold(label))
        if (!std::isspace(c)) squeezed.push_back(static_cast<char>(c));
    for (const char* key : {"ctrl+s", "strg+s"}) {
        for (size_t at = squeezed.find(key); at != std::string::npos; at = squeezed.find(key, at + 1)) {
            const size_t end = at + 6;
            const bool word_start = at == 0 || !std::isalnum(static_cast<unsigned char>(squeezed[at - 1]));
            const bool word_end = end >= squeezed.size() || !std::isalnum(static_cast<unsigned char>(squeezed[end]));
            if (word_start && word_end) return "shortcut:ctrl+s";
        }
    }
    if (has(tokens(label), "f11")) return "shortcut:f11";
    return {};
}

std::string commit_or_shortcut(const std::string& text, const std::string& tooltip) {
    if (auto r = commit_rule_for_label(text); !r.empty()) return r;
    if (auto r = commit_rule_for_label(tooltip); !r.empty()) return r;
    if (auto r = shortcut_rule_for_label(text); !r.empty()) return r;
    return shortcut_rule_for_label(tooltip);
}

// Safe words of a logon language. `selection` adds Execute (it only runs the report of a selection screen).
std::vector<std::string> content_tokens(const std::string& label) {
    std::vector<std::string> content;
    for (const auto& w : tokens(label))
        if (!is_hint_token(w) && w != "enter") content.push_back(w);
    return content;
}

// List export to a local file (ALV Export menu, classic list "Save > Local File"): it writes a file on this PC and
// changes nothing in SAP. A commit word in the same label still refuses it ("Save to local file and post").
bool is_export_entry(const std::string& label, GuardLanguage language) {
    const auto words = content_tokens(label);
    switch (language) {
    case GuardLanguage::English:
        return has(words, "spreadsheet") || has(words, "download") || (has(words, "local") && has(words, "file"));
    case GuardLanguage::German:
        return has_de(words, "tabellenkalkulation") || has(words, "download") || has_de(words, "herunterladen") ||
               (has(words, "lokale") && has(words, "datei"));
    case GuardLanguage::Unknown:
        return false;
    }
    return false;
}

// The popups of that export (decision 2026-12-23, "program + fields", read on A4H): SAP GUI's file dialog and the
// SALV "Export as" dialog take their titles from the caller (SAPLSFES FILE_SAVE_DIALOG "&1", DG_TITLE "&"), so their
// program and their own controls prove them, in any language. "Save list in file" is SAPLSPO5, the general
// list-choice popup any program calls with its own title and options: title, program and options free of commit
// words. The format choice (not seen on A4H, program unknown) keeps title and controls.
enum class ExportPopup { None, Format, FileDialog, ListSave, ExportAs };

const char* const kFileDialogProgram = "saplsfes";
const char* const kExportAsProgram = "saplsalv_gui_cul_configuration";
const int kExportAsScreens[] = {1000, 1500};   // its modal dynpros (D020S)
const char* const kListSaveProgram = "saplspo5";
constexpr int kListSaveOptions = 8;            // SPOPLI-SELFLAG[0..7,0]: every option is read

// The controls of each dialog, relative to the popup.
// any one of them; not usr/radRB_1, the name of the first radio button of any dynpro
const char* const kFormatIds[] = {"usr/radRB_OTHERS", "usr/cmbG_LISTBOX"};
const char* const kFilePathId = "usr/ctxtDY_PATH";
const char* const kFileNameId = "usr/ctxtDY_FILENAME";
const char* const kListSaveOptionPrefix = "usr/subSUBSCREEN_STEPLOOP:SAPLSPO5:0150/sub:SAPLSPO5:0150/radSPOPLI-SELFLAG[";
const char* const kExportAsFileId =
    "usr/ssubSUB_CONFIGURATION:SAPLSALV_GUI_CUL_EXPORT_AS:0512/txtGS_EXPORT-FILE_NAME";
const char* const kExportAsDestinationId =
    "usr/ssubSUB_CONFIGURATION:SAPLSALV_GUI_CUL_EXPORT_AS:0512/cmbGS_EXPORT-DESTINATION";

std::string list_save_option_id(int i) { return kListSaveOptionPrefix + std::to_string(i) + ",0]"; }

bool title_is(const std::string& title, std::initializer_list<const char*> phrase) {
    const auto words = content_tokens(title);
    if (words.size() != phrase.size()) return false;
    size_t i = 0;
    for (const char* w : phrase)
        if (words[i++] != w) return false;
    return true;
}

bool is_format_title(const std::string& title, GuardLanguage language) {
    if (language == GuardLanguage::English) return title_is(title, {"select", "spreadsheet"});
    if (language == GuardLanguage::German) return title_is(title, {"tabellenkalkulation", "auswaehlen"});
    return false;
}

bool is_list_save_title(const std::string& title, GuardLanguage language) {
    if (language == GuardLanguage::English) return title_is(title, {"save", "list", "in", "file"});
    if (language == GuardLanguage::German) return title_is(title, {"liste", "in", "datei", "sichern"});
    return false;
}

// Which dialog the popup claims to be: by its program, then by its title. Its controls are checked afterwards.
ExportPopup export_popup_candidate(const std::string& title, GuardLanguage language, const std::string& program) {
    const std::string p = utils::lower_ascii(program);
    if (p == kFileDialogProgram) return ExportPopup::FileDialog;
    if (p == kExportAsProgram) return ExportPopup::ExportAs;
    if (p == kListSaveProgram) return is_list_save_title(title, language) ? ExportPopup::ListSave : ExportPopup::None;
    if (is_format_title(title, language)) return ExportPopup::Format;
    return ExportPopup::None;
}

std::vector<std::string> probe_ids(ExportPopup popup) {
    switch (popup) {
    case ExportPopup::Format: return {std::begin(kFormatIds), std::end(kFormatIds)};
    case ExportPopup::FileDialog: return {kFilePathId, kFileNameId};
    case ExportPopup::ListSave: {
        std::vector<std::string> ids;
        for (int i = 0; i < kListSaveOptions; ++i) ids.push_back(list_save_option_id(i));
        return ids;
    }
    case ExportPopup::ExportAs: return {kExportAsFileId, kExportAsDestinationId};
    case ExportPopup::None: return {};
    }
    return {};
}

const std::string* popup_control(const GuardContext& context, const std::string& id) {
    const std::string wanted = utils::lower_ascii(id);
    for (const auto& [control, text] : context.popup_controls)
        if (utils::lower_ascii(control) == wanted) return &text;
    return nullptr;
}

int screen_number_of(const std::string& screen) {
    if (screen.empty() || screen.size() > 6 ||
        !std::all_of(screen.begin(), screen.end(), [](unsigned char c) { return std::isdigit(c); }))
        return -1;
    return std::stoi(screen);
}

// The export's own popup, proven by its program or title and its controls; None for any other popup.
ExportPopup export_popup(const GuardContext& context) {
    const auto popup = export_popup_candidate(context.popup_title, context.language, context.popup_program);
    switch (popup) {
    case ExportPopup::Format:
        for (const char* id : kFormatIds)
            if (popup_control(context, id)) return popup;
        return ExportPopup::None;
    case ExportPopup::FileDialog:
        return popup_control(context, kFilePathId) && popup_control(context, kFileNameId) ? popup : ExportPopup::None;
    case ExportPopup::ListSave: {
        // its first option is there, and no option commits: Continue chooses one of them
        if (!popup_control(context, list_save_option_id(0))) return ExportPopup::None;
        for (int i = 0; i < kListSaveOptions; ++i)
            if (const auto* text = popup_control(context, list_save_option_id(i)))
                if (!commit_rule_for_label(*text).empty()) return ExportPopup::None;
        return popup;
    }
    case ExportPopup::ExportAs: {
        const int screen = screen_number_of(context.popup_screen);
        if (std::none_of(std::begin(kExportAsScreens), std::end(kExportAsScreens), [&](int s) { return s == screen; }))
            return ExportPopup::None;
        if (!popup_control(context, kExportAsFileId)) return ExportPopup::None;
        // only to a local file: another destination (a mail, the application server) is not this PC, and an
        // unreadable destination is not known to be local
        const auto* destination = popup_control(context, kExportAsDestinationId);
        if (!destination) return ExportPopup::None;
        const auto words = content_tokens(*destination);
        return words.size() == 1 && (words[0] == "local" || words[0] == "lokal") ? popup : ExportPopup::None;
    }
    case ExportPopup::None:
        return ExportPopup::None;
    }
    return ExportPopup::None;
}

bool is_export_popup(const GuardContext& context) { return export_popup(context) != ExportPopup::None; }

// The answers of those popups: every word one of them ("Continue (Enter)", "Generieren", "Export to...").
bool is_export_popup_answer(const std::string& label, ExportPopup popup) {
    // SAPLSFES: Generate / Erzeugen, Replace / Ersetzen, Extend / Erweitern, Continue / Weiter (RSMPTEXTS)
    static const char* kAnswers[] = {"continue", "generate", "replace", "extend", "ok",
                                     "weiter", "erzeugen", "generieren", "ersetzen", "erweitern"};
    // DTC_EXPORT: "Export to..." / "Exportieren in...", tooltip "Export data" / "Daten exportieren"
    static const char* kExportAsAnswers[] = {"export", "to", "data", "exportieren", "in", "nach", "daten"};
    const auto words = content_tokens(label);
    if (words.empty()) return false;
    auto in = [](const auto& list, const std::string& w) {
        return std::any_of(std::begin(list), std::end(list), [&](const char* a) { return w == a; });
    };
    for (const auto& w : words)
        if (!in(kAnswers, w) && !(popup == ExportPopup::ExportAs && in(kExportAsAnswers, w))) return false;
    return true;
}

bool has_safe_word(const std::string& label, GuardLanguage language, bool selection) {
    const auto words = tokens(label);
    if (words.empty()) return false;
    std::vector<std::string> content;
    for (const auto& w : words)
        if (!is_hint_token(w)) content.push_back(w);
    if (is_export_entry(label, language)) return true;
    switch (language) {
    case GuardLanguage::English: {
        static const char* kSafe[] = {"display", "show", "view", "find", "search", "refresh", "back", "next",
                                      "previous", "prev", "details", "detail", "overview", "help", "sort",
                                      "filter", "expand", "collapse", "preview", "log", "spool", "legend",
                                      "documentation", "info", "information", "scroll", "page", "first", "last",
                                      "top", "bottom", "zoom"};
        for (const char* s : kSafe)
            if (has(content, s)) return true;
        // Cancel and Exit leave the screen, but "Cancel Billing Document" reverses one: alone only.
        if (content.size() == 1 && (content[0] == "cancel" || content[0] == "exit")) return true;
        if (selection && has(content, "execute")) return true;
        return false;
    }
    case GuardLanguage::German: {
        static const char* kSafe[] = {"anzeigen", "anzeige", "suchen", "finden", "aktualisieren", "auffrischen",
                                      "zurueck", "naechste", "naechster", "vorige", "voriger", "vorherige",
                                      "details", "detail", "uebersicht", "hilfe", "sortieren", "filter", "filtern",
                                      "expandieren", "komprimieren", "aufklappen", "zuklappen", "ansicht",
                                      "vorschau", "joblog", "protokoll", "spool", "legende", "dokumentation",
                                      "info", "seite", "blaettern"};
        for (const char* s : kSafe)
            if (has_de(content, s)) return true;
        if (content.size() == 1 && (content[0] == "abbrechen" || content[0] == "beenden")) return true;
        if (selection && has(content, "ausfuehren")) return true;
        return false;
    }
    case GuardLanguage::Unknown:
        return false;
    }
    return false;
}

// A popup answer dismisses only when every word of it does ("Cancel", "Nein", "Abbrechen (F12)"): "Close period"
// or "Cancel billing document" confirm something.
bool strict_is_safe_popup_label(const std::string& label) {
    static const char* kSafe[] = {"no", "nein", "cancel", "abbrechen", "close", "schliessen", "back", "zurueck",
                                  "help", "hilfe", "details", "detail"};
    bool any = false;
    for (const auto& w : tokens(label)) {
        if (is_hint_token(w)) continue;
        if (std::none_of(std::begin(kSafe), std::end(kSafe), [&](const char* s) { return w == s; })) return false;
        any = true;
    }
    return any;
}

// Controls that need proof before they run. Everything else (fields, labels, check boxes, radio buttons, tabs,
// combo boxes, grids and trees as a whole) only changes input or the view; commit words still refuse them.
// GuiLabelHotspot: a label with IsHotspot/IsListElement, which a click selects with F2 (AT LINE-SELECTION).
bool is_action_type(const std::string& type) {
    return type.empty() || type == "GuiButton" || type == "GuiMenu" || type == "GuiContextMenu" ||
           type == "GuiLabelHotspot";
}

// The function key a standard toolbar position is bound to: wnd[N]/tbar[0|1]/btn[K] at the end of the id.
std::optional<int> toolbar_position_key(const std::string& id) {
    for (const char* bar : {"tbar[0]/btn[", "tbar[1]/btn["}) {
        const size_t at = id.rfind(bar);
        if (at == std::string::npos) continue;
        size_t i = at + 12;
        int value = 0;
        bool any = false;
        while (i < id.size() && std::isdigit(static_cast<unsigned char>(id[i])) && value < 1000) {
            value = value * 10 + (id[i] - '0');
            any = true;
            ++i;
        }
        if (any && i + 1 == id.size() && id[i] == ']') return value;
    }
    return std::nullopt;
}

// Grid toolbar buttons are addressed as <shell>/btn_<function code>.
std::optional<std::string> grid_function_code(const std::string& element_id) {
    const size_t at = element_id.rfind("/btn_");
    if (at == std::string::npos) return std::nullopt;
    std::string code = element_id.substr(at + 5);
    if (code.empty() || code.find('/') != std::string::npos) return std::nullopt;
    std::transform(code.begin(), code.end(), code.begin(), [](unsigned char c) { return std::toupper(c); });
    return code;
}

bool is_safe_function_code(const std::string& code) {
    static const char* kSafe[] = {"&MB_FILTER", "&FILTER", "&FIND", "&FIND_MORE", "&SORT_ASC", "&SORT_DSC",
                                  "&DETAIL", "&MB_SUM", "&SUMC", "&MB_SUBTOT", "&PRINT_BACK_PREVIEW", "&REFRESH",
                                  "&MB_VARIANT", "&LOAD", "&COL0", "&OUP", "&ODN", "&ILT", "&MB_VIEW", "&VIEW",
                                  "&GRAPH", "&INFO", "&AVE", "&MAXIMUM", "&MINIMUM", "&COUNT",
                                  // list export to a local file: the Export menu, Spreadsheet, Local File
                                  "&MB_EXPORT", "&XXL", "%PC", "&PC"};
    for (const char* s : kSafe)
        if (code == s) return true;
    return false;
}

// F8 / Execute on wnd[0] only runs the selection screen's report, unless the title names a commit ("Belege buchen").
bool runs_report_only(const GuardContext& context) {
    return context.selection_screen && commit_rule_for_label(context.title).empty();
}

bool vkey_safe_strict(int vkey, int window_index, const GuardContext& context) {
    switch (vkey) {
    case 1: case 3: case 4: case 12: case 15: case 71:
    case 80: case 81: case 82: case 83:
        return true;
    case 0:   // Enter on a popup confirms it, except the list export's own popups; an unknown window may be one
        return window_index == 0 || (window_index > 0 && is_export_popup(context));
    case 20:  // Shift+F8: "Export to..." of the "Export as" dialog, nothing else
        return window_index > 0 && export_popup(context) == ExportPopup::ExportAs;
    case 8:   // only runs the report; a title that names a commit ("Belege buchen") runs that commit
        return runs_report_only(context) && window_index == 0;
    default:
        return false;
    }
}

std::string unclassified(const std::string& text, const std::string& tooltip, const std::string& fallback) {
    for (const auto* label : {&text, &tooltip}) {
        const auto words = tokens(*label);
        if (!words.empty()) return "unclassified:" + words.front();
    }
    if (!fallback.empty()) return "unclassified:" + fallback;
    return "unclassified:unlabelled";
}

std::string strict_rule(const std::string& element_type, const std::string& text, const std::string& tooltip,
                        const std::string& element_id, const GuardContext& context) {
    const std::string id = utils::lower_ascii(element_id);
    const int window = window_index_of(id);
    // The list export's popups: their own answers write the local file. First, because "Generate" is a commit word
    // elsewhere and Replace sits on tbar[0]/btn[11], the Save position of a main window.
    if (window > 0 && element_type == "GuiButton") {
        if (const auto popup = export_popup(context);
            popup != ExportPopup::None && is_export_popup_answer(!text.empty() ? text : tooltip, popup))
            return {};
    }
    if (auto r = id_rule(id); !r.empty()) return r;
    if (is_data_type(element_type)) return {};
    if (auto r = commit_or_shortcut(text, tooltip); !r.empty()) return r;
    if (!is_action_type(element_type)) return {};

    if (window > 0 && (element_type == "GuiButton" || element_type == "GuiLabelHotspot")) {
        // A popup's answer buttons confirm whatever it asks: only dismissing ones run.
        if (is_standard_popup_cancel(id) || strict_is_safe_popup_label(text) ||
            (text.empty() && strict_is_safe_popup_label(tooltip)))
            return {};
        const auto words = tokens(!text.empty() ? text : tooltip);
        return "popup-button:" + (words.empty() ? std::string("unlabelled") : words.front());
    }

    // a standard toolbar position is its function key: no word or screen makes another key safe
    // A standard toolbar position is its function key. A key that is not safe runs only when the slot's own label
    // proves it (the status names its function code); the display-screen rule never does.
    const auto key = toolbar_position_key(id);
    if (key) {
        if (vkey_safe_strict(*key, window, context)) return {};
        if (has_safe_word(text, context.language, runs_report_only(context)) ||
            has_safe_word(tooltip, context.language, runs_report_only(context)))
            return {};
        return "vkey:" + std::to_string(*key);
    }
    std::string code_label;
    const auto code = grid_function_code(element_id);
    if (code) {
        if (is_safe_function_code(*code)) return {};
        code_label = utils::lower_ascii(*code);
        code_label.erase(std::remove(code_label.begin(), code_label.end(), '&'), code_label.end());
    }
    if (has_safe_word(text, context.language, runs_report_only(context)) ||
        (has_safe_word(tooltip, context.language, runs_report_only(context))))
        return {};
    // A screen that only displays: its own plain buttons navigate (commit words were refused above). Not menus,
    // hotspots or grid function codes: those run application code the title says nothing about.
    if (context.display_screen && window <= 0 && element_type == "GuiButton" && !code) return {};
    return unclassified(text, tooltip, code_label);
}

std::optional<GuardMode>& guard_mode_override() {
    static std::optional<GuardMode> value;
    return value;
}
std::mutex& guard_mode_mutex() {
    static std::mutex m;
    return m;
}

GuardContext default_context() {
    GuardContext c;
    c.mode = guard_mode();
    return c;
}

} // namespace

std::vector<std::string> export_popup_probe_ids(const std::string& popup_title, GuardLanguage language,
                                                const std::string& popup_program) {
    return probe_ids(export_popup_candidate(popup_title, language, popup_program));
}

// ---------------------------------------------------------------------------------------------------------------
// Public API
// ---------------------------------------------------------------------------------------------------------------

std::optional<GuardMode> parse_guard_mode(const std::string& value) {
    const std::string v = utils::lower_ascii(value);
    if (v == "strict") return GuardMode::Strict;
    if (v == "legacy") return GuardMode::Legacy;
    return std::nullopt;
}

GuardMode guard_mode() {
    {
        std::lock_guard<std::mutex> lock(guard_mode_mutex());
        if (guard_mode_override()) return *guard_mode_override();
    }
    return GuardMode::Strict;   // the CLI sets the mode from --guard or the environment at start (cli_entry)
}

void set_guard_mode(GuardMode mode) {
    std::lock_guard<std::mutex> lock(guard_mode_mutex());
    guard_mode_override() = mode;
}

bool local_guard_judges_popups(GuardMode mode) { return mode == GuardMode::Strict; }

GuardLanguage guard_language_from_sap(const std::string& sap_language) {
    std::string v;
    for (unsigned char c : sap_language)
        if (!std::isspace(c)) v.push_back(static_cast<char>(std::toupper(c)));
    if (v == "EN" || v == "E") return GuardLanguage::English;
    if (v == "DE" || v == "D") return GuardLanguage::German;
    return GuardLanguage::Unknown;
}

bool is_selection_id(const std::string& raw) {
    if (raw.find("%_") != std::string::npos) return true;
    std::string id = raw;
    std::transform(id.begin(), id.end(), id.begin(), [](unsigned char c) { return std::toupper(c); });
    const size_t slash = id.find_last_of('/');
    const std::string leaf = slash == std::string::npos ? id : id.substr(slash + 1);
    return leaf.size() > 4 && ends_with(leaf, "-LOW");
}

bool is_selection_screen(const std::vector<std::string>& usr_ids) {
    return std::any_of(usr_ids.begin(), usr_ids.end(), [](const std::string& id) { return is_selection_id(id); });
}

std::string selection_screen_key(const std::string& system, const std::string& client, const std::string& program,
                                 const std::string& screen_number, const std::string& title) {
    if (system.empty() || client.empty() || program.empty() || screen_number.empty()) return {};
    std::string key;
    for (const auto* part : {&system, &client, &program, &screen_number, &title}) {
        key += std::to_string(part->size());   // length-prefixed: the parts cannot run into each other
        key += ':';
        key += *part;
    }
    return key;
}

std::optional<bool> SelectionScreenMemory::recall(const std::string& key) const {
    if (key.empty()) return std::nullopt;
    std::lock_guard<std::mutex> lock(mutex_);
    for (const auto& [k, v] : screens_)
        if (k == key) return v;
    return std::nullopt;
}

void SelectionScreenMemory::remember(const std::string& key, bool selection) {
    if (key.empty()) return;
    std::lock_guard<std::mutex> lock(mutex_);
    screens_.erase(std::remove_if(screens_.begin(), screens_.end(), [&](const auto& e) { return e.first == key; }),
                   screens_.end());
    if (selection) return;   // only a no is remembered: a yes is proven on the screen every time
    screens_.emplace_back(key, false);
    while (static_cast<int>(screens_.size()) > kCapacity) screens_.pop_front();
}

bool is_display_title(const std::string& title, GuardLanguage language) {
    const auto words = tokens(title);
    if (words.empty() || !commit_rule_for_label(title).empty()) return false;
    switch (language) {
    case GuardLanguage::English:
        return has(words, "display") && !has(words, "edit") && !has(words, "maintain") && !has(words, "change");
    case GuardLanguage::German:
        return (has_de(words, "anzeigen") || has_de(words, "anzeige")) && !has_de(words, "bearbeiten") &&
               !has_de(words, "pflegen") && !has_de(words, "aendern");
    case GuardLanguage::Unknown:
        return false;
    }
    return false;
}

std::string expand_active_window_prefix(const std::string& element_id, const std::string& active_window_id) {
    if (active_window_id.empty() || element_id.rfind("@active", 0) != 0) return element_id;
    return active_window_id + element_id.substr(7);
}

std::string matched_read_only_rule(const std::string& element_type, const std::string& text,
                                   const std::string& tooltip, const std::string& element_id,
                                   const GuardContext& context) {
    if (context.mode == GuardMode::Legacy) return legacy_rule(element_type, text, tooltip, element_id);
    return strict_rule(element_type, text, tooltip, element_id, context);
}

std::string matched_read_only_rule(const std::string& element_type, const std::string& text,
                                   const std::string& tooltip, const std::string& element_id) {
    return matched_read_only_rule(element_type, text, tooltip, element_id, default_context());
}

bool is_state_changing_action(const std::string& element_type, const std::string& text,
                              const std::string& tooltip, const std::string& element_id) {
    return !matched_read_only_rule(element_type, text, tooltip, element_id).empty();
}

std::string read_only_vkey_rule(int vkey, int active_window_index, const GuardContext& context) {
    if (context.mode == GuardMode::Legacy) return legacy_vkey_rule(vkey, active_window_index);
    if (vkey_safe_strict(vkey, active_window_index, context)) return {};
    return "vkey:" + std::to_string(vkey);
}

std::string read_only_vkey_rule(int vkey, int active_window_index) {
    return read_only_vkey_rule(vkey, active_window_index, default_context());
}

bool is_state_changing_vkey(int vkey) {
    return !read_only_vkey_rule(vkey, 0).empty();
}

std::string read_only_menu_path_rule(const std::vector<std::string>& segments, const GuardContext& context) {
    if (segments.empty()) return {};
    if (context.mode == GuardMode::Legacy) {
        for (const auto& segment : segments) {
            if (auto r = legacy_rule("GuiMenu", normalize_menu_segment(segment), "", ""); !r.empty()) return r;
        }
        return {};
    }
    // The classic list exports through "Save > Local File" ("Sichern > Lokale Datei"): a bare Save submenu whose last
    // entry is the export does not save anything in SAP.
    const bool exports = is_export_entry(segments.back(), context.language);
    for (size_t i = 0; i < segments.size(); ++i) {
        const auto words = content_tokens(segments[i]);
        const bool save_submenu = words.size() == 1 && (words[0] == "save" || words[0] == "sichern" ||
                                                        words[0] == "speichern");
        if (exports && i + 1 < segments.size() && save_submenu) continue;
        if (auto r = commit_or_shortcut(segments[i], ""); !r.empty()) return r;
    }
    return strict_rule("GuiMenu", segments.back(), "", "", context);
}

std::string read_only_doubleclick_rule(const std::string& element_type, const std::string& element_text,
                                       const std::string& element_tooltip, const std::string& element_id,
                                       const std::string& target_text, const GuardContext& context) {
    if (auto r = matched_read_only_rule(element_type, element_text, element_tooltip, element_id, context);
        !r.empty())
        return r;
    if (context.mode == GuardMode::Legacy) return legacy_rule("GuiButton", target_text, "", "");
    // The addressed cell or node text is content, not an action label: only commit words refuse it.
    return commit_rule_for_label(target_text);
}

std::string read_only_doubleclick_rule(const std::string& element_type, const std::string& element_text,
                                       const std::string& element_tooltip, const std::string& element_id,
                                       const std::string& target_text) {
    return read_only_doubleclick_rule(element_type, element_text, element_tooltip, element_id, target_text,
                                      default_context());
}

std::string normalize_menu_segment(const std::string& segment) {
    // the same label the menu match uses ("Save..." is the entry "Save")
    return sap::normalize_menu_label(segment);
}

Result make_read_only_refusal(const std::string& element_id, const std::string& element_type,
                              const std::string& text, const std::string& tooltip,
                              const std::string& rule) {
    const bool unclassified_rule = rule.rfind("unclassified:", 0) == 0;
    Result result;
    result.set_error("READ_ONLY_REFUSED",
                     unclassified_rule
                         ? "Refused in read-only mode: nothing proves this action safe (rule " + rule + ")"
                         : "Refused in read-only mode: action would change SAP state (rule " + rule + ")");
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
    auto suggestions = nlohmann::json::array(
        {"Run without --read-only / FAIRYFLY_READ_ONLY to perform this action"});
    if (unclassified_rule)
        suggestions.push_back("The guard fails closed: it runs buttons and menu entries only when a safe key, "
                              "toolbar position, function code or word of the logon language (EN, DE) proves "
                              "them safe. --guard legacy (FAIRYFLY_GUARD=legacy) restores the old deny list "
                              "for now");
    result.error["suggestions"] = suggestions;
    return result;
}

} // namespace fairyfly::sap
