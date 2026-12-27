#pragma once

#include <memory>
#include <string_view>
#include <vector>

#include "datazoo/link/node/proxy.hpp"

namespace datazoo::link::core {}
namespace datazoo::link::node {

using namespace ::datazoo::link::core;

// Cross-platform WinHTTP proxy list parser (splits on ';' or whitespace, matches target scheme
// such as "http=a:80;https=b:443", honors "<local>" bypass, and throws Error(ProxyInvalid)
// on malformed entries instead of failing open to DIRECT).
std::vector<ProxyRoute> parse_winhttp_proxy_list(std::string_view list,
                                                 std::string_view bypass,
                                                 std::string_view target_scheme,
                                                 std::string_view target_host,
                                                 ProxyOrigin origin);

// Platform adapter factory: WinHTTP on Windows, env-only fallback on POSIX.
std::unique_ptr<IProxyResolver> make_os_proxy_resolver();

#ifdef _WIN32
// Refuses ProxyOrigin::Discovered (WPAD) unconditionally before touching AcquireCredentialsHandleW.
std::unique_ptr<IProxyAuthenticator> make_win32_sspi_proxy_auth();
#endif

}  // namespace datazoo::link::node
