#include "hanime/Models.h"

#include <mutex>
#include <utility>

namespace hanime {
namespace {
std::mutex g_user_agent_mutex;
std::string g_user_agent = kDefaultUserAgent;
}  // namespace

std::string user_agent_string() {
    std::lock_guard<std::mutex> lock(g_user_agent_mutex);
    return g_user_agent;
}

void set_process_user_agent(std::string userAgent) {
    if (userAgent.empty()) return;
    std::lock_guard<std::mutex> lock(g_user_agent_mutex);
    g_user_agent = std::move(userAgent);
}

}  // namespace hanime
