#pragma once

#include "Ui.h"

#include <memory>
#include <string>

namespace hanime::ui {

// Builds the creator-search page backed by `/search?query=<query>&type=artist`.
// `initial_query` accepts either the raw keyword or a Search route parameter ("?query=...&type=artist").
std::shared_ptr<View> make_artist_search_view(const std::string& initial_query);

}  // namespace hanime::ui
