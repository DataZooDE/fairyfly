// Asks the person at the desktop for what an automatic SAP startup is missing (include/startup_assistant.h).
#include "include/startup_assistant.h"

#include <atomic>
#include <cctype>

#include <spdlog/spdlog.h>

#include "include/credential_resolver.h"
#include "include/login_flow.h"

namespace fairyfly::startup {

namespace {

std::string seconds_text(std::chrono::seconds s) { return std::to_string(s.count()) + " s"; }

std::string quoted(const std::string& name) { return cred::shell_argument(name); }

/// The hints when the window could not settle it. `what` is the question ("which SAP system to start"), `cli` the
/// command that does the same at a console.
Resolution unresolved(Answer answer, const std::string& what, const std::string& cli, std::chrono::seconds within) {
    Resolution r;
    switch (answer) {
    case Answer::TimedOut:
        r.hints.push_back("fairyfly asked on the desktop " + what + ", but nobody answered within " + seconds_text(within) +
                          ". Ask the person at the desktop to answer the fairyfly window on the desktop (it appears again "
                          "when you retry the task), or to run `" + cli + "` there.");
        break;
    case Answer::Declined:
        r.hints.push_back("The person at the desktop closed the fairyfly window that asked " + what +
                          ". Ask them whether to continue: they answer the window when it appears again (retry the "
                          "task), or run `" + cli + "`, or start SAP and log on themselves.");
        break;
    case Answer::Unavailable:
        r.hints.push_back("fairyfly cannot show a window on the desktop to ask " + what +
                          " (the screen is locked or nobody is signed in). Ask the person at the desktop to unlock it and "
                          "retry the task, or to run `" + cli + "`.");
        break;
    case Answer::Stopped:
        r.hints.push_back("The task was cancelled while fairyfly asked " + what + " on the desktop; nothing was saved.");
        break;
    case Answer::Given: break;
    }
    return r;
}

Resolution busy(const std::string& cli) {
    Resolution r;
    r.hints.push_back("Another fairyfly window is waiting for an answer on the desktop. Ask the person at the desktop to "
                      "answer it, then retry the task (or to run `" + cli + "`).");
    return r;
}

Resolution cooling_down(const std::string& what, const std::string& cli, std::chrono::seconds cooldown) {
    Resolution r;
    r.hints.push_back("fairyfly asked on the desktop " + what + " a moment ago without an answer and does not ask again "
                      "for " + seconds_text(cooldown) + ". Ask the person at the desktop to run `" + cli +
                      "`, or to start SAP and log on themselves, then retry the task.");
    return r;
}

const char* kDefaultCli = "fairyfly session default NAME";

std::atomic<int> g_windows_open{0};
struct WindowOpen {
    WindowOpen() { ++g_windows_open; }
    ~WindowOpen() { --g_windows_open; }
};

}  // namespace

bool window_open() noexcept { return g_windows_open.load() > 0; }

std::optional<std::string> credential_form_problem(const std::string& client, const std::string& user,
                                                   const std::string& language, bool password_empty) {
    if (!valid_sap_client(client)) return std::string("Enter the SAP client: exactly three digits, e.g. 100.");
    if (!valid_sap_user(user)) return std::string("Enter your SAP user.");
    if (password_empty) return std::string("Enter your SAP password.");
    if (!language.empty()) {
        const bool ok = language.size() == 2 && std::isalpha(static_cast<unsigned char>(language[0])) &&
                        std::isalpha(static_cast<unsigned char>(language[1]));
        if (!ok) return std::string("The logon language is two letters, e.g. EN or DE (or leave it empty).");
    }
    return std::nullopt;
}

Assistant::Assistant(std::shared_ptr<Prompter> prompter, AssistantServices services, AssistantOptions options,
                     std::function<Clock::time_point()> now)
    : prompter_(std::move(prompter)), services_(std::move(services)), options_(options),
      now_(now ? std::move(now) : std::function<Clock::time_point()>([] { return Clock::now(); })) {}

std::unique_lock<std::timed_mutex> Assistant::take_turn() {
    // never waits: a call that waited for another window would miss its own deadline (crew review)
    std::unique_lock<std::timed_mutex> turn(asking_, std::defer_lock);
    (void)turn.try_lock();
    return turn;
}

bool Assistant::cooling(const std::string& key) {
    std::lock_guard<std::mutex> l(cooldown_mu_);
    const auto it = cooled_until_.find(key);
    return it != cooled_until_.end() && now_() < it->second;
}

void Assistant::cool(const std::string& key) {
    std::lock_guard<std::mutex> l(cooldown_mu_);
    cooled_until_[key] = now_() + options_.cooldown;
}

Resolution Assistant::choose_default(const std::function<bool()>& cancelled) {
    const std::string what = "which SAP system fairyfly should start";
    if (!prompter_ || !services_.save_default) return unresolved(Answer::Unavailable, what, kDefaultCli, options_.answer_within);
    if (cooling("default")) return cooling_down(what, kDefaultCli, options_.cooldown);
    auto turn = take_turn();
    if (!turn.owns_lock()) return busy(kDefaultCli);
    if (cooling("default")) return cooling_down(what, kDefaultCli, options_.cooldown);   // declined just before
    // a window that closed just before may have saved it already
    if (services_.current_default && !services_.current_default().empty()) return Resolution{true, {}};
    std::vector<std::string> entries;
    try {
        if (services_.logon_entries) entries = services_.logon_entries();
    } catch (const std::exception& e) {
        spdlog::warn("startup: the SAP Logon entries could not be read: {}", e.what());
    }
    std::string chosen;
    const auto stop = [&] { return cancelled && cancelled(); };
    Answer answer = Answer::Unavailable;
    try {
        const WindowOpen open;
        answer = prompter_->choose_connection(entries, options_.answer_within, stop, chosen);
    } catch (const std::exception& e) {
        spdlog::warn("startup: the window that asks for the SAP system failed: {}", e.what());
    }
    spdlog::info("startup: asked for the default SAP system on the desktop: {}",
                 answer == Answer::Given ? "chosen" : answer == Answer::Declined ? "declined"
                 : answer == Answer::TimedOut ? "not answered" : answer == Answer::Stopped ? "cancelled" : "no window");
    if (answer != Answer::Given) {
        // Stopped: the window was shown and the call cancelled (the transport's deadline): also no new window at once
        if (answer == Answer::Declined || answer == Answer::TimedOut || answer == Answer::Stopped) cool("default");
        return unresolved(answer, what, kDefaultCli, options_.answer_within);
    }
    const Result saved = services_.save_default(chosen);
    if (saved.status != Result::Status::Success) {
        Resolution r;
        r.hints.push_back("The SAP system chosen on the desktop could not be saved (" +
                          saved.error.value("message", std::string("unknown error")) + "). Ask the person at the desktop to "
                          "run `" + std::string(kDefaultCli) + "`.");
        return r;
    }
    spdlog::info("startup: default SAP connection '{}' saved from the desktop window", chosen);
    return Resolution{true, {}};
}

Resolution Assistant::ask_credentials(const std::string& connection, const std::function<bool()>& cancelled) {
    const std::string name = cred::trim_connection_name(connection);
    const std::string cli = "fairyfly credentials set " + quoted(name) + " --user USER --client CLIENT";
    const std::string what = "for the SAP logon details of " + name;
    cred::CredentialStore* store = services_.store ? services_.store() : nullptr;
    if (!prompter_ || !store || name.empty()) return unresolved(Answer::Unavailable, what, cli, options_.answer_within);
    const std::string key = "credentials:" + name;
    if (cooling(key)) return cooling_down(what, cli, options_.cooldown);
    auto turn = take_turn();
    if (!turn.owns_lock()) return busy(cli);
    if (cooling(key)) return cooling_down(what, cli, options_.cooldown);
    CredentialAnswer known;
    try {
        if (auto stored = store->read(name)) {
            if (cred::stored_credential_problems(stored->meta).empty()) return Resolution{true, {}};  // stored meanwhile
            known.client = stored->meta.client;
            known.user = stored->meta.username;
            if (!stored->meta.language.empty()) known.language = stored->meta.language;
        }
    } catch (const cred::CredentialError& e) {
        Resolution r;
        r.hints.push_back("The Windows Credential Manager cannot be read here (" + std::string(e.what()) +
                          "). Ask the person at the desktop to run `" + cli + "`.");
        return r;
    }
    CredentialAnswer answer;
    const auto stop = [&] { return cancelled && cancelled(); };
    Answer outcome = Answer::Unavailable;
    try {
        const WindowOpen open;
        outcome = prompter_->ask_credentials(name, known, options_.answer_within, stop, answer);
    } catch (const std::exception& e) {
        spdlog::warn("startup: the SAP logon window failed: {}", e.what());   // never the typed values
    }
    spdlog::info("startup: asked for SAP logon details of '{}' on the desktop: {}", name,
                 outcome == Answer::Given ? "given" : outcome == Answer::Declined ? "declined"
                 : outcome == Answer::TimedOut ? "not answered" : outcome == Answer::Stopped ? "cancelled" : "no window");
    if (outcome != Answer::Given) {
        if (outcome == Answer::Declined || outcome == Answer::TimedOut || outcome == Answer::Stopped) cool(key);
        return unresolved(outcome, what, cli, options_.answer_within);
    }
    std::string language = answer.language;
    for (auto& c : language) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    if (const auto problem = credential_form_problem(answer.client, answer.user, language, answer.password.empty())) {
        Resolution r;
        r.hints.push_back("The SAP logon details entered on the desktop were incomplete (" + *problem +
                          "); nothing was stored. Retry the task, or ask the person at the desktop to run `" + cli + "`.");
        return r;
    }
    try {
        cred::CredentialSummary meta;
        meta.username = answer.user;
        meta.client = answer.client;
        meta.language = language.empty() ? "EN" : language;
        store->write(name, meta, answer.password);
    } catch (const cred::CredentialError& e) {
        Resolution r;
        r.hints.push_back("The SAP logon details could not be stored in the Windows Credential Manager (" + e.code() +
                          "). Ask the person at the desktop to run `" + cli + "`.");
        return r;
    }
    answer.password.clear();
    spdlog::info("startup: SAP logon details of '{}' stored in the Windows Credential Manager from the desktop window", name);
    return Resolution{true, {}};
}

}  // namespace fairyfly::startup
