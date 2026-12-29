// Bridge handlers for tests/test_media_proxy.cpp (ported to test_media_proxy.py).
// Exposes the real hanime::MediaProxy and the pure hanime::media HLS helpers.
#include "bridge.h"

#include "hanime/Error.h"
#include "hanime/MediaProxy.h"
#include "hanime/Models.h"

#include <atomic>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

namespace hanime::testbridge {
namespace {

using json = nlohmann::json;

// Fake resolver used by the pure helper tests: wraps absolute http(s) URLs in
// P(...) and leaves everything else (data:, relative, ...) untouched. This is
// the same mapping the old C++ tests used so expected strings stay identical.
std::string P(const std::string& abs) {
    if (abs.rfind("http://", 0) == 0 || abs.rfind("https://", 0) == 0) {
        return "P(" + abs + ")";
    }
    return abs;
}

struct CookieState {
    std::mutex mutex;
    std::string last_url;
    int calls = 0;
};

struct ProxyHandle {
    std::unique_ptr<MediaProxy> proxy;
    std::shared_ptr<CookieState> cookie_state = std::make_shared<CookieState>();
};

struct HandleTable {
    std::mutex mutex;
    int next_id = 1;
    std::unordered_map<int, std::shared_ptr<ProxyHandle>> handles;
};

HandleTable& table() {
    static HandleTable value;
    return value;
}

int handle_arg(const json& args) { return args.at("handle").get<int>(); }

std::shared_ptr<ProxyHandle> lookup(int id) {
    auto& t = table();
    std::lock_guard<std::mutex> lock(t.mutex);
    const auto it = t.handles.find(id);
    if (it == t.handles.end()) {
        throw AppError::invalid("unknown proxy handle: " + std::to_string(id));
    }
    return it->second;
}

std::string string_arg(const json& args, const char* key) {
    return args.at(key).get<std::string>();
}

}  // namespace

void register_proxy_handlers() {
    // ---- pure HLS helpers ---------------------------------------------------
    register_handler("media.resolve_url", [](const json& args) -> json {
        return media::resolve_url(string_arg(args, "base"), string_arg(args, "ref"));
    });

    register_handler("media.rewrite_attributes", [](const json& args) -> json {
        return media::rewrite_attributes(string_arg(args, "body"), string_arg(args, "base"), P);
    });

    register_handler("media.rewrite_playlist", [](const json& args) -> json {
        return media::rewrite_playlist(string_arg(args, "body"), string_arg(args, "base"), P);
    });

    register_handler("media.default_user_agent", [](const json&) -> json {
        return std::string(kDefaultUserAgent);
    });

    // ---- proxy lifecycle ----------------------------------------------------
    register_handler("proxy.create", [](const json&) -> json {
        auto handle = std::make_shared<ProxyHandle>();
        handle->proxy = std::make_unique<MediaProxy>();
        auto& t = table();
        std::lock_guard<std::mutex> lock(t.mutex);
        const int id = t.next_id++;
        t.handles.emplace(id, handle);
        return json{{"handle", id}};
    });

    register_handler("proxy.destroy", [](const json& args) -> json {
        const int id = handle_arg(args);
        std::shared_ptr<ProxyHandle> handle;
        {
            auto& t = table();
            std::lock_guard<std::mutex> lock(t.mutex);
            const auto it = t.handles.find(id);
            if (it == t.handles.end()) return json{{"destroyed", false}};
            handle = std::move(it->second);
            t.handles.erase(it);
        }
        // Drop the last reference outside the table lock so the MediaProxy
        // destructor (which stops any running server) cannot block other calls.
        handle.reset();
        return json{{"destroyed", true}};
    });

    register_handler("proxy.start", [](const json& args) -> json {
        lookup(handle_arg(args))->proxy->start();
        return json{{"ok", true}};
    });

    register_handler("proxy.stop", [](const json& args) -> json {
        lookup(handle_arg(args))->proxy->stop();
        return json{{"ok", true}};
    });

    register_handler("proxy.running", [](const json& args) -> json {
        return lookup(handle_arg(args))->proxy->running();
    });

    register_handler("proxy.local_origin", [](const json& args) -> json {
        return lookup(handle_arg(args))->proxy->local_origin();
    });

    register_handler("proxy.proxify", [](const json& args) -> json {
        return lookup(handle_arg(args))->proxy->proxify(string_arg(args, "url"));
    });

    register_handler("proxy.depoxify", [](const json& args) -> json {
        return lookup(handle_arg(args))->proxy->depoxify(string_arg(args, "url"));
    });

    // ---- cookie provider (fixed cookie, records last requested URL) ---------
    register_handler("proxy.set_cookie_provider", [](const json& args) -> json {
        auto handle = lookup(handle_arg(args));
        const bool enabled = args.contains("cookie") && !args.at("cookie").is_null();
        if (!enabled) {
            handle->proxy->set_cookie_provider({});
            return json{{"enabled", false}};
        }
        const std::string cookie = string_arg(args, "cookie");
        auto state = handle->cookie_state;
        handle->proxy->set_cookie_provider(
            [state, cookie](const std::string& url) -> std::string {
                {
                    std::lock_guard<std::mutex> lock(state->mutex);
                    state->last_url = url;
                    state->calls += 1;
                }
                return cookie;
            });
        return json{{"enabled", true}};
    });

    register_handler("proxy.cookie_state", [](const json& args) -> json {
        auto handle = lookup(handle_arg(args));
        auto state = handle->cookie_state;
        int calls = 0;
        std::string last_url;
        {
            std::lock_guard<std::mutex> lock(state->mutex);
            calls = state->calls;
            last_url = state->last_url;
        }
        return json{{"calls", calls}, {"last_url", last_url}};
    });

    // ---- production concurrency check (mirrors the old test_proxify_threads)
    // Runs proxify/depoxify from several C++ threads while another set of
    // threads concurrently installs cookie providers. Returns the pass flag and
    // counters so Python can assert on them.
    register_handler("proxy.threads_check", [](const json& args) -> json {
        auto handle = lookup(handle_arg(args));
        MediaProxy* proxy = handle->proxy.get();
        const std::string raw = string_arg(args, "raw");
        const int thread_count = args.value("threads", 4);
        const int iterations = args.value("iterations", 1500);
        const int setter_threads = args.value("setter_threads", 4);
        const int setter_iterations = args.value("setter_iterations", 50);

        std::atomic<bool> ok{true};
        std::atomic<int> done{0};
        std::vector<std::thread> threads;
        threads.reserve(static_cast<std::size_t>(thread_count));
        for (int t = 0; t < thread_count; ++t) {
            threads.emplace_back([proxy, &raw, iterations, &ok, &done] {
                const std::string expect_local_prefix = proxy->local_origin();
                for (int i = 0; i < iterations; ++i) {
                    const std::string local = proxy->proxify(raw);
                    if (local.rfind(expect_local_prefix + "/p/", 0) != 0) ok.store(false);
                    if (proxy->depoxify(local) != raw) ok.store(false);
                    const std::string origin = proxy->local_origin();
                    if (!origin.empty() && origin.rfind("http://127.0.0.1:", 0) != 0) {
                        ok.store(false);
                    }
                }
                done.fetch_add(1);
            });
        }
        for (auto& th : threads) th.join();

        std::atomic<int> setters_done{0};
        std::vector<std::thread> setters;
        setters.reserve(static_cast<std::size_t>(setter_threads));
        for (int t = 0; t < setter_threads; ++t) {
            setters.emplace_back([proxy, t, setter_iterations, &setters_done] {
                for (int i = 0; i < setter_iterations; ++i) {
                    proxy->set_cookie_provider([t](const std::string&) {
                        return std::string("t=") + std::to_string(t);
                    });
                }
                setters_done.fetch_add(1);
            });
        }
        for (auto& th : setters) th.join();

        return json{{"ok", ok.load()},
                    {"done", done.load()},
                    {"setters_done", setters_done.load()}};
    });
}

}  // namespace hanime::testbridge
