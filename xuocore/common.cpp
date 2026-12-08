// SPDX-License-Identifier: AGPL-3.0-or-later
// SPDX-FileCopyrightText: 2020 Danny Angelo Carminati Grein

#define CHECKSUM_IMPLEMENTATION
#include <common/checksum.h>

#define FS_IMPLEMENTATION
#include <common/fs.h>

#define LOOKUP3_IMPLEMENTATION
#include <external/lookup3.h>

bool valid_url(const astr_t &url)
{
    return url.rfind("http://", 0) == 0 || url.rfind("https://", 0) == 0;
}

#if defined(XUO_WINDOWS)
#include <windows.h>
#include <shellapi.h>

void open_url(const astr_t &url)
{
    // only http(s) links reach the OS url handler
    if (valid_url(url))
    {
        ShellExecuteA(0, "Open", url.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
    }
}
#else
#include <cerrno>
#include <sys/wait.h>
#include <unistd.h>

void open_url(const astr_t &url)
{
    // the url reaches the OS as one literal argument, never through a shell;
    // only http(s) links are accepted
    if (!valid_url(url))
    {
        return;
    }
#if defined(XUO_OSX)
    const char *const opener = "open";
#else
    const char *const opener = "xdg-open";
#endif
    const pid_t pid = fork();
    if (pid == 0)
    {
        execlp(opener, opener, url.c_str(), (char *)nullptr);
        _exit(127);
    }
    if (pid > 0)
    {
        int status = 0;
        while (waitpid(pid, &status, 0) < 0 && errno == EINTR)
        {
        }
    }
}
#endif
