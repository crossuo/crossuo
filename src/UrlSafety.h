// SPDX-License-Identifier: AGPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 CrossUO Team

// shared web-link validation: every path that hands a string to the OS url
// handler must go through these helpers, so no file:/custom scheme or shell
// metacharacter can reach the platform opener

#ifndef URL_SAFETY_H
#define URL_SAFETY_H

#include <cctype>
#include <string>

using astr_t = std::string;

// IsSafeWebUrl accepts only a plain http(s) link: the scheme must be http(s)
// at the very start and the string must carry no whitespace or control
// character, so nothing can hide behind a query string
inline bool IsSafeWebUrl(const astr_t &url)
{
    // self-contained lowercase: keeps the header dependency-free
    astr_t lo = url;
    for (auto &c : lo)
    {
        c = (char)tolower((unsigned char)c);
    }
    if (lo.rfind("http://", 0) != 0 && lo.rfind("https://", 0) != 0)
    {
        return false;
    }
    for (const char c : url)
    {
        if ((unsigned char)c < 0x21 || (unsigned char)c == 0x7f)
        {
            return false;
        }
    }
    return true;
}

// WebLinkFromInput normalizes a user-facing link for opening: the scheme is
// whatever precedes the first ':' that comes before any '/', '?' or '#'; a
// non-web scheme is refused (empty return), a schemeless link becomes http://
inline astr_t WebLinkFromInput(const astr_t &url)
{
    if (url.empty())
    {
        return {};
    }
    const auto colon = url.find(':');
    const auto delim = url.find_first_of("/?#");
    const bool hasScheme =
        colon != astr_t::npos && colon != 0u && (delim == astr_t::npos || colon < delim);
    if (hasScheme)
    {
        auto scheme = url.substr(0, colon);
        for (auto &c : scheme)
        {
            c = (char)tolower((unsigned char)c);
        }
        if (scheme != "http" && scheme != "https")
        {
            return {};
        }
        return url;
    }
    return "http://" + url;
}

#endif // URL_SAFETY_H
