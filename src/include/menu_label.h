#pragma once
// Pure menu label helpers (no COM): shared by menu navigation and the read-only guard.
#include <string>
#include <vector>

namespace fairyfly::sap {

/// Lower-case ASCII, strip '&' accelerator markers, collapse blanks and drop a trailing ellipsis ("..." or U+2026,
/// which some SAP GUI themes add to entries that open a dialog).
std::string normalize_menu_label(const std::string& label);

/// A label as shown to a caller: '&' accelerator markers removed, blanks trimmed (case and dots kept).
std::string display_menu_label(const std::string& label);

/// Split "Runtime Errors/Display" into path segments (trimmed, empty segments dropped).
std::vector<std::string> split_menu_path(const std::string& path);

/// True when two menu labels are equal after normalize_menu_label.
bool menu_label_matches(const std::string& actual, const std::string& wanted);

} // namespace fairyfly::sap
