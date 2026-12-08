#pragma once

// The link tray's "Pair with the fairyfly cloud..." window: the service's address (https://fairyfly.io prefilled), then
// the QR code, the code with the fallback page and the number, the confirmation of the account and organisation
// (Yes/No), and it closes once the desktop is paired (the tray starts the link). The console command `fairyfly link
// pair` stays the alternative. The model and the services are portable; the window is Win32 (pair_window_win32.cpp).

#include <functional>
#include <optional>
#include <string>

#include "include/core.h"
#include "include/link/link_runner.h"

namespace fairyfly::tray {

enum class PairStage {
    Address,     ///< the service's address, editable; "Pair" starts
    Contacting,  ///< waiting for the gateway's answer
    Showing,     ///< QR code, code and number shown; waiting for the phone
    Confirming,  ///< the phone approved: the person confirms the account and organisation here (Yes/No)
    Done,        ///< paired: the window closes
    Failed,      ///< an error, an expired code or a "no": the reason and "Try again"
};

/// What the window shows, step by step. The window renders it; its transitions are the pairing's callbacks.
struct PairWindowModel {
    PairStage stage = PairStage::Address;
    std::string address;            ///< the service's address in the field (prefilled)
    link::PairShown shown;          ///< Showing/Confirming: the QR code, the code and the number
    std::string confirm_text;       ///< Confirming: the account check (link::pairing_confirmation_text)
    std::string error;              ///< Failed: what went wrong, in plain words
    std::string paired_text;        ///< Done: "Paired with <organisation> (<account>)..."

    /// "Pair" with what the field says: nullopt and Contacting when it can be used, else the reason (the stage stays).
    std::optional<std::string> start(const std::string& typed);
    void contacting(const std::string& gateway);
    void showing(const link::PairShown& shown);
    void confirming(const std::string& text);
    /// The pairing's result: Done on success, else Failed with the reason.
    void finished(const Result& result);
    /// "Try again" after a failure: back to the address (kept).
    void retry();
    /// True while a pairing runs (the address cannot be changed, "Pair" is off).
    bool busy() const { return stage == PairStage::Contacting || stage == PairStage::Showing || stage == PairStage::Confirming; }
};

/// The model a new window starts with: FAIRYFLY_LINK_GATEWAY when set, else https://fairyfly.io (link::pair_gateway).
PairWindowModel initial_pair_model(const std::string& env_gateway);

/// The status line of each stage ("Contacting https://fairyfly.io...", "Scan this code with your phone...").
std::string pair_status_text(const PairWindowModel& model);
/// "Or open <gateway>/pair and type the code <code>".
std::string pair_code_text(const link::PairShown& shown);
/// "Number to type on the phone: 048 213".
std::string pair_number_text(const link::PairShown& shown);
/// "Only approve on your own phone. The code expires in N minutes."
std::string pair_hint_text(const link::PairShown& shown);
/// A failed pairing in plain words (PAIRING_EXPIRED, PAIRING_NOT_CONFIRMED, PAIRING_CANCELLED, else the message).
std::string pair_error_text(const Result& result);
/// The tray's balloon after a successful pairing.
std::string pair_success_text(const Result& result);

struct PairWindowServices {
    std::string initial_address;   ///< prefilled in the field
    /// Runs the pairing with that address (link::link_pair; blocks, on the window's worker thread).
    std::function<Result(const std::string& gateway, const link::PairIo& io)> pair;
    /// After a successful pairing (the tray's balloon).
    std::function<void(const std::string& text)> paired;
};

/// The services of this process: link_pair with `state_path` (empty: the default pairing), FAIRYFLY_LINK_GATEWAY
/// prefilled when set, `notify` shows the tray's balloon.
PairWindowServices make_pair_window_services(const std::string& state_path, std::function<void(const std::string&)> notify);

#ifdef _WIN32
/// Opens the window modally on the calling (tray UI) thread and returns when it is closed. A second call while it is
/// open brings it to the front. A WM_QUIT (the tray's Quit) closes it, cancels a running pairing and is passed on.
void show_pair_window(const PairWindowServices& services);

/// For tests: the window without its own message loop (the caller pumps), shown without activation. nullptr on failure.
void* create_pair_window(const PairWindowServices& services);
enum PairWindowControl : int {
    kPairAddressLabel = 2001, kPairAddressEdit, kPairStartButton, kPairStatusText, kPairCodeText, kPairNumberText,
    kPairHintText, kPairRetryButton, kPairCancelButton,
};
#endif

}  // namespace fairyfly::tray
