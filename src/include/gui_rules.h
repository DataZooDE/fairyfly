#pragma once
// Pure decisions about the SAP GUI around an action (no COM, no Win32): native dialogs that block a session, modal
// popups that swallow actions on the windows below them, toolbar buttons hidden behind "More", and the main screen
// a popup sits on. The COM and Win32 code only gathers the facts these functions judge.

#include <cstdint>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

namespace fairyfly::sap {

// ---------------------------------------------------------------------------------------------------------------
// Native (Win32) dialogs of SAP GUI
// ---------------------------------------------------------------------------------------------------------------

/// A visible top-level #32770 dialog of this logon session's SAP GUI processes (system::probe_sap_gui).
struct DialogFacts {
    std::string title;
    std::string text;   ///< the texts of its static and edit controls, joined by newlines
    int left = 0;       ///< screen x of the left edge; SAP parks hidden dialogs far off-screen (<= -4000)
    /// Its root owner is another SAP GUI session's window: it blocks that session, not this one.
    bool owned_by_other_session = false;
    /// Its root owner is one of this session's windows. Only these block the session; an unowned dialog counts
    /// when it names the session's host (broken connection) or is the process-wide SAP GUI Security prompt.
    bool owned_by_this_session = false;
};

/// SecurityPrompt: SAP GUI Security asks whether a script may attach (the existing SAP_GUI_SECURITY_PROMPT).
enum class DialogVerdict { None, ConnectionBroken, SecurityPrompt, Blocking };

struct DialogFinding {
    DialogVerdict verdict = DialogVerdict::None;
    std::string title;
    std::string text;
    bool by_system_only = false;   ///< ConnectionBroken only because an unowned box names the system ("A4H: ...")
};

/// The application server host of an SAP Logon connection string ("/H/sap01/S/3200" -> "sap01", also a message
/// server "/M/host/S/3600/G/PUBLIC" and a SAProuter chain "/H/router/S/3299/H/sap01/S/3200" -> the last /H/ host).
/// Empty when there is none.
std::string connection_host_from_string(const std::string& connection_string);

/// SAP GUI's "Connection to partner ... broken" or "auto logout" box, in English or German, or any text naming the
/// connection's host. SAP GUI shows it only as a Win32 dialog while scripting keeps answering with the stale screen.
bool is_connection_broken_text(const std::string& text, const std::string& host);

/// Judges the native dialogs of SAP GUI's processes for one session. Ignored: dialogs parked off-screen, the SAP
/// Logon window, dialogs owned by another session's window, and dialogs titled like one of the session's own SAP
/// windows (SAP's popups are #32770 windows too). A broken connection wins over a security prompt, which wins over
/// any other blocking dialog. An unowned broken-connection box concerns the session when it names the connection's
/// host or starts with the session's system ID ("A4H: auto logout ...": SAP GUI 8.00 shows it without an owner). SAP
/// GUI's system error box of the session's system ("A4H: ... Do you want to see the detailed error description?",
/// e.g. after an instance shutdown) always means the connection is gone.
DialogFinding classify_native_dialogs(const std::vector<DialogFacts>& dialogs,
                                      const std::vector<std::string>& session_window_titles,
                                      const std::string& connection_host, const std::string& system_id = "");

/// A ConnectionBroken found only by the system ID names no connection: with several open connections to that system
/// (clients 001 and 100, two logons) it may be any of them, so it blocks none (None). Other findings pass unchanged.
DialogFinding attribute_to_connection(DialogFinding finding, int connections_on_system);

/// A dialog's text for an error message: its first line, joined with the next one when the first ends with ':'
/// ("A4H: SAP system message:"); at most 200 bytes (UTF-8 kept whole), then "...".
std::string dialog_headline(const std::string& text);

// ---------------------------------------------------------------------------------------------------------------
// Modal popups
// ---------------------------------------------------------------------------------------------------------------

/// The window index an element id or window argument names: N of the first "wnd[N]"; kActiveWindow for "@active"
/// (and an empty window argument); -1 when no window is named.
constexpr int kActiveWindow = -2;
int target_window_index(const std::string& element_or_window);

/// An action addressed to a window BELOW an open modal popup: SAP accepts it and silently does nothing. Returns
/// the reason when the action must be refused, nullopt when it may run. An unknown active type counts as modal.
std::optional<std::string> popup_block_reason(int active_index, const std::string& active_type, int target_index);
/// Why the popup check cannot tell where an action lands: SAP GUI reported no active window (`active_index`
/// nullopt) or one whose id names no window (index < 0: get_id() answers "" when the read fails). It applies to
/// every target, "" and "@active" included: the guard would not know which window it judges. nullopt when known.
std::optional<std::string> popup_state_unknown_reason(std::optional<int> active_index);

// ---------------------------------------------------------------------------------------------------------------
// Toolbar buttons hidden behind "More"
// ---------------------------------------------------------------------------------------------------------------

/// The ids of toolbars that have a "More" button (leaf name btnvhmore): when a window is narrow, SAP GUI removes
/// toolbar buttons from Children but FindById(".../btn[N]") still finds them. Returns the parent toolbar ids.
std::vector<std::string> toolbars_with_more_button(const std::vector<std::string>& ids);

/// The probed button ids that the read did not list, in button-number order, without duplicates.
std::vector<std::string> hidden_toolbar_buttons(const std::vector<std::string>& listed_ids,
                                                const std::vector<std::string>& probed_ids);

// ---------------------------------------------------------------------------------------------------------------
// The main screen under a popup
// ---------------------------------------------------------------------------------------------------------------

/// What identifies the main window's screen. GuiSessionInfo.Program and ScreenNumber describe the popup while one
/// is open, so the facts of the last read without a popup are remembered.
struct MainScreenFacts {
    std::string transaction;
    std::string program;
    std::string screen_number;
    std::string title;                  ///< wnd[0]'s title
    int usr_child_count = -1;           ///< wnd[0]/usr Children.Count (one read; -1 unknown, never matches)
};

class MainScreenMemory {
public:
    /// Remember the facts of a read with no popup open.
    void remember(const std::string& session_id, MainScreenFacts facts);
    /// While a popup is open: the remembered facts when wnd[0] still shows the same screen (same transaction,
    /// title and number of usr children), else nullopt (and the stale entry is dropped).
    std::optional<MainScreenFacts> recall(const std::string& session_id, const std::string& transaction,
                                          const std::string& title, int usr_child_count);
    void forget(const std::string& session_id);

    /// The process-wide memory used by the screen reader.
    static MainScreenMemory& instance();

private:
    std::mutex mutex_;
    std::map<std::string, MainScreenFacts> by_session_;
};

} // namespace fairyfly::sap
