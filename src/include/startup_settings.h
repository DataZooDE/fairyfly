#pragma once
#include "session_startup.h"
#include "tray/tray.h"

namespace fairyfly::startup {
/// The tray setting "Allow automatic SAP startup" (on by default since 2026.12): on when absent or "1"; "0", any other
/// value and an unreadable setting are off (fail closed).
bool sap_startup_enabled(const tray::SettingRead& saved);
Policy read_local(tray::TraySettings& settings, bool tray_mode, bool cli_enabled);
Policy read_local(bool tray_mode, bool cli_enabled);
Result configure_default(tray::TraySettings& settings, const std::string& connection);
} // namespace fairyfly::startup
