// The SAP Logon entries of this user (include/sap_logon_entries.h).
#include "include/sap_logon_entries.h"

#include <algorithm>
#include <cctype>
#include <fstream>
#include <map>
#include <sstream>

namespace fairyfly::sap {

namespace {

std::string trim(const std::string& s) {
    const auto first = s.find_first_not_of(" \t\r\n");
    if (first == std::string::npos) return {};
    return s.substr(first, s.find_last_not_of(" \t\r\n") - first + 1);
}

std::string lower(std::string s) {
    for (auto& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

std::string decode_entities(const std::string& s) {
    static const std::pair<const char*, const char*> entities[] = {
        {"&amp;", "&"}, {"&lt;", "<"}, {"&gt;", ">"}, {"&quot;", "\""}, {"&apos;", "'"}};
    std::string out;
    for (size_t i = 0; i < s.size();) {
        bool replaced = false;
        if (s[i] == '&') {
            for (const auto& [from, to] : entities) {
                const std::string f(from);
                if (s.compare(i, f.size(), f) == 0) {
                    out += to;
                    i += f.size();
                    replaced = true;
                    break;
                }
            }
        }
        if (!replaced) out += s[i++];
    }
    return out;
}

/// The attributes of every start tag named `tag` (<Service ...>), names lower-cased.
std::vector<std::map<std::string, std::string>> tags(const std::string& xml, const std::string& tag) {
    std::vector<std::map<std::string, std::string>> out;
    const std::string open = "<" + tag;
    for (size_t at = xml.find(open); at != std::string::npos; at = xml.find(open, at + open.size())) {
        const size_t after = at + open.size();
        if (after >= xml.size() || !(std::isspace(static_cast<unsigned char>(xml[after])) || xml[after] == '/' || xml[after] == '>'))
            continue;  // <Services> is not <Service
        const size_t end = xml.find('>', after);
        if (end == std::string::npos) break;
        const std::string body = xml.substr(after, end - after);
        std::map<std::string, std::string> attrs;
        size_t i = 0;
        while (i < body.size()) {
            while (i < body.size() && (std::isspace(static_cast<unsigned char>(body[i])) || body[i] == '/')) ++i;
            const size_t name_start = i;
            while (i < body.size() && body[i] != '=' && !std::isspace(static_cast<unsigned char>(body[i]))) ++i;
            const std::string name = lower(body.substr(name_start, i - name_start));
            while (i < body.size() && std::isspace(static_cast<unsigned char>(body[i]))) ++i;
            if (i >= body.size() || body[i] != '=') {
                if (i == name_start) ++i;
                continue;
            }
            ++i;
            while (i < body.size() && std::isspace(static_cast<unsigned char>(body[i]))) ++i;
            if (i >= body.size() || (body[i] != '"' && body[i] != '\'')) continue;
            const char quote = body[i++];
            const size_t value_end = body.find(quote, i);
            if (value_end == std::string::npos) break;
            attrs[name] = decode_entities(body.substr(i, value_end - i));
            i = value_end + 1;
        }
        out.push_back(std::move(attrs));
    }
    return out;
}

/// "file:///C:/x%20y/a.xml" -> C:/x y/a.xml; nullopt for other schemes.
std::optional<std::filesystem::path> file_url_path(const std::string& url) {
    if (lower(url.substr(0, 5)) != "file:") return std::nullopt;
    std::string rest = url.substr(5);
    if (rest.rfind("///", 0) == 0) rest = rest.substr(3);           // file:///C:/...
    else if (rest.rfind("//", 0) == 0) return std::nullopt;          // file://server/share/...: a share, never read
    std::string decoded;
    for (size_t i = 0; i < rest.size(); ++i) {
        if (rest[i] == '%' && i + 2 < rest.size() && std::isxdigit(static_cast<unsigned char>(rest[i + 1])) &&
            std::isxdigit(static_cast<unsigned char>(rest[i + 2]))) {
            decoded += static_cast<char>(std::stoi(rest.substr(i + 1, 2), nullptr, 16));
            i += 2;
        } else {
            decoded += rest[i];
        }
    }
    if (decoded.empty()) return std::nullopt;
    return std::filesystem::path(decoded);
}

constexpr std::uintmax_t kMaxFileBytes = 8u * 1024 * 1024;   // a landscape file is a few hundred KB at most

std::optional<std::string> read_whole_file(const std::filesystem::path& path) {
    std::error_code ec;
    const auto size = std::filesystem::file_size(path, ec);
    if (ec || size > kMaxFileBytes) return std::nullopt;
    std::ifstream in(path, std::ios::binary);
    if (!in) return std::nullopt;
    std::ostringstream text;
    text << in.rdbuf();
    return text.str();
}

}  // namespace

/// The XML without its comments: a commented-out entry is not listed.
std::string without_comments(const std::string& xml) {
    std::string out;
    size_t at = 0;
    for (size_t open = xml.find("<!--"); open != std::string::npos; open = xml.find("<!--", at)) {
        out.append(xml, at, open - at);
        const size_t close = xml.find("-->", open + 4);
        if (close == std::string::npos) return out;
        at = close + 3;
    }
    out.append(xml, at, std::string::npos);
    return out;
}

std::vector<std::string> landscape_entry_names(const std::string& raw) {
    const std::string xml = without_comments(raw);
    std::vector<std::string> out;
    for (const auto& attrs : tags(xml, "Service")) {
        const auto type = attrs.find("type");
        const auto name = attrs.find("name");
        if (name == attrs.end()) continue;
        if (type != attrs.end() && lower(type->second) != "sapgui") continue;  // e.g. NWBC/Fiori entries
        out.push_back(name->second);
    }
    return out;
}

std::vector<std::filesystem::path> landscape_includes(const std::string& raw) {
    const std::string xml = without_comments(raw);
    std::vector<std::filesystem::path> out;
    for (const auto& attrs : tags(xml, "Include")) {
        const auto url = attrs.find("url");
        if (url == attrs.end()) continue;
        auto path = file_url_path(url->second);
        // local files only: a share (\\server\..., file://server/...) would be read while a call waits and may send
        // the Windows login to that server (crew review); its entries can still be typed into the window
        if (!path) continue;
        const std::string text = path->generic_string();
        if (text.rfind("//", 0) == 0 || text.rfind("\\\\", 0) == 0) continue;
        out.push_back(*path);
        if (out.size() >= 8) break;
    }
    return out;
}

std::vector<std::string> saplogon_ini_entry_names(const std::string& ini) {
    std::vector<std::pair<int, std::string>> items;
    std::istringstream in(ini);
    std::string line;
    bool in_description = false;
    while (std::getline(in, line)) {
        line = trim(line);
        if (line.empty() || line[0] == ';') continue;
        if (line.front() == '[') {
            in_description = lower(line) == "[description]";
            continue;
        }
        if (!in_description) continue;
        const auto eq = line.find('=');
        if (eq == std::string::npos) continue;
        const std::string key = lower(trim(line.substr(0, eq)));
        if (key.rfind("item", 0) != 0 || key.size() == 4) continue;
        const std::string number = key.substr(4);
        if (number.find_first_not_of("0123456789") != std::string::npos || number.size() > 6) continue;
        items.emplace_back(std::stoi(number), trim(line.substr(eq + 1)));
    }
    std::stable_sort(items.begin(), items.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
    std::vector<std::string> out;
    for (auto& item : items) out.push_back(std::move(item.second));
    return out;
}

std::vector<std::string> logon_entry_names(const config::Environment& env, const ReadFile& read) {
    const ReadFile reader = read ? read : ReadFile(read_whole_file);
    const std::string app_data = env.get(config::env::kAppData);
    std::vector<std::string> names;
    if (!app_data.empty()) {
        const std::filesystem::path common = std::filesystem::path(app_data) / "SAP" / "Common";
        if (const auto landscape = reader(common / "SAPUILandscape.xml")) {
            names = landscape_entry_names(*landscape);
            for (const auto& include : landscape_includes(*landscape))
                if (const auto included = reader(include))
                    for (auto& name : landscape_entry_names(*included)) names.push_back(std::move(name));
        }
        if (names.empty())
            if (const auto ini = reader(common / "saplogon.ini")) names = saplogon_ini_entry_names(*ini);
    }
    std::vector<std::string> out;
    for (auto& name : names) {
        name = trim(name);
        if (name.empty() || name.size() > 512 || name.find_first_of("\r\n") != std::string::npos) continue;
        const std::string key = lower(name);
        if (std::none_of(out.begin(), out.end(), [&](const std::string& seen) { return lower(seen) == key; }))
            out.push_back(name);
    }
    std::sort(out.begin(), out.end(), [](const std::string& a, const std::string& b) { return lower(a) < lower(b); });
    return out;
}

}  // namespace fairyfly::sap
