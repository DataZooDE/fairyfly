#pragma once
// The SAP Logon entries of this Windows user, for the window that asks which SAP system fairyfly starts when no local
// default is saved (startup_assistant.h). SAP Logon 7.40 and later keep them in the landscape file
// %APPDATA%\SAP\Common\SAPUILandscape.xml (<Service type="SAPGUI" name="..."/>, plus the files its <Include url=...>
// elements name, e.g. a global landscape on a share); older versions in %APPDATA%\SAP\Common\saplogon.ini
// ([Description] Item1=...). Read only; the names are what `fairyfly session default NAME` and `session launch NAME`
// take. Portable: the parsing is unit-tested, the files are read through the injected reader.
#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <vector>

#include "include/config/environment.h"

namespace fairyfly::sap {

/// The SAPGUI service names of a landscape file's XML, in file order, XML entities decoded.
std::vector<std::string> landscape_entry_names(const std::string& xml);
/// The local file paths of a landscape file's <Include url="file:..."> elements (other schemes are skipped).
std::vector<std::filesystem::path> landscape_includes(const std::string& xml);
/// The [Description] ItemN values of a saplogon.ini, in item order.
std::vector<std::string> saplogon_ini_entry_names(const std::string& ini);

/// Reads a file; nullopt when it cannot be read. Injected so tests need no files.
using ReadFile = std::function<std::optional<std::string>(const std::filesystem::path&)>;

/// Every SAP Logon entry name of this user: the landscape file and its includes (one level), else saplogon.ini;
/// trimmed, duplicates (case-insensitive) and empty names dropped, sorted case-insensitively. Empty when SAP Logon
/// has none or its files cannot be read (the window then lets the person type the name).
std::vector<std::string> logon_entry_names(const config::Environment& env, const ReadFile& read = {});

}  // namespace fairyfly::sap
