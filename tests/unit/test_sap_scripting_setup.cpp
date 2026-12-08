// SAP GUI Scripting settings and the offer to fix them (include/sap_scripting_setup.h), with a fake registry.
#include <catch2/catch_test_macros.hpp>

#include <map>
#include <string>
#include <vector>

#include "include/sap_scripting_setup.h"
#include "include/tray/tray.h"

using namespace fairyfly::scripting;

namespace {

struct FakeRegistry : Registry {
    std::map<std::string, std::uint32_t> hkcu;
    std::map<std::string, std::vector<std::uint32_t>> hklm;
    std::vector<std::string> writes;   // "name=value", HKCU only (there is no HKLM writer)
    bool fail_writes = false;

    std::optional<std::uint32_t> user_value(const std::string& name) override {
        const auto it = hkcu.find(name);
        if (it == hkcu.end()) return std::nullopt;
        return it->second;
    }
    std::vector<std::uint32_t> machine_values(const std::string& name) override {
        const auto it = hklm.find(name);
        return it == hklm.end() ? std::vector<std::uint32_t>{} : it->second;
    }
    bool set_user_value(const std::string& name, std::uint32_t value) override {
        if (fail_writes) return false;
        writes.push_back(name + "=" + std::to_string(value));
        hkcu[name] = value;
        return true;
    }
};

struct FakeSettings : fairyfly::tray::TraySettings {
    std::map<std::string, std::string> values;
    std::optional<std::string> get(const std::string& name) override {
        const auto it = values.find(name);
        if (it == values.end()) return std::nullopt;
        return it->second;
    }
    bool set(const std::string& name, const std::string& value) override {
        values[name] = value;
        return true;
    }
};

FakeRegistry fine() {
    FakeRegistry r;
    r.hkcu = {{kUserScripting, 1}, {kWarnOnAttach, 0}, {kWarnOnConnection, 0}};
    return r;
}

bool has(const std::string& text, const std::string& part) { return text.find(part) != std::string::npos; }

}  // namespace

TEST_CASE("scripting: detection", "[scripting]") {
    SECTION("all fine") {
        auto r = fine();
        CHECK_FALSE(inspect(r).needs_fix());
    }
    SECTION("nothing in the registry: SAP's defaults, scripting on, both warnings on") {
        FakeRegistry r;
        const State s = inspect(r);
        CHECK_FALSE(s.scripting_off);
        CHECK(s.warn_on_attach);
        CHECK(s.warn_on_connection);
        CHECK(s.needs_fix());
        CHECK(s.fixable());
    }
    SECTION("switched off for the user") {
        auto r = fine();
        r.hkcu[kUserScripting] = 0;
        const State s = inspect(r);
        CHECK(s.scripting_off);
        CHECK_FALSE(s.locked_by_admin);
        CHECK(s.fixable());
    }
    SECTION("HKCU beats HKLM for the warnings") {
        auto r = fine();
        r.hklm[kWarnOnAttach] = {1};
        CHECK_FALSE(inspect(r).warn_on_attach);
        r.hkcu.erase(kWarnOnAttach);
        CHECK(inspect(r).warn_on_attach);
        r.hklm[kWarnOnAttach] = {0};
        CHECK_FALSE(inspect(r).warn_on_attach);
        r.hklm[kWarnOnAttach] = {0, 1};   // the 64-bit and the 32-bit view disagree: on
        CHECK(inspect(r).warn_on_attach);
    }
    SECTION("HKLM UserScripting 0 locks it, whatever HKCU says") {
        auto r = fine();
        r.hklm[kUserScripting] = {1, 0};
        const State s = inspect(r);
        CHECK(s.locked_by_admin);
        CHECK(s.scripting_off);
        CHECK_FALSE(s.fixable());
    }
}

TEST_CASE("scripting: the fix writes HKCU only, only what is needed", "[scripting]") {
    FakeRegistry r;
    r.hkcu[kUserScripting] = 0;
    r.hkcu[kWarnOnConnection] = 0;
    const FixResult f = apply_fix(r, true);
    CHECK(f.ok);
    CHECK(r.writes == std::vector<std::string>{"UserScripting=1", "WarnOnAttach=0"});
    CHECK_FALSE(inspect(r).needs_fix());
    CHECK(has(f.message, "Restart SAP Logon"));
    CHECK(has(f.message, "sapgui/user_scripting"));
}

TEST_CASE("scripting: locked by IT or the Store package: nothing is written", "[scripting]") {
    SECTION("locked") {
        FakeRegistry r;
        r.hklm[kUserScripting] = {0};
        const FixResult f = apply_fix(r, true);
        CHECK_FALSE(f.ok);
        CHECK(r.writes.empty());
        CHECK(has(f.message, "IT"));
        CHECK(has(offer_text(inspect(r), true), "IT"));
    }
    SECTION("Store package") {
        FakeRegistry r;
        const FixResult f = apply_fix(r, false);
        CHECK_FALSE(f.ok);
        CHECK(r.writes.empty());
        CHECK(has(f.message, "Accessibility & Scripting"));
        CHECK(has(offer_text(inspect(r), false), "Enable scripting"));
    }
    SECTION("write fails") {
        FakeRegistry r;
        r.fail_writes = true;
        const FixResult f = apply_fix(r, true);
        CHECK_FALSE(f.ok);
        CHECK(has(f.message, "could not be saved"));
    }
}

TEST_CASE("scripting: the texts", "[scripting]") {
    FakeRegistry r;
    r.hkcu[kUserScripting] = 0;
    const State s = inspect(r);
    const std::string q = offer_text(s, true);
    CHECK(has(q, "every program that scripts SAP GUI"));   // the warnings go for other scripts too (crew review)
    CHECK(has(q, "Turn on SAP GUI Scripting for your Windows user and switch off the two warnings?"));
    CHECK(has(q, "sapgui/user_scripting"));
    CHECK(has(q, "Restart SAP Logon"));
    CHECK(has(q, "UserScripting = 1"));
    CHECK(has(call_hint(s, true, false), "sapgui/user_scripting"));
    CHECK(has(call_hint(s, true, false), "dialog on the desktop"));
    CHECK(has(call_hint(s, false, true), "restart SAP Logon"));
    auto ok = fine();
    CHECK(call_hint(inspect(ok), false, false).empty());
}

TEST_CASE("scripting: the offer's rules", "[scripting]") {
    auto registry = std::make_shared<FakeRegistry>();
    auto settings = std::make_shared<FakeSettings>();
    int asked = 0, informed = 0;
    bool answer = false;
    Offer::Services services;
    services.registry = registry;
    services.settings = settings;
    services.ask = [&](const std::string&, const std::string&) { ++asked; return answer; };
    services.inform = [&](const std::string&, const std::string&) { ++informed; };

    SECTION("fine: nobody is asked") {
        *registry = fine();
        Offer offer(services);
        CHECK(offer.offer(Offer::Trigger::TrayStart) == Offer::Outcome::NotNeeded);
        CHECK(asked == 0);
    }
    SECTION("a No at a tray start is remembered; a failing call still asks once per process") {
        Offer first(services);
        CHECK(first.offer(Offer::Trigger::TrayStart) == Offer::Outcome::Declined);
        CHECK(settings->values[kOfferDeclinedSetting] == "1");
        CHECK(first.offer(Offer::Trigger::TrayStart) == Offer::Outcome::Skipped);
        Offer next_start(services);
        CHECK(next_start.offer(Offer::Trigger::TrayStart) == Offer::Outcome::Skipped);
        CHECK(asked == 1);
        CHECK(next_start.offer(Offer::Trigger::CallFailed) == Offer::Outcome::Declined);
        CHECK(next_start.offer(Offer::Trigger::CallFailed) == Offer::Outcome::Skipped);
        CHECK(asked == 2);
        CHECK(registry->writes.empty());
    }
    SECTION("yes writes and tells the person to restart SAP Logon") {
        answer = true;
        Offer offer(services);
        CHECK(offer.offer(Offer::Trigger::CallFailed) == Offer::Outcome::Fixed);
        CHECK(registry->writes.size() == 2);
        CHECK(informed == 1);
        CHECK_FALSE(inspect(*registry).needs_fix());
    }
    SECTION("locked: told, never asked, never written") {
        registry->hklm[kUserScripting] = {0};
        answer = true;
        Offer offer(services);
        CHECK(offer.offer(Offer::Trigger::TrayStart) == Offer::Outcome::Informed);
        CHECK(asked == 0);
        CHECK(informed == 1);
        CHECK(registry->writes.empty());
    }
    SECTION("the Store package: told what to switch, never written") {
        services.can_write = false;
        answer = true;
        Offer offer(services);
        CHECK(offer.offer(Offer::Trigger::CallFailed) == Offer::Outcome::Informed);
        CHECK(asked == 0);
        CHECK(registry->writes.empty());
    }
    SECTION("one question at a time") {
        Offer* self = nullptr;
        Offer::Outcome nested = Offer::Outcome::NotNeeded;
        services.ask = [&](const std::string&, const std::string&) {
            nested = self->offer(Offer::Trigger::CallFailed);
            return false;
        };
        Offer offer(services);
        self = &offer;
        CHECK(offer.offer(Offer::Trigger::TrayStart) == Offer::Outcome::Declined);
        CHECK(nested == Offer::Outcome::Busy);
    }
}

TEST_CASE("scripting: which failures the client settings may explain", "[scripting]") {
    CHECK(failure_may_be_scripting("NO_SESSIONS", false));
    CHECK(failure_may_be_scripting("SAP_STARTUP_NOT_READY", false));
    CHECK(failure_may_be_scripting("SESSION_NOT_READY", false));
    CHECK(failure_may_be_scripting("SAP_LOGON_NOT_RUNNING", true));
    CHECK_FALSE(failure_may_be_scripting("SAP_LOGON_NOT_RUNNING", false));   // SAP Logon simply is not started
    CHECK_FALSE(failure_may_be_scripting("READ_ONLY_REFUSED", true));
    CHECK(has(server_disabled_hint(), "sapgui/user_scripting"));
}
