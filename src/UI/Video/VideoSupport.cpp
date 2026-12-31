#include "pch.h"
#include "VideoSupport.h"

#include <algorithm>
#include <cmath>
#include <iomanip>
#include <sstream>
#include <string>

using winrt::Windows::Foundation::TimeSpan;

namespace hanime::ui::video {

std::string ascii_lower(std::string s) {
    for (auto& c : s) {
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    }
    return s;
}

std::string trim_copy(const std::string& s) {
    size_t a = 0;
    size_t b = s.size();
    while (a < b && (static_cast<unsigned char>(s[a]) == ' ' || s[a] == '\t' || s[a] == '\r' ||
                     s[a] == '\n' || s[a] == '\f' || s[a] == '\v')) {
        ++a;
    }
    while (b > a && (static_cast<unsigned char>(s[b - 1]) == ' ' || s[b - 1] == '\t' ||
                     s[b - 1] == '\r' || s[b - 1] == '\n' || s[b - 1] == '\f' || s[b - 1] == '\v')) {
        --b;
    }
    return s.substr(a, b - a);
}

// Number of Unicode code points in a UTF-8 string. Continuation bytes (10xxxxxx) are not
// counted, so every multi-byte sequence counts once regardless of its encoded length.
size_t utf8_codepoint_count(const std::string& s) {
    size_t n = 0;
    for (unsigned char c : s) {
        if ((c & 0xC0) != 0x80) ++n;
    }
    return n;
}

double ticks_to_seconds(const TimeSpan& t) {
    return static_cast<double>(t.count()) / 10000000.0;
}

TimeSpan seconds_to_ticks(double seconds) {
    if (!(seconds > 0.0) || seconds > 1.0e9) seconds = 0.0;
    return TimeSpan{static_cast<int64_t>(std::llround(seconds * 10000000.0))};
}

// Rough single-line width estimate used to arrange tag chips into rows.
double estimate_utf8_width(const std::string& value, double font_size) {
    double width = 0.0;
    for (unsigned char c : value) {
        if (c < 0x80) {
            width += (c == ' ') ? font_size * 0.32 : font_size * 0.56;
        } else if ((c & 0xE0) == 0xC0) {
            width += font_size * 0.62;
        } else if ((c & 0xF0) == 0xE0) {
            width += font_size;
        } else if ((c & 0xF8) == 0xF0) {
            width += font_size * 1.05;
        }
    }
    return width;
}

// The collapsed description joins source paragraphs (the web uses pre-line only in its
// expanded state) into one naturally wrapped, three-line clamped block.
std::string collapsed_introduction(const std::string& raw) {
    std::string out;
    out.reserve(raw.size());
    for (size_t i = 0; i < raw.size(); ++i) {
        const char c = raw[i];
        if (c == '\r' || c == '\n') {
            if (c == '\r' && i + 1 < raw.size() && raw[i + 1] == '\n') ++i;
            if (!out.empty() && out.back() != ' ') out.push_back(' ');
        } else {
            out.push_back(c);
        }
    }
    while (!out.empty() && out.back() == ' ') out.pop_back();
    return out;
}

// The optimistic reaction transition, mirroring Parser::next_reaction (the service returns
// the same shape after a successful like_comment call).
CommentReaction optimistic_reaction(const CommentReaction& a, bool positive) {
    CommentReaction r = a;
    r.is_positive = positive;
    if (positive) {
        if (a.liked) {
            r.liked = false;
            r.likes_count = std::max<int64_t>(a.likes_count - 1, 0);
            r.likes_sum = a.likes_sum - 1;
        } else if (a.disliked) {
            r.liked = true;
            r.disliked = false;
            r.likes_sum = a.likes_sum + 2;
        } else {
            r.liked = true;
            r.likes_count = a.likes_count + 1;
            r.likes_sum = a.likes_sum + 1;
        }
    } else if (a.disliked) {
        r.disliked = false;
        r.likes_count = std::max<int64_t>(a.likes_count - 1, 0);
        r.likes_sum = a.likes_sum + 1;
    } else if (a.liked) {
        r.liked = false;
        r.disliked = true;
        r.likes_sum = a.likes_sum - 2;
    } else {
        r.disliked = true;
        r.likes_count = a.likes_count + 1;
        r.likes_sum = a.likes_sum - 1;
    }
    return r;
}

std::string rate_label(double rate) {
    std::ostringstream out;
    out << std::fixed << std::setprecision(2) << rate;
    std::string s = out.str();
    while (s.size() > 3 && s.back() == '0') s.pop_back();
    if (!s.empty() && s.back() == '.') s.push_back('0');
    return s + "x";
}

}  // namespace hanime::ui::video
