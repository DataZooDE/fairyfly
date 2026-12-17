#pragma once
// Screen diffs for gui_screen_read changes_only (2026-12-17): what changed since the caller's previous read of the
// same screen, by element id, grid row and tree node key. Pure: no COM; the MCP dispatcher keeps the cache.

#include <nlohmann/json.hpp>

#include <chrono>
#include <cstddef>
#include <functional>
#include <deque>
#include <list>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <vector>

namespace fairyfly {
namespace sap {

/// The screen a read shows: its window (wnd[N]), transaction, title, program and screen number, and for a popup the
/// main screen under it. "" when the read names no window (never diffed).
std::string screen_read_identity(const nlohmann::json& read);

struct ScreenDiffOptions {
    double whole_read_above = 0.6;   ///< more of the elements changed than this: the whole read is shorter to follow
    std::size_t fold_from = 4;       ///< this many fields that only switched editable/read-only become one entry
};

/// The changes from `before` to `after` (two successful screen reads of the same screen): the header of `after`
/// without elements/hierarchy/tabs, `changes_only: true`, `diff` counts and `changes` entries
/// (op "~" with `changes` {key: {from, to}}, `table`, `nodes`, `set_by_sap`; op "+" with `element`; op "-").
/// `filled`: ids the caller filled since `before`; other text changes are marked set_by_sap.
/// nullopt when too much changed (send `after` whole).
std::optional<nlohmann::json> diff_screen_reads(const nlohmann::json& before, const nlohmann::json& after,
                                                const std::set<std::string>& filled,
                                                const ScreenDiffOptions& options = {});

/// An element id without its session and window part ("usr/txtF0" for "@active/usr/txtF0" and
/// "/app/con[0]/ses[0]/wnd[0]/usr/txtF0"): fills and reads name a field the same way.
std::string field_key(const std::string& element_id);

/// Markdown of a diff from diff_screen_reads: a header, the counts and one line per change.
std::string screen_diff_markdown(const nlohmann::json& diff);

/// The last reads per caller scope (principal + connection) and read options, bounded in both.
class ScreenReadCache {
public:
    using Clock = std::function<std::chrono::seconds()>;
    /// `max_age`: older reads are not diffed against (a later conversation under the same token reads whole).
    explicit ScreenReadCache(std::size_t reads_per_scope = 3, std::size_t max_scopes = 64,
                             std::chrono::seconds max_age = std::chrono::seconds(600), Clock clock = {});

    /// Remembers `read` and answers it: with `changes_only` the diff against the latest remembered read of the same
    /// screen (same scope and options), else, or when there is none or too much changed, `read` itself.
    nlohmann::json answer(const std::string& scope, const std::string& options, const nlohmann::json& read,
                          bool changes_only);

    /// The caller filled these ids: their next text change is the caller's, not SAP's (used by the next answer).
    void note_filled(const std::string& scope, const std::vector<std::string>& ids);

private:
    struct Remembered {
        std::chrono::seconds at;
        nlohmann::json read;
    };
    std::size_t reads_per_scope_;
    std::size_t max_scopes_;
    std::chrono::seconds max_age_;
    Clock clock_;
    std::mutex mutex_;
    std::list<std::string> order_;   ///< scope keys, most recently used first
    std::map<std::string, std::deque<Remembered>> reads_;
    std::map<std::string, std::set<std::string>> filled_;
};

}  // namespace sap
}  // namespace fairyfly
