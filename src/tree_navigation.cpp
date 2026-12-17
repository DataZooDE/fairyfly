// Pure tree, grid and table decisions (tree_navigation.h): no COM.
#include "include/tree_navigation.h"
#include "include/string_utils.h"

#include <algorithm>
#include <map>
#include <set>

namespace fairyfly::sap {

namespace {

constexpr size_t kMaxCandidates = 20;

// Lowercase ASCII, blanks collapsed and trimmed: how a person types a label they read.
std::string fold(const std::string& label) {
    std::string out;
    bool blank = false;
    for (char c : utils::lower_ascii(label)) {
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n') {
            blank = true;
            continue;
        }
        if (blank && !out.empty()) out.push_back(' ');
        blank = false;
        out.push_back(c);
    }
    return out;
}

std::vector<std::string> capped(std::vector<std::string> labels) {
    if (labels.size() > kMaxCandidates) labels.resize(kMaxCandidates);
    return labels;
}

}  // namespace

std::vector<std::string> split_tree_path(const std::string& path) {
    std::vector<std::string> segments;
    size_t start = 0;
    while (start <= path.size()) {
        const size_t end = path.find('>', start);
        const std::string piece = utils::trim(path.substr(start, end == std::string::npos ? std::string::npos : end - start));
        if (!piece.empty()) segments.push_back(piece);
        if (end == std::string::npos) break;
        start = end + 1;
    }
    return segments;
}

LabelMatch match_label(const std::vector<std::string>& labels, const std::string& wanted) {
    LabelMatch result;
    const std::string want = fold(wanted);
    if (want.empty()) {
        result.candidates = capped(labels);
        return result;
    }
    std::vector<std::string> folded;
    folded.reserve(labels.size());
    for (const auto& label : labels) folded.push_back(fold(label));

    using Test = bool (*)(const std::string&, const std::string&);
    const std::pair<LabelMatchKind, Test> levels[] = {
        {LabelMatchKind::Exact, [](const std::string& l, const std::string& w) { return l == w; }},
        {LabelMatchKind::Prefix, [](const std::string& l, const std::string& w) { return l.rfind(w, 0) == 0; }},
        {LabelMatchKind::Contains, [](const std::string& l, const std::string& w) { return l.find(w) != std::string::npos; }},
    };
    for (const auto& [kind, test] : levels) {
        std::vector<int> hits;
        for (size_t i = 0; i < folded.size(); ++i)
            if (test(folded[i], want)) hits.push_back(static_cast<int>(i));
        if (hits.empty()) continue;
        if (hits.size() == 1) {
            result.kind = kind;
            result.index = hits.front();
            return result;
        }
        result.kind = LabelMatchKind::Ambiguous;
        for (int i : hits) result.candidates.push_back(labels[static_cast<size_t>(i)]);
        result.candidates = capped(std::move(result.candidates));
        return result;
    }
    result.candidates = capped(labels);
    return result;
}

TreePathResult resolve_tree_path(TreeSource& tree, const std::vector<std::string>& segments) {
    TreePathResult result;
    if (segments.empty()) {
        result.error_code = "TREE_PATH_INVALID";
        result.message = "the tree path is empty; separate the node texts with '>', e.g. \"Sales > Orders\"";
        return result;
    }
    std::string parent;
    for (size_t i = 0; i < segments.size(); ++i) {
        if (!parent.empty()) tree.expand(parent);   // a lazily loaded folder fills its children only when opened
        const auto children = tree.children(parent);
        std::vector<std::string> labels;
        labels.reserve(children.size());
        for (const auto& child : children) labels.push_back(child.text);
        const auto match = match_label(labels, segments[i]);
        if (match.kind == LabelMatchKind::None || match.kind == LabelMatchKind::Ambiguous) {
            const bool ambiguous = match.kind == LabelMatchKind::Ambiguous;
            result.error_code = ambiguous ? "TREE_PATH_AMBIGUOUS" : "TREE_PATH_NOT_FOUND";
            result.failed_segment = static_cast<int>(i);
            result.candidates = match.candidates;
            result.message = std::string(ambiguous ? "several nodes match '" : "no node matches '") + segments[i] +
                             "' (segment " + std::to_string(i + 1) + " of " + std::to_string(segments.size()) + ")";
            return result;
        }
        parent = children[static_cast<size_t>(match.index)].key;
        result.walked.push_back(parent);
    }
    result.key = parent;
    return result;
}

std::vector<std::string> visible_tree_nodes(const std::vector<std::string>& keys_in_order,
                                            const std::function<std::string(const std::string&)>& parent_of,
                                            const std::function<bool(const std::string&)>& expanded) {
    // shown(k): every ancestor expanded; memoised, and a parent cycle counts as hidden
    std::map<std::string, bool> shown;
    std::map<std::string, bool> open;
    std::set<std::string> visiting;
    std::function<bool(const std::string&)> is_shown = [&](const std::string& key) -> bool {
        if (const auto it = shown.find(key); it != shown.end()) return it->second;
        if (!visiting.insert(key).second) return false;   // cycle
        const std::string parent = parent_of(key);
        bool result = true;
        if (!parent.empty()) {
            auto it = open.find(parent);
            if (it == open.end()) it = open.emplace(parent, expanded(parent)).first;
            result = it->second && is_shown(parent);
        }
        visiting.erase(key);
        shown[key] = result;
        return result;
    };
    std::vector<std::string> out;
    for (const auto& key : keys_in_order)
        if (is_shown(key)) out.push_back(key);
    return out;
}

std::string parent_node_path(const std::string& path) {
    const size_t at = path.find_last_of('\\');
    return at == std::string::npos ? std::string() : path.substr(0, at);
}

std::vector<std::string> hidden_tree_keys(const std::vector<std::pair<std::string, std::string>>& key_paths,
                                          const std::function<bool(const std::string&)>& expanded) {
    std::map<std::string, std::string> key_by_path;
    std::map<std::string, std::string> path_by_key;
    std::vector<std::string> keys;
    keys.reserve(key_paths.size());
    for (const auto& [key, path] : key_paths) {
        key_by_path.emplace(path, key);
        path_by_key.emplace(key, path);
        keys.push_back(key);
    }
    const auto parent_of = [&](const std::string& key) -> std::string {
        const auto path = path_by_key.find(key);
        if (path == path_by_key.end()) return {};
        const auto parent = key_by_path.find(parent_node_path(path->second));
        return parent == key_by_path.end() ? std::string() : parent->second;
    };
    const auto shown = visible_tree_nodes(keys, parent_of, expanded);
    const std::set<std::string> shown_set(shown.begin(), shown.end());
    std::vector<std::string> hidden;
    for (const auto& key : keys)
        if (!shown_set.count(key)) hidden.push_back(key);
    return hidden;
}

bool is_menu_button_type(const std::string& type) {
    const std::string t = utils::lower_ascii(utils::trim(type));
    return t == "menu" || t == "buttonandmenu";
}

bool nothing_changed(const ActionFingerprint& before, const ActionFingerprint& after) {
    // without a counter the server may have acted unseen: a retry could repeat that action
    const bool counted = (before.round_trips >= 0 && after.round_trips >= 0) || (before.flushes >= 0 && after.flushes >= 0);
    if (!counted) return false;
    if (before.round_trips >= 0 && after.round_trips >= 0 && before.round_trips != after.round_trips) return false;
    if (before.flushes >= 0 && after.flushes >= 0 && before.flushes != after.flushes) return false;
    return before.program == after.program && before.screen_number == after.screen_number &&
           before.title == after.title && before.status_text == after.status_text && before.expanded == after.expanded;
}

std::string fallback_item_column(const std::vector<std::string>& columns, const std::vector<std::string>& texts) {
    for (size_t i = 0; i < columns.size() && i < texts.size(); ++i)
        if (!utils::trim(texts[i]).empty()) return columns[i];
    return {};
}

int grid_scroll_target(int requested, int row_count, int visible_rows) {
    const int last_page = (std::max)(0, row_count - (std::max)(0, visible_rows));
    return std::clamp(requested, 0, last_page);
}

bool grid_scroll_held(int requested, int first_visible_after, int row_count, int visible_rows) {
    return first_visible_after != grid_scroll_target(requested, row_count, visible_rows);
}

TableRowPlan table_row_plan(int absolute_row, int scroll_position, int visible_rows, int row_count) {
    TableRowPlan plan;
    if (absolute_row < 0 || absolute_row >= row_count || visible_rows <= 0) return plan;
    plan.valid = true;
    if (absolute_row >= scroll_position && absolute_row < scroll_position + visible_rows) {
        plan.visible_index = absolute_row - scroll_position;
        return plan;
    }
    plan.scroll = true;
    plan.scroll_to = std::clamp(absolute_row, 0, (std::max)(0, row_count - visible_rows));
    plan.visible_index = absolute_row - plan.scroll_to;
    return plan;
}

}  // namespace fairyfly::sap
