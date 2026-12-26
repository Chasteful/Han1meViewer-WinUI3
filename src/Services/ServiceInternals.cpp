#include "ServiceInternals.h"

#include "hanime/Error.h"

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <system_error>
#include <vector>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

namespace hanime::svc {
namespace {

bool is_ascii_space(unsigned char c) {
    return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f' || c == '\v';
}

bool is_ascii_digit(unsigned char c) { return c >= '0' && c <= '9'; }

bool is_ascii_alnum(unsigned char c) {
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
}

// Decodes one UTF-8 scalar at `pos`. Returns false for malformed input.
bool decode_utf8(std::string_view s, std::size_t pos, char32_t* cp, std::size_t* len) {
    if (pos >= s.size()) return false;
    const auto b0 = static_cast<unsigned char>(s[pos]);
    auto cont = [&](std::size_t i) {
        return i < s.size() && (static_cast<unsigned char>(s[i]) & 0xC0) == 0x80;
    };
    if (b0 < 0x80) {
        *cp = b0;
        *len = 1;
        return true;
    }
    if ((b0 & 0xE0) == 0xC0 && cont(pos + 1)) {
        *cp = (static_cast<char32_t>(b0 & 0x1F) << 6) |
              static_cast<char32_t>(static_cast<unsigned char>(s[pos + 1]) & 0x3F);
        *len = 2;
        return true;
    }
    if ((b0 & 0xF0) == 0xE0 && cont(pos + 1) && cont(pos + 2)) {
        *cp = (static_cast<char32_t>(b0 & 0x0F) << 12) |
              (static_cast<char32_t>(static_cast<unsigned char>(s[pos + 1]) & 0x3F) << 6) |
              static_cast<char32_t>(static_cast<unsigned char>(s[pos + 2]) & 0x3F);
        *len = 3;
        return true;
    }
    if ((b0 & 0xF8) == 0xF0 && cont(pos + 1) && cont(pos + 2) && cont(pos + 3)) {
        *cp = (static_cast<char32_t>(b0 & 0x07) << 18) |
              (static_cast<char32_t>(static_cast<unsigned char>(s[pos + 1]) & 0x3F) << 12) |
              (static_cast<char32_t>(static_cast<unsigned char>(s[pos + 2]) & 0x3F) << 6) |
              static_cast<char32_t>(static_cast<unsigned char>(s[pos + 3]) & 0x3F);
        *len = 4;
        return true;
    }
    return false;
}

// Unicode White_Space (what Rust's char::is_whitespace / str::trim use).
bool is_unicode_space(char32_t cp) {
    if (cp == 0x09 || cp == 0x0A || cp == 0x0B || cp == 0x0C || cp == 0x0D || cp == 0x20) return true;
    if (cp == 0x85 || cp == 0xA0 || cp == 0x1680) return true;
    if (cp >= 0x2000 && cp <= 0x200A) return true;
    if (cp == 0x2028 || cp == 0x2029 || cp == 0x202F || cp == 0x205F || cp == 0x3000) return true;
    return false;
}

std::string format_base_url(const std::string& scheme, const std::string& userinfo,
                            const std::string& host, const std::string& port, const std::string& path) {
    std::string out = scheme + "://" + userinfo + host;
    if (!port.empty()) out += ":" + port;
    out += path;
    while (!out.empty() && out.back() == '/') out.pop_back();
    return out;
}

std::string windows_error_text(DWORD code) {
    wchar_t* buffer = nullptr;
    const DWORD len = FormatMessageW(
        FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS,
        nullptr, code, MAKELANGID(LANG_NEUTRAL, SUBLANG_DEFAULT), reinterpret_cast<wchar_t*>(&buffer), 0, nullptr);
    std::string text;
    if (len && buffer) {
        text = wide_to_utf8(std::wstring_view(buffer, len));
        while (!text.empty() && (text.back() == '\r' || text.back() == '\n' || text.back() == ' ')) text.pop_back();
    }
    if (buffer) LocalFree(buffer);
    if (text.empty()) text = "系统错误 " + std::to_string(code);
    return text;
}

}  // namespace

std::string trim_ascii(std::string_view value) {
    std::size_t begin = 0;
    std::size_t end = value.size();
    while (begin < end && is_ascii_space(static_cast<unsigned char>(value[begin]))) ++begin;
    while (end > begin && is_ascii_space(static_cast<unsigned char>(value[end - 1]))) --end;
    return std::string(value.substr(begin, end - begin));
}

std::string trim_utf8(std::string_view value) {
    std::size_t begin = 0;
    std::size_t end = value.size();
    while (begin < end) {
        char32_t cp = 0;
        std::size_t len = 0;
        if (!decode_utf8(value, begin, &cp, &len) || !is_unicode_space(cp)) break;
        begin += len;
    }
    while (end > begin) {
        std::size_t start = end - 1;
        while (start > begin && (static_cast<unsigned char>(value[start]) & 0xC0) == 0x80) --start;
        char32_t cp = 0;
        std::size_t len = 0;
        if (!decode_utf8(value, start, &cp, &len) || start + len != end) break;
        if (!is_unicode_space(cp)) break;
        end = start;
    }
    return std::string(value.substr(begin, end - begin));
}

std::size_t utf8_char_count(std::string_view value) {
    std::size_t count = 0;
    for (const char ch : value) {
        if ((static_cast<unsigned char>(ch) & 0xC0) != 0x80) ++count;
    }
    return count;
}

std::string lower_ascii(std::string_view value) {
    std::string out(value);
    for (char& ch : out) {
        if (ch >= 'A' && ch <= 'Z') ch = static_cast<char>(ch - 'A' + 'a');
    }
    return out;
}

bool is_positive_id(std::string_view value) {
    if (value.empty() || value.size() > 128) return false;
    for (const char ch : value) {
        if (!is_ascii_digit(static_cast<unsigned char>(ch))) return false;
    }
    return true;
}

std::string comment_text(const std::string& text, bool required) {
    const std::string trimmed = trim_utf8(text);
    const std::size_t length = utf8_char_count(trimmed);
    if ((required && length == 0) || length > kMaxCommentChars) {
        if (length == 0) throw AppError::invalid("评论内容不能为空。");
        throw AppError::invalid("评论内容不能超过 1000 个字符。");
    }
    return trimmed;
}

std::string validate_csrf(const std::string& token) {
    const std::string trimmed = trim_utf8(token);
    bool ok = !trimmed.empty() && trimmed.size() <= 2048;
    if (ok) {
        for (const char ch : trimmed) {
            const auto b = static_cast<unsigned char>(ch);
            if (b < 0x21 || b > 0x7E) {
                ok = false;
                break;
            }
        }
    }
    if (!ok) throw AppError::auth("评论会话已失效，请刷新评论后重试。");
    return trimmed;
}

std::string normalize_base_url(const std::string& raw) {
    const std::string trimmed = trim_utf8(raw);
    if (trimmed.empty()) throw AppError::invalid("站点地址不能为空");

    std::string candidate = trimmed.find("://") == std::string::npos ? "https://" + trimmed : trimmed;
    const std::size_t scheme_end = candidate.find("://");
    const std::string scheme = lower_ascii(std::string_view(candidate).substr(0, scheme_end));
    if (scheme != "http" && scheme != "https") {
        throw AppError::invalid("站点地址必须以 http:// 或 https:// 开头");
    }
    std::string rest = candidate.substr(scheme_end + 3);

    for (const char ch : rest) {
        const auto b = static_cast<unsigned char>(ch);
        if (b <= 0x20 || b == 0x7F) throw AppError::invalid("站点地址格式不正确");
    }
    const std::size_t cut = rest.find_first_of("?#");
    if (cut != std::string::npos) rest.resize(cut);

    const std::size_t slash = rest.find('/');
    std::string authority = rest.substr(0, slash == std::string::npos ? rest.size() : slash);
    std::string path = slash == std::string::npos ? std::string() : rest.substr(slash);

    if (authority.empty()) throw AppError::invalid("站点地址格式不正确");

    std::string userinfo;
    const std::size_t at = authority.rfind('@');
    if (at != std::string::npos) {
        userinfo = authority.substr(0, at) + "@";
        authority = authority.substr(at + 1);
    }

    std::string host;
    std::string port;
    if (!authority.empty() && authority.front() == '[') {
        const std::size_t close = authority.find(']');
        if (close == std::string::npos) throw AppError::invalid("站点地址格式不正确");
        const std::string inner = authority.substr(1, close - 1);
        if (inner.empty()) throw AppError::invalid("站点地址格式不正确");
        for (const char ch : inner) {
            if (!(is_ascii_alnum(static_cast<unsigned char>(ch)) || ch == ':' || ch == '.' || ch == '%')) {
                throw AppError::invalid("站点地址格式不正确");
            }
        }
        host = "[" + lower_ascii(inner) + "]";
        const std::string tail = authority.substr(close + 1);
        if (!tail.empty()) {
            if (tail.front() != ':') throw AppError::invalid("站点地址格式不正确");
            port = tail.substr(1);
        }
    } else {
        const std::size_t colon = authority.rfind(':');
        if (colon != std::string::npos) {
            host = authority.substr(0, colon);
            port = authority.substr(colon + 1);
        } else {
            host = authority;
        }
        if (host.empty()) throw AppError::invalid("站点地址缺少域名");
        for (const char ch : host) {
            const auto b = static_cast<unsigned char>(ch);
            if (b >= 0x80) continue;  // non-ASCII hostnames are passed through (libcurl may IDN-encode)
            if (!(is_ascii_alnum(b) || ch == '-' || ch == '.' || ch == '_')) {
                throw AppError::invalid("站点地址格式不正确");
            }
        }
        host = lower_ascii(host);
    }

    if (!port.empty()) {
        long long value = 0;
        for (const char ch : port) {
            if (!is_ascii_digit(static_cast<unsigned char>(ch))) {
                throw AppError::invalid("站点地址格式不正确");
            }
            value = value * 10 + (ch - '0');
            if (value > 65535) throw AppError::invalid("站点地址格式不正确");
        }
        if ((scheme == "http" && value == 80) || (scheme == "https" && value == 443)) {
            port.clear();
        } else {
            port = std::to_string(value);
        }
    }

    // Percent-encode spaces/control in the path defensively (the reference Url parser does the
    // same); they were rejected above only for the authority, so allow them in the path.
    std::string encoded_path;
    encoded_path.reserve(path.size());
    for (const char ch : path) {
        const auto b = static_cast<unsigned char>(ch);
        if (b <= 0x20 || b == 0x7F) {
            char buf[4];
            std::snprintf(buf, sizeof(buf), "%%%02X", static_cast<unsigned>(b));
            encoded_path += buf;
        } else {
            encoded_path += ch;
        }
    }

    return format_base_url(scheme, userinfo, host, port, encoded_path);
}

std::string url_encode(std::string_view value) {
    static const char* kHex = "0123456789ABCDEF";
    std::string out;
    out.reserve(value.size() * 3);
    for (const char ch : value) {
        const auto b = static_cast<unsigned char>(ch);
        if (is_ascii_alnum(b) || ch == '-' || ch == '_' || ch == '.' || ch == '~') {
            out += ch;
        } else if (ch == ' ') {
            out += '+';
        } else {
            out += '%';
            out += kHex[(b >> 4) & 0x0F];
            out += kHex[b & 0x0F];
        }
    }
    return out;
}

std::string url_scheme(const std::string& url) {
    const std::size_t p = url.find("://");
    if (p == std::string::npos) return {};
    return lower_ascii(std::string_view(url).substr(0, p));
}

std::string url_host(const std::string& url) {
    const std::size_t p = url.find("://");
    if (p == std::string::npos) return {};
    const std::size_t start = p + 3;
    std::size_t end = url.find_first_of("/?#", start);
    if (end == std::string::npos) end = url.size();
    std::string authority = url.substr(start, end - start);
    const std::size_t at = authority.rfind('@');
    if (at != std::string::npos) authority = authority.substr(at + 1);
    if (!authority.empty() && authority.front() == '[') {
        const std::size_t close = authority.find(']');
        if (close == std::string::npos) return {};
        return lower_ascii(std::string_view(authority).substr(0, close + 1));
    }
    const std::size_t colon = authority.rfind(':');
    if (colon != std::string::npos) authority = authority.substr(0, colon);
    return lower_ascii(authority);
}

std::string url_path(const std::string& url) {
    const std::size_t p = url.find("://");
    if (p == std::string::npos) return "/";
    const std::size_t start = p + 3;
    const std::size_t slash = url.find_first_of("/?#", start);
    if (slash == std::string::npos || url[slash] != '/') return "/";
    const std::size_t end = url.find_first_of("?#", slash);
    std::string path = url.substr(slash, end == std::string::npos ? std::string::npos : end - slash);
    if (path.empty()) return "/";
    return path;
}

bool is_login_url(const std::string& url) {
    std::string path = url_path(url);
    while (!path.empty() && path.back() == '/') path.pop_back();
    const std::string suffix = "/login";
    return path.size() >= suffix.size() &&
           path.compare(path.size() - suffix.size(), suffix.size(), suffix) == 0;
}

std::string append_query(std::string url, std::string_view key, std::string_view value) {
    url += url.find('?') == std::string::npos ? '?' : '&';
    url += url_encode(key);
    url += '=';
    url += url_encode(value);
    return url;
}

std::int64_t now_millis() {
    using namespace std::chrono;
    return duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count();
}

std::int64_t now_seconds() {
    using namespace std::chrono;
    return duration_cast<seconds>(system_clock::now().time_since_epoch()).count();
}

std::wstring utf8_to_wide(std::string_view value) {
    if (value.empty()) return {};
    const int need = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, value.data(),
                                         static_cast<int>(value.size()), nullptr, 0);
    if (need <= 0) {
        // Fall back to a lenient conversion so odd bytes never crash.
        const int loose = MultiByteToWideChar(CP_UTF8, 0, value.data(), static_cast<int>(value.size()), nullptr, 0);
        if (loose <= 0) return {};
        std::wstring out(static_cast<std::size_t>(loose), L'\0');
        MultiByteToWideChar(CP_UTF8, 0, value.data(), static_cast<int>(value.size()), out.data(), loose);
        return out;
    }
    std::wstring out(static_cast<std::size_t>(need), L'\0');
    MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, value.data(), static_cast<int>(value.size()), out.data(), need);
    return out;
}

std::string wide_to_utf8(std::wstring_view value) {
    if (value.empty()) return {};
    const int need = WideCharToMultiByte(CP_UTF8, 0, value.data(), static_cast<int>(value.size()), nullptr, 0, nullptr, nullptr);
    if (need <= 0) return {};
    std::string out(static_cast<std::size_t>(need), '\0');
    WideCharToMultiByte(CP_UTF8, 0, value.data(), static_cast<int>(value.size()), out.data(), need, nullptr, nullptr);
    return out;
}

std::optional<std::string> read_text_file(const std::string& path) {
    std::ifstream in(std::filesystem::path(utf8_to_wide(path)), std::ios::binary);
    if (!in) return std::nullopt;
    std::string data;
    in.seekg(0, std::ios::end);
    const auto size = in.tellg();
    if (size < 0) return std::nullopt;
    data.resize(static_cast<std::size_t>(size));
    in.seekg(0, std::ios::beg);
    if (!data.empty()) in.read(data.data(), static_cast<std::streamsize>(data.size()));
    if (in.bad()) return std::nullopt;
    return data;
}

bool write_file_atomic(const std::string& path, const std::string& content, std::string* error) {
    namespace fs = std::filesystem;
    const std::wstring wide_path = utf8_to_wide(path);
    if (wide_path.empty()) {
        if (error) *error = "无效的文件路径";
        return false;
    }
    const fs::path target(wide_path);
    const fs::path temp(wide_path + L".tmp");

    std::error_code ec;
    if (target.has_parent_path()) fs::create_directories(target.parent_path(), ec);

    {
        std::ofstream out(temp, std::ios::binary | std::ios::trunc);
        if (!out) {
            if (error) *error = "无法创建临时文件";
            return false;
        }
        out.write(content.data(), static_cast<std::streamsize>(content.size()));
        out.flush();
        if (!out) {
            if (error) *error = "写入临时文件失败";
            out.close();
            DeleteFileW(temp.c_str());
            return false;
        }
    }

    if (MoveFileExW(temp.c_str(), target.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        return true;
    }
    const DWORD first_error = GetLastError();
    // Mirrors the reference fallback: remove the destination and retry the rename once.
    DeleteFileW(target.c_str());
    if (MoveFileExW(temp.c_str(), target.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        return true;
    }
    const DWORD second_error = GetLastError();
    DeleteFileW(temp.c_str());
    if (error) *error = windows_error_text(second_error == 0 ? first_error : second_error);
    return false;
}

}  // namespace hanime::svc
