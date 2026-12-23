// The strict (fail-closed) read-only guard: an action runs only when it is proven safe (2026-12-17).
#include <catch2/catch_test_macros.hpp>
#include <algorithm>
#include <string>
#include <vector>
#include "include/read_only_guard.h"

using fairyfly::sap::GuardContext;
using fairyfly::sap::GuardLanguage;
using fairyfly::sap::GuardMode;
using fairyfly::sap::guard_language_from_sap;
using fairyfly::sap::is_display_title;
using fairyfly::sap::is_selection_screen;
using fairyfly::sap::matched_read_only_rule;
using fairyfly::sap::parse_guard_mode;
using fairyfly::sap::read_only_doubleclick_rule;
using fairyfly::sap::read_only_menu_path_rule;
using fairyfly::sap::read_only_vkey_rule;

namespace {
GuardContext ctx(GuardLanguage lang, bool selection = false, bool display = false,
                 GuardMode mode = GuardMode::Strict) {
    GuardContext c;
    c.language = lang;
    c.selection_screen = selection;
    c.display_screen = display;
    c.mode = mode;
    return c;
}
const GuardContext kEn = ctx(GuardLanguage::English);
const GuardContext kDe = ctx(GuardLanguage::German);
const GuardContext kUnknown = ctx(GuardLanguage::Unknown);
const GuardContext kLegacy = ctx(GuardLanguage::Unknown, false, false, GuardMode::Legacy);

const char* kMainBtn = "/app/con[0]/ses[0]/wnd[0]/usr/btnBUTTON";
const char* kPopupBtn = "/app/con[0]/ses[0]/wnd[1]/usr/btnBUTTON_1";

std::string button(const std::string& text, const GuardContext& c, const std::string& tooltip = "",
                   const std::string& id = kMainBtn) {
    return matched_read_only_rule("GuiButton", text, tooltip, id, c);
}
bool allowed(const std::string& text, const GuardContext& c, const std::string& tooltip = "",
             const std::string& id = kMainBtn) {
    return button(text, c, tooltip, id).empty();
}
std::string toolbar(int n, const GuardContext& c, int bar = 1) {
    return matched_read_only_rule("GuiButton", "", "",
                                  "/app/con[0]/ses[0]/wnd[0]/tbar[" + std::to_string(bar) + "]/btn[" +
                                      std::to_string(n) + "]",
                                  c);
}
} // namespace

TEST_CASE("guard mode and language parsing", "[read_only][strict]") {
    CHECK(parse_guard_mode("strict") == GuardMode::Strict);
    CHECK(parse_guard_mode("LEGACY") == GuardMode::Legacy);
    CHECK(parse_guard_mode("Legacy") == GuardMode::Legacy);
    CHECK_FALSE(parse_guard_mode("off").has_value());
    CHECK_FALSE(parse_guard_mode("").has_value());

    CHECK(guard_language_from_sap("EN") == GuardLanguage::English);
    CHECK(guard_language_from_sap("e") == GuardLanguage::English);
    CHECK(guard_language_from_sap("DE") == GuardLanguage::German);
    CHECK(guard_language_from_sap("D") == GuardLanguage::German);
    CHECK(guard_language_from_sap(" de ") == GuardLanguage::German);
    CHECK(guard_language_from_sap("FR") == GuardLanguage::Unknown);
    CHECK(guard_language_from_sap("") == GuardLanguage::Unknown);
}

TEST_CASE("strict guard refuses buttons nothing proves safe", "[read_only][strict]") {
    SECTION("unknown labels are refused in every language") {
        CHECK(button("Pick", kEn) == "unclassified:pick");
        CHECK(button("Kopf", kDe) == "unclassified:kopf");
        CHECK_FALSE(allowed("Sales order", kEn));
        CHECK_FALSE(allowed("Partner", kDe));
    }
    SECTION("an icon-only button without tooltip is refused") {
        CHECK(button("", kEn) == "unclassified:unlabelled");
    }
    SECTION("an unknown language proves no word safe") {
        CHECK_FALSE(allowed("Display", kUnknown));
        CHECK_FALSE(allowed("Anzeigen", kUnknown));
        CHECK_FALSE(allowed("Refresh", kUnknown));
    }
    SECTION("a word table only counts for its own language") {
        CHECK_FALSE(allowed("Anzeigen", kEn));
        CHECK_FALSE(allowed("Display", kDe));
    }
    SECTION("menu entries and unknown types need proof like buttons") {
        CHECK_FALSE(matched_read_only_rule("GuiMenu", "Kopf", "", "wnd[0]/mbar/menu[0]/menu[3]", kDe).empty());
        CHECK_FALSE(matched_read_only_rule("", "Weird", "", "wnd[0]/usr/xyz", kEn).empty());
        CHECK(matched_read_only_rule("GuiMenu", "Anzeigen", "", "wnd[0]/mbar/menu[0]/menu[1]", kDe).empty());
    }
}

TEST_CASE("strict guard allows safe words of the logon language", "[read_only][strict]") {
    SECTION("English") {
        for (const char* label : {"Display", "Find", "Search", "Refresh", "Details", "Detail", "Overview", "Help",
                                  "Back (F3)", "Next page", "Previous page", "Sort ascending", "Filter",
                                  "Job log", "Job details", "Spool", "Expand all", "Collapse", "Print preview",
                                  "&Display", "Show", "Legend", "Documentation"}) {
            INFO(label);
            CHECK(allowed(label, kEn));
        }
        CHECK(allowed("", kEn, "Display object (Ctrl+F2)"));
    }
    SECTION("German, with umlauts in UTF-8 and their ASCII spelling") {
        for (const char* label : {"Anzeigen", "Suchen", "Finden", "Aktualisieren", "Auffrischen", "Details",
                                  "\xC3\x9C" "bersicht", "Uebersicht", "Zur\xC3\xBC" "ck", "Zurueck", "Hilfe",
                                  "Sortieren", "Filter", "N\xC3\xA4" "chste Seite", "Vorige Seite", "Joblog",
                                  "Spool", "Alle expandieren", "Seitenansicht", "Legende", "Dokumentation",
                                  "&Anzeigen", "Detailanzeige"}) {
            INFO(label);
            CHECK(allowed(label, kDe));
        }
        CHECK(allowed("", kDe, "Objekt anzeigen (Strg+F2)"));
    }
    SECTION("Close, Print, Export and Copy prove nothing") {
        CHECK_FALSE(allowed("Close order", kEn));
        CHECK_FALSE(allowed("Print", kEn));
        CHECK_FALSE(allowed("Export", kEn));
        CHECK_FALSE(allowed("Copy", kEn));
        CHECK_FALSE(allowed("Kopieren", kDe));
    }
}

TEST_CASE("commit words refuse in every language and mode", "[read_only][strict]") {
    SECTION("English commit words") {
        for (const char* w : {"Save", "Delete", "Release", "Stop", "Post", "Activate", "Lock", "Unlock", "Create",
                              "Change", "Approve", "Reject", "Reverse", "Book", "Update", "Submit", "Generate"}) {
            INFO(w);
            CHECK(button(w, kEn).rfind("word:", 0) == 0);
            CHECK(button(w, kUnknown).rfind("word:", 0) == 0);
        }
    }
    SECTION("German commit words, with umlauts") {
        CHECK(button("Sichern", kDe) == "word:sichern");
        CHECK(button("Speichern", kDe) == "word:speichern");
        CHECK(button("Buchen", kDe) == "word:buchen");
        CHECK(button("Verbuchen", kDe) == "word:verbuchen");
        CHECK(button("L\xC3\xB6" "schen", kDe) == "word:loeschen");
        CHECK(button("Loeschen", kDe) == "word:loeschen");
        CHECK(button("Anlegen", kDe) == "word:anlegen");
        CHECK(button("Erfassen", kDe) == "word:erfassen");
        CHECK(button("Freigeben", kDe) == "word:freigeben");
        CHECK(button("Genehmigen", kDe) == "word:genehmigen");
        CHECK(button("\xC3\x84" "ndern", kDe) == "word:aendern");
        CHECK(button("Sperren", kDe) == "word:sperren");
        CHECK(button("Entsperren", kDe) == "word:entsperren");
        CHECK(button("Stornieren", kDe) == "word:stornieren");
        CHECK(button("Aktivieren", kDe) == "word:aktivieren");
        CHECK(button("Ablehnen", kDe) == "word:ablehnen");
        CHECK(button("Sichern", kEn) == "word:sichern");   // commit words do not depend on the language
        CHECK(button("Sichern", kUnknown) == "word:sichern");
    }
    SECTION("a commit word outweighs a safe word in the same label") {
        CHECK(button("Sichern und Anzeigen", kDe) == "word:sichern");
        CHECK(button("Display <-> Change", kEn) == "word:change");
        CHECK(button("Save and display", kEn) == "word:save");
        CHECK(button("Anzeigen", kDe, "Buchen") == "word:buchen");
    }
    SECTION("layout, view and variant changes are not commits") {
        CHECK(button("Change Layout...", kEn).rfind("word:", 0) != 0);
        CHECK(button("Layout \xC3\xA4" "ndern", kDe).rfind("word:", 0) != 0);
        CHECK(button("Ansicht \xC3\xA4" "ndern", kDe).rfind("word:", 0) != 0);
        CHECK(button("Variante \xC3\xA4" "ndern", kDe).rfind("word:", 0) != 0);
    }
    SECTION("whole words only") {
        CHECK(allowed("Posting overview", kEn));
        CHECK(allowed("Buchungs\xC3\xBC" "bersicht", kDe));   // "Buchungsuebersicht" is not "buchen"
        CHECK(allowed("Stopwatch details", kEn));
    }
}

TEST_CASE("Save shortcuts in tooltips refuse", "[read_only][strict]") {
    CHECK(button("", kEn, "Save (Ctrl+S)") == "word:save");
    CHECK(button("", kEn, "Store (Ctrl+S)") == "shortcut:ctrl+s");
    CHECK(button("", kDe, "Ablegen (Strg+S)") == "shortcut:ctrl+s");
    CHECK(button("", kDe, "Ablegen (Strg + S)") == "shortcut:ctrl+s");
    CHECK(button("", kEn, "Keep (F11)") == "shortcut:f11");
    CHECK(button("Anzeigen", kDe, "Anzeigen (Strg+S)") == "shortcut:ctrl+s");
    CHECK(allowed("", kEn, "Search (Ctrl+F)"));
    CHECK(allowed("", kEn, "Details (Ctrl+Shift+F1)"));
}

TEST_CASE("standard toolbar positions and keys are proven safe", "[read_only][strict]") {
    SECTION("system toolbar") {
        CHECK(toolbar(0, kUnknown, 0).empty());    // Enter
        CHECK(toolbar(3, kUnknown, 0).empty());    // Back
        CHECK(toolbar(12, kUnknown, 0).empty());   // Cancel
        CHECK(toolbar(15, kUnknown, 0).empty());   // Exit
        CHECK(toolbar(71, kUnknown, 0).empty());   // Find
        CHECK(toolbar(80, kUnknown, 0).empty());   // First page
        CHECK(toolbar(83, kUnknown, 0).empty());   // Last page
        CHECK(toolbar(11, kUnknown, 0) == "id:tbar[0]/btn[11]");   // Save
        CHECK_FALSE(toolbar(86, kUnknown, 0).empty());
    }
    SECTION("application toolbar positions are function keys") {
        CHECK(toolbar(8, ctx(GuardLanguage::Unknown, true)).empty());   // Execute on a selection screen
        CHECK_FALSE(toolbar(8, kUnknown).empty());                        // ... and nowhere else
        CHECK_FALSE(toolbar(5, kEn).empty());
        CHECK_FALSE(toolbar(17, kEn).empty());
        CHECK_FALSE(toolbar(13, kEn).empty());
    }
    SECTION("a commit label wins over a safe position") {
        CHECK(matched_read_only_rule("GuiButton", "Buchen", "", "wnd[0]/tbar[1]/btn[8]",
                                     ctx(GuardLanguage::German, true)) == "word:buchen");
    }
}

TEST_CASE("Execute is safe only on a selection screen", "[read_only][strict]") {
    const auto sel_en = ctx(GuardLanguage::English, true);
    const auto sel_de = ctx(GuardLanguage::German, true);
    CHECK(allowed("Execute", sel_en, "Execute (F8)"));
    CHECK(allowed("Ausf\xC3\xBC" "hren", sel_de));
    CHECK_FALSE(allowed("Execute", kEn));
    CHECK_FALSE(allowed("Ausf\xC3\xBC" "hren", kDe));
    CHECK(button("Execute in background", sel_en) == "phrase:execute in background");
    CHECK(button("Im Hintergrund ausf\xC3\xBC" "hren", sel_de) == "phrase:im hintergrund");
}

TEST_CASE("strict vkeys", "[read_only][strict]") {
    for (int key : {1, 3, 4, 12, 15, 71, 80, 81, 82, 83}) {
        INFO("vkey " << key);
        CHECK(read_only_vkey_rule(key, 0, kUnknown).empty());
        CHECK(read_only_vkey_rule(key, 1, kUnknown).empty());
    }
    for (int key : {2, 5, 6, 7, 9, 11, 13, 14, 16, 20, 21, 86}) {
        INFO("vkey " << key);
        CHECK(read_only_vkey_rule(key, 0, kUnknown) == "vkey:" + std::to_string(key));
    }
    CHECK(read_only_vkey_rule(8, 0, kUnknown) == "vkey:8");
    CHECK(read_only_vkey_rule(8, 0, ctx(GuardLanguage::Unknown, true)).empty());
    CHECK(read_only_vkey_rule(8, 1, ctx(GuardLanguage::Unknown, true)) == "vkey:8");   // F8 on a popup
    CHECK(read_only_vkey_rule(0, 0, kUnknown).empty());
    CHECK(read_only_vkey_rule(0, 1, kUnknown) == "vkey:0");
}

TEST_CASE("popup answers keep their whole-popup rule", "[read_only][strict]") {
    CHECK(button("Yes", kEn, "", kPopupBtn) == "popup-button:yes");
    CHECK(button("Ja", kDe, "", kPopupBtn) == "popup-button:ja");
    CHECK(button("OK", kEn, "", kPopupBtn) == "popup-button:ok");
    CHECK(button("Display", kEn, "", kPopupBtn) == "popup-button:display");   // an answer, not navigation
    CHECK(allowed("No", kEn, "", kPopupBtn));
    CHECK(allowed("Nein", kDe, "", kPopupBtn));
    CHECK(allowed("Abbrechen", kDe, "", kPopupBtn));
    CHECK(allowed("", kUnknown, "", "/app/con[0]/ses[0]/wnd[1]/tbar[0]/btn[12]"));
    CHECK(button("L\xC3\xB6" "schen", kDe, "", kPopupBtn) == "word:loeschen");
    CHECK_FALSE(allowed("Yes", ctx(GuardLanguage::English, false, true), "", kPopupBtn));   // display screen
}

TEST_CASE("a display screen's own buttons navigate", "[read_only][strict]") {
    const auto disp_en = ctx(GuardLanguage::English, false, true);
    const auto disp_de = ctx(GuardLanguage::German, false, true);
    CHECK(allowed("Header", disp_en));
    CHECK(allowed("Kopf", disp_de));
    CHECK(allowed("", disp_de));                          // icon-only item button on a display screen
    CHECK(button("Sichern", disp_de) == "word:sichern");  // still never a commit
    CHECK(button("", disp_en, "Display <-> Change (Ctrl+F1)") == "word:change");
    CHECK_FALSE(allowed("Header", kEn));

    SECTION("display titles") {
        CHECK(is_display_title("Display Sales Order: Overview", GuardLanguage::English));
        CHECK(is_display_title("Kundenauftrag anzeigen: \xC3\x9C" "bersicht", GuardLanguage::German));
        CHECK(is_display_title("Bestellung 4500000017 anzeigen", GuardLanguage::German));
        CHECK_FALSE(is_display_title("Change Sales Order: Overview", GuardLanguage::English));
        CHECK_FALSE(is_display_title("Kundenauftrag \xC3\xA4" "ndern", GuardLanguage::German));
        CHECK_FALSE(is_display_title("Display and Change Table Entries", GuardLanguage::English));
        CHECK_FALSE(is_display_title("Anzeigen", GuardLanguage::Unknown));
        CHECK_FALSE(is_display_title("Display", GuardLanguage::German));
        CHECK_FALSE(is_display_title("", GuardLanguage::English));
    }
}

TEST_CASE("selection screen detection", "[read_only][strict]") {
    CHECK(is_selection_screen({"wnd[0]/usr/ctxtS_VBELN-LOW", "wnd[0]/usr/ctxtS_VBELN-HIGH"}));
    CHECK(is_selection_screen({"wnd[0]/usr/txt%_P_MAX_%_APP_%-TEXT", "wnd[0]/usr/txtP_MAX"}));
    CHECK(is_selection_screen({"/app/con[0]/ses[0]/wnd[0]/usr/btn%_S_DATE_%_APP_%-VALU_PUSH"}));
    CHECK_FALSE(is_selection_screen({"wnd[0]/usr/ctxtVBAK-AUART", "wnd[0]/usr/ctxtVBAK-VKORG"}));
    CHECK_FALSE(is_selection_screen({"wnd[0]/usr/txtFLOW"}));   // "-LOW" must be a suffix after a dash
    CHECK_FALSE(is_selection_screen({}));
}

TEST_CASE("menu paths", "[read_only][strict]") {
    using V = std::vector<std::string>;
    CHECK(read_only_menu_path_rule(V{"Goto", "Display"}, kEn).empty());
    CHECK(read_only_menu_path_rule(V{"Springen", "&Anzeigen"}, kDe).empty());
    CHECK(read_only_menu_path_rule(V{"System", "Status"}, kEn) == "unclassified:status");
    CHECK(read_only_menu_path_rule(V{"Auftrag", "Sichern"}, kDe) == "word:sichern");
    CHECK(read_only_menu_path_rule(V{"Delete", "Display"}, kEn) == "word:delete");   // any segment's commit word
    CHECK(read_only_menu_path_rule(V{"Goto", "Display"}, kUnknown) == "unclassified:display");
    CHECK(read_only_menu_path_rule(V{"Order", "Pick"}, kLegacy).empty());
    CHECK(read_only_menu_path_rule(V{"Order", "Save"}, kLegacy) == "word:save");
    CHECK(read_only_menu_path_rule(V{}, kEn).empty());
}

TEST_CASE("grid toolbar function codes", "[read_only][strict]") {
    const std::string grid = "wnd[0]/usr/cntlGRID/shellcont/shell/btn_";
    for (const char* code : {"&MB_FILTER", "&FIND", "&SORT_ASC", "&SORT_DSC", "&DETAIL", "&MB_SUM",
                             "&PRINT_BACK_PREVIEW", "&REFRESH", "&MB_VARIANT", "&LOAD"}) {
        INFO(code);
        CHECK(matched_read_only_rule("GuiButton", "", "", grid + code, kUnknown).empty());
    }
    CHECK(matched_read_only_rule("GuiButton", "", "", grid + "&DELETE", kEn) == "id:&delete");
    CHECK(matched_read_only_rule("GuiButton", "", "", grid + "ZSHIP", kEn) == "unclassified:zship");
    CHECK(matched_read_only_rule("GuiButton", "Ship", "Ship goods", grid + "ZSHIP", kEn) == "unclassified:ship");
    CHECK(matched_read_only_rule("GuiButton", "Anzeigen", "", grid + "ZDISP", kDe).empty());
}

TEST_CASE("double-click targets are content: only commit words refuse", "[read_only][strict]") {
    CHECK(read_only_doubleclick_rule("GuiShell", "", "", "wnd[0]/usr/cntlGRID/shellcont/shell", "4711", kUnknown)
              .empty());
    CHECK(read_only_doubleclick_rule("GuiShell", "", "", "wnd[0]/usr/shell", "Kessler GmbH", kDe).empty());
    CHECK(read_only_doubleclick_rule("GuiShell", "", "", "wnd[0]/usr/shell", "L\xC3\xB6" "schen", kDe) ==
          "word:loeschen");
    CHECK(read_only_doubleclick_rule("GuiShell", "", "", "wnd[0]/usr/shell&SAVE", "x", kEn) == "id:&save");
}

TEST_CASE("data and selection controls keep their rules in strict mode", "[read_only][strict]") {
    CHECK(matched_read_only_rule("GuiTextField", "Delete me", "", "wnd[0]/usr/txtX", kUnknown).empty());
    CHECK(matched_read_only_rule("GuiCTextField", "Sichern", "", "wnd[0]/usr/ctxtX", kUnknown).empty());
    CHECK(matched_read_only_rule("GuiLabel", "Pick", "", "wnd[0]/usr/lbl[1,3]", kUnknown).empty());
    CHECK(matched_read_only_rule("GuiCheckBox", "Pick", "", "wnd[0]/usr/chkX", kUnknown).empty());
    CHECK(matched_read_only_rule("GuiRadioButton", "Pick", "", "wnd[0]/usr/radX", kUnknown).empty());
    CHECK(matched_read_only_rule("GuiTab", "Kopf", "", "wnd[0]/usr/tabsT/tabpT1", kUnknown).empty());
    CHECK(matched_read_only_rule("GuiComboBox", "Pick", "", "wnd[0]/usr/cmbX", kUnknown).empty());
    CHECK(matched_read_only_rule("GuiShell", "", "", "wnd[0]/usr/cntlTREE/shellcont/shell", kUnknown).empty());
    CHECK(matched_read_only_rule("GuiShell", "Delete", "", "wnd[0]/usr/shell", kUnknown) == "word:delete");
}

TEST_CASE("legacy mode keeps the deny list before 2026-12-17", "[read_only][legacy]") {
    CHECK(button("Pick", kLegacy).empty());
    CHECK(button("", kLegacy).empty());
    CHECK(button("Display", kLegacy).empty());
    CHECK(button("Save", kLegacy) == "word:save");
    CHECK(button("Change Password", kLegacy) == "phrase:change password");
    CHECK(button("Yes", kLegacy, "", kPopupBtn) == "popup-button:yes");
    CHECK(toolbar(5, kLegacy).empty());
    CHECK(read_only_vkey_rule(7, 0, kLegacy).empty());
    CHECK(read_only_vkey_rule(8, 0, kLegacy).empty());
    CHECK(read_only_vkey_rule(71, 0, kLegacy) == "vkey:71");
    CHECK(read_only_vkey_rule(0, 1, kLegacy) == "vkey:0");
    CHECK(read_only_doubleclick_rule("GuiShell", "", "", "wnd[0]/usr/shell", "Delete entry", kLegacy) ==
          "word:delete");
}

// The live cases of the legacy deny list (test_batch_command.cpp), judged by the strict guard on an English
// logon: every refusal stays a refusal, every allowed lookup stays allowed.
TEST_CASE("strict guard keeps the SM37, ST22 and SU01 decisions", "[read_only][strict]") {
    const auto sel = ctx(GuardLanguage::English, true);
    for (const char* label : {"Job log", "Job details", "Refresh", "Find", "Display", "Back (F3)", "Cancel (F12)",
                              "Details"}) {
        INFO(label);
        CHECK(allowed(label, kEn));
    }
    CHECK(allowed("", kEn, "Spool"));
    CHECK(allowed("Execute", sel, "Execute (F8)"));
    for (const char* label : {"Release", "Stop active job", "Cancel active job", "Execute in background",
                              "Create User", "Change Password", "Change", "Unlock", "Lock", "Activate", "Post",
                              "&Save"}) {
        INFO(label);
        CHECK_FALSE(allowed(label, kEn));
    }
    CHECK_FALSE(allowed("", kEn, "Delete job from database"));
    CHECK(button("Change Layout...", kEn) == "unclassified:change");   // no commit, but nothing proves it safe
    CHECK(allowed("Cancel", kEn));
    CHECK(button("Cancel billing document", kEn) == "unclassified:cancel");
    CHECK(button("Step", kEn) == "unclassified:step");
    for (const char* id : {"wnd[0]/usr/cntl/shellcont/shell/btn_&DELETE", "wnd[0]/usr/shell/btn_&SAVE",
                           "wnd[0]/usr/shell/btn_&RELEASE", "wnd[0]/tbar[0]/btn[11]"}) {
        INFO(id);
        CHECK(matched_read_only_rule("GuiButton", "", "", id, kEn).rfind("id:", 0) == 0);
    }
    CHECK(matched_read_only_rule("GuiButton", "", "", "wnd[0]/tbar[0]/btn[3]", kUnknown).empty());
    CHECK(matched_read_only_rule("GuiButton", "", "", "wnd[0]/tbar[0]/btn[12]", kUnknown).empty());
    CHECK_FALSE(matched_read_only_rule("GuiButton", "", "", "wnd[0]/tbar[0]/btn[110]", kUnknown).empty());
}

TEST_CASE("the process-wide guard mode", "[read_only][strict]") {
    using fairyfly::sap::guard_mode;
    using fairyfly::sap::set_guard_mode;
    const auto before = guard_mode();
    set_guard_mode(GuardMode::Legacy);
    CHECK(guard_mode() == GuardMode::Legacy);
    CHECK(matched_read_only_rule("GuiButton", "Pick", "", kMainBtn).empty());   // the 4-argument form follows it
    set_guard_mode(GuardMode::Strict);
    CHECK(guard_mode() == GuardMode::Strict);
    CHECK(matched_read_only_rule("GuiButton", "Pick", "", kMainBtn) == "unclassified:pick");
    CHECK(read_only_vkey_rule(8, 0) == "vkey:8");
    set_guard_mode(before);
}

TEST_CASE("refusals explain the fail-closed rule", "[read_only][strict]") {
    using fairyfly::sap::make_read_only_refusal;
    const auto unproven = make_read_only_refusal(kMainBtn, "GuiButton", "Pick", "", "unclassified:pick");
    CHECK(unproven.error["code"] == "READ_ONLY_REFUSED");
    CHECK(unproven.error["message"].get<std::string>().find("nothing proves") != std::string::npos);
    CHECK(unproven.error["suggestions"].dump().find("--guard legacy") != std::string::npos);
    const auto commit = make_read_only_refusal(kMainBtn, "GuiButton", "Save", "", "word:save");
    CHECK(commit.error["message"].get<std::string>().find("would change SAP state") != std::string::npos);
    CHECK(commit.error["suggestions"].dump().find("--guard legacy") == std::string::npos);
}

// ---- crew review 2026-12-17: fail-open paths --------------------------------------------------------------------

TEST_CASE("strict: a hotspot or list label is an action, not data", "[readonly][strict]") {
    // the COM layer reports a GuiLabel with IsHotspot/IsListElement as GuiLabelHotspot: a click sends F2
    CHECK(matched_read_only_rule("GuiLabelHotspot", "L\xC3\xB6schen", "", "wnd[0]/usr/lbl[5,3]", kDe) == "word:loeschen");
    CHECK(matched_read_only_rule("GuiLabelHotspot", "4711", "", "wnd[0]/usr/lbl[5,3]", kDe).rfind("unclassified:", 0) == 0);
    CHECK(matched_read_only_rule("GuiLabelHotspot", "Details", "", "wnd[0]/usr/lbl[5,3]", kEn).empty());
    CHECK(matched_read_only_rule("GuiLabelHotspot", "4711", "", "wnd[1]/usr/lbl[1,1]", kEn).rfind("popup-button:", 0) == 0);
    CHECK(matched_read_only_rule("GuiLabel", "4711", "", "wnd[0]/usr/lbl[5,3]", kDe).empty());   // a plain label
}

TEST_CASE("strict: a toolbar position whose key is not safe is refused, also on a display screen", "[readonly][strict]") {
    const GuardContext display = ctx(GuardLanguage::English, false, true);
    CHECK(matched_read_only_rule("GuiButton", "Execute", "", "wnd[0]/tbar[1]/btn[8]", display) == "vkey:8");
    CHECK(matched_read_only_rule("GuiButton", "Direct processing", "", "wnd[0]/tbar[1]/btn[7]", display) == "vkey:7");
    CHECK(matched_read_only_rule("GuiButton", "", "", "wnd[0]/tbar[1]/btn[5]", kDe) == "vkey:5");
    CHECK(matched_read_only_rule("GuiButton", "Back", "", "wnd[0]/tbar[0]/btn[3]", display).empty());
    SECTION("the display rule covers plain buttons only, not menus or grid function codes") {
        CHECK(matched_read_only_rule("GuiButton", "Partner", "", "wnd[0]/usr/btnPARTNER", display).empty());
        CHECK(matched_read_only_rule("GuiMenu", "Output", "", "", display).rfind("unclassified:", 0) == 0);
        CHECK(matched_read_only_rule("GuiButton", "", "", "wnd[0]/usr/cntlGRID/shellcont/shell/btn_ZPOST", display)
                  .rfind("unclassified:", 0) == 0);
        CHECK_FALSE(read_only_menu_path_rule(std::vector<std::string>{"Zusätze", "Ausgabe"}, ctx(GuardLanguage::German, false, true)).empty());
    }
}

TEST_CASE("strict: popup answers count only when every word dismisses", "[readonly][strict][popup]") {
    CHECK(matched_read_only_rule("GuiButton", "Close period", "", "wnd[1]/usr/btnB1", kEn).rfind("popup-button:", 0) == 0);
    CHECK(matched_read_only_rule("GuiButton", "Cancel billing document", "", "wnd[1]/usr/btnB1", kEn) != "");
    CHECK(matched_read_only_rule("GuiButton", "Details and confirm", "", "wnd[1]/usr/btnB1", kEn) != "");
    CHECK(matched_read_only_rule("GuiButton", "Cancel", "", "wnd[1]/usr/btnB1", kEn).empty());
    CHECK(matched_read_only_rule("GuiButton", "Nein", "", "wnd[1]/usr/btnB1", kDe).empty());
    CHECK(matched_read_only_rule("GuiButton", "Abbrechen (F12)", "", "wnd[1]/usr/btnB1", kDe).empty());
}

TEST_CASE("strict: output, execute and transfer verbs are commit words", "[readonly][strict]") {
    CHECK(matched_read_only_rule("GuiButton", "Complete and next", "", "wnd[0]/usr/btnX", kEn) == "word:complete");
    CHECK(matched_read_only_rule("GuiButton", "Send overview", "", "wnd[0]/usr/btnX", kEn) == "word:send");
    CHECK(matched_read_only_rule("GuiButton", "Senden - \xC3\x9C" "bersicht", "", "wnd[0]/usr/btnX", kDe) == "word:senden");
    CHECK(matched_read_only_rule("GuiButton", "Fakturieren", "", "wnd[0]/usr/btnX", kDe) == "word:fakturieren");
    CHECK(matched_read_only_rule("GuiButton", "Print", "", "wnd[0]/usr/btnX", kEn) == "word:print");
    CHECK(matched_read_only_rule("GuiButton", "Print preview", "", "wnd[0]/usr/btnX", kEn).empty());
    // Execute stays the selection screen's safe word
    CHECK(matched_read_only_rule("GuiButton", "Execute", "", "wnd[0]/usr/btnX", ctx(GuardLanguage::English, true)).empty());
}

TEST_CASE("strict: F8 on a selection screen whose title names a commit is refused", "[readonly][strict]") {
    GuardContext posting = ctx(GuardLanguage::German, true);
    posting.title = "Belege buchen";
    CHECK(read_only_vkey_rule(8, 0, posting) == "vkey:8");
    CHECK(matched_read_only_rule("GuiButton", "Ausf\xC3\xBChren", "", "wnd[0]/tbar[1]/btn[8]", posting) == "vkey:8");
    GuardContext report = ctx(GuardLanguage::German, true);
    report.title = "Auftragsliste";
    CHECK(read_only_vkey_rule(8, 0, report).empty());
}

// ---- list export to a local file (2026-12-17: allowed under --read-only) ---------------------------------------

namespace {
using Controls = std::vector<std::pair<std::string, std::string>>;
// A popup with its title, its program and screen number (GuiSessionInfo while it is active) and the controls the
// guard found on it (ids relative to the popup).
GuardContext with_popup(GuardContext c, const std::string& popup_title, Controls controls = {},
                        const std::string& program = "", const std::string& screen = "") {
    c.popup_title = popup_title;
    c.popup_controls = std::move(controls);
    c.popup_program = program;
    c.popup_screen = screen;
    return c;
}

// The export's popups, as read on A4H (2026-12-23): ids from the live dialogs, programs and texts from D020S and
// RSMPTEXTS. The file dialog and "Export as" take their titles from the caller (FILE_SAVE_DIALOG "&1", DG_TITLE "&").
const Controls kFormatControls = {{"usr/radRB_OTHERS", ""}};
const Controls kFileDialogControls = {{"usr/ctxtDY_PATH", "C:\\Users\\x\\Documents\\SAP\\SAP GUI\\"},
                                      {"usr/ctxtDY_FILENAME", ".txt"}};
const std::string kSpo5 = "usr/subSUBSCREEN_STEPLOOP:SAPLSPO5:0150/sub:SAPLSPO5:0150/radSPOPLI-SELFLAG[";
Controls list_save_controls(std::vector<std::string> options) {
    Controls out;
    for (size_t i = 0; i < options.size(); ++i) out.push_back({kSpo5 + std::to_string(i) + ",0]", options[i]});
    return out;
}
const Controls kListSaveControls = list_save_controls({"Unconverted", "Text with Tabs", "Rich Text", "HTML", "Clipboard"});
const Controls kListSaveControlsDe =
    list_save_controls({"Unkonvertiert", "Text mit Tabulatoren", "Rich Text Format", "HTML-Format", "Zwischenablage"});
const std::string kExportAsFile = "usr/ssubSUB_CONFIGURATION:SAPLSALV_GUI_CUL_EXPORT_AS:0512/txtGS_EXPORT-FILE_NAME";
const std::string kExportAsDestination =
    "usr/ssubSUB_CONFIGURATION:SAPLSALV_GUI_CUL_EXPORT_AS:0512/cmbGS_EXPORT-DESTINATION";
Controls export_as_controls(const std::string& destination) {
    return {{kExportAsFile, "EXPORT_20261223_104013"}, {kExportAsDestination, destination}};
}
const char* const kSfes = "SAPLSFES";
const char* const kCul = "SAPLSALV_GUI_CUL_CONFIGURATION";
const char* const kSpo5Program = "SAPLSPO5";
} // namespace

TEST_CASE("strict: the export menu entries of a list or grid run", "[readonly][strict][export]") {
    // toolbar menu entries are judged on their own text (no id)
    CHECK(matched_read_only_rule("GuiMenu", "Spreadsheet...", "", "", kEn).empty());
    CHECK(matched_read_only_rule("GuiMenu", "Local File...", "", "", kEn).empty());
    CHECK(matched_read_only_rule("GuiMenu", "HTML Download...", "", "", kEn).empty());
    CHECK(matched_read_only_rule("GuiMenu", "Tabellenkalkulation...", "", "", kDe).empty());
    CHECK(matched_read_only_rule("GuiMenu", "Lokale Datei...", "", "", kDe).empty());
    // the ALV function codes, in any language
    CHECK(matched_read_only_rule("GuiButton", "", "", "wnd[0]/usr/cntlGRID/shellcont/shell/btn_&MB_EXPORT", kUnknown).empty());
    CHECK(matched_read_only_rule("GuiButton", "", "", "wnd[0]/usr/cntlGRID/shellcont/shell/btn_&XXL", kUnknown).empty());
    CHECK(matched_read_only_rule("GuiButton", "", "", "wnd[0]/usr/cntlGRID/shellcont/shell/btn_%PC", kUnknown).empty());
    // menu paths, also the classic list's "Save > Local File"
    CHECK(read_only_menu_path_rule({"List", "Export", "Spreadsheet..."}, kEn).empty());
    CHECK(read_only_menu_path_rule({"System", "List", "Save", "Local File"}, kEn).empty());
    CHECK(read_only_menu_path_rule({"Liste", "Exportieren", "Tabellenkalkulation..."}, kDe).empty());
    CHECK(read_only_menu_path_rule({"System", "Liste", "Sichern", "Lokale Datei..."}, kDe).empty());
}

TEST_CASE("strict: export leaves every other commit refused", "[readonly][strict][export]") {
    CHECK(matched_read_only_rule("GuiMenu", "Send...", "", "", kEn) == "word:send");
    CHECK(matched_read_only_rule("GuiMenu", "Export to Business Workplace", "", "", kEn) != "");
    CHECK(read_only_menu_path_rule({"List", "Save", "Office"}, kEn) == "word:save");
    CHECK(read_only_menu_path_rule({"Liste", "Sichern", "Office"}, kDe) == "word:sichern");
    // "save" before the file is the classic path only when the file entry is the last segment
    CHECK(read_only_menu_path_rule({"Local File", "Save"}, kEn) == "word:save");
    CHECK(matched_read_only_rule("GuiButton", "Save to local file and post", "", kMainBtn, kEn) != "");
    // unknown language: words prove nothing, codes still do
    CHECK(matched_read_only_rule("GuiMenu", "Spreadsheet...", "", "", kUnknown) != "");
}

TEST_CASE("strict: the export popups take their answers, other popups do not", "[readonly][strict][export][popup]") {
    struct Popup { const char* title; Controls controls; const char* program; };
    const std::vector<Popup> en = {{"Select Spreadsheet", kFormatControls, ""},
                                   {"Save File", kFileDialogControls, kSfes},
                                   {"Save list in file...", kListSaveControls, kSpo5Program}};
    for (const auto& p : en) {
        INFO(p.title);
        const auto c = with_popup(kEn, p.title, p.controls, p.program, "100");
        CHECK(matched_read_only_rule("GuiButton", "Continue (Enter)", "", "wnd[1]/tbar[0]/btn[0]", c).empty());
        CHECK(read_only_vkey_rule(0, 1, c).empty());
    }
    // the file dialog's own answers (SAPLSFES FILE, REPL, APPE): Replace sits on btn[11], Save's place elsewhere
    const auto save_file = with_popup(kEn, "Save File", kFileDialogControls, kSfes, "200");
    CHECK(matched_read_only_rule("GuiButton", "Generate", "Create new file (Enter)", "wnd[1]/tbar[0]/btn[0]", save_file).empty());
    CHECK(matched_read_only_rule("GuiButton", "Replace", "Replace existing file (Ctrl+S)", "wnd[1]/tbar[0]/btn[11]", save_file).empty());
    CHECK(matched_read_only_rule("GuiButton", "Extend", "Append data to existing file (F7)", "wnd[1]/tbar[0]/btn[7]", save_file).empty());
    const std::vector<Popup> de = {{"Tabellenkalkulation ausw\xC3\xA4hlen", kFormatControls, ""},
                                   {"Datei sichern", kFileDialogControls, kSfes},
                                   {"Liste in Datei sichern...", kListSaveControlsDe, kSpo5Program}};
    for (const auto& p : de) {
        INFO(p.title);
        const auto c = with_popup(kDe, p.title, p.controls, p.program, "100");
        CHECK(matched_read_only_rule("GuiButton", "Weiter (Enter)", "", "wnd[1]/tbar[0]/btn[0]", c).empty());
        CHECK(read_only_vkey_rule(0, 1, c).empty());
    }
    const auto datei = with_popup(kDe, "Datei sichern", kFileDialogControls, kSfes, "200");
    CHECK(matched_read_only_rule("GuiButton", "Erzeugen", "Neue Datei erzeugen (Enter)", "wnd[1]/tbar[0]/btn[0]", datei).empty());
    CHECK(matched_read_only_rule("GuiButton", "Ersetzen", "Existierende Datei ersetzen (Strg+S)", "wnd[1]/tbar[0]/btn[11]", datei).empty());
    CHECK(matched_read_only_rule("GuiButton", "Erweitern", "", "wnd[1]/tbar[0]/btn[7]", datei).empty());
    // another popup: the same answers confirm whatever it asks
    for (const char* title : {"Save Layout", "Save changes?", "Save As Variant", "Daten sichern", ""}) {
        INFO(title);
        const auto c = with_popup(kEn, title);
        CHECK(matched_read_only_rule("GuiButton", "Continue (Enter)", "", "wnd[1]/tbar[0]/btn[0]", c) != "");
        CHECK(matched_read_only_rule("GuiButton", "Generate", "", "wnd[1]/tbar[0]/btn[0]", c) != "");
        CHECK(read_only_vkey_rule(0, 1, c) == "vkey:0");
    }
    // the export popup's own answers only: a commit word on it is still refused, and wnd[0] is not the popup
    CHECK(matched_read_only_rule("GuiButton", "Post", "", "wnd[1]/usr/btnX", save_file) == "word:post");
    CHECK(matched_read_only_rule("GuiButton", "Generate", "", "wnd[0]/usr/btnX", save_file) == "word:generate");
}

// Decision 2026-12-23 ("Program + fields"): the file dialog and "Export as" take their titles from the caller, so
// their program and their own controls prove them, in any language. "Save list in file" is SAPLSPO5, the general
// list-choice popup any program can call with its own title and options: its title, its program and options free
// of commit words. The format choice (not seen on A4H) keeps title and controls.
TEST_CASE("strict: an export popup is known by its program and its own controls", "[readonly][strict][export][popup]") {
    // the file dialog: SAPLSFES with its path and file name, whatever the caller titled it
    CHECK(read_only_vkey_rule(0, 1, with_popup(kEn, "Download", kFileDialogControls, kSfes, "200")).empty());
    CHECK(read_only_vkey_rule(0, 1, with_popup(kUnknown, "Enregistrer", kFileDialogControls, kSfes, "200")).empty());
    CHECK(read_only_vkey_rule(0, 1, with_popup(kEn, "Save File", kFileDialogControls)) == "vkey:0");          // no program
    CHECK(read_only_vkey_rule(0, 1, with_popup(kEn, "Save File", kFileDialogControls, "ZSAVE_DIALOG")) == "vkey:0");
    CHECK(read_only_vkey_rule(0, 1, with_popup(kEn, "Save File", {}, kSfes)) == "vkey:0");                  // no fields
    CHECK(read_only_vkey_rule(0, 1, with_popup(kEn, "Save File", {{"usr/ctxtDY_PATH", "C:\\x"}}, kSfes)) == "vkey:0");
    CHECK(read_only_vkey_rule(0, 1, with_popup(kEn, "Save File", {{"usr/sub/ctxtDY_PATH", ""},
                                                                   {"usr/sub/ctxtDY_FILENAME", ""}}, kSfes)) == "vkey:0");
    CHECK(read_only_vkey_rule(0, 1, with_popup(kEn, "Save File", kFileDialogControls, "saplsfes")).empty());   // case

    // "Save list in file": the title, SAPLSPO5 and its format options
    CHECK(read_only_vkey_rule(0, 1, with_popup(kEn, "Save list in file...", kListSaveControls)) == "vkey:0");
    CHECK(read_only_vkey_rule(0, 1, with_popup(kEn, "Save list in file...", kListSaveControls, "ZLIST")) == "vkey:0");
    CHECK(read_only_vkey_rule(0, 1, with_popup(kEn, "Choose an option", kListSaveControls, kSpo5Program)) == "vkey:0");
    CHECK(read_only_vkey_rule(0, 1, with_popup(kEn, "Save list in file...", {}, kSpo5Program)) == "vkey:0");
    // an option that commits makes Continue that commit
    CHECK(read_only_vkey_rule(0, 1, with_popup(kEn, "Save list in file...",
                                               list_save_controls({"Unconverted", "Post documents"}), kSpo5Program))
          == "vkey:0");
    CHECK(read_only_vkey_rule(0, 1, with_popup(kDe, "Liste in Datei sichern...",
                                               list_save_controls({"Unkonvertiert", "Belege buchen"}), kSpo5Program))
          == "vkey:0");
    CHECK(matched_read_only_rule("GuiButton", "Continue (Enter)", "", "wnd[1]/tbar[0]/btn[0]",
                                 with_popup(kEn, "Save list in file...", list_save_controls({"Delete list"}), kSpo5Program))
          != "");

    // the format choice: title and its own controls; a radio button named like the first of any dynpro proves nothing
    CHECK(read_only_vkey_rule(0, 1, with_popup(kEn, "Select Spreadsheet")) == "vkey:0");
    CHECK(read_only_vkey_rule(0, 1, with_popup(kEn, "Select Spreadsheet", {{"usr/radRB_1", ""}})) == "vkey:0");
    CHECK(read_only_vkey_rule(0, 1, with_popup(kEn, "Select Spreadsheet", {{"usr/cmbG_LISTBOX", ""}})).empty());
    CHECK(read_only_vkey_rule(0, 1, with_popup(kUnknown, "Select Spreadsheet", kFormatControls)) == "vkey:0");
    // the old XXL popup is not recognised any more (no controls known): refused, fail closed
    CHECK(read_only_vkey_rule(0, 1, with_popup(kEn, "Export list object to XXL", kFormatControls)) == "vkey:0");
    // the controls of another export popup do not count
    CHECK(read_only_vkey_rule(0, 1, with_popup(kEn, "Save File", kListSaveControls, kSfes)) == "vkey:0");
}

// The SALV "Export as" dialog: SAPLSALV_GUI_CUL_CONFIGURATION (modal dynpros 1000 and 1500) with the subscreen
// SAPLSALV_GUI_CUL_EXPORT_AS:0512, the export of an ALV grid and of a classic list in current SAP GUI. Its answer is
// DTC_EXPORT "Export to..." / "Exportieren in..." (tbar[0]/btn[20], Shift+F8).
TEST_CASE("strict: the Export as dialog exports to a local file only", "[readonly][strict][export][popup]") {
    const auto local = with_popup(kEn, "Export as", export_as_controls("Local"), kCul, "1000");
    CHECK(matched_read_only_rule("GuiButton", "Export to...", "Export data (Shift+F8)", "wnd[1]/tbar[0]/btn[20]", local)
              .empty());
    CHECK(read_only_vkey_rule(20, 1, local).empty());   // Shift+F8
    CHECK(read_only_vkey_rule(0, 1, local).empty());
    CHECK(read_only_vkey_rule(12, 1, local).empty());
    CHECK(read_only_vkey_rule(20, 1, with_popup(kEn, "Export as", export_as_controls("Local"), kCul, "1500")).empty());
    // the German texts (RSMPTEXTS): whatever the title, the program proves it
    const auto lokal = with_popup(kDe, "Exportieren als", export_as_controls("Lokal"), kCul, "1000");
    CHECK(matched_read_only_rule("GuiButton", "Exportieren in...", "Daten exportieren (Umschalt+F8)",
                                 "wnd[1]/tbar[0]/btn[20]", lokal)
              .empty());
    CHECK(read_only_vkey_rule(20, 1, lokal).empty());
    CHECK(read_only_vkey_rule(20, 1, with_popup(kDe, "Export nach", export_as_controls("Lokal"), kCul, "1000")).empty());
    // another destination (a mail, the application server) is not a local file
    for (const char* destination : {"Business Workplace", "Application Server", ""}) {
        INFO(destination);
        const auto c = with_popup(kEn, "Export as", export_as_controls(destination), kCul, "1000");
        CHECK(matched_read_only_rule("GuiButton", "Export to...", "Export data (Shift+F8)", "wnd[1]/tbar[0]/btn[20]", c)
                  != "");
        CHECK(read_only_vkey_rule(20, 1, c) == "vkey:20");
        CHECK(read_only_vkey_rule(0, 1, c) == "vkey:0");
    }
    // without its destination field (unreadable, or a dialog nobody has seen) it is not known to export locally
    CHECK(read_only_vkey_rule(20, 1, with_popup(kEn, "Export as", {{kExportAsFile, "x"}}, kCul, "1000")) == "vkey:20");
    // the fields without the program, or in another of its dynpros, or in another program
    CHECK(read_only_vkey_rule(20, 1, with_popup(kEn, "Export as", export_as_controls("Local"))) == "vkey:20");
    CHECK(read_only_vkey_rule(20, 1, with_popup(kEn, "Export as", export_as_controls("Local"), kCul, "1100")) == "vkey:20");
    CHECK(read_only_vkey_rule(20, 1, with_popup(kEn, "Export as", export_as_controls("Local"), "ZEXPORT", "1000"))
          == "vkey:20");
    // Shift+F8 is not an answer anywhere else, nor on wnd[0]
    CHECK(read_only_vkey_rule(20, 1, with_popup(kEn, "Save File", kFileDialogControls, kSfes, "200")) == "vkey:20");
    CHECK(read_only_vkey_rule(20, 0, local) == "vkey:20");
    // a commit word on the dialog is still refused
    CHECK(matched_read_only_rule("GuiButton", "Export and post", "", "wnd[1]/tbar[0]/btn[21]", local) != "");
}

// The COM side looks up only what the popup's program or title asks for: other popups cost nothing.
TEST_CASE("strict: export popup probes follow the program and the title", "[readonly][strict][export][popup]") {
    using fairyfly::sap::export_popup_probe_ids;
    using fairyfly::sap::GuardLanguage;
    auto has = [](const std::vector<std::string>& ids, const std::string& id) {
        return std::find(ids.begin(), ids.end(), id) != ids.end();
    };
    CHECK(export_popup_probe_ids("Save changes?", GuardLanguage::English, "SAPLSPO1").empty());
    CHECK(export_popup_probe_ids("", GuardLanguage::German, "").empty());
    const auto file = export_popup_probe_ids("Datei sichern", GuardLanguage::Unknown, kSfes);
    CHECK(has(file, "usr/ctxtDY_PATH"));
    CHECK(has(file, "usr/ctxtDY_FILENAME"));
    const auto export_as = export_popup_probe_ids("anything", GuardLanguage::German, kCul);
    CHECK(has(export_as, kExportAsFile));
    CHECK(has(export_as, kExportAsDestination));
    const auto list = export_popup_probe_ids("Save list in file...", GuardLanguage::English, kSpo5Program);
    CHECK(has(list, kSpo5 + "0,0]"));
    CHECK(list.size() >= 6);                                                          // every option is read
    CHECK(export_popup_probe_ids("Choose an option", GuardLanguage::English, kSpo5Program).empty());
    CHECK_FALSE(export_popup_probe_ids("Tabellenkalkulation ausw\xC3\xA4hlen", GuardLanguage::German, "").empty());
}

// Whether a screen is a selection screen is a property of its dynpro: remembered per screen, so a guarded action
// lists wnd[0]/usr once per screen instead of on every click (a classic list has hundreds of labels there).
TEST_CASE("selection screen: one id is enough, the answer is remembered per screen", "[read_only][strict][selection]") {
    using fairyfly::sap::is_selection_id;
    using fairyfly::sap::selection_screen_key;
    using fairyfly::sap::SelectionScreenMemory;
    CHECK(is_selection_id("wnd[0]/usr/txt%_S_VBELN_%_APP_%-TEXT"));
    CHECK(is_selection_id("wnd[0]/usr/ctxtS_VBELN-LOW"));
    CHECK(is_selection_id("ctxtp_vbeln-low"));
    CHECK_FALSE(is_selection_id("wnd[0]/usr/lbl[3,7]"));
    CHECK_FALSE(is_selection_id("wnd[0]/usr/ctxtVBAK-VBELN"));
    CHECK_FALSE(is_selection_id("-LOW"));

    const auto key = selection_screen_key("A4H", "001", "SAPMV45A", "0102", "Change Sales Order: Initial Screen");
    CHECK_FALSE(key.empty());
    CHECK(selection_screen_key("", "001", "SAPMV45A", "0102", "t").empty());             // no system: never remembered
    CHECK(selection_screen_key("A4H", "", "SAPMV45A", "0102", "t").empty());             // no client either
    CHECK(selection_screen_key("A4H", "001", "", "0102", "t").empty());                  // no program: never remembered
    CHECK(selection_screen_key("A4H", "001", "SAPMV45A", "", "t").empty());              // no screen number either
    CHECK(key != selection_screen_key("A4H", "001", "SAPMV45A", "0102", "Display Sales Order: Initial Screen"));
    CHECK(key != selection_screen_key("A4H", "001", "SAPMV45A", "0101", "Change Sales Order: Initial Screen"));
    CHECK(key != selection_screen_key("A4H", "002", "SAPMV45A", "0102", "Change Sales Order: Initial Screen"));
    CHECK(key != selection_screen_key("B4H", "001", "SAPMV45A", "0102", "Change Sales Order: Initial Screen"));
    // the parts cannot run into each other
    CHECK(selection_screen_key("A", "B", "C", "D", "E") != selection_screen_key("AB", "X", "C", "D", "E"));
    CHECK(selection_screen_key("A", "BX", "C", "D", "E") != selection_screen_key("AB", "X", "C", "D", "E"));

    // Only "not a selection screen" is remembered: F8 runs only where selection fields are seen now, a dynpro that
    // hides its fields under the same key cannot inherit an earlier yes. A remembered no can only refuse.
    SelectionScreenMemory memory;
    CHECK_FALSE(memory.recall(key).has_value());
    memory.remember(key, true);
    CHECK_FALSE(memory.recall(key).has_value());
    memory.remember(key, false);
    REQUIRE(memory.recall(key).has_value());
    CHECK_FALSE(*memory.recall(key));
    memory.remember(key, true);    // seen as a selection screen now: the old no is forgotten
    CHECK_FALSE(memory.recall(key).has_value());
    memory.remember("", false);    // an unknown screen is never remembered
    CHECK_FALSE(memory.recall("").has_value());
    // bounded: the oldest screens are forgotten
    memory.remember(key, false);
    for (int i = 0; i < SelectionScreenMemory::kCapacity; ++i)
        memory.remember(selection_screen_key("A4H", "001", "P" + std::to_string(i), "1000", "t"), false);
    CHECK_FALSE(memory.recall(key).has_value());
    CHECK(memory.recall(selection_screen_key("A4H", "001", "P0", "1000", "t")).has_value());
}

// Enter and F8 are main-window keys only when the window is known to be wnd[0]: an unknown index (-1, an active
// window whose id could not be read) may be a popup.
TEST_CASE("strict: Enter and F8 to an unknown window are refused", "[readonly][strict][vkey]") {
    GuardContext selection = kEn;
    selection.selection_screen = true;
    CHECK(read_only_vkey_rule(0, 0, kEn).empty());
    CHECK(read_only_vkey_rule(8, 0, selection).empty());
    CHECK(read_only_vkey_rule(0, -1, kEn) == "vkey:0");
    CHECK(read_only_vkey_rule(8, -1, selection) == "vkey:8");
    CHECK(read_only_vkey_rule(0, -2, kEn) == "vkey:0");
    // @main always names wnd[0] (resolve_element_path): its Enter position is the main window's
    CHECK(matched_read_only_rule("GuiButton", "", "", "@main/tbar[0]/btn[0]", kEn).empty());
    CHECK(matched_read_only_rule("GuiButton", "", "", "wnd[0]/tbar[0]/btn[0]", kEn).empty());
    CHECK(matched_read_only_rule("GuiButton", "", "", "tbar[0]/btn[0]", kEn) != "");   // no window: unknown
    // keys that are safe everywhere stay safe
    CHECK(read_only_vkey_rule(3, -1, kEn).empty());
    CHECK(read_only_vkey_rule(12, -1, kEn).empty());
}

// The cloud link announces popup-guard/1 (libffl AgentConfig::local_judges_popups) only while the strict guard runs:
// the gateway then lets a read-only grant answer popups and trusts this desktop to refuse what commits.
TEST_CASE("the link judges popups locally only under the strict guard", "[readonly][link]") {
    using fairyfly::sap::GuardMode;
    using fairyfly::sap::local_guard_judges_popups;
    CHECK(local_guard_judges_popups(GuardMode::Strict));
    CHECK_FALSE(local_guard_judges_popups(GuardMode::Legacy));
}
