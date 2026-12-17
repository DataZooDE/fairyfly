#include "include/screen_diff.h"

namespace fairyfly {
namespace sap {

using nlohmann::json;

std::string screen_read_identity(const json&) { return {}; }

std::optional<json> diff_screen_reads(const json&, const json&, const std::set<std::string>&,
                                      const ScreenDiffOptions&) {
    return std::nullopt;
}

std::string screen_diff_markdown(const json&) { return {}; }

ScreenReadCache::ScreenReadCache(std::size_t reads_per_scope, std::size_t max_scopes)
    : reads_per_scope_(reads_per_scope), max_scopes_(max_scopes) {}

json ScreenReadCache::answer(const std::string&, const std::string&, const json& read, bool) { return read; }

void ScreenReadCache::note_filled(const std::string&, const std::vector<std::string>&) {}

}  // namespace sap
}  // namespace fairyfly
