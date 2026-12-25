// `fairyfly doctor`: what each check concludes from what was probed (doctor_checks.h). The Win32 probes only read
// the desktop, the process list and the registry; every decision is here and testable without them.
#include <catch2/catch_test_macros.hpp>

#include "include/doctor_checks.h"

using namespace fairyfly::cli::doctor;
using nlohmann::json;

TEST_CASE("doctor: the interactive desktop passes, any other warns", "[doctor]") {
    CHECK(judge_desktop("WinSta0", "Default").status == "pass");
    CHECK(judge_desktop("winsta0", "default").status == "pass");  // case does not matter
    const Check service = judge_desktop("Service-0x0-3e7$", "Default");
    CHECK(service.status == "warn");
    CHECK(service.message.find("Service-0x0-3e7$\\Default") != std::string::npos);
    CHECK_FALSE(service.remediation.empty());
}

TEST_CASE("doctor: SAP GUI processes", "[doctor]") {
    ProcessScan both;
    both.logon = both.gui = true;
    both.matched = 2;
    both.toolhelp_count = 120;
    const Check found = judge_processes(both);
    CHECK(found.status == "pass");
    CHECK(found.message.find("saplogon.exe and sapgui.exe") != std::string::npos);
    CHECK(found.details.find("PSAPI not run") != std::string::npos);

    ProcessScan pad;
    pad.pad = true;
    pad.matched = 1;
    pad.fallback_attempted = true;
    pad.fallback_count = 80;
    CHECK(judge_processes(pad).message.find("saplgpad.exe") != std::string::npos);
    CHECK(judge_processes(pad).details.find("PSAPI saw 80 entries") != std::string::npos);

    ProcessScan none;
    none.toolhelp_count = 3;
    none.toolhelp_error = 5;
    CHECK(judge_processes(none).status == "warn");
    CHECK(judge_processes(none).details.find("error 5") != std::string::npos);
}

TEST_CASE("doctor: SAP GUI client security settings", "[doctor]") {
    ClientSecurity defaults;  // no key: SAP GUI's defaults, scripting on and both script warnings on
    CHECK(judge_client_security(defaults).status == "warn");
    CHECK(judge_client_security(defaults).remediation.find("fairyfly tray offers") != std::string::npos);

    ClientSecurity disabled;
    disabled.key_found = true;
    disabled.user_scripting = 0;
    CHECK(judge_client_security(disabled).status == "fail");

    ClientSecurity warnings;
    warnings.key_found = true;
    warnings.user_scripting = 1;
    warnings.warn_on_attach = 1;
    const Check w = judge_client_security(warnings);
    CHECK(w.status == "warn");
    CHECK(w.details == "WarnOnAttach=1, WarnOnConnection=1 (missing values: SAP's default 1)");

    ClientSecurity optimal;
    optimal.key_found = true;
    optimal.user_scripting = 1;
    optimal.warn_on_attach = 0;
    optimal.warn_on_connection = 0;
    CHECK(judge_client_security(optimal).status == "pass");
}

TEST_CASE("doctor: sessions, from the application info", "[doctor]") {
    CHECK(judge_sessions(json{{"error", "RPC failed"}}).status == "fail");
    CHECK(judge_sessions(json{{"backend_scripting_disabled", true}, {"total_connections", 1}, {"total_sessions", 0}}).status == "fail");
    CHECK(judge_sessions(json{{"total_connections", 0}}).status == "warn");
    CHECK(judge_sessions(json{{"total_connections", 2}, {"total_sessions", 1}, {"connection_enumeration_errors", 1}}).message
              .find("connections could not be inspected") != std::string::npos);
    CHECK(judge_sessions(json{{"total_connections", 2}, {"total_sessions", 1}, {"session_enumeration_errors", 2}}).status == "warn");
    CHECK(judge_sessions(json{{"total_connections", 2}, {"total_sessions", 1}, {"backend_scripting_disabled", true}}).status == "warn");
    CHECK(judge_sessions(json{{"total_connections", 1}, {"total_sessions", 0}}).status == "warn");
    const Check ok = judge_sessions(json{{"total_connections", 1}, {"total_sessions", 2}});
    CHECK(ok.status == "pass");
    CHECK(ok.message.find("1 connections, 2 sessions") != std::string::npos);
    // an exception while asking: "disabled" in it means the backend switched scripting off
    CHECK(judge_sessions_error("Scripting is disabled").status == "fail");
    CHECK(judge_sessions_error("timeout").status == "warn");
}

TEST_CASE("doctor: overall health and the JSON of a check", "[doctor]") {
    CHECK(overall_health({{"a", "pass", "x"}, {"b", "info", "y"}}) == "ok");
    CHECK(overall_health({{"a", "pass", "x"}, {"b", "warn", "y"}}) == "warning");
    CHECK(overall_health({{"a", "warn", "x"}, {"b", "fail", "y"}}) == "error");
    const json j = to_json(Check{"com_engine", "pass", "fine"});
    CHECK(j == json{{"name", "com_engine"}, {"status", "pass"}, {"message", "fine"}});  // no empty details/remediation
    CHECK(judge_engine(true).status == "pass");
    CHECK(judge_engine(false).status == "fail");
}

TEST_CASE("doctor: approval notifications name their AUMID; a Store build outside its package has none", "[doctor][toast]") {
    using fairyfly::packaging::Package;
    const auto msi = judge_notifications(Package::Msi, "DataZoo.fairyfly");
    CHECK(msi.name == "approval_notifications");
    CHECK(msi.status == "pass");
    CHECK(msi.message == "Approval notifications as DataZoo.fairyfly");
    CHECK(msi.details.find("HKCU") != std::string::npos);
    const auto msix = judge_notifications(Package::Msix, "DataZoo.fairyfly_73q587949tsjt!Tray");
    CHECK(msix.status == "pass");
    CHECK(msix.message == "Approval notifications as DataZoo.fairyfly_73q587949tsjt!Tray");
    CHECK(msix.details.find("manifest") != std::string::npos);
    const auto none = judge_notifications(Package::Msix, "");
    CHECK(none.status == "warn");
    CHECK(none.message.find("package identity") != std::string::npos);
    CHECK_FALSE(none.remediation.empty());
}

TEST_CASE("doctor: SAP GUI's native dialogs", "[doctor][dialogs]") {
    using fairyfly::sap::DialogFacts;
    auto dialog = [](const std::string& title, const std::string& text, int left = 10) {
        DialogFacts d;
        d.title = title;
        d.text = text;
        d.left = left;
        return d;
    };
    CHECK(judge_sap_gui_dialogs({}).status == "pass");

    const Check broken = judge_sap_gui_dialogs({dialog("SAP GUI for Windows", "Connection to partner 'a4h:3200' broken")});
    CHECK(broken.status == "warn");
    CHECK(broken.code == "SAP_CONNECTION_BROKEN");
    CHECK(broken.details.find("Connection to partner") != std::string::npos);
    CHECK_FALSE(broken.remediation.empty());

    // SAP's own popups are #32770 windows too: other dialogs are reported, never a warning
    const Check other = judge_sap_gui_dialogs({dialog("Information", "Document saved")});
    CHECK(other.status == "info");
    CHECK(other.message.find("1") != std::string::npos);

    // parked off-screen
    CHECK(judge_sap_gui_dialogs({dialog("SAP GUI", "Connection to partner broken", -32000)}).status == "pass");
    // crew review of #174 (F8): SAP GUI's system error box of any system, whatever its error text
    const Check sysbox = judge_sap_gui_dialogs({dialog("SAP GUI for Windows 800",
                                                       "A4H: something unexpected\nDo you want to see the detailed error description?")});
    CHECK(sysbox.status == "warn");
    CHECK(sysbox.code == "SAP_CONNECTION_BROKEN");
}

TEST_CASE("doctor: a session the listing marks broken is no verified session", "[doctor]") {
    json info = {{"total_connections", 1}, {"total_sessions", 1},
                 {"connections", json::array({{{"description", "A4H"},
                                               {"sessions", json::array({{{"id", "/app/con[0]/ses[0]"}, {"connection_broken", true},
                                                                          {"blocked_by", {{"code", "SAP_CONNECTION_BROKEN"},
                                                                                          {"dialog", "SAP GUI for Windows 800"}}}}})}}})}};
    const Check c = judge_sessions(info);
    CHECK(c.status == "warn");
    CHECK(c.code == "SAP_CONNECTION_BROKEN");
    CHECK(c.details.find("/app/con[0]/ses[0]") != std::string::npos);
    CHECK(c.details.find("SAP GUI for Windows 800") != std::string::npos);
}
