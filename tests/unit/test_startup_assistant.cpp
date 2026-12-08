// The windows that ask the person at the desktop for what an automatic SAP startup is missing
// (include/startup_assistant.h), the SAP Logon entry discovery (include/sap_logon_entries.h) and how the MCP
// dispatcher uses them. No UI: the windows are a fake Prompter.
#include <catch2/catch_test_macros.hpp>

#include <atomic>
#include <future>
#include <thread>

#include <spdlog/sinks/ringbuffer_sink.h>
#include <spdlog/spdlog.h>

#include "include/credential_store.h"
#include "include/mcp/dispatcher.h"
#include "include/sap_logon_entries.h"
#include "include/startup_assistant.h"

using namespace fairyfly;
using startup::Answer;
using startup::Assistant;
using startup::AssistantOptions;
using startup::AssistantServices;
using startup::CredentialAnswer;
using json = nlohmann::json;

namespace {

constexpr const char* kSecret = "Pa55-w0rd-never-logged";

struct FakePrompter : startup::Prompter {
    Answer default_answer = Answer::Given;
    std::string choose = "Bigfox";
    Answer credentials_answer = Answer::Given;
    std::string client = "100", user = "DEVELOPER", language = "de";
    std::string password = kSecret;
    int asked_default = 0, asked_credentials = 0;
    std::vector<std::string> shown_entries;
    CredentialAnswer shown_known;
    std::string shown_connection;
    std::function<void()> while_open;   // runs while the "window" is open

    Answer choose_connection(const std::vector<std::string>& entries, std::chrono::seconds, const std::function<bool()>&,
                             std::string& chosen) override {
        ++asked_default;
        shown_entries = entries;
        if (while_open) while_open();
        if (default_answer == Answer::Given) chosen = choose;
        return default_answer;
    }
    Answer ask_credentials(const std::string& connection, const CredentialAnswer& known, std::chrono::seconds,
                           const std::function<bool()>&, CredentialAnswer& answer) override {
        ++asked_credentials;
        shown_connection = connection;
        shown_known.client = known.client;
        shown_known.user = known.user;
        shown_known.language = known.language;
        if (while_open) while_open();
        if (credentials_answer != Answer::Given) return credentials_answer;
        answer.client = client;
        answer.user = user;
        answer.language = language;
        answer.password = cred::SecretBuffer(std::string(password));
        return Answer::Given;
    }
};

struct Rig {
    std::shared_ptr<FakePrompter> prompter = std::make_shared<FakePrompter>();
    cred::InMemoryCredentialStore store;
    std::string saved_default;
    bool save_fails = false;
    std::chrono::steady_clock::time_point now = std::chrono::steady_clock::now();
    AssistantOptions options;

    std::shared_ptr<Assistant> make() {
        AssistantServices s;
        s.logon_entries = [] { return std::vector<std::string>{"Bigfox", "S4H [Prod]"}; };
        s.current_default = [this] { return saved_default; };
        s.save_default = [this](const std::string& name) {
            if (save_fails) return Result::fail("SAP_STARTUP_CONFIG_SAVE_FAILED", "Could not save");
            saved_default = name;
            return Result::ok({{"default_connection", name}});
        };
        s.store = [this] { return &store; };
        return std::make_shared<Assistant>(prompter, std::move(s), options, [this] { return now; });
    }
};

std::string joined(const startup::Resolution& r) {
    std::string all;
    for (const auto& h : r.hints) all += h + "\n";
    return all;
}

// Routes the default logger into memory for one test and restores it afterwards.
struct CapturedLog {
    std::shared_ptr<spdlog::sinks::ringbuffer_sink_mt> sink = std::make_shared<spdlog::sinks::ringbuffer_sink_mt>(64);
    std::shared_ptr<spdlog::logger> previous = spdlog::default_logger();
    CapturedLog() {
        auto logger = std::make_shared<spdlog::logger>("captured", sink);
        logger->set_level(spdlog::level::trace);
        spdlog::set_default_logger(logger);
    }
    ~CapturedLog() { spdlog::set_default_logger(previous); }
    std::string text() const {
        std::string all;
        for (const auto& line : sink->last_formatted()) all += line;
        return all;
    }
};

}  // namespace

TEST_CASE("The default SAP system is asked once and saved as `session default` does", "[startup][assistant]") {
    Rig rig;
    auto assistant = rig.make();
    const auto r = assistant->choose_default({});
    CHECK(r.resolved);
    CHECK(rig.saved_default == "Bigfox");
    CHECK(rig.prompter->shown_entries == std::vector<std::string>{"Bigfox", "S4H [Prod]"});
    // saved: a second call does not ask again
    CHECK(assistant->choose_default({}).resolved);
    CHECK(rig.prompter->asked_default == 1);
}

TEST_CASE("An unanswered or declined window returns hints naming the desktop and the CLI command", "[startup][assistant]") {
    Rig rig;
    rig.prompter->default_answer = Answer::TimedOut;
    auto assistant = rig.make();
    const auto timed_out = assistant->choose_default({});
    CHECK_FALSE(timed_out.resolved);
    CHECK(rig.saved_default.empty());
    CHECK(joined(timed_out).find("answer the fairyfly window on the desktop") != std::string::npos);
    CHECK(joined(timed_out).find("fairyfly session default NAME") != std::string::npos);

    // no second window within the cooldown: an assistant cannot flood the desktop
    const auto again = assistant->choose_default({});
    CHECK_FALSE(again.resolved);
    CHECK(rig.prompter->asked_default == 1);
    CHECK(joined(again).find("does not ask again") != std::string::npos);
    // after the cooldown it asks again
    rig.now += rig.options.cooldown + std::chrono::seconds(1);
    rig.prompter->default_answer = Answer::Declined;
    const auto declined = assistant->choose_default({});
    CHECK(rig.prompter->asked_default == 2);
    CHECK(joined(declined).find("closed the fairyfly window") != std::string::npos);

    Rig locked;
    locked.prompter->default_answer = Answer::Unavailable;
    const auto unavailable = locked.make()->choose_default({});
    CHECK(joined(unavailable).find("locked") != std::string::npos);
    CHECK(locked.make()->choose_default({}).hints.size() == 1);   // no cooldown for a locked screen: asks again
}

TEST_CASE("A default that cannot be saved is not reported as resolved", "[startup][assistant]") {
    Rig rig;
    rig.save_fails = true;
    const auto r = rig.make()->choose_default({});
    CHECK_FALSE(r.resolved);
    CHECK(joined(r).find("could not be saved") != std::string::npos);
}

TEST_CASE("Only one startup window at a time; a concurrent call is told at once and never waits", "[startup][assistant]") {
    Rig rig;
    auto assistant = rig.make();
    std::promise<void> opened, release;
    auto release_future = release.get_future().share();
    std::atomic<int> opened_count{0};
    // immutable for the whole test: the first window blocks until released, no other window may open
    rig.prompter->while_open = [&] {
        if (opened_count++ == 0) {
            opened.set_value();
            release_future.wait();
        }
    };
    auto first = std::async(std::launch::async, [&] { return assistant->choose_default({}); });
    opened.get_future().wait();   // the first window is open now
    const auto concurrent = assistant->choose_default({});
    CHECK_FALSE(concurrent.resolved);
    CHECK(joined(concurrent).find("Another fairyfly window") != std::string::npos);
    const auto other_kind = assistant->ask_credentials("Bigfox", {});   // one window at a time, of any kind
    CHECK(joined(other_kind).find("Another fairyfly window") != std::string::npos);
    release.set_value();
    CHECK(first.get().resolved);
    CHECK(opened_count == 1);
    CHECK(assistant->choose_default({}).resolved);   // saved meanwhile: no second window
    CHECK(rig.prompter->asked_default == 1);
}

TEST_CASE("A window the call cancelled also starts the cooldown", "[startup][assistant]") {
    for (const auto answer : {Answer::Stopped, Answer::Declined, Answer::TimedOut}) {
        Rig rig;
        rig.prompter->default_answer = answer;
        rig.prompter->credentials_answer = answer;
        auto assistant = rig.make();
        CHECK_FALSE(assistant->choose_default({}).resolved);
        CHECK_FALSE(assistant->ask_credentials("Bigfox", {}).resolved);
        CHECK(joined(assistant->choose_default({})).find("does not ask again") != std::string::npos);
        CHECK(joined(assistant->ask_credentials("Bigfox", {})).find("does not ask again") != std::string::npos);
        CHECK(rig.prompter->asked_default == 1);
        CHECK(rig.prompter->asked_credentials == 1);
        rig.now += rig.options.cooldown + std::chrono::seconds(1);
        rig.prompter->default_answer = Answer::Given;
        CHECK(assistant->choose_default({}).resolved);
        CHECK(rig.prompter->asked_default == 2);
    }
}

TEST_CASE("SAP logon details are stored as `credentials set` does, and the password is never logged", "[startup][assistant][cred]") {
    CapturedLog log;
    Rig rig;
    auto assistant = rig.make();
    const auto r = assistant->ask_credentials("  Bigfox ", {});
    REQUIRE(r.resolved);
    const auto stored = rig.store.read("Bigfox");
    REQUIRE(stored);
    CHECK(stored->meta.client == "100");
    CHECK(stored->meta.username == "DEVELOPER");
    CHECK(stored->meta.language == "DE");
    CHECK(stored->password.utf8() == kSecret);
    CHECK(rig.prompter->shown_connection == "Bigfox");
    CHECK(log.text().find("Bigfox") != std::string::npos);
    CHECK(log.text().find(kSecret) == std::string::npos);
    CHECK(joined(r).find(kSecret) == std::string::npos);
    // complete now: not asked again
    CHECK(assistant->ask_credentials("Bigfox", {}).resolved);
    CHECK(rig.prompter->asked_credentials == 1);
}

TEST_CASE("An incomplete stored entry is prefilled without its password and repaired", "[startup][assistant][cred]") {
    Rig rig;
    cred::CredentialSummary meta;
    meta.username = "DEVELOPER";
    meta.client = "";   // the Credential Manager window dropped the client
    meta.language = "EN";
    rig.store.write("Bigfox", meta, cred::SecretBuffer(std::string("old")));
    rig.prompter->client = "200";
    const auto r = rig.make()->ask_credentials("Bigfox", {});
    REQUIRE(r.resolved);
    CHECK(rig.prompter->shown_known.user == "DEVELOPER");
    CHECK(rig.prompter->shown_known.client.empty());
    CHECK(rig.store.read("Bigfox")->meta.client == "200");
}

TEST_CASE("Invalid or declined SAP logon details store nothing", "[startup][assistant][cred]") {
    CapturedLog log;
    Rig rig;
    rig.prompter->client = "1";   // not three digits
    auto assistant = rig.make();
    const auto invalid = assistant->ask_credentials("Bigfox", {});
    CHECK_FALSE(invalid.resolved);
    CHECK_FALSE(rig.store.read("Bigfox"));
    CHECK(joined(invalid).find("three digits") != std::string::npos);
    CHECK(joined(invalid).find("fairyfly credentials set Bigfox --user USER --client CLIENT") != std::string::npos);

    Rig declined;
    declined.prompter->credentials_answer = Answer::Declined;
    auto other = declined.make();
    const auto no = other->ask_credentials("Bigfox", {});
    CHECK_FALSE(no.resolved);
    CHECK_FALSE(declined.store.read("Bigfox"));
    CHECK(other->ask_credentials("Bigfox", {}).hints.at(0).find("does not ask again") != std::string::npos);
    CHECK(declined.prompter->asked_credentials == 1);
    CHECK(log.text().find(kSecret) == std::string::npos);
}

TEST_CASE("The credentials form names the first problem", "[startup][assistant][cred]") {
    using startup::credential_form_problem;
    CHECK_FALSE(credential_form_problem("100", "DEV", "EN", false));
    CHECK_FALSE(credential_form_problem("100", "DEV", "", false));
    CHECK(credential_form_problem("10", "DEV", "EN", false)->find("client") != std::string::npos);
    CHECK(credential_form_problem("100", " ", "EN", false)->find("user") != std::string::npos);
    CHECK(credential_form_problem("100", "DEV", "EN", true)->find("password") != std::string::npos);
    CHECK(credential_form_problem("100", "DEV", "ENG", false)->find("language") != std::string::npos);
}

// ---- SAP Logon entries --------------------------------------------------------------------------------------------

TEST_CASE("SAP Logon entries come from the landscape file, its includes, else saplogon.ini", "[startup][saplogon]") {
    const std::string landscape = R"(<?xml version="1.0" encoding="UTF-8"?>
<Landscape updated="2026-11-01" version="1">
  <Includes><Include url="file:///C:/Share/SAP%20Global/SAPUILandscapeGlobal.xml" index="0"/>
            <Include url="https://example.invalid/remote.xml" index="1"/></Includes>
  <Services>
    <Service type="SAPGUI" uuid="a" name="S4H [Bigfox]" systemid="S4H" server="host:3200"/>
    <Service type="NWBC" uuid="b" name="Fiori launchpad"/>
    <Service type="SAPGUI" uuid="c" name="Dev &amp; Test" systemid="DEV"/>
  </Services>
</Landscape>)";
    CHECK(sap::landscape_entry_names(landscape) == std::vector<std::string>{"S4H [Bigfox]", "Dev & Test"});
    const auto includes = sap::landscape_includes(landscape);
    REQUIRE(includes.size() == 1);
    CHECK(includes[0].generic_string() == "C:/Share/SAP Global/SAPUILandscapeGlobal.xml");

    // commented-out entries are not listed; shares are never read (no Windows login sent to another server)
    CHECK(sap::landscape_entry_names(R"(<Services><!-- <Service type="SAPGUI" name="Old"/> --><Service type="SAPGUI" name="New"/></Services>)") ==
          std::vector<std::string>{"New"});
    CHECK(sap::landscape_includes(R"(<Include url="file://fileserver/share/global.xml"/><Include url="file:///D:/l.xml"/>)").size() == 1);

    const std::string ini = "[Description]\nItem2=Second\nItem1=First\n[Server]\nItem1=host\n";
    CHECK(sap::saplogon_ini_entry_names(ini) == std::vector<std::string>{"First", "Second"});

    std::map<std::string, std::string> files;
    const auto reader = [&](const std::filesystem::path& p) -> std::optional<std::string> {
        const auto it = files.find(p.generic_string());
        return it == files.end() ? std::nullopt : std::optional<std::string>(it->second);
    };
    const config::Environment env([](const char* name) { return std::string(name) == "APPDATA" ? "C:/Users/u/AppData/Roaming" : ""; });
    CHECK(sap::logon_entry_names(env, reader).empty());   // SAP Logon has no files: the window lets the person type
    files["C:/Users/u/AppData/Roaming/SAP/Common/saplogon.ini"] = ini;
    CHECK(sap::logon_entry_names(env, reader) == std::vector<std::string>{"First", "Second"});
    files["C:/Users/u/AppData/Roaming/SAP/Common/SAPUILandscape.xml"] = landscape;
    files["C:/Share/SAP Global/SAPUILandscapeGlobal.xml"] =
        R"(<Landscape><Services><Service type="SAPGUI" name="Global QA"/><Service type="SAPGUI" name="s4h [bigfox]"/></Services></Landscape>)";
    // the landscape wins over saplogon.ini; duplicates dropped case-insensitively; sorted
    CHECK(sap::logon_entry_names(env, reader) == std::vector<std::string>{"Dev & Test", "Global QA", "S4H [Bigfox]"});
}

// ---- the dispatcher -------------------------------------------------------------------------------------------------

namespace {

using Argv = std::vector<std::string>;

Result fail_with(const std::string& code, json extra = json::object()) {
    Result r = Result::fail(code, code);
    for (auto it = extra.begin(); it != extra.end(); ++it) r.error[it.key()] = it.value();
    return r;
}

bool has(const Argv& argv, const std::string& word) { return std::find(argv.begin(), argv.end(), word) != argv.end(); }

struct DispatchRig {
    Rig assistant;
    std::vector<Argv> calls;
    bool local_enabled = true;
    bool link_request = false, gateway_allowed = false;
    std::string http_peer;   ///< set: an HTTP call from this address
    std::function<Result(const Argv&)> handler = [](const Argv& argv) {
        if (argv.size() > 1 && argv[0] == "session" && argv[1] == "list")
            return Result::ok({{"connections", json::array()}, {"total_connections", 0}, {"total_sessions", 0}});
        if (argv.size() > 1 && argv[0] == "session" && argv[1] == "launch") return fail_with("CONNECTION_OPEN_FAILED");
        return fail_with("NO_CONNECTIONS");
    };

    mcp::ToolResult call(bool with_assistant) {
        mcp::CommandDispatcher d([this](const Argv& argv) { calls.push_back(argv); return handler(argv); }, mcp::Policy{},
                                 mcp::AuditHook{}, {});
        d.set_session_startup([this] { return startup::Policy{local_enabled, false, false, assistant.saved_default}; },
                              [](const startup::Policy&, const std::function<bool()>&) { return Result::ok(); });
        d.set_login_submit_guard_override([](std::function<Result(const std::string&)>) {});
        if (with_assistant) d.set_startup_assistant(assistant.make());
        mcp::CallContext ctx;
        ctx.request_id = 1;
        ctx.link_request = link_request;
        ctx.sap_startup_granted = gateway_allowed;
        if (!http_peer.empty()) {
            ctx.http = true;
            ctx.principal.remote_addr = http_peer;
        }
        return d.call_tool("gui_screen_read", json::object(), ctx);
    }
    bool launched(const std::string& name) const {
        return std::any_of(calls.begin(), calls.end(), [&](const Argv& a) { return has(a, "launch") && has(a, name); });
    }
};

std::string text_of(const mcp::ToolResult& r) { return r.content.at(0).at("text").get<std::string>(); }

}  // namespace

TEST_CASE("Tray startup asks for the missing default SAP system and continues with it", "[startup][assistant][mcp]") {
    DispatchRig rig;
    const auto result = rig.call(true);
    CHECK(rig.assistant.prompter->asked_default == 1);
    CHECK(rig.assistant.saved_default == "Bigfox");
    CHECK(rig.launched("Bigfox"));   // the startup continued with the chosen system
    CHECK(text_of(result).find("SAP_AUTOSTART_DEFAULT_MISSING") == std::string::npos);
}

TEST_CASE("Headless startup keeps SAP_AUTOSTART_DEFAULT_MISSING with the CLI hint", "[startup][assistant][mcp]") {
    DispatchRig rig;
    const auto result = rig.call(false);
    CHECK(result.is_error);
    CHECK(text_of(result).find("SAP_AUTOSTART_DEFAULT_MISSING") != std::string::npos);
    CHECK(text_of(result).find("fairyfly session default NAME") != std::string::npos);
    CHECK(rig.assistant.prompter->asked_default == 0);
}

TEST_CASE("An unanswered default window keeps the error code and says what to do", "[startup][assistant][mcp]") {
    DispatchRig rig;
    rig.assistant.prompter->default_answer = Answer::TimedOut;
    const auto result = rig.call(true);
    CHECK(result.is_error);
    CHECK(text_of(result).find("SAP_AUTOSTART_DEFAULT_MISSING") != std::string::npos);
    CHECK(text_of(result).find("answer the fairyfly window on the desktop") != std::string::npos);
    CHECK_FALSE(rig.launched("Bigfox"));
}

TEST_CASE("No startup window when startup is switched off locally or not allowed by the gateway", "[startup][assistant][mcp]") {
    DispatchRig rig;
    SECTION("a remote HTTP caller") {
        rig.http_peer = "198.51.100.20";
        rig.call(true);
    }
    SECTION("an HTTP caller on loopback is at this desktop") {
        rig.http_peer = "127.0.0.1";
        rig.call(true);
        CHECK(rig.assistant.prompter->asked_default == 1);
        return;
    }
    SECTION("switched off at the desktop") {
        rig.local_enabled = false;
        CHECK(text_of(rig.call(true)).find("SAP_AUTOSTART_DISABLED") != std::string::npos);
    }
    SECTION("the organisation does not allow it over the link") {
        rig.link_request = true;
        CHECK(text_of(rig.call(true)).find("SAP_AUTOSTART_ADMIN_DISABLED") != std::string::npos);
    }
    CHECK(rig.assistant.prompter->asked_default == 0);
}

TEST_CASE("Missing SAP logon details of the local default are asked and the login runs again", "[startup][assistant][mcp][cred]") {
    DispatchRig rig;
    rig.assistant.saved_default = "Bigfox";
    int logins = 0;
    std::string looked_up = "Bigfox";
    rig.handler = [&](const Argv& argv) {
        if (argv.size() > 1 && argv[0] == "session" && argv[1] == "list")
            return Result::ok({{"connections", json::array()}, {"total_connections", 0}, {"total_sessions", 0}});
        if (argv.size() > 1 && argv[0] == "session" && argv[1] == "launch")
            return Result::ok({{"connection_file_id", 7}, {"session_id", "/app/con[0]/ses[0]"}});
        if (argv.size() > 1 && argv[0] == "session" && argv[1] == "login") {
            ++logins;
            if (!rig.assistant.store.read(looked_up)) return fail_with("CREDENTIALS_NOT_FOUND", {{"connection", looked_up}});
            return fail_with("SAP_LOGIN_REQUIRED");
        }
        return fail_with("NO_CONNECTIONS");
    };
    SECTION("the local default: asked, stored, logged on again") {
        const auto result = rig.call(true);
        CHECK(rig.assistant.prompter->asked_credentials == 1);
        CHECK(rig.assistant.prompter->shown_connection == "Bigfox");
        CHECK(rig.assistant.store.read("Bigfox"));
        CHECK(logins == 2);
        CHECK(text_of(result).find(kSecret) == std::string::npos);
    }
    SECTION("another connection's name is never asked for") {
        looked_up = "Other";
        const auto result = rig.call(true);
        CHECK(rig.assistant.prompter->asked_credentials == 0);
        CHECK(text_of(result).find("CREDENTIALS_NOT_FOUND") != std::string::npos);
    }
    SECTION("a remote HTTP caller never opens a window on this desktop") {
        rig.http_peer = "203.0.113.7";
        const auto result = rig.call(true);
        CHECK(rig.assistant.prompter->asked_credentials == 0);
        CHECK(text_of(result).find(kSecret) == std::string::npos);
    }
    SECTION("headless: the error with the console command") {
        const auto result = rig.call(false);
        CHECK(rig.assistant.prompter->asked_credentials == 0);
        CHECK(text_of(result).find("CREDENTIALS_NOT_FOUND") != std::string::npos);
    }
}
