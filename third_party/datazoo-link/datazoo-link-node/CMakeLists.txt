# ---------------------------------------------------------------------------
# datazoo_link_node — Layer 2 generic node runtime (WSS, HTTP, proxy,
# pairing client, enrollment store, replay ledger, relay link client).
# ZERO SAP / ERPL / Quack / Fairyfly product policy.
# ---------------------------------------------------------------------------
add_library(datazoo_link_node STATIC
  src/proxy.cpp
  src/proxy_winhttp.cpp
  src/http_client.cpp
  src/ws_transport.cpp
  src/replay_ledger.cpp
  src/enrollment_store.cpp
  src/pairing_client.cpp
  src/relay_link_client.cpp
)
add_library(datazoo::link_node ALIAS datazoo_link_node)

target_include_directories(datazoo_link_node
  PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}/include"
)

if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/../third_party/cpp-httplib/httplib.h")
  set(DZ_NODE_HTTPLIB_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../third_party/cpp-httplib")
else()
  set(DZ_NODE_HTTPLIB_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../../third_party/cpp-httplib")
endif()
target_include_directories(datazoo_link_node SYSTEM PRIVATE "${DZ_NODE_HTTPLIB_DIR}")

target_compile_definitions(datazoo_link_node
  PRIVATE
    CPPHTTPLIB_OPENSSL_SUPPORT
    CPPHTTPLIB_TCP_NODELAY=true
    CPPHTTPLIB_WEBSOCKET_MAX_PAYLOAD_LENGTH=8454144
)
if(NOT WIN32)
  target_compile_definitions(datazoo_link_node PRIVATE CPPHTTPLIB_SEND_FLAGS=MSG_NOSIGNAL)
endif()

target_link_libraries(datazoo_link_node
  PUBLIC
    datazoo::link_core
    OpenSSL::SSL
    spdlog::spdlog
    Threads::Threads
)

if(WIN32)
  target_link_libraries(datazoo_link_node PUBLIC winhttp secur32 ws2_32 mswsock crypt32 advapi32)
endif()
