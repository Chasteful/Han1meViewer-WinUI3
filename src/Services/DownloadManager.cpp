// Sequential background downloader for offline videos.
//
// One worker thread owns all curl transfers. Records are persisted in
// <data_dir>/downloads.json after every state change (and about once a second while
// downloading); partial data lives in <data_dir>/downloads/<name>.part and is resumed with
// HTTP Range requests. Files are moved into their final name only after the transfer
// completes successfully.
#ifndef _CRT_SECURE_NO_WARNINGS
#define _CRT_SECURE_NO_WARNINGS
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <windows.h>
#include <curl/curl.h>

#include "DownloadManager.h"
#include "ServiceInternals.h"

#include "hanime/Error.h"
#include "hanime/Models.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace hanime {
namespace {

using nlohmann::json;
namespace fs = std::filesystem;

std::string lower_copy(std::string value) {
    return svc::lower_ascii(value);
}

std::string trim_copy(std::string_view value) {
    std::size_t begin = 0;
    std::size_t end = value.size();
    while (begin < end && (value[begin] == ' ' || value[begin] == '\t' || value[begin] == '\r' ||
                           value[begin] == '\n')) {
        ++begin;
    }
    while (end > begin && (value[end - 1] == ' ' || value[end - 1] == '\t' || value[end - 1] == '\r' ||
                           value[end - 1] == '\n')) {
        --end;
    }
    return std::string(value.substr(begin, end - begin));
}

bool starts_with(const std::string& value, std::string_view prefix) {
    return value.size() >= prefix.size() && value.compare(0, prefix.size(), prefix) == 0;
}

bool ends_with(const std::string& value, std::string_view suffix) {
    return value.size() >= suffix.size() &&
           value.compare(value.size() - suffix.size(), suffix.size(), suffix) == 0;
}

std::string url_path_lower(const std::string& url) {
    std::size_t begin = url.find("://");
    begin = begin == std::string::npos ? 0 : begin + 3;
    const std::size_t slash = url.find('/', begin);
    if (slash == std::string::npos) return {};
    std::size_t end = url.find_first_of("?#", slash);
    if (end == std::string::npos) end = url.size();
    return svc::lower_ascii(url.substr(slash, end - slash));
}

uint64_t fnv1a64(std::string_view value) {
    uint64_t hash = 1469598103934665603ULL;
    for (const unsigned char c : value) {
        hash ^= static_cast<uint64_t>(c);
        hash *= 1099511628211ULL;
    }
    return hash;
}

std::string hex64(uint64_t value) {
    static const char* digits = "0123456789abcdef";
    std::string out(16, '0');
    for (int i = 15; i >= 0; --i) {
        out[static_cast<std::size_t>(i)] = digits[value & 0xF];
        value >>= 4;
    }
    return out;
}

std::string make_download_id(const DownloadRequest& request) {
    std::string key = request.video_code;
    key.push_back('\x1f');
    key += request.version_key;
    key.push_back('\x1f');
    key += request.quality;
    return hex64(fnv1a64(key));
}

std::wstring sanitize_file_component(const std::wstring& value, std::size_t limit) {
    std::wstring out;
    out.reserve(value.size());
    for (const wchar_t c : value) {
        if (c < 0x20 || c == 0x7f || c == L'<' || c == L'>' || c == L':' || c == L'"' ||
            c == L'/' || c == L'\\' || c == L'|' || c == L'?' || c == L'*') {
            out.push_back(L' ');
        } else {
            out.push_back(c);
        }
    }
    while (!out.empty() && (out.back() == L' ' || out.back() == L'.')) out.pop_back();
    if (out.size() > limit) {
        out.resize(limit);
        while (!out.empty() && (out.back() == L' ' || out.back() == L'.')) out.pop_back();
    }
    return out;
}

bool allowed_extension(const std::string& ext) {
    static const char* const kExts[] = {"mp4", "webm", "mkv", "mov", "m4v", "ts", "flv", "avi"};
    for (const char* candidate : kExts) {
        if (ext == candidate) return true;
    }
    return false;
}

std::string extension_for(const DownloadRequest& request) {
    if (request.subtype) {
        std::string sub = lower_copy(trim_copy(*request.subtype));
        while (!sub.empty() && sub.front() == '.') sub.erase(sub.begin());
        if (allowed_extension(sub)) return "." + sub;
    }
    const std::string path = url_path_lower(request.url);
    const std::size_t dot = path.find_last_of('.');
    if (dot != std::string::npos) {
        const std::string ext = path.substr(dot + 1);
        if (allowed_extension(ext)) return "." + ext;
    }
    return ".mp4";
}

std::string build_file_path(const std::string& downloads_dir, const DownloadRequest& request,
                            const std::string& id) {
    fs::path dir(svc::utf8_to_wide(downloads_dir));
    std::wstring title = svc::utf8_to_wide(request.title);
    if (trim_copy(request.title).empty()) title = svc::utf8_to_wide(request.video_code);
    std::wstring base = sanitize_file_component(title, 64);
    if (base.empty()) base = L"video";
    std::wstring quality = sanitize_file_component(svc::utf8_to_wide(request.quality), 20);
    std::wstring name = base;
    if (!quality.empty()) {
        name += L"_";
        name += quality;
    }
    name += L"_";
    name += svc::utf8_to_wide(id.substr(0, 8));
    name += svc::utf8_to_wide(extension_for(request));
    return svc::wide_to_utf8((dir / name).wstring());
}

std::string file_name_of(const std::string& path) {
    return svc::wide_to_utf8(fs::path(svc::utf8_to_wide(path)).filename().wstring());
}

const char* state_name(DownloadState state) {
    switch (state) {
        case DownloadState::Queued: return "queued";
        case DownloadState::Downloading: return "downloading";
        case DownloadState::Paused: return "paused";
        case DownloadState::Completed: return "completed";
        case DownloadState::Failed: return "failed";
    }
    return "queued";
}

DownloadState state_from_name(const std::string& name) {
    if (name == "queued") return DownloadState::Queued;
    if (name == "downloading") return DownloadState::Downloading;
    if (name == "paused") return DownloadState::Paused;
    if (name == "completed") return DownloadState::Completed;
    return DownloadState::Failed;
}

std::string jstr(const json& value, const char* key) {
    const auto it = value.find(key);
    if (it != value.end() && it->is_string()) return it->get<std::string>();
    return {};
}

std::optional<std::string> jopt_str(const json& value, const char* key) {
    const auto it = value.find(key);
    if (it != value.end() && it->is_string()) return it->get<std::string>();
    return std::nullopt;
}

int64_t jint(const json& value, const char* key) {
    const auto it = value.find(key);
    if (it != value.end() && it->is_number_integer()) return it->get<int64_t>();
    if (it != value.end() && it->is_number_unsigned()) return static_cast<int64_t>(it->get<uint64_t>());
    return 0;
}

std::string http_error_text(long code) {
    if (code == 403 || code == 404 || code == 410 || code == 451) {
        return "下载链接可能已失效（HTTP " + std::to_string(code) + "），请返回视频页重新下载。";
    }
    if (code == 416) return "下载链接已失效（HTTP 416），请重试重新下载。";
    return "下载失败（HTTP " + std::to_string(code) + "），请稍后重试。";
}

std::string curl_error_text(CURLcode code, long http_code, bool io_error) {
    if (io_error) return "无法写入下载文件，请检查磁盘空间或存储位置是否可写。";
    if (code == CURLE_HTTP_RETURNED_ERROR) return http_error_text(http_code);
    switch (code) {
        case CURLE_COULDNT_RESOLVE_HOST:
        case CURLE_COULDNT_CONNECT:
        case CURLE_OPERATION_TIMEDOUT:
        case CURLE_GOT_NOTHING:
        case CURLE_SEND_ERROR:
        case CURLE_RECV_ERROR:
        case CURLE_PARTIAL_FILE:
            return "网络连接中断，请检查网络后重试。";
        case CURLE_WRITE_ERROR:
            return "无法写入下载文件，请检查磁盘空间或存储位置是否可写。";
        default:
            return std::string("下载失败（") + curl_easy_strerror(code) + "）。";
    }
}

std::string content_type_error(const std::string& content_type) {
    if (content_type.find("mpegurl") != std::string::npos) {
        return "当前清晰度提供的是 HLS 流媒体（m3u8），暂不支持直接下载。";
    }
    return "下载地址返回的是网页内容而不是视频文件，链接可能已失效，请返回视频页重新下载。";
}

bool looks_like_markup(const std::string& content_type) {
    if (starts_with(content_type, "text/")) return true;
    if (starts_with(content_type, "application/xhtml") || starts_with(content_type, "application/json") ||
        starts_with(content_type, "application/xml")) {
        return true;
    }
    return content_type.find("mpegurl") != std::string::npos;
}

struct TransferTask {
    std::string id;
    uint64_t generation = 0;
    std::string url;
    std::string file_path;
};

struct TransferContext {
    void* impl = nullptr;  // DownloadManager::Impl*, kept opaque outside the class
    std::string id;
    uint64_t generation = 0;
    std::shared_ptr<std::atomic<bool>> cancel;
    std::wstring part_path;
    FILE* file = nullptr;
    long response_code = 0;
    std::string content_type;
    long long resume_offset = 0;
    bool io_error = false;
    long long observed_total = 0;
    long long observed_downloaded = 0;
    std::chrono::steady_clock::time_point last_save{};
};

struct TransferOutcome {
    bool ok = false;
    bool cancelled = false;
    std::string error;
    long long file_size = 0;
    long long observed_total = 0;
};

}  // namespace

struct DownloadManager::Impl {
    struct Entry {
        DownloadRecord record;
        uint64_t generation = 0;
    };

    std::string data_dir;
    std::string downloads_dir;
    std::string store_path;
    CookieProvider cookie_provider;
    RefererProvider referer_provider;

    mutable std::mutex mu;
    std::condition_variable cv;
    std::vector<Entry> entries;
    std::thread worker;
    bool stopping = false;
    std::string active_id;
    uint64_t active_generation = 0;
    std::shared_ptr<std::atomic<bool>> active_cancel;
    uint64_t next_generation = 1;

    Impl(std::string dir, CookieProvider cookies, RefererProvider referer)
        : data_dir(std::move(dir)),
          cookie_provider(std::move(cookies)),
          referer_provider(std::move(referer)) {
        const fs::path base(svc::utf8_to_wide(data_dir));
        downloads_dir = svc::wide_to_utf8((base / L"downloads").wstring());
        store_path = svc::wide_to_utf8((base / L"downloads.json").wstring());
        std::error_code ec;
        fs::create_directories(fs::path(svc::utf8_to_wide(downloads_dir)), ec);
        load_entries();
        worker = std::thread([this]() { run(); });
    }

    ~Impl() {
        {
            std::lock_guard<std::mutex> lock(mu);
            stopping = true;
            if (active_cancel) active_cancel->store(true);
        }
        cv.notify_all();
        if (worker.joinable()) worker.join();
    }

    std::wstring wide(const std::string& path) const { return svc::utf8_to_wide(path); }

    Entry* find_locked(const std::string& id, std::optional<uint64_t> generation = std::nullopt) {
        for (auto& entry : entries) {
            if (entry.record.id != id) continue;
            if (generation && entry.generation != *generation) return nullptr;
            return &entry;
        }
        return nullptr;
    }

    bool has_queued_locked() const {
        for (const auto& entry : entries) {
            if (entry.record.state == DownloadState::Queued) return true;
        }
        return false;
    }

    void load_entries() {
        const std::optional<std::string> text = svc::read_text_file(store_path);
        if (!text || text->empty()) return;
        json root;
        try {
            root = json::parse(*text);
        } catch (...) {
            return;
        }
        if (!root.is_array()) return;

        const fs::path dir(svc::utf8_to_wide(downloads_dir));
        for (const auto& item : root) {
            if (!item.is_object()) continue;
            DownloadRecord record;
            try {
                record.id = jstr(item, "id");
                record.video_code = jstr(item, "videoCode");
                record.title = jstr(item, "title");
                record.cover_url = jstr(item, "coverUrl");
                record.artist = jopt_str(item, "artist");
                record.version_key = jstr(item, "versionKey");
                record.version_title = jstr(item, "versionTitle");
                record.quality = jstr(item, "quality");
                record.subtype = jopt_str(item, "subtype");
                record.url = jstr(item, "url");
                record.error = jstr(item, "error");
                record.total_bytes = std::max<int64_t>(0, jint(item, "totalBytes"));
                record.downloaded_bytes = std::max<int64_t>(0, jint(item, "downloadedBytes"));
                record.created_at = jint(item, "createdAt");
                record.updated_at = jint(item, "updatedAt");
                const std::string state = jstr(item, "state");
                record.state = state.empty() ? DownloadState::Failed : state_from_name(state);
                const std::string file_name = jstr(item, "fileName");
                if (record.id.empty() || file_name.empty()) continue;
                if (fs::path(svc::utf8_to_wide(file_name)).filename().wstring() !=
                    svc::utf8_to_wide(file_name)) {
                    continue;  // never trust a path that escapes the downloads directory
                }
                if (find_locked(record.id)) continue;
                record.file_path = svc::wide_to_utf8((dir / svc::utf8_to_wide(file_name)).wstring());
            } catch (...) {
                continue;
            }

            const std::wstring final_path = svc::utf8_to_wide(record.file_path);
            const std::wstring part_path = final_path + L".part";
            std::error_code ec;
            if (record.state == DownloadState::Downloading) record.state = DownloadState::Queued;
            if (record.state == DownloadState::Completed) {
                const bool exists = fs::is_regular_file(fs::path(final_path), ec) && !ec;
                if (!exists) {
                    record.state = DownloadState::Failed;
                    record.error = "下载文件已被移除，请重试。";
                    record.downloaded_bytes = 0;
                } else {
                    const auto size = static_cast<int64_t>(fs::file_size(final_path, ec));
                    record.total_bytes = size;
                    record.downloaded_bytes = size;
                }
            } else {
                if (fs::is_regular_file(fs::path(part_path), ec) && !ec) {
                    record.downloaded_bytes = static_cast<int64_t>(fs::file_size(part_path, ec));
                } else {
                    record.downloaded_bytes = 0;
                }
                if (record.state == DownloadState::Queued) record.error.clear();
            }
            if (record.total_bytes < record.downloaded_bytes) record.total_bytes = record.downloaded_bytes;
            Entry entry;
            entry.record = std::move(record);
            entry.generation = next_generation++;
            entries.push_back(std::move(entry));
        }
    }

    void save_locked() {
        json array = json::array();
        for (const auto& entry : entries) {
            const DownloadRecord& r = entry.record;
            json j;
            j["id"] = r.id;
            j["videoCode"] = r.video_code;
            j["title"] = r.title;
            j["coverUrl"] = r.cover_url;
            j["artist"] = r.artist ? json(*r.artist) : json(nullptr);
            j["versionKey"] = r.version_key;
            j["versionTitle"] = r.version_title;
            j["quality"] = r.quality;
            j["subtype"] = r.subtype ? json(*r.subtype) : json(nullptr);
            j["url"] = r.url;
            j["fileName"] = file_name_of(r.file_path);
            j["totalBytes"] = r.total_bytes;
            j["downloadedBytes"] = r.downloaded_bytes;
            j["state"] = state_name(r.state);
            j["error"] = r.error;
            j["createdAt"] = r.created_at;
            j["updatedAt"] = r.updated_at;
            array.push_back(std::move(j));
        }
        try {
            std::error_code ec;
            fs::create_directories(fs::path(svc::utf8_to_wide(downloads_dir)), ec);
            svc::write_file_atomic(store_path, array.dump(2));
        } catch (...) {
        }
    }

    static void apply_request(DownloadRecord& record, const DownloadRequest& request) {
        record.video_code = request.video_code;
        record.title = request.title;
        record.cover_url = request.cover_url;
        record.artist = request.artist;
        record.version_key = request.version_key;
        record.version_title = request.version_title;
        record.quality = request.quality.empty() ? "默认清晰度" : request.quality;
        record.url = request.url;
        record.subtype = request.subtype;
    }

    // ---- curl callbacks -----------------------------------------------------
    static size_t header_cb(char* buffer, size_t size, size_t nitems, void* userdata) {
        auto* ctx = static_cast<TransferContext*>(userdata);
        const size_t len = size * nitems;
        const std::string_view line(buffer, len);
        if (line.size() >= 5 && line.compare(0, 5, "HTTP/") == 0) {
            // New response block (redirect or final). Reset per-response headers.
            ctx->response_code = 0;
            ctx->content_type.clear();
            const std::size_t space = line.find(' ');
            if (space != std::string_view::npos) {
                size_t pos = space + 1;
                long code = 0;
                bool any = false;
                while (pos < line.size() && line[pos] >= '0' && line[pos] <= '9') {
                    code = code * 10 + (line[pos] - '0');
                    pos++;
                    any = true;
                }
                if (any) ctx->response_code = code;
            }
        } else if (line.size() > 13) {
            std::string name = lower_copy(trim_copy(line.substr(0, line.find(':'))));
            if (name == "content-type") {
                const std::size_t colon = line.find(':');
                ctx->content_type = lower_copy(trim_copy(line.substr(colon + 1)));
            }
        }
        return len;
    }

    static size_t write_cb(char* buffer, size_t size, size_t nitems, void* userdata) {
        auto* ctx = static_cast<TransferContext*>(userdata);
        const size_t bytes = size * nitems;
        if (bytes == 0) return 0;
        if (!ctx->file) {
            const bool append = ctx->response_code == 206 && ctx->resume_offset > 0;
            ctx->file = _wfopen(ctx->part_path.c_str(), append ? L"ab" : L"wb");
            if (!ctx->file) {
                ctx->io_error = true;
                return 0;
            }
        }
        if (std::fwrite(buffer, 1, bytes, ctx->file) != bytes) {
            ctx->io_error = true;
            return 0;
        }
        return bytes;
    }

    static int progress_cb(void* userdata, curl_off_t dltotal, curl_off_t dlnow, curl_off_t,
                           curl_off_t) {
        auto* ctx = static_cast<TransferContext*>(userdata);
        if (ctx->cancel && ctx->cancel->load()) return 1;
        const long long base =
            (ctx->response_code == 206 && ctx->resume_offset > 0) ? ctx->resume_offset : 0;
        const long long total = dltotal > 0 ? base + static_cast<long long>(dltotal) : 0;
        const long long downloaded = base + static_cast<long long>(std::max<curl_off_t>(0, dlnow));
        ctx->observed_total = total;
        ctx->observed_downloaded = downloaded;
        auto* self = static_cast<Impl*>(ctx->impl);
        if (self->on_progress(ctx->id, ctx->generation, downloaded, total, ctx->last_save)) {
            ctx->last_save = std::chrono::steady_clock::now();
        }
        return 0;
    }

    // Returns true when the snapshot was persisted (caller should reset its throttle timer).
    bool on_progress(const std::string& id, uint64_t generation, long long downloaded,
                     long long total, std::chrono::steady_clock::time_point last_save) {
        std::lock_guard<std::mutex> lock(mu);
        Entry* entry = find_locked(id, generation);
        if (!entry || entry->record.state != DownloadState::Downloading) return false;
        entry->record.downloaded_bytes = std::max<long long>(0, downloaded);
        if (total > 0) entry->record.total_bytes = std::max<long long>(total, downloaded);
        entry->record.updated_at = svc::now_millis();
        const auto now = std::chrono::steady_clock::now();
        if (now - last_save >= std::chrono::milliseconds(1000)) {
            save_locked();
            return true;
        }
        return false;
    }

    static void append_header(curl_slist*& list, const std::string& line) {
        curl_slist* next = curl_slist_append(list, line.c_str());
        if (next) list = next;
    }

    TransferOutcome perform(const TransferTask& task, const std::shared_ptr<std::atomic<bool>>& cancel) {
        TransferOutcome outcome;
        const std::string lower_path = url_path_lower(task.url);
        if (ends_with(lower_path, ".m3u8")) {
            outcome.error = "当前清晰度提供的是 HLS 流媒体（m3u8），暂不支持直接下载。";
            return outcome;
        }
        CURL* curl = curl_easy_init();
        if (!curl) {
            outcome.error = "无法初始化下载组件，请重启应用后重试。";
            return outcome;
        }

        const std::wstring final_path = svc::utf8_to_wide(task.file_path);
        const std::wstring part_path = final_path + L".part";
        std::error_code stat_ec;
        long long resume_offset = 0;
        if (fs::is_regular_file(fs::path(part_path), stat_ec) && !stat_ec) {
            resume_offset = static_cast<long long>(fs::file_size(part_path, stat_ec));
        }

        TransferContext ctx;
        ctx.impl = this;
        ctx.id = task.id;
        ctx.generation = task.generation;
        ctx.cancel = cancel;
        ctx.part_path = part_path;
        ctx.resume_offset = std::max<long long>(0, resume_offset);
        ctx.last_save = std::chrono::steady_clock::now();

        std::vector<std::string> header_storage;
        curl_slist* headers = nullptr;
        try {
            std::string referer;
            try {
                if (referer_provider) referer = referer_provider();
            } catch (...) {
            }
            if (referer.empty()) referer = std::string(kDefaultBaseUrl) + "/";
            header_storage.push_back("Referer: " + referer);
            header_storage.push_back(std::string("User-Agent: ") + kDefaultUserAgent);
            std::string cookie;
            try {
                if (cookie_provider) cookie = cookie_provider(task.url);
            } catch (...) {
            }
            if (!cookie.empty()) header_storage.push_back("Cookie: " + cookie);
        } catch (...) {
        }
        append_header(headers, "Accept: */*");
        append_header(headers, "Accept-Encoding: identity");
        for (const auto& header : header_storage) append_header(headers, header);
        if (ctx.resume_offset > 0) {
            append_header(headers, "Range: bytes=" + std::to_string(ctx.resume_offset) + "-");
        }

        curl_easy_setopt(curl, CURLOPT_URL, task.url.c_str());
        curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
        curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
        curl_easy_setopt(curl, CURLOPT_MAXREDIRS, 10L);
        curl_easy_setopt(curl, CURLOPT_PROTOCOLS_STR, "http,https");
        curl_easy_setopt(curl, CURLOPT_REDIR_PROTOCOLS_STR, "http,https");
        curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT_MS, 15000L);
        curl_easy_setopt(curl, CURLOPT_LOW_SPEED_LIMIT, 1024L);
        curl_easy_setopt(curl, CURLOPT_LOW_SPEED_TIME, 60L);
        curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
        curl_easy_setopt(curl, CURLOPT_FAILONERROR, 1L);
        curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, &Impl::write_cb);
        curl_easy_setopt(curl, CURLOPT_WRITEDATA, &ctx);
        curl_easy_setopt(curl, CURLOPT_HEADERFUNCTION, &Impl::header_cb);
        curl_easy_setopt(curl, CURLOPT_HEADERDATA, &ctx);
        curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
        curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION, &Impl::progress_cb);
        curl_easy_setopt(curl, CURLOPT_XFERINFODATA, &ctx);

        const CURLcode rc = curl_easy_perform(curl);
        long response_code = ctx.response_code;
        if (response_code == 0) curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &response_code);
        if (ctx.file) {
            std::fflush(ctx.file);
            std::fclose(ctx.file);
            ctx.file = nullptr;
        }
        curl_slist_free_all(headers);
        curl_easy_cleanup(curl);

        outcome.observed_total = ctx.observed_total;
        auto current_part_size = [&]() -> long long {
            std::error_code ec;
            if (fs::is_regular_file(fs::path(part_path), ec) && !ec) {
                return static_cast<long long>(fs::file_size(part_path, ec));
            }
            return 0;
        };
        long long part_size = current_part_size();

        if (rc != CURLE_OK) {
            if (cancel && cancel->load()) {
                outcome.cancelled = true;
                outcome.file_size = part_size;
                return outcome;
            }
            outcome.error = curl_error_text(rc, response_code, ctx.io_error);
            if (rc == CURLE_HTTP_RETURNED_ERROR && response_code == 416) {
                std::error_code ec;
                fs::remove(fs::path(part_path), ec);
                part_size = 0;
            }
            outcome.file_size = part_size;
            return outcome;
        }

        if (!ctx.content_type.empty() && looks_like_markup(ctx.content_type)) {
            std::error_code ec;
            fs::remove(fs::path(part_path), ec);
            outcome.error = content_type_error(ctx.content_type);
            outcome.file_size = 0;
            return outcome;
        }
        if (part_size <= 0) {
            std::error_code ec;
            fs::remove(fs::path(part_path), ec);
            outcome.error = "下载地址返回了空文件，请稍后重试。";
            outcome.file_size = 0;
            return outcome;
        }
        if (!MoveFileExW(part_path.c_str(), final_path.c_str(),
                         MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
            outcome.error = "无法保存下载文件（错误 " + std::to_string(GetLastError()) + "）。";
            outcome.file_size = part_size;
            return outcome;
        }
        outcome.ok = true;
        outcome.file_size = part_size;
        return outcome;
    }

    void run() {
        for (;;) {
            TransferTask task;
            std::shared_ptr<std::atomic<bool>> cancel;
            {
                std::unique_lock<std::mutex> lock(mu);
                cv.wait(lock, [this]() { return stopping || has_queued_locked(); });
                if (stopping) return;
                Entry* picked = nullptr;
                for (auto& entry : entries) {
                    if (entry.record.state == DownloadState::Queued) {
                        picked = &entry;
                        break;
                    }
                }
                if (!picked) continue;
                picked->record.state = DownloadState::Downloading;
                picked->record.error.clear();
                picked->record.updated_at = svc::now_millis();
                cancel = std::make_shared<std::atomic<bool>>(false);
                active_id = picked->record.id;
                active_generation = picked->generation;
                active_cancel = cancel;
                task.id = picked->record.id;
                task.generation = picked->generation;
                task.url = picked->record.url;
                task.file_path = picked->record.file_path;
                save_locked();
            }

            TransferOutcome outcome = perform(task, cancel);

            bool cleanup = false;
            {
                std::lock_guard<std::mutex> lock(mu);
                active_cancel.reset();
                active_id.clear();
                active_generation = 0;
                Entry* entry = find_locked(task.id, task.generation);
                if (!entry) {
                    cleanup = true;
                } else {
                    DownloadRecord& record = entry->record;
                    if (outcome.cancelled) {
                        record.state = DownloadState::Paused;
                        record.error.clear();
                        record.downloaded_bytes = outcome.file_size;
                        if (outcome.observed_total > 0) {
                            record.total_bytes =
                                std::max(record.total_bytes, outcome.observed_total);
                        }
                    } else if (outcome.ok) {
                        record.state = DownloadState::Completed;
                        record.error.clear();
                        record.total_bytes = outcome.file_size;
                        record.downloaded_bytes = outcome.file_size;
                    } else {
                        record.state = DownloadState::Failed;
                        record.error = outcome.error.empty() ? "下载失败，请稍后重试。" : outcome.error;
                        record.downloaded_bytes = outcome.file_size;
                        if (outcome.observed_total > 0) {
                            record.total_bytes =
                                std::max(record.total_bytes, outcome.observed_total);
                        }
                    }
                    record.updated_at = svc::now_millis();
                    save_locked();
                }
            }
            if (cleanup) {
                // The record was removed (and possibly re-enqueued) while this transfer was
                // running. Remove the files produced by the stale generation so the next
                // transfer starts cleanly.
                std::error_code ec;
                const std::wstring final_path = svc::utf8_to_wide(task.file_path);
                fs::remove(fs::path(final_path + L".part"), ec);
                ec.clear();
                fs::remove(fs::path(final_path), ec);
            }
        }
    }
};

DownloadManager::DownloadManager(std::string data_dir, CookieProvider cookie_provider,
                                 RefererProvider referer_provider)
    : impl_(std::make_unique<Impl>(std::move(data_dir), std::move(cookie_provider),
                                   std::move(referer_provider))) {}

DownloadManager::~DownloadManager() = default;

std::vector<DownloadRecord> DownloadManager::snapshot() const {
    std::lock_guard<std::mutex> lock(impl_->mu);
    std::vector<DownloadRecord> out;
    out.reserve(impl_->entries.size());
    for (const auto& entry : impl_->entries) out.push_back(entry.record);
    return out;
}

std::string DownloadManager::enqueue(const DownloadRequest& request) {
    const std::string id = make_download_id(request);
    const int64_t now = svc::now_millis();
    {
        std::lock_guard<std::mutex> lock(impl_->mu);
        if (Impl::Entry* existing = impl_->find_locked(id)) {
            DownloadRecord& record = existing->record;
            if (record.state == DownloadState::Completed ||
                record.state == DownloadState::Downloading ||
                record.state == DownloadState::Queued) {
                return id;
            }
            Impl::apply_request(record, request);
            record.state = DownloadState::Queued;
            record.error.clear();
            record.updated_at = now;
            existing->generation = impl_->next_generation++;
            impl_->save_locked();
        } else {
            Impl::Entry entry;
            DownloadRecord& record = entry.record;
            record.id = id;
            Impl::apply_request(record, request);
            record.file_path = build_file_path(impl_->downloads_dir, request, id);
            record.state = DownloadState::Queued;
            record.created_at = now;
            record.updated_at = now;
            entry.generation = impl_->next_generation++;
            impl_->entries.push_back(std::move(entry));
            impl_->save_locked();
        }
    }
    impl_->cv.notify_all();
    return id;
}

void DownloadManager::pause(const std::string& id) {
    {
        std::lock_guard<std::mutex> lock(impl_->mu);
        Impl::Entry* entry = impl_->find_locked(id);
        if (!entry) return;
        DownloadRecord& record = entry->record;
        if (record.state == DownloadState::Downloading && impl_->active_id == id &&
            impl_->active_cancel) {
            impl_->active_cancel->store(true);
            return;
        }
        if (record.state == DownloadState::Queued) {
            record.state = DownloadState::Paused;
            record.updated_at = svc::now_millis();
            impl_->save_locked();
        }
    }
}

void DownloadManager::resume(const std::string& id) {
    {
        std::lock_guard<std::mutex> lock(impl_->mu);
        Impl::Entry* entry = impl_->find_locked(id);
        if (!entry) return;
        DownloadRecord& record = entry->record;
        if (record.state != DownloadState::Paused && record.state != DownloadState::Failed) return;
        if (impl_->active_id == id) return;  // an aborted transfer is still unwinding
        record.state = DownloadState::Queued;
        record.error.clear();
        record.updated_at = svc::now_millis();
        impl_->save_locked();
    }
    impl_->cv.notify_all();
}

void DownloadManager::remove(const std::string& id) {
    bool delete_now = false;
    std::string file_path;
    {
        std::lock_guard<std::mutex> lock(impl_->mu);
        auto it = impl_->entries.begin();
        for (; it != impl_->entries.end(); ++it) {
            if (it->record.id == id) break;
        }
        if (it == impl_->entries.end()) return;
        const bool active = it->record.state == DownloadState::Downloading &&
                            impl_->active_id == id && impl_->active_cancel;
        if (active) {
            impl_->active_cancel->store(true);
        } else {
            delete_now = true;
            file_path = it->record.file_path;
        }
        impl_->entries.erase(it);
        impl_->save_locked();
    }
    if (delete_now) {
        std::error_code ec;
        const std::wstring final_path = svc::utf8_to_wide(file_path);
        fs::remove(fs::path(final_path), ec);
        ec.clear();
        fs::remove(fs::path(final_path + L".part"), ec);
    }
}

}  // namespace hanime
