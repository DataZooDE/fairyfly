// COM side of the read-only guard: reads what the pure rules (read_only_rules.cpp) judge.
#include "include/com/control_views.h"
#include "include/read_only_guard.h"
#include "include/com/wrapper.h"
#include <spdlog/spdlog.h>

namespace fairyfly::sap {

std::string read_only_toolbar_button_rule(const ComGuiElement& shell, const std::string& button_id,
                                          const std::string& element_id, std::string& text,
                                          std::string& tooltip, const GuardContext& context) {
    if (!as_toolbar(shell).find_toolbar_button_labels(button_id, text, tooltip)) {
        spdlog::debug("Read-only guard could not read toolbar button '{}'; falling back to id rules",
                      element_id);
        text.clear();
        tooltip.clear();
    }
    return matched_read_only_rule("GuiButton", text, tooltip, element_id, context);
}

} // namespace fairyfly::sap
