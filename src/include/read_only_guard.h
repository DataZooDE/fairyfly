#pragma once

#include <optional>
#include <string>
#include <utility>
#include <mutex>
#include <deque>
#include <vector>
#include "core.h"

namespace fairyfly::sap {

class ComGuiElement;

/// How the read-only guard decides (2026-12-17).
///   Strict (default): FAIL CLOSED. A button, menu entry, toolbar button or key runs only when it is proven safe:
///                     a safe key or standard toolbar position, a safe ALV function code, a safe word in the
///                     session's logon language (EN, DE), or a button of a screen that only displays. Commit words
///                     (EN and DE) and Save shortcuts in tooltips always refuse.
///   Legacy          : the deny list before 2026-12-17 (English deny words, everything else allowed). Temporary
///                     escape hatch: `--guard legacy` or FAIRYFLY_GUARD=legacy.
enum class GuardMode { Strict, Legacy };

/// "strict" or "legacy" (case-insensitive); nullopt for anything else.
std::optional<GuardMode> parse_guard_mode(const std::string& value);
/// The process-wide mode: set_guard_mode() if called, else FAIRYFLY_GUARD, else Strict. An unknown
/// FAIRYFLY_GUARD value means Strict (fail closed).
GuardMode guard_mode();
void set_guard_mode(GuardMode mode);
/// Whether the cloud link may tell the gateway that this desktop judges popup answers itself (libffl
/// AgentConfig::local_judges_popups, capability popup-guard/1): only the strict guard reads the popup on the screen;
/// the legacy deny list does not, so the gateway keeps refusing popup answers of a read-only grant.
bool local_guard_judges_popups(GuardMode mode);

/// Logon languages with word tables. Unknown: no word proves an action safe.
enum class GuardLanguage { Unknown, English, German };
/// From GuiSessionInfo.Language ("EN", "E", "DE", "D", case-insensitive).
GuardLanguage guard_language_from_sap(const std::string& sap_language);

/// What the guard knows about the screen an action is sent to. The default (unknown language, no selection or
/// display screen) proves only keys, toolbar positions and function codes safe.
struct GuardContext {
    GuardLanguage language = GuardLanguage::Unknown;
    bool selection_screen = false;   // wnd[0] is a report selection screen: F8 / Execute only runs the report
    bool display_screen = false;     // wnd[0]'s title says it only displays: its own buttons navigate
    std::string title;               // wnd[0]'s title: a commit word in it refuses F8 on a selection screen
    std::string popup_title;         // the active popup's title ("" without one): the list export's popups
    std::string popup_program;       // GuiSessionInfo.Program while that popup is active (its dynpro's program)
    std::string popup_screen;        // GuiSessionInfo.ScreenNumber of that dynpro ("1000")
    /// Controls found on that popup, ids relative to the popup ("usr/ctxtDY_PATH"), with their text: only the
    /// ids export_popup_probe_ids() asks for. A title alone never makes a popup the export's own.
    std::vector<std::pair<std::string, std::string>> popup_controls;
    GuardMode mode = GuardMode::Strict;
};

/// The controls (ids relative to the popup) that prove a popup is the list export's own (decision 2026-12-23,
/// "program + fields"): SAP GUI's file dialog (program SAPLSFES) and the SALV "Export as" dialog
/// (SAPLSALV_GUI_CUL_CONFIGURATION) by their program, whatever their caller titled them; "Save list in file"
/// (SAPLSPO5, the general list-choice popup) and the format choice by their title. Empty for any other popup, so
/// it costs no lookups.
std::vector<std::string> export_popup_probe_ids(const std::string& popup_title, GuardLanguage language,
                                                const std::string& popup_program);

/// A selection screen holds parameters or select-options: ids with "%_" (texts, option pushbuttons) or a
/// "-LOW" field. `usr_ids` are the ids (or names) of the controls under wnd[0]/usr.
bool is_selection_screen(const std::vector<std::string>& usr_ids);
/// One id of wnd[0]/usr that makes it a selection screen ("%_", or a field ending in "-LOW"): the walk over
/// wnd[0]/usr stops at the first one.
bool is_selection_id(const std::string& id);
/// The screen a selection-screen answer belongs to: system, client, program, screen number and wnd[0]'s title.
/// "" (never remembered) when the program or the screen number is unknown.
std::string selection_screen_key(const std::string& system, const std::string& client, const std::string& program,
                                 const std::string& screen_number, const std::string& title);
/// A screen that is NOT a selection screen (a classic list with hundreds of labels under wnd[0]/usr) is remembered
/// for the last kCapacity screens, so a guarded action lists wnd[0]/usr once per such screen, not on every click.
/// A yes is never remembered: F8 runs only where selection fields are seen now (crew review 2026-12-23), so a
/// stale entry can only refuse. Keys need system, client, program and screen number. Thread-safe.
class SelectionScreenMemory {
public:
    static constexpr int kCapacity = 32;
    std::optional<bool> recall(const std::string& key) const;
    void remember(const std::string& key, bool selection);
private:
    mutable std::mutex mutex_;
    std::deque<std::pair<std::string, bool>> screens_;   // newest last
};
/// The window title says the screen only displays ("Display Sales Order", "Kundenauftrag anzeigen") and names
/// no change, create or edit. Unknown language: false.
bool is_display_title(const std::string& title, GuardLanguage language);

/// The rule that refuses the action in `context`, or "" when it may run. Rule names:
///   id:<fragment>          a write function code or the standard Save button in the id
///   word:<w> / phrase:<p>  a commit word (EN or DE) in the text or tooltip
///   shortcut:<key>         a Save shortcut named in the tooltip ("(Ctrl+S)", "(Strg+S)", "(F11)")
///   popup-button:<word>    an answer button of a popup that is not a dismissing one
///   unclassified:<label>   (strict) an action control nothing proves safe
std::string matched_read_only_rule(const std::string& element_type, const std::string& text,
                                   const std::string& tooltip, const std::string& element_id,
                                   const GuardContext& context);

/// Keys in `context`. Strict allowlist: Enter (0) on the main window, F1, F3, F4, F12, Shift+F3 (15),
/// Ctrl+F find (71), page keys (80-83); F8 only on a selection screen. Legacy: the list before 2026-12-17.
std::string read_only_vkey_rule(int vkey, int active_window_index, const GuardContext& context);

/// A menu path: every segment is checked for commit words, the last one (the entry that runs) must also be
/// proven safe in strict mode. Segments are raw labels (normalized here).
std::string read_only_menu_path_rule(const std::vector<std::string>& segments, const GuardContext& context);

/// Read-only guard classifiers (--read-only / FAIRYFLY_READ_ONLY=1).
///
/// Rules (case-insensitive, matched on whole words so "Step" never matches "stop"
/// and "Posting" never matches "post"; '&' accelerators and "(F8)" style hints are ignored):
///   word deny list  : save, delete, release, stop, post, activate, lock, unlock,
///                     create, change (except "change layout/view/variant/display")
///   phrase deny list: "cancel" + "job"        (cancel job / cancel active job)
///                     "execute" + "background" (Execute in background)
///                     "change" + "password", "reset" + "password"
///   id deny list    : ids containing &DELETE, &SAVE, &RELEASE, or the standard toolbar
///                     Save button tbar[0]/btn[11]
/// Never refused: Job log, Job details, Display, Details, Refresh, Back, Cancel (F12)
/// used as navigation, Spool, Step, Find, plain Execute.
/// Text and tooltip are ignored for data-holding element types (text fields, labels)
/// because their text is content, not an action label; the id rules always apply.
///
/// Decision (2026-10-03, after a Codex hunt): a click on a check box or radio button of a selection screen is
/// ALLOWED under --read-only. It only changes input (like choosing a search filter), not SAP data; `element fill`
/// stays refused. Answer buttons of POPUPS are the opposite: a Yes/OK confirms whatever the dialog asks, so only
/// dismissing buttons (No, Cancel, Close, Back, Help, Details, standard Cancel) are allowed there.
///
/// Residual risk: double-click and Enter on the main window are allowed and can trigger
/// application actions the guard cannot classify; --read-only is a safety net, not a sandbox.
///
/// Returns the name of the first matching rule, or an empty string when allowed.
/// This overload judges with GuardContext{mode = guard_mode()}: unknown language, so in strict mode only keys,
/// toolbar positions and function codes prove an action safe. Callers that know the screen pass a context.
std::string matched_read_only_rule(const std::string& element_type, const std::string& text,
                                   const std::string& tooltip, const std::string& element_id);

/// Replaces a leading "@active" of an element id by the id of the active window so the guard sees the
/// real window index (an answer button of a popup must not slip through as @active/usr/btn...).
/// Unchanged when the id has no such prefix or the active window id is unknown (empty).
std::string expand_active_window_prefix(const std::string& element_id, const std::string& active_window_id);

/// True when the described control would change SAP state.
bool is_state_changing_action(const std::string& element_type, const std::string& text,
                              const std::string& tooltip, const std::string& element_id);

/// send-key under --read-only uses an ALLOWLIST. Allowed: F1 (1), F3 (3), F4 (4), F7 (7), F8 (8),
/// F12 (12), Shift+F3 (15), page keys (raw 80-83), and Enter (0) only when the active window is
/// the main window (index 0). Enter on a popup (index > 0) may confirm a Save/Delete dialog and
/// is refused. Returns "" when allowed, otherwise the rule "vkey:<n>". Pure function.
/// This overload judges with GuardContext{mode = guard_mode()} (strict: F8 refused, no selection screen known).
std::string read_only_vkey_rule(int vkey, int active_window_index);

/// True when the key is refused even on the main window (Enter counts as allowed here).
bool is_state_changing_vkey(int vkey);

/// Double-click stays allowed under --read-only (it opens ST22 dumps) but the target is inspected:
/// the grid/tree element and the addressed cell/node text are matched with the word rules.
/// Residual risk: a double-click can still trigger an application action whose label the
/// guard cannot see (for example a hotspot cell that saves).
std::string read_only_doubleclick_rule(const std::string& element_type, const std::string& element_text,
                                       const std::string& element_tooltip, const std::string& element_id,
                                       const std::string& target_text);
/// The same in `context`. The addressed cell or node text is content: only commit words refuse it.
std::string read_only_doubleclick_rule(const std::string& element_type, const std::string& element_text,
                                       const std::string& element_tooltip, const std::string& element_id,
                                       const std::string& target_text, const GuardContext& context);

/// Synthetic toolbar button (<shell>/btn_<id>): read the button's text and tooltip through the
/// toolbar APIs and apply the word rules to them plus the id rules. When the lookup fails the id
/// rules alone decide (fallback). Returns the matched rule, or "". text/tooltip receive what was read.
std::string read_only_toolbar_button_rule(const ComGuiElement& shell, const std::string& button_id,
                                          const std::string& element_id, std::string& text,
                                          std::string& tooltip, const GuardContext& context);

/// Lowercase, strip '&' accelerators and collapse whitespace of a menu path segment
/// (the same normalization the menu matcher applies).
std::string normalize_menu_segment(const std::string& segment);

/// Structured READ_ONLY_REFUSED error result.
Result make_read_only_refusal(const std::string& element_id, const std::string& element_type,
                              const std::string& text, const std::string& tooltip,
                              const std::string& rule);

} // namespace fairyfly::sap
