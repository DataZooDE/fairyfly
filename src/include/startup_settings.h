#pragma once
#include "session_startup.h"
#include "tray/tray.h"

namespace fairyfly::startup {
/// The tray setting "Allow automatic SAP startup": on unless explicitly "0" (on by default since 2026.12).
bool sap_startup_enabled(const std::optional<std::string>& saved);
Policy read_local(tray::TraySettings& settings, bool tray_mode, bool cli_enabled);
Policy read_local(bool tray_mode, bool cli_enabled);
Result configure_default(tray::TraySettings& settings, const std::string& connection);
} // namespace fairyfly::startup
