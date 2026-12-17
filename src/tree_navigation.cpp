// Pure tree, grid and table decisions (tree_navigation.h): no COM.
#include "include/tree_navigation.h"
#include "include/string_utils.h"

#include <algorithm>

namespace fairyfly::sap {

std::vector<std::string> split_tree_path(const std::string&) { return {}; }
LabelMatch match_label(const std::vector<std::string>&, const std::string&) { return {}; }
TreePathResult resolve_tree_path(TreeSource&, const std::vector<std::string>&) { return {}; }
std::vector<std::string> visible_tree_nodes(const std::vector<std::string>&,
                                            const std::function<std::string(const std::string&)>&,
                                            const std::function<bool(const std::string&)>&) { return {}; }
TreeViewport tree_viewport(const std::vector<std::string>&, const std::string&, int, int) { return {}; }
bool nothing_changed(const ActionFingerprint&, const ActionFingerprint&) { return false; }
std::string fallback_item_column(const std::vector<std::string>&, const std::vector<std::string>&) { return {}; }
int grid_scroll_target(int requested, int, int) { return requested; }
bool grid_scroll_held(int, int, int, int) { return false; }
TableRowPlan table_row_plan(int, int, int, int) { return {}; }

}  // namespace fairyfly::sap
