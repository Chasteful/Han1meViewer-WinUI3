#pragma once
// C ABI entry point for the Python test suites. The DLL wraps the real C++ production
// code; Python owns test logic and assertions.
#include <nlohmann/json.hpp>

#include <functional>
#include <string>

namespace hanime::testbridge {

using json = nlohmann::json;
using Handler = std::function<json(const json&)>;

void register_handler(const std::string& name, Handler handler);
json dispatch(const std::string& command, const json& args);

// Each translation unit registers its command handlers here.
void register_parser_handlers();
void register_service_handlers();
void register_proxy_handlers();

}  // namespace hanime::testbridge
