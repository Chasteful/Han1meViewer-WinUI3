#pragma once
// Manual cookie import parsing for the native login dialog.
//
// Accepted inputs:
//  * The raw Cookie request-header value copied from browser developer tools, e.g.
//    "name=value; name2=value2". An optional leading "Cookie:" is ignored, and line breaks
//    also separate entries (useful for pasted Set-Cookie-style lists).
//  * JSON exported by the Cookie-Editor / EditThisCookie browser extensions, or any
//    Chrome cookies-API-style array of {name, value, domain, path, secure, httpOnly,
//    expirationDate} objects. Also accepted: the array wrapped in {"cookies": [...]}, a
//    single cookie object, or a flat {"name": "value", ...} map.
//
// Parsing is pure and never touches the network. Returned values are secrets: callers must
// not log them. Invalid entries are skipped; cookies for other domains are kept on the
// CookieInput and filtered later by CookieJar::import_cookie_input() for the site host.
#include "hanime/Service.h"

#include <string_view>
#include <vector>

namespace hanime {

// Returns an empty vector when nothing usable was found. Raw entries get the default
// path "/", secure=true, session expiry; JSON objects keep their domain/path/secure/
// httpOnly/expirationDate when present (expiry is Unix seconds; 0 means session).
std::vector<CookieInput> parse_cookie_import(std::string_view text);

}  // namespace hanime
