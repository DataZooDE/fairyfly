// The portable part of the link tray's pairing window (include/tray/pair_window.h): its model, its texts and the
// process's services behind it.
#include "include/tray/pair_window.h"

#include <utility>

#include "include/config/environment.h"
#include "include/link/link_console.h"

namespace fairyfly::tray {

namespace {
std::string trimmed(const std::string& s) {
    const auto first = s.find_first_not_of(" \t\r\n");
    if (first == std::string::npos) return {};
    const auto last = s.find_last_not_of(" \t\r\n");
    return s.substr(first, last - first + 1);
}
}  // namespace

std::optional<std::string> PairWindowModel::start(const std::string& typed) {
    if (busy()) return std::string("A pairing is already running.");
    std::string address = trimmed(typed);
    if (address.empty()) address = link::kDefaultGateway;
    if (auto problem = link::gateway_url_problem(address)) return *problem + ", e.g. " + link::kDefaultGateway;
    while (address.size() > 8 && address.back() == '/') address.pop_back();
    this->address = address;
    error.clear();
    shown = {};
    confirm_text.clear();
    stage = PairStage::Contacting;
    return std::nullopt;
}

void PairWindowModel::contacting(const std::string& gateway) {
    if (!gateway.empty()) address = gateway;
    stage = PairStage::Contacting;
}

void PairWindowModel::showing(const link::PairShown& s) {
    shown = s;
    stage = PairStage::Showing;
}

void PairWindowModel::confirming(const std::string& text) {
    confirm_text = text;
    stage = PairStage::Confirming;
}

void PairWindowModel::finished(const Result& result) {
    if (result.status == Result::Status::Success) {
        stage = PairStage::Done;
        paired_text = pair_success_text(result);
        return;
    }
    stage = PairStage::Failed;
    error = pair_error_text(result);
}

void PairWindowModel::retry() {
    if (stage != PairStage::Failed) return;
    stage = PairStage::Address;
    shown = {};
    confirm_text.clear();
    error.clear();
}

PairWindowModel initial_pair_model(const std::string& env_gateway) {
    PairWindowModel m;
    m.address = link::pair_gateway("", env_gateway).address;
    return m;
}

std::string pair_status_text(const PairWindowModel& m) {
    switch (m.stage) {
    case PairStage::Address:
        return "Connect this desktop to your fairyfly account. Check the address of the fairyfly service and choose Pair.";
    case PairStage::Contacting: return "Contacting " + m.address + "\xE2\x80\xA6";
    case PairStage::Showing:
        return "Scan this code with your phone, sign in, and type the number shown below.";
    case PairStage::Confirming: return "Your phone approved the pairing. Confirm the account and organisation on this desktop.";
    case PairStage::Done: return m.paired_text;
    case PairStage::Failed: return m.error;
    }
    return {};
}

std::string pair_code_text(const link::PairShown& s) {
    return "Or open " + s.gateway + "/pair and type the code " + s.code;
}

std::string pair_number_text(const link::PairShown& s) { return "Number to type on the phone: " + s.match; }

std::string pair_hint_text(const link::PairShown& s) {
    const int minutes = s.expires_in > 0 ? (s.expires_in + 59) / 60 : 0;
    std::string text = "Only approve on your own phone.";
    if (minutes > 0) text += " The code expires in " + std::to_string(minutes) + (minutes == 1 ? " minute." : " minutes.");
    return text;
}

std::string pair_error_text(const Result& r) {
    const std::string code = r.error.is_object() ? r.error.value("code", std::string()) : std::string();
    const std::string message = r.error.is_object() ? r.error.value("message", std::string()) : std::string();
    if (code == "PAIRING_EXPIRED") return "The code expired before your phone approved it. Choose Try again for a new code.";
    if (code == "PAIRING_NOT_CONFIRMED") return "You did not confirm the account: nothing was saved. Choose Try again to pair again.";
    if (code == "PAIRING_CANCELLED") return "Pairing cancelled: nothing was saved.";
    if (code == "INVALID_ARGUMENT") return message.empty() ? "The address cannot be used." : message;
    return "Pairing failed" + (message.empty() ? std::string(".") : ": " + message) +
           " Check the address and the network (Network / proxy...), then choose Try again.";
}

std::string pair_success_text(const Result& r) {
    const auto get = [&](const char* key) {
        return r.data.is_object() && r.data.contains(key) && r.data[key].is_string() ? r.data[key].get<std::string>() : std::string();
    };
    const std::string org = get("organisation"), account = get("account");
    std::string who = org.empty() ? account : (account.empty() ? org : org + " (" + account + ")");
    const std::string next = get("next");   // link::pair_next_step
    std::string then;
    if (next.find("already running") != std::string::npos)
        then = " The running link still uses the previous pairing: quit it and start fairyfly again.";
    else if (next.rfind("nothing", 0) == 0)
        then = " The cloud link connects now.";
    else
        then = " Start the cloud link: the Start-menu entry \"fairyfly\", or Cloud link > Start link in the MCP tray.";
    return "Paired" + (who.empty() ? std::string() : " with " + who) + "." + then;
}

PairWindowServices make_pair_window_services(const std::string& state_path, std::function<void(const std::string&)> notify) {
    PairWindowServices s;
    s.initial_address = initial_pair_model(config::Environment::process().get(config::env::kLinkGateway)).address;
    s.pair = [state_path](const std::string& gateway, const link::PairIo& io) {
        link::LinkOptions o;
        o.state_path = state_path;
        o.gateway = gateway;   // asked in the window, never in a console
        return link::link_pair(o, io);
    };
    s.paired = std::move(notify);
    return s;
}

}  // namespace fairyfly::tray
