#pragma once
// `fairyfly link` (D10): connects this desktop's fairyfly to the fairyfly cloud gateway, outbound only.
//   link pair    QR + number pairing with a phone; the person at the desktop confirms the account
//   link status  shows the pairing (device, account, organisation, gateway)
//   link run     serves the cloud's tool calls through fairyfly's own MCP dispatcher, in-process
//   link pause   disconnects a running link until `link resume` (the cloud cannot reach this desktop meanwhile)
//   link resume  lets a paused link connect again
//   link unpair  forgets the pairing on this desktop
// The protocol code is libffl (third_party/libffl), shared with the gateway so it cannot drift.
#include <atomic>
#include <functional>
#include <iosfwd>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include "include/audit_log.h"
#include "include/cli_handler.h"
#include "include/commands/global_options.h"
#include "include/core.h"
#include "include/link/desktop_approval.h"
#include "include/tray/tray.h"

// libffl
#include "link_state.hpp"
#include "qr.hpp"

namespace fairyfly::link {

/// "Allow changes in SAP" (approval model v2): the standing approval at this desktop, saved for the user in the tray
/// settings, shared by the link tray's switch and the approval window's "Don't ask again".
std::shared_ptr<approval::Standing> saved_standing(std::shared_ptr<tray::TraySettings> settings,
                                                   std::string name = tray::kLinkAllowChangesSetting);

/// %USERPROFILE%\.fairyfly\link\state.json (the device key inside is DPAPI-protected).
std::string default_state_path();

struct LinkOptions {
    std::string state_path;
    // pair
    std::string gateway;          ///< web address of the service, e.g. https://fairyfly.io (link_console.h kDefaultGateway)
    std::string qr_png;           ///< also write the QR code as a PNG file
    std::string qr_style = "auto";  ///< auto | blocks | ascii (see link_console.h)
    int pair_timeout_s = 300;
    // run
    bool allow_write = false;     ///< no effect since approval model v2 (changes are possible; whether they ask follows "Allow changes in SAP"); kept for old command lines
    bool read_only = false;
    std::vector<std::string> families;
    std::string approve = "desktop";  ///< desktop (dialog) | no
    bool tray = false;               ///< `link run --tray`: the link with its own tray icon, logging to link.log
    bool install_autostart = false;  ///< with --tray: start the link tray at logon (HKCU Run fairyfly-link)
    bool remove_autostart = false;
};

/// What the pairing shows the person once the gateway has answered: the QR code, the typed fallback and the number.
struct PairShown {
    std::string gateway;     ///< the service's web address (https://fairyfly.io); the fallback page is <gateway>/pair
    std::string link;        ///< what the QR code encodes
    std::string code;        ///< typed at <gateway>/pair instead of scanning
    std::string match;       ///< the number to type on the phone, as the desktop shows it ("048 213")
    int expires_in = 0;      ///< seconds
    ffy::qr::Matrix qr;
};

/// Where `link pair` talks to the person: by default the console (stderr through WriteConsoleW, stdin) and Ctrl+C.
/// A window (the link tray's pairing window, include/tray/pair_window.h) sets the callbacks: they are called on the
/// pairing's thread, in this order, and the console text still goes to `out`.
struct PairIo {
    std::ostream* out = nullptr;              ///< nullptr: the console
    std::istream* in = nullptr;               ///< nullptr: std::cin
    const std::atomic<bool>* stop = nullptr;  ///< nullptr: set by Ctrl+C while pairing
    /// optional: "Contacting <gateway>..." (before the gateway answers)
    std::function<void(const std::string& gateway)> on_contacting;
    /// optional: the QR code, the code and the number are shown
    std::function<void(const PairShown&)> on_shown;
    /// optional: asks the person to confirm the account and organisation (pairing_confirmation_text); true only for an
    /// explicit yes. Without it the console asks (libffl confirm_pairing on in/out: "Type yes to confirm").
    std::function<bool(const std::string& text)> confirm;
};

/// The account check libffl's confirm_pairing shows in the console, without the console's "Type yes to confirm: "
/// prompt and the leading line break: the same words for a window, so they cannot drift apart.
std::string pairing_confirmation_text(const ffy::link::State& state);

/// Shows "Contacting <gateway>..." at once, then the QR code, the code and the number; waits for the phone and the
/// confirmation at the desktop. Ctrl+C (or *io.stop) ends it within a fraction of a second: PAIRING_CANCELLED.
/// io.stop (or Ctrl+C) is looked at before each prompt; a prompt already reading the console is ended by Ctrl+C
/// itself (the console aborts the read), not by io.stop.
Result link_pair(const LinkOptions& options, const PairIo& io = {});

/// What a link process shares between its commands, its Ctrl+C handlers and the link tray: the stop requests, the
/// threads it gave up waiting for, and the standing approval ("Allow changes in SAP"). process() is the one the
/// signal handlers, the tray's Quit and main() use; tests make their own.
class LinkRuntime {
public:
    explicit LinkRuntime(std::shared_ptr<approval::Standing> standing);
    /// This process's runtime; its standing approval is saved for the user (HKCU tray settings).
    static LinkRuntime& process();

    std::atomic<bool> stop{false};       ///< run_link returns (Ctrl+C, the tray's Quit)
    std::atomic<bool> pair_stop{false};  ///< link pair is cancelled (Ctrl+C)
    const std::shared_ptr<approval::Standing> standing;

    /// Thread-safe: makes a running run_link() return, like Ctrl+C.
    void request_stop() { stop = true; }

    /// Counts a thread that may outlive the one waiting for it, for as long as the returned guard lives.
    class BackgroundThread {
    public:
        explicit BackgroundThread(std::atomic<int>& count) : count_(&count) { ++*count_; }
        BackgroundThread(BackgroundThread&& other) noexcept : count_(other.count_) { other.count_ = nullptr; }
        BackgroundThread(const BackgroundThread&) = delete;
        BackgroundThread& operator=(const BackgroundThread&) = delete;
        BackgroundThread& operator=(BackgroundThread&&) = delete;
        ~BackgroundThread() { if (count_) --*count_; }

    private:
        std::atomic<int>* count_;
    };
    BackgroundThread background_thread() { return BackgroundThread(background_); }
    /// A thread running `work` that counts as a background thread until `work` and everything it captured are
    /// destroyed (main() may _Exit as soon as the count is zero). The caller joins or detaches it.
    template <class Work>
    std::thread start_thread(Work work) {
        return std::thread([alive = background_thread(), work = std::move(work)]() mutable {
            const BackgroundThread counted = std::move(alive);   // declared first: released last
            {
                Work owned = std::move(work);   // the captures end with this scope, before the count drops
                owned();
            }
        });
    }
    /// Threads that `link pair` or `link run` gave up waiting for after Ctrl+C and that are still running.
    int background_threads() const { return background_.load(); }

private:
    std::atomic<int> background_{0};
};

/// LinkRuntime::process().background_threads(): main() ends the process with std::_Exit when there are any, so they
/// cannot race static destructors and atexit handlers.
int background_threads();
Result link_status(const LinkOptions& options);
Result link_unpair(const LinkOptions& options);
Result link_pause(const LinkOptions& options);
Result link_resume(const LinkOptions& options);

/// FAIRYFLY_LINK_FORBID_DEFAULT_STATE=1: STATE_GUARD when the options' state lies in the default pairing directory
/// (the data directory's and, on Windows, the real user's from the known folders, now and up to 2026.10.28). nullopt when allowed.
std::optional<Result> link_state_guard(const LinkOptions& options);

/// The tray's view of the link (pairing state + the running link's status file) and its pause switch.
std::unique_ptr<tray::LinkControl> make_link_control(const std::string& state_path = {});

/// Takes the per-pairing lock (link_run_lock_name) into `held`, as run_link() does before it connects:
/// LINK_ALREADY_RUNNING when another `link run` or the link tray serves this pairing already.
std::optional<Result> claim_link_run(const std::string& state_path, std::unique_ptr<tray::SingleInstance>& held);

/// Runs until Ctrl+C (or request_stop()). Returns the process exit code. Calls are audited with source "link".
int run_link(const LinkOptions& options, const std::function<cli::CommandHandler&()>& get_handler,
             const commands::GlobalOptions& global, audit::AuditSink* sink, const std::function<cli::CommandHandler*()>& peek);
/// Thread-safe: makes a running run_link() return, like Ctrl+C (the tray's Quit).
void request_stop();
/// "Allow changes in SAP" in the link tray: the runtime's standing approval (the process's is saved for the user).
/// `read_only`: the link runs with --read-only, the switch stays off.
std::unique_ptr<tray::LinkWriteMode> make_write_mode_control(bool read_only, LinkRuntime& runtime = LinkRuntime::process());

/// `link run --tray` (and its --install-autostart/--remove-autostart): relaunches detached from the console, then runs
/// run_link() on this thread under the link tray. No MCP server, no HTTP. Returns the process exit code.
int run_link_tray(const LinkOptions& options, const std::function<cli::CommandHandler&()>& get_handler,
                  const commands::GlobalOptions& global, audit::AuditSink* sink, const std::function<cli::CommandHandler*()>& peek);

}  // namespace fairyfly::link
