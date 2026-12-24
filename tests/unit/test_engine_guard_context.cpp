// ComAutomationEngine::read_guard_context against a scripted SAP GUI (FakeNode): what the COM side reads for the
// read-only guard (crew review 2026-12-23, F8: the pure rules had tests, the reads that feed them had none).
#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <cwchar>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "include/com/wrapper.h"
#include "include/com/wrapper_helpers.h"
#include "include/com_automation_engine.h"
#include "include/read_only_guard.h"
#include "support/fake_dispatch.h"

using namespace fairyfly;
using namespace fairyfly::sap;
using namespace fairyfly::test;

namespace {

constexpr const wchar_t* kSession = L"/app/con[0]/ses[0]";
constexpr const wchar_t* kWnd0 = L"/app/con[0]/ses[0]/wnd[0]";
constexpr const wchar_t* kUsr = L"/app/con[0]/ses[0]/wnd[0]/usr";
constexpr const wchar_t* kWnd1 = L"/app/con[0]/ses[0]/wnd[1]";

/// application -> one connection -> one session with wnd[0] and its user area, GuiSessionInfo, optional popup.
struct GuardScene {
    ScopedDispatchCacheReset cache_reset;
    std::vector<FakeNode*> nodes;
    FakeNode *app, *connections, *connection, *sessions, *session, *info, *window, *usr, *usr_children;

    FakeNode* make(const wchar_t* type, const wchar_t* id) {
        auto* node = new FakeNode();
        node->strings[L"Type"] = type;
        node->strings[L"Id"] = id;
        nodes.push_back(node);
        return node;
    }
    void findable(const std::wstring& full, FakeNode* node) {
        session->find_by_id[full] = node;
        session->find_by_id[full.substr(std::wcslen(kSession) + 1)] = node;
    }
    GuardScene() {
        set_guard_mode(GuardMode::Strict);
        app = make(L"GuiApplication", L"/app");
        connections = make(L"GuiComponentCollection", L"");
        connection = make(L"GuiConnection", L"/app/con[0]");
        sessions = make(L"GuiComponentCollection", L"");
        session = make(L"GuiSession", kSession);
        info = make(L"GuiSessionInfo", L"");
        window = make(L"GuiMainWindow", kWnd0);
        usr = make(L"GuiUserArea", kUsr);
        usr_children = make(L"GuiComponentCollection", L"");
        app->dispatches[L"Connections"] = connections;
        connections->items = {connection};
        connection->dispatches[L"Children"] = sessions;
        connection->bools[L"DisabledByServer"] = false;
        sessions->items = {session};
        session->dispatches[L"ActiveWindow"] = window;
        session->dispatches[L"Info"] = info;
        info->strings[L"Language"] = L"EN";
        info->strings[L"SystemName"] = L"Q9Z";  // no real system: a real SAP GUI box on the test PC ("A4H: ...") never counts
        info->strings[L"Client"] = L"001";
        info->strings[L"Program"] = L"SAPLSETB";
        info->ints[L"ScreenNumber"] = 230;
        window->strings[L"Text"] = L"Data Browser: Table RSMPTEXTS Select Entries";
        usr->dispatches[L"Children"] = usr_children;
        usr_children->enumerable = true;
        findable(kWnd0, window);
        findable(kUsr, usr);
    }
    ~GuardScene() {
        for (auto* node : nodes) node->Release();
    }
    /// A child of wnd[0]/usr with this id (relative to wnd[0]/usr).
    FakeNode* usr_child(const wchar_t* type, const std::wstring& relative) {
        auto* node = make(type, (std::wstring(kUsr) + L"/" + relative).c_str());
        usr_children->items.push_back(node);
        return node;
    }
    /// A modal popup wnd[1], active, of this program and screen; Info then describes the popup's dynpro.
    FakeNode* popup(const wchar_t* title, const wchar_t* program, long screen) {
        auto* popup = make(L"GuiModalWindow", kWnd1);
        popup->strings[L"Text"] = title;
        session->dispatches[L"ActiveWindow"] = popup;
        info->strings[L"Program"] = program;
        info->ints[L"ScreenNumber"] = screen;
        findable(kWnd1, popup);
        return popup;
    }
    /// A control on the popup, id relative to the popup, with its text.
    FakeNode* popup_control(const wchar_t* type, const std::wstring& relative, const wchar_t* text) {
        const std::wstring full = std::wstring(kWnd1) + L"/" + relative;
        auto* node = make(type, full.c_str());
        node->strings[L"Text"] = text;
        findable(full, node);
        return node;
    }
    std::unique_ptr<ComAutomationEngine> engine() {
        app->AddRef();   // the application wrapper owns one reference
        auto engine = std::make_unique<ComAutomationEngine>(std::make_shared<ComGuiApplication>(IDispatchPtr(app, false)));
        REQUIRE(engine->attach_by_session_id("/app/con[0]/ses[0]").status == Result::Status::Success);
        return engine;
    }
};

const std::string* control(const GuardContext& c, const std::string& id) {
    for (const auto& [relative, text] : c.popup_controls)
        if (relative == id) return &text;
    return nullptr;
}

}  // namespace

TEST_CASE("engine guard context: the logon language, wnd[0]'s title and a selection screen", "[engine][guard]") {
    GuardScene scene;
    scene.usr_child(L"GuiTextField", L"txt%_S_TAB_%_APP_%-TEXT");
    auto engine = scene.engine();
    const GuardContext c = engine->read_guard_context();
    CHECK(c.language == GuardLanguage::English);
    CHECK(c.title == "Data Browser: Table RSMPTEXTS Select Entries");
    CHECK(c.selection_screen);
    CHECK(c.popup_title.empty());
    CHECK(c.popup_program.empty());
    CHECK(c.popup_controls.empty());
    CHECK(read_only_vkey_rule(8, 0, c).empty());   // F8 runs the report
}

TEST_CASE("engine guard context: a no is remembered per screen, a yes and an unreadable screen are read again",
          "[engine][guard]") {
    SECTION("a screen without selection fields is remembered") {
        GuardScene scene;
        scene.usr_child(L"GuiLabel", L"lbl[0,0]");
        auto engine = scene.engine();
        CHECK_FALSE(engine->read_guard_context().selection_screen);
        // the same dynpro (system, client, program, screen) is not listed again
        scene.usr_child(L"GuiTextField", L"txt%_S_TAB_%_APP_%-TEXT");
        CHECK_FALSE(engine->read_guard_context().selection_screen);
        // another screen number is another dynpro
        scene.info->ints[L"ScreenNumber"] = 1000;
        CHECK(engine->read_guard_context().selection_screen);
    }
    SECTION("a selection screen is proven every time") {
        GuardScene scene;
        auto* field = scene.usr_child(L"GuiTextField", L"txt%_S_TAB_%_APP_%-TEXT");
        auto engine = scene.engine();
        CHECK(engine->read_guard_context().selection_screen);
        field->strings[L"Id"] = std::wstring(kUsr) + L"/lbl[0,0]";
        CHECK_FALSE(engine->read_guard_context().selection_screen);
    }
    SECTION("a child whose id cannot be read leaves the screen unknown, so it is not remembered") {
        GuardScene scene;
        auto* child = scene.usr_child(L"GuiLabel", L"lbl[0,0]");
        child->strings[L"Id"] = L"";
        auto engine = scene.engine();
        CHECK_FALSE(engine->read_guard_context().selection_screen);
        child->strings[L"Id"] = std::wstring(kUsr) + L"/txt%_S_TAB_%_APP_%-TEXT";
        CHECK(engine->read_guard_context().selection_screen);
    }
    SECTION("without its program the screen has no key and nothing is remembered") {
        GuardScene scene;
        scene.info->strings[L"Program"] = L"";
        scene.usr_child(L"GuiLabel", L"lbl[0,0]");
        auto engine = scene.engine();
        CHECK_FALSE(engine->read_guard_context().selection_screen);
        scene.usr_child(L"GuiTextField", L"txt%_S_TAB_%_APP_%-TEXT");
        CHECK(engine->read_guard_context().selection_screen);
    }
}

TEST_CASE("engine guard context: the file dialog is read by its program and its own fields", "[engine][guard][export]") {
    GuardScene scene;
    scene.popup(L"Save File", L"SAPLSFES", 200);
    scene.popup_control(L"GuiCTextField", L"usr/ctxtDY_PATH", L"C:\\Users\\x\\Documents\\");
    scene.popup_control(L"GuiCTextField", L"usr/ctxtDY_FILENAME", L"export.txt");
    auto engine = scene.engine();
    const GuardContext c = engine->read_guard_context();
    CHECK(c.popup_title == "Save File");
    CHECK(c.popup_program == "SAPLSFES");
    CHECK(c.popup_screen == "200");
    REQUIRE(control(c, "usr/ctxtDY_PATH"));
    REQUIRE(control(c, "usr/ctxtDY_FILENAME"));
    CHECK(*control(c, "usr/ctxtDY_FILENAME") == "export.txt");
    CHECK(read_only_vkey_rule(0, 1, c).empty());   // Enter generates the local file
    CHECK(matched_read_only_rule("GuiButton", "Generate", "Create new file (Enter)", "wnd[1]/tbar[0]/btn[0]", c).empty());
    // the popup's Info is not wnd[0]'s: no screen is remembered while it is open
    CHECK_FALSE(c.selection_screen);
}

TEST_CASE("engine guard context: the Export as dialog and its destination", "[engine][guard][export]") {
    const std::wstring sub = L"usr/ssubSUB_CONFIGURATION:SAPLSALV_GUI_CUL_EXPORT_AS:0512/";
    SECTION("to a local file") {
        GuardScene scene;
        scene.popup(L"Export as", L"SAPLSALV_GUI_CUL_CONFIGURATION", 1000);
        scene.popup_control(L"GuiTextField", sub + L"txtGS_EXPORT-FILE_NAME", L"EXPORT_20261223_104013");
        scene.popup_control(L"GuiComboBox", sub + L"cmbGS_EXPORT-DESTINATION", L"Local                ");
        auto engine = scene.engine();
        const GuardContext c = engine->read_guard_context();
        CHECK(c.popup_screen == "1000");
        CHECK(read_only_vkey_rule(20, 1, c).empty());   // Shift+F8: Export to...
    }
    SECTION("to another destination") {
        GuardScene scene;
        scene.popup(L"Export as", L"SAPLSALV_GUI_CUL_CONFIGURATION", 1000);
        scene.popup_control(L"GuiTextField", sub + L"txtGS_EXPORT-FILE_NAME", L"EXPORT_20261223_104013");
        scene.popup_control(L"GuiComboBox", sub + L"cmbGS_EXPORT-DESTINATION", L"Business Workplace");
        auto engine = scene.engine();
        CHECK(read_only_vkey_rule(20, 1, engine->read_guard_context()) == "vkey:20");
    }
    SECTION("its destination cannot be found") {
        GuardScene scene;
        scene.popup(L"Export as", L"SAPLSALV_GUI_CUL_CONFIGURATION", 1000);
        scene.popup_control(L"GuiTextField", sub + L"txtGS_EXPORT-FILE_NAME", L"x");
        auto engine = scene.engine();
        CHECK(read_only_vkey_rule(20, 1, engine->read_guard_context()) == "vkey:20");
    }
}

TEST_CASE("engine guard context: another popup costs no lookups and gets no export answers", "[engine][guard][export]") {
    GuardScene scene;
    scene.popup(L"Save Layout", L"SAPLSLVC_DIALOG", 501);
    // the same field names on this popup are not looked up: its program is no export dialog
    scene.popup_control(L"GuiCTextField", L"usr/ctxtDY_PATH", L"C:\\x");
    scene.popup_control(L"GuiCTextField", L"usr/ctxtDY_FILENAME", L"a.txt");
    auto engine = scene.engine();
    const GuardContext c = engine->read_guard_context();
    CHECK(c.popup_program == "SAPLSLVC_DIALOG");
    CHECK(c.popup_controls.empty());
    CHECK(read_only_vkey_rule(0, 1, c) == "vkey:0");
}

TEST_CASE("engine guard context: the legacy guard reads nothing", "[engine][guard]") {
    GuardScene scene;
    scene.popup(L"Save File", L"SAPLSFES", 200);
    auto engine = scene.engine();
    set_guard_mode(GuardMode::Legacy);
    const GuardContext c = engine->read_guard_context();
    set_guard_mode(GuardMode::Strict);
    CHECK(c.mode == GuardMode::Legacy);
    CHECK(c.popup_program.empty());
    CHECK(c.language == GuardLanguage::Unknown);
}

// ComAutomationEngine::check_action_preconditions (crew review 2026-12-23, F8): an action below a modal popup is
// refused, and under the popup check an active window that cannot be read leaves the guard not knowing which window
// it judges.
TEST_CASE("engine preconditions: an action below a modal popup is refused", "[engine][guard][popup]") {
    GuardScene scene;
    scene.popup(L"Save list in file...", L"SAPLSPO5", 100);
    auto engine = scene.engine();
    const auto below = engine->check_action_preconditions("wnd[0]/tbar[0]/btn[11]", true);
    REQUIRE(below);
    CHECK(below->error["code"] == "POPUP_OPEN");
    CHECK(below->error["popup"]["window"] == "wnd[1]");
    CHECK(below->error["popup"]["title"] == "Save list in file...");
    CHECK(below->error["target"] == "wnd[0]/tbar[0]/btn[11]");
    // the popup's own elements, and targets that follow the active window, pass
    CHECK_FALSE(engine->check_action_preconditions("wnd[1]/tbar[0]/btn[0]", true));
    CHECK_FALSE(engine->check_action_preconditions("@active/tbar[0]/btn[0]", true));
    CHECK_FALSE(engine->check_action_preconditions("", true));
    // without the popup check (write mode decides itself) nothing is refused
    CHECK_FALSE(engine->check_action_preconditions("wnd[0]/tbar[0]/btn[11]", false));
}

TEST_CASE("engine preconditions: the main window active lets wnd[0] actions run", "[engine][guard][popup]") {
    GuardScene scene;
    auto engine = scene.engine();
    CHECK_FALSE(engine->check_action_preconditions("wnd[0]/tbar[0]/btn[3]", true));
    CHECK_FALSE(engine->check_action_preconditions("", true));
}

TEST_CASE("engine preconditions: an active window that cannot be read is unknown for every target",
          "[engine][guard][popup]") {
    SECTION("its id reads empty") {
        GuardScene scene;
        auto* popup = scene.popup(L"Post document?", L"SAPLSPO1", 300);
        popup->strings[L"Id"] = L"";
        auto engine = scene.engine();
        for (const char* target : {"", "@active/tbar[0]/btn[0]", "wnd[0]/tbar[0]/btn[11]", "wnd[1]/usr/btnSPOP-OPTION1"}) {
            INFO(target);
            const auto r = engine->check_action_preconditions(target, true);
            REQUIRE(r);
            CHECK(r->error["code"] == "POPUP_STATE_UNKNOWN");
            CHECK(r->error["target"] == target);
        }
        // write mode does not ask
        CHECK_FALSE(engine->check_action_preconditions("", false));
    }
    SECTION("there is no active window") {
        GuardScene scene;
        auto engine = scene.engine();
        scene.session->dispatches.erase(L"ActiveWindow");
        const auto r = engine->check_action_preconditions("@active/tbar[0]/btn[0]", true);
        REQUIRE(r);
        CHECK(r->error["code"] == "POPUP_STATE_UNKNOWN");
    }
}
