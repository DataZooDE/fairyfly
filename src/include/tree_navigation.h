#pragma once
// Pure decisions for trees, grid toolbar menus and table controls (no COM): path matching in a tree, which nodes
// are shown, whether an action changed anything, grid scrolling that does not move, and the
// rows of a table control. The COM code (src/com/tree_view.cpp, src/cli_handler.cpp) only gathers the facts.

#include <functional>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace fairyfly::sap {

// ---------------------------------------------------------------------------------------------------------------
// Labels and paths
// ---------------------------------------------------------------------------------------------------------------

/// "Sales and Distribution > Sales > Orders" -> {"Sales and Distribution", "Sales", "Orders"} (trimmed, empty
/// segments dropped). '>' separates, because '/' appears in SAP node texts.
std::vector<std::string> split_tree_path(const std::string& path);

enum class LabelMatchKind { None, Exact, Prefix, Contains, Ambiguous };

struct LabelMatch {
    LabelMatchKind kind = LabelMatchKind::None;
    int index = -1;                       ///< the matched label (Exact, Prefix, Contains)
    std::vector<std::string> candidates;  ///< Ambiguous: the labels that matched; None: the labels there were (<= 20)
};

/// Finds `wanted` among `labels`, case-insensitive (ASCII) with blanks collapsed: an exact match first, then a label
/// that starts with it, then one that contains it. Two labels on the first level that matches make it Ambiguous.
LabelMatch match_label(const std::vector<std::string>& labels, const std::string& wanted);

// ---------------------------------------------------------------------------------------------------------------
// Tree paths
// ---------------------------------------------------------------------------------------------------------------

struct TreeChild {
    std::string key;
    std::string text;
};

/// What a path walk needs of a tree. children("") are the top nodes. expand(key) opens a folder so a lazily
/// loaded tree fills its children.
class TreeSource {
public:
    virtual ~TreeSource() = default;
    virtual std::vector<TreeChild> children(const std::string& parent_key) = 0;
    virtual void expand(const std::string& key) = 0;
};

struct TreePathResult {
    std::string key;                       ///< the node the path names ("" on error)
    std::vector<std::string> walked;       ///< the keys matched so far, top first
    std::string error_code;                ///< "", TREE_PATH_INVALID, TREE_PATH_NOT_FOUND, TREE_PATH_AMBIGUOUS
    std::string message;
    int failed_segment = -1;               ///< zero-based segment that did not match
    std::vector<std::string> candidates;   ///< see LabelMatch
};

/// Walks `segments` from the top nodes, expanding each matched folder before reading its children.
TreePathResult resolve_tree_path(TreeSource& tree, const std::vector<std::string>& segments);

// ---------------------------------------------------------------------------------------------------------------
// Shown nodes
// ---------------------------------------------------------------------------------------------------------------

/// The nodes a person sees: those whose ancestors are all expanded, in the given order. parent_of("top") is "".
std::vector<std::string> visible_tree_nodes(const std::vector<std::string>& keys_in_order,
                                            const std::function<std::string(const std::string&)>& parent_of,
                                            const std::function<bool(const std::string&)>& expanded);

/// The keys of nodes inside a collapsed folder, from (key, GetNodePathByKey path) pairs in tree order; `expanded`
/// is asked once per folder. A parent path that is not among the pairs counts as a top node.
std::vector<std::string> hidden_tree_keys(const std::vector<std::pair<std::string, std::string>>& key_paths,
                                          const std::function<bool(const std::string&)>& expanded);

/// The parent of a node path as GetNodePathByKey answers it ("1\\2\\3" -> "1\\2"); "" for a top node.
std::string parent_node_path(const std::string& path);

// ---------------------------------------------------------------------------------------------------------------
// Did an action change anything?
// ---------------------------------------------------------------------------------------------------------------

struct ActionFingerprint {
    long round_trips = -1;   ///< GuiSessionInfo.RoundTrips (-1: unknown)
    long flushes = -1;       ///< GuiSessionInfo.Flushes (-1: unknown)
    std::string program;
    std::string screen_number;
    std::string title;
    std::string status_text;
    std::optional<bool> expanded;   ///< the node's folder state, when it is a folder
};

/// A toolbar button type (GetButtonType / GetToolbarButtonType) that opens a menu: Menu or ButtonAndMenu.
bool is_menu_button_type(const std::string& type);

/// True when nothing observable changed: no round trip or flush to the server, same screen, title, status text and
/// folder state. A double-click that changed nothing on a column tree is retried on the node's item.
bool nothing_changed(const ActionFingerprint& before, const ActionFingerprint& after);

/// The column item to double-click when DoubleClickNode did nothing: the first column with text. "" when none.
std::string fallback_item_column(const std::vector<std::string>& columns, const std::vector<std::string>& texts);

/// SAP GUI tree item types: 5 is a link (ClickLink activates it, DoubleClickItem does not).
constexpr int kTreeItemLink = 5;

// ---------------------------------------------------------------------------------------------------------------
// Grids and table controls
// ---------------------------------------------------------------------------------------------------------------

/// The FirstVisibleRow SAP lands on for `requested`: it never scrolls past the last full page.
int grid_scroll_target(int requested, int row_count, int visible_rows);

/// The grid did not move to the row it was told to (another control or a popup holds it).
bool grid_scroll_held(int requested, int first_visible_after, int row_count, int visible_rows);

struct TableRowPlan {
    bool valid = false;      ///< absolute_row is inside the table
    bool scroll = false;     ///< the row is outside the shown rows: set VerticalScrollbar.Position first
    int scroll_to = 0;
    int visible_index = 0;   ///< the row's index among the shown rows after scrolling
};

/// How to reach a table control's absolute row: rows on screen start at VerticalScrollbar.Position.
TableRowPlan table_row_plan(int absolute_row, int scroll_position, int visible_rows, int row_count);

}  // namespace fairyfly::sap
