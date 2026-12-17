// Pure tree, grid toolbar and table control decisions (src/tree_navigation.cpp): path matching, shown nodes, the
// viewport, the "nothing changed" check behind the double-click fallback, grid scrolling that is held, table rows.
#include <catch2/catch_test_macros.hpp>

#include "include/tree_navigation.h"

#include <map>
#include <string>
#include <vector>

using namespace fairyfly::sap;

namespace {

// A tree whose folders load their children only when expanded (like SPRO or SE80).
class FakeTree : public TreeSource {
public:
    struct Node {
        std::string text;
        std::string parent;
        bool lazy = false;   // children appear only after expand
    };
    std::map<std::string, Node> nodes;
    std::vector<std::string> order;   // insertion order
    std::vector<std::string> expanded;

    void add(const std::string& key, const std::string& text, const std::string& parent = "", bool lazy = false) {
        nodes[key] = {text, parent, lazy};
        order.push_back(key);
    }
    bool is_expanded(const std::string& key) const {
        return std::find(expanded.begin(), expanded.end(), key) != expanded.end();
    }
    std::vector<TreeChild> children(const std::string& parent) override {
        std::vector<TreeChild> out;
        if (!parent.empty() && nodes[parent].lazy && !is_expanded(parent)) return out;
        for (const auto& key : order)
            if (nodes[key].parent == parent) out.push_back({key, nodes[key].text});
        return out;
    }
    void expand(const std::string& key) override { expanded.push_back(key); }
};

FakeTree spro() {
    FakeTree t;
    t.add("1", "SAP Customizing Implementation Guide");
    t.add("2", "Enterprise Structure", "1", true);
    t.add("3", "Sales and Distribution", "1", true);
    t.add("4", "Sales", "3", true);
    t.add("5", "Sales Documents", "4", true);
    t.add("6", "Sales Document Header", "5", true);
    t.add("7", "Define Sales Document Types", "6");
    t.add("8", "Sales Support (CAS)", "3");
    return t;
}

}  // namespace

TEST_CASE("tree paths are split on '>'", "[tree]") {
    CHECK(split_tree_path("A > B > C") == std::vector<std::string>{"A", "B", "C"});
    CHECK(split_tree_path("  Sales and Distribution>Sales  ") == std::vector<std::string>{"Sales and Distribution", "Sales"});
    CHECK(split_tree_path("Purchasing / Vendor > Display") == std::vector<std::string>{"Purchasing / Vendor", "Display"});
    CHECK(split_tree_path("A >> B") == std::vector<std::string>{"A", "B"});
    CHECK(split_tree_path("").empty());
    CHECK(split_tree_path(" > ").empty());
}

TEST_CASE("labels match exact, then prefix, then contains", "[tree]") {
    const std::vector<std::string> labels = {"Sales", "Sales Support (CAS)", "Presales", "Billing"};
    SECTION("exact beats prefix") {
        const auto m = match_label(labels, "sales");
        CHECK(m.kind == LabelMatchKind::Exact);
        CHECK(m.index == 0);
    }
    SECTION("a unique prefix") {
        const auto m = match_label(labels, "Sales Supp");
        CHECK(m.kind == LabelMatchKind::Prefix);
        CHECK(m.index == 1);
    }
    SECTION("a unique contains") {
        const auto m = match_label(labels, "illin");
        CHECK(m.kind == LabelMatchKind::Contains);
        CHECK(m.index == 3);
    }
    SECTION("blanks and case do not matter") {
        CHECK(match_label(labels, "  BILLING ").kind == LabelMatchKind::Exact);
        CHECK(match_label({"Sales   Documents"}, "sales documents").kind == LabelMatchKind::Exact);
    }
    SECTION("two contains matches are ambiguous") {
        const auto m = match_label(labels, "ale");
        CHECK(m.kind == LabelMatchKind::Ambiguous);
        CHECK(m.candidates.size() == 3);
    }
    SECTION("two prefixes are ambiguous even when a contains would be unique") {
        const auto m = match_label({"Order A", "Order B", "Backorder"}, "order");
        CHECK(m.kind == LabelMatchKind::Ambiguous);
        CHECK(m.candidates == std::vector<std::string>{"Order A", "Order B"});
    }
    SECTION("duplicate exact labels are ambiguous") {
        CHECK(match_label({"Display", "Display"}, "Display").kind == LabelMatchKind::Ambiguous);
    }
    SECTION("nothing matches: the labels there were") {
        const auto m = match_label(labels, "Shipping");
        CHECK(m.kind == LabelMatchKind::None);
        CHECK(m.index == -1);
        CHECK(m.candidates == labels);
    }
    SECTION("an empty wish matches nothing") {
        CHECK(match_label(labels, " ").kind == LabelMatchKind::None);
    }
    SECTION("at most 20 candidates are returned") {
        std::vector<std::string> many;
        for (int i = 0; i < 30; ++i) many.push_back("Node " + std::to_string(i));
        CHECK(match_label(many, "zzz").candidates.size() == 20);
        CHECK(match_label(many, "node").candidates.size() == 20);
    }
}

TEST_CASE("a tree path is resolved through lazily loaded folders", "[tree]") {
    SECTION("the full SPRO path") {
        auto tree = spro();
        const auto r = resolve_tree_path(tree, split_tree_path(
            "SAP Customizing > Sales and Distribution > Sales > Sales Documents > Sales Document Header > Define Sales Document Types"));
        CHECK(r.error_code.empty());
        CHECK(r.key == "7");
        CHECK(r.walked == std::vector<std::string>{"1", "3", "4", "5", "6", "7"});
        // every folder on the way was opened, the target itself is not
        CHECK(tree.expanded == std::vector<std::string>{"1", "3", "4", "5", "6"});
    }
    SECTION("a missing segment names where and what was there") {
        auto tree = spro();
        const auto r = resolve_tree_path(tree, split_tree_path("SAP Customizing > Sales and Distribution > Shipping"));
        CHECK(r.error_code == "TREE_PATH_NOT_FOUND");
        CHECK(r.failed_segment == 2);
        CHECK(r.key.empty());
        CHECK(r.walked == std::vector<std::string>{"1", "3"});
        CHECK(r.candidates == std::vector<std::string>{"Sales", "Sales Support (CAS)"});
        CHECK(r.message.find("Shipping") != std::string::npos);
    }
    SECTION("an ambiguous segment is refused, never guessed") {
        auto tree = spro();
        const auto r = resolve_tree_path(tree, split_tree_path("SAP Customizing > Sales and Distribution > Sal"));
        CHECK(r.error_code == "TREE_PATH_AMBIGUOUS");
        CHECK(r.failed_segment == 2);
        CHECK(r.candidates.size() == 2);
    }
    SECTION("an empty path is invalid") {
        auto tree = spro();
        CHECK(resolve_tree_path(tree, {}).error_code == "TREE_PATH_INVALID");
    }
    SECTION("a one-segment path names a top node without expanding anything") {
        auto tree = spro();
        const auto r = resolve_tree_path(tree, {"SAP Customizing Implementation Guide"});
        CHECK(r.key == "1");
        CHECK(tree.expanded.empty());
    }
}

TEST_CASE("shown nodes have only expanded ancestors", "[tree]") {
    const std::map<std::string, std::string> parent = {{"1", ""}, {"2", "1"}, {"3", "2"}, {"4", "1"}, {"5", ""}, {"6", "5"}};
    const std::vector<std::string> order = {"1", "2", "3", "4", "5", "6"};
    auto parent_of = [&](const std::string& k) { return parent.at(k); };
    SECTION("all collapsed: only the top nodes") {
        CHECK(visible_tree_nodes(order, parent_of, [](const std::string&) { return false; }) ==
              std::vector<std::string>{"1", "5"});
    }
    SECTION("one level open") {
        CHECK(visible_tree_nodes(order, parent_of, [](const std::string& k) { return k == "1"; }) ==
              std::vector<std::string>{"1", "2", "4", "5"});
    }
    SECTION("an expanded node below a collapsed one stays hidden") {
        CHECK(visible_tree_nodes(order, parent_of, [](const std::string& k) { return k == "2"; }) ==
              std::vector<std::string>{"1", "5"});
    }
    SECTION("all open") {
        CHECK(visible_tree_nodes(order, parent_of, [](const std::string&) { return true; }) == order);
    }
    SECTION("a parent cycle does not hang") {
        const std::map<std::string, std::string> loop = {{"a", "b"}, {"b", "a"}};
        CHECK(visible_tree_nodes({"a", "b"}, [&](const std::string& k) { return loop.at(k); },
                                 [](const std::string&) { return true; }).empty());
    }
    SECTION("each ancestor is asked once") {
        int asked = 0;
        visible_tree_nodes(order, parent_of, [&](const std::string&) { ++asked; return true; });
        CHECK(asked <= 6);
    }
}

TEST_CASE("a node's parent comes from its path", "[tree]") {
    CHECK(parent_node_path("1\\2\\3") == "1\\2");
    CHECK(parent_node_path("1\\2") == "1");
    CHECK(parent_node_path("1") == "");
    CHECK(parent_node_path("") == "");
}

TEST_CASE("an action that changed nothing is recognised", "[tree]") {
    ActionFingerprint before;
    before.round_trips = 10;
    before.flushes = 4;
    before.program = "SAPLSHI01";
    before.screen_number = "200";
    before.title = "Display IMG";
    before.expanded = false;
    SECTION("identical") { CHECK(nothing_changed(before, before)); }
    SECTION("a round trip to the server") {
        auto after = before;
        after.round_trips = 11;
        CHECK_FALSE(nothing_changed(before, after));
    }
    SECTION("a flush") {
        auto after = before;
        after.flushes = 5;
        CHECK_FALSE(nothing_changed(before, after));
    }
    SECTION("another screen, title or status text") {
        auto a = before; a.screen_number = "300"; CHECK_FALSE(nothing_changed(before, a));
        auto b = before; b.title = "Change View"; CHECK_FALSE(nothing_changed(before, b));
        auto c = before; c.status_text = "No authorization"; CHECK_FALSE(nothing_changed(before, c));
        auto d = before; d.program = "SAPMSVMA"; CHECK_FALSE(nothing_changed(before, d));
    }
    SECTION("the folder opened") {
        auto after = before;
        after.expanded = true;
        CHECK_FALSE(nothing_changed(before, after));
    }
    SECTION("unknown counters: the server may have acted, so it never counts as nothing changed") {
        auto a = before; a.round_trips = -1; a.flushes = -1;
        auto b = a;
        CHECK_FALSE(nothing_changed(a, b));   // a retry could repeat an action that ran
        auto c = before; c.round_trips = -1;  // one counter known and equal is enough
        CHECK(nothing_changed(c, c));
    }
}

TEST_CASE("the double-click fallback item is the first column with text", "[tree]") {
    CHECK(fallback_item_column({"HierarchyHeader", "TEXT", "DESC"}, {"", "Sales", "x"}) == "TEXT");
    CHECK(fallback_item_column({"A", "B"}, {"  ", ""}) == "");
    CHECK(fallback_item_column({"A"}, {}) == "");
    CHECK(fallback_item_column({"A", "B"}, {"x", "y"}) == "A");
}

TEST_CASE("grid scrolling lands on the last full page and a held grid is noticed", "[grid][paging]") {
    CHECK(grid_scroll_target(500, 2732, 20) == 500);
    CHECK(grid_scroll_target(2725, 2732, 20) == 2712);   // SAP never scrolls past the last page
    CHECK(grid_scroll_target(-3, 100, 20) == 0);
    CHECK(grid_scroll_target(50, 10, 20) == 0);          // fits on one page
    CHECK_FALSE(grid_scroll_held(500, 500, 2732, 20));
    CHECK_FALSE(grid_scroll_held(2725, 2712, 2732, 20));  // clamped, not held
    CHECK(grid_scroll_held(500, 0, 2732, 20));            // did not move
    CHECK(grid_scroll_held(500, 480, 2732, 20));
}

TEST_CASE("a table control row is reached through the vertical scrollbar", "[table]") {
    SECTION("a row on screen") {
        const auto p = table_row_plan(12, 10, 8, 100);
        CHECK(p.valid);
        CHECK_FALSE(p.scroll);
        CHECK(p.visible_index == 2);
    }
    SECTION("a row below the shown rows scrolls it to the top") {
        const auto p = table_row_plan(40, 10, 8, 100);
        CHECK(p.scroll);
        CHECK(p.scroll_to == 40);
        CHECK(p.visible_index == 0);
    }
    SECTION("a row above the shown rows") {
        const auto p = table_row_plan(3, 10, 8, 100);
        CHECK(p.scroll);
        CHECK(p.scroll_to == 3);
        CHECK(p.visible_index == 0);
    }
    SECTION("near the end the scrollbar stops at the last page") {
        const auto p = table_row_plan(98, 0, 8, 100);
        CHECK(p.scroll);
        CHECK(p.scroll_to == 92);
        CHECK(p.visible_index == 6);
    }
    SECTION("outside the table") {
        CHECK_FALSE(table_row_plan(100, 0, 8, 100).valid);
        CHECK_FALSE(table_row_plan(-1, 0, 8, 100).valid);
        CHECK_FALSE(table_row_plan(0, 0, 0, 100).valid);
    }
}

TEST_CASE("nodes under a collapsed folder are hidden, found by their paths", "[tree]") {
    // GetAllNodeKeys also answers nodes that were loaded once and then folded away
    const std::vector<std::pair<std::string, std::string>> key_paths = {
        {"A", "1"}, {"B", "1\\1"}, {"C", "1\\1\\1"}, {"D", "1\\2"}, {"E", "2"}, {"F", "2\\1"}};
    SECTION("A open, B closed, E closed") {
        const auto hidden = hidden_tree_keys(key_paths, [](const std::string& k) { return k == "A"; });
        CHECK(hidden == std::vector<std::string>{"C", "F"});
    }
    SECTION("an unreadable folder state counts as open (nothing is hidden by guesswork)") {
        CHECK(hidden_tree_keys(key_paths, [](const std::string&) { return true; }).empty());
    }
    SECTION("a node whose parent path is not among the keys is shown") {
        CHECK(hidden_tree_keys({{"X", "7\\3"}}, [](const std::string&) { return false; }).empty());
    }
}

// ---------------------------------------------------------------------------------------------------------------
// Rendering (needs the element renderers)
// ---------------------------------------------------------------------------------------------------------------
#include "include/element_renderers.h"

TEST_CASE("markdown leaves out tree nodes under collapsed folders and counts them", "[tree][markdown]") {
    using nlohmann::json;
    json tree = {{"id", "wnd[0]/usr/cntlTREE/shellcont/shell"},
                 {"tree_nodes", json::array({{{"key", "A"}, {"text", "Sales"}, {"path", "1"}},
                                             {{"key", "B"}, {"text", "Orders"}, {"path", "1\\1"}},
                                             {{"key", "C"}, {"text", "Folded away"}, {"path", "1\\1\\1"}, {"hidden", true}}})}};
    const auto md = fairyfly::sap::renderers::TreeRenderer::to_markdown(tree, 0);
    CHECK(md.find("Orders") != std::string::npos);
    CHECK(md.find("Folded away") == std::string::npos);
    CHECK(md.find("1 under collapsed folders") != std::string::npos);

    tree["tree_nodes"][2].erase("hidden");
    const auto all = fairyfly::sap::renderers::TreeRenderer::to_markdown(tree, 0);
    CHECK(all.find("Folded away") != std::string::npos);
    CHECK(all.find("collapsed folders") == std::string::npos);
}

TEST_CASE("only menu buttons open a toolbar menu", "[grid][menu]") {
    CHECK(is_menu_button_type("Menu"));
    CHECK(is_menu_button_type("ButtonAndMenu"));
    CHECK(is_menu_button_type("buttonandmenu"));
    CHECK_FALSE(is_menu_button_type("Button"));
    CHECK_FALSE(is_menu_button_type("CheckBox"));
    CHECK_FALSE(is_menu_button_type(""));
}
