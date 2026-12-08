// Client-side SAP GUI Scripting settings and the offer to fix them (include/sap_scripting_setup.h).
#include "include/sap_scripting_setup.h"

#include <algorithm>

#include <spdlog/spdlog.h>

#include "include/tray/tray.h"

namespace fairyfly::scripting {

namespace {

std::optional<std::uint32_t> user(Registry& r, const char* name) {
    try {
        return r.user_value(name);
    } catch (...) {
        return std::nullopt;
    }
}

std::vector<std::uint32_t> machine(Registry& r, const char* name) {
    try {
        return r.machine_values(name);
    } catch (...) {
        return {};
    }
}

/// A WarnOn* value: HKCU first, then HKLM (either view: on when one says on), else SAP's default 1 (on).
bool warning_on(Registry& r, const char* name) {
    if (const auto u = user(r, name)) return *u != 0;
    const auto m = machine(r, name);
    if (m.empty()) return true;
    return std::any_of(m.begin(), m.end(), [](std::uint32_t v) { return v != 0; });
}

std::string changes_list(const State& s) {
    std::string out;
    if (s.scripting_off) out += "- \"Enable scripting\" is turned on (UserScripting = 1)\n";
    if (s.warn_on_attach) out += "- \"Notify when a script attaches to SAP GUI\" is turned off (WarnOnAttach = 0)\n";
    if (s.warn_on_connection) out += "- \"Notify when a script opens a connection\" is turned off (WarnOnConnection = 0)\n";
    return out;
}

constexpr const char* kManualPath =
    "In SAP Logon: Options (the menu at the top left) > Accessibility & Scripting > Scripting: tick \"Enable "
    "scripting\" and untick \"Notify when a script attaches to SAP GUI\" and \"Notify when a script opens a "
    "connection\". Then restart SAP Logon.";

}  // namespace

State inspect(Registry& registry) {
    State s;
    const auto locked = machine(registry, kUserScripting);
    s.locked_by_admin = std::any_of(locked.begin(), locked.end(), [](std::uint32_t v) { return v == 0; });
    const auto mine = user(registry, kUserScripting);
    s.scripting_off = s.locked_by_admin || (mine && *mine == 0);
    s.warn_on_attach = warning_on(registry, kWarnOnAttach);
    s.warn_on_connection = warning_on(registry, kWarnOnConnection);
    return s;
}

std::string server_note() {
    return "Scripting must also be allowed on the SAP server: if \"Enable scripting\" stays greyed out or SAP still "
           "refuses scripts, ask your SAP Basis team to set the profile parameter sapgui/user_scripting to TRUE "
           "(transaction RZ11).";
}

FixResult apply_fix(Registry& registry, bool can_write) {
    const State s = inspect(registry);
    FixResult r;
    if (!s.needs_fix()) {
        r.ok = true;
        r.message = "SAP GUI Scripting is already on and the two warnings are off.";
        return r;
    }
    if (s.locked_by_admin) {
        r.message = "SAP GUI Scripting is switched off for this computer by your IT department (a machine-wide "
                    "setting, HKEY_LOCAL_MACHINE). fairyfly does not change it: ask your IT to allow SAP GUI Scripting. " +
                    server_note();
        return r;
    }
    if (!can_write) {
        r.message = std::string("This fairyfly (Microsoft Store) cannot change SAP GUI's settings. ") + kManualPath + " " +
                    server_note();
        return r;
    }
    bool ok = true;
    const auto write = [&](const char* name, std::uint32_t value) {
        bool done = false;
        try {
            done = registry.set_user_value(name, value);
        } catch (...) {
            done = false;
        }
        if (!done) spdlog::warn("SAP GUI Scripting: HKCU {} could not be written", name);
        ok = ok && done;
    };
    if (s.scripting_off) write(kUserScripting, 1);
    if (s.warn_on_attach) write(kWarnOnAttach, 0);
    if (s.warn_on_connection) write(kWarnOnConnection, 0);
    r.ok = ok;
    r.message = ok ? "SAP GUI Scripting is on for your Windows user and the two warnings are off. Restart SAP Logon "
                     "(close it and start it again) so it picks up the change. " + server_note()
                   : std::string("The SAP GUI settings could not be saved. ") + kManualPath + " " + server_note();
    return r;
}

std::string offer_text(const State& state, bool can_write) {
    if (state.locked_by_admin)
        return "SAP GUI Scripting is switched off for this computer by your IT department, so fairyfly cannot work "
               "with SAP GUI. fairyfly does not change this machine-wide setting: ask your IT to allow SAP GUI "
               "Scripting. " + server_note();
    std::string what = state.scripting_off ? "SAP GUI Scripting is switched off for your Windows user"
                                           : "SAP GUI shows a warning each time a script attaches or opens a connection";
    if (!can_write) return what + ", so fairyfly cannot work with SAP GUI without your help. " + kManualPath + "\n\n" + server_note();
    return "Turn on SAP GUI Scripting for your Windows user and switch off the two warnings?\n\n" + what +
           ". fairyfly needs scripting to work with SAP GUI, and each warning stops it until somebody clicks it away.\n\n"
           "Yes changes these SAP GUI options for your Windows user only (no administrator rights needed):\n" +
           changes_list(state) +
           "This applies to every program that scripts SAP GUI under your Windows user, not only to fairyfly.\n"
           "\nRestart SAP Logon afterwards so it picks up the change.\n\n" + server_note();
}

std::string call_hint(const State& state, bool offered, bool fixed) {
    if (!state.needs_fix() && !fixed) return {};
    if (fixed)
        return "SAP GUI Scripting was just turned on at the desktop: ask the person to restart SAP Logon, then call "
               "the tool again. If it still fails, the SAP server must allow scripting (profile parameter "
               "sapgui/user_scripting, SAP Basis).";
    if (state.locked_by_admin)
        return "SAP GUI Scripting is switched off on this computer by its IT department: ask the person to have IT "
               "allow it; the SAP server must allow it too (profile parameter sapgui/user_scripting, SAP Basis).";
    std::string what = state.scripting_off ? "SAP GUI Scripting is switched off for this Windows user"
                                           : "SAP GUI's script warnings are on and block fairyfly";
    return what + (offered ? ": fairyfly offered to fix it in a dialog on the desktop; ask the person to answer it "
                             "(or, in SAP Logon, Options > Accessibility & Scripting > Scripting), restart SAP Logon, "
                             "then call the tool again"
                           : ": ask the person to tick \"Enable scripting\" and untick both \"Notify when a script...\" "
                             "options in SAP Logon (Options > Accessibility & Scripting > Scripting), restart SAP Logon, "
                             "then call the tool again") +
           ". The SAP server must allow scripting too (profile parameter sapgui/user_scripting, SAP Basis).";
}

Offer::Offer(Services services) : services_(std::move(services)) {}

State Offer::last_state() const {
    std::lock_guard<std::mutex> l(mu_);
    return last_;
}

Offer::Outcome Offer::offer(Trigger trigger) {
    if (!services_.registry) return Outcome::NotNeeded;
    std::unique_lock<std::mutex> asking(asking_, std::try_to_lock);
    if (!asking.owns_lock()) return Outcome::Busy;
    const State s = inspect(*services_.registry);
    {
        std::lock_guard<std::mutex> l(mu_);
        last_ = s;
        if (!s.needs_fix()) return Outcome::NotNeeded;
        if (trigger == Trigger::CallFailed) {
            if (asked_after_failure_) return Outcome::Skipped;
            asked_after_failure_ = true;
        } else {
            if (asked_at_start_) return Outcome::Skipped;
            asked_at_start_ = true;
        }
    }
    const auto remember_no = [&] {
        if (trigger != Trigger::TrayStart || !services_.settings) return;
        if (!services_.settings->set(kOfferDeclinedSetting, "1"))
            spdlog::warn("SAP GUI Scripting: the answer could not be remembered in the tray settings");
    };
    if (trigger == Trigger::TrayStart && services_.settings &&
        services_.settings->get(kOfferDeclinedSetting).value_or("0") == "1")
        return Outcome::Skipped;
    const std::string text = offer_text(s, services_.can_write);
    if (!s.fixable() || !services_.can_write) {
        spdlog::info("SAP GUI Scripting: {} (scripting {}, warnings attach {} connection {})",
                     s.locked_by_admin ? "locked by IT" : "the Store package cannot change it",
                     s.scripting_off ? "off" : "on", s.warn_on_attach ? "on" : "off", s.warn_on_connection ? "on" : "off");
        if (services_.inform) services_.inform(kOfferTitle, text);
        remember_no();   // told once; a later tray start does not repeat it
        return Outcome::Informed;
    }
    bool yes = false;
    try {
        yes = services_.ask && services_.ask(kOfferTitle, text);
    } catch (...) {
        yes = false;
    }
    if (!yes) {
        spdlog::info("SAP GUI Scripting: the offer to fix the settings was declined or not answered");
        remember_no();
        return Outcome::Declined;
    }
    const FixResult fixed = apply_fix(*services_.registry, services_.can_write);
    spdlog::info("SAP GUI Scripting: {}", fixed.ok ? "turned on for this user, warnings off (HKCU)" : "the settings could not be written");
    if (services_.settings && fixed.ok) services_.settings->set(kOfferDeclinedSetting, "0");
    if (services_.inform) services_.inform(kOfferTitle, fixed.message);
    return fixed.ok ? Outcome::Fixed : Outcome::FixFailed;
}

const char* outcome_name(Offer::Outcome outcome) {
    switch (outcome) {
    case Offer::Outcome::NotNeeded: return "not_needed";
    case Offer::Outcome::Skipped: return "skipped";
    case Offer::Outcome::Busy: return "busy";
    case Offer::Outcome::Declined: return "declined";
    case Offer::Outcome::Fixed: return "fixed";
    case Offer::Outcome::FixFailed: return "fix_failed";
    case Offer::Outcome::Informed: return "informed";
    }
    return "unknown";
}

bool failure_may_be_scripting(const std::string& code, bool sap_logon_process_running) {
    if (code == "NO_SESSIONS" || code == "SAP_STARTUP_NOT_READY" || code == "SESSION_NOT_READY") return true;
    return code == "SAP_LOGON_NOT_RUNNING" && sap_logon_process_running;
}

std::string server_disabled_hint() {
    return "SAP reports that the SAP server refuses SAP GUI Scripting for this connection: ask the person to have their "
           "SAP Basis team set the profile parameter sapgui/user_scripting to TRUE (transaction RZ11), then log on again.";
}

#ifndef _WIN32
// Outside Windows there is no SAP GUI: nothing to offer.
std::shared_ptr<Offer> process_offer() { return nullptr; }
void offer_at_tray_start() {}
std::optional<std::string> hint_after_failure(const std::string&, bool) { return std::nullopt; }
#endif

}  // namespace fairyfly::scripting
