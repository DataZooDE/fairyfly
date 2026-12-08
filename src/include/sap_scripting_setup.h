#pragma once
// Client-side SAP GUI Scripting: detect that it is switched off for this Windows user, or that SAP GUI's two
// "Notify when a script attaches / opens a connection" pop-ups are on (each of them stops every fairyfly call until
// somebody clicks it away), and offer to fix both for this user. Portable: the registry and the question are
// injected; the Windows registry and the task dialog are in src/sap_scripting_setup_win32.cpp.
//
// Source: SAP GUI Scripting Security Guide (SAP GUI for Windows 8.00),
// https://help.sap.com/doc/97d2d0bc2ed248a4a85a0bec608704f8/800.13/en-US/sap_gui_scripting_sec_guide.pdf
//   - HKCU\SOFTWARE\SAP\SAPGUI Front\SAP Frontend Server\Security\UserScripting (REG_DWORD): 0 switches scripting
//     off for the user, 1 (the default) on.
//   - WarnOnAttach / WarnOnConnection (REG_DWORD) in that key, in HKCU or HKLM: 1 (the default) shows the pop-up,
//     0 does not; HKCU has priority over HKLM.
//   - HKLM\SOFTWARE\SAP\SAPGUI Front\SAP Frontend Server\Security\UserScripting = 0 switches scripting off on the
//     machine and cannot be overridden by the user (32-bit SAP GUI on 64-bit Windows: under WOW6432Node).
//   - The SAP server must allow scripting too: profile parameter sapgui/user_scripting (RZ11, SAP Basis), optionally
//     per user (sapgui/user_scripting_per_user and the authorization object S_SCR).
// The values are read by SAP Logon when it starts: a change needs a restart of SAP Logon.
// fairyfly writes HKCU only, never HKLM, and only after the person said yes.
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#include "include/tray/tray.h"

namespace fairyfly::scripting {

inline constexpr const char* kUserScripting = "UserScripting";
inline constexpr const char* kWarnOnAttach = "WarnOnAttach";
inline constexpr const char* kWarnOnConnection = "WarnOnConnection";
/// The key below HKCU and HKLM (HKLM also below SOFTWARE\WOW6432Node).
inline constexpr const char* kSecurityKey = "Software\\SAP\\SAPGUI Front\\SAP Frontend Server\\Security";
/// TraySettings value: the person answered No to the offer at a tray start; later tray starts do not ask again
/// (a failing call still offers it, once per process).
inline constexpr const char* kOfferDeclinedSetting = tray::kSapScriptingOfferDeclinedSetting;

/// The registry as fairyfly sees it. Values are REG_DWORD; nullopt: not there (or not a DWORD).
class Registry {
public:
    virtual ~Registry() = default;
    /// HKCU\<kSecurityKey>\<name>.
    virtual std::optional<std::uint32_t> user_value(const std::string& name) = 0;
    /// HKLM\<kSecurityKey>\<name> in the 64-bit and the 32-bit (WOW6432Node) view: the values that exist.
    virtual std::vector<std::uint32_t> machine_values(const std::string& name) = 0;
    /// Writes HKCU\<kSecurityKey>\<name> (the key is created when missing). Never HKLM.
    virtual bool set_user_value(const std::string& name, std::uint32_t value) = 0;
};

/// What the settings mean for fairyfly.
struct State {
    bool scripting_off = false;     ///< off for this user (HKCU UserScripting 0) or on the machine (locked_by_admin)
    bool locked_by_admin = false;   ///< HKLM UserScripting 0: only IT can change it
    bool warn_on_attach = false;    ///< "Notify when a script attaches to SAP GUI" is on (absent everywhere: on)
    bool warn_on_connection = false;///< "Notify when a script opens a connection" is on (absent everywhere: on)
    bool needs_fix() const { return scripting_off || warn_on_attach || warn_on_connection; }
    /// Something fairyfly may change for this user (not locked).
    bool fixable() const { return needs_fix() && !locked_by_admin; }
};

/// Reads the settings; never throws (a registry that throws counts as "not there").
State inspect(Registry& registry);

struct FixResult {
    bool ok = false;
    std::string message;   ///< what happened, in plain words (shown to the person)
};
/// Turns scripting on and the two pop-ups off for this Windows user: HKCU UserScripting=1, WarnOnAttach=0,
/// WarnOnConnection=0 (only the values that need it). Writes nothing when IT locked scripting (locked_by_admin) or
/// when `can_write` is false (the Microsoft Store package: its HKCU writes land in a private hive SAP GUI never reads).
FixResult apply_fix(Registry& registry, bool can_write);

inline constexpr const char* kOfferTitle = "fairyfly - SAP GUI Scripting";
/// The question (can_write) or, for a locked machine / the Store package, the explanation. Always names what changes,
/// the server's profile parameter sapgui/user_scripting and the restart of SAP Logon.
std::string offer_text(const State& state, bool can_write);
/// The sentence about the SAP server, part of every text.
std::string server_note();

/// Why a call failed, for the assistant (appended to the error's hint); empty when the settings are fine.
std::string call_hint(const State& state, bool offered, bool fixed);

/// The offer with its rules: at a tray start at most once (a No is remembered in the tray settings and not asked
/// again at later starts), after a failing call at most once per process, never two questions at a time.
class Offer {
public:
    enum class Trigger { TrayStart, CallFailed };
    enum class Outcome {
        NotNeeded,    ///< the settings are fine
        Skipped,      ///< already asked (this process, or declined at an earlier tray start)
        Busy,         ///< another question is open
        Declined,     ///< No, or no answer in time
        Fixed,        ///< written; SAP Logon needs a restart
        FixFailed,    ///< yes, but the registry could not be written
        Informed,     ///< locked by IT or the Store package: the person was told what to do
    };
    struct Services {
        std::shared_ptr<Registry> registry;
        /// Asks yes/no (blocks; false for No, a closed window or no answer in time).
        std::function<bool(const std::string& title, const std::string& text)> ask;
        /// Tells the person something (a message or a balloon; must not block for long).
        std::function<void(const std::string& title, const std::string& text)> inform;
        /// Where a No at a tray start is remembered; null: not remembered.
        std::shared_ptr<tray::TraySettings> settings;
        bool can_write = true;   ///< false in the Microsoft Store package
    };
    explicit Offer(Services services);

    Outcome offer(Trigger trigger);
    /// The state the last offer() saw.
    State last_state() const;

private:
    Services services_;
    mutable std::mutex mu_;
    std::mutex asking_;
    bool asked_after_failure_ = false;
    bool asked_at_start_ = false;
    State last_;
};

const char* outcome_name(Offer::Outcome outcome);

/// A failed call that the client settings may explain: NO_SESSIONS, SAP_STARTUP_NOT_READY, SESSION_NOT_READY, and
/// SAP_LOGON_NOT_RUNNING while a SAP Logon process does run (its scripting engine is then what is missing).
bool failure_may_be_scripting(const std::string& code, bool sap_logon_process_running);
/// SAP said the server refuses scripting (a connection's DisabledByServer): the hint names sapgui/user_scripting.
std::string server_disabled_hint();

// ---- this process (Windows: the HKCU/HKLM registry, a task dialog that times out, message boxes) ----------------
/// How long the question waits for an answer: as the desktop approval (45 s).
inline constexpr int kAnswerWithinSeconds = 45;
/// The offer of this process, created on first use (tray and link processes only call it).
std::shared_ptr<Offer> process_offer();
/// At a tray start: offers once on a background thread; never blocks the tray.
void offer_at_tray_start();
/// After a failed call: offers once per process when the settings may explain it; the hint for the assistant
/// (appended to the error's hint), nullopt when the settings are fine or unrelated.
std::optional<std::string> hint_after_failure(const std::string& code, bool backend_scripting_disabled);

}  // namespace fairyfly::scripting
