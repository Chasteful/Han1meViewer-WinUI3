#include "pch.h"
#include "MediaInfoProbe.h"
#include "hanime/Models.h"

#include <curl/curl.h>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <mutex>
#include <optional>
#include <sstream>
#include <thread>
#include <unordered_map>

namespace hanime::ui::video {
namespace {

// ---------------------------------------------------------------------------
// Small text / number helpers
// ---------------------------------------------------------------------------

std::string trim_copy(std::string s) {
    size_t a = 0;
    size_t b = s.size();
    while (a < b && static_cast<unsigned char>(s[a]) <= ' ') ++a;
    while (b > a && static_cast<unsigned char>(s[b - 1]) <= ' ') --b;
    return s.substr(a, b - a);
}

std::string to_lower_copy(std::string s) {
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

bool starts_with(const std::string& s, const char* prefix) {
    const size_t n = std::char_traits<char>::length(prefix);
    return s.size() >= n && s.compare(0, n, prefix) == 0;
}

bool starts_with_ci(const std::string& s, const char* prefix) {
    const size_t n = std::char_traits<char>::length(prefix);
    if (s.size() < n) return false;
    for (size_t i = 0; i < n; ++i) {
        if (std::tolower(static_cast<unsigned char>(s[i])) !=
            std::tolower(static_cast<unsigned char>(prefix[i]))) {
            return false;
        }
    }
    return true;
}

// MediaInfo often separates words with non-breaking or narrow no-break spaces.
std::string clean_value(std::string s) {
    const std::string nbsp = "\xC2\xA0";
    size_t pos = 0;
    while ((pos = s.find(nbsp, pos)) != std::string::npos) s.replace(pos, nbsp.size(), " ");
    const std::string narrow_nbsp = "\xE2\x80\xAF";
    pos = 0;
    while ((pos = s.find(narrow_nbsp, pos)) != std::string::npos) s.replace(pos, narrow_nbsp.size(), " ");
    for (char& c : s) {
        if (c == '\r' || c == '\n' || c == '\t') c = ' ';
    }
    return trim_copy(s);
}

std::string wide_to_utf8(const wchar_t* text) {
    if (!text || !*text) return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, text, -1, nullptr, 0, nullptr, nullptr);
    if (n <= 1) return {};
    std::string out(static_cast<size_t>(n - 1), '\0');
    WideCharToMultiByte(CP_UTF8, 0, text, -1, out.data(), n, nullptr, nullptr);
    return out;
}

std::wstring utf8_to_wide(const std::string& text) {
    if (text.empty()) return {};
    const int n = MultiByteToWideChar(CP_UTF8, 0, text.c_str(), -1, nullptr, 0);
    if (n <= 1) return {};
    std::wstring out(static_cast<size_t>(n - 1), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, text.c_str(), -1, out.data(), n);
    return out;
}

bool parse_number(const std::string& text, double& out) {
    if (text.empty()) return false;
    char* end = nullptr;
    const double value = std::strtod(text.c_str(), &end);
    if (end == text.c_str() || !std::isfinite(value)) return false;
    out = value;
    return true;
}

std::string format_decimal(double value, int digits) {
    std::ostringstream os;
    os << std::fixed << std::setprecision(digits) << value;
    std::string s = os.str();
    if (s.find('.') != std::string::npos) {
        while (!s.empty() && s.back() == '0') s.pop_back();
        if (!s.empty() && s.back() == '.') s.pop_back();
    }
    return s;
}

std::string format_clock(double seconds) {
    if (!(seconds >= 0.0) || seconds > 1.0e9) return {};
    const int64_t total_ms = static_cast<int64_t>(std::llround(seconds * 1000.0));
    const int64_t ms = total_ms % 1000;
    const int64_t total_s = total_ms / 1000;
    const int64_t h = total_s / 3600;
    const int64_t m = (total_s / 60) % 60;
    const int64_t s = total_s % 60;
    std::ostringstream os;
    os << std::setfill('0') << std::setw(2) << h << ':' << std::setw(2) << m << ':' << std::setw(2) << s;
    if (ms != 0) os << '.' << std::setw(3) << ms;
    return os.str();
}

std::string format_duration_ms(double value) { return format_clock(value / 1000.0); }

std::string format_size_bytes(double bytes) {
    if (!(bytes >= 0.0)) return {};
    const int64_t n = static_cast<int64_t>(bytes);
    std::ostringstream os;
    if (bytes >= 1024.0 * 1024.0 * 1024.0) os << std::fixed << std::setprecision(2) << bytes / (1024.0 * 1024.0 * 1024.0) << " GiB";
    else if (bytes >= 1024.0 * 1024.0) os << std::fixed << std::setprecision(1) << bytes / (1024.0 * 1024.0) << " MiB";
    else if (bytes >= 1024.0) os << std::fixed << std::setprecision(1) << bytes / 1024.0 << " KiB";
    else os << n << " 字节";
    if (bytes >= 1024.0) {
        std::string digits = std::to_string(n);
        for (int i = static_cast<int>(digits.size()) - 3; i > 0; i -= 3) digits.insert(static_cast<size_t>(i), ",");
        os << "（" << digits << " 字节）";
    }
    return os.str();
}

std::string format_bitrate(double bps) {
    if (!(bps >= 0.0)) return {};
    std::ostringstream os;
    if (bps >= 1.0e6) os << std::fixed << std::setprecision(2) << bps / 1.0e6 << " Mb/s";
    else if (bps >= 1000.0) os << std::fixed << std::setprecision(0) << bps / 1000.0 << " kb/s";
    else os << std::fixed << std::setprecision(0) << bps << " b/s";
    return os.str();
}

std::string format_hertz(double hz) {
    if (!(hz > 0.0)) return {};
    std::ostringstream os;
    if (hz >= 1000.0) os << format_decimal(hz / 1000.0, 3) << " kHz";
    else os << format_decimal(hz, 0) << " Hz";
    return os.str();
}

std::string format_fps(double fps) {
    if (!(fps > 0.0)) return {};
    return format_decimal(fps, 3) + " fps";
}

std::string format_resolution(const std::string& w, const std::string& h) {
    if (w.empty() || h.empty()) return {};
    return w + " × " + h;
}

std::string format_codec(const std::string& raw) {
    if (raw == "AVC") return "H.264 / AVC";
    if (raw == "HEVC") return "H.265 / HEVC";
    if (raw == "MPEG Video" || raw == "MPEG-2 Video") return raw;
    if (raw == "MPEG Audio") return "MP3 / MPEG Audio";
    if (raw == "AC-3") return "Dolby Digital (AC-3)";
    if (raw == "E-AC-3") return "Dolby Digital Plus (E-AC-3)";
    return raw;
}

std::string map_yes_no(const std::string& raw) {
    if (raw == "Yes" || raw == "yes" || raw == "1") return "是";
    if (raw == "No" || raw == "no" || raw == "0") return "否";
    return raw;
}

// ---------------------------------------------------------------------------
// MediaInfo.dll dynamic API
// ---------------------------------------------------------------------------

using MediaInfoNewFn = void*(__stdcall*)();
using MediaInfoDeleteFn = void(__stdcall*)(void*);
using MediaInfoOpenFn = size_t(__stdcall*)(void*, const wchar_t*);
using MediaInfoCloseFn = void(__stdcall*)(void*);
using MediaInfoGetFn = const wchar_t*(__stdcall*)(void*, int, size_t, const wchar_t*, int, int);
using MediaInfoOptionFn = const wchar_t*(__stdcall*)(void*, const wchar_t*, const wchar_t*);
using MediaInfoCountGetFn = size_t(__stdcall*)(void*, int, size_t);
using MediaInfoBufferInitFn = size_t(__stdcall*)(void*, uint64_t, uint64_t);
using MediaInfoBufferContinueFn = size_t(__stdcall*)(void*, unsigned char*, size_t);
using MediaInfoBufferGotoFn = uint64_t(__stdcall*)(void*);
using MediaInfoBufferFinalizeFn = size_t(__stdcall*)(void*);

constexpr int kStreamGeneral = 0;
constexpr int kStreamVideo = 1;
constexpr int kStreamAudio = 2;
constexpr int kStreamText = 3;
constexpr int kInfoText = 1;
constexpr int kInfoName = 0;

class MediaInfoApi {
public:
    ~MediaInfoApi() {
        if (module_) FreeLibrary(module_);
    }

    bool load(std::string& error) {
        wchar_t exe[MAX_PATH]{};
        const DWORD n = GetModuleFileNameW(nullptr, exe, MAX_PATH);
        if (n == 0 || n >= MAX_PATH) {
            error = "无法定位程序目录";
            return false;
        }
        std::filesystem::path dllPath = std::filesystem::path(exe).parent_path() / L"MediaInfo.dll";
        module_ = LoadLibraryW(dllPath.c_str());
        if (!module_) {
            error = "找不到可用的 MediaInfo.dll（请运行依赖还原或重新构建）";
            return false;
        }
        const bool ok =
            resolve(new_, "MediaInfo_New") && resolve(del_, "MediaInfo_Delete") &&
            resolve(open_fn, "MediaInfo_Open") && resolve(close_fn, "MediaInfo_Close") &&
            resolve(get, "MediaInfo_Get") && resolve(option, "MediaInfo_Option") &&
            resolve(count_get, "MediaInfo_Count_Get") && resolve(buffer_init, "MediaInfo_Open_Buffer_Init") &&
            resolve(buffer_continue, "MediaInfo_Open_Buffer_Continue") &&
            resolve(buffer_goto_fn, "MediaInfo_Open_Buffer_Continue_GoTo_Get") &&
            resolve(buffer_finalize, "MediaInfo_Open_Buffer_Finalize");
        if (!ok) {
            error = "MediaInfo.dll 版本不受支持（缺少所需导出函数）";
            return false;
        }
        return true;
    }

    void* new_handle() const { return new_ ? new_() : nullptr; }
    void delete_handle(void* handle) const {
        if (handle && del_) del_(handle);
    }
    size_t open(void* handle, const wchar_t* path) const { return open_fn ? open_fn(handle, path) : 0; }
    void close(void* handle) const {
        if (handle && close_fn) close_fn(handle);
    }
    std::string text(void* handle, int kind, size_t index, const wchar_t* key) const {
        if (!handle || !get) return {};
        const wchar_t* value = get(handle, kind, index, key, kInfoText, kInfoName);
        return clean_value(wide_to_utf8(value));
    }
    void set_option(void* handle, const wchar_t* key, const wchar_t* value) const {
        if (handle && option) option(handle, key, value);
    }
    size_t stream_count(void* handle, int kind) const {
        if (!handle || !count_get) return 0;
        return count_get(handle, kind, static_cast<size_t>(-1));
    }
    size_t buffer_start(void* handle, uint64_t size, uint64_t offset) const {
        return buffer_init ? buffer_init(handle, size, offset) : 0;
    }
    size_t buffer_feed(void* handle, unsigned char* data, size_t size) const {
        return buffer_continue ? buffer_continue(handle, data, size) : 0;
    }
    uint64_t buffer_goto(void* handle) const {
        return buffer_goto_fn ? buffer_goto_fn(handle) : static_cast<uint64_t>(-1);
    }
    size_t buffer_end(void* handle) const { return buffer_finalize ? buffer_finalize(handle) : 0; }

    MediaInfoOpenFn open_fn = nullptr;
    MediaInfoCloseFn close_fn = nullptr;
    MediaInfoGetFn get = nullptr;
    MediaInfoOptionFn option = nullptr;

private:
    template <typename T>
    bool resolve(T& fn, const char* name) {
        fn = reinterpret_cast<T>(GetProcAddress(module_, name));
        return fn != nullptr;
    }

    HMODULE module_ = nullptr;
    MediaInfoNewFn new_ = nullptr;
    MediaInfoDeleteFn del_ = nullptr;
    MediaInfoCountGetFn count_get = nullptr;
    MediaInfoBufferInitFn buffer_init = nullptr;
    MediaInfoBufferContinueFn buffer_continue = nullptr;
    MediaInfoBufferGotoFn buffer_goto_fn = nullptr;
    MediaInfoBufferFinalizeFn buffer_finalize = nullptr;
};

class MediaInfoHandle {
public:
    MediaInfoHandle(MediaInfoApi& api, bool bufferMode) : api_(api), bufferMode_(bufferMode) {
        handle_ = api_.new_handle();
    }
    ~MediaInfoHandle() {
        if (!handle_) return;
        if (!bufferMode_) api_.close(handle_);
        api_.delete_handle(handle_);
    }
    MediaInfoHandle(const MediaInfoHandle&) = delete;
    MediaInfoHandle& operator=(const MediaInfoHandle&) = delete;
    void* get() const { return handle_; }
    explicit operator bool() const { return handle_ != nullptr; }

private:
    MediaInfoApi& api_;
    bool bufferMode_ = false;
    void* handle_ = nullptr;
};

// ---------------------------------------------------------------------------
// MediaInfo field extraction
// ---------------------------------------------------------------------------

struct StreamReader {
    const MediaInfoApi& api;
    void* handle;
    int kind;
    size_t index;

    std::string raw(const wchar_t* key) const { return api.text(handle, kind, index, key); }
    bool number(const wchar_t* key, double& out) const { return parse_number(raw(key), out); }
};

void append_field(MediaInfoSection& section, const std::string& label, const std::string& value) {
    if (!value.empty()) section.fields.emplace_back(MediaInfoField{label, value});
}

void append_text(MediaInfoSection& section, const StreamReader& r, const char* label, const wchar_t* key) {
    append_field(section, label, r.raw(key));
}

void append_codec(MediaInfoSection& section, const StreamReader& r, const char* label, const wchar_t* key) {
    const std::string value = r.raw(key);
    if (!value.empty()) section.fields.emplace_back(MediaInfoField{label, format_codec(value)});
}

void append_formatted(MediaInfoSection& section, const StreamReader& r, const char* label, const wchar_t* key,
                      std::string (*formatter)(double)) {
    double value = 0.0;
    if (r.number(key, value)) append_field(section, label, formatter(value));
}

void append_resolution(MediaInfoSection& section, const StreamReader& r) {
    const std::string w = r.raw(L"Width");
    const std::string h = r.raw(L"Height");
    append_field(section, "分辨率", format_resolution(w, h));
}

void append_rate_mode(MediaInfoSection& section, const StreamReader& r) {
    std::string mode = r.raw(L"BitRate_Mode");
    if (mode == "VBR") mode = "可变 (VBR)";
    else if (mode == "CBR") mode = "恒定 (CBR)";
    append_field(section, "码率模式", mode);
}

void append_frame_rate_mode(MediaInfoSection& section, const StreamReader& r) {
    std::string mode = r.raw(L"FrameRate_Mode");
    if (mode == "CFR") mode = "恒定 (CFR)";
    else if (mode == "VFR") mode = "可变 (VFR)";
    append_field(section, "帧率模式", mode);
}

void append_general_section(const MediaInfoApi& api, void* handle, std::vector<MediaInfoSection>& out) {
    MediaInfoSection section;
    const StreamReader r{api, handle, kStreamGeneral, 0};
    append_codec(section, r, "封装格式", L"Format");
    append_text(section, r, "格式说明", L"Format/Info");
    append_text(section, r, "容器配置", L"Format_Profile");
    append_formatted(section, r, "文件大小", L"FileSize", format_size_bytes);
    append_formatted(section, r, "时长", L"Duration", format_duration_ms);
    append_formatted(section, r, "总码率", L"OverallBitRate", format_bitrate);
    append_rate_mode(section, r);
    double frames = 0.0;
    if (r.number(L"FrameCount", frames) && frames > 0.0) append_field(section, "总帧数", format_decimal(frames, 0));
    append_text(section, r, "编码日期", L"Encoded_Date");
    const std::string app = r.raw(L"Encoded_Application");
    if (!app.empty()) append_field(section, "封装程序", app);
    else append_text(section, r, "封装程序", L"Writing_Application");
    append_text(section, r, "编码库", L"Encoded_Library");
    if (!section.fields.empty()) out.push_back(std::move(section));
}

void append_video_section(const MediaInfoApi& api, void* handle, size_t index, std::vector<MediaInfoSection>& out) {
    MediaInfoSection section;
    const StreamReader r{api, handle, kStreamVideo, index};
    append_codec(section, r, "编码格式", L"Format");
    append_text(section, r, "编码说明", L"Format/Info");
    append_text(section, r, "编码配置", L"Format_Profile");
    append_text(section, r, "编码等级", L"Format_Level");
    append_text(section, r, "编码设置", L"Format_Settings");
    append_text(section, r, "Codec ID", L"CodecID");
    append_resolution(section, r);
    append_text(section, r, "显示宽高比", L"DisplayAspectRatio");
    append_formatted(section, r, "帧率", L"FrameRate", format_fps);
    append_frame_rate_mode(section, r);
    append_formatted(section, r, "码率", L"BitRate", format_bitrate);
    append_formatted(section, r, "最大码率", L"MaxBitRate", format_bitrate);
    append_rate_mode(section, r);
    double depth = 0.0;
    if (r.number(L"BitDepth", depth) && depth > 0.0) append_field(section, "位深", format_decimal(depth, 0) + " bit");
    append_text(section, r, "色彩空间", L"ColorSpace");
    append_text(section, r, "色度抽样", L"ChromaSubsampling");
    std::string scan = r.raw(L"ScanType");
    if (scan == "Progressive") scan = "逐行 (Progressive)";
    else if (scan == "Interlaced") scan = "隔行 (Interlaced)";
    append_field(section, "扫描方式", scan);
    append_formatted(section, r, "流大小", L"StreamSize", format_size_bytes);
    append_text(section, r, "编码库", L"Encoded_Library");
    double rotation = 0.0;
    if (r.number(L"Rotation", rotation) && std::abs(rotation) > 0.01) {
        append_field(section, "旋转", format_decimal(rotation, 0) + "°");
    }
    append_text(section, r, "语言", L"Language");
    append_text(section, r, "标题", L"Title");
    if (!section.fields.empty()) out.push_back(std::move(section));
}

void append_audio_section(const MediaInfoApi& api, void* handle, size_t index, std::vector<MediaInfoSection>& out) {
    MediaInfoSection section;
    const StreamReader r{api, handle, kStreamAudio, index};
    append_codec(section, r, "编码格式", L"Format");
    append_text(section, r, "编码说明", L"Format/Info");
    append_text(section, r, "编码配置", L"Format_Profile");
    append_text(section, r, "编码设置", L"Format_Settings");
    append_text(section, r, "Codec ID", L"CodecID");
    double channels = 0.0;
    if (r.number(L"Channels", channels) && channels > 0.0) {
        append_field(section, "声道数", format_decimal(channels, 0) + " 声道");
    }
    append_text(section, r, "声道布局", L"ChannelLayout");
    append_formatted(section, r, "采样率", L"SamplingRate", format_hertz);
    double depth = 0.0;
    if (r.number(L"BitDepth", depth) && depth > 0.0) append_field(section, "位深", format_decimal(depth, 0) + " bit");
    append_formatted(section, r, "码率", L"BitRate", format_bitrate);
    append_rate_mode(section, r);
    append_formatted(section, r, "流大小", L"StreamSize", format_size_bytes);
    append_text(section, r, "编码库", L"Encoded_Library");
    append_text(section, r, "语言", L"Language");
    append_text(section, r, "标题", L"Title");
    const std::string def = map_yes_no(r.raw(L"Default"));
    if (def == "是") append_field(section, "默认轨道", def);
    if (!section.fields.empty()) out.push_back(std::move(section));
}

void append_text_section(const MediaInfoApi& api, void* handle, size_t index, std::vector<MediaInfoSection>& out) {
    MediaInfoSection section;
    section.title = "字幕 #" + std::to_string(index + 1);
    const StreamReader r{api, handle, kStreamText, index};
    append_text(section, r, "格式", L"Format");
    append_text(section, r, "Codec ID", L"CodecID");
    append_text(section, r, "语言", L"Language");
    append_text(section, r, "标题", L"Title");
    const std::string def = map_yes_no(r.raw(L"Default"));
    if (def == "是") append_field(section, "默认轨道", def);
    const std::string forced = map_yes_no(r.raw(L"Forced"));
    if (forced == "是") append_field(section, "强制轨道", forced);
    if (!section.fields.empty()) out.push_back(std::move(section));
}

// Appends the stream sections (and optionally the container section) currently
// held by a MediaInfo handle. Returns true when at least one field was added.
bool collect_sections(const MediaInfoApi& api, void* handle, bool include_general,
                      std::vector<MediaInfoSection>& out, std::string* general_format = nullptr) {
    if (general_format) *general_format = api.text(handle, kStreamGeneral, 0, L"Format");
    if (include_general) append_general_section(api, handle, out);
    const size_t videos = std::min<size_t>(api.stream_count(handle, kStreamVideo), 4);
    for (size_t i = 0; i < videos; ++i) append_video_section(api, handle, i, out);
    const size_t audios = std::min<size_t>(api.stream_count(handle, kStreamAudio), 6);
    for (size_t i = 0; i < audios; ++i) append_audio_section(api, handle, i, out);
    const size_t texts = std::min<size_t>(api.stream_count(handle, kStreamText), 4);
    for (size_t i = 0; i < texts; ++i) append_text_section(api, handle, i, out);
    return !out.empty();
}

// ---------------------------------------------------------------------------
// HTTP range reader (libcurl)
// ---------------------------------------------------------------------------

struct FetchResult {
    CURLcode code = CURLE_OK;
    long status = 0;
    bool cancelled = false;
    bool truncated = false;
    bool transport_ok = false;
    std::string error;
    std::string body;
    int64_t range_start = -1;
    int64_t range_end = -1;
    int64_t range_total = -1;
    int64_t content_length = -1;
    std::string content_type;
    std::string effective_url;
};

struct FetchWriteCtx {
    std::string* body = nullptr;
    size_t limit = 0;
    bool truncated = false;
};

size_t fetch_write_cb(char* ptr, size_t size, size_t nitems, void* userdata) {
    auto* ctx = static_cast<FetchWriteCtx*>(userdata);
    const size_t total = size * nitems;
    if (!ctx->body || ctx->limit == 0) return 0;
    const size_t remaining = ctx->limit > ctx->body->size() ? ctx->limit - ctx->body->size() : 0;
    if (remaining == 0) {
        ctx->truncated = true;
        return 0;
    }
    const size_t take = std::min(total, remaining);
    ctx->body->append(ptr, take);
    if (take < total) {
        ctx->truncated = true;
        return 0;
    }
    return total;
}

int64_t parse_http_number(const std::string& value) {
    if (value.empty() || value == "*") return -1;
    char* end = nullptr;
    const long long parsed = std::strtoll(value.c_str(), &end, 10);
    if (end == value.c_str()) return -1;
    return static_cast<int64_t>(parsed);
}

size_t fetch_header_cb(char* buffer, size_t size, size_t nitems, void* userdata) {
    auto* ctx = static_cast<FetchResult*>(userdata);
    const size_t total = size * nitems;
    std::string line(buffer, total);
    while (!line.empty() && (line.back() == '\r' || line.back() == '\n')) line.pop_back();
    if (starts_with_ci(line, "HTTP/")) {
        ctx->content_length = -1;
        ctx->range_start = -1;
        ctx->range_end = -1;
        ctx->range_total = -1;
        ctx->content_type.clear();
        return total;
    }
    const std::string lower = to_lower_copy(line);
    if (starts_with(lower, "content-range:")) {
        std::string value = trim_copy(line.substr(std::strlen("content-range:")));
        if (starts_with_ci(value, "bytes ")) {
            value = trim_copy(value.substr(6));
            const size_t slash = value.find('/');
            if (slash != std::string::npos) {
                ctx->range_total = parse_http_number(value.substr(slash + 1));
                const std::string span = value.substr(0, slash);
                const size_t dash = span.find('-');
                if (dash != std::string::npos) {
                    ctx->range_start = parse_http_number(span.substr(0, dash));
                    ctx->range_end = parse_http_number(span.substr(dash + 1));
                }
            }
        }
    } else if (starts_with(lower, "content-length:")) {
        ctx->content_length = parse_http_number(trim_copy(line.substr(std::strlen("content-length:"))));
    } else if (starts_with(lower, "content-type:")) {
        ctx->content_type = trim_copy(line.substr(std::strlen("content-type:")));
    }
    return total;
}

int fetch_progress_cb(void* userdata, curl_off_t, curl_off_t, curl_off_t, curl_off_t) {
    const auto* cancelled = static_cast<const std::atomic_bool*>(userdata);
    return (cancelled && cancelled->load()) ? 1 : 0;
}

void ensure_curl() {
    static std::once_flag once;
    std::call_once(once, []() { curl_global_init(CURL_GLOBAL_DEFAULT); });
}

FetchResult fetch_url(const std::string& url, int64_t offset, int64_t length,
                      const std::atomic_bool& cancelled, long timeout_ms = 30000) {
    FetchResult result;
    ensure_curl();
    CURL* curl = curl_easy_init();
    if (!curl) {
        result.error = "无法初始化网络组件";
        return result;
    }
    FetchWriteCtx write_ctx;
    write_ctx.body = &result.body;
    write_ctx.limit = static_cast<size_t>(std::max<int64_t>(0, length));

    struct curl_slist* headers = nullptr;
    if (length > 0) {
        const std::string range = "Range: bytes=" + std::to_string(offset) + "-" +
                                  std::to_string(offset + length - 1);
        headers = curl_slist_append(headers, range.c_str());
    }
    char error_buffer[CURL_ERROR_SIZE]{};
    curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(curl, CURLOPT_MAXREDIRS, 8L);
    curl_easy_setopt(curl, CURLOPT_PROTOCOLS_STR, "http,https");
    curl_easy_setopt(curl, CURLOPT_REDIR_PROTOCOLS_STR, "http,https");
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT_MS, 10000L);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT_MS, timeout_ms);
    curl_easy_setopt(curl, CURLOPT_LOW_SPEED_LIMIT, 512L);
    curl_easy_setopt(curl, CURLOPT_LOW_SPEED_TIME, 10L);
    const std::string user_agent = hanime::user_agent_string();
    curl_easy_setopt(curl, CURLOPT_USERAGENT, user_agent.c_str());
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, &fetch_write_cb);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &write_ctx);
    curl_easy_setopt(curl, CURLOPT_HEADERFUNCTION, &fetch_header_cb);
    curl_easy_setopt(curl, CURLOPT_HEADERDATA, &result);
    curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
    curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION, &fetch_progress_cb);
    curl_easy_setopt(curl, CURLOPT_XFERINFODATA, const_cast<std::atomic_bool*>(&cancelled));
    curl_easy_setopt(curl, CURLOPT_ERRORBUFFER, error_buffer);

    result.code = curl_easy_perform(curl);
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &result.status);
    char* effective = nullptr;
    if (curl_easy_getinfo(curl, CURLINFO_EFFECTIVE_URL, &effective) == CURLE_OK && effective) {
        result.effective_url = effective;
    }
    char* content_type = nullptr;
    if (curl_easy_getinfo(curl, CURLINFO_CONTENT_TYPE, &content_type) == CURLE_OK && content_type &&
        result.content_type.empty()) {
        result.content_type = content_type;
    }
    result.truncated = write_ctx.truncated;
    result.cancelled = cancelled.load();
    curl_easy_cleanup(curl);
    if (headers) curl_slist_free_all(headers);

    if (result.cancelled) {
        result.error = "已取消";
        return result;
    }
    if (result.code != CURLE_OK && !result.truncated) {
        std::string detail = error_buffer[0] ? error_buffer : curl_easy_strerror(result.code);
        result.error = "网络读取失败：" + detail;
        return result;
    }
    if (result.status != 200 && result.status != 206) {
        result.error = "HTTP " + std::to_string(result.status);
        return result;
    }
    result.transport_ok = true;
    return result;
}

// ---------------------------------------------------------------------------
// Local temporary file for HLS segment inspection
// ---------------------------------------------------------------------------

class TempFile {
public:
    TempFile() = default;
    ~TempFile() {
        if (!path_.empty()) {
            std::error_code ec;
            std::filesystem::remove(path_, ec);
        }
    }
    TempFile(const TempFile&) = delete;
    TempFile& operator=(const TempFile&) = delete;

    bool create(std::string& error) {
        wchar_t tempDir[MAX_PATH]{};
        const DWORD n = GetTempPathW(MAX_PATH, tempDir);
        if (n == 0 || n >= MAX_PATH) {
            error = "无法获取临时目录";
            return false;
        }
        const std::wstring base = std::wstring(tempDir) + L"hanime-mediainfo-" +
                                  std::to_wstring(GetCurrentProcessId()) + L"-" +
                                  std::to_wstring(GetTickCount64()) + L"-";
        for (int attempt = 0; attempt < 8; ++attempt) {
            std::filesystem::path candidate = base + std::to_wstring(attempt) + L".bin";
            HANDLE file = CreateFileW(candidate.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW,
                                      FILE_ATTRIBUTE_TEMPORARY, nullptr);
            if (file != INVALID_HANDLE_VALUE) {
                CloseHandle(file);
                path_ = std::move(candidate);
                return true;
            }
        }
        error = "无法创建临时文件";
        return false;
    }

    const std::filesystem::path& path() const { return path_; }

private:
    std::filesystem::path path_;
};

bool write_file(const std::filesystem::path& path, const std::string& data) {
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    if (!out) return false;
    out.write(data.data(), static_cast<std::streamsize>(data.size()));
    return static_cast<bool>(out);
}

// ---------------------------------------------------------------------------
// HLS playlist parsing
// ---------------------------------------------------------------------------

struct HlsAttribute {
    std::string key;
    std::string value;
};

std::vector<HlsAttribute> parse_attribute_list(const std::string& input) {
    std::vector<HlsAttribute> attrs;
    size_t i = 0;
    while (i < input.size()) {
        while (i < input.size() && (input[i] == ' ' || input[i] == '\t' || input[i] == ',')) ++i;
        if (i >= input.size()) break;
        const size_t key_start = i;
        while (i < input.size() && input[i] != '=' && input[i] != ',') ++i;
        std::string key = trim_copy(input.substr(key_start, i - key_start));
        if (i >= input.size() || input[i] != '=') {
            if (!key.empty()) attrs.push_back({key, {}});
            ++i;
            continue;
        }
        ++i; // '='
        std::string value;
        if (i < input.size() && input[i] == '"') {
            ++i;
            const size_t value_start = i;
            while (i < input.size() && input[i] != '"') ++i;
            value = input.substr(value_start, i - value_start);
            if (i < input.size()) ++i;
        } else {
            const size_t value_start = i;
            while (i < input.size() && input[i] != ',') ++i;
            value = trim_copy(input.substr(value_start, i - value_start));
        }
        attrs.push_back({std::move(key), trim_copy(value)});
    }
    return attrs;
}

std::string find_attr(const std::vector<HlsAttribute>& attrs, const char* key) {
    for (const auto& attr : attrs) {
        if (attr.key == key) return attr.value;
    }
    return {};
}

std::string resolve_url(const std::string& base, const std::string& ref) {
    if (ref.empty()) return {};
    if (starts_with_ci(ref, "http://") || starts_with_ci(ref, "https://")) return ref;
    if (starts_with(ref, "//")) {
        const size_t scheme_end = base.find("://");
        if (scheme_end != std::string::npos) return base.substr(0, scheme_end + 1) + ref;
        return "https:" + ref;
    }
    const size_t scheme_end = base.find("://");
    if (scheme_end == std::string::npos) return ref;
    const size_t host_start = scheme_end + 3;
    const size_t path_start = base.find('/', host_start);
    const std::string authority = base.substr(0, path_start == std::string::npos ? base.size() : path_start);
    if (starts_with(ref, "/")) return authority + ref;
    std::string path;
    if (path_start != std::string::npos) {
        path = base.substr(host_start, path_start - host_start);
        path = base.substr(path_start, base.find_first_of("?#", path_start) == std::string::npos
                                          ? std::string::npos
                                          : base.find_first_of("?#", path_start) - path_start);
    }
    const size_t slash = path.rfind('/');
    const std::string dir = slash == std::string::npos ? "/" : path.substr(0, slash + 1);
    return authority + dir + ref;
}

std::string basename_of(const std::string& value) {
    const size_t slash = value.find_last_of('/');
    return slash == std::string::npos ? value : value.substr(slash + 1);
}

struct HlsVariant {
    uint64_t bandwidth = 0;
    std::string bandwidth_text;
    std::string average_bandwidth;
    std::string resolution;
    std::string frame_rate;
    std::string codecs;
    std::string audio_group;
    std::string uri;
};

struct HlsAudioMedia {
    std::string group_id;
    std::string name;
    std::string language;
    std::string channels;
    std::string uri;
    bool is_default = false;
};

struct HlsPlaylist {
    bool master = false;
    std::vector<HlsVariant> variants;
    std::vector<HlsAudioMedia> audios;
    std::vector<std::string> segments;
    std::string init_uri;
    std::string encryption;
    std::string session_key_encryption;
    double total_duration = 0.0;
    double min_segment_duration = 0.0;
    double max_segment_duration = 0.0;
    int segment_count = 0;
    int target_duration = 0;
    int version = 0;
    bool endlist = false;
    std::string playlist_type;
};

HlsPlaylist parse_hls(const std::string& text) {
    HlsPlaylist pl;
    std::optional<std::vector<HlsAttribute>> pending_variant;
    size_t line_start = 0;
    while (line_start <= text.size()) {
        size_t line_end = text.find('\n', line_start);
        if (line_end == std::string::npos) line_end = text.size();
        std::string line = text.substr(line_start, line_end - line_start);
        if (!line.empty() && line.back() == '\r') line.pop_back();
        line = trim_copy(line);
        line_start = line_end + 1;
        if (line.empty()) {
            if (line_end == text.size()) break;
            continue;
        }
        if (line[0] == '#') {
            if (starts_with(line, "#EXT-X-STREAM-INF:")) {
                pl.master = true;
                pending_variant = parse_attribute_list(line.substr(std::strlen("#EXT-X-STREAM-INF:")));
            } else if (starts_with(line, "#EXT-X-MEDIA:")) {
                pl.master = true;
                const auto attrs = parse_attribute_list(line.substr(std::strlen("#EXT-X-MEDIA:")));
                if (find_attr(attrs, "TYPE") == "AUDIO") {
                    HlsAudioMedia audio;
                    audio.group_id = find_attr(attrs, "GROUP-ID");
                    audio.name = find_attr(attrs, "NAME");
                    audio.language = find_attr(attrs, "LANGUAGE");
                    audio.channels = find_attr(attrs, "CHANNELS");
                    audio.uri = find_attr(attrs, "URI");
                    audio.is_default = find_attr(attrs, "DEFAULT") == "YES";
                    pl.audios.push_back(std::move(audio));
                }
            } else if (starts_with(line, "#EXT-X-MAP:")) {
                const auto attrs = parse_attribute_list(line.substr(std::strlen("#EXT-X-MAP:")));
                const std::string uri = find_attr(attrs, "URI");
                if (!uri.empty()) pl.init_uri = uri;
            } else if (starts_with(line, "#EXT-X-KEY:")) {
                const auto attrs = parse_attribute_list(line.substr(std::strlen("#EXT-X-KEY:")));
                const std::string method = find_attr(attrs, "METHOD");
                if (!method.empty() && method != "NONE") pl.encryption = method;
            } else if (starts_with(line, "#EXT-X-SESSION-KEY:")) {
                const auto attrs = parse_attribute_list(line.substr(std::strlen("#EXT-X-SESSION-KEY:")));
                const std::string method = find_attr(attrs, "METHOD");
                if (!method.empty() && method != "NONE") pl.session_key_encryption = method;
            } else if (starts_with(line, "#EXTINF:")) {
                std::string value = line.substr(std::strlen("#EXTINF:"));
                const size_t comma = value.find(',');
                if (comma != std::string::npos) value = value.substr(0, comma);
                double seconds = 0.0;
                if (parse_number(trim_copy(value), seconds) && seconds >= 0.0) {
                    pl.total_duration += seconds;
                    if (pl.segment_count == 0 || seconds < pl.min_segment_duration) pl.min_segment_duration = seconds;
                    if (seconds > pl.max_segment_duration) pl.max_segment_duration = seconds;
                }
                ++pl.segment_count;
            } else if (starts_with(line, "#EXT-X-TARGETDURATION:")) {
                double value = 0.0;
                if (parse_number(trim_copy(line.substr(std::strlen("#EXT-X-TARGETDURATION:"))), value)) {
                    pl.target_duration = static_cast<int>(value);
                }
            } else if (starts_with(line, "#EXT-X-VERSION:")) {
                double value = 0.0;
                if (parse_number(trim_copy(line.substr(std::strlen("#EXT-X-VERSION:"))), value)) {
                    pl.version = static_cast<int>(value);
                }
            } else if (starts_with(line, "#EXT-X-PLAYLIST-TYPE:")) {
                pl.playlist_type = to_lower_copy(trim_copy(line.substr(std::strlen("#EXT-X-PLAYLIST-TYPE:"))));
            } else if (line == "#EXT-X-ENDLIST") {
                pl.endlist = true;
            }
            continue;
        }
        // URI line.
        if (pending_variant) {
            HlsVariant variant;
            variant.uri = line;
            variant.bandwidth_text = find_attr(*pending_variant, "BANDWIDTH");
            variant.average_bandwidth = find_attr(*pending_variant, "AVERAGE-BANDWIDTH");
            double bw = 0.0;
            if (parse_number(variant.bandwidth_text, bw) && bw > 0.0) variant.bandwidth = static_cast<uint64_t>(bw);
            variant.resolution = find_attr(*pending_variant, "RESOLUTION");
            variant.frame_rate = find_attr(*pending_variant, "FRAME-RATE");
            variant.codecs = find_attr(*pending_variant, "CODECS");
            variant.audio_group = find_attr(*pending_variant, "AUDIO");
            pl.variants.push_back(std::move(variant));
            pending_variant.reset();
        } else if (!pl.master) {
            pl.segments.push_back(line);
        }
    }
    return pl;
}

struct HlsMasterSummary {
    bool seen = false;
    int variant_count = 0;
    uint64_t bandwidth = 0;
    std::string resolution;
    std::string frame_rate;
    std::string codecs;
    std::string audio_name;
    std::string audio_language;
    std::string audio_channels;
    std::string audio_uri;
    std::string audio_codec;
};

std::string format_hls_resolution(std::string value) {
    const size_t x = value.find_first_of("xX");
    if (x == std::string::npos) return value;
    return value.substr(0, x) + " × " + value.substr(x + 1);
}

std::string format_codescs(const std::string& value) {
    std::string out;
    size_t start = 0;
    while (start <= value.size()) {
        size_t comma = value.find(',', start);
        if (comma == std::string::npos) comma = value.size();
        const std::string item = trim_copy(value.substr(start, comma - start));
        if (!item.empty()) {
            if (!out.empty()) out += " + ";
            out += item;
        }
        start = comma + 1;
    }
    return out;
}

void add_hls_fields(const HlsPlaylist& pl, const HlsMasterSummary& hint, MediaInfoSection& section) {
    append_field(section, "播放列表", hint.seen ? "主播放列表 → 最高带宽变体" : "媒体播放列表（直连）");
    if (hint.seen) {
        append_field(section, "可选画质", std::to_string(hint.variant_count) + " 个变体");
        append_field(section, "声明带宽", format_bitrate(static_cast<double>(hint.bandwidth)));
        append_field(section, "声明分辨率", format_hls_resolution(hint.resolution));
        if (!hint.frame_rate.empty()) append_field(section, "声明帧率", hint.frame_rate + " fps");
        append_field(section, "声明编码", format_codescs(hint.codecs));
    }
    if (pl.total_duration > 0.0) append_field(section, "列表时长", format_clock(pl.total_duration));
    if (pl.segment_count > 0) {
        std::string seg = std::to_string(pl.segment_count) + " 个";
        if (pl.min_segment_duration > 0.0) {
            seg += "（每片 " + format_decimal(pl.min_segment_duration, 1);
            if (pl.max_segment_duration > pl.min_segment_duration + 0.01) {
                seg += "–" + format_decimal(pl.max_segment_duration, 1);
            }
            seg += " 秒）";
        }
        append_field(section, "分片", seg);
    }
    if (pl.target_duration > 0) append_field(section, "目标分片时长", std::to_string(pl.target_duration) + " 秒");
    if (pl.version > 0) append_field(section, "HLS 版本", std::to_string(pl.version));
    append_field(section, "列表类型", pl.endlist ? "点播（VOD，已结束）" : "直播 / 未结束");
    if (!pl.encryption.empty()) append_field(section, "分片加密", pl.encryption);
    else if (!pl.session_key_encryption.empty()) append_field(section, "分片加密", pl.session_key_encryption);
    if (!hint.audio_name.empty() || !hint.audio_language.empty() || !hint.audio_channels.empty()) {
        std::string audio;
        if (!hint.audio_name.empty()) audio = hint.audio_name;
        if (!hint.audio_language.empty()) audio += (audio.empty() ? "" : " / ") + hint.audio_language;
        if (!hint.audio_channels.empty()) audio += (audio.empty() ? "" : " / ") + hint.audio_channels + " 声道";
        append_field(section, "音频组", audio);
    }
}

// ---------------------------------------------------------------------------
// Direct / HLS probe implementation
// ---------------------------------------------------------------------------

std::wstring local_path_for_open(const TempFile& file) { return file.path().wstring(); }

void append_warning(MediaInfoReport& report, const std::string& warning) {
    if (report.sections.empty()) {
        report.sections.push_back(MediaInfoSection{"解析提示", {{"提示", warning}}});
    } else {
        report.sections.front().fields.emplace_back(MediaInfoField{"提示", warning});
    }
}

MediaInfoReport probe_direct(const std::string& url, FetchResult first, MediaInfoApi& api,
                             const std::atomic_bool& cancelled) {
    MediaInfoReport report;
    MediaInfoHandle handle(api, true);
    if (!handle) {
        report.error = "无法创建 MediaInfo 解析实例";
        return report;
    }
    void* h = handle.get();

    const int64_t total = first.status == 206 ? first.range_total
                                              : (first.content_length > 0 ? first.content_length
                                                                          : static_cast<int64_t>(first.body.size()));
    bool seekable = first.status == 206 && first.range_start == 0 && total > 0 && first.range_total > 0;
    bool finished = false;
    bool read_error = false;
    size_t fetched_extra = 0;

    if (seekable) {
        api.buffer_start(h, static_cast<uint64_t>(total), 0);
        constexpr int64_t kBlock = 512 * 1024;
        constexpr size_t kMaxExtraBytes = 48 * 1024 * 1024;
        uint64_t offset = 0;
        uint64_t block_offset = 0;
        std::string block = std::move(first.body);
        uint64_t last_seek = static_cast<uint64_t>(-1);

        auto fetch_block = [&](uint64_t at, std::string& out) -> bool {
            const int64_t request = std::min<int64_t>(kBlock, total - static_cast<int64_t>(at));
            if (request <= 0 || cancelled.load()) return false;
            FetchResult part = fetch_url(url, static_cast<int64_t>(at), request, cancelled, 30000);
            if (!part.transport_ok || part.status != 206 || part.range_start != static_cast<int64_t>(at)) return false;
            fetched_extra += part.body.size();
            out = std::move(part.body);
            return !out.empty();
        };

        for (int guard = 0; guard < 256 && !finished && !cancelled.load(); ++guard) {
            if (offset >= static_cast<uint64_t>(total)) break;
            const uint64_t block_end = block_offset + block.size();
            if (offset < block_offset || offset >= block_end) {
                if (!fetch_block(offset, block)) {
                    read_error = true;
                    break;
                }
                block_offset = offset;
            }
            const size_t within = static_cast<size_t>(offset - block_offset);
            const size_t available = block.size() - within;
            if (available == 0) break;
            unsigned char* ptr = reinterpret_cast<unsigned char*>(block.data() + within);
            const size_t status = api.buffer_feed(h, ptr, available);
            finished = (status & 0x08) != 0;
            const uint64_t seek_to = api.buffer_goto(h);
            if (seek_to != static_cast<uint64_t>(-1)) {
                if (seek_to == last_seek || seek_to >= static_cast<uint64_t>(total)) break;
                last_seek = seek_to;
                if (!fetch_block(seek_to, block)) {
                    read_error = true;
                    break;
                }
                offset = seek_to;
                block_offset = seek_to;
                api.buffer_start(h, finished ? static_cast<uint64_t>(total) : static_cast<uint64_t>(-1), seek_to);
                continue;
            }
            last_seek = static_cast<uint64_t>(-1);
            offset += available;
            if (offset >= static_cast<uint64_t>(total)) break;
            if (fetched_extra >= kMaxExtraBytes) {
                append_warning(report, "文件较大，仅解析了开头部分");
                break;
            }
        }
        api.buffer_end(h);
        collect_sections(api, h, true, report.sections);
    } else {
        // The server ignored Range or the size is unknown. Feed the available
        // prefix as a non-seekable stream; this still reads headers that are
        // stored at the start of the file (e.g. faststart MP4).
        if (first.status == 200 && !first.truncated) {
            TempFile temp;
            std::string temp_error;
            if (temp.create(temp_error) && write_file(temp.path(), first.body)) {
                MediaInfoHandle file_handle(api, false);
                if (file_handle && api.open(file_handle.get(), temp.path().c_str())) {
                    collect_sections(api, file_handle.get(), true, report.sections);
                    report.ok = !report.sections.empty();
                    if (!report.ok) report.error = "MediaInfo 无法识别该文件格式";
                    return report;
                }
            }
        }
        api.set_option(h, L"File_IsSeekable", L"0");
        api.buffer_start(h, static_cast<uint64_t>(-1), 0);
        if (!first.body.empty()) {
            api.buffer_feed(h, reinterpret_cast<unsigned char*>(first.body.data()), first.body.size());
        }
        collect_sections(api, h, true, report.sections);
        if (!report.sections.empty()) append_warning(report, "服务器不支持分段读取，仅解析了媒体开头数据");
    }

    if (report.sections.empty()) {
        if (!seekable && first.body.empty()) report.error = "没有可解析的媒体数据";
        else if (read_error) report.error = "读取媒体数据失败";
        else report.error = "未能从该地址解析出媒体信息";
        report.ok = false;
    } else {
        report.ok = true;
    }
    return report;
}

MediaInfoReport probe_hls(const std::string& url, FetchResult first, MediaInfoApi& api,
                          const std::atomic_bool& cancelled) {
    MediaInfoReport report;
    constexpr int64_t kPlaylistCap = 2 * 1024 * 1024;
    constexpr int64_t kSegmentCap = 12 * 1024 * 1024;
    HlsMasterSummary hint;
    std::string base_url = first.effective_url.empty() ? url : first.effective_url;
    std::string text = std::move(first.body);
    HlsPlaylist pl;
    bool have_media = false;

    for (int depth = 0; depth < 4; ++depth) {
        pl = parse_hls(text);
        if (!pl.master) {
            have_media = true;
            break;
        }
        if (pl.variants.empty()) {
            report.error = "HLS 主播放列表中没有可用变体";
            return report;
        }
        hint.seen = true;
        hint.variant_count = static_cast<int>(pl.variants.size());
        const HlsVariant* best = &pl.variants.front();
        for (const auto& variant : pl.variants) {
            if (variant.bandwidth > best->bandwidth) best = &variant;
        }
        hint.bandwidth = best->bandwidth;
        hint.resolution = best->resolution;
        hint.frame_rate = best->frame_rate;
        hint.codecs = best->codecs;
        if (!best->audio_group.empty()) {
            const HlsAudioMedia* chosen = nullptr;
            for (const auto& audio : pl.audios) {
                if (audio.group_id == best->audio_group && (audio.is_default || !chosen)) chosen = &audio;
            }
            if (chosen) {
                hint.audio_name = chosen->name;
                hint.audio_language = chosen->language;
                hint.audio_channels = chosen->channels;
                if (!chosen->uri.empty()) hint.audio_uri = resolve_url(base_url, chosen->uri);
            }
        }
        const std::string next_url = resolve_url(base_url, best->uri);
        FetchResult next = fetch_url(next_url, 0, kPlaylistCap, cancelled, 20000);
        if (!next.transport_ok || next.body.empty()) {
            report.error = next.error.empty() ? "无法读取 HLS 子播放列表" : ("无法读取 HLS 子播放列表：" + next.error);
            return report;
        }
        base_url = next.effective_url.empty() ? next_url : next.effective_url;
        text = std::move(next.body);
    }
    if (!have_media) {
        report.error = "HLS 播放列表嵌套层级过深";
        return report;
    }

    MediaInfoSection hls_section;
    hls_section.title = "流媒体 / HLS";
    add_hls_fields(pl, hint, hls_section);
    std::vector<MediaInfoSection> media_sections;
    std::vector<MediaInfoSection> audio_only_sections;

    auto probe_segment = [&](const std::string& segment_url, const std::string& init_url,
                             std::vector<MediaInfoSection>& out, std::string* container) {
        FetchResult segment = fetch_url(segment_url, 0, kSegmentCap, cancelled, 45000);
        if (!segment.transport_ok || segment.body.empty()) return false;
        std::string bytes;
        if (!init_url.empty()) {
            FetchResult init = fetch_url(init_url, 0, 2 * 1024 * 1024, cancelled, 20000);
            if (init.transport_ok) bytes = std::move(init.body);
        }
        bytes += segment.body;
        TempFile temp;
        std::string temp_error;
        if (!temp.create(temp_error) || !write_file(temp.path(), bytes)) return false;
        MediaInfoHandle file_handle(api, false);
        if (!file_handle || !api.open(file_handle.get(), temp.path().c_str())) return false;
        return collect_sections(api, file_handle.get(), false, out, container);
    };

    const std::string segment_url = pl.segments.empty() ? "" : resolve_url(base_url, pl.segments.front());
    const std::string init_url = pl.init_uri.empty() ? "" : resolve_url(base_url, pl.init_uri);
    bool segment_parsed = false;
    if (!segment_url.empty() && pl.encryption.empty() && !cancelled.load()) {
        std::string container;
        segment_parsed = probe_segment(segment_url, init_url, media_sections, &container);
        if (segment_parsed) {
            append_field(hls_section, "分片封装", format_codec(container));
        } else {
            append_field(hls_section, "首个分片", "读取失败或无法解析");
        }
    }
    if (!pl.encryption.empty()) {
        append_field(hls_section, "分片分析", "分片已加密，已跳过媒体流解析");
    } else if (pl.segments.empty()) {
        append_field(hls_section, "分片分析", "播放列表中没有分片");
    }

    // If the selected variant has a separate audio rendition and the video
    // segment carried no audio, inspect the audio playlist's first segment too.
    if (!cancelled.load() && !hint.audio_uri.empty()) {
        bool has_audio = false;
        for (const auto& section : media_sections) {
            if (starts_with(section.title, "音频")) {
                has_audio = true;
                break;
            }
        }
        if (!has_audio) {
            FetchResult audio_pl_resp = fetch_url(hint.audio_uri, 0, kPlaylistCap, cancelled, 20000);
            if (audio_pl_resp.transport_ok && !audio_pl_resp.body.empty()) {
                const std::string audio_base = audio_pl_resp.effective_url.empty() ? hint.audio_uri : audio_pl_resp.effective_url;
                const HlsPlaylist audio_pl = parse_hls(audio_pl_resp.body);
                if (!audio_pl.master && !audio_pl.segments.empty() && audio_pl.encryption.empty()) {
                    const std::string audio_seg = resolve_url(audio_base, audio_pl.segments.front());
                    const std::string audio_init = audio_pl.init_uri.empty() ? "" : resolve_url(audio_base, audio_pl.init_uri);
                    probe_segment(audio_seg, audio_init, audio_only_sections, nullptr);
                }
            }
        }
    }

    report.sections.push_back(std::move(hls_section));
    for (auto& section : audio_only_sections) {
        if (starts_with(section.title, "音频")) report.sections.push_back(std::move(section));
    }
    for (auto& section : media_sections) report.sections.push_back(std::move(section));
    report.ok = true;
    return report;
}

std::string read_playlist_hint(const std::string& body) {
    // Strip an optional UTF-8 BOM before testing the HLS tag.
    if (starts_with(body, "\xEF\xBB\xBF")) return body.substr(3);
    return body;
}

} // namespace

MediaInfoProbe::~MediaInfoProbe() = default;

void MediaInfoProbe::cancel() { cancelled_.store(true); }

std::shared_ptr<MediaInfoProbe> MediaInfoProbe::start(std::string url, Callback on_done) {
    std::shared_ptr<MediaInfoProbe> probe(new MediaInfoProbe());
    std::thread([probe, url = std::move(url), on_done = std::move(on_done)]() {
        MediaInfoReport report;
        try {
            report = probe->run_(url);
        } catch (const std::exception& e) {
            report.ok = false;
            report.error = std::string("解析时发生错误：") + e.what();
        } catch (...) {
            report.ok = false;
            report.error = "解析时发生未知错误";
        }
        if (!probe->cancelled_.load() && on_done) on_done(std::move(report));
    }).detach();
    return probe;
}

MediaInfoReport MediaInfoProbe::run_(const std::string& url) {
    MediaInfoReport report;
    if (!(starts_with_ci(url, "http://") || starts_with_ci(url, "https://"))) {
        report.error = "不支持的媒体地址";
        return report;
    }
    if (cancelled_.load()) {
        report.error = "已取消";
        return report;
    }

    // First block doubles as HLS playlist detection and as the initial data
    // for random-access container parsing.
    constexpr int64_t kFirstBlock = 512 * 1024;
    FetchResult first = fetch_url(url, 0, kFirstBlock, cancelled_, 20000);
    if (!first.transport_ok) {
        report.error = first.error.empty() ? "网络读取失败" : first.error;
        return report;
    }
    if (first.body.empty()) {
        report.error = "媒体地址返回了空内容";
        return report;
    }

    MediaInfoApi api;
    std::string load_error;
    if (!api.load(load_error)) {
        report.error = load_error;
        return report;
    }

    const std::string body_start = read_playlist_hint(first.body);
    if (starts_with(body_start, "#EXTM3U")) {
        first.body = body_start;
        report = probe_hls(url, std::move(first), api, cancelled_);
    } else {
        report = probe_direct(url, std::move(first), api, cancelled_);
    }
    if (cancelled_.load()) {
        report.ok = false;
        report.error = "已取消";
    }
    return report;
}

} // namespace hanime::ui::video
