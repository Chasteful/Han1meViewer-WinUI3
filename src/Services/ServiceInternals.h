#pragma once
// Internal pure helpers shared by the service layer and its offline tests.
// Not part of the public include/hanime contract.
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace hanime::svc {

inline constexpr std::size_t kMaxCommentChars = 1000;
inline constexpr std::size_t kMaxHistoryEntries = 500;

std::string trim_ascii(std::string_view value);
// Rust str::trim equivalent (Unicode White_Space).
std::string trim_utf8(std::string_view value);
std::size_t utf8_char_count(std::string_view value);
std::string lower_ascii(std::string_view value);

// comments.rs pure validators (throw AppError on failure).
bool is_positive_id(std::string_view value);
std::string comment_text(const std::string& text, bool required);
std::string validate_csrf(const std::string& token);

// store.rs normalize_base_url (throws AppError::invalid).
std::string normalize_base_url(const std::string& raw);

// URL helpers (lenient, for already-normalized URLs).
std::string url_encode(std::string_view value);  // application/x-www-form-urlencoded
std::string url_host(const std::string& url);    // lower-case host (brackets kept for IPv6), or ""
std::string url_path(const std::string& url);    // raw path, "/" when empty
std::string url_scheme(const std::string& url);  // lower-case scheme, or ""
bool is_login_url(const std::string& url);
std::string append_query(std::string url, std::string_view key, std::string_view value);

std::int64_t now_millis();
std::int64_t now_seconds();

// UTF-8 <-> UTF-16 conversion for Win32 / std::filesystem interop.
std::wstring utf8_to_wide(std::string_view value);
std::string wide_to_utf8(std::wstring_view value);

std::optional<std::string> read_text_file(const std::string& path);
// Temp file + MoveFileExW(MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH); on failure
// optionally reports a short reason. Never throws.
bool write_file_atomic(const std::string& path, const std::string& content, std::string* error = nullptr);

}  // namespace hanime::svc
