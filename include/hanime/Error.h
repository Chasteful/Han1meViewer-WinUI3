#pragma once
#include <stdexcept>
#include <string>
#include <utility>

namespace hanime {

// Stable machine-readable code + human-readable Chinese message, matching the reference AppError.
class AppError : public std::runtime_error {
public:
    AppError(std::string codeValue, std::string messageValue)
        : std::runtime_error(messageValue), code_(std::move(codeValue)), message_(std::move(messageValue)) {}
    const std::string& code() const noexcept { return code_; }
    const std::string& message() const noexcept { return message_; }

    static AppError network(std::string m) { return AppError("network", std::move(m)); }
    static AppError parse(std::string m) { return AppError("parse", std::move(m)); }
    static AppError auth(std::string m) { return AppError("auth", std::move(m)); }
    static AppError blocked(std::string m) { return AppError("blocked", std::move(m)); }
    static AppError not_found(std::string m) { return AppError("not_found", std::move(m)); }
    static AppError invalid(std::string m) { return AppError("invalid", std::move(m)); }
    static AppError internal(std::string m) { return AppError("internal", std::move(m)); }

private:
    std::string code_;
    std::string message_;
};

}  // namespace hanime
