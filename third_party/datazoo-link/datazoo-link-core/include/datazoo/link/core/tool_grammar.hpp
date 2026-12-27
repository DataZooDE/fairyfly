#pragma once

#include <cstddef>
#include <string_view>

namespace datazoo::link::core {

// Product-configurable tool-name grammar policy.
// Allows e.g. Escurel to accept simple identifiers ("update_page") while
// ERPL enforces dotted pack.tool names ("core.read_table").
enum class ToolGrammarKind {
    DottedPackTool,    // Must be >= 2 dot-separated segments (e.g. "core.read_table")
    SimpleIdentifier,  // Must be exactly 1 segment, no dots (e.g. "update_page")
    DottedOrSimple,    // 1 or more dot-separated segments
};

struct ToolGrammar {
    ToolGrammarKind kind = ToolGrammarKind::DottedOrSimple;
    size_t max_len = 128;

    static constexpr ToolGrammar dotted_pack_tool(size_t max_len = 128) noexcept {
        return ToolGrammar{ToolGrammarKind::DottedPackTool, max_len};
    }

    static constexpr ToolGrammar simple_identifier(size_t max_len = 128) noexcept {
        return ToolGrammar{ToolGrammarKind::SimpleIdentifier, max_len};
    }

    static constexpr ToolGrammar dotted_or_simple(size_t max_len = 128) noexcept {
        return ToolGrammar{ToolGrammarKind::DottedOrSimple, max_len};
    }

    // Strictly validates tool name against grammar and universal safety invariants:
    // rejects empty, overlong, whitespace, control chars, path separators, wildcards,
    // leading/trailing/empty dot segments, and non-alpha segment starts.
    bool is_valid(std::string_view name) const noexcept;
};

}  // namespace datazoo::link::core
