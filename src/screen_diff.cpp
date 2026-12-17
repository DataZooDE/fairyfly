#include "include/screen_diff.h"

#include <algorithm>
#include <sstream>

namespace fairyfly {
namespace sap {

using nlohmann::json;

namespace {

/// Keys of a read that hold the screen's elements; everything else is the header and stays in a diff.
bool is_body_key(const std::string& key) {
    return key == "elements" || key == "hierarchy" || key == "tabs_content" || key == "element_count" ||
           key == "hierarchy_format" || key == "tab_elements_format";
}

/// Compared and reported separately, or not part of an element's own state.
bool is_nested_key(const std::string& key) {
    return key == "children" || key == "table_data" || key == "tree_nodes";
}

std::string window_of(const std::string& screen_id) {
    const auto at = screen_id.rfind("wnd[");
    return at == std::string::npos ? std::string() : screen_id.substr(at);
}

std::string text_of(const json& object, const char* key) {
    const auto it = object.find(key);
    return it != object.end() && it->is_string() ? it->get<std::string>() : std::string();
}

/// Every element object (an "id" and a "type") under the body keys, first occurrence wins: the hierarchy repeats
/// the elements, tabs hold their own.
void collect(const json& node, std::map<std::string, const json*>& out, std::vector<std::string>& order) {
    if (node.is_array()) {
        for (const auto& item : node) collect(item, out, order);
        return;
    }
    if (!node.is_object()) return;
    const auto id = node.find("id");
    if (id != node.end() && id->is_string() && node.contains("type")) {
        if (out.emplace(id->get<std::string>(), &node).second) order.push_back(id->get<std::string>());
    }
    for (const auto& [key, value] : node.items())
        if (key != "table_data" && key != "tree_nodes" && (value.is_object() || value.is_array())) collect(value, out, order);
}

/// The flat `elements` list is the screen; the hierarchy groups the same objects and is read only without it.
void collect_body(const json& read, std::map<std::string, const json*>& out, std::vector<std::string>& order) {
    const bool flat = read.contains("elements") && read["elements"].is_array() && !read["elements"].empty();
    for (const char* key : {"elements", "tabs_content"})
        if (read.contains(key)) collect(read[key], out, order);
    if (!flat && read.contains("hierarchy")) collect(read["hierarchy"], out, order);
}

json without_nested(const json& element) {
    json out = json::object();
    for (const auto& [key, value] : element.items())
        if (!is_nested_key(key)) out[key] = value;
    return out;
}

/// {key: {from, to}} for the element's own keys that differ.
json scalar_changes(const json& before, const json& after) {
    json changes = json::object();
    for (const auto& [key, value] : after.items()) {
        if (is_nested_key(key)) continue;
        const auto old = before.find(key);
        if (old == before.end()) changes[key] = {{"from", nullptr}, {"to", value}};
        else if (*old != value) changes[key] = {{"from", *old}, {"to", value}};
    }
    for (const auto& [key, value] : before.items())
        if (!is_nested_key(key) && !after.contains(key)) changes[key] = {{"from", value}, {"to", nullptr}};
    return changes;
}

/// Grid rows by row number, changed cells only; a new page, other columns or most rows changed replace the table.
json table_changes(const json& before, const json& after, double whole_above) {
    if (before == after) return nullptr;
    const json replaced = {{"replaced", after}};
    if (!before.is_object() || !after.is_object()) return replaced;
    if (before.value("columns", json::array()) != after.value("columns", json::array()) ||
        before.value("row_offset", 0) != after.value("row_offset", 0))
        return replaced;
    const json columns = after.value("columns", json::array());
    const json old_rows = before.value("rows", json::array());
    const json new_rows = after.value("rows", json::array());
    const int offset = after.value("row_offset", 0);
    json changed = json::array(), added = json::array();
    for (std::size_t i = 0; i < new_rows.size(); ++i) {
        if (i >= old_rows.size()) {
            added.push_back({{"row", offset + static_cast<int>(i)}, {"values", new_rows[i]}});
            continue;
        }
        if (old_rows[i] == new_rows[i]) continue;
        json cells = json::object();
        const auto& now = new_rows[i];
        const auto& was = old_rows[i];
        for (std::size_t c = 0; now.is_array() && c < now.size(); ++c) {
            if (was.is_array() && c < was.size() && was[c] == now[c]) continue;
            const std::string name = c < columns.size() && columns[c].is_string() ? columns[c].get<std::string>()
                                                                                 : std::to_string(c);
            cells[name] = now[c];
        }
        changed.push_back({{"row", offset + static_cast<int>(i)}, {"cells", cells}});
    }
    const std::size_t touched = changed.size() + added.size();
    if (new_rows.size() >= 5 && static_cast<double>(touched) > whole_above * static_cast<double>(new_rows.size()))
        return replaced;
    json out = json::object();
    if (!changed.empty()) out["rows_changed"] = changed;
    if (!added.empty()) out["rows_added"] = added;
    if (old_rows.size() > new_rows.size()) out["rows_removed"] = old_rows.size() - new_rows.size();
    json rest = json::object();
    for (const auto& [key, value] : after.items())
        if (key != "rows" && (!before.contains(key) || before[key] != value)) rest[key] = value;
    if (!rest.empty()) out["changes"] = rest;
    return out.empty() ? json(nullptr) : out;
}

/// Tree nodes by key: changed keys of a node, added nodes, removed keys.
json node_changes(const json& before, const json& after) {
    if (before == after) return nullptr;
    std::map<std::string, const json*> old_nodes;
    for (const auto& node : before)
        if (node.is_object()) old_nodes.emplace(text_of(node, "key"), &node);
    json changed = json::array(), added = json::array(), removed = json::array();
    std::set<std::string> seen;
    for (const auto& node : after) {
        if (!node.is_object()) continue;
        const std::string key = text_of(node, "key");
        seen.insert(key);
        const auto old = old_nodes.find(key);
        if (old == old_nodes.end()) added.push_back(node);
        else if (*old->second != node) changed.push_back({{"key", key}, {"changes", scalar_changes(*old->second, node)}});
    }
    for (const auto& [key, node] : old_nodes)
        if (!seen.count(key)) removed.push_back(key);
    json out = json::object();
    if (!changed.empty()) out["changed"] = changed;
    if (!added.empty()) out["added"] = added;
    if (!removed.empty()) out["removed"] = removed;
    return out;
}

/// Name, label and type of an element, to act on a change without the whole read.
void add_context(json& entry, const json& element) {
    for (const char* key : {"type", "name", "label"})
        if (element.contains(key) && element[key].is_string() && !element[key].get<std::string>().empty())
            entry[key] = element[key];
}

std::string quoted(const json& value) {
    if (value.is_null()) return "(none)";
    if (value.is_string()) return "\"" + value.get<std::string>() + "\"";
    return value.dump();
}

}  // namespace

std::string field_key(const std::string& element_id) {
    if (element_id.rfind("@active/", 0) == 0) return element_id.substr(8);
    const auto at = element_id.rfind("wnd[");
    if (at == std::string::npos) return element_id;
    const auto slash = element_id.find("]/", at);
    return slash == std::string::npos ? element_id : element_id.substr(slash + 2);
}

std::string screen_read_identity(const json& read) {
    if (!read.is_object()) return {};
    const std::string window = window_of(text_of(read, "screen_id"));
    if (window.empty()) return {};
    std::string identity = window;
    for (const char* key : {"transaction", "title", "program", "screen_number"}) identity += "\x1f" + text_of(read, key);
    if (read.contains("main_screen") && read["main_screen"].is_object()) identity += "\x1f" + read["main_screen"].dump();
    return identity;
}

std::optional<json> diff_screen_reads(const json& before, const json& after, const std::set<std::string>& filled,
                                      const ScreenDiffOptions& options) {
    std::map<std::string, const json*> old_elements, new_elements;
    std::vector<std::string> old_order, new_order;
    collect_body(before, old_elements, old_order);
    collect_body(after, new_elements, new_order);

    json changes = json::array();
    std::map<bool, std::vector<std::string>> switched;   // changeable -> ids that only switched to it
    std::vector<json> switch_entries;
    int changed = 0, added = 0, removed = 0, unchanged = 0;
    for (const auto& id : new_order) {
        const json& now = *new_elements[id];
        const auto old = old_elements.find(id);
        if (old == old_elements.end()) {
            changes.push_back({{"op", "+"}, {"id", id}, {"element", now}});
            ++added;
            continue;
        }
        const json& was = *old->second;
        if (was == now) {
            ++unchanged;
            continue;
        }
        json entry = {{"op", "~"}, {"id", id}};
        add_context(entry, now);
        const json own = scalar_changes(without_nested(was), without_nested(now));
        if (!own.empty()) entry["changes"] = own;
        const json table = table_changes(was.value("table_data", json()), now.value("table_data", json()),
                                         options.whole_read_above);
        if (!table.is_null()) entry["table"] = table;
        const json nodes = node_changes(was.value("tree_nodes", json::array()), now.value("tree_nodes", json::array()));
        if (!nodes.is_null() && !nodes.empty()) entry["nodes"] = nodes;
        if (!entry.contains("changes") && !entry.contains("table") && !entry.contains("nodes")) {
            ++unchanged;   // only nested children differ: they are elements of their own
            continue;
        }
        ++changed;
        if (own.contains("text") && !filled.count(id) && !filled.count(field_key(id))) entry["set_by_sap"] = true;
        if (own.size() == 1 && own.contains("changeable") && own["changeable"]["to"].is_boolean() &&
            !entry.contains("table") && !entry.contains("nodes")) {
            switched[own["changeable"]["to"].get<bool>()].push_back(id);
            switch_entries.push_back(std::move(entry));
            continue;
        }
        changes.push_back(std::move(entry));
    }
    for (const auto& id : old_order) {
        if (new_elements.count(id)) continue;
        json entry = {{"op", "-"}, {"id", id}};
        add_context(entry, *old_elements[id]);
        changes.push_back(std::move(entry));
        ++removed;
    }
    // fields that only switched editable/read-only: one entry per direction from `fold_from` on
    std::size_t switch_count = 0;
    for (const auto& [to, ids] : switched) switch_count += ids.size();
    if (switch_count >= options.fold_from) {
        for (const auto& [to, ids] : switched) changes.push_back({{"op", "~"}, {"changeable", to}, {"ids", ids}});
    } else {
        for (auto& entry : switch_entries) changes.push_back(std::move(entry));
    }

    const std::size_t total = std::max({old_order.size(), new_order.size(), std::size_t{1}});
    if (static_cast<double>(changed + added + removed) > options.whole_read_above * static_cast<double>(total))
        return std::nullopt;

    json out = json::object();
    for (const auto& [key, value] : after.items())
        if (!is_body_key(key)) out[key] = value;
    out["changes_only"] = true;
    out["diff"] = {{"changed", changed}, {"added", added}, {"removed", removed}, {"unchanged", unchanged}};
    out["changes"] = std::move(changes);
    out["hint"] = "changes since your previous read of this screen; changes_only=false returns the whole screen";
    return out;
}

std::string screen_diff_markdown(const json& diff) {
    std::ostringstream oss;
    oss << "# Screen changes\n\n";
    const std::string title = text_of(diff, "title");
    const std::string transaction = text_of(diff, "transaction");
    if (!title.empty()) oss << "**Title:** " << title << "\n";
    if (!transaction.empty()) oss << "**Transaction:** " << transaction << "\n";
    if (diff.contains("main_screen") && diff["main_screen"].is_object())
        oss << "**Popup over:** " << text_of(diff["main_screen"], "transaction") << " "
            << text_of(diff["main_screen"], "title") << "\n";
    const json counts = diff.value("diff", json::object());
    oss << "\n_" << counts.value("changed", 0) << " changed, " << counts.value("added", 0) << " added, "
        << counts.value("removed", 0) << " removed, " << counts.value("unchanged", 0)
        << " unchanged since your previous read of this screen (changes_only=false for the whole screen)_\n\n";
    const json changes = diff.value("changes", json::array());
    for (const auto& entry : changes) {
        const std::string op = text_of(entry, "op");
        if (entry.contains("ids")) {
            oss << "- ~ " << (entry.value("changeable", false) ? "now editable: " : "now read-only: ");
            bool first = true;
            for (const auto& id : entry["ids"]) {
                oss << (first ? "" : ", ") << "`" << (id.is_string() ? id.get<std::string>() : id.dump()) << "`";
                first = false;
            }
            oss << "\n";
            continue;
        }
        oss << "- " << op << " `" << text_of(entry, "id") << "`";
        const std::string label = !text_of(entry, "label").empty() ? text_of(entry, "label") : text_of(entry, "name");
        if (op == "+") {
            const json& element = entry["element"];
            oss << " " << text_of(element, "type");
            if (!text_of(element, "text").empty()) oss << " \"" << text_of(element, "text") << "\"";
            oss << "\n";
            continue;
        }
        if (!label.empty()) oss << " (" << label << ")";
        if (op == "-") {
            oss << "\n";
            continue;
        }
        bool first = true;
        const json own_changes = entry.value("changes", json::object());   // named: items() of a temporary dangles
        for (const auto& [key, change] : own_changes.items()) {
            oss << (first ? ": " : "; ") << key << " " << quoted(change["from"]) << " -> " << quoted(change["to"]);
            first = false;
        }
        if (entry.value("set_by_sap", false)) oss << " _(set by SAP)_";
        if (entry.contains("table")) {
            const json& table = entry["table"];
            if (table.contains("replaced")) {
                // the cache moves on: the caller sees these rows nowhere else
                const json& now = table["replaced"];
                const json columns = now.value("columns", json::array());
                const json rows = now.value("rows", json::array());
                oss << ": table replaced (" << rows.size() << " rows from row " << now.value("row_offset", 0) << ")";
                oss << "\n\n  |";
                for (const auto& c : columns) oss << " " << (c.is_string() ? c.get<std::string>() : c.dump()) << " |";
                oss << "\n  |";
                for (std::size_t i = 0; i < columns.size(); ++i) oss << " --- |";
                for (const auto& row : rows) {
                    oss << "\n  |";
                    for (const auto& cell : row) oss << " " << (cell.is_string() ? cell.get<std::string>() : cell.dump()) << " |";
                }
                oss << "\n";
            }
            const json rows_changed = table.value("rows_changed", json::array());
            for (const auto& row : rows_changed) {
                oss << "\n  - row " << row.value("row", 0) << ":";
                const json cells = row.value("cells", json::object());
                for (const auto& [column, value] : cells.items()) oss << " " << column << "=" << quoted(value);
            }
            const json rows_added = table.value("rows_added", json::array());
            for (const auto& row : rows_added)
                oss << "\n  - row " << row.value("row", 0) << " added: " << row["values"].dump();
            if (table.contains("rows_removed")) oss << "\n  - " << table["rows_removed"].dump() << " row(s) removed";
        }
        if (entry.contains("nodes")) {
            const json& nodes = entry["nodes"];
            const json nodes_changed = nodes.value("changed", json::array());
            const json nodes_added = nodes.value("added", json::array());
            const json nodes_removed = nodes.value("removed", json::array());
            for (const auto& node : nodes_changed) {
                oss << "\n  - node `" << text_of(node, "key") << "`";
                const json node_changes = node.value("changes", json::object());
                bool first_change = true;
                for (const auto& [key, change] : node_changes.items()) {
                    oss << (first_change ? ": " : "; ") << key << " " << quoted(change["from"]) << " -> " << quoted(change["to"]);
                    first_change = false;
                }
            }
            for (const auto& node : nodes_added)
                oss << "\n  - node `" << text_of(node, "key") << "` added: " << text_of(node, "text");
            for (const auto& key : nodes_removed) oss << "\n  - node `" << key.dump() << "` removed";
        }
        oss << "\n";
    }
    return oss.str();
}

ScreenReadCache::ScreenReadCache(std::size_t reads_per_scope, std::size_t max_scopes, std::chrono::seconds max_age,
                                 Clock clock)
    : reads_per_scope_(std::max<std::size_t>(reads_per_scope, 1)), max_scopes_(std::max<std::size_t>(max_scopes, 1)),
      max_age_(max_age), clock_(clock ? std::move(clock) : Clock([] {
          return std::chrono::duration_cast<std::chrono::seconds>(std::chrono::steady_clock::now().time_since_epoch());
      })) {}

json ScreenReadCache::answer(const std::string& scope, const std::string& options, const json& read, bool changes_only) {
    const std::string key = scope + "\n" + options;
    const std::string identity = screen_read_identity(read);
    std::lock_guard lock(mutex_);

    const auto now = clock_();
    std::optional<json> previous;
    auto& reads = reads_[key];
    if (!identity.empty()) {
        for (auto it = reads.rbegin(); it != reads.rend(); ++it)
            if (now - it->at <= max_age_ && screen_read_identity(it->read) == identity) {
                previous = it->read;
                break;
            }
    }
    reads.push_back(Remembered{now, read});
    while (reads.size() > reads_per_scope_) reads.pop_front();
    order_.remove(key);
    order_.push_front(key);
    while (order_.size() > max_scopes_) {
        reads_.erase(order_.back());
        order_.pop_back();
    }

    // the caller's fills since a read of this screen: used up by the diff against that read, kept until then
    std::set<std::string> filled;
    if (const auto f = filled_.find(scope); previous && f != filled_.end()) {
        filled = std::move(f->second);
        filled_.erase(f);
    }
    if (!changes_only || !previous) return read;
    if (auto diff = diff_screen_reads(*previous, read, filled)) return *diff;
    return read;
}

void ScreenReadCache::note_filled(const std::string& scope, const std::vector<std::string>& ids) {
    std::lock_guard lock(mutex_);
    auto& filled = filled_[scope];
    for (const auto& id : ids)
        if (filled.size() < 1000) filled.insert(field_key(id));
    if (filled_.size() > max_scopes_ * 4) filled_.erase(filled_.begin());
}

}  // namespace sap
}  // namespace fairyfly
