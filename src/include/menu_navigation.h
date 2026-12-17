#pragma once

#include "com/wrapper.h"
#include "menu_label.h"
#include <nlohmann/json.hpp>
#include <string>
#include <vector>

namespace fairyfly::sap {

/// Enumerate the children of a menu bar or menu as
/// [{id, text, enabled, children:[...]}]. Never selects anything.
/// Text falls back to the control Name when empty. Depth is capped by
/// constants::MAX_ELEMENT_DEPTH.
nlohmann::json read_menu_tree(const ComGuiElementPtr& node, int depth = 0);

/// Up to `max` labels of one menu level closest to `wanted` (normalized edit distance), nearest first; empty when none
/// is close.
std::vector<std::string> closest_menu_labels(const std::string& wanted, const std::vector<std::string>& labels,
                                             size_t max = 3);

/// Where a menu path leads: the item, or the segment that matched nothing and the labels of that level.
struct MenuPathMatch {
    ComGuiElementPtr item;                 ///< nullptr when a segment matched nothing
    size_t failed_index = 0;               ///< the segment that matched nothing (item == nullptr)
    std::vector<std::string> available;    ///< the labels of that level (display_menu_label)
};
MenuPathMatch match_menu_path(const ComGuiElementPtr& root, const std::vector<std::string>& path);

/// Walk from root along a text path and return the matching menu item
/// (nullptr when a segment does not match). Never selects anything.
ComGuiElementPtr find_menu_by_path(const ComGuiElementPtr& root,
                                   const std::vector<std::string>& path);

} // namespace fairyfly::sap
