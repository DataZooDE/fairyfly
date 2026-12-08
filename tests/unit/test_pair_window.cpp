// The link tray's pairing window (include/tray/pair_window.h): its steps, its texts and the account check it shows,
// without a window and without a network (the pairing itself: test_link_console.cpp).
#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <string>

#include "include/link/link_runner.h"
#include "include/tray/pair_window.h"
#include "link_state.hpp"
#include "qr.hpp"

using namespace fairyfly::tray;
using Catch::Matchers::ContainsSubstring;
using Catch::Matchers::EndsWith;
using Catch::Matchers::StartsWith;
using fairyfly::Result;

namespace {
fairyfly::link::PairShown sample_shown() {
    fairyfly::link::PairShown s;
    s.gateway = "https://fairyfly.io";
    s.link = "https://fairyfly.io/p#p1.secret";
    s.code = "QX7-K9M";
    s.match = "048 213";
    s.expires_in = 600;
    s.qr = ffy::qr::encode(s.link);
    return s;
}
Result failed(const std::string& code, const std::string& message = "boom") { return Result::fail(code, message); }
}  // namespace

TEST_CASE("pair window: https://fairyfly.io is prefilled, FAIRYFLY_LINK_GATEWAY replaces it", "[tray][pair]") {
    CHECK(initial_pair_model("").address == "https://fairyfly.io");
    CHECK(initial_pair_model("https://gw.acme.example").address == "https://gw.acme.example");
    CHECK(initial_pair_model("").stage == PairStage::Address);
    CHECK_FALSE(initial_pair_model("").busy());
}

TEST_CASE("pair window: Pair checks the address like `link pair` and keeps the stage on a bad one", "[tray][pair]") {
    auto m = initial_pair_model("");
    auto problem = m.start("http://evil.example");
    REQUIRE(problem);
    CHECK_THAT(*problem, ContainsSubstring("https://fairyfly.io"));
    CHECK(m.stage == PairStage::Address);

    CHECK_FALSE(m.start("  https://gw.acme.example/  "));   // trimmed, trailing slash dropped
    CHECK(m.address == "https://gw.acme.example");
    CHECK(m.stage == PairStage::Contacting);
    CHECK(m.busy());
    CHECK(m.start("https://fairyfly.io"));   // one pairing at a time

    auto empty = initial_pair_model("");
    CHECK_FALSE(empty.start(""));   // an emptied field: the default service
    CHECK(empty.address == "https://fairyfly.io");
}

TEST_CASE("pair window: contacting, the code and the number, the account check, done", "[tray][pair]") {
    auto m = initial_pair_model("");
    REQUIRE_FALSE(m.start("https://fairyfly.io"));
    m.contacting("https://fairyfly.io");
    CHECK(pair_status_text(m) == "Contacting https://fairyfly.io\xE2\x80\xA6");

    m.showing(sample_shown());
    CHECK(m.stage == PairStage::Showing);
    CHECK_THAT(pair_status_text(m), ContainsSubstring("Scan this code with your phone"));
    CHECK(pair_code_text(m.shown) == "Or open https://fairyfly.io/pair and type the code QX7-K9M");
    CHECK(pair_number_text(m.shown) == "Number to type on the phone: 048 213");
    CHECK(pair_hint_text(m.shown) == "Only approve on your own phone. The code expires in 10 minutes.");
    CHECK(m.shown.qr.size > 0);

    m.confirming("This desktop will act for pat@acme.example");
    CHECK(m.stage == PairStage::Confirming);
    CHECK(m.busy());

    Result ok = Result::ok({{"account", "pat@acme.example"}, {"organisation", "Acme Purchasing"},
                            {"next", "nothing: the link tray connects by itself now"}});
    m.finished(ok);
    CHECK(m.stage == PairStage::Done);
    CHECK(m.paired_text == "Paired with Acme Purchasing (pat@acme.example). The cloud link connects now.");
    CHECK_FALSE(m.busy());
}

TEST_CASE("pair window: the success text says what happens next", "[tray][pair]") {
    CHECK_THAT(pair_success_text(Result::ok({{"account", "a@b.example"}, {"organisation", "Org"},
                                             {"next", "a link for this desktop is already running with the previous pairing: quit it"}})),
               ContainsSubstring("still uses the previous pairing"));
    CHECK_THAT(pair_success_text(Result::ok({{"account", "a@b.example"}, {"next", "the Start-menu entry \"fairyfly\""}})),
               StartsWith("Paired with a@b.example. Start the cloud link"));
    CHECK_THAT(pair_success_text(Result::ok(nlohmann::json::object())), StartsWith("Paired."));
}

TEST_CASE("pair window: failures in plain words, Try again goes back to the address", "[tray][pair]") {
    auto m = initial_pair_model("");
    REQUIRE_FALSE(m.start("https://fairyfly.io"));
    m.showing(sample_shown());
    m.finished(failed("PAIRING_EXPIRED", "pairing expired - start again with: fairyfly link pair --gateway https://fairyfly.io"));
    CHECK(m.stage == PairStage::Failed);
    CHECK_THAT(pair_status_text(m), ContainsSubstring("expired"));
    CHECK_THAT(pair_status_text(m), ContainsSubstring("Try again"));
    CHECK_THAT(pair_status_text(m), !ContainsSubstring("fairyfly link pair"));   // no console command in the window

    m.retry();
    CHECK(m.stage == PairStage::Address);
    CHECK(m.address == "https://fairyfly.io");
    CHECK(m.shown.code.empty());
    CHECK(m.error.empty());

    CHECK_THAT(pair_error_text(failed("PAIRING_NOT_CONFIRMED")), ContainsSubstring("nothing was saved"));
    CHECK_THAT(pair_error_text(failed("PAIRING_CANCELLED")), ContainsSubstring("nothing was saved"));
    CHECK_THAT(pair_error_text(failed("PAIRING_FAILED", "connection refused")), ContainsSubstring("connection refused"));
    CHECK_THAT(pair_error_text(failed("PAIRING_FAILED", "connection refused")), ContainsSubstring("Network / proxy"));

    auto idle = initial_pair_model("");
    idle.retry();   // only after a failure
    CHECK(idle.stage == PairStage::Address);
}

TEST_CASE("pair window: the account check has libffl's words without the console prompt", "[tray][pair][link]") {
    ffy::link::State st;
    st.email = "pat@acme.example";
    st.email_verified = true;
    st.provider = "google";
    st.tenant = "t-1";
    st.tenant_name = "Acme Purchasing";
    const std::string text = fairyfly::link::pairing_confirmation_text(st);
    CHECK_THAT(text, StartsWith("This desktop will act for pat@acme.example (address verified by Google)"));
    CHECK_THAT(text, ContainsSubstring("in the organisation \"Acme Purchasing\" (id t-1)"));
    CHECK_THAT(text, EndsWith("If this is not your own account, answer no."));
    CHECK_THAT(text, !ContainsSubstring("Type yes"));

    st.email_verified = false;
    CHECK_THAT(fairyfly::link::pairing_confirmation_text(st), ContainsSubstring("WARNING: only continue if YOU just approved"));
}
