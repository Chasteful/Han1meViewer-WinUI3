// Exported C ABI for the Python test harness. Only compiled when native sources change;
// editing or running Python tests never invokes the C++ compiler.
#include "bridge.h"

#include "hanime/Error.h"

#include <exception>
#include <string>
#include <unordered_map>
#include <utility>

namespace hanime::testbridge {
namespace {

std::unordered_map<std::string, Handler>& registry() {
    static std::unordered_map<std::string, Handler> handlers;
    return handlers;
}

}  // namespace

void register_handler(const std::string& name, Handler handler) {
    registry()[name] = std::move(handler);
}

json dispatch(const std::string& command, const json& args) {
    try {
        static const bool initialized = [] {
            register_parser_handlers();
            register_service_handlers();
            register_proxy_handlers();
            return true;
        }();
        (void)initialized;
        const auto it = registry().find(command);
        if (it == registry().end()) {
            return {{"ok", false},
                    {"error", {{"kind", "unknown_command"}, {"message", command}}}};
        }
        return {{"ok", true}, {"result", it->second(args)}};
    } catch (const AppError& e) {
        return {{"ok", false},
                {"error",
                 {{"kind", "app"}, {"code", e.code()}, {"message", e.message()}}}};
    } catch (const std::exception& e) {
        return {{"ok", false},
                {"error", {{"kind", "exception"}, {"message", e.what()}}}};
    }
}

}  // namespace hanime::testbridge

extern "C" {

__declspec(dllexport) const char* hanime_test_call(const char* command, const char* args_json) {
    using namespace hanime::testbridge;
    nlohmann::json args = nlohmann::json::object();
    if (args_json != nullptr) {
        try {
            args = nlohmann::json::parse(args_json);
        } catch (const std::exception& e) {
            args = nlohmann::json::object();
            const std::string response =
                nlohmann::json{{"ok", false},
                               {"error",
                                {{"kind", "invalid_args"}, {"message", e.what()}}}}
                    .dump();
            thread_local std::string buffer;
            buffer = response;
            return buffer.c_str();
        }
    }
    thread_local std::string buffer;
    buffer = dispatch(command != nullptr ? command : "", args).dump();
    return buffer.c_str();
}

}  // extern "C"
