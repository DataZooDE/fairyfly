#pragma once
#include "core.h"
#include <optional>
#include <string>

namespace fairyfly::startup {

inline Result observation_required(int connection) {
    auto result = Result::fail("SESSION_PREPARED",
        "SAP is ready in a newly prepared session. The requested action has not run.",
        json::array({"Read the current SAP screen, then retry the intended action using the observed controls."}));
    result.error["connection_open"] = true;
    result.error["connection_file_id"] = connection;
    result.error["original_operation_run"] = false;
    return result;
}

// Startup is independent of business-write approval. A gateway request must
// carry an explicit grant; older gateways therefore cannot enable startup.
struct Policy {
    bool local_enabled = false;
    bool link_request = false;
    bool gateway_allowed = false;
    std::string default_connection;
};

// Called only when a suitable session could not be reused, before any process
// launch or login. Existing sessions never require startup permission.
inline std::optional<Result> check(const Policy& policy) {
    if (policy.link_request && !policy.gateway_allowed)
        return Result::fail("SAP_AUTOSTART_ADMIN_DISABLED",
            "Automatic SAP startup is not permitted by the gateway.",
            json::array({"Ask the person at the desktop to start SAP and log on, then retry the original task.",
                         "To let fairyfly start SAP itself, an administrator of the organisation allows automatic SAP "
                         "startup in the fairyfly web app (an older gateway must be updated first)."}));
    if (!policy.local_enabled)
        return Result::fail("SAP_AUTOSTART_DISABLED",
            "Automatic SAP startup was switched off on this computer.",
            json::array({"Ask the person at the desktop to start SAP and log on, then retry the original task.",
                         "Or they tick 'Allow automatic SAP startup' in the fairyfly tray again "
                         "(headless: run fairyfly without --no-sap-startup)."}));
    if (policy.default_connection.find_first_not_of(" \t\r\n") == std::string::npos)
        return Result::fail("SAP_AUTOSTART_DEFAULT_MISSING",
            "No local default SAP connection is configured.",
            json::array({"Ask the person at the desktop to choose the SAP system in the fairyfly window that asks for it "
                         "(fairyfly tray), or to run 'fairyfly session default NAME' with their SAP Logon entry name; "
                         "then retry the original task.",
                         "Or they start SAP and log on themselves."}));
    return std::nullopt;
}

} // namespace fairyfly::startup
