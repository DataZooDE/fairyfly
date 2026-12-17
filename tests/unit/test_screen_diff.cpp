// Screen diffs (2026-12-17): gui_screen_read changes_only sends what changed since the caller's previous read of the
// same screen. Pure: src/screen_diff.cpp.
#include <catch2/catch_test_macros.hpp>

#include "include/screen_diff.h"

#include <nlohmann/json.hpp>

using fairyfly::sap::ScreenReadCache;
using fairyfly::sap::diff_screen_reads;
using fairyfly::sap::screen_diff_markdown;
using fairyfly::sap::screen_read_identity;
using nlohmann::json;

namespace {

json field(const std::string& name, const std::string& text, bool changeable = true) {
    return {{"id", "wnd[0]/usr/txt" + name}, {"type", "GuiTextField"}, {"name", name}, {"text", text},
            {"changeable", changeable}, {"label", name + " label"}};
}

/// A read of VA02's overview with `n` fields F0..F(n-1) holding "v<i>".
json read_of(int n, const std::string& title = "Change Sales Order: Overview", const std::string& window = "wnd[0]") {
    json elements = json::array();
    for (int i = 0; i < n; ++i) elements.push_back(field("F" + std::to_string(i), "v" + std::to_string(i)));
    return {{"screen_id", "/app/con[0]/ses[0]/" + window}, {"title", title}, {"transaction", "VA02"},
            {"program", "SAPMV45A"}, {"screen_number", "4001"}, {"connection_id", 1}, {"compact", true},
            {"elements", elements}, {"hierarchy", {{"form_fields", elements}}}, {"element_count", n}};
}

json& element(json& read, int i) { return read["elements"][i]; }

const json* change_for(const json& diff, const std::string& id) {
    for (const auto& c : diff["changes"])
        if (c.value("id", "") == id) return &c;
    static const json missing = {{"op", "missing"}, {"element", json::object()}, {"table", json::object()}, {"nodes", json::object()}};
    return &missing;   // never null: a missing change fails the CHECK instead of crashing
}

}  // namespace

TEST_CASE("screen identity: window, transaction, title, program and screen", "[screen_diff]") {
    const json a = read_of(3);
    CHECK(screen_read_identity(a) == screen_read_identity(read_of(5)));   // contents do not matter
    CHECK(screen_read_identity(a) != screen_read_identity(read_of(3, "Change Sales Order: Item")));
    json other_screen = a;
    other_screen["screen_number"] = "4002";
    CHECK(screen_read_identity(a) != screen_read_identity(other_screen));
    CHECK(screen_read_identity(a) != screen_read_identity(read_of(3, "Change Sales Order: Overview", "wnd[1]")));
    json popup = read_of(2, "Save document", "wnd[1]");
    popup["main_screen"] = {{"transaction", "VA02"}, {"program", "SAPMV45A"}, {"screen_number", "4001"}};
    json popup_over_other = popup;
    popup_over_other["main_screen"]["screen_number"] = "4002";
    CHECK(screen_read_identity(popup) != screen_read_identity(popup_over_other));
    CHECK(screen_read_identity(json::object()).empty());   // no window: never diffed
}

TEST_CASE("diff: changed, added and removed elements by id", "[screen_diff]") {
    json before = read_of(10);
    json after = read_of(10);
    element(after, 2)["text"] = "new";
    after["elements"].erase(after["elements"].begin() + 9);
    after["elements"].push_back({{"id", "wnd[0]/usr/btnNEW"}, {"type", "GuiButton"}, {"text", "Copy"}});

    const auto diff = diff_screen_reads(before, after, {});
    REQUIRE(diff.has_value());
    CHECK((*diff)["changes_only"] == true);
    CHECK((*diff)["title"] == "Change Sales Order: Overview");   // the header stays
    CHECK((*diff)["connection_id"] == 1);
    CHECK_FALSE(diff->contains("elements"));
    CHECK_FALSE(diff->contains("hierarchy"));
    CHECK((*diff)["diff"]["changed"] == 1);
    CHECK((*diff)["diff"]["added"] == 1);
    CHECK((*diff)["diff"]["removed"] == 1);
    CHECK((*diff)["diff"]["unchanged"] == 8);

    const json* changed = change_for(*diff, "wnd[0]/usr/txtF2");
    REQUIRE((*changed)["op"] != "missing");
    CHECK((*changed)["op"] == "~");
    CHECK((*changed)["changes"]["text"]["from"] == "v2");
    CHECK((*changed)["changes"]["text"]["to"] == "new");
    CHECK((*changed)["label"] == "F2 label");   // context to act on it
    CHECK(change_for(*diff, "wnd[0]/usr/btnNEW")->at("op") == "+");
    CHECK(change_for(*diff, "wnd[0]/usr/btnNEW")->at("element")["text"] == "Copy");
    CHECK(change_for(*diff, "wnd[0]/usr/txtF9")->at("op") == "-");
}

TEST_CASE("diff: nothing changed is an empty diff, not a full read", "[screen_diff]") {
    const auto diff = diff_screen_reads(read_of(6), read_of(6), {});
    REQUIRE(diff.has_value());
    CHECK((*diff)["changes"].empty());
    CHECK((*diff)["diff"]["unchanged"] == 6);
}

TEST_CASE("diff: more than 60% changed sends the whole read", "[screen_diff]") {
    json after = read_of(10);
    for (int i = 0; i < 7; ++i) element(after, i)["text"] = "x";
    CHECK_FALSE(diff_screen_reads(read_of(10), after, {}).has_value());
    json fewer = read_of(10);
    for (int i = 0; i < 6; ++i) element(fewer, i)["text"] = "x";
    CHECK(diff_screen_reads(read_of(10), fewer, {}).has_value());
}

TEST_CASE("diff: values SAP set, not the caller, are marked set_by_sap", "[screen_diff]") {
    json after = read_of(5);
    element(after, 0)["text"] = "typed";
    element(after, 1)["text"] = "derived";
    const auto diff = diff_screen_reads(read_of(5), after, {"wnd[0]/usr/txtF0"});
    REQUIRE(diff.has_value());
    CHECK_FALSE(change_for(*diff, "wnd[0]/usr/txtF0")->contains("set_by_sap"));
    CHECK(change_for(*diff, "wnd[0]/usr/txtF1")->at("set_by_sap") == true);
}

TEST_CASE("diff: four or more fields that only switched editable fold into one entry", "[screen_diff]") {
    json before = read_of(12);
    json after = read_of(12);
    for (int i = 0; i < 5; ++i) element(after, i)["changeable"] = false;
    element(after, 6)["text"] = "kept apart";
    auto diff = diff_screen_reads(before, after, {});
    REQUIRE(diff.has_value());
    REQUIRE((*diff)["changes"].size() == 2);
    const json* folded = nullptr;
    for (const auto& c : (*diff)["changes"])
        if (c.contains("ids")) folded = &c;
    REQUIRE(folded);
    CHECK((*folded)["changeable"] == false);
    CHECK((*folded)["ids"].size() == 5);
    CHECK((*diff)["diff"]["changed"] == 6);

    json three = read_of(12);
    for (int i = 0; i < 3; ++i) element(three, i)["changeable"] = false;
    diff = diff_screen_reads(before, three, {});
    REQUIRE(diff.has_value());
    CHECK((*diff)["changes"].size() == 3);   // below the threshold: one entry each
}

TEST_CASE("diff: grid rows by row number, changed cells only", "[screen_diff]") {
    json grid = {{"id", "wnd[0]/usr/cntlGRID/shellcont/shell"}, {"type", "GuiShell"}, {"subtype", "GridView"},
                 {"table_data", {{"columns", {"VBELN", "NETWR"}}, {"row_offset", 0}, {"total_row_count", 6},
                                 {"rows", json::array({json::array({"1", "10"}), json::array({"2", "20"}), json::array({"3", "30"}),
                                                      json::array({"4", "40"}), json::array({"5", "50"}),
                                                      json::array({"6", "60"})})}}}};
    json before = read_of(4);
    before["elements"].push_back(grid);
    json after = before;
    after["elements"][4]["table_data"]["rows"][1][1] = "25";

    auto diff = diff_screen_reads(before, after, {});
    REQUIRE(diff.has_value());
    const json* g = change_for(*diff, "wnd[0]/usr/cntlGRID/shellcont/shell");
    REQUIRE(g);
    REQUIRE((*g)["table"]["rows_changed"].size() == 1);
    CHECK((*g)["table"]["rows_changed"][0]["row"] == 1);
    CHECK((*g)["table"]["rows_changed"][0]["cells"] == json{{"NETWR", "25"}});

    SECTION("a new page or other columns replace the table") {
        after["elements"][4]["table_data"]["row_offset"] = 6;
        diff = diff_screen_reads(before, after, {});
        REQUIRE(diff.has_value());
        CHECK(change_for(*diff, "wnd[0]/usr/cntlGRID/shellcont/shell")->at("table").contains("replaced"));
    }
    SECTION("rows added and removed") {
        json more = before;
        more["elements"][4]["table_data"]["rows"].push_back(json::array({"7", "70"}));
        diff = diff_screen_reads(before, more, {});
        REQUIRE(diff.has_value());
        CHECK(change_for(*diff, "wnd[0]/usr/cntlGRID/shellcont/shell")->at("table")["rows_added"][0]["row"] == 6);
        diff = diff_screen_reads(more, before, {});
        REQUIRE(diff.has_value());
        CHECK(change_for(*diff, "wnd[0]/usr/cntlGRID/shellcont/shell")->at("table")["rows_removed"] == 1);
    }
}

TEST_CASE("diff: tree nodes by key", "[screen_diff]") {
    json tree = {{"id", "wnd[0]/usr/cntlTREE/shellcont/shell"}, {"type", "GuiShell"}, {"subtype", "Tree"},
                 {"tree_nodes", {{{"key", "A"}, {"text", "Sales"}, {"path", "1"}},
                                 {{"key", "B"}, {"text", "Orders"}, {"path", "1\\1"}, {"hidden", true}}}}};
    json before = read_of(4);
    before["elements"].push_back(tree);
    json after = before;
    after["elements"][4]["tree_nodes"][1].erase("hidden");
    after["elements"][4]["tree_nodes"].push_back({{"key", "C"}, {"text", "Quotations"}, {"path", "1\\2"}});
    const auto diff = diff_screen_reads(before, after, {});
    REQUIRE(diff.has_value());
    const json* t = change_for(*diff, "wnd[0]/usr/cntlTREE/shellcont/shell");
    REQUIRE(t);
    CHECK((*t)["nodes"]["changed"][0]["key"] == "B");
    CHECK((*t)["nodes"]["added"][0]["key"] == "C");
}

TEST_CASE("cache: diffs only against the caller's previous read of the same screen", "[screen_diff]") {
    ScreenReadCache cache;
    const json first = read_of(8);
    CHECK(cache.answer("alice\n1", "opts", first, true) == first);   // nothing to diff against: the whole read

    json second = read_of(8);
    element(second, 0)["text"] = "changed";
    json answered = cache.answer("alice\n1", "opts", second, true);
    CHECK(answered["changes_only"] == true);
    CHECK(answered["diff"]["changed"] == 1);

    SECTION("another principal or other read options get the whole read") {
        CHECK(cache.answer("bob\n1", "opts", second, true) == second);
        CHECK(cache.answer("alice\n1", "other", second, true) == second);
    }
    SECTION("changes_only=false always answers the whole read (and is remembered)") {
        json third = second;
        element(third, 1)["text"] = "again";
        CHECK(cache.answer("alice\n1", "opts", third, false) == third);
        json fourth = third;
        element(fourth, 2)["text"] = "once more";
        answered = cache.answer("alice\n1", "opts", fourth, true);
        CHECK(answered["diff"]["changed"] == 1);   // against the third, not the second
    }
    SECTION("after a popup closes the main screen is diffed against its read before the popup") {
        json popup = read_of(2, "Save document", "wnd[1]");
        CHECK(cache.answer("alice\n1", "opts", popup, true) == popup);   // a new screen: whole read
        json back = second;
        element(back, 3)["text"] = "saved";
        answered = cache.answer("alice\n1", "opts", back, true);
        CHECK(answered["changes_only"] == true);
        CHECK(change_for(answered, "wnd[0]/usr/txtF3"));
    }
    SECTION("fills of the caller are not set_by_sap; the record is used once") {
        json third = second;
        element(third, 4)["text"] = "typed";
        cache.note_filled("alice\n1", {"wnd[0]/usr/txtF4"});
        answered = cache.answer("alice\n1", "opts", third, true);
        CHECK_FALSE(change_for(answered, "wnd[0]/usr/txtF4")->contains("set_by_sap"));
        json fourth = third;
        element(fourth, 4)["text"] = "by SAP";
        answered = cache.answer("alice\n1", "opts", fourth, true);
        CHECK(change_for(answered, "wnd[0]/usr/txtF4")->at("set_by_sap") == true);
    }
}

TEST_CASE("cache: bounded per scope and in scopes", "[screen_diff]") {
    ScreenReadCache cache(3, 2);
    const json a = read_of(4, "A"), b = read_of(4, "B"), c = read_of(4, "C"), d = read_of(4, "D");
    for (const auto* r : {&a, &b, &c, &d}) cache.answer("p", "o", *r, true);
    CHECK(cache.answer("p", "o", a, true) == a);           // A fell out (3 per scope)
    CHECK(cache.answer("p", "o", d, true)["changes_only"] == true);
    cache.answer("q", "o", a, true);
    cache.answer("r", "o", a, true);                       // two scopes: p is the oldest and goes
    CHECK(cache.answer("p", "o", d, true) == d);
}

TEST_CASE("markdown of a diff names each change in one line", "[screen_diff][markdown]") {
    json before = read_of(10);
    json after = read_of(10);
    element(after, 2)["text"] = "new";
    after["elements"].erase(after["elements"].begin() + 9);
    after["elements"].push_back({{"id", "wnd[0]/usr/btnNEW"}, {"type", "GuiButton"}, {"text", "Copy"}});
    const auto diff = diff_screen_reads(before, after, {});
    REQUIRE(diff.has_value());
    const std::string md = screen_diff_markdown(*diff);
    CHECK(md.find("Change Sales Order: Overview") != std::string::npos);
    CHECK(md.find("1 changed, 1 added, 1 removed, 8 unchanged") != std::string::npos);
    CHECK(md.find("~ `wnd[0]/usr/txtF2`") != std::string::npos);
    CHECK(md.find("\"v2\" -> \"new\"") != std::string::npos);
    CHECK(md.find("+ `wnd[0]/usr/btnNEW`") != std::string::npos);
    CHECK(md.find("- `wnd[0]/usr/txtF9`") != std::string::npos);
    CHECK(md.find("changes_only=false") != std::string::npos);   // how to get the whole screen
}

// ---- crew review 2026-12-17 ------------------------------------------------------------------------------------

TEST_CASE("cache: reads older than the time limit are not diffed against", "[screen_diff]") {
    long long now = 1000;
    ScreenReadCache cache(3, 64, std::chrono::seconds(600), [&] { return std::chrono::seconds(now); });
    cache.answer("p", "o", read_of(6), true);
    json again = read_of(6);
    element(again, 0)["text"] = "x";
    now += 599;
    CHECK(cache.answer("p", "o", again, true)["changes_only"] == true);
    now += 601;   // a later conversation under the same token: whole
    CHECK(cache.answer("p", "o", again, true) == again);
}

TEST_CASE("cache: a fill names its field whatever window prefix it used, and waits for its screen", "[screen_diff]") {
    ScreenReadCache cache;
    cache.answer("p", "o", read_of(6), true);
    cache.note_filled("p", {"@active/usr/txtF0", "/app/con[0]/ses[0]/wnd[0]/usr/txtF1"});
    // a popup read in between does not use the fills up
    cache.answer("p", "o", read_of(2, "Information", "wnd[1]"), true);
    json after = read_of(6);
    element(after, 0)["text"] = "typed";
    element(after, 1)["text"] = "typed too";
    element(after, 2)["text"] = "derived";
    const json diff = cache.answer("p", "o", after, true);
    REQUIRE(diff["changes_only"] == true);
    CHECK_FALSE(change_for(diff, "wnd[0]/usr/txtF0")->contains("set_by_sap"));
    CHECK_FALSE(change_for(diff, "wnd[0]/usr/txtF1")->contains("set_by_sap"));
    CHECK(change_for(diff, "wnd[0]/usr/txtF2")->at("set_by_sap") == true);
}

TEST_CASE("markdown of a diff shows replaced tables and changed tree nodes", "[screen_diff][markdown]") {
    json grid = {{"id", "wnd[0]/usr/cntlGRID/shellcont/shell"}, {"type", "GuiShell"},
                 {"table_data", {{"columns", {"VBELN", "NETWR"}}, {"row_offset", 0},
                                 {"rows", json::array({json::array({"1", "10"})})}}}};
    json tree = {{"id", "wnd[0]/usr/cntlTREE/shellcont/shell"}, {"type", "GuiShell"},
                 {"tree_nodes", json::array({{{"key", "A"}, {"text", "Sales"}}})}};
    json before = read_of(6);
    before["elements"].push_back(grid);
    before["elements"].push_back(tree);
    json after = before;
    after["elements"][6]["table_data"]["row_offset"] = 20;
    after["elements"][6]["table_data"]["rows"] = json::array({json::array({"4711", "99.50"})});
    after["elements"][7]["tree_nodes"][0]["text"] = "Sales and Distribution";
    const auto diff = diff_screen_reads(before, after, {});
    REQUIRE(diff.has_value());
    const std::string md = screen_diff_markdown(*diff);
    INFO(md);
    CHECK(md.find("4711") != std::string::npos);
    CHECK(md.find("99.50") != std::string::npos);
    CHECK(md.find("VBELN") != std::string::npos);
    CHECK(md.find("\"Sales\" -> \"Sales and Distribution\"") != std::string::npos);
}
