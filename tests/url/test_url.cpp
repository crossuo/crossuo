// SPDX-License-Identifier: AGPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 CrossUO Team

// url safety tests: every string that can reach the OS url handler must pass
// through IsSafeWebUrl / WebLinkFromInput (see src/UrlSafety.h). The hostile
// cases mirror the 0xA5 Open URL advisory PoCs: shell command injection via
// the old system() opener, and non-web schemes (file://) hiding a web scheme
// inside their query string.

#include <cstdio>

#include "UrlSafety.h"

static int g_failures = 0;

static void check(const char *name, bool ok, const astr_t &url)
{
    if (!ok)
    {
        g_failures++;
        printf("FAIL: %s: %s\n", name, url.c_str());
    }
}

static void expect_open(const astr_t &url)
{
    check("IsSafeWebUrl accepts", IsSafeWebUrl(url), url);
    const auto link = WebLinkFromInput(url);
    check("WebLinkFromInput keeps", !link.empty() && IsSafeWebUrl(link), url);
}

static void expect_refused(const astr_t &url)
{
    check("IsSafeWebUrl refuses", !IsSafeWebUrl(url), url);
    const auto link = WebLinkFromInput(url);
    check("WebLinkFromInput refuses", link.empty() || !IsSafeWebUrl(link), url);
}

int main()
{
    // plain web links, with query strings and an uppercase scheme
    expect_open("https://example.invalid/ok?a=1&b=2");
    expect_open("https://example.invalid/;plain;path");
    expect_open("HTTP://EXAMPLE.COM/x");
    expect_open("https://crossuo.com/book/scripting/scripting.html");

    // the advisory PoCs: shell command injection, notepad launch, WebDAV
    expect_refused("https://example.invalid/; : > /tmp/crossuo-url-poc-12345");
    expect_refused("file:///C:/Windows/System32/notepad.exe?https://example.invalid/");
    expect_refused("file://HOST@PORT/DavWWWRoot/test.cmd?https://example.invalid/");

    // other schemes that must never reach the OS handler
    expect_refused("ftp://example.invalid/pub");
    expect_refused("crossuo://host/path/config.cfg");
    expect_refused("javascript:alert(1)");
    expect_refused("steam://close/keyboard");

    // web scheme only anywhere-but-the-start is not a web link
    expect_refused("note://x?https://example.invalid/");

    // whitespace and control characters cannot smuggle shell syntax past the
    // argument-passing opener
    expect_refused("https://example.invalid/x;rm -rf ~");
    expect_refused("https://example.invalid/x\n/etc/passwd");
    expect_refused("https://example.invalid/x\ty");

    // degenerate inputs
    check("empty input refuses", WebLinkFromInput("").empty(), "");
    expect_refused("https:/");
    expect_refused("httpss://example.invalid/");

    // schemeless links normalize to http://
    const auto link = WebLinkFromInput("www.example.invalid/path");
    check("schemeless normalizes", link == "http://www.example.invalid/path", link);
    check("schemeless opens", IsSafeWebUrl(link), link);

    if (g_failures != 0)
    {
        printf("url tests: %d failure(s)\n", g_failures);
        return 1;
    }
    printf("url tests: all passed\n");
    return 0;
}
