// SPDX-License-Identifier: AGPL-3.0-or-later
// SPDX-FileCopyrightText: 2020 Danny Angelo Carminati Grein

#pragma once

#include <stdint.h>
#include <common/str.h> // astr_t

namespace xuol {

// a snapshot of a shard entry, enough to build a launch profile from it;
// the pointers refer to the loaded shard list and stay valid until the
// next load_shards()
struct shard_data
{
    const char *name;
    const char *loginserver;
    const char *language; // default client locale to use ("" = client default)
    const char *report_language; // language code reported to the server ("" = none)
    const char *seed_override;   // "<0xaa> <0xbb> <0xcc> <0xdd>" login seed ("" = none)
    const char *system_check_override; // 0x03 payload bytes ("" = none)
    bool assistant; // Assistant=no forbids the client assistant on this shard
                    // (default yes: absent key from the shard ini = yes)
    const char *clienttype;
    const char *clientversion;
    const char *protocolversion; // network protocol version to force ("" = none)
    bool crypt;
    bool autoacct;      // shard creates the account on first login
                        // (default true: absent = yes)
    const char *web;    // website
    const char *account_page; // account registration/management page
    const char *video;  // video/trailer url ("" = none)
    astr_t other;       // plain community url ("" = none); a discord
                        // link is detected from the url itself
                        // (contains discord.gg/ or discord.com/)
    astr_t community;   // forum/community page url ("" = none)
    const char *product_url; // plain data product url ("" = manual install,
                             // the client falls back to its default)
    const char *login_theme; // login screen theme url/path ("" = built-in)
    const char *install_mode; // "install" = direct full download ("" = streaming)
};

// true when the url looks like a discord community link
bool url_is_discord(const astr_t &url);

bool shard_getter(void *data, int idx, const char **out_text);
void load_shards();
// override the shard list source with a local file (no network fetch); must
// be set before load_shards(), an unreadable path falls back to the online
// list
void xuol_set_shards_cfg(const astr_t &path);
int shard_count();
int shard_index_by_loginserver(const char *login_server);
shard_data shard_by_id(int id);

} // namespace xuol
