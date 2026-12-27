# ---------------------------------------------------------------------------
# datazoo_link_core — Layer 1 pure C++20 protocol & crypto library.
# STRICT BOUNDARY: ZERO networking, ZERO OpenSSL::SSL, ZERO cpp-httplib,
# ZERO spdlog, ZERO SQLite, ZERO SAP/ERPL/Fairyfly product policy, ZERO HPKE.
# ---------------------------------------------------------------------------
add_library(datazoo_link_core STATIC
  src/errors.cpp
  src/clock.cpp
  src/crypto.cpp
  src/canonical_json.cpp
  src/jws.cpp
  src/signer.cpp
  src/trust_bundle.cpp
  src/sas.cpp
  src/tool_grammar.cpp
  src/frame_codec.cpp
  src/assertion.cpp
  src/approval_v2.cpp
  src/confirm.cpp
)
add_library(datazoo::link_core ALIAS datazoo_link_core)

target_include_directories(datazoo_link_core
  PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}/include"
)

target_link_libraries(datazoo_link_core
  PUBLIC
    OpenSSL::Crypto
    nlohmann_json::nlohmann_json
)
