#pragma once
#include "Ui.h"
#include <memory>

namespace hanime::ui {

std::shared_ptr<View> make_home_view();
std::shared_ptr<View> make_search_view(const std::string& initial_query);
std::shared_ptr<View> make_video_view(const std::string& video_code);
// Native Windows MediaPlayer implementation of the video page (the default backend).
std::shared_ptr<View> make_media_video_view(const std::string& video_code);
std::shared_ptr<View> make_user_view(const std::string& user_id);
std::shared_ptr<View> make_library_view(const std::string& tab);
std::shared_ptr<View> make_settings_view();

}  // namespace hanime::ui
