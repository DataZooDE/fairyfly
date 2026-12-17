// Window-level and grid/menu actions for ComAutomationEngine: doubleclick_grid_cell,
// send_key, close_popup, read_menu and select_menu.
#include "include/com/control_views.h"
#include "include/shell_kind.h"
#include "include/com_automation_engine.h"
#include "include/action_status.h"
#include "include/constants.h"
#include "include/menu_navigation.h"
#include "include/read_only_guard.h"
#include "include/vkey.h"
#include <spdlog/spdlog.h>
#include <chrono>
#include <thread>

namespace fairyfly {
namespace sap {

namespace {

/// Single switch point for status-bar handling of the actions in this file.
/// Replace the body with the shared attach_status_bar helper once it exists.
/// Returns true when SAP rejected the action; `result` then holds the error.
bool apply_status_outcome(Result& result, const ActionStatus& before, const ActionStatus& after,
                          const std::string& element, bool submitting) {
    if (auto rejection = classify_action_status(before, after, element, submitting)) {
        result = *rejection;
        return true;
    }
    attach_status_message(result.data, before, after);
    return false;
}

Result exception_result(const std::exception& e, bool com) {
    return Result::fail(com ? "COM_ERROR" : "EXCEPTION", e.what());
}

} // namespace

Result ComAutomationEngine::doubleclick_grid_cell(const ElementId& element, int row,
                                                  const std::string& column) {
    const Stopwatch timer;
    try {
        ElementId resolved = resolve_element_path(element);
        auto session = ensure_session();
        auto grid = session->find_element_by_id(resolved.path);
        if (!grid) {
            auto result = Result::fail("ELEMENT_NOT_FOUND", "GridView not found: " + resolved.path);
            result.error["element"] = resolved.path;
            return result;
        }
        const std::string type = grid->get_type();
        if (type != "GuiGridView" &&
            (type != "GuiShell" || !is_grid_shell(grid->get_string_property(L"SubType")))) {
            return Result::fail("WRONG_ELEMENT_TYPE", "Element is not a GridView");
        }

        const auto before_status = read_action_status(session);
        as_grid(*grid).doubleclick_grid_cell(row, column);
        session->wait_for_completion(500);
        const auto after_status = read_action_status(session);

        Result result;
        if (apply_status_outcome(result, before_status, after_status, resolved.path, true)) {
            result.duration = timer.elapsed();
            return result;
        }
        result.status = Result::Status::Success;
        result.data["action"] = "doubleclick_grid_cell";
        result.data["element"] = resolved.path;
        result.data["row"] = row;
        result.data["column"] = column;
        result.duration = timer.elapsed();
        return result;
    } catch (const ComException& e) {
        return exception_result(e, true);
    } catch (const std::exception& e) {
        return exception_result(e, false);
    }
}

Result ComAutomationEngine::send_key(int vkey, const std::string& window) {
    const Stopwatch timer;
    try {
        auto session = ensure_session();
        ComGuiWindowPtr target;
        if (window.empty() || window == "@active") {
            target = session->get_active_window();
        } else {
            auto element = session->find_element_by_id(window);
            if (element) target = ComGuiWindow::create(element->get_dispatch());
        }
        if (!target) {
            auto result = Result::fail("WINDOW_NOT_FOUND", "Window not found: " +
                                       (window.empty() ? std::string("@active") : window));
            result.error["window"] = window;
            return result;
        }
        const std::string window_before = target->get_id();
        // The pre-action read stays fresh; the id shortcut applies only when the target is the active window.
        const bool target_is_active = window.empty() || window == "@active";
        const auto before_status = target_is_active ? read_action_status(session, window_before)
                                                    : read_action_status(session);

        // Issue #155: the screen before and after the key tells a navigation from a GUI that ignores input.
        const ScreenSnapshot screen_before = snapshot_of(session);
        bool busy_before = false;
        try { busy_before = session->is_busy(); } catch (const std::exception&) {}

        target->send_vkey(vkey);
        session->wait_for_completion(500);
        // The window that is active after the key is also reported below: fetch it once.
        const std::string window_after = get_active_window_id().id;
        const auto after_status = read_action_status(session, window_after);

        Result result;
        // Enter, Execute (F8) and Save (Ctrl+S = 11) submit; other keys navigate.
        const bool submitting = vkey == 0 || vkey == 8 || vkey == 11;
        if (apply_status_outcome(result, before_status, after_status, window_before, submitting)) {
            result.duration = timer.elapsed();
            return result;
        }
        result.status = Result::Status::Success;
        result.data["action"] = "send_key";
        result.data["vkey"] = vkey;
        result.data["window"] = window_before;
        result.data["window_after"] = window_after;
        result.data["screen_changed"] = screen_snapshot_changed(screen_before, snapshot_of(session));
        result.data["busy_before"] = busy_before;
        result.duration = timer.elapsed();
        return result;
    } catch (const ComException& e) {
        return exception_result(e, true);
    } catch (const std::exception& e) {
        return exception_result(e, false);
    }
}

Result ComAutomationEngine::close_popup(int vkey) {
    const Stopwatch timer;
    try {
        auto session = ensure_session();
        auto window = session->get_active_window();
        if (!window) return Result::fail("NO_ACTIVE_WINDOW", "Could not get the active window");
        const std::string window_before = window->get_id();
        const int before_index = WindowId(window_before).get_index();
        if (classify_close_outcome(before_index, before_index) == CloseOutcome::NoPopup) {
            auto result = Result::fail("NO_POPUP",
                "The active window is the main window; there is no popup to close");
            result.error["window"] = window_before;
            return result;
        }

        const auto before_status = read_action_status(session, window_before);
        auto close_attempt = attempt_close(before_index,
            [&] { window->send_vkey(vkey); },
            [&] { window->close(); });
        if (close_attempt.method == CloseMethod::Unsupported) {
            auto result = Result::fail("CLOSE_NOT_SUPPORTED",
                "The popup could not be closed: SendVKey " + std::to_string(vkey) +
                " failed and the window Close method is unavailable. Original error: " +
                close_attempt.original_error);
            result.error["window"] = window_before;
            result.error["vkey"] = vkey;
            result.error["original_error"] = close_attempt.original_error;
            if (!close_attempt.close_error.empty()) result.error["close_error"] = close_attempt.close_error;
            result.duration = timer.elapsed();
            return result;
        }
        try { session->wait_for_completion(500); } catch (const ComException&) { /* poll below */ }

        int after_index = before_index;
        std::string window_after = window_before;
        const auto poll_closed = [&] {
            for (int attempt = 0; attempt < 20; ++attempt) {
                window_after = get_active_window_id().id;
                after_index = WindowId(window_after).get_index();
                if (classify_close_outcome(before_index, after_index) == CloseOutcome::Closed) return true;
                if (attempt < 19) std::this_thread::sleep_for(std::chrono::milliseconds(50));
            }
            return false;
        };
        bool closed = poll_closed();
        if (!closed && close_attempt.method == CloseMethod::Vkey) {
            close_attempt = fallback_close_when_still_open(before_index, after_index, close_attempt,
                                                           [&] { window->close(); });
            if (close_attempt.method == CloseMethod::WindowClose) closed = poll_closed();
        }

        if (!closed) {
            auto result = Result::fail("POPUP_STILL_OPEN",
                close_attempt.method == CloseMethod::WindowClose
                    ? std::string("The popup did not close after calling the window Close method")
                    : "The popup did not close after sending VKey " + std::to_string(vkey));
            result.error["window"] = window_before;
            result.error["vkey"] = vkey;
            result.duration = timer.elapsed();
            return result;
        }

        Result result;
        const auto after_status = read_action_status(session, window_after);
        if (apply_status_outcome(result, before_status, after_status, window_before, false)) {
            result.duration = timer.elapsed();
            return result;
        }
        result.status = Result::Status::Success;
        result.data["action"] = "close";
        result.data["vkey"] = vkey;
        result.data["method"] = close_attempt.method == CloseMethod::WindowClose ? "window_close" : "vkey";
        result.data["window_before"] = window_before;
        result.data["window_after"] = window_after;
        result.data["closed"] = true;
        result.duration = timer.elapsed();
        return result;
    } catch (const ComException& e) {
        return exception_result(e, true);
    } catch (const std::exception& e) {
        return exception_result(e, false);
    }
}

Result ComAutomationEngine::read_menu(const std::string& window) {
    const Stopwatch timer;
    try {
        ElementId resolved = resolve_element_path(ElementId((window.empty() ? "wnd[0]" : window) + "/mbar"));
        auto session = ensure_session();
        auto menubar = session->find_element_by_id(resolved.path);
        if (!menubar) {
            auto result = Result::fail("MENU_NOT_FOUND", "Menu bar not found: " + resolved.path);
            result.error["element"] = resolved.path;
            return result;
        }
        Result result;
        result.status = Result::Status::Success;
        result.data["action"] = "read_menu";
        result.data["element"] = resolved.path;
        result.data["menu"] = read_menu_tree(menubar);
        result.duration = timer.elapsed();
        return result;
    } catch (const ComException& e) {
        return exception_result(e, true);
    } catch (const std::exception& e) {
        return exception_result(e, false);
    }
}

Result ComAutomationEngine::select_menu(const std::string& menu_path, const std::string& window,
                                        bool read_only) {
    const Stopwatch timer;
    try {
        const auto segments = split_menu_path(menu_path);
        if (segments.empty()) return Result::fail("INVALID_MENU_PATH", "Menu path is empty");

        ElementId resolved = resolve_element_path(ElementId((window.empty() ? "wnd[0]" : window) + "/mbar"));
        auto session = ensure_session();
        auto menubar = session->find_element_by_id(resolved.path);
        if (!menubar) {
            auto result = Result::fail("MENU_NOT_FOUND", "Menu bar not found: " + resolved.path);
            result.error["element"] = resolved.path;
            return result;
        }
        const auto match = match_menu_path(menubar, segments);
        auto item = match.item;
        if (!item) {
            const std::string& failed = segments[match.failed_index];
            std::string matched_path;
            for (size_t i = 0; i < match.failed_index; ++i) matched_path += (i ? "/" : "") + segments[i];
            const auto closest = closest_menu_labels(failed, match.available);
            std::string message = "No menu item matches: " + menu_path + " (no '" + failed + "' " +
                                  (matched_path.empty() ? std::string("in the menu bar") : "under '" + matched_path + "'") + ")";
            if (!closest.empty()) message += ". Did you mean '" + closest.front() + "'?";
            auto result = Result::fail("MENU_ITEM_NOT_FOUND", message);
            result.error["menu_path"] = menu_path;
            result.error["failed_segment"] = failed;
            result.error["matched_path"] = matched_path;
            constexpr size_t kMaxListed = 30;
            nlohmann::json available = nlohmann::json::array();
            for (size_t i = 0; i < match.available.size() && i < kMaxListed; ++i) available.push_back(match.available[i]);
            result.error["available"] = available;
            if (match.available.size() > kMaxListed) result.error["available_truncated"] = true;
            result.error["closest"] = closest;
            // the menu depends on the screen (Utilities > Settings only exists inside the ABAP editor)
            try { result.error["transaction"] = session->get_transaction_code(); } catch (const std::exception&) {}
            try { result.error["program"] = session->get_program(); } catch (const std::exception&) {}
            try { result.error["screen_number"] = session->get_screen_number(); } catch (const std::exception&) {}
            result.error["suggestions"] = nlohmann::json::array(
                {"The menu depends on the current screen: read it (gui_screen_read) or list the menu (gui_menu_list)"});
            return result;
        }
        const std::string item_id = item->get_id();
        if (read_only) {
            // Judge the item that was actually matched, not just what the caller typed.
            std::string real_text;
            try { real_text = item->get_property_string(L"Text"); } catch (const std::exception&) {}
            const auto rule = matched_read_only_rule("GuiMenu", normalize_menu_segment(real_text), "", item_id,
                                                     read_guard_context());
            if (!rule.empty()) return make_read_only_refusal(item_id, "GuiMenu", real_text, "", rule);
        }
        if (!item->is_enabled()) {
            auto result = Result::fail("ELEMENT_DISABLED", "Menu item is disabled: " + menu_path);
            result.error["element"] = item_id;
            return result;
        }

        const auto before_status = read_action_status(session);
        item->select(true);
        session->wait_for_completion(500);
        const auto after_status = read_action_status(session);

        Result result;
        if (apply_status_outcome(result, before_status, after_status, item_id, true)) {
            result.duration = timer.elapsed();
            return result;
        }
        result.status = Result::Status::Success;
        result.data["action"] = "select_menu";
        result.data["menu_path"] = menu_path;
        result.data["element"] = item_id;
        result.data["window_after"] = get_active_window_id().id;
        result.duration = timer.elapsed();
        return result;
    } catch (const ComException& e) {
        return exception_result(e, true);
    } catch (const std::exception& e) {
        return exception_result(e, false);
    }
}

} // namespace sap
} // namespace fairyfly
