#include "include/menu_label.h"
#include "include/string_utils.h"
#include <cctype>

namespace fairyfly::sap {

std::string normalize_menu_label(const std::string& label) {
    std::string cleaned;
    bool blank = false;
    for (unsigned char c : label) {
        if (c == '&') continue;
        if (std::isspace(c)) { blank = true; continue; }
        if (blank && !cleaned.empty()) cleaned.push_back(' ');
        blank = false;
        cleaned.push_back(static_cast<char>(std::tolower(c)));
    }
    // "Settings..." / "Settings" + U+2026: the ellipsis marks an entry that opens a dialog, it is not part of the name
    for (bool stripped = true; stripped;) {
        stripped = false;
        if (cleaned.size() >= 3 && cleaned.compare(cleaned.size() - 3, 3, "...") == 0) {
            cleaned.resize(cleaned.size() - 3);
            stripped = true;
        } else if (cleaned.size() >= 3 && cleaned.compare(cleaned.size() - 3, 3, "\xE2\x80\xA6") == 0) {
            cleaned.resize(cleaned.size() - 3);
            stripped = true;
        }
        while (!cleaned.empty() && cleaned.back() == ' ') cleaned.pop_back();
    }
    return cleaned;
}

std::string display_menu_label(const std::string& label) {
    std::string shown;
    for (char c : label)
        if (c != '&') shown.push_back(c);
    return utils::trim(shown);
}

std::vector<std::string> split_menu_path(const std::string& path) {
    std::vector<std::string> segments;
    size_t start = 0;
    while (start <= path.size()) {
        const auto end = path.find('/', start);
        const auto piece = utils::trim(path.substr(start, end == std::string::npos ? end : end - start));
        if (!piece.empty()) segments.push_back(piece);
        if (end == std::string::npos) break;
        start = end + 1;
    }
    return segments;
}

bool menu_label_matches(const std::string& actual, const std::string& wanted) {
    const auto want = normalize_menu_label(wanted);
    return !want.empty() && normalize_menu_label(actual) == want;
}

} // namespace fairyfly::sap
