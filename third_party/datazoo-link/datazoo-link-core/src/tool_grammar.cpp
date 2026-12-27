#include "datazoo/link/core/tool_grammar.hpp"

#include <algorithm>

namespace datazoo::link::core {

namespace {

constexpr size_t kHardMaxToolNameLen = 256;

bool is_ascii_alpha(unsigned char c) noexcept {
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z');
}

bool is_segment_char(unsigned char c) noexcept {
    return is_ascii_alpha(c) || (c >= '0' && c <= '9') || c == '_' || c == '-';
}

}  // namespace

bool ToolGrammar::is_valid(std::string_view name) const noexcept {
    const size_t limit = std::min(max_len, kHardMaxToolNameLen);
    if (name.empty() || limit == 0 || name.size() > limit) {
        return false;
    }

    size_t segments = 0;
    size_t pos = 0;
    while (pos <= name.size()) {
        size_t dot = name.find('.', pos);
        std::string_view seg =
            (dot == std::string_view::npos) ? name.substr(pos) : name.substr(pos, dot - pos);
        if (seg.empty()) {
            return false;  // Rejects leading '.', trailing '.', and '..'.
        }
        if (!is_ascii_alpha(static_cast<unsigned char>(seg[0]))) {
            return false;
        }
        for (size_t i = 1; i < seg.size(); ++i) {
            if (!is_segment_char(static_cast<unsigned char>(seg[i]))) {
                return false;
            }
        }
        ++segments;
        if (dot == std::string_view::npos) break;
        pos = dot + 1;
    }

    switch (kind) {
        case ToolGrammarKind::DottedPackTool:
            return segments >= 2;
        case ToolGrammarKind::SimpleIdentifier:
            return segments == 1;
        case ToolGrammarKind::DottedOrSimple:
            return segments >= 1;
    }
    return false;
}

}  // namespace datazoo::link::core
