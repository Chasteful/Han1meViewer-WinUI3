// Parser.cpp — C++20 port of the reference Rust `parser.rs` plus the pure comment helpers
// from `comments.rs` (comment_code, parse_comment_page, parse_comment_replies,
// parse_posted_comment, extract_api_error, next_reaction).
//
// HTML is parsed with Lexbor (the same HTML5 tree builder family the reference "scraper"
// crate uses underneath) and queried through small CSS selector helpers implemented here.
// JSON is parsed with nlohmann/json. All functions are pure and thread-safe.
#include "hanime/Parser.h"

#include "hanime/Error.h"

#include <nlohmann/json.hpp>

// We link the static Lexbor library (`lexbor_static.lib`); its headers otherwise default to
// __declspec(dllimport) on Windows. Defining this only in this translation unit keeps the
// parser self-contained with no extra build flag required.
#ifndef LEXBOR_STATIC
#define LEXBOR_STATIC
#endif
#include <lexbor/html/html.h>
#include <lexbor/dom/interfaces/character_data.h>

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <limits>
#include <map>
#include <optional>
#include <regex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace hanime::parser {
namespace {

using json = nlohmann::json;
using Node = lxb_dom_node_t;
using El = lxb_dom_element_t;

// ---------------------------------------------------------------------------------------------
// UTF-8 / string helpers (match Rust `str::trim`, `split_whitespace`, `lines`)
// ---------------------------------------------------------------------------------------------

// Length in bytes of a Unicode White_Space code point at s[i], or 0 if not whitespace.
size_t ws_len_at(std::string_view s, size_t i) {
    if (i >= s.size()) return 0;
    const unsigned char c = static_cast<unsigned char>(s[i]);
    if (c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f' || c == '\v') return 1;
    if (c == 0xC2 && i + 1 < s.size()) {
        const unsigned char b = static_cast<unsigned char>(s[i + 1]);
        if (b == 0x85 || b == 0xA0) return 2;
    }
    if (c == 0xE1 && i + 2 < s.size() && static_cast<unsigned char>(s[i + 1]) == 0x9A &&
        static_cast<unsigned char>(s[i + 2]) == 0x80) {
        return 3;
    }
    if (c == 0xE2 && i + 2 < s.size()) {
        const unsigned char b = static_cast<unsigned char>(s[i + 1]);
        const unsigned char d = static_cast<unsigned char>(s[i + 2]);
        if (b == 0x80 && ((d >= 0x80 && d <= 0x8A) || d == 0xA8 || d == 0xA9 || d == 0xAF)) return 3;
        if (b == 0x81 && d == 0x9F) return 3;
    }
    if (c == 0xE3 && i + 2 < s.size() && static_cast<unsigned char>(s[i + 1]) == 0x80 &&
        static_cast<unsigned char>(s[i + 2]) == 0x80) {
        return 3;
    }
    return 0;
}

std::string trim_start(std::string_view s) {
    size_t b = 0;
    while (b < s.size()) {
        const size_t w = ws_len_at(s, b);
        if (w == 0 || b + w > s.size()) break;
        b += w;
    }
    return std::string(s.substr(b));
}

std::string trim_end(std::string_view s) {
    size_t e = s.size();
    while (e > 0) {
        bool cut = false;
        for (size_t len = 1; len <= 3 && len <= e; ++len) {
            const std::string_view candidate = s.substr(e - len, len);
            if (ws_len_at(candidate, 0) == len) {
                e -= len;
                cut = true;
                break;
            }
        }
        if (!cut) break;
    }
    return std::string(s.substr(0, e));
}

std::string trim(std::string_view s) {
    const std::string left = trim_start(s);
    return trim_end(left);
}

// Rust `split_whitespace().collect::<Vec<_>>().join(" ")`.
std::string norm_ws(std::string_view s) {
    std::string out;
    bool pending = false;
    size_t i = 0;
    while (i < s.size()) {
        const size_t w = ws_len_at(s, i);
        if (w != 0) {
            pending = true;
            i += w;
            continue;
        }
        if (pending && !out.empty()) out.push_back(' ');
        pending = false;
        out.push_back(s[i]);
        ++i;
    }
    return out;
}

std::string lower_ascii(std::string s) {
    for (char& c : s) {
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    }
    return s;
}

std::string upper_ascii(std::string s) {
    for (char& c : s) {
        if (c >= 'a' && c <= 'z') c = static_cast<char>(c - 'a' + 'A');
    }
    return s;
}

std::optional<std::string> non_blank(const std::string& value) {
    const std::string t = trim(value);
    if (t.empty()) return std::nullopt;
    return t;
}

bool contains_str(const std::string& haystack, const char* needle) {
    return haystack.find(needle) != std::string::npos;
}

// Strict Rust-like integer parsing (no surrounding whitespace allowed).
std::optional<int64_t> parse_i64(const std::string& s) {
    if (s.empty()) return std::nullopt;
    size_t i = 0;
    bool neg = false;
    if (s[i] == '+' || s[i] == '-') {
        neg = s[i] == '-';
        ++i;
    }
    if (i >= s.size()) return std::nullopt;
    uint64_t value = 0;
    const uint64_t limit = neg ? 9223372036854775808ULL : 9223372036854775807ULL;
    for (; i < s.size(); ++i) {
        if (s[i] < '0' || s[i] > '9') return std::nullopt;
        const uint64_t d = static_cast<uint64_t>(s[i] - '0');
        if (value > (limit - d) / 10) return std::nullopt;
        value = value * 10 + d;
    }
    if (neg) {
        if (value == 9223372036854775808ULL) return std::numeric_limits<int64_t>::min();
        return -static_cast<int64_t>(value);
    }
    return static_cast<int64_t>(value);
}

std::optional<uint32_t> parse_u32(const std::string& s) {
    if (s.empty()) return std::nullopt;
    uint32_t value = 0;
    for (char c : s) {
        if (c < '0' || c > '9') return std::nullopt;
        const uint32_t d = static_cast<uint32_t>(c - '0');
        if (value > (std::numeric_limits<uint32_t>::max() - d) / 10) return std::nullopt;
        value = value * 10 + d;
    }
    return value;
}

std::string digit_string(const std::string& s) {
    std::string out;
    for (char c : s) {
        if (c >= '0' && c <= '9') out.push_back(c);
    }
    return out;
}

// ---------------------------------------------------------------------------------------------
// DOM adapter over Lexbor
// ---------------------------------------------------------------------------------------------

// hanime1.asia 等镜像站会给页面内所有 id / class 加一个站点前缀（例如
// `hanime1_asia-user-modal-trigger`、`hanime1_asia-horizontal-card`），而解析器里的
// 选择器统一按 hanime1.me 的无前缀名字书写。DOM 建好后、任何查询开始前剥离这类前缀，
// 所有 parse_* 就同时兼容主站与镜像站。
std::string strip_mirror_prefix(std::string_view value, bool& changed) {
    constexpr std::string_view kMirrorPrefix = "hanime1_";
    std::string out;
    out.reserve(value.size());
    size_t i = 0;
    while (i < value.size()) {
        while (i < value.size() && std::isspace(static_cast<unsigned char>(value[i]))) ++i;
        const size_t start = i;
        while (i < value.size() && !std::isspace(static_cast<unsigned char>(value[i]))) ++i;
        if (i == start) break;
        std::string_view token(value.data() + start, i - start);
        if (token.size() > kMirrorPrefix.size() &&
            token.substr(0, kMirrorPrefix.size()) == kMirrorPrefix) {
            const size_t dash = token.find('-', kMirrorPrefix.size());
            if (dash != std::string_view::npos && dash + 1 < token.size()) {
                token.remove_prefix(dash + 1);
                changed = true;
            }
        }
        if (!out.empty()) out.push_back(' ');
        out.append(token);
    }
    return out;
}

void normalize_mirror_prefix_attr(El* el, std::string_view name) {
    size_t len = 0;
    const lxb_char_t* raw = lxb_dom_element_get_attribute(
        el, reinterpret_cast<const lxb_char_t*>(name.data()), name.size(), &len);
    if (raw == nullptr || len == 0) return;
    bool changed = false;
    const std::string cleaned = strip_mirror_prefix(
        std::string_view(reinterpret_cast<const char*>(raw), len), changed);
    if (!changed) return;
    lxb_dom_element_set_attribute(
        el, reinterpret_cast<const lxb_char_t*>(name.data()), name.size(),
        reinterpret_cast<const lxb_char_t*>(cleaned.data()), cleaned.size());
}

void normalize_mirror_prefix_tree(Node* node) {
    if (node == nullptr) return;
    if (node->type == LXB_DOM_NODE_TYPE_ELEMENT) {
        El* el = lxb_dom_interface_element(node);
        normalize_mirror_prefix_attr(el, "id");
        normalize_mirror_prefix_attr(el, "class");
    }
    for (Node* child = node->first_child; child != nullptr; child = child->next) {
        normalize_mirror_prefix_tree(child);
    }
}

struct Document {
    lxb_html_document_t* doc = nullptr;

    explicit Document(const std::string& html) {
        doc = lxb_html_document_create();
        if (doc != nullptr) {
            const lxb_status_t status =
                lxb_html_document_parse(doc, reinterpret_cast<const lxb_char_t*>(html.data()), html.size());
            if (status == LXB_STATUS_OK) {
                normalize_mirror_prefix_tree(
                    lxb_dom_interface_node(lxb_dom_document_element(&doc->dom_document)));
            }
        }
    }
    ~Document() {
        if (doc != nullptr) lxb_html_document_destroy(doc);
    }
    Document(const Document&) = delete;
    Document& operator=(const Document&) = delete;

    El* root() const {
        lxb_dom_document_t* dom = &doc->dom_document;
        return lxb_dom_document_element(dom);
    }
};

std::string node_name(El* el) {
    size_t len = 0;
    const lxb_char_t* n = lxb_dom_element_local_name(el, &len);
    return n != nullptr ? std::string(reinterpret_cast<const char*>(n), len) : std::string();
}

std::optional<std::string> attr_raw(El* el, std::string_view name) {
    size_t len = 0;
    const lxb_char_t* v = lxb_dom_element_get_attribute(
        el, reinterpret_cast<const lxb_char_t*>(name.data()), name.size(), &len);
    if (v == nullptr) {
        // Lexbor returns a null pointer for present-but-empty attributes (e.g. `checked`,
        // `disabled`), so distinguish "absent" from "present with empty value".
        if (!lxb_dom_element_has_attribute(
                el, reinterpret_cast<const lxb_char_t*>(name.data()), name.size())) {
            return std::nullopt;
        }
        return std::string();
    }
    return std::string(reinterpret_cast<const char*>(v), len);
}

// Mirrors the reference `attr()` helper: present attribute, trimmed.
std::optional<std::string> attr(El* el, std::string_view name) {
    auto raw = attr_raw(el, name);
    if (!raw) return std::nullopt;
    return trim(*raw);
}

bool has_attr(El* el, std::string_view name) { return attr_raw(el, name).has_value(); }

bool has_class(El* el, const std::string& cls) {
    auto raw = attr_raw(el, "class");
    if (!raw) return false;
    const std::string& v = *raw;
    size_t i = 0;
    while (i < v.size()) {
        while (i < v.size() && std::isspace(static_cast<unsigned char>(v[i]))) ++i;
        const size_t start = i;
        while (i < v.size() && !std::isspace(static_cast<unsigned char>(v[i]))) ++i;
        if (i > start && v.compare(start, i - start, cls) == 0) return true;
    }
    return false;
}

El* parent_el(El* el) {
    Node* p = lxb_dom_interface_node(el)->parent;
    while (p != nullptr) {
        if (p->type == LXB_DOM_NODE_TYPE_ELEMENT) return lxb_dom_interface_element(p);
        p = p->parent;
    }
    return nullptr;
}

El* prev_sibling_el(El* el) {
    for (Node* n = lxb_dom_interface_node(el)->prev; n != nullptr; n = n->prev) {
        if (n->type == LXB_DOM_NODE_TYPE_ELEMENT) return lxb_dom_interface_element(n);
    }
    return nullptr;
}

El* next_sibling_el(El* el) {
    for (Node* n = lxb_dom_interface_node(el)->next; n != nullptr; n = n->next) {
        if (n->type == LXB_DOM_NODE_TYPE_ELEMENT) return lxb_dom_interface_element(n);
    }
    return nullptr;
}

std::vector<El*> child_elements(El* el) {
    std::vector<El*> out;
    for (Node* n = lxb_dom_interface_node(el)->first_child; n != nullptr; n = n->next) {
        if (n->type == LXB_DOM_NODE_TYPE_ELEMENT) out.push_back(lxb_dom_interface_element(n));
    }
    return out;
}

std::vector<El*> descendant_elements(El* el) {
    std::vector<El*> out;
    out.push_back(el);
    for (Node* n = lxb_dom_interface_node(el)->first_child; n != nullptr; n = n->next) {
        if (n->type == LXB_DOM_NODE_TYPE_ELEMENT) {
            std::vector<El*> nested = descendant_elements(lxb_dom_interface_element(n));
            out.insert(out.end(), nested.begin(), nested.end());
        }
    }
    return out;
}

// ---- Minimal CSS selector engine (comma groups, descendant / child combinators,
//      tag, #id, .class, [attr], [attr=v], [attr^=v], [attr$=v], [attr*=v]) ---------------

struct AttrTest {
    std::string name;
    std::string op;  // "", "=", "^=", "$=", "*=", "~="
    std::string value;
};

struct Compound {
    std::string tag;
    std::vector<std::string> ids;
    std::vector<std::string> classes;
    std::vector<AttrTest> attrs;
};

struct Complex {
    std::vector<Compound> parts;
    std::vector<char> rel;  // rel[i] joins parts[i] and parts[i+1]: ' ' or '>'
};

bool is_ident_char(unsigned char c) {
    return std::isalnum(c) != 0 || c == '_' || c == '-' || c >= 0x80;
}

void parse_compound(const std::string& s, size_t& i, Compound& c) {
    while (i < s.size()) {
        const char ch = s[i];
        if (ch == ' ' || ch == '\t' || ch == '\n' || ch == '\r' || ch == '>' || ch == ',') break;
        if (ch == '#') {
            ++i;
            const size_t st = i;
            while (i < s.size() && is_ident_char(static_cast<unsigned char>(s[i]))) ++i;
            c.ids.push_back(s.substr(st, i - st));
        } else if (ch == '.') {
            ++i;
            const size_t st = i;
            while (i < s.size() && is_ident_char(static_cast<unsigned char>(s[i]))) ++i;
            c.classes.push_back(s.substr(st, i - st));
        } else if (ch == '[') {
            ++i;
            while (i < s.size() && std::isspace(static_cast<unsigned char>(s[i]))) ++i;
            const size_t st = i;
            while (i < s.size() && is_ident_char(static_cast<unsigned char>(s[i]))) ++i;
            AttrTest t;
            t.name = s.substr(st, i - st);
            while (i < s.size() && std::isspace(static_cast<unsigned char>(s[i]))) ++i;
            if (i < s.size() && s[i] == ']') {
                ++i;
                c.attrs.push_back(t);
                continue;
            }
            std::string op;
            while (i < s.size() && s[i] != '=' && s[i] != ']') {
                op.push_back(s[i]);
                ++i;
            }
            if (i < s.size() && s[i] == '=') {
                op.push_back('=');
                ++i;
            }
            while (i < s.size() && std::isspace(static_cast<unsigned char>(s[i]))) ++i;
            std::string val;
            if (i < s.size() && (s[i] == '\'' || s[i] == '"')) {
                const char q = s[i++];
                while (i < s.size() && s[i] != q) val.push_back(s[i++]);
                if (i < s.size()) ++i;
            } else {
                while (i < s.size() && s[i] != ']') val.push_back(s[i++]);
                val = trim(val);
            }
            while (i < s.size() && s[i] != ']') ++i;
            if (i < s.size()) ++i;
            t.op = op;
            t.value = val;
            c.attrs.push_back(t);
        } else if (ch == '*') {
            ++i;
        } else if (is_ident_char(static_cast<unsigned char>(ch))) {
            const size_t st = i;
            while (i < s.size() && is_ident_char(static_cast<unsigned char>(s[i]))) ++i;
            std::string tag = s.substr(st, i - st);
            for (char& x : tag) x = static_cast<char>(std::tolower(static_cast<unsigned char>(x)));
            c.tag = tag;
        } else {
            ++i;
        }
    }
}

std::vector<Complex> parse_selector(const std::string& sel) {
    std::vector<Complex> groups;
    size_t i = 0;
    while (i < sel.size()) {
        while (i < sel.size() && std::isspace(static_cast<unsigned char>(sel[i]))) ++i;
        if (i >= sel.size()) break;
        Complex cx;
        Compound first;
        parse_compound(sel, i, first);
        cx.parts.push_back(first);
        for (;;) {
            size_t j = i;
            while (j < sel.size() && std::isspace(static_cast<unsigned char>(sel[j]))) ++j;
            if (j >= sel.size() || sel[j] == ',') {
                i = j;
                break;
            }
            if (sel[j] == '>') {
                i = j + 1;
                while (i < sel.size() && std::isspace(static_cast<unsigned char>(sel[i]))) ++i;
                Compound p;
                parse_compound(sel, i, p);
                cx.rel.push_back('>');
                cx.parts.push_back(p);
            } else {
                i = j;
                Compound p;
                parse_compound(sel, i, p);
                cx.rel.push_back(' ');
                cx.parts.push_back(p);
            }
        }
        groups.push_back(cx);
        if (i < sel.size() && sel[i] == ',') ++i;
    }
    return groups;
}

const std::vector<Complex>& compiled_selector(const std::string& sel) {
    static thread_local std::unordered_map<std::string, std::vector<Complex>> cache;
    auto it = cache.find(sel);
    if (it == cache.end()) it = cache.emplace(sel, parse_selector(sel)).first;
    return it->second;
}

bool match_attr_test(El* el, const AttrTest& t) {
    auto v = attr_raw(el, t.name);
    if (!v) return false;
    if (t.op.empty()) return true;
    const std::string& a = *v;
    const std::string& val = t.value;
    if (t.op == "=") return a == val;
    if (t.op == "^=") return !val.empty() && a.size() >= val.size() && a.compare(0, val.size(), val) == 0;
    if (t.op == "$=") return !val.empty() && a.size() >= val.size() &&
                               a.compare(a.size() - val.size(), val.size(), val) == 0;
    if (t.op == "*=") return !val.empty() && a.find(val) != std::string::npos;
    if (t.op == "~=") {
        if (val.empty()) return false;
        size_t i = 0;
        while (i < a.size()) {
            while (i < a.size() && std::isspace(static_cast<unsigned char>(a[i]))) ++i;
            const size_t st = i;
            while (i < a.size() && !std::isspace(static_cast<unsigned char>(a[i]))) ++i;
            if (a.compare(st, i - st, val) == 0) return true;
        }
        return false;
    }
    return false;
}

bool match_compound(El* el, const Compound& c) {
    if (!c.tag.empty() && node_name(el) != c.tag) return false;
    for (const auto& id : c.ids) {
        auto v = attr_raw(el, "id");
        if (!v || *v != id) return false;
    }
    for (const auto& cls : c.classes) {
        if (!has_class(el, cls)) return false;
    }
    for (const auto& t : c.attrs) {
        if (!match_attr_test(el, t)) return false;
    }
    return true;
}

bool match_complex_at(El* el, const Complex& c, int idx) {
    if (!match_compound(el, c.parts[static_cast<size_t>(idx)])) return false;
    if (idx == 0) return true;
    const El* p = parent_el(el);
    if (c.rel[static_cast<size_t>(idx - 1)] == '>') return p != nullptr && match_complex_at(const_cast<El*>(p), c, idx - 1);
    for (El* a = const_cast<El*>(p); a != nullptr; a = parent_el(a)) {
        if (match_complex_at(a, c, idx - 1)) return true;
    }
    return false;
}

bool matches_groups(El* el, const std::vector<Complex>& groups) {
    for (const auto& g : groups) {
        if (!g.parts.empty() && match_complex_at(el, g, static_cast<int>(g.parts.size()) - 1)) return true;
    }
    return false;
}

void collect_matching(Node* n, const std::vector<Complex>& groups, std::vector<El*>& out) {
    if (n->type == LXB_DOM_NODE_TYPE_ELEMENT) {
        El* e = lxb_dom_interface_element(n);
        if (matches_groups(e, groups)) out.push_back(e);
    }
    for (Node* ch = n->first_child; ch != nullptr; ch = ch->next) collect_matching(ch, groups, out);
}

std::vector<El*> select_all(El* root, const std::string& selector) {
    std::vector<El*> out;
    if (root == nullptr) return out;
    collect_matching(lxb_dom_interface_node(root), compiled_selector(selector), out);
    return out;
}

El* select_first(El* root, const std::string& selector) {
    if (root == nullptr) return nullptr;
    const auto& groups = compiled_selector(selector);
    // Iterative document-order walk, stopping at the first match.
    std::vector<Node*> stack;
    stack.push_back(lxb_dom_interface_node(root));
    while (!stack.empty()) {
        Node* n = stack.back();
        stack.pop_back();
        if (n->type == LXB_DOM_NODE_TYPE_ELEMENT) {
            El* e = lxb_dom_interface_element(n);
            if (matches_groups(e, groups)) return e;
        }
        for (Node* ch = n->last_child; ch != nullptr; ch = ch->prev) stack.push_back(ch);
    }
    return nullptr;
}

std::vector<El*> select_by_class(El* root, const std::string& classList) {
    // ".a.b" with spaces replaced by dots (mirrors select_by_class in the reference).
    std::string sel = ".";
    for (size_t i = 0; i < classList.size(); ++i) {
        if (classList[i] == ' ') {
            if (i > 0 && classList[i - 1] != ' ') sel.push_back('.');
        } else {
            sel.push_back(classList[i]);
        }
    }
    return select_all(root, sel);
}

// ---- Text helpers ---------------------------------------------------------------------------

std::string node_text_data(Node* n) {
    const auto* cd = reinterpret_cast<lxb_dom_character_data_t*>(n);
    return std::string(reinterpret_cast<const char*>(cd->data.data), cd->data.length);
}

std::string text_raw(El* el) {
    std::string out;
    std::vector<Node*> stack;
    if (lxb_dom_interface_node(el)->last_child != nullptr) {
        for (Node* c = lxb_dom_interface_node(el)->last_child; c != nullptr; c = c->prev) stack.push_back(c);
    }
    while (!stack.empty()) {
        Node* n = stack.back();
        stack.pop_back();
        if (n->type == LXB_DOM_NODE_TYPE_TEXT) {
            out += node_text_data(n);
        } else if (n->type == LXB_DOM_NODE_TYPE_ELEMENT) {
            for (Node* c = n->last_child; c != nullptr; c = c->prev) stack.push_back(c);
        }
    }
    return out;
}

std::string text_of(El* el) { return norm_ws(text_raw(el)); }

// Jsoup `ownText()`: only the element's direct text node children.
std::string own_text(El* el) {
    std::string out;
    for (Node* n = lxb_dom_interface_node(el)->first_child; n != nullptr; n = n->next) {
        if (n->type == LXB_DOM_NODE_TYPE_TEXT) out += node_text_data(n);
    }
    return norm_ws(out);
}

std::vector<std::string> script_texts(El* body) {
    std::vector<std::string> out;
    for (El* s : select_all(body, "script")) out.push_back(text_raw(s));
    return out;
}

std::string html_of(El* el) {
    std::string out;
    auto cb = [](const lxb_char_t* data, size_t len, void* ctx) -> lxb_status_t {
        static_cast<std::string*>(ctx)->append(reinterpret_cast<const char*>(data), len);
        return LXB_STATUS_OK;
    };
    lxb_html_serialize_tree_cb(lxb_dom_interface_node(el), cb, &out);
    return out;
}

std::optional<std::string> first_input_value(El* body, const std::string& selector) {
    El* input = select_first(body, selector);
    if (input == nullptr) return std::nullopt;
    auto v = attr_raw(input, "value");
    if (!v) return std::nullopt;
    if (trim(*v).empty()) return std::nullopt;
    return *v;
}

std::string abs_attr(El* el, std::string_view name, const std::string& base) {
    auto raw = attr_raw(el, name);
    if (!raw) return std::string();
    std::string r = trim(*raw);
    if (r.empty()) return std::string();
    return absolute_url(base, r);
}

// ---------------------------------------------------------------------------------------------
// URL helpers
// ---------------------------------------------------------------------------------------------

struct UrlParts {
    bool valid = false;
    std::string scheme, authority, path, query, fragment;
};

bool scheme_chars_valid(const std::string& s, size_t colon) {
    if (colon == 0) return false;
    for (size_t i = 0; i < colon; ++i) {
        const unsigned char c = static_cast<unsigned char>(s[i]);
        if (i == 0) {
            if (!std::isalpha(c)) return false;
        } else if (!(std::isalnum(c) || c == '+' || c == '-' || c == '.')) {
            return false;
        }
    }
    return true;
}

bool has_scheme(const std::string& s) {
    const size_t colon = s.find(':');
    return colon != std::string::npos && scheme_chars_valid(s, colon);
}

UrlParts parse_url(const std::string& s) {
    UrlParts u;
    const size_t colon = s.find(':');
    if (colon == std::string::npos || !scheme_chars_valid(s, colon)) return u;
    if (s.compare(colon + 1, 2, "//") != 0) return u;
    const size_t auth_start = colon + 3;
    size_t auth_end = s.find_first_of("/?#", auth_start);
    if (auth_end == std::string::npos) auth_end = s.size();
    if (auth_end == auth_start) return u;
    u.scheme = s.substr(0, colon);
    u.authority = s.substr(auth_start, auth_end - auth_start);
    size_t i = auth_end;
    if (i < s.size() && s[i] == '/') {
        size_t end = s.find_first_of("?#", i);
        if (end == std::string::npos) end = s.size();
        u.path = s.substr(i, end - i);
        i = end;
    }
    if (i < s.size() && s[i] == '?') {
        size_t end = s.find('#', i + 1);
        if (end == std::string::npos) end = s.size();
        u.query = s.substr(i + 1, end - i - 1);
        i = end;
    }
    if (i < s.size() && s[i] == '#') u.fragment = s.substr(i + 1);
    u.valid = true;
    return u;
}

std::string normalize_url_path(const std::string& path) {
    // Remove dot segments while preserving the shape of the path.
    std::vector<std::string> segs;
    size_t i = 0;
    while (i < path.size()) {
        const size_t j = path.find('/', i);
        const std::string seg = (j == std::string::npos) ? path.substr(i) : path.substr(i, j - i);
        if (seg == "." || seg.empty()) {
            // skip
        } else if (seg == "..") {
            if (!segs.empty()) segs.pop_back();
        } else {
            segs.push_back(seg);
        }
        if (j == std::string::npos) break;
        i = j + 1;
    }
    bool trailing = path.empty() || path.back() == '/' || path == "." || path == ".." ||
                    (path.size() >= 2 && path.compare(path.size() - 2, 2, "/.") == 0) ||
                    (path.size() >= 3 && path.compare(path.size() - 3, 3, "/..") == 0);
    std::string out;
    for (const auto& s : segs) {
        out.push_back('/');
        out += s;
    }
    if (out.empty()) out = "/";
    if (trailing && out.back() != '/') out.push_back('/');
    return out;
}

std::string percent_decode(const std::string& s) {
    std::string out;
    for (size_t i = 0; i < s.size(); ++i) {
        const char c = s[i];
        if (c == '+') {
            out.push_back(' ');
        } else if (c == '%' && i + 2 < s.size() && std::isxdigit(static_cast<unsigned char>(s[i + 1])) &&
                   std::isxdigit(static_cast<unsigned char>(s[i + 2]))) {
            const auto hex = [](char h) -> int {
                if (h >= '0' && h <= '9') return h - '0';
                if (h >= 'a' && h <= 'f') return h - 'a' + 10;
                return h - 'A' + 10;
            };
            out.push_back(static_cast<char>((hex(s[i + 1]) << 4) | hex(s[i + 2])));
            i += 2;
        } else {
            out.push_back(c);
        }
    }
    return out;
}

std::optional<std::string> url_query_param(const std::string& url, const std::string& name) {
    const size_t q = url.find('?');
    if (q == std::string::npos) return std::nullopt;
    size_t end = url.find('#', q + 1);
    if (end == std::string::npos) end = url.size();
    const std::string qs = url.substr(q + 1, end - q - 1);
    size_t start = 0;
    while (start <= qs.size()) {
        const size_t amp = qs.find('&', start);
        const std::string pair = qs.substr(start, amp == std::string::npos ? std::string::npos : amp - start);
        const size_t eq = pair.find('=');
        const std::string rawk = pair.substr(0, eq);
        const std::string rawv = (eq == std::string::npos) ? std::string() : pair.substr(eq + 1);
        if (percent_decode(rawk) == name) return percent_decode(rawv);
        if (amp == std::string::npos) break;
        start = amp + 1;
    }
    return std::nullopt;
}

// ---------------------------------------------------------------------------------------------
// Regex helpers
// ---------------------------------------------------------------------------------------------

std::optional<std::string> regex_capture(const std::regex& re, const std::string& text, int group) {
    std::smatch m;
    if (!std::regex_search(text, m, re)) return std::nullopt;
    if (group >= static_cast<int>(m.size()) || !m[static_cast<size_t>(group)].matched) return std::nullopt;
    return m[static_cast<size_t>(group)].str();
}

// ---------------------------------------------------------------------------------------------
// Resolution / video sources
// ---------------------------------------------------------------------------------------------

const char* const kRes4K = "4K";
const char* const kRes8K = "8K";
const char* const kResUnknown = "Unknown";

std::optional<int64_t> parse_height(const std::optional<std::string>& res) {
    if (!res || res->empty()) return std::nullopt;
    std::string upper = upper_ascii(trim(*res));
    while (!upper.empty() && upper.back() == 'P') upper.pop_back();
    upper = trim(upper);
    if (upper.empty()) return std::nullopt;
    if (upper == "4K" || upper == "UHD") return 2160;
    if (upper == "8K") return 4320;
    std::string digits;
    for (char c : upper) {
        if (c >= '0' && c <= '9') digits.push_back(c);
        else break;
    }
    auto value = parse_i64(digits);
    if (value && *value > 0) return value;
    return std::nullopt;
}

std::string quality_label(int64_t height) {
    if (height == 2160) return kRes4K;
    if (height == 4320) return kRes8K;
    return std::to_string(height) + "P";
}

std::optional<std::string> media_subtype(const std::optional<std::string>& mime) {
    if (!mime) return std::nullopt;
    const std::string& m = *mime;
    const size_t slash = m.find('/');
    if (slash == std::string::npos) return std::nullopt;
    const std::string major = trim(m.substr(0, slash));
    const size_t after = slash + 1;
    const size_t next_slash = m.find('/', after);
    const std::string subtype = trim(m.substr(after, next_slash == std::string::npos ? std::string::npos : next_slash - after));
    if (lower_ascii(major) == "video" && !subtype.empty()) return lower_ascii(subtype);
    return std::nullopt;
}

// Resolution map: unique by height, descending, unknown last.
struct ResolutionCollector {
    std::map<int64_t, VideoSource> by_height;
    std::optional<VideoSource> unknown;

    void insert(const std::optional<std::string>& resolution, const std::string& rawLink,
                const std::optional<std::string>& mime_type) {
        const std::string link = trim(rawLink);
        if (link.empty()) return;
        const auto subtype = media_subtype(mime_type);
        const auto height = parse_height(resolution);
        VideoSource source;
        source.link = link;
        source.subtype = subtype;
        if (height) {
            source.quality = quality_label(*height);
            by_height[*height] = std::move(source);
        } else {
            source.quality = kResUnknown;
            unknown = std::move(source);
        }
    }

    std::vector<VideoSource> into_sources() const {
        std::vector<VideoSource> out;
        for (auto it = by_height.rbegin(); it != by_height.rend(); ++it) out.push_back(it->second);
        if (unknown) out.push_back(*unknown);
        return out;
    }
};

}  // namespace

// ---------------------------------------------------------------------------------------------
// Public: URL helpers
// ---------------------------------------------------------------------------------------------

std::string absolute_url(const std::string& base, const std::string& rawIn) {
    const std::string raw = trim(rawIn);
    if (raw.empty()) return std::string();
    if (raw.compare(0, 5, "data:") == 0 || raw.compare(0, 5, "blob:") == 0) return raw;
    std::string base_norm = base;
    if (base_norm.empty() || base_norm.back() != '/') base_norm.push_back('/');
    const UrlParts b = parse_url(base_norm);
    if (!b.valid) return raw;
    if (has_scheme(raw)) return raw;

    std::string path;
    std::string query;
    std::string fragment;
    if (raw.compare(0, 2, "//") == 0) {
        return b.scheme + ":" + raw;
    }
    if (raw[0] == '/') {
        size_t end = raw.find_first_of("?#");
        path = raw.substr(0, end);
        if (end != std::string::npos && raw[end] == '?') {
            size_t hash = raw.find('#', end + 1);
            query = raw.substr(end + 1, hash == std::string::npos ? std::string::npos : hash - end - 1);
            if (hash != std::string::npos) fragment = raw.substr(hash + 1);
        } else if (end != std::string::npos) {
            fragment = raw.substr(end + 1);
        }
    } else if (raw[0] == '?') {
        path = b.path;
        size_t hash = raw.find('#', 1);
        query = raw.substr(1, hash == std::string::npos ? std::string::npos : hash - 1);
        if (hash != std::string::npos) fragment = raw.substr(hash + 1);
    } else if (raw[0] == '#') {
        path = b.path;
        query = b.query;
        fragment = raw.substr(1);
    } else {
        std::string dir = b.path;
        const size_t slash = dir.rfind('/');
        dir = (slash == std::string::npos) ? "/" : dir.substr(0, slash + 1);
        const std::string combined = dir + raw;
        size_t end = combined.find_first_of("?#");
        path = combined.substr(0, end);
        if (end != std::string::npos && combined[end] == '?') {
            size_t hash = combined.find('#', end + 1);
            query = combined.substr(end + 1, hash == std::string::npos ? std::string::npos : hash - end - 1);
            if (hash != std::string::npos) fragment = combined.substr(hash + 1);
        } else if (end != std::string::npos) {
            fragment = combined.substr(end + 1);
        }
    }
    path = normalize_url_path(path);
    std::string out = b.scheme + "://" + b.authority + path;
    if (!query.empty()) out += "?" + query;
    if (!fragment.empty()) out += "#" + fragment;
    return out;
}

std::optional<std::string> video_code_from(const std::string& raw) {
    static const std::regex re(
        R"RE((?:(?:https?:)?//[^\s"'<>/]+|(?:hanime(?:1|one)|javchu)\.(?:com|me))?(?:/[^/?#\s"'<>]+)*/watch\?(?:[^#\s"'<>]*&)?v=(\d+))RE");
    return regex_capture(re, trim(raw), 1);
}

std::optional<std::string> extract_token_from_login_page(const std::string& html) {
    Document doc(html);
    El* body = doc.root();
    return first_input_value(body, "input[name=_token]");
}

// ---------------------------------------------------------------------------------------------
// Cards
// ---------------------------------------------------------------------------------------------

namespace {

std::optional<std::string> like_rate_from_stat(El* stat) {
    if (stat == nullptr) return std::nullopt;
    const std::string own = own_text(stat);
    const std::string full = text_of(stat);
    if (own.find('%') == std::string::npos && full.find("thumb_up") == std::string::npos) {
        return std::nullopt;
    }
    if (!own.empty()) return own;
    if (full.rfind("thumb_up", 0) == 0) return non_blank(trim(full.substr(8)));
    return non_blank(full);
}

std::optional<HanimeInfo> parse_normal_card(El* card, const std::string& base) {
    El* title_el = select_first(card, "div.title, h4.video-title");
    if (title_el == nullptr) return std::nullopt;
    std::string title = text_of(title_el);
    std::string cover_url;
    if (El* img = select_first(card, "img")) cover_url = abs_attr(img, "src", base);
    El* first_anchor = select_first(card, "a");
    if (first_anchor == nullptr) return std::nullopt;
    const std::string raw_href = attr_raw(first_anchor, "href").value_or("");
    const std::string resolved_href = absolute_url(base, raw_href);
    auto video_code = video_code_from(resolved_href);
    if (!video_code) return std::nullopt;

    const std::vector<El*> thumb_containers = select_all(card, "div[class^=thumb-container]");
    std::optional<std::string> duration;
    std::vector<El*> stat_items;
    for (El* thumb : thumb_containers) {
        if (!duration) {
            if (El* d = select_first(thumb, "div[class^=duration]")) duration = text_of(d);
        }
        std::vector<El*> items = select_all(thumb, "div[class^=stat-item]");
        stat_items.insert(stat_items.end(), items.begin(), items.end());
    }
    std::optional<std::string> views;
    if (stat_items.size() > 1) views = text_of(stat_items[1]);
    if (!duration && !thumb_containers.empty()) duration = std::string();

    El* subtitle = select_first(card, "div.subtitle, div.video-meta-data");
    std::optional<std::string> artist;
    std::optional<std::string> upload_time;
    if (subtitle != nullptr) {
        const std::string combined = text_of(subtitle);
        if (combined.find("\xE2\x80\xA2") != std::string::npos) {  // "•"
            std::vector<std::string> parts;
            size_t start = 0;
            while (start <= combined.size()) {
                const size_t pos = combined.find("\xE2\x80\xA2", start);
                const std::string part = (pos == std::string::npos) ? combined.substr(start)
                                                                    : combined.substr(start, pos - start);
                parts.push_back(trim(part));
                if (pos == std::string::npos) break;
                start = pos + 3;
            }
            artist = non_blank(parts.empty() ? std::string() : parts[0]);
            upload_time = non_blank(parts.size() > 1 ? parts[1] : std::string());
        } else {
            if (El* a = select_first(subtitle, "a")) artist = non_blank(text_of(a));
            if (El* span = select_first(subtitle, "span.subtitle-time, span")) upload_time = non_blank(text_of(span));
        }
    }

    std::optional<std::string> reviews;
    if (El* stats = select_first(card, ".stats-container .stat-item")) reviews = own_text(stats);
    std::optional<std::string> like_rate =
        like_rate_from_stat(stat_items.empty() ? nullptr : stat_items[0]);
    std::optional<std::string> playlist_item_id;
    if (auto id = attr_raw(card, "id")) {
        const std::string prefix = "playlist-item-";
        if (id->compare(0, prefix.size(), prefix) == 0) playlist_item_id = id->substr(prefix.size());
    }

    HanimeInfo info;
    info.title = std::move(title);
    info.cover_url = std::move(cover_url);
    info.video_code = std::move(*video_code);
    info.duration = std::move(duration);
    info.views = std::move(views);
    info.upload_time = std::move(upload_time);
    info.genre = std::nullopt;
    info.current_artist = std::move(artist);
    info.reviews = std::move(reviews);
    info.like_rate = std::move(like_rate);
    info.playlist_item_id = std::move(playlist_item_id);
    info.item_type = 0;
    info.is_playing = false;
    return info;
}

std::vector<HanimeInfo> extract_normal_cards(El* root, const std::string& selector, const std::string& base) {
    std::vector<HanimeInfo> out;
    for (El* card : select_all(root, selector)) {
        if (auto info = parse_normal_card(card, base)) out.push_back(std::move(*info));
    }
    return out;
}

std::optional<HanimeInfo> parse_simplified_anchor(El* anchor, const std::string& base) {
    const std::string raw_href = attr_raw(anchor, "href").value_or("");
    auto video_code = video_code_from(raw_href);
    if (!video_code) return std::nullopt;
    std::string cover_url;
    if (El* img = select_first(anchor, "img")) cover_url = abs_attr(img, "src", base);
    if (cover_url.empty()) return std::nullopt;
    El* title_el = select_first(anchor, "div[class=home-rows-videos-title]");
    if (title_el == nullptr) return std::nullopt;
    HanimeInfo info;
    info.title = text_of(title_el);
    info.cover_url = std::move(cover_url);
    info.video_code = std::move(*video_code);
    if (El* u = select_first(anchor, "div.video-card-inner > div.hidden-xs")) info.upload_time = non_blank(text_of(u));
    info.item_type = 1;
    return info;
}

// ---------------------------------------------------------------------------------------------
// Pagination helpers
// ---------------------------------------------------------------------------------------------

uint32_t parse_pagination_max(El* body) {
    static const std::regex re(R"RE([?&]page=(\d+))RE");
    const std::vector<El*> paginations = select_all(body, "ul.pagination");
    if (paginations.empty()) return 1;
    El* last = paginations.back();
    uint32_t best = 0;
    for (El* a : select_all(last, "a.page-link[href]")) {
        auto href = attr_raw(a, "href");
        if (!href) continue;
        auto m = regex_capture(re, *href, 1);
        if (!m) continue;
        auto n = parse_u32(*m);
        if (n && *n > best) best = *n;
    }
    return best == 0 ? 1 : best;
}

uint32_t parse_search_max_page(El* body) {
    static const std::regex re(R"RE(validateNumberInput\(this,\s*\d+,\s*(\d+)\))RE");
    El* input = select_first(body, "input#skip-page-input");
    if (input == nullptr) return 1;
    auto oninput = attr(input, "oninput");
    if (!oninput) return 1;
    auto m = regex_capture(re, *oninput, 1);
    if (!m) return 1;
    auto n = parse_u32(*m);
    return n ? *n : 1;
}

uint32_t parse_list_max_page(El* body) {
    const uint32_t search_max = parse_search_max_page(body);
    if (search_max > 1) return search_max;
    return parse_pagination_max(body);
}

// ---------------------------------------------------------------------------------------------
// User account helpers
// ---------------------------------------------------------------------------------------------

std::optional<std::string> extract_form_error(El* body) {
    static const char* const selectors[] = {".alert-danger", ".invalid-feedback", ".text-danger", ".help-block",
                                            ".error-message"};
    for (const char* sel : selectors) {
        for (El* el : select_all(body, sel)) {
            std::string text = text_of(el);
            if (!trim(text).empty()) return text;
        }
    }
    return std::nullopt;
}

// ---------------------------------------------------------------------------------------------
// Video helpers
// ---------------------------------------------------------------------------------------------

std::pair<std::vector<VideoVersion>, std::optional<std::string>> parse_video_versions(El* body) {
    static const std::regex re_playback(R"RE(\bvar\s+playbackVersions\s*=\s*(\[[\s\S]*?\])\s*;)RE");
    static const std::regex re_active(R"RE(\bvar\s+activeKey\s*=\s*"([^"]*)")RE");
    static const std::regex re_res_in_url(R"RE(-(\d+)p\.)RE");

    const std::vector<std::string> scripts = script_texts(body);
    const std::string* script = nullptr;
    for (const auto& s : scripts) {
        if (s.find("playbackVersions") != std::string::npos) {
            script = &s;
            break;
        }
    }
    if (script == nullptr) return {};

    auto versions_json = regex_capture(re_playback, *script, 1);
    if (!versions_json) return {};

    std::vector<VideoVersion> versions;
    json parsed = json::parse(*versions_json, nullptr, false);
    if (!parsed.is_discarded() && parsed.is_array()) {
        for (const auto& item : parsed) {
            if (!item.is_object()) continue;
            std::optional<std::string> key;
            {
                auto it = item.find("key");
                if (it != item.end() && it->is_string()) key = non_blank(it->get<std::string>());
            }
            if (!key) continue;

            ResolutionCollector collector;
            bool used = false;
            auto qit = item.find("qualities");
            if (qit != item.end() && qit->is_object()) {
                for (auto qi = qit->begin(); qi != qit->end(); ++qi) {
                    if (!qi.value().is_string()) continue;
                    const std::string link = qi.value().get<std::string>();
                    if (trim(link).empty()) continue;
                    collector.insert(qi.key(), link, std::nullopt);
                    used = true;
                }
            }
            if (!used) {
                auto sit = item.find("sd");
                if (sit != item.end() && sit->is_string()) {
                    const std::string sd = sit->get<std::string>();
                    if (!trim(sd).empty()) {
                        std::string height = "720";
                        if (auto h = regex_capture(re_res_in_url, sd, 1)) height = *h;
                        collector.insert(height, sd, std::nullopt);
                    }
                }
            }
            std::vector<VideoSource> video_urls = collector.into_sources();
            if (video_urls.empty()) continue;

            std::string title = *key;
            {
                auto tit = item.find("title");
                if (tit != item.end() && tit->is_string()) {
                    auto t = non_blank(tit->get<std::string>());
                    if (t) title = *t;
                }
            }
            std::optional<std::string> duration_text;
            {
                auto dit = item.find("duration_text");
                if (dit != item.end() && dit->is_string()) duration_text = non_blank(dit->get<std::string>());
            }
            VideoVersion version;
            version.key = *key;
            version.title = std::move(title);
            version.duration_text = std::move(duration_text);
            version.video_urls = std::move(video_urls);
            versions.push_back(std::move(version));
        }
    }
    if (versions.empty()) return {};

    El* bar = select_first(body, "#variation-switcher-bar");
    std::vector<El*> bar_buttons;
    if (bar != nullptr) bar_buttons = select_all(bar, "button[data-var-key]");
    const auto known = [&versions](const std::string& key) {
        for (const auto& v : versions) {
            if (v.key == key) return true;
        }
        return false;
    };
    std::vector<std::string> ordered_keys;
    for (El* button : bar_buttons) {
        auto k = attr_raw(button, "data-var-key");
        if (k && known(*k)) ordered_keys.push_back(*k);
    }
    if (ordered_keys.empty()) {
        for (const auto& v : versions) ordered_keys.push_back(v.key);
    }

    std::optional<std::string> active_from_script = regex_capture(re_active, *script, 1);
    std::optional<std::string> active_from_bar;
    for (El* button : bar_buttons) {
        if (has_class(button, "active")) {
            active_from_bar = attr_raw(button, "data-var-key");
            break;
        }
    }
    std::optional<std::string> active_key = active_from_script ? active_from_script : active_from_bar;

    std::vector<VideoVersion> ordered_versions;
    for (const auto& key : ordered_keys) {
        for (const auto& v : versions) {
            if (v.key == key) {
                ordered_versions.push_back(v);
                break;
            }
        }
    }
    if (ordered_versions.size() <= 1) return {};

    std::optional<std::string> active;
    if (active_key) {
        for (const auto& v : ordered_versions) {
            if (v.key == *active_key) {
                active = active_key;
                break;
            }
        }
    }
    return {std::move(ordered_versions), std::move(active)};
}

std::optional<Playlist> parse_playlist(El* body, const std::string& base) {
    El* wrapper = select_first(body, "div.video-playlist-wrapper");
    if (wrapper == nullptr) wrapper = select_first(body, "div[id=video-playlist-wrapper]");
    if (wrapper == nullptr) return std::nullopt;
    El* scroll = select_first(wrapper, "#playlist-scroll");
    if (scroll == nullptr) return std::nullopt;
    const std::vector<El*> children = child_elements(scroll);
    if (children.empty()) return std::nullopt;
    Playlist playlist;
    const bool is_new_layout = has_class(children[0], "playlist-hover-wrap");
    if (is_new_layout) {
        if (El* heading = select_first(wrapper, "#playlist-top-block h4")) {
            // The label is a plain span without a class: "系列" or "社团".
            for (El* child : child_elements(heading)) {
                if (node_name(child) != "span") continue;
                playlist.title_label = non_blank(text_of(child));
                if (playlist.title_label) break;
            }
        }
        if (El* name_el = select_first(wrapper, "#playlist-top-block h4 a")) {
            std::string name = text_of(name_el);
            if (!name.empty()) playlist.playlist_name = name;
            const std::string resolved = abs_attr(name_el, "href", base);
            std::optional<std::string> list_code;
            if (!resolved.empty() && parse_url(resolved).valid) {
                list_code = url_query_param(resolved, "list");
            }
            if (!list_code) {
                const size_t pos = resolved.find("list=");
                if (pos != std::string::npos) list_code = resolved.substr(pos + 5);
            }
            if (list_code) {
                const size_t end = list_code->find('&');
                if (end != std::string::npos) list_code = list_code->substr(0, end);
                if (!list_code->empty()) playlist.list_code = *list_code;
            }
        }
        for (El* child : children) {
            auto code = video_code_from(attr_raw(child, "data-href").value_or(""));
            if (!code) continue;
            El* thumb = select_first(child, ".thumb-container");
            std::string cover_url;
            if (thumb != nullptr) {
                if (El* img = select_first(thumb, "img.main-thumb")) cover_url = abs_attr(img, "src", base);
            }
            El* title_el = select_first(child, "h4.video-title a");
            if (title_el == nullptr) continue;
            HanimeInfo info;
            info.title = text_of(title_el);
            info.cover_url = std::move(cover_url);
            info.video_code = std::move(*code);
            if (thumb != nullptr) {
                if (El* d = select_first(thumb, ".duration")) info.duration = non_blank(text_of(d));
                const std::vector<El*> stat_items = select_all(thumb, ".stat-item");
                if (!stat_items.empty()) {
                    std::string r = own_text(stat_items[0]);
                    if (!r.empty()) info.reviews = r;
                    info.like_rate = like_rate_from_stat(stat_items[0]);
                }
                if (stat_items.size() > 1) info.views = non_blank(text_of(stat_items[1]));
            }
            info.is_playing = has_class(child, "videos-scroll");
            if (El* a = select_first(child, ".meta-author a")) info.current_artist = non_blank(text_of(a));
            if (El* a = select_first(child, ".meta-stats a")) info.genre = non_blank(text_of(a));
            if (El* s = select_first(child, ".meta-stats span")) info.upload_time = non_blank(text_of(s));
            playlist.video.push_back(std::move(info));
        }
    } else {
        if (El* name_el = select_first(wrapper, "div > div > h4")) {
            std::string name = text_of(name_el);
            if (!name.empty()) playlist.playlist_name = name;
        }
        for (El* parent : children) {
            if (node_name(parent) == "a") continue;
            El* anchor = select_first(parent, "div > a");
            if (anchor == nullptr) continue;
            auto video_code = video_code_from(abs_attr(anchor, "href", base));
            if (!video_code) continue;
            El* panel = select_first(parent, "div[class^=card-mobile-panel]");
            if (panel == nullptr) continue;
            const std::vector<El*> covers = select_all(panel, "div > div > div > img");
            if (covers.size() < 2) continue;
            El* cover_img = covers[1];
            const std::string cover_url = abs_attr(cover_img, "src", base);
            const std::string title = trim(attr_raw(cover_img, "alt").value_or(""));
            if (cover_url.empty() || title.empty()) continue;
            bool is_playing = false;
            const std::vector<El*> play_flags = select_all(panel, "div > div > div > div");
            if (!play_flags.empty()) is_playing = text_of(play_flags[0]).find("播放") != std::string::npos;
            const std::vector<El*> durations = select_all(panel, "div[class*=card-mobile-duration]");
            HanimeInfo info;
            info.title = title;
            info.cover_url = cover_url;
            info.video_code = std::move(*video_code);
            if (!durations.empty()) info.duration = non_blank(text_of(durations[0]));
            if (durations.size() > 2) info.views = non_blank(text_of(durations[2]));
            if (El* a = select_first(panel, "a.card-mobile-user")) info.current_artist = non_blank(text_of(a));
            const std::vector<El*> big_durations = select_all(panel, "div.card-mobile-duration.card-playlist-large");
            if (!big_durations.empty()) {
                std::string r = own_text(big_durations[0]);
                if (!r.empty()) info.reviews = r;
            }
            info.is_playing = is_playing;
            playlist.video.push_back(std::move(info));
        }
    }
    return playlist;
}

std::vector<HanimeInfo> parse_related(El* body, const std::string& base) {
    El* tab = select_first(body, "#related-tabcontent");
    if (tab == nullptr) return {};
    std::vector<HanimeInfo> related;
    const std::vector<El*> tab_children = child_elements(tab);
    El* first_child = tab_children.empty() ? nullptr : tab_children[0];
    const std::vector<El*> children = first_child != nullptr ? child_elements(first_child) : std::vector<El*>{};
    bool is_simplified = false;
    if (!children.empty()) {
        if (El* anchor = select_first(children[0], "a")) {
            is_simplified = select_first(anchor, ".home-rows-videos-div") != nullptr;
        }
    }
    if (is_simplified) {
        for (El* child : children) {
            El* anchor = select_first(child, "a");
            if (anchor == nullptr) continue;
            El* card = select_first(anchor, ".home-rows-videos-div");
            if (card == nullptr) continue;
            auto code = video_code_from(abs_attr(anchor, "href", base));
            if (!code) continue;
            std::string cover_url;
            if (El* img = select_first(card, "img")) cover_url = abs_attr(img, "src", base);
            El* title_el = select_first(card, "div[class$=title]");
            if (title_el == nullptr) continue;
            HanimeInfo info;
            info.title = text_of(title_el);
            info.cover_url = std::move(cover_url);
            info.video_code = std::move(*code);
            info.item_type = 1;
            related.push_back(std::move(info));
        }
    } else {
        related = extract_normal_cards(tab, "div[class^=horizontal-card]", base);
    }
    return related;
}

}  // namespace

// ---------------------------------------------------------------------------------------------
// Public: pages
// ---------------------------------------------------------------------------------------------

HomePage parse_home(const std::string& html, const std::string& base) {
    Document doc(html);
    El* body = doc.root();
    HomePage home;

    home.csrf_token = first_input_value(body, "input[name=_token]");
    El* user_info = select_first(body, "div[id=user-modal-dp-wrapper]");
    if (user_info != nullptr) {
        if (El* img = select_first(user_info, "img")) {
            std::string url = abs_attr(img, "src", base);
            if (!url.empty()) home.avatar_url = url;
        }
        if (El* name_el = select_first(user_info, "#user-modal-name")) {
            std::string name = text_of(name_el);
            if (!name.empty()) home.username = name;
        }
    }
    std::string user_home_link;
    if (El* trigger = select_first(body, "#user-modal-trigger")) user_home_link = attr_raw(trigger, "href").value_or("");
    {
        static const std::regex re(R"RE(/user/(\d+))RE");
        home.user_id = regex_capture(re, user_home_link, 1);
    }

    // Banner
    El* banner_wrapper = select_first(body, "div[id=home-banner-wrapper]");
    El* banner_prev = banner_wrapper != nullptr ? prev_sibling_el(banner_wrapper) : nullptr;
    std::optional<std::string> banner_title;
    if (banner_prev != nullptr) {
        if (El* img = select_first(banner_prev, "img")) {
            if (auto alt = attr_raw(img, "alt")) banner_title = trim(*alt);
        }
    }
    std::optional<std::string> banner_pic;
    if (banner_prev != nullptr) {
        const std::vector<El*> images = select_all(banner_prev, "img");
        for (auto it = images.rbegin(); it != images.rend(); ++it) {
            const std::string raw_src = attr_raw(*it, "src").value_or("");
            auto candidate = non_blank(absolute_url(base, raw_src));
            if (candidate) {
                banner_pic = candidate;
                break;
            }
        }
    }
    std::optional<std::string> banner_desc;
    if (banner_wrapper != nullptr) {
        if (El* h4 = select_first(banner_wrapper, "h4")) {
            std::string text = own_text(h4);
            if (!text.empty()) banner_desc = text;
        }
    }
    const std::vector<std::string> scripts = script_texts(body);
    std::optional<std::string> banner_video_code;
    for (const auto& script : scripts) {
        if (script.find("watch?v=") == std::string::npos) continue;
        static const std::regex re(R"RE(watch\?v=(\d+))RE");
        banner_video_code = regex_capture(re, script, 1);
        break;
    }
    if (!banner_video_code && banner_wrapper != nullptr) {
        std::vector<Node*> stack;
        stack.push_back(lxb_dom_interface_node(banner_wrapper));
        for (Node* n = lxb_dom_interface_node(banner_wrapper)->first_child; n != nullptr; n = n->next) stack.push_back(n);
        while (!stack.empty() && !banner_video_code) {
            Node* n = stack.back();
            stack.pop_back();
            if (n->type == LXB_DOM_NODE_TYPE_COMMENT) {
                auto code = video_code_from(node_text_data(n));
                if (code) banner_video_code = *code;
            }
            for (Node* c = n->first_child; c != nullptr; c = c->next) stack.push_back(c);
        }
    }
    if (banner_title && banner_pic && !banner_pic->empty()) {
        Banner banner;
        banner.title = *banner_title;
        banner.description = banner_desc;
        banner.pic_url = *banner_pic;
        banner.video_code = banner_video_code;
        home.banner = std::move(banner);
    }

    // Sections: direct children of #home-rows-wrapper, in a fixed order.
    const std::vector<El*> rows = select_all(body, "div[id=home-rows-wrapper] > div");
    const auto row = [&rows](size_t index) -> El* { return index < rows.size() ? rows[index] : nullptr; };
    const auto normal = [&](size_t index) {
        El* section = row(index);
        if (section == nullptr) return std::vector<HanimeInfo>{};
        return extract_normal_cards(section, "div[class^=horizontal-card]", base);
    };
    home.latest_release = normal(0);
    home.latest_hanime = normal(1);
    home.ecchi_anime = normal(2);
    home.short_episode_anime = normal(3);
    home.motion_anime = normal(5);
    home.three_dcg = normal(6);
    home.two_point_five_d_anime = normal(7);
    home.two_d_anime = normal(8);
    home.ai_generated = normal(10);
    home.mmd = normal(11);
    home.cosplay = normal(12);
    home.watching_now = normal(13);

    if (El* trailer_section = row(12)) {
        for (El* anchor : select_all(trailer_section, "a")) {
            if (auto item = parse_simplified_anchor(anchor, base)) home.new_anime_trailer.push_back(std::move(*item));
        }
    }
    return home;
}

SearchResult parse_search(const std::string& html, const std::string& base, uint32_t page) {
    Document doc(html);
    El* body = doc.root();
    SearchResult result;
    result.page = page;
    result.total_pages = parse_search_max_page(body);
    if (El* normal_root = select_first(body, ".content-padding-new")) {
        result.items = extract_normal_cards(normal_root, "div[class^=horizontal-card]", base);
    } else if (El* simplified_root = select_first(body, ".home-rows-videos-wrapper")) {
        for (El* child : child_elements(simplified_root)) {
            if (auto item = parse_simplified_anchor(child, base)) result.items.push_back(std::move(*item));
        }
    }
    if (result.total_pages < 1) result.total_pages = 1;
    return result;
}

ArtistSearchResult parse_artist_search(const std::string& html, const std::string& base, uint32_t page) {
    Document doc(html);
    El* body = doc.root();
    ArtistSearchResult result;
    result.page = page;
    result.total_pages = parse_list_max_page(body);
    if (El* grid = select_first(body, ".content-padding-new")) {
        for (El* card : select_all(grid, ".search-artist-card")) {
            ArtistSearchItem item;
            if (El* title = select_first(card, ".search-artist-title")) item.name = text_of(title);
            if (item.name.empty()) continue;

            // The overlay anchor carries the canonical query for the artist's video list.
            item.query = item.name;
            if (El* link = select_first(card, "a.overlay")) {
                const std::string href = abs_attr(link, "href", base);
                if (auto query = url_query_param(href, "query"); query && !query->empty()) {
                    item.query = *query;
                }
            }

            // The first image is the shared square background; the second one is the artist's own
            // transparent overlay artwork.
            const std::vector<El*> images = select_all(card, "img");
            if (images.size() >= 2) {
                const std::string avatar = abs_attr(images[1], "src", base);
                if (!avatar.empty()) item.avatar_url = avatar;
            }
            if (El* count = select_first(card, ".search-artist-count")) {
                const std::string caption = text_of(count);
                if (!caption.empty()) item.video_count = caption;
            }
            result.items.push_back(std::move(item));
        }
    }
    if (result.total_pages < 1) result.total_pages = 1;
    return result;
}

MyListResult parse_my_list(const std::string& html, const std::string& base) {
    Document doc(html);
    El* body = doc.root();
    MyListResult result;
    result.csrf_token = first_input_value(body, "input[name=_token]");
    if (El* desc = select_first(body, "#playlist-show-description")) {
        std::string text = own_text(desc);
        if (!text.empty()) result.description = text;
    }
    if (El* root = select_first(body, ".horizontal-row")) {
        result.items = extract_normal_cards(root, "div[class^=user-tab-item-wrapper]", base);
    }
    result.max_page = parse_list_max_page(body);
    return result;
}

MyListResult parse_playlist_page(const std::string& html, const std::string& base) {
    Document doc(html);
    El* body = doc.root();
    MyListResult result;
    result.csrf_token = first_input_value(body, "input[name=_token]");
    if (El* desc = select_first(body, "p.playlist-description")) {
        std::string text = text_of(desc);
        if (!text.empty()) result.description = text;
    }
    if (El* root = select_first(body, ".playlist-video-list")) {
        result.items = extract_normal_cards(root, "div[class^=user-tab-item-wrapper]", base);
    }
    result.max_page = parse_list_max_page(body);
    return result;
}

PlaylistsResult parse_playlist_summaries(const std::string& html, const std::string& base) {
    Document doc(html);
    El* body = doc.root();
    PlaylistsResult result;
    result.csrf_token = first_input_value(body, "input[name=_token]");
    // The home tab now renders playlist previews with the same `horizontal-card` markup as
    // video cards (and no longer wraps them in `user-tab-item-wrapper`), while the 播放清單
    // tab still wraps each card in that container. Collect the cards from both shapes.
    std::vector<El*> cards;
    for (El* card : select_by_class(body, "horizontal-card")) cards.push_back(card);
    for (El* wrapper : select_by_class(body, "user-tab-item-wrapper")) {
        if (select_first(wrapper, "div[class=horizontal-card]") == nullptr) cards.push_back(wrapper);
    }
    for (El* wrapper : cards) {
        El* link = select_first(wrapper, "a[class=video-link]");
        if (link == nullptr) link = select_first(wrapper, "a");
        if (link == nullptr) continue;
        const std::string resolved = abs_attr(link, "href", base);
        // Skip video cards; only playlist links carry a list code.
        if (resolved.find("/playlist") == std::string::npos) continue;
        std::optional<std::string> list_code;
        if (parse_url(resolved).valid) {
            list_code = url_query_param(resolved, "list");
        }
        if (!list_code) {
            const size_t pos = resolved.find("list=");
            if (pos != std::string::npos) list_code = resolved.substr(pos + 5);
        }
        if (!list_code) {
            const size_t eq = resolved.find('=');
            if (eq != std::string::npos) list_code = resolved.substr(eq + 1);
        }
        if (!list_code || list_code->empty()) continue;

        PlaylistSummary summary;
        summary.list_code = *list_code;
        if (El* title_el = select_first(wrapper, "div[class=title]")) summary.title = own_text(title_el);
        summary.total = -1;
        if (El* stat = select_first(wrapper, "div[class=stat-item]")) {
            auto n = parse_i64(digit_string(text_of(stat)));
            if (n) summary.total = *n;
        }
        if (El* img = select_first(wrapper, "img[class=main-thumb]")) {
            std::string cover = abs_attr(img, "src", base);
            if (!cover.empty()) summary.cover_url = cover;
        }
        if (El* subtitle = select_first(wrapper, "div.subtitle")) {
            if (El* artist = select_first(subtitle, "a")) {
                const std::string value = trim(text_of(artist));
                if (!value.empty()) summary.current_artist = value;
            }
            if (El* time = select_first(subtitle, "span.subtitle-time, span")) {
                std::string value = trim(text_of(time));
                if (value.rfind("\xE2\x80\xA2", 0) == 0) value = trim(value.substr(3));
                if (!value.empty()) summary.upload_time = value;
            }
        }
        result.playlists.push_back(std::move(summary));
    }
    result.max_page = parse_list_max_page(body);
    return result;
}

std::optional<std::string> extract_error_message(const std::string& html) {
    if (trim(html).empty()) return std::nullopt;
    Document doc(html);
    El* body = doc.root();
    auto message = extract_form_error(body);
    if (!message) return std::nullopt;
    const std::string cleaned = norm_ws(*message);
    if (cleaned.empty()) return std::nullopt;
    return cleaned;
}

UserAccount parse_user_account(const std::string& html, const std::string& base) {
    Document doc(html);
    El* body = doc.root();
    if (auto message = extract_form_error(body)) throw AppError::invalid(*message);

    UserAccount account;
    if (El* meta = select_first(body, "meta[name=csrf-token]")) {
        if (auto content = attr(meta, "content")) {
            if (!content->empty()) account.csrf_token = *content;
        }
    }
    if (!account.csrf_token) account.csrf_token = first_input_value(body, "input[name=_token]");

    El* avatar_el = select_first(body, "img#playlist-avatar");
    if (avatar_el == nullptr) throw AppError::parse("无法解析账号资料：缺少头像");
    account.avatar_url = abs_attr(avatar_el, "src", base);
    if (account.avatar_url.empty()) account.avatar_url = attr(avatar_el, "src").value_or("");

    El* name_input = select_first(body, "input[name=name]");
    if (name_input == nullptr) throw AppError::parse("无法解析账号资料：缺少用户名");
    if (auto v = attr(name_input, "value")) account.username = trim(*v);
    else throw AppError::parse("无法解析账号资料：缺少用户名");

    El* email_input = select_first(body, "#email");
    if (email_input == nullptr) email_input = select_first(body, "input[name=email]");
    if (email_input == nullptr) throw AppError::parse("无法解析账号资料：缺少邮箱");
    account.email = trim(attr(email_input, "value").value_or(""));
    account.email_editable = !has_attr(email_input, "disabled");

    El* id_el = select_first(body, "div.profile-sub-stats-id");
    if (id_el == nullptr) throw AppError::parse("无法解析账号资料：缺少用户 ID");
    const std::string user_id_text = text_of(id_el);
    {
        static const std::regex digits_re(R"RE(\d+)RE");
        auto m = regex_capture(digits_re, user_id_text, 0);
        if (!m) throw AppError::parse("无法解析账号资料：缺少用户 ID");
        account.user_id = *m;
    }
    if (El* joined = select_first(body, "#user-modal-created")) {
        std::string text = text_of(joined);
        if (!text.empty()) account.joined_label = text;
    }
    std::string stats_text;
    if (El* stats = select_first(body, "div.profile-sub-stats-new-line")) stats_text = text_of(stats);
    {
        static const std::regex digits_re(R"RE(\d+)RE");
        std::vector<int64_t> values;
        for (std::sregex_iterator it(stats_text.begin(), stats_text.end(), digits_re), end; it != end; ++it) {
            auto n = parse_i64(it->str());
            if (n) values.push_back(*n);
        }
        account.subscriber_count = values.size() > 0 ? values[0] : 0;
        account.video_count = values.size() > 1 ? values[1] : 0;
    }
    return account;
}

UserPage parse_user_page(const std::string& html, const std::string& base, uint32_t page) {
    Document doc(html);
    El* body = doc.root();
    if (auto message = extract_form_error(body)) throw AppError::invalid(*message);

    UserPage result;
    result.page = page;
    if (El* name_el = select_first(body, "h1.profile-display-name")) result.name = text_of(name_el);
    if (El* id_el = select_first(body, "div.profile-sub-stats-id")) {
        static const std::regex digits_re(R"RE(\d+)RE");
        if (auto m = regex_capture(digits_re, text_of(id_el), 0)) result.user_id = *m;
    }
    if (result.name.empty() && result.user_id.empty()) {
        throw AppError::parse("无法解析用户主页（页面结构可能已变化，或该用户不存在）");
    }
    if (El* img = select_first(body, "div.profile-avatar-wrapper img")) {
        result.avatar_url = abs_attr(img, "src", base);
    } else if (El* img = select_first(body, "img#video-user-avatar")) {
        result.avatar_url = abs_attr(img, "src", base);
    }
    if (El* stats = select_first(body, "div.profile-sub-stats-new-line")) {
        std::string text = text_of(stats);
        // Counts are shown with thousands separators (e.g. "165,724"), which would otherwise
        // split into several numbers.
        std::string compact;
        compact.reserve(text.size());
        for (char c : text) {
            if (c == ',') continue;
            compact.push_back(c);
        }
        static const std::regex digits_re(R"RE(\d+)RE");
        std::vector<int64_t> values;
        for (std::sregex_iterator it(compact.begin(), compact.end(), digits_re), end; it != end; ++it) {
            auto n = parse_i64(it->str());
            if (n) values.push_back(*n);
        }
        result.subscriber_count = values.size() > 0 ? values[0] : 0;
        result.video_count = values.size() > 1 ? values[1] : 0;
    }
    // Newer user pages render a tabbed home made of horizontal preview rows. Creator profiles
    // still expose a single video grid; list tabs use `user-tab-item-wrapper`, and comment
    // activity uses `user-activity-row`.
    const auto append_vertical = [&](El* row, std::vector<HanimeInfo>& target) {
        if (row == nullptr) return;
        auto cards = extract_normal_cards(row, "div[class^=user-tab-item-wrapper]", base);
        if (cards.empty()) cards = extract_normal_cards(row, "div.video-item-container", base);
        target.insert(target.end(), cards.begin(), cards.end());
    };
    bool home_layout = false;
    for (El* title : select_all(body, "a.horizontal-row-title")) {
        home_layout = true;
        El* section = next_sibling_el(title);
        std::string href = attr(title, "href").value_or("");
        std::vector<HanimeInfo> cards;
        if (section != nullptr) cards = extract_normal_cards(section, "div.video-item-container", base);
        if (href.find("/histories") != std::string::npos) {
            result.histories.insert(result.histories.end(), cards.begin(), cards.end());
        } else if (href.find("/saves") != std::string::npos) {
            result.saves.insert(result.saves.end(), cards.begin(), cards.end());
        } else if (href.find("/likes") != std::string::npos) {
            result.likes.insert(result.likes.end(), cards.begin(), cards.end());
        } else {
            result.videos.insert(result.videos.end(), cards.begin(), cards.end());
        }
    }
    if (!home_layout) {
        if (El* row = select_first(body, "div.horizontal-row")) append_vertical(row, result.videos);
        for (El* row : select_all(body, "div.user-activity-row")) {
            El* card = select_first(row, "div.playlist-video-card");
            if (card == nullptr) card = row;
            El* thumb_link = select_first(card, "div.video-thumb-container a[href]");
            El* title_link = select_first(card, "h4.video-title a");
            El* link = title_link != nullptr ? title_link : thumb_link;
            if (link == nullptr) continue;
            const std::string target = abs_attr(link, "href", base);
            auto code = video_code_from(target);
            if (!code) continue;
            UserActivityItem item;
            item.video_code = *code;
            item.target_url = target;
            if (El* img = select_first(card, "img.main-thumb")) item.cover_url = abs_attr(img, "src", base);
            if (thumb_link == nullptr) thumb_link = link;
            if (El* author = select_first(card, "div.meta-author a")) item.label = text_of(author);
            if (item.label.empty()) {
                if (El* author = select_first(card, "div.meta-author")) item.label = text_of(author);
            }
            if (title_link != nullptr) item.content = text_of(title_link);
            if (El* stats = select_first(card, "div.meta-stats")) {
                for (El* span : select_all(stats, "span")) {
                    const std::string text = text_of(span);
                    if (text.empty()) continue;
                    if (text.find("赞") != std::string::npos) item.likes_text = text;
                    else if (text == "回复" || text == "点赞的回复") item.is_reply = true;
                    else if (text != "评论") item.time_text = text;
                }
            }
            const std::string row_id = attr(row, "id").value_or("");
            if (row_id.find("-comments-reply-") != std::string::npos ||
                row_id.find("-likes-reply-") != std::string::npos) {
                item.is_reply = true;
            }
            if (item.content.empty() && item.label.empty()) continue;
            result.activities.push_back(std::move(item));
        }
    }
    // Old creator profiles exposed their uploaded videos directly as horizontal cards.
    if (!home_layout && result.activities.empty() && result.videos.empty()) {
        result.videos = extract_normal_cards(body, "div[class^=horizontal-card]", base);
    }
    // Playlist summaries share the same page (home tab and the 播放清单 tab).
    result.playlists = parse_playlist_summaries(html, base).playlists;
    if (El* meta = select_first(body, "meta[name=csrf-token]")) {
        if (auto content = attr(meta, "content")) {
            if (!content->empty()) result.csrf_token = *content;
        }
    }
    if (El* form = select_first(body, "#user-subscribe-form")) {
        result.can_subscribe = true;
        const auto input_value = [form](const char* selector) -> std::optional<std::string> {
            if (El* input = select_first(form, selector)) {
                if (auto value = attr(input, "value")) {
                    const std::string trimmed = trim(*value);
                    if (!trimmed.empty()) return trimmed;
                }
            }
            return std::nullopt;
        };
        result.subscribe_artist_id = input_value("input[name=subscribe-artist-id]");
        if (!result.csrf_token) result.csrf_token = input_value("input[name=_token]");
        result.is_subscribed = input_value("input[name=subscribe-status]").value_or("") == "1";
        if (El* button = select_first(form, "#user-subscribe-btn")) {
            const std::string label = text_of(button);
            if (label.find("已") != std::string::npos) result.is_subscribed = true;
        }
    }
    if (!result.csrf_token) result.csrf_token = first_input_value(body, "input[name=_token]");
    result.total_pages = parse_list_max_page(body);
    if (result.total_pages < page) result.total_pages = page;
    if (result.total_pages == 0) result.total_pages = 1;
    return result;
}

HanimeVideo parse_video(const std::string& html, const std::string& base) {
    static const std::regex re_view_time(R"RE((觀看次數|观看次数)：(.+次) *(\d{4}-\d{2}-\d{2}))RE");
    static const std::regex re_source(R"RE(const source = '(.+)')RE");

    Document doc(html);
    El* body = doc.root();

    El* title_el = select_first(body, "#shareBtn-title");
    std::string title;
    if (title_el != nullptr) title = text_of(title_el);
    if (title.empty()) {
        throw AppError::parse("无法解析视频页面（页面结构可能已变化，或站点要求完成人机验证）");
    }

    HanimeVideo video;
    video.title = std::move(title);
    video.csrf_token = first_input_value(body, "input[name=_token]");
    video.current_user_id = first_input_value(body, "input[name=like-user-id]");
    {
        bool fav = false;
        if (El* el = select_first(body, "[name=like-status]")) {
            if (auto v = attr(el, "value")) fav = !v->empty();
        }
        video.is_fav = fav;
        bool unlike = false;
        if (El* el = select_first(body, "[name=unlike-status]")) {
            if (auto v = attr(el, "value")) unlike = !v->empty();
        }
        video.is_unlike = unlike;
    }
    const auto parse_count = [&](const char* selector) -> std::optional<int64_t> {
        auto v = first_input_value(body, selector);
        if (!v) return std::nullopt;
        return parse_i64(*v);
    };
    video.fav_times = parse_count("input[name=likes-count]");
    video.unlikes_count = parse_count("input[name=unlikes-count]");
    // The like button label looks like "thumb_up 98% (3627)" and is present for signed-out
    // pages too, so it is used for the rating pill even when the hidden count inputs are absent.
    if (El* like_btn = select_first(body, "#video-like-btn")) {
        const std::string label = text_of(like_btn);
        static const std::regex re_like(R"RE((\d+)\s*%\s*\(([\d,]+)\))RE");
        std::smatch m;
        if (std::regex_search(label, m, re_like)) {
            video.like_percent = std::stoi(m[1].str());
            std::string digits;
            for (char ch : m[2].str()) {
                if (ch >= '0' && ch <= '9') digits.push_back(ch);
            }
            video.like_total = parse_i64(digits);
        }
    }

    El* details = select_first(body, "div[class=video-details-wrapper]");
    El* caption = details != nullptr ? select_first(details, "div[class^=video-caption-text]") : nullptr;
    if (caption != nullptr) {
        if (El* prev = prev_sibling_el(caption)) {
            std::string text = own_text(prev);
            if (!text.empty()) video.chinese_title = text;
        }
        // Preserve the source line breaks: the paragraphs are separated by literal newlines
        // inside the caption text (the web renders them with a pre-line style).
        std::string raw;
        for (Node* n = lxb_dom_interface_node(caption)->first_child; n != nullptr; n = n->next) {
            if (n->type == LXB_DOM_NODE_TYPE_TEXT) {
                raw += node_text_data(n);
            } else if (n->type == LXB_DOM_NODE_TYPE_ELEMENT) {
                El* child = lxb_dom_interface_element(n);
                const std::string tag = node_name(child);
                if (tag == "br") {
                    raw.push_back('\n');
                } else if (tag != "script" && tag != "style") {
                    raw += "\n" + text_raw(child) + "\n";
                }
            }
        }
        // Collapse whitespace per line, drop blank lines, keep paragraphs on separate lines.
        std::string text;
        size_t i = 0;
        while (i <= raw.size()) {
            size_t nl = raw.find('\n', i);
            if (nl == std::string::npos) nl = raw.size();
            std::string line = norm_ws(raw.substr(i, nl - i));
            if (!line.empty()) {
                if (!text.empty()) text.push_back('\n');
                text += line;
            }
            if (nl == raw.size()) break;
            i = nl + 1;
        }
        if (!text.empty()) video.introduction = text;
    }
    std::string upload_time_and_views;
    if (details != nullptr) {
        if (El* el = select_first(details, "div > div > div")) upload_time_and_views = text_of(el);
    }
    {
        std::smatch m;
        if (std::regex_search(upload_time_and_views, m, re_view_time)) {
            if (m[3].matched) video.upload_time = m[3].str();
            if (m[2].matched) video.views = m[2].str();
        }
    }

    for (El* tag : select_by_class(body, "single-video-tag")) {
        const std::vector<El*> tag_children = child_elements(tag);
        if (tag_children.empty()) continue;
        El* child = tag_children[0];
        if (!has_attr(child, "href")) continue;
        const std::string raw = text_of(child);
        std::string cleaned = raw;
        const size_t pos = raw.find(" (");
        if (pos != std::string::npos) cleaned = raw.substr(0, pos);
        while (!cleaned.empty() && cleaned[0] == '#') cleaned.erase(cleaned.begin());
        cleaned = trim(cleaned);
        if (!cleaned.empty()) video.tags.push_back(cleaned);
    }

    for (El* wrapper : select_by_class(body, "playlist-checkbox-wrapper")) {
        El* span = select_first(wrapper, "span");
        if (span == nullptr) continue;
        const std::string list_title = own_text(span);
        El* input = select_first(wrapper, "input");
        if (input == nullptr) continue;
        auto list_code = attr(input, "id");
        if (!list_code) continue;
        MyListInfo info;
        info.code = *list_code;
        info.title = list_title;
        info.is_selected = has_attr(input, "checked");
        video.my_list.my_list_info.push_back(std::move(info));
    }
    {
        bool watch_later = false;
        if (El* wrapper = select_first(body, "#playlist-save-checkbox")) {
            if (El* input = select_first(wrapper, "input")) watch_later = has_attr(input, "checked");
        }
        video.my_list.is_watch_later = watch_later;
    }

    video.playlist = parse_playlist(body, base);
    video.related_hanimes = parse_related(body, base);

    // Video sources
    ResolutionCollector collector;
    El* player = select_first(body, "video[id=player]");
    if (player != nullptr) video.cover_url = abs_attr(player, "poster", base);
    if (player != nullptr) {
        const std::vector<El*> sources = child_elements(player);
        if (!sources.empty()) {
            for (El* source : sources) {
                std::optional<std::string> resolution_attr;
                if (auto s = attr(source, "size"); s && !s->empty()) resolution_attr = s;
                else if (auto l = attr(source, "label"); l && !l->empty()) resolution_attr = l;
                // The updated site defers playback URLs in `data-src` (the player script
                // copies them into `src` before playback), so accept either attribute.
                std::string src = abs_attr(source, "src", base);
                if (src.empty()) src = abs_attr(source, "data-src", base);
                const auto video_type = attr(source, "type");
                collector.insert(resolution_attr, src, video_type);
            }
        } else if (El* wrapper = select_first(body, "div[id=player-div-wrapper]")) {
            // Legacy markup: the single source URL lives in a script inside #player-div-wrapper.
            for (El* script : select_all(wrapper, "script")) {
                const std::string data = text_raw(script);
                if (trim(data).empty()) continue;
                auto url = regex_capture(re_source, data, 1);
                if (url) {
                    collector.insert(std::nullopt, *url, std::nullopt);
                    break;
                }
            }
        }
    }
    video.video_urls = collector.into_sources();

    {
        auto versions_pair = parse_video_versions(body);
        video.versions = std::move(versions_pair.first);
        video.current_version_key = std::move(versions_pair.second);
    }

    // Artist block
    std::optional<std::string> artist_avatar;
    std::optional<std::string> artist_user_id;
    std::optional<std::string> subscribe_user_id;
    std::optional<std::string> subscribe_artist_id;
    bool is_subscribed = false;
    if (El* form = select_first(body, "#video-subscribe-form")) {
        auto input_value = [&](const char* selector) -> std::optional<std::string> {
            El* input = select_first(form, selector);
            if (input == nullptr) return std::nullopt;
            return attr_raw(input, "value");
        };
        subscribe_user_id = input_value("input[name=subscribe-user-id]");
        subscribe_artist_id = input_value("input[name=subscribe-artist-id]");
        if (El* status = select_first(form, "input[name=subscribe-status]")) {
            auto v = attr_raw(status, "value");
            is_subscribed = v && trim(*v) == "1";
        }
    }
    {
        El* img = select_first(
            body,
            "div.video-details-wrapper > div > a > div > img[style*='position: absolute'][style*='border-radius: 50%']");
        if (img != nullptr) {
            const std::string raw = attr_raw(img, "src").value_or("");
            std::string url = absolute_url(base, raw);
            if (!url.empty()) artist_avatar = url;
            // The round avatar is wrapped by an anchor pointing at the uploader's homepage.
            for (El* a = parent_el(img); a != nullptr; a = parent_el(a)) {
                if (node_name(a) != "a") continue;
                const std::string href = abs_attr(a, "href", base);
                static const std::regex re_user(R"RE(/user/(\d+))RE");
                if (auto id = regex_capture(re_user, href, 1); id && !id->empty()) artist_user_id = *id;
                break;
            }
        }
    }
    if (El* name_el = select_first(body, "#video-artist-name")) {
        const std::string name = text_of(name_el);
        if (!name.empty()) {
            Artist artist;
            artist.name = name;
            artist.avatar_url = artist_avatar;
            artist.user_id = artist_user_id;
            artist.subscribe_user_id = subscribe_user_id;
            artist.subscribe_artist_id = subscribe_artist_id;
            artist.is_subscribed = is_subscribed;
            if (El* next = next_sibling_el(name_el)) {
                std::string genre = text_of(next);
                if (!genre.empty()) artist.genre = genre;
            }
            video.artist = std::move(artist);
        }
    }

    if (El* a = select_first(body, "a.video-comic-btn")) {
        if (auto href = attr(a, "href"); href && !href->empty()) video.original_comic = *href;
    }
    if (El* count = select_first(body, "#tab-comments-count")) {
        auto n = parse_i64(text_of(count));
        if (n) video.comment_count = *n;
    }
    return video;
}

// ---------------------------------------------------------------------------------------------
// Video comments
// ---------------------------------------------------------------------------------------------

namespace {

std::optional<std::string> comment_collection(const json* raw) {
    if (raw == nullptr || !raw->is_string()) return std::nullopt;
    return raw->get<std::string>();
}

// Preserve raw comment text, only inserting line breaks for block elements.
std::string comment_text(El* el);

std::string comment_text(El* el) {
    std::string text;
    for (Node* n = lxb_dom_interface_node(el)->first_child; n != nullptr; n = n->next) {
        if (n->type == LXB_DOM_NODE_TYPE_TEXT) {
            text += node_text_data(n);
        } else if (n->type == LXB_DOM_NODE_TYPE_ELEMENT) {
            El* child = lxb_dom_interface_element(n);
            const std::string name = node_name(child);
            if (name == "script" || name == "style") continue;
            const bool breaks = (name == "p" || name == "div" || name == "br");
            if (breaks && !text.empty() && text.back() != '\n') text.push_back('\n');
            const std::vector<El*> spans = select_by_class(child, "comment-index-text");
            if (name == "span" && spans.size() > 1 && (has_attr(child, "data-comment-id") || has_attr(child, "id"))) {
                std::vector<std::string> bodies;
                for (size_t i = 1; i < spans.size(); ++i) {
                    std::string body = comment_text(spans[i]);
                    if (!body.empty()) bodies.push_back(std::move(body));
                }
                for (size_t i = 0; i < bodies.size(); ++i) {
                    if (i > 0) text.push_back('\n');
                    text += bodies[i];
                }
            } else {
                text += comment_text(child);
            }
            if (breaks && !text.empty() && text.back() != '\n') text.push_back('\n');
        }
    }
    // `text.lines().map(|line| split_whitespace().join(" ")).join("\n").trim()`
    std::string out;
    size_t i = 0;
    bool first_line = true;
    while (i <= text.size()) {
        size_t nl = text.find('\n', i);
        if (nl == std::string::npos) nl = text.size();
        std::string line = text.substr(i, nl - i);
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (!first_line) out.push_back('\n');
        first_line = false;
        out += norm_ws(line);
        if (nl == text.size()) break;
        i = nl + 1;
    }
    return trim(out);
}

std::optional<std::pair<std::string, std::string>> comment_author(El* block) {
    const std::vector<El*> headers = select_by_class(block, "comment-index-text");
    if (headers.empty()) return std::nullopt;
    El* header = headers[0];
    std::optional<std::string> name;
    for (El* a : select_all(header, "a")) {
        std::string text = own_text(a);
        if (!text.empty()) {
            name = text;
            break;
        }
    }
    if (!name) return std::nullopt;
    std::optional<std::string> date;
    for (El* span : select_all(header, "span")) {
        std::string text = own_text(span);
        if (!text.empty()) {
            date = text;
            break;
        }
    }
    if (!date) return std::nullopt;
    return std::make_pair(*name, *date);
}

std::optional<int64_t> parse_nonnegative_int(const std::string& text) {
    auto n = parse_i64(trim(text));
    if (n && *n >= 0) return n;
    return std::nullopt;
}

std::optional<CommentReaction> comment_reaction(El* form) {
    const auto field = [form](const std::string& name) -> El* {
        return select_first(form, "input[name='" + name + "']");
    };
    const auto flags = [&field](const std::string& name) -> std::optional<bool> {
        El* input = field(name);
        if (input == nullptr) return std::nullopt;
        auto v = attr(input, "value");
        return v.has_value() && *v == "1";
    };
    const auto number = [&field](const std::string& name) -> std::optional<int64_t> {
        El* el = field(name);
        if (el == nullptr) return std::nullopt;
        auto v = attr(el, "value");
        if (!v) return std::nullopt;
        return parse_i64(trim(*v));
    };
    El* foreign = field("foreign_id");
    if (foreign == nullptr) return std::nullopt;
    auto foreign_value = attr(foreign, "value");
    if (!foreign_value) return std::nullopt;
    auto foreign_id = non_blank(*foreign_value);
    if (!foreign_id) return std::nullopt;

    CommentReaction action;
    action.foreign_id = *foreign_id;
    {
        El* pos = field("is_positive");
        if (pos == nullptr) {
            action.is_positive = true;
        } else {
            auto v = attr(pos, "value");
            action.is_positive = !(v.has_value() && *v == "0");
        }
    }
    action.likes_count = number("comment-likes-count").value_or(0);
    action.likes_sum = number("comment-likes-sum").value_or(0);
    action.liked = flags("like-comment-status").value_or(false);
    action.disliked = flags("unlike-comment-status").value_or(false);
    action.liked_options = std::nullopt;
    return action;
}

std::optional<CommentReaction> reaction_in(El* scope) {
    El* form = nullptr;
    for (El* el : descendant_elements(scope)) {
        auto id = attr(el, "id");
        if (id && *id == "comment-like-form-wrapper") {
            form = el;
            break;
        }
    }
    if (form == nullptr) {
        El* input = select_first(scope, "input[name='foreign_id']");
        if (input == nullptr) return std::nullopt;
        for (El* a = parent_el(input); a != nullptr; a = parent_el(a)) {
            if (node_name(a) == "form") {
                form = a;
                break;
            }
        }
        if (form == nullptr) form = scope;
    }
    std::optional<int64_t> thumb;
    for (El* el : select_all(form, "span[style]")) {
        thumb = parse_nonnegative_int(text_of(el));
        if (thumb) break;
    }
    std::optional<int64_t> count;
    for (El* el : select_all(form, "span[id$='-count']")) {
        const std::string digits = digit_string(text_of(el));
        auto n = parse_i64(digits);
        if (n) {
            count = *n;
            break;
        }
    }
    auto action = comment_reaction(form);
    if (!action) return std::nullopt;
    if (thumb) action->likes_count = *thumb;
    else if (count) action->likes_count = *count;
    return action;
}

std::optional<VideoComment> parse_comment_block(El* block) {
    std::optional<std::string> id;
    if (auto v = attr(block, "data-comment-id")) id = non_blank(*v);
    if (!id) {
        for (El* el : select_all(block, "div[id^='reply-section-wrapper-']")) {
            auto raw_id = attr_raw(el, "id");
            if (!raw_id) continue;
            const std::string prefix = "reply-section-wrapper-";
            if (raw_id->compare(0, prefix.size(), prefix) != 0) continue;
            if (auto v = non_blank(raw_id->substr(prefix.size()))) {
                id = v;
                break;
            }
        }
    }
    auto action = reaction_in(block);
    std::string username;
    std::string date;
    if (auto author = comment_author(block)) {
        username = author->first;
        date = author->second;
    } else {
        const std::vector<El*> headers = select_by_class(block, "comment-index-text");
        if (!headers.empty()) username = text_of(headers[0]);
    }
    const std::vector<El*> headers = select_by_class(block, "comment-index-text");
    std::string content;
    if (headers.size() > 1) content = comment_text(headers[1]);
    if (content.empty()) return std::nullopt;

    std::optional<std::string> reply_target_id;
    if (action) reply_target_id = action->foreign_id;
    else reply_target_id = id;
    if (!id && action) id = action->foreign_id;

    std::string avatar_url;
    if (El* img = select_first(block, "img")) {
        if (auto ds = attr(img, "data-src"); ds && !ds->empty()) avatar_url = *ds;
        else if (auto src = attr(img, "src")) avatar_url = *src;
    }
    std::optional<int64_t> reply_count;
    for (El* header : select_all(block, "div.load-replies-btn")) {
        const std::string text = text_of(header);
        if (text.find("回覆") != std::string::npos || text.find("回复") != std::string::npos) {
            const std::string digits = digit_string(text);
            auto count_value = parse_i64(digits);
            if (count_value) {
                reply_count = *count_value;
                break;
            }
        }
    }
    const bool has_more_replies = select_first(block, "div.load-replies-btn div[class^='load-replies-btn']") != nullptr;

    VideoComment comment;
    comment.key = id ? *id : (username + "|" + date + "|" + content);
    comment.id = id;
    comment.reply_target_id = reply_target_id;
    comment.avatar_url = std::move(avatar_url);
    comment.username = std::move(username);
    comment.date = std::move(date);
    comment.content = std::move(content);
    comment.is_reply = false;
    {
        int64_t count_value = reply_count.value_or(0);
        if (count_value < 0) count_value = 0;
        if (count_value > static_cast<int64_t>(std::numeric_limits<uint32_t>::max())) {
            count_value = static_cast<int64_t>(std::numeric_limits<uint32_t>::max());
        }
        comment.reply_count = static_cast<uint32_t>(count_value);
    }
    comment.has_more_replies = has_more_replies;
    comment.action = action;
    comment.replies = std::nullopt;
    return comment;
}

std::vector<VideoComment> parse_comment_blocks(const std::string& html) {
    Document doc(html);
    const std::vector<El*> blocks = select_by_class(doc.root(), "comment-item-block");
    if (!blocks.empty()) {
        std::vector<VideoComment> comments;
        for (El* block : blocks) {
            auto comment = parse_comment_block(block);
            if (!comment) throw AppError::parse("评论缺少可识别的用户或正文，请稍后重试。");
            comments.push_back(std::move(*comment));
        }
        return comments;
    }
    El* body = select_first(doc.root(), "body");
    if (body == nullptr) body = doc.root();
    El* start = select_first(body, "#comment-start");
    if (start == nullptr) return {};

    const std::vector<El*> group_nodes = child_elements(start);
    std::vector<VideoComment> comments;
    for (size_t g = 0; g < group_nodes.size(); g += 4) {
        const size_t group_end = std::min(group_nodes.size(), g + 4);
        std::string fragment;
        for (size_t i = g; i < group_end; ++i) fragment += html_of(group_nodes[i]);
        const std::string wrapped = "<div class=\"comment-item-block\">" + fragment + "</div>";
        Document wrapped_doc(wrapped);
        const std::vector<El*> wrapped_blocks = select_by_class(wrapped_doc.root(), "comment-item-block");
        if (wrapped_blocks.empty()) continue;
        auto comment = parse_comment_block(wrapped_blocks[0]);
        if (!comment) continue;
        // legacy_comment_id(group)
        std::optional<std::string> legacy_id;
        if (auto raw_id = attr(group_nodes[g], "id")) {
            const std::string prefix = "comment-";
            if (raw_id->compare(0, prefix.size(), prefix) == 0) legacy_id = non_blank(raw_id->substr(prefix.size()));
        }
        if (!legacy_id) {
            for (size_t i = g; i < group_end; ++i) {
                if (auto v = attr(group_nodes[i], "data-comment-id")) {
                    legacy_id = non_blank(*v);
                    if (legacy_id) break;
                }
            }
        }
        if (!legacy_id) {
            for (size_t i = g; i < group_end; ++i) {
                if (auto v = attr(group_nodes[i], "id")) {
                    if (!v->empty() && digit_string(*v) == *v) {
                        legacy_id = *v;
                        break;
                    }
                }
            }
        }
        if (legacy_id) {
            comment->key = *legacy_id;
            comment->id = *legacy_id;
        }
        comments.push_back(std::move(*comment));
    }
    return comments;
}

std::optional<std::string> collect_comment_html(const json& value) {
    if (!value.is_array()) return std::nullopt;
    std::vector<std::string> fragments;
    static const char* const fields[] = {"comment_xss_clean", "comment", "comment_html", "html"};
    for (const auto& row : value) {
        if (!row.is_object()) continue;
        const json* picked = nullptr;
        for (const char* key : fields) {
            auto it = row.find(key);
            if (it != row.end()) {
                picked = &*it;
                break;
            }
        }
        if (picked == nullptr) continue;
        std::string html = picked->is_string() ? picked->get<std::string>() : std::string();
        if (!html.empty()) fragments.push_back(std::move(html));
    }
    if (fragments.empty()) return std::nullopt;
    std::string out;
    for (size_t i = 0; i < fragments.size(); ++i) {
        if (i > 0) out.push_back('\n');
        out += fragments[i];
    }
    return out;
}

const json* json_field(const json& payload, const char* key) {
    if (!payload.is_object()) return nullptr;
    auto it = payload.find(key);
    if (it == payload.end()) return nullptr;
    return &*it;
}

std::optional<uint64_t> json_u64(const json& value) {
    if (value.is_number_unsigned()) return value.get<uint64_t>();
    if (value.is_number_integer()) {
        const int64_t n = value.get<int64_t>();
        if (n >= 0) return static_cast<uint64_t>(n);
    }
    return std::nullopt;
}

std::optional<uint32_t> json_u32(const json* value) {
    if (value == nullptr) return std::nullopt;
    auto n = json_u64(*value);
    if (!n || *n > std::numeric_limits<uint32_t>::max()) return std::nullopt;
    return static_cast<uint32_t>(*n);
}

std::optional<std::string> json_trimmed_string(const json* value) {
    if (value == nullptr || !value->is_string()) return std::nullopt;
    return non_blank(value->get<std::string>());
}

El* body_or_root(Document& doc) {
    El* body = select_first(doc.root(), "body");
    return body != nullptr ? body : doc.root();
}

}  // namespace

std::string comment_code(const std::string& raw) {
    const std::string trimmed = trim(raw);
    if (trimmed.empty()) throw AppError::invalid("无法识别该影片的评论地址。");
    for (char c : trimmed) {
        if (c < '0' || c > '9') throw AppError::invalid("无法识别该影片的评论地址。");
    }
    return trimmed;
}

CommentPage parse_comment_page(const std::string& body) {
    json payload = json::parse(body, nullptr, false);
    if (payload.is_discarded()) throw AppError::parse("评论服务返回了无法识别的数据，请稍后重试。");

    std::optional<std::string> fragment;
    {
        const json* first = nullptr;
        if (auto v = json_field(payload, "items_html")) first = v;
        else if (auto v = json_field(payload, "comments")) first = v;
        if (first != nullptr && first->is_string()) fragment = first->get<std::string>();
    }
    if (!fragment) {
        if (const json* items = json_field(payload, "items_html")) fragment = collect_comment_html(*items);
        if (!fragment) {
            if (const json* comment = json_field(payload, "comment")) fragment = collect_comment_html(*comment);
        }
    }
    std::optional<bool> has_more_payload;
    if (auto v = json_field(payload, "has_more"); v && v->is_boolean()) has_more_payload = v->get<bool>();
    else if (auto v2 = json_field(payload, "hasMore"); v2 && v2->is_boolean()) has_more_payload = v2->get<bool>();
    std::optional<uint32_t> next_offset_payload;
    if (auto v = json_field(payload, "next_offset"); v) next_offset_payload = json_u32(v);
    if (!next_offset_payload) {
        if (auto v = json_field(payload, "nextOffset"); v) next_offset_payload = json_u32(v);
    }

    std::optional<Document> doc;
    if (fragment) doc.emplace(*fragment);
    El* root = nullptr;
    if (doc) root = body_or_root(*doc);

    std::optional<std::string> csrf_token;
    if (root != nullptr) {
        if (El* e = select_first(root, "input[name='_token']")) {
            if (auto v = attr(e, "value")) csrf_token = non_blank(*v);
        }
    }
    if (!csrf_token) csrf_token = json_trimmed_string(json_field(payload, "csrf_token"));
    std::optional<std::string> user_id;
    if (root != nullptr) {
        if (El* e = select_first(root, "input[name='comment-user-id']")) {
            if (auto v = attr(e, "value")) user_id = non_blank(*v);
        }
    }
    if (!user_id) user_id = json_trimmed_string(json_field(payload, "user_id"));

    El* sentinel = root != nullptr ? select_first(root, "#comment-scroll-sentinel") : nullptr;
    auto has_more_attr = [&sentinel]() -> std::optional<bool> {
        if (sentinel == nullptr) return std::nullopt;
        auto v = attr(sentinel, "data-has-more");
        if (!v) return std::nullopt;
        return *v == "1";
    };
    bool has_more = has_more_payload ? *has_more_payload : has_more_attr().value_or(false);
    std::optional<uint32_t> next_offset = next_offset_payload;
    if (!next_offset) {
        if (sentinel != nullptr) {
            if (auto v = attr(sentinel, "data-next-offset")) next_offset = parse_u32(*v);
        }
    }
    std::vector<VideoComment> items;
    if (fragment) items = parse_comment_blocks(*fragment);
    if (items.empty() && fragment &&
        (fragment->find("comment-item-block") != std::string::npos ||
         fragment->find("comment-index-text") != std::string::npos ||
         fragment->find("comment-like-form-wrapper") != std::string::npos)) {
        throw AppError::parse("评论缺少可识别的用户、正文或操作栏，请稍后重试。");
    }
    if (!fragment) {
        bool is_empty = false;
        if (auto v = json_field(payload, "is_empty"); v && v->is_boolean()) is_empty = v->get<bool>();
        bool has_paging_keys = false;
        if (payload.is_object()) {
            for (const char* key : {"has_more", "next_offset", "comment_count"}) {
                if (payload.contains(key)) {
                    has_paging_keys = true;
                    break;
                }
            }
        }
        if (!is_empty && !has_paging_keys) throw AppError::parse("评论数据结构已变化，请稍后重试。");
    }
    if (has_more && !next_offset) throw AppError::parse("无法识别下一页评论的位置，请刷新后重试。");

    std::optional<uint32_t> total_count;
    if (auto v = json_field(payload, "comment_count")) total_count = json_u32(v);

    CommentPage page;
    page.items = std::move(items);
    page.csrf_token = std::move(csrf_token);
    page.user_id = std::move(user_id);
    page.has_more = has_more;
    page.next_offset = next_offset;
    page.total_count = total_count;
    return page;
}

std::vector<VideoComment> parse_comment_replies(const std::string& body) {
    json payload = json::parse(body, nullptr, false);
    if (payload.is_discarded()) throw AppError::parse("回复数据结构已变化，请稍后重试。");

    std::optional<std::string> fragment;
    {
        if (const json* replies = json_field(payload, "replies"); replies && replies->is_array() && replies->empty()) {
            fragment = std::string();
        }
    }
    if (!fragment) {
        const json* first = nullptr;
        if (auto v = json_field(payload, "replies")) first = v;
        else if (auto v = json_field(payload, "items_html")) first = v;
        else if (auto v = json_field(payload, "single_video_comment")) first = v;
        fragment = comment_collection(first);
        if (!fragment) {
            if (const json* replies = json_field(payload, "replies")) fragment = collect_comment_html(*replies);
        }
    }
    if (!fragment) throw AppError::parse("回复数据结构已变化，请稍后重试。");
    std::string html = *fragment;
    const std::string trimmed_start = trim_start(html);
    if (!trimmed_start.empty() && trimmed_start[0] == '<') {
        html = trimmed_start;
    } else {
        html = "<div>" + html + "</div>";
    }
    if (trim(html).empty()) html = "<div></div>";

    Document doc(html);
    El* root = body_or_root(doc);

    // 2026-12 改版后，每条回复是一个独立的 <div data-reply-id="…"> 节点，
    // 作者、正文和点赞表单都在这个节点内。
    const std::vector<El*> wrapped_replies = select_all(root, "div[data-reply-id]");
    const std::optional<std::string> thread_id = json_trimmed_string(json_field(payload, "comment_id"));
    std::vector<VideoComment> replies;
    for (size_t i = 0; i < wrapped_replies.size(); ++i) {
        El* node = wrapped_replies[i];
        const auto author = comment_author(node);
        if (!author) throw AppError::parse("回复缺少用户或日期信息。");
        const std::vector<El*> headers = select_by_class(node, "comment-index-text");
        if (headers.size() < 2) throw AppError::parse("回复缺少内容。");
        std::string content = comment_text(headers[1]);

        std::optional<std::string> explicit_id;
        if (auto v = attr(node, "data-reply-id")) explicit_id = non_blank(*v);
        auto action = reaction_in(node);

        // 回复按钮的 data-comment-id 是所属顶层评论的 id；点赞表单的
        // foreign_id 才是这条回复自身的 id，二者不能混用。
        std::optional<std::string> reply_target_id = thread_id;
        if (!reply_target_id) {
            if (El* button = select_first(node, "span.comment-reply-btn")) {
                if (auto v = attr(button, "data-comment-id")) reply_target_id = non_blank(*v);
            }
        }
        if (!reply_target_id) reply_target_id = explicit_id;

        std::optional<std::string> id = explicit_id;
        if (!id && action) id = non_blank(action->foreign_id);
        std::string key;
        if (id) key = *id;
        else if (action) key = "action-" + action->foreign_id;
        else key = "reply-" + std::to_string(i);

        std::string avatar_url;
        if (El* img = select_first(node, "img")) {
            if (auto ds = attr(img, "data-src"); ds && !ds->empty()) avatar_url = *ds;
            else if (auto src = attr(img, "src")) avatar_url = *src;
        }

        VideoComment comment;
        comment.key = std::move(key);
        comment.id = std::move(id);
        comment.reply_target_id = std::move(reply_target_id);
        comment.avatar_url = std::move(avatar_url);
        comment.username = author->first;
        comment.date = author->second;
        comment.content = std::move(content);
        comment.is_reply = true;
        comment.reply_count = 0;
        comment.has_more_replies = false;
        comment.action = action;
        comment.replies = std::nullopt;
        replies.push_back(std::move(comment));
    }
    if (replies.empty() &&
        (html.find("comment-index-text") != std::string::npos || html.find("data-reply-id") != std::string::npos ||
         html.find("reply-start") != std::string::npos || html.find("input[name='foreign_id']") != std::string::npos)) {
        throw AppError::parse("回复数据结构已变化，请稍后重试。");
    }
    return replies;
}

std::optional<std::string> extract_api_error(const std::string& body) {
    const std::string trimmed = trim_start(body);
    if (trimmed.empty()) return extract_error_message(body);
    if (trimmed[0] != '{' && trimmed[0] != '[') return extract_error_message(body);
    json payload = json::parse(trimmed, nullptr, false);
    if (payload.is_discarded()) return std::nullopt;
    for (const char* key : {"message", "error"}) {
        if (auto msg = json_trimmed_string(json_field(payload, key))) return msg;
    }
    if (const json* errors = json_field(payload, "errors"); errors && errors->is_object()) {
        for (auto it = errors->begin(); it != errors->end(); ++it) {
            const json& list = it.value();
            if (!list.is_array() || list.empty()) continue;
            if (auto msg = json_trimmed_string(&list[0])) return msg;
        }
    }
    return std::nullopt;
}

CommentPosted parse_posted_comment(const std::string& body, bool is_reply) {
    CommentPosted posted;
    json payload = json::parse(body, nullptr, false);
    if (payload.is_discarded()) return posted;
    if (auto v = json_field(payload, "comment_count")) posted.comment_count = json_u32(v);
    for (const char* key : {"comment_id", "reply_comment_id", "parent_id"}) {
        const json* v = json_field(payload, key);
        if (v == nullptr) continue;
        if (auto n = json_u64(*v)) {
            posted.parent_id = std::to_string(*n);
            break;
        }
        if (v->is_string()) {
            if (auto id = non_blank(v->get<std::string>())) {
                posted.parent_id = id;
                break;
            }
        }
    }
    const std::string single = comment_collection(json_field(payload, "single_video_comment")).value_or("");
    Document doc(single);
    El* root = body_or_root(doc);
    {
        std::optional<std::string> csrf;
        if (El* e = select_first(root, "input[name='_token']")) {
            if (auto value = attr(e, "value")) csrf = non_blank(*value);
        }
        if (!csrf) {
            const json* first = nullptr;
            if (auto v = json_field(payload, "csrf_token")) first = v;
            else if (auto v = json_field(payload, "csrfToken")) first = v;
            csrf = json_trimmed_string(first);
        }
        posted.csrf_token = csrf;
    }
    {
        std::optional<std::string> user;
        if (El* e = select_first(root, "input[name='comment-user-id']")) {
            if (auto value = attr(e, "value")) user = non_blank(*value);
        }
        if (!user) user = json_trimmed_string(json_field(payload, "user_id"));
        posted.user_id = user;
    }
    std::optional<VideoComment> cards_comment;
    {
        const json* first = nullptr;
        if (auto v = json_field(payload, "comments")) first = v;
        else if (auto v = json_field(payload, "items_html")) first = v;
        std::optional<std::string> cards_html;
        if (first != nullptr) {
            if (first->is_string()) cards_html = first->get<std::string>();
            else cards_html = collect_comment_html(*first);
        }
        if (cards_html && cards_html->find("comment-item-block") != std::string::npos) {
            try {
                auto all = parse_comment_blocks(*cards_html);
                if (!all.empty()) cards_comment = std::move(all[0]);
            } catch (const AppError&) {
                // ignored: fall through to alternate strategy
            }
        }
    }
    if (is_reply) {
        posted.comment = cards_comment;
        if (!posted.comment) {
            try {
                auto all = parse_comment_replies(body);
                if (!all.empty()) posted.comment = std::move(all[0]);
            } catch (const AppError&) {
            }
        }
    } else {
        posted.comment = cards_comment;
        if (!posted.comment) {
            try {
                auto all = parse_comment_blocks(single);
                if (!all.empty()) posted.comment = std::move(all[0]);
            } catch (const AppError&) {
            }
        }
    }
    posted.message = extract_api_error(body);
    return posted;
}

CommentReaction next_reaction(const CommentReaction& action, bool is_positive) {
    CommentReaction next = action;
    // is_positive is the rating the user just clicked, not the previous state.
    // liked/disliked are the actual state, and the server allows switching sides.
    next.is_positive = is_positive;
    if (is_positive) {
        if (next.liked) {
            next.liked = false;
            next.likes_count = std::max<int64_t>(next.likes_count - 1, 0);
            next.likes_sum -= 1;
        } else if (next.disliked) {
            next.liked = true;
            next.disliked = false;
            next.likes_sum += 2;
        } else {
            next.liked = true;
            next.likes_count += 1;
            next.likes_sum += 1;
        }
    } else if (next.disliked) {
        next.disliked = false;
        next.likes_count = std::max<int64_t>(next.likes_count - 1, 0);
        next.likes_sum += 1;
    } else if (next.liked) {
        next.disliked = true;
        next.liked = false;
        next.likes_sum -= 2;
    } else {
        next.disliked = true;
        next.likes_count += 1;
        next.likes_sum -= 1;
    }
    return next;
}

// ---------------------------------------------------------------------------------------------
// Notifications (Han1meViewer NotificationParser.kt)
// ---------------------------------------------------------------------------------------------

namespace {

// The Android parser reads raw query values (no percent-decoding), takes the last match and
// only accepts an absolute /watch URL.
std::string notification_query_param(const std::string& href, const std::string& key) {
    const size_t q = href.find('?');
    if (q == std::string::npos) return {};
    size_t end = href.find('#', q + 1);
    if (end == std::string::npos) end = href.size();
    const std::string qs = href.substr(q + 1, end - q - 1);
    std::string result;
    size_t start = 0;
    while (start <= qs.size()) {
        const size_t amp = qs.find('&', start);
        const std::string pair = qs.substr(start, amp == std::string::npos ? std::string::npos : amp - start);
        const size_t eq = pair.find('=');
        if (eq != std::string::npos && pair.substr(0, eq) == key) {
            result = pair.substr(eq + 1);
        }
        if (amp == std::string::npos) break;
        start = amp + 1;
    }
    return result;
}

std::optional<NotificationTarget> parse_notification_target(const std::string& href) {
    if (href.empty()) return std::nullopt;
    if (lower_ascii(href).find("/watch") == std::string::npos) return std::nullopt;
    const std::string video = notification_query_param(href, "v");
    if (video.empty()) return std::nullopt;
    NotificationTarget target;
    target.video_code = video;
    const std::string comment_id = notification_query_param(href, "comment");
    if (!comment_id.empty()) target.comment_id = comment_id;
    const std::string reply_id = notification_query_param(href, "reply");
    if (!reply_id.empty()) target.reply_id = reply_id;
    return target;
}

NotificationType notification_type_from_message(const std::string& message) {
    const std::string msg = lower_ascii(message);
    static const char* kReplyHints[] = {"留言", "回复", "回覆", "replied", "reply"};
    for (const char* hint : kReplyHints) {
        if (msg.find(lower_ascii(hint)) != std::string::npos) return NotificationType::Reply;
    }
    static const char* kLikeHints[] = {"讚好", "赞好", "喜欢", "喜歡", "liked", "like"};
    for (const char* hint : kLikeHints) {
        if (msg.find(lower_ascii(hint)) != std::string::npos) return NotificationType::Like;
    }
    return NotificationType::Other;
}

std::optional<HanimeNotification> parse_notification_item(El* row, const std::string& base) {
    if (row == nullptr) return std::nullopt;
    std::string id = attr(row, "data-notif-id").value_or(std::string());
    if (id.empty()) return std::nullopt;

    HanimeNotification item;
    item.id = id;
    item.is_unread = has_class(row, "is-unread");
    item.kind = attr(row, "data-notif-kind").value_or(std::string());

    if (El* actor = select_first(row, ".notif-page-actor, .notif-item-actor")) {
        item.actor = text_of(actor);
    }
    if (El* message = select_first(row, ".notif-page-message, .notif-item-message")) {
        item.message = text_of(message);
    }
    if (El* time = select_first(row, ".notif-page-meta, .notif-item-time")) {
        item.time = text_of(time);
    }
    if (El* avatar = select_first(row, ".notif-page-avatar img, .notif-item-avatar img")) {
        std::string url = abs_attr(avatar, "src", base);
        if (!url.empty()) item.avatar_url = std::move(url);
    }
    if (El* thumb = select_first(row, ".notif-page-thumb img, .notif-item-thumb img")) {
        std::string url = abs_attr(thumb, "src", base);
        if (!url.empty()) item.thumbnail_url = std::move(url);
    }
    if (auto href = attr(row, "href")) {
        if (!href->empty()) {
            item.raw_href = *href;
            item.target = parse_notification_target(*href);
        }
    }
    item.type = notification_type_from_message(item.message);
    return item;
}

}  // namespace

NotificationPage parse_notifications(const std::string& html, const std::string& base,
                                     uint32_t requested_page) {
    Document doc(html);
    El* root = doc.root();
    const std::vector<El*> rows = select_all(root, "a.notif-page-item");
    if (rows.empty() && select_first(root, "div.notif-page-list") == nullptr &&
        select_first(root, "div.notif-page-empty") == nullptr) {
        throw AppError::parse("无法解析通知列表。");
    }

    NotificationPage page;
    page.current_page = std::max<uint32_t>(1, requested_page);
    uint32_t max_page = page.current_page;
    for (El* link : select_all(root, "a.page-link")) {
        auto href = attr(link, "href");
        if (!href) continue;
        auto raw = url_query_param(*href, "page");
        if (!raw) continue;
        if (auto parsed = parse_u32(trim(*raw))) max_page = std::max(max_page, *parsed);
    }
    page.total_pages = max_page;
    for (El* row : rows) {
        if (auto item = parse_notification_item(row, base)) page.items.push_back(std::move(*item));
    }
    page.has_more = page.current_page < page.total_pages;
    return page;
}

NotificationDropdown parse_notification_dropdown(const std::string& body, const std::string& base) {
    json payload = json::parse(body, nullptr, false);
    if (payload.is_discarded() || !payload.is_object()) {
        throw AppError::parse("无法解析通知摘要。");
    }
    NotificationDropdown dropdown;
    if (auto it = payload.find("unread_count"); it != payload.end()) {
        if (it->is_number_unsigned()) {
            dropdown.reported_unread_count = static_cast<int>(std::min<uint64_t>(it->get<uint64_t>(), 2147483647ull));
        } else if (it->is_number_integer()) {
            const auto value = it->get<int64_t>();
            dropdown.reported_unread_count = static_cast<int>(std::clamp<int64_t>(value, 0, 2147483647));
        } else if (it->is_string()) {
            // "asIntOrNull" in the Android code also accepts numeric strings.
            try {
                dropdown.reported_unread_count = std::stoi(trim(it->get<std::string>()));
            } catch (...) {
            }
        }
    }
    if (auto it = payload.find("csrf_token"); it != payload.end() && it->is_string()) {
        std::string token = trim(it->get<std::string>());
        if (!token.empty()) dropdown.csrf_token = std::move(token);
    }
    if (auto it = payload.find("html"); it != payload.end() && it->is_string()) {
        const std::string html = it->get<std::string>();
        if (!html.empty()) {
            Document doc(html);
            for (El* row : select_all(doc.root(), "a.notif-dropdown-item")) {
                if (auto item = parse_notification_item(row, base)) {
                    dropdown.items.push_back(std::move(*item));
                }
            }
        }
    }
    return dropdown;
}

}  // namespace hanime::parser
