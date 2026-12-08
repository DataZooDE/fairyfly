#pragma once
// Asks the person at the desktop for what an automatic SAP startup is missing (owner decision 2026-12-08: starting
// with fairyfly must be as convenient as possible). Tray and link modes only; headless and CLI callers keep the error
// with the CLI command in its hint.
//   - SAP_AUTOSTART_DEFAULT_MISSING: a window lists the SAP Logon entries (sap_logon_entries.h) and saves the chosen
//     one exactly as `fairyfly session default NAME` does (startup::configure_default).
//   - CREDENTIALS_NOT_FOUND / CREDENTIALS_INCOMPLETE during the automatic login: a window asks for SAP client, user,
//     password and language and stores them exactly as `fairyfly credentials set NAME` does (Windows Credential
//     Manager, target fairyfly:<NAME>). The password goes nowhere else: it is never logged, never put into a Result,
//     never sent to the assistant or the gateway. SSO logons never get here (no logon screen, no credentials needed).
// What the AI can trigger: only these two windows, only for the LOCAL default connection (the name comes from the
// local setting and SAP Logon, never from the request), only for a caller at this desktop (link, stdio, loopback
// HTTP), one window at a time (a concurrent call is told another window is open), at most one window per call, and
// after an unanswered, declined or cancelled window none of that kind for `cooldown`, so an assistant cannot flood
// the desktop with windows. The one-window rule and the cooldown are per process (the MCP tray and the link tray each
// have their own). A window nobody answers closes after `answer_within` (as the approval window); the call
// then returns its usual error code with a hint ("answer the window on the desktop, or run <CLI command>").
// Portable: the windows are behind Prompter (Win32: startup_prompt_win32.cpp), the stores behind AssistantServices.
#include <chrono>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#include "include/core.h"
#include "include/credential_store.h"

namespace fairyfly::startup {

/// What the person typed into the credentials window. The password is scrubbed with the buffer.
struct CredentialAnswer {
    std::string client, user, language = "EN";
    cred::SecretBuffer password;
};

/// How a window ended.
enum class Answer {
    Given,        ///< the person answered (OK)
    Declined,     ///< Cancel, Esc or closed
    TimedOut,     ///< nobody answered within the time
    Unavailable,  ///< no window can be shown: locked screen, no interactive session, window failure
    Stopped,      ///< the call was cancelled while the window was open
};

/// The person at the desktop. Each call blocks until the window is answered, `stop()` returns true or `within` has
/// passed. Implementations must never log or keep the password beyond `answer`.
class Prompter {
public:
    virtual ~Prompter() = default;
    /// "Which SAP system should fairyfly start?" `entries` may be empty (the person types the name); the only entry
    /// is preselected.
    virtual Answer choose_connection(const std::vector<std::string>& entries, std::chrono::seconds within,
                                     const std::function<bool()>& stop, std::string& chosen) = 0;
    /// "Sign in to <connection>": client, user, password, language. `known` prefills client/user/language of an
    /// incomplete stored entry (never a password).
    virtual Answer ask_credentials(const std::string& connection, const CredentialAnswer& known, std::chrono::seconds within,
                                   const std::function<bool()>& stop, CredentialAnswer& answer) = 0;
};

struct AssistantServices {
    /// The SAP Logon entry names (sap::logon_entry_names).
    std::function<std::vector<std::string>()> logon_entries;
    /// The saved local default ("" when none): read again before asking, a concurrent window may have saved it.
    std::function<std::string()> current_default;
    /// Saves the default as `fairyfly session default NAME` (startup::configure_default).
    std::function<Result(const std::string&)> save_default;
    /// The credential store of `fairyfly credentials set` (Windows Credential Manager).
    std::function<cred::CredentialStore*()> store;
};

struct AssistantOptions {
    std::chrono::seconds answer_within{45};   ///< as the approval window (desktop_approval.h Options)
    std::chrono::seconds cooldown{120};       ///< no second window of a kind after one was declined or left unanswered
};

/// The outcome for the caller: resolved (retry the startup) or the hints for the error the call returns. The error
/// code is never changed (the gateway and assistants rely on it).
struct Resolution {
    bool resolved = false;
    std::vector<std::string> hints;  ///< plain words for the assistant; replace the error's console suggestions
};

/// The form checks of the credentials window and of the store step, without the password's value: the first problem in
/// words, nullopt when it can be stored.
/// True while a startup window of this process waits for the person (any Assistant). The dispatcher then answers a
/// transport deadline with "answer the fairyfly window" instead of judging SAP GUI.
bool window_open() noexcept;

std::optional<std::string> credential_form_problem(const std::string& client, const std::string& user,
                                                   const std::string& language, bool password_empty);

class Assistant {
public:
    using Clock = std::chrono::steady_clock;
    Assistant(std::shared_ptr<Prompter> prompter, AssistantServices services, AssistantOptions options = {},
              std::function<Clock::time_point()> now = {});

    /// SAP_AUTOSTART_DEFAULT_MISSING: asks for the SAP system and saves it; resolved when a default is saved now.
    Resolution choose_default(const std::function<bool()>& cancelled);
    /// CREDENTIALS_NOT_FOUND / CREDENTIALS_INCOMPLETE for `connection` (the credential name the login looked up; the
    /// caller checks that it is the local default's). Resolved when complete credentials are stored now.
    Resolution ask_credentials(const std::string& connection, const std::function<bool()>& cancelled);

private:
    /// One window at a time, never waiting: not owned while another window is open (the caller answers busy).
    std::unique_lock<std::timed_mutex> take_turn();
    bool cooling(const std::string& key);
    void cool(const std::string& key);

    std::shared_ptr<Prompter> prompter_;
    AssistantServices services_;
    AssistantOptions options_;
    std::function<Clock::time_point()> now_;
    std::timed_mutex asking_;
    std::mutex cooldown_mu_;
    std::map<std::string, Clock::time_point> cooled_until_;
};

#ifdef _WIN32
/// The assistant of a tray or link process: Win32 windows, SAP Logon's entries, the tray settings and the Windows
/// Credential Manager (startup_prompt_win32.cpp).
std::shared_ptr<Assistant> make_desktop_assistant();
#endif

}  // namespace fairyfly::startup
