// Pure SAP GUI decisions around an action: native dialogs, modal popups, hidden toolbar buttons, the main screen
// under a popup (src/gui_rules.cpp).
#include <catch2/catch_test_macros.hpp>
#include <string>
#include <vector>
#include "include/gui_rules.h"

using namespace fairyfly::sap;

namespace {
/// A dialog owned by one of this session's windows (`owned` false: no owner, or SAP Logon's).
DialogFacts dialog(const std::string& title, const std::string& text, int left = 100, bool owned = true) {
    DialogFacts d;
    d.title = title;
    d.text = text;
    d.left = left;
    d.owned_by_this_session = owned;
    return d;
}
} // namespace

TEST_CASE("connection host from an SAP Logon connection string", "[gui_rules][dialogs]") {
    CHECK(connection_host_from_string("/H/sap01.example.com/S/3200") == "sap01.example.com");
    CHECK(connection_host_from_string("/H/10.0.0.5/S/3200") == "10.0.0.5");
    CHECK(connection_host_from_string("/H/router.example.com/S/3299/H/sap01/S/3200") == "sap01");
    CHECK(connection_host_from_string("/M/msgsrv.example.com/S/3600/G/PUBLIC") == "msgsrv.example.com");
    CHECK(connection_host_from_string("conn=/H/a4h/S/3200&clnt=001") == "a4h");
    CHECK(connection_host_from_string("/h/lower/s/3200") == "lower");
    CHECK(connection_host_from_string("") == "");
    CHECK(connection_host_from_string("A4H") == "");
}

TEST_CASE("broken-connection texts in English and German", "[gui_rules][dialogs]") {
    CHECK(is_connection_broken_text("Connection to partner '10.0.0.5:sapdp00' broken", ""));
    CHECK(is_connection_broken_text("connection to partner broken", ""));
    CHECK(is_connection_broken_text("Verbindung zum Partner '10.0.0.5:sapdp00' abgebrochen", ""));
    CHECK(is_connection_broken_text("Verbindung zum Partner unterbrochen", ""));
    CHECK(is_connection_broken_text("Partner not reached (host a4h, service 3200)", ""));
    CHECK(is_connection_broken_text("Partner nicht erreicht", ""));
    CHECK(is_connection_broken_text("WSAECONNRESET: Connection reset by peer", ""));
    CHECK(is_connection_broken_text("Some error talking to a4h.example.com", "a4h.example.com"));
    CHECK(is_connection_broken_text("SOME ERROR TALKING TO A4H.EXAMPLE.COM", "a4h.example.com"));
    CHECK_FALSE(is_connection_broken_text("Do you want to save the document?", "a4h"));
    CHECK_FALSE(is_connection_broken_text("Connection established", ""));
    CHECK_FALSE(is_connection_broken_text("", "a4h"));
    CHECK_FALSE(is_connection_broken_text("A script is trying to attach", ""));
    CHECK_FALSE(is_connection_broken_text("Error with host a4h", ""));   // no host given: no host match
}

TEST_CASE("native dialogs of a session", "[gui_rules][dialogs]") {
    const std::vector<std::string> own = {"SAP Easy Access", "Information"};

    SECTION("nothing open") {
        CHECK(classify_native_dialogs({}, own, "a4h").verdict == DialogVerdict::None);
    }
    SECTION("a broken connection") {
        const auto f = classify_native_dialogs({dialog("SAP GUI for Windows 800", "Connection to partner 'a4h:sapdp00' broken")},
                                               own, "a4h");
        CHECK(f.verdict == DialogVerdict::ConnectionBroken);
        CHECK(f.title == "SAP GUI for Windows 800");
        CHECK(f.text.find("broken") != std::string::npos);
    }
    SECTION("another dialog blocks") {
        const auto f = classify_native_dialogs({dialog("SAP GUI for Windows", "Unexpected error in the GUI")}, own, "a4h");
        CHECK(f.verdict == DialogVerdict::Blocking);
        CHECK(f.title == "SAP GUI for Windows");
    }
    SECTION("SAP GUI Security asking whether a script may attach is the security prompt") {
        const auto f = classify_native_dialogs({dialog("SAP GUI Security", "A script is trying to attach")}, own, "a4h");
        CHECK(f.verdict == DialogVerdict::SecurityPrompt);
        CHECK(classify_native_dialogs({dialog("Error", "x"), dialog("SAP GUI Security", "attach?")}, own, "")
                  .verdict == DialogVerdict::SecurityPrompt);
    }
    SECTION("the SAP Logon window and dialogs of other sessions are ignored") {
        CHECK(classify_native_dialogs({dialog("SAP Logon 800", "")}, own, "").verdict == DialogVerdict::None);
        auto other = dialog("SAP GUI for Windows", "Connection to partner broken");
        other.owned_by_other_session = true;
        CHECK(classify_native_dialogs({other}, own, "").verdict == DialogVerdict::None);
    }
    SECTION("a broken connection wins over another dialog") {
        const auto f = classify_native_dialogs({dialog("SAP GUI Security", "attach?"),
                                                dialog("SAP GUI for Windows", "Verbindung zum Partner abgebrochen")},
                                               own, "a4h");
        CHECK(f.verdict == DialogVerdict::ConnectionBroken);
    }
    SECTION("off-screen dialogs are ignored") {
        CHECK(classify_native_dialogs({dialog("SAP GUI", "Connection to partner broken", -4000)}, own, "")
                  .verdict == DialogVerdict::None);
        CHECK(classify_native_dialogs({dialog("SAP GUI", "Connection to partner broken", -32000)}, own, "")
                  .verdict == DialogVerdict::None);
        CHECK(classify_native_dialogs({dialog("SAP GUI", "Connection to partner broken", -3999)}, own, "")
                  .verdict == DialogVerdict::ConnectionBroken);
    }
    SECTION("SAP's own popups are #32770 windows too: titles of the session's windows are ignored") {
        CHECK(classify_native_dialogs({dialog("Information", "Document saved")}, own, "a4h").verdict ==
              DialogVerdict::None);
        CHECK(classify_native_dialogs({dialog("information", "x")}, own, "a4h").verdict == DialogVerdict::None);
        CHECK(classify_native_dialogs({dialog("Information", "Connection to partner broken")}, own, "a4h")
                  .verdict == DialogVerdict::None);
    }
    SECTION("an untitled dialog without text still blocks") {
        CHECK(classify_native_dialogs({dialog("", "")}, own, "").verdict == DialogVerdict::Blocking);
    }
}

TEST_CASE("dialogs this session does not own block it only when they concern it", "[gui_rules][dialogs]") {
    const std::vector<std::string> own = {"SAP Easy Access"};
    // SAP Logon's Options box, another connection's error: a healthy session goes on
    CHECK(classify_native_dialogs({dialog("Options", "Settings", 100, false)}, own, "a4h").verdict == DialogVerdict::None);
    CHECK(classify_native_dialogs({dialog("SAP GUI for Windows", "Connection to partner 'prd:sapdp00' broken", 100, false)},
                                  own, "a4h").verdict == DialogVerdict::None);
    // ... unless it names this connection's host, or it is the process-wide security prompt
    CHECK(classify_native_dialogs({dialog("SAP GUI for Windows", "Connection to partner 'a4h:sapdp00' broken", 100, false)},
                                  own, "a4h").verdict == DialogVerdict::ConnectionBroken);
    CHECK(classify_native_dialogs({dialog("SAP GUI Security", "A script is trying to attach", 100, false)}, own, "a4h")
              .verdict == DialogVerdict::SecurityPrompt);
}

TEST_CASE("SAP's auto logout box ends the connection too", "[gui_rules][dialogs]") {
    CHECK(is_connection_broken_text("A4H: auto logout (maximum user idle time exceeded)\nReconnect to system if required", ""));
    CHECK(is_connection_broken_text("A4H: Automatische Abmeldung (maximale Benutzer-Leerlaufzeit überschritten)", ""));
    CHECK_FALSE(is_connection_broken_text("Log off from the system?", ""));
}

TEST_CASE("an unowned SAP GUI box that names the session's system concerns it", "[gui_rules][dialogs]") {
    // seen live: SAP GUI 8.00 shows the box without an owner window and names the system ID, not the host
    const std::vector<std::string> own = {"SAP Demo Company: Pumpenwerk Neckar AG (simulated data)"};
    const auto idle = dialog("SAP GUI for Windows 800",
                             "A4H: auto logout (maximum user idle time exceeded)\nReconnect to system if required\n"
                             "Do you want to see the detailed error description?",
                             1097, false);
    SECTION("the box names the system: the connection is gone") {
        const auto f = classify_native_dialogs({idle}, own, "bigfox", "A4H");
        CHECK(f.verdict == DialogVerdict::ConnectionBroken);
        CHECK(f.title == "SAP GUI for Windows 800");
        CHECK(classify_native_dialogs({idle}, own, "bigfox", "a4h").verdict == DialogVerdict::ConnectionBroken);
    }
    SECTION("another system's box, or no system known: not this session's") {
        CHECK(classify_native_dialogs({idle}, own, "bigfox", "PRD").verdict == DialogVerdict::None);
        CHECK(classify_native_dialogs({idle}, own, "bigfox", "").verdict == DialogVerdict::None);
        CHECK(classify_native_dialogs({idle}, own, "bigfox").verdict == DialogVerdict::None);
    }
    SECTION("the system ID counts only as the box's 'SID:' prefix, not anywhere in the text") {
        auto elsewhere = dialog("SAP GUI for Windows", "Connection to partner broken (logon to A4H failed)", 100, false);
        CHECK(classify_native_dialogs({elsewhere}, own, "bigfox", "A4H").verdict == DialogVerdict::None);
        auto prefix_of_other = dialog("SAP GUI for Windows", "A4HX: auto logout (maximum user idle time exceeded)", 100, false);
        CHECK(classify_native_dialogs({prefix_of_other}, own, "bigfox", "A4H").verdict == DialogVerdict::None);
    }
    SECTION("any SAP GUI system error box of the session's system ends it (seen live after an instance restart)") {
        auto shutdown = dialog("SAP GUI for Windows 800",
                               "A4H: application server shutdown\nApplication server shut down; try another application server\n"
                               "Do you want to see the detailed error description?",
                               1077, false);
        CHECK(classify_native_dialogs({shutdown}, own, "bigfox", "A4H").verdict == DialogVerdict::ConnectionBroken);
        auto german = dialog("SAP GUI für Windows 800",
                             "A4H: Anwendungsserver heruntergefahren\nMöchten Sie die ausführliche Fehlerbeschreibung sehen?", 1077, false);
        CHECK(classify_native_dialogs({german}, own, "bigfox", "A4H").verdict == DialogVerdict::ConnectionBroken);
        // owned by the session's own window, the same box
        auto owned = shutdown;
        owned.owned_by_this_session = true;
        CHECK(classify_native_dialogs({owned}, own, "bigfox", "A4H").verdict == DialogVerdict::ConnectionBroken);
        // another system's error box is not this session's
        CHECK(classify_native_dialogs({shutdown}, own, "bigfox", "PRD").verdict == DialogVerdict::None);
    }
    SECTION("a box of another session's window stays that session's") {
        auto other = idle;
        other.owned_by_other_session = true;
        CHECK(classify_native_dialogs({other}, own, "bigfox", "A4H").verdict == DialogVerdict::None);
    }
}

TEST_CASE("target window of an element id or window argument", "[gui_rules][popup]") {
    CHECK(target_window_index("wnd[0]/usr/btnX") == 0);
    CHECK(target_window_index("/app/con[0]/ses[1]/wnd[2]/usr/btnX") == 2);
    CHECK(target_window_index("wnd[1]") == 1);
    CHECK(target_window_index("@active/usr/btnX") == kActiveWindow);
    CHECK(target_window_index("@active") == kActiveWindow);
    CHECK(target_window_index("") == kActiveWindow);
    CHECK(target_window_index("usr/btnX") == -1);
    CHECK(target_window_index("wnd[x]/usr") == -1);
    CHECK(target_window_index("wnd[12]/usr") == 12);
}

TEST_CASE("actions below an open modal popup are refused", "[gui_rules][popup]") {
    SECTION("no popup") {
        CHECK_FALSE(popup_block_reason(0, "GuiMainWindow", 0).has_value());
        CHECK_FALSE(popup_block_reason(0, "GuiMainWindow", kActiveWindow).has_value());
    }
    SECTION("a popup open") {
        CHECK(popup_block_reason(1, "GuiModalWindow", 0).has_value());
        CHECK(popup_block_reason(2, "GuiModalWindow", 1).has_value());
        CHECK(popup_block_reason(2, "GuiModalWindow", 0).has_value());
        CHECK_FALSE(popup_block_reason(1, "GuiModalWindow", 1).has_value());
        CHECK_FALSE(popup_block_reason(1, "GuiModalWindow", kActiveWindow).has_value());
        CHECK_FALSE(popup_block_reason(1, "GuiModalWindow", -1).has_value());   // relative ids resolve to active
        CHECK_FALSE(popup_block_reason(1, "GuiModalWindow", 2).has_value());    // not below: SAP says not found
    }
    SECTION("an amodal window does not block") {
        CHECK_FALSE(popup_block_reason(1, "GuiMainWindow", 0).has_value());
        CHECK_FALSE(popup_block_reason(1, "GuiFrameWindow", 0).has_value());
    }
    SECTION("an unknown active type counts as modal") {
        CHECK(popup_block_reason(1, "", 0).has_value());
    }
    SECTION("the reason names both windows") {
        const auto reason = popup_block_reason(1, "GuiModalWindow", 0);
        REQUIRE(reason.has_value());
        CHECK(reason->find("wnd[1]") != std::string::npos);
        CHECK(reason->find("wnd[0]") != std::string::npos);
    }
}

TEST_CASE("toolbar buttons hidden behind More", "[gui_rules][toolbar]") {
    SECTION("toolbars with a More button") {
        const std::vector<std::string> ids = {"/app/con[0]/ses[0]/wnd[0]/tbar[1]/btn[8]",
                                              "/app/con[0]/ses[0]/wnd[0]/tbar[1]/btnvhmore",
                                              "/app/con[0]/ses[0]/wnd[0]/tbar[0]/btn[3]"};
        CHECK(toolbars_with_more_button(ids) == std::vector<std::string>{"/app/con[0]/ses[0]/wnd[0]/tbar[1]"});
        CHECK(toolbars_with_more_button({"wnd[0]/tbar[1]/BTNVHMORE"}) == std::vector<std::string>{"wnd[0]/tbar[1]"});
        CHECK(toolbars_with_more_button({"wnd[0]/tbar[1]/btn[8]"}).empty());
        CHECK(toolbars_with_more_button({}).empty());
        CHECK(toolbars_with_more_button({"wnd[0]/tbar[1]/btnvhmore", "wnd[0]/tbar[1]/btnvhmore"}).size() == 1);
    }
    SECTION("hidden buttons are the probed ones the read did not list") {
        const std::vector<std::string> listed = {"wnd[0]/tbar[1]/btn[8]", "wnd[0]/tbar[1]/btn[5]"};
        const std::vector<std::string> probed = {"wnd[0]/tbar[1]/btn[25]", "wnd[0]/tbar[1]/btn[5]",
                                                 "wnd[0]/tbar[1]/btn[8]", "wnd[0]/tbar[1]/btn[17]",
                                                 "wnd[0]/tbar[1]/btn[17]"};
        CHECK(hidden_toolbar_buttons(listed, probed) ==
              std::vector<std::string>{"wnd[0]/tbar[1]/btn[17]", "wnd[0]/tbar[1]/btn[25]"});
        CHECK(hidden_toolbar_buttons(probed, probed).empty());
        CHECK(hidden_toolbar_buttons({}, {}).empty());
    }
    SECTION("listed ids match case-insensitively and with or without the session prefix") {
        CHECK(hidden_toolbar_buttons({"/app/con[0]/ses[0]/wnd[0]/tbar[1]/btn[8]"}, {"wnd[0]/tbar[1]/btn[8]"}).empty());
        CHECK(hidden_toolbar_buttons({"WND[0]/TBAR[1]/BTN[8]"}, {"wnd[0]/tbar[1]/btn[8]"}).empty());
    }
}

TEST_CASE("the main screen under a popup", "[gui_rules][main_screen]") {
    MainScreenMemory memory;
    MainScreenFacts va01;
    va01.transaction = "VA01";
    va01.program = "SAPMV45A";
    va01.screen_number = "101";
    va01.title = "Create Sales Order: Initial Screen";
    va01.usr_child_count = 2;   // one Count read: listing the ids costs two calls per child (classic lists: hundreds)
    memory.remember("ses0", va01);

    SECTION("same screen under the popup: remembered facts") {
        const auto got = memory.recall("ses0", "VA01", "Create Sales Order: Initial Screen", 2);
        REQUIRE(got.has_value());
        CHECK(got->program == "SAPMV45A");
        CHECK(got->screen_number == "101");
    }
    SECTION("another transaction, title or number of usr children: stale") {
        CHECK_FALSE(memory.recall("ses0", "VA02", "Create Sales Order: Initial Screen", va01.usr_child_count).has_value());
        CHECK_FALSE(memory.recall("ses0", "VA01", "Create Sales Order: Overview", va01.usr_child_count).has_value());
        CHECK_FALSE(memory.recall("ses0", "VA01", va01.title, 1).has_value());
    }
    SECTION("an unknown count never matches") {
        CHECK_FALSE(memory.recall("ses0", "VA01", va01.title, -1).has_value());
        MainScreenMemory unknown;
        va01.usr_child_count = -1;
        unknown.remember("ses0", va01);
        CHECK_FALSE(unknown.recall("ses0", "VA01", va01.title, -1).has_value());
    }
    SECTION("a stale entry is dropped") {
        CHECK_FALSE(memory.recall("ses0", "VA02", va01.title, va01.usr_child_count).has_value());
        CHECK_FALSE(memory.recall("ses0", "VA01", va01.title, va01.usr_child_count).has_value());
    }
    SECTION("per session") {
        CHECK_FALSE(memory.recall("ses1", "VA01", va01.title, va01.usr_child_count).has_value());
    }
    SECTION("forget and remember again") {
        memory.forget("ses0");
        CHECK_FALSE(memory.recall("ses0", "VA01", va01.title, va01.usr_child_count).has_value());
        va01.program = "SAPMV45B";
        memory.remember("ses0", va01);
        const auto got = memory.recall("ses0", "VA01", va01.title, va01.usr_child_count);
        REQUIRE(got.has_value());
        CHECK(got->program == "SAPMV45B");
    }
    SECTION("the process-wide instance is one object") {
        CHECK(&MainScreenMemory::instance() == &MainScreenMemory::instance());
    }
}

// ---------------------------------------------------------------------------------------------------------------
// Rendering (needs the markdown formatter)
// ---------------------------------------------------------------------------------------------------------------
// Crew review 2026-12-23 (F1, F2): an unreadable active window made "" and "@active" targets skip the popup check.
TEST_CASE("popup check: an active window that cannot be read is unknown for every target", "[gui_rules][popup]") {
    CHECK(popup_state_unknown_reason(std::nullopt).has_value());   // SAP GUI reported none
    CHECK(popup_state_unknown_reason(-1).has_value());             // its id could not be read
    CHECK_FALSE(popup_state_unknown_reason(0).has_value());
    CHECK_FALSE(popup_state_unknown_reason(2).has_value());
}

#include "include/formatters/screen_markdown_formatter.h"

TEST_CASE("markdown names the screen under a popup and the buttons behind More", "[gui_rules][markdown]") {
    nlohmann::json data = {{"title", "Information"},
                           {"transaction", "VA01"},
                           {"screen_id", "/app/con[0]/ses[0]/wnd[1]"},
                           {"main_screen", {{"transaction", "VA01"}, {"program", "SAPMV45A"},
                                            {"screen_number", "101"}, {"title", "Create Sales Order: Initial Screen"}}},
                           {"hidden_toolbar_buttons", nlohmann::json::array(
                               {{{"id", "/app/con[0]/ses[0]/wnd[0]/tbar[1]/btn[5]"}, {"type", "GuiButton"},
                                 {"text", "Select All"}, {"tooltip", "Select All (F5)"}, {"behind_more", true}}})},
                           {"hierarchy", nlohmann::json::object()}};
    const auto md = fairyfly::cli::ScreenMarkdownFormatter::format(data);
    CHECK(md.find("**Popup over:** `VA01` SAPMV45A/101 Create Sales Order: Initial Screen") != std::string::npos);
    CHECK(md.find("**Buttons behind More:**") != std::string::npos);
    CHECK(md.find("`/app/con[0]/ses[0]/wnd[0]/tbar[1]/btn[5]` Select All") != std::string::npos);

    data.erase("main_screen");
    data.erase("hidden_toolbar_buttons");
    const auto plain = fairyfly::cli::ScreenMarkdownFormatter::format(data);
    CHECK(plain.find("Popup over") == std::string::npos);
    CHECK(plain.find("behind More") == std::string::npos);
}

// crew review of #174 (F1): an unowned box that only names the system cannot tell which of several connections to that
// system it belongs to; it must not block (or mark broken) a healthy connection next to the one that ended
TEST_CASE("an unowned system box is the session's only when one connection to that system is open", "[gui_rules][dialogs]") {
    const std::vector<std::string> own = {"SAP Easy Access"};
    const auto idle = dialog("SAP GUI for Windows 800",
                             "A4H: auto logout (maximum user idle time exceeded)\nDo you want to see the detailed error description?",
                             1097, false);
    const auto f = classify_native_dialogs({idle}, own, "bigfox", "A4H");
    REQUIRE(f.verdict == DialogVerdict::ConnectionBroken);
    CHECK(f.by_system_only);
    SECTION("one connection to A4H: it is that one") {
        CHECK(attribute_to_connection(f, 1).verdict == DialogVerdict::ConnectionBroken);
    }
    SECTION("two connections to A4H (clients 001 and 100): unknown which, so neither is blocked") {
        CHECK(attribute_to_connection(f, 2).verdict == DialogVerdict::None);
        CHECK(attribute_to_connection(f, 3).verdict == DialogVerdict::None);
    }
    SECTION("owned by the session's window, or naming its host: attributed whatever else is open") {
        auto owned = idle;
        owned.owned_by_this_session = true;
        const auto fo = classify_native_dialogs({owned}, own, "bigfox", "A4H");
        CHECK_FALSE(fo.by_system_only);
        CHECK(attribute_to_connection(fo, 2).verdict == DialogVerdict::ConnectionBroken);
        auto host = dialog("SAP GUI for Windows", "Connection to partner 'bigfox:3200' broken", 100, false);
        const auto fh = classify_native_dialogs({host}, own, "bigfox", "A4H");
        CHECK_FALSE(fh.by_system_only);
        CHECK(attribute_to_connection(fh, 2).verdict == DialogVerdict::ConnectionBroken);
    }
    SECTION("other verdicts pass unchanged") {
        DialogFinding blocking{DialogVerdict::Blocking, "Information", "x"};
        CHECK(attribute_to_connection(blocking, 2).verdict == DialogVerdict::Blocking);
    }
}

// seen live 2026-12-25 (SM04 "Log Off User" on the session): SAP GUI's unowned box for an ended ABAP session has no
// "detailed error description" trailer; the session's connection is gone all the same
TEST_CASE("SAP GUI's box for an ABAP session closed by the administrator ends the connection", "[gui_rules][dialogs]") {
    const std::vector<std::string> own = {"SAP Easy Access  -  User Menu for John Doe"};
    const auto closed = dialog("SAP GUI for Windows 800",
                               "A4H: SAP system message:\n ABAP session was closed by the system administrator "
                               "(location vhcala4hci_A4H_00-W18)",
                               1115, false);
    const auto f = classify_native_dialogs({closed}, own, "bigfox", "A4H");
    CHECK(f.verdict == DialogVerdict::ConnectionBroken);
    CHECK(f.by_system_only);
    CHECK(attribute_to_connection(f, 1).verdict == DialogVerdict::ConnectionBroken);
    CHECK(attribute_to_connection(f, 2).verdict == DialogVerdict::None);   // two connections to A4H: which one is unknown
    CHECK(classify_native_dialogs({closed}, own, "bigfox", "PRD").verdict == DialogVerdict::None);
    // an ordinary system message (no session ended) is no broken connection
    const auto note = dialog("SAP GUI for Windows 800", "A4H: SAP system message:\n System maintenance tonight at 22:00", 1115, false);
    CHECK(classify_native_dialogs({note}, own, "bigfox", "A4H").verdict == DialogVerdict::None);
}

// the box's text in an error message: its first line, and the next one when the first only introduces it
TEST_CASE("a dialog's headline: the first line, continued when it ends with a colon", "[gui_rules][dialogs]") {
    CHECK(dialog_headline("A4H: auto logout (maximum user idle time exceeded)\nReconnect to system if required") ==
          "A4H: auto logout (maximum user idle time exceeded)");
    CHECK(dialog_headline("A4H: SAP system message:\n ABAP session was closed by the system administrator (location x)") ==
          "A4H: SAP system message: ABAP session was closed by the system administrator (location x)");
    CHECK(dialog_headline("\n\n  Document saved  ") == "Document saved");
    CHECK(dialog_headline("") == "");
    CHECK(dialog_headline(std::string(300, 'x')).size() == 203);   // 200 bytes and "..."
}
