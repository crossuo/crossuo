// SPDX-License-Identifier: AGPL-3.0-or-later
// SPDX-FileCopyrightText: 2020 Danny Angelo Carminati Grein

#include "white_label.h"
#include <cstdio>
#include <iostream>
#include <time.h>
#if defined(XUO_EMSC)
#include <SDL3/SDL_timer.h>
#include <emscripten.h>
#include <emscripten/websocket.h>

// workers have no alert(); route error dialogs to the log instead of dying
// with an uncaught ReferenceError
// (the EM_JS macro machinery emits file-scope variables without prior
// declarations - clang's -Wmissing-variable-declarations flags that)
#if defined(__clang__)
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wmissing-variable-declarations"
#endif
EM_JS(void, web_install_alert_shim, (), {
    if (typeof globalThis.alert !== 'function')
    {
        globalThis.alert = function (msg) { console.warn('alert:', msg); };
    }
});
#if defined(__clang__)
#pragma clang diagnostic pop
#endif

// web testing harness: the page publishes its 'env.<NAME>=<value>' URL
// parameters so the env-driven harnesses (XUO_AUTO_LOGIN, XUO_FPS_LOG,
// XUO_CHAT_TEST, ...) work from a plain page URL. main() runs on the pthread
// worker; its runtime drops messages it does not know, so the request uses
// the 'callHandler' command it forwards to the page (Module.xuoEnvRequest,
// resources/shell.html) and the page answers through the worker's onmessage
// queue, which the runtime hands to the listener below.
#if defined(__clang__)
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wmissing-variable-declarations"
#endif
EM_JS(int, web_import_env, (), {
    if (typeof self === 'undefined' || !self.postMessage) return 0;
    var n = 0;
    self.addEventListener('message', function (e) {
        var d = e && e.data;
        if (!d || !d.xuoEnv) return;
        for (var k in d.xuoEnv) {
            if (!Object.prototype.hasOwnProperty.call(d.xuoEnv, k)) continue;
            setenv(k, String(d.xuoEnv[k]), 1);
            n++;
        }
        console.log('[web] environment imported from the page: ' + n + ' entries');
    });
    self.postMessage({ cmd: 'callHandler', handler: 'xuoEnvRequest', args: [] });
    return n;
});
#if defined(__clang__)
#pragma clang diagnostic pop
#endif

// Web file topology (PROXY_TO_PTHREAD): every C-level file operation from
// the pthread worker is served by the MAIN browser thread's filesystem
// (emscripten syscall proxying), so the authoritative state - the streamed
// install, crossuo.cfg, logs - lives in the page's MEMFS, not in this
// worker. Persistence (idbfs) is owned by the page too: resources/shell.html
// mounts IndexedDB over /data, restores the persisted mutable state at
// startup and re-persists it on a slow tick (plus a best-effort flush on
// pagehide / visibilitychange(hidden)). fs_path_appdata() resolves to /data
// on the web (common/fs.h), so everything the client generates under
// FilePath() and the assistant config root lands in /data/crossuo and
// persists; the root-level crossuo.cfg / crossuo.log / xuoassist.ini and the
// /screenshots tree are whitelisted separately.
// The streamed install is deliberately NEVER persisted: it is re-fetchable
// (the browser http cache keeps the fetched blobs; boot re-fetches on
// demand - see the install relocation in load_config: it lives in the
// session-local '/install' tree, outside the idbfs whitelist) and
// serializing hundreds of MB of blob store on a ui tick would stall the
// page.
#endif
#include <cstring>
#include <vector>
#include <common/str.h>
#include <common/utils.h> // MACRO_TOSTRING (via MACRO_STRINGIFY)
#include "Config.h"
#include "Platform.h"
#include "ArtReplacer.h"
#include "revision.h"
#include "Globals.h" // g_Ticks
#include "Misc.h" // g_MainThread
#include "CrossUO.h"
#include "GameWindow.h"
#include "LauncherWindow.h"
#if defined(XUO_ASSISTANT)
#include "AssistantWindow.h"
#include "AssetViewer.h" // AssetViewer_Shutdown (frees the viewer's cached textures)
#endif
#if defined(XUO_LAUNCHER_EMBEDDED)
#include "xuol_app.h"
#include "shards.h" // xuol_set_shards_cfg
#endif
#include <external/popts.h>
#include <xuocore/client_info.h>
#include <xuocore/http.h> // http_init (the --shard lookup downloads the list)
#include <xuocore/uodata.h>
#include <xuocore/vfs.h>
#include <common/logging/logging.h>
#include "Managers/ConfigManager.h"
#include "Managers/ConnectionManager.h"
#include "Managers/PacketManager.h"
#include "Network/Packets.h" // CPacketHelpRequest (XUO_AUTO_HELP)
#include "ScreenshotBuilder.h"
#include "Gumps/GumpChat.h" // chat test harness
#include "Managers/GumpManager.h" // chat test harness gump dispatch

// SDL3: must be included in the translation unit that defines main(); it
// relocates main to SDL_main (win32 CRT shim, emscripten, ...)
#include <SDL3/SDL_main.h>

extern bool g_var_DisableRenderGame;
bool g_var_DisableRenderGame = false;

extern po::parser g_cli;
po::parser g_cli;

static bool InitCli(int argc, char *argv[])
{
    g_cli["dump-uop"].type(po::string).description("Dump information about a UOP file");
    g_cli["headless"].description("Headless mode, no window is created");
    g_cli["nocrypt"].description("Disable network cryptography");
    g_cli["help"].abbreviation('h').description("print this help screen").callback([&] {
        std::cout << g_cli << '\n';
    });

    // launcher/account options (the embedded launcher passes these)
    g_cli["host"].abbreviation('s').type(po::string).description("LoginServer address");
    g_cli["port"]
        .abbreviation('p')
        .type(po::u32)
        .description("LoginServer port, defaults to " MACRO_TOSTRING(XUO_DEFAULT_SERVER_PORT))
        .fallback(XUO_DEFAULT_SERVER_PORT);
    g_cli["login"].abbreviation('l').type(po::string).description("Account username/login");
    g_cli["password"]
        .abbreviation('w')
        .type(po::string)
        .description("Account password")
        .fallback("");
    g_cli["savepassword"].type(po::u32).description(
        "Force saving the password in crossuo.cfg (0 to remove, 1 to save)");

    g_cli["autologin"].type(po::u32).description("1 to log in automatically");
    g_cli["character"].type(po::string).description("When using auto login, use this character");
    g_cli["fastlogin"].type(po::u32).description("1 to do a fast login");

    g_cli["shard"].type(po::string).description(
        "shard name: names the per-shard streaming install directory"
        " (overrides the config file; defaults to the built-in shard name"
        " " MACRO_TOSTRING(XUO_DEFAULT_SHARD_NAME) ")");
    g_cli["shards-cfg"].type(po::string).description(
        "Use a local shards.cfg file for the launcher shard list (no network"
        " fetch: implies no GitHub fetch, a fully offline shard list)");
    g_cli["clientversion"].type(po::string).description(
        "client version to emulate (e.g. 1.25.32, 7.0.117.0) - overrides the"
        " config file; drives cryptography, packet layout, client type and"
        " verdata usage");
    g_cli["protocolversion"].type(po::string).description(
        "network protocol version when it differs from the client version");
    g_cli["clienttype"].type(po::string).description(
        "client data type: t2a,re,td,lbr,aos,se,sa,ml,ej (auto from the"
        " client version by default)");
    g_cli["crypt"].type(po::u32).description(
        "force network cryptography (1 = the version-derived cipher,"
        " 0 = plain); mirrors the launcher profile's Crypt option");
    g_cli["language"].type(po::string).description(
        "client locale (.loc) to use, e.g. enu - overrides the config file"
        " (the web shell passes the shard profile's Language)");
    g_cli["reportlanguage"].type(po::string).description(
        "language code reported to the server - overrides the config file"
        " (the web shell passes the shard profile's ReportLanguage)");
    g_cli["seedoverride"].type(po::string).description(
        "replaces the IP-derived login seed, 4 bytes like"
        " '0x00 0x01 0x48 0xaa' (the web shell passes the shard profile's"
        " SeedOverride)");
    g_cli["systemcheckoverride"].type(po::string).description(
        "payload of the client->server 0x03 talk acknowledge, bytes like"
        " '0x03 0xb1' (the web shell passes the shard profile's"
        " SystemCheckOverride)");
    g_cli["packet-dump"]
        .description(
            "hex-dump every network packet (client -> server and"
            " server -> client) to the log, with the account/password block"
            " censored (SAFE_DEBUG_DUMP); also raises the log verbosity the"
            " dump needs");
    g_cli["log-verbose"]
        .description(
            "raise the log verbosity to DEBUG so per-transfer timing lines"
            " (streaming throughput, redirect counts) are written");

    g_cli["indirect-rendering"].description("uses indirect rendering pipeline");
    g_cli["quiet"]
        .abbreviation('q')
        .description("Disable logging (almost) completely")
        .callback([&] { g_LogEnabled = eLogSystem::LogSystemNone; });

    // vars
    g_cli["DisableRenderGame"].description("disable game canvas rendering");

    // streamed install; typed so both --streaming and
    // --streaming=<dir> parse (empty value = the default streaming dir)
    g_cli["streaming"].type(po::string).description(
        "streamed install mode, optional value = install dir");
    g_cli["install"].description(
        "installation mode: fetch every product file directly into the"
        " data path (no streaming, no vfs cache) - a full blocking download"
        " with splash progress; incremental after the first install. This"
        " is the DEFAULT data mode; --streaming opts into streaming"
        " instead. Shards can pin either with InstallMode=install|streaming"
        " (crossuo.cfg / shards.cfg); ignored on the web build");
    g_cli["streaming-offline"].description(
        "streaming: never hit the network, cache only");
    g_cli["streaming-no-update"].description(
        "streaming: skip the update check at boot - the cached product"
        " manifest and the persisted plan are kept as-is (missing assets"
        " still stream from the network; this is not --streaming-offline)");
    g_cli["streaming-no-sweep"].description(
        "streaming: disable the continuous background download of the"
        " on-demand tiers (T2/T3) - assets fetch only when the game uses"
        " them (on demand) or an update wave touched them");
    g_cli["streaming-no-bundle"].description(
        "streaming: disable request bundling - every whole-blob fetch is"
        " its own GET (diagnostic escape hatch for the bundle transport)");
    g_cli["streaming-product"].type(po::string).description(
        "streaming: product manifest url or file (the official patch"
        " server by default) - an aops patch server root like"
        " https://uniteuo.com/fc works too");
    g_cli["streaming-trap"].type(po::string).description(
        "streaming: set to 'off' to disable hole traps - reads of undownloaded"
        " data return zeros (escape hatch)");
    g_cli["streaming-workers"].type(po::u32).description(
        "streaming: download workers (default cpu-1, max 8)");
    g_cli["streaming-record"].type(po::string).description(
        "streaming: record asset accesses to <file.csv>");
    g_cli["streaming-record-scenario"].type(po::string).description(
        "streaming recorder scenario name");
    g_cli["streaming-backend"].type(po::string).description(
        "streaming: 'arena' for the memory granule store (web groundwork)");
    g_cli["streaming-subset"].type(po::string).description(
        "streaming: 'web' plans the web product subset (drops the large"
        " legacy files)");

    g_cli["login-theme"].type(po::string).description(
        "data-driven main login screen: a local theme file, a url"
        " (http(s):// or crossuo://), or 'embedded' for the build-time theme");
    g_cli["config"]
        .abbreviation('c')
        .type(po::string)
        .description("Use a different configuration file (a local path or a"
                     " remote url: crossuo://host/path/config.cfg,"
                     " http:// or https://)");
    g_cli(argc, argv);

    g_var_DisableRenderGame = g_cli["DisableRenderGame"].was_set();
#if defined(XUO_LAUNCHER_EMBEDDED)
    if (g_cli["shards-cfg"].was_set())
        xuol::xuol_set_shards_cfg(g_cli["shards-cfg"].get().string);
#endif

    return g_cli["help"].size() == 0;
}

#if defined(USE_GL3) || defined(USE_GLES) || defined(USE_GL1)
RenderCmdList *g_renderCmdList = nullptr;
static void *s_renderCmdListData = nullptr;

void gfx_render_list_init()
{
    if (s_renderCmdListData)
    {
        return;
    }

    static const uint32_t s_renderCmdListSize = 1024 * 1024; // 1MB
    s_renderCmdListData = malloc(s_renderCmdListSize);
    assert(s_renderCmdListData);

#if defined(USE_GL1)
    const bool immediateMode = true;
#else
    const bool immediateMode = !g_cli["indirect-rendering"].was_set();
#endif // #if defined(USE_GL1)
    static RenderCmdList s_renderCmdList(
        s_renderCmdListData, s_renderCmdListSize, Render_DefaultState(), immediateMode);
    s_renderCmdList.allocated = s_renderCmdListData;
    g_renderCmdList = &s_renderCmdList;
}

void gfx_render_list_destroy()
{
    if (g_renderCmdList != nullptr)
    {
        // the command list may have grown past the initial buffer during
        // rendering; allocated always points at the live allocation
        free(g_renderCmdList->allocated);
        g_renderCmdList = nullptr;
        s_renderCmdListData = nullptr;
    }
}
#endif // #if defined(USE_GL3) || defined(USE_GLES) || defined(USE_GL1)

void fatal_error_dialog(const char *message)
{
    SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR, "Error", message, nullptr);
}

#if defined(XUO_LAUNCHER_EMBEDDED)
// resolve a shard name in the shard list and apply its profile. Exact
// case-insensitive match first, then a containment match, so a config that
// ships a short name ("Faerham Citadel") still finds the list entry
// ("UO Realms: Faerham Citadel"). Returns false when nothing matched.
static bool ResolveAndApplyShardProfile(const astr_t &name, astr_t &protocol_out)
{
    if (name.empty())
    {
        return false;
    }
    // the shard list download is the FIRST http use in a plain boot
    // (the streaming engine initializes the layer later): http_init is
    // the layer's documented lazy-setup entry and is idempotent - without
    // it http_get_file runs with no curl handle and fails every call
    http_init();
    xuol::load_shards();

    const auto needle = str_lower(name);
    int found = -1;
    int fuzzy = -1;
    for (int i = 1; i < xuol::shard_count(); ++i) // 0 = "<custom shard>"
    {
        const auto shard = xuol::shard_by_id(i);
        if (shard.name == nullptr)
        {
            continue;
        }
        const auto entry = str_lower(astr_t(shard.name));
        if (entry == needle)
        {
            found = i;
            break;
        }
        if (fuzzy < 0 && entry.find(needle) != astr_t::npos)
        {
            fuzzy = i;
        }
    }
    if (found < 0)
    {
        found = fuzzy;
    }
    if (found < 0)
    {
        return false;
    }

    const auto shard = xuol::shard_by_id(found);
    ::shard_profile profile;
    profile.name = shard.name;
    profile.loginserver = shard.loginserver != nullptr ? shard.loginserver : "";
    profile.clientversion = shard.clientversion != nullptr ? shard.clientversion : "";
    profile.clienttype = shard.clienttype != nullptr ? shard.clienttype : "";
    profile.crypt = shard.crypt;
    profile.product_url = shard.product_url != nullptr ? shard.product_url : "";
    profile.install_mode = shard.install_mode != nullptr ? shard.install_mode : "";
    profile.web = shard.web != nullptr ? shard.web : "";
    profile.account_page = shard.account_page != nullptr ? shard.account_page : "";
    profile.video = shard.video != nullptr ? shard.video : "";
    profile.other = shard.other;
    profile.community = shard.community;
    profile.seed_override = shard.seed_override != nullptr ? shard.seed_override : "";
    profile.system_check_override =
        shard.system_check_override != nullptr ? shard.system_check_override : "";
    // "" keeps the client's own Assistant= value; "no" forbids it
    profile.assistant = shard.assistant ? "" : "no";
    profile.language = shard.language != nullptr ? shard.language : "";
    profile.report_language = shard.report_language != nullptr ? shard.report_language : "";
    profile.login_theme = shard.login_theme != nullptr ? shard.login_theme : "";
    protocol_out = shard.protocolversion != nullptr ? shard.protocolversion : "";
    ApplyShardProfile(profile);
    return true;
}
#endif // XUO_LAUNCHER_EMBEDDED

bool load_config()
{
    // builds the streaming params from the command line flags
    auto streaming_params = []() {
        vfs_params params;
        params.enabled = true;
#if defined(XUO_EMSC)
        // web defaults: on-disk (MEMFS) blob store + the web product subset
        // (the full legacy install cannot fit the wasm heap). Traps are off:
        // wasm has no fault-driven paging, so reads go through the explicit
        // vfs_ensure_range pre-resolve path.
        //
        // NOT the arena backend: it keeps every decompressed payload
        // resident in the wasm heap, which cannot hold the boot plan next to
        // the install - the ensure failures that followed left the late packs
        // (fonts, string_dictionary) fully stubbed. The sparse store writes
        // the same bytes to files and keeps the heap flat.
        params.store_backend = vfs_store_backend_sparse;
        params.subset = vfs_subset_web;
        params.traps = false;
#else
        // data mode: installation (--install semantics: a direct full
        // download, no vfs cache) is the DEFAULT; --streaming on the command
        // line or the shard config (InstallMode=streaming) opts into the
        // on-demand streaming pipeline. The web build ignores both: its
        // streaming is the only data source there
        params.full_install =
            !(g_cli["streaming"].was_set() || g_Config.DataInstallMode == astr_t("streaming"));
#endif
        params.offline = g_cli["streaming-offline"].was_set();
        params.update_check = !g_cli["streaming-no-update"].was_set();
        params.background_sweep = !g_cli["streaming-no-sweep"].was_set();
        params.no_bundle = g_cli["streaming-no-bundle"].was_set();
        if (g_cli["streaming-product"].was_set())
        {
            // the product url as given: a full manifest file url, or a bare
            // root (the web flow's /stream/<root>/, /data/<mount>/) that
            // vfs normalizes onto <root>patchlist at the point of use
            params.product_url = g_cli["streaming-product"].get().string;
        }
        else if (g_Config.DataProductUrlSet && !g_Config.DataProductUrl.empty())
        {
            // shard profile product url (crossuo.cfg ProductUrl=): unlike the
            // vfs fallback below it may be a manifest ROOT (trailing /), so
            // the manifest file name is appended to give the fetch a concrete
            // url (a full manifest url passes through unchanged; an empty
            // value is not a usable url and falls through to the defaults)
            std::string product = g_Config.DataProductUrl;
#if defined(XUO_EMSC)
            // relative product urls are resolved against the page origin
            // (fetch workers are created from blobs and have no base url) -
            // same rule as the web default below
            if (product.find("http") != 0)
            {
                product = std::string(emscripten_run_script_string("location.origin")) + "/" + product;
            }
#endif
            if (!product.empty() && product.back() == '/')
            {
                product += "uo-legacyrelease.prod";
            }
            params.product_url = product;
        }
#if defined(XUO_EMSC)
        else
        {
            // web builds stream from their own origin: there is no launcher
            // and no local install, and argv passthrough is best-effort.
            // relative product urls are resolved against the page origin
            // (fetch workers are created from blobs and have no base url)
            std::string product = XUO_WEB_PRODUCT_URL;
            if (product.find("http") != 0)
            {
                product = std::string(emscripten_run_script_string("location.origin")) + "/" + product;
            }
            params.product_url = product;
        }
#endif
        if (g_cli["streaming-trap"].was_set())
        {
            // --streaming-trap=off: holes stay readable (zeros) - the escape
            // hatch when the fault handler misbehaves
            params.traps = g_cli["streaming-trap"].get().string != "off";
        }
        if (g_cli["streaming-workers"].was_set())
            params.workers = g_cli["streaming-workers"].get().u32;
        // web groundwork: in-memory granule backend + web product subset
        // (excludes the large legacy files from the plan)
        if (g_cli["streaming-backend"].was_set())
            params.store_backend = g_cli["streaming-backend"].get().string == "arena"
                                       ? vfs_store_backend_arena
                                       : vfs_store_backend_sparse;
        if (g_cli["streaming-subset"].was_set())
            params.subset =
                g_cli["streaming-subset"].get().string == "web" ? vfs_subset_web : vfs_subset_none;
        // popts: .get() on an option that was never set reads out of bounds
        // (release builds compile the guard out) - always check was_set first
        astr_t dir;
#if defined(XUO_EMSC)
        // an explicit --streaming dir keeps its meaning; only the
        // FilePath()-derived dir is relocated (see the comment below)
        const bool install_dir_from_cli =
            g_cli["streaming"].was_set() && !g_cli["streaming"].get().string.empty();
#endif
        if (g_cli["streaming"].was_set())
            dir = g_cli["streaming"].get().string;
        if (dir.empty())
        {
            // the streaming install is per-shard: the shard name (launcher
            // profile, config file, command line or the white-label default)
            // names the directory, so installs do not mix between shards
            astr_t shard = SanitizeShardName(g_Config.ShardName);
            dir = fs_path_ascii(FilePath(shard.c_str()));
        }
#if defined(XUO_EMSC)
        // keep the streamed install OUT of the persisted state: the web
        // persist path (shell.html) syncs only the small mutable state under
        // the persisted appdata root (/data), and the install is re-fetchable
        // session-local data - the browser http cache persists the fetched
        // blobs, boot re-fetches what it needs on demand. See the web file
        // topology note at the top of this file. The relocation is
        // unconditional for the derived path: fs_path_appdata() resolves
        // inside the persisted idbfs tree since the statefulness work, so a
        // leading slash no longer marks a session-local dir. An explicit
        // --streaming dir keeps its absolute meaning.
        if (!install_dir_from_cli && !dir.empty() && dir.rfind("/install", 0) != 0)
        {
            if (dir[0] == '/')
                dir.erase(0, 1);
            dir = "/install/" + dir;
        }
#endif
        params.install_dir = fs_path_from(dir.c_str());
        // cache (blob store + state db) lives under the streaming dir
        params.blobs_dir = fs_path_join(params.install_dir, "cache", "blobs");
        if (g_cli["streaming-record"].was_set())
        {
            params.record_path =
                fs_path_from(g_cli["streaming-record"].get().string.c_str());
            if (g_cli["streaming-record-scenario"].was_set())
                params.record_scenario =
                    g_cli["streaming-record-scenario"].get().string;
        }
        return params;
        };

        const bool config_exists = LoadGlobalConfig();

    // command line wins over the config file for the shard name
    astr_t cli_shard_protocol; // the resolved shard's protocol pin (below)
    if (g_cli["shard"].was_set() && !g_cli["shard"].get().string.empty())
    {
        g_Config.ShardName = g_cli["shard"].get().string;
#if defined(XUO_LAUNCHER_EMBEDDED)
        // a named --shard selects the FULL shard profile, not just the
        // install-dir label: resolve the name in the shard list (the same
        // list the launcher uses, honoring --shards-cfg) and apply it. The
        // profile carries the shard's ProductUrl (its data manifest), the
        // InstallMode pin, the loginserver and the version/type/crypt
        // identity - without this the data pipeline fetched the DEFAULT
        // manifest into the shard's own directory, and the login went to
        // whatever server the config carried
        const bool resolved =
            ResolveAndApplyShardProfile(g_Config.ShardName, cli_shard_protocol);
        if (!resolved)
        {
            Warning(
                Client,
                "shard '%s' not found in the shard list (unreachable shard"
                " server or a mistyped name) - using the configured defaults",
                g_Config.ShardName.c_str());
        }
#endif
    }
#if defined(XUO_LAUNCHER_EMBEDDED)
    else if (
        !g_cli["config"].was_set() && !g_Config.CustomPathSet && !g_Config.ShardName.empty())
    {
        // a plain boot (no --shard) still resolves the persisted shard name:
        // the shard state file only carries what a previous profile applied,
        // and a hand-made / shard-shipped crossuo.cfg that only NAMES the
        // shard would otherwise boot with no ProductUrl and no version pin -
        // the default EA manifest then downloads into the shard's own
        // directory (the Faerham Citadel report). A --config profile is the
        // authoritative input instead (not overridden here), and a manually
        // configured data path is left alone
        if (!ResolveAndApplyShardProfile(g_Config.ShardName, cli_shard_protocol))
        {
            Info(
                Client,
                "shard '%s' is not in the shard list - using the configured values",
                g_Config.ShardName.c_str());
        }
    }
#endif

    // ... and for the version markers (the web shell passes the shard
    // profile's clientversion/protocolversion/clienttype here; there is no
    // launcher to write a crossuo.cfg on that path). The profile's crypt
    // option rides along, and so does autologin: UseCrypt gates the version
    // ciphers (with it false the fixups pin the encryption to NOCRYPT
    // regardless of the version) and AutoLogin drives the auto-CONNECT,
    // whose decision point (MainScreen::Init via g_GameWindow.Create below)
    // runs BEFORE ProcessCommandLine - both must be applied here, from the
    // config-load stage
    if (g_cli["crypt"].was_set())
    {
        g_Config.UseCrypt = g_cli["crypt"].get().u32 != 0;
    }
    // locale/protocol overrides: same shape as the config-file keys
    // (ApplyLanguageSettings reads LocaleOverride/LocaleOverrideReport after
    // this point; the byte lists are consumed verbatim at the connection /
    // 0x03 acknowledge sites) - the web shell has no launcher to write a
    // crossuo.cfg, so the shard profile rides in on the command line
    if (g_cli["language"].was_set() && !g_cli["language"].get().string.empty())
    {
        g_Config.LocaleOverride = str_upper(g_cli["language"].get().string);
    }
    if (g_cli["reportlanguage"].was_set() && !g_cli["reportlanguage"].get().string.empty())
    {
        g_Config.LocaleOverrideReport = str_upper(g_cli["reportlanguage"].get().string);
    }
    if (g_cli["seedoverride"].was_set())
    {
        g_Config.SeedOverride = str_trim(g_cli["seedoverride"].get().string);
    }
    if (g_cli["systemcheckoverride"].was_set())
    {
        g_Config.SystemCheckOverride = str_trim(g_cli["systemcheckoverride"].get().string);
    }
    // login screen theme: same shape as the config-file key. The web shell
    // has no crossuo.cfg to carry LoginTheme=, so the shard profile rides in
    // here; the loader reads the CLI too, but mirroring it keeps every
    // profile-driven path (and the value the client later saves) consistent
    if (g_cli["login-theme"].was_set())
    {
        const auto value = str_trim(g_cli["login-theme"].get().string);
        if (!value.empty())
        {
            g_Config.LoginTheme = value;
        }
    }
    if (g_cli["autologin"].was_set())
    {
        g_Config.AutoLogin = g_cli["autologin"].get().u32 != 0;
    }
    // account credentials: stashed for the screen-init path (see
    // Config::CliLogin - the web boot builds the main screen before
    // ProcessCommandLine reaches SetAccounting) and applied there
    if (g_cli["login"].was_set())
    {
        g_Config.CliLogin = g_cli["login"].get().string;
        g_Config.CliPassword = g_cli["password"].get().string;
        g_Config.CliLoginSet = true;
    }
    ApplyClientVersionOverride(
        g_cli["clientversion"].was_set() ? g_cli["clientversion"].get().string : astr_t(),
        g_cli["protocolversion"].was_set() ? g_cli["protocolversion"].get().string
                                           : cli_shard_protocol,
        g_cli["clienttype"].was_set() ? g_cli["clienttype"].get().string : astr_t());
    LogClientVersionInfo();

    // a config whose data path carries a streamed (vfs-managed) install -
    // its cache/state marks it - keeps streaming into that directory: the
    // install may be partial (holes stream on demand), so plain mapping
    // would leave it broken
    const bool custom_path_is_streamed =
        config_exists && g_Config.CustomPathSet &&
        fs_path_exists(fs_path_join(g_UOPath, "cache", "state", "plan.bin"));

    // data-mode selection, in order of precedence:
    //  1] --streaming[=dir] on the command line: stream into the given (or
    //     default) directory, even when a data path is configured
    //  2] a config file whose data path is a streamed installation: stream
    //     into the configured directory (it may hold holes - plain mapping
    //     or an install pass over it would serve broken data)
    //  3] a config file with any other data path: use that installation,
    //     no download (the original behavior)
    //  4] otherwise (no config file, or a config without a data path):
    //     INSTALL automatically - the direct full download is the default
    //     data mode
    //
    // the pipeline boolean below only decides whether the streamed data
    // pipeline (per-shard dir, manifest plan) runs at all; WHICH fetch
    // strategy it uses (install vs streaming) is params.full_install. An
    // explicit InstallMode=streaming in the config opts into streaming
    // inside the pipeline; --install forces the pipeline like --streaming
    // does (explicit user intent)
#if defined(XUO_EMSC)
    // web: the streamed install is the ONLY data source - a config file
    // (e.g. /crossuo.cfg persisted with the login credentials) must never
    // disable it, whatever it carries. InstallMode is ignored there
    const bool streaming = true;
#else
    const bool streaming = g_cli["streaming"].was_set() || custom_path_is_streamed ||
                           g_cli["install"].was_set() || !(config_exists && g_Config.CustomPathSet);
    g_Config.StreamingMode = streaming;
    if (!streaming && g_Config.DataInstallModeSet && !g_Config.DataInstallMode.empty())
    {
        Warning(
            Client,
            "InstallMode=%s ignored: a local data path is configured"
            " (delete CustomPath from the config to install into the"
            " per-shard data directory)",
            g_Config.DataInstallMode.c_str());
    }
#endif
    if (streaming)
    {
        auto params = streaming_params();
        if (!g_cli["streaming"].was_set() && custom_path_is_streamed)
        {
            // keep the streamed install where the config points
            params.install_dir = g_UOPath;
            params.blobs_dir = fs_path_join(params.install_dir, "cache", "blobs");
            // and keep STREAMING into it: the install may hold holes (an
            // on-demand tier not converged yet), which the install mode's
            // size+fingerprint skip would accept as complete - serving
            // broken data. Streaming stays until the dir is converged
            params.full_install = false;
        }
        vfs_set_params(params);
        g_UOPath = fs_path_from(vfs_install_path());
        // no (explicit) client version anywhere: assume the good defaults
        // the streamed install runs with (latest client version, and
        // everything derived from it - cryptography, client type, packet
        // layout, view range). Only the modified marker decides: on the web
        // there is no config file at all, and the CLI override above must
        // survive this point
        if (!g_Config.ClientVersionModified)
        {
            ApplyClientVersionDefaults();
        }
        uo_data_init(fs_path_ascii(g_UOPath), g_Config.ClientVersion, g_Config.UseVerdata);
        art_replacer_init(g_UOPath);
        Info(Client, "\tStreaming Data Path: %s", fs_path_ascii(g_UOPath));
        // the streamed product is the modern uop distribution; a config
        // pinned to a pre-uop client version cannot consume it. An EXPLICIT
        // product (--streaming-product, or a shard profile's own
        // ProductUrl - the shard deployment's own data) is the shard
        // owner's vouch: their version stands, however old
        const bool explicit_product =
            g_cli["streaming-product"].was_set() || g_Config.DataProductUrlSet;
        if (!explicit_product && g_Config.ClientVersion < VERSION(7, 0, 0, 0))
        {
            g_Config.ClientVersion = CV_LATEST;
            char str[32] = {};
            client_version_string(g_Config.ClientVersion, str, sizeof(str));
            g_Config.ClientVersionString = str;
            Warning(Client, "streaming requires a 7.x client version, using %s instead", str);
        }
        return true;
    }

#if !defined(XUO_LAUNCHER_EMBEDDED)
    if (!config_exists)
    {
        // builds without the embedded launcher have nothing to create a
        // configuration: point at the config file (crossuo.cfg in the current
        // directory, or --config) and bail out
        ErrorMessage(
            Client,
            "CrossUO requires a configuration file to run.\n"
            "Provide a crossuo.cfg (or pass one with --config); there is no"
            " launcher to configure the client.",
            "Could not find configuration file (crossuo.cfg).");
        return false;
    }
#else
    if (!config_exists)
    {
        Info(Client, "no configuration found, opening the embedded launcher");
        LauncherWindow_Init();
        return false;
    }
#endif

    if (config_exists)
    {
        const auto *const uopath = fs_path_ascii(g_UOPath);
        bool valid_client = uopath && uopath[0] && fs_path_exists(g_UOPath);
        if (!valid_client)
        {
            Warning(Client, "Couldn't find data files in the path: %s", uopath);
#if !defined(XUO_LAUNCHER_EMBEDDED)
            ErrorMessage(
                Client,
                "Couldn't find Ultima Online(tm) data files.\n"
                "Please download the original ultima client and configure CrossUO to use the "
                "original's client installation directory.",
                "could not find data path: %s.",
                uopath);
#else
            LauncherWindow_Init();
#endif
            return false;
        }

        const auto client_exe = fs_path_join(uopath, "client.exe");
        const bool client_exe_exists = fs_path_exists(client_exe);
        const bool check_valid_data = !g_Config.ClientVersionModified;
        if (check_valid_data)
        {
            Info(
                Client,
                "client version was not set in config, trying to auto-detect from '%s'",
                fs_path_ascii(client_exe));
            if (client_exe_exists)
            {
                client_info info;
                client_version(fs_path_ascii(client_exe), info);
                if (info.version)
                {
                    g_Config.ClientVersion = info.version;
                    Info(
                        Client,
                        "Client version wasn't set, using auto-detected version from data.");

                    char str[32] = {};
                    client_version_string(info.version, str, sizeof(str));
                    Info(Client, "Using client version: %s.", str);
                    g_Config.ClientVersionString = str;
                }
                else
                {
                    Warning(
                        Client,
                        "Client version not found, signature: 0x%016llx, 0x%08x",
                        (unsigned long long)info.xxh3,
                        info.crc32);
                }
            }
            else
            {
                Info(
                    Client,
                    "a valid client.exe was not found, please set 'ClientVersion' in the config file or in launcher.");
            }
        }

        Info(Client, "validating data compatibility:");
        const bool new_client = fs_path_exists(fs_path_join(uopath, "MainMisc.uop")); // >=7
        Info(Client, "  >=7.x MainMisc.uop:%s found", new_client ? "" : " not");
        const bool old_client3 = fs_path_exists(fs_path_join(uopath, "chardata.mul")); // <=3
        Info(Client, "  <=3.x chardata.mul:%s found", old_client3 ? "" : " not");
        const bool old_client6 = fs_path_exists(fs_path_join(uopath, "map4.mul")) &&
                                 !fs_path_exists(fs_path_join(uopath, "map5.mul")); // <=6
        Info(Client, "  >3.x && <= 6.x map4.mul:%s found", old_client6 ? "" : " not");
        const bool old_client = old_client3 || old_client6;
        valid_client &= g_Config.ClientVersion >= VERSION(7, 0, 0, 0) ? new_client : old_client;
        if (!valid_client)
        {
            if (check_valid_data)
            {
#if !defined(XUO_LAUNCHER_EMBEDDED)
                ErrorMessage(
                    Client,
                    "Couldn't find valid Ultima Online(tm) data files matching your current configuration.\n"
                    "Make sure your configuration is pointing to the correct data files for the"
                    "correct version of your client installation directory.",
                    "could not find data files for client version %s.",
                    g_Config.ClientVersionString.c_str());
#else
                LauncherWindow_Init();
#endif
                return false;
            }
            else
            {
                Warning(
                    Client,
                    "couldn't validate that your data files are compatible with client version");
                Warning(
                    Client, "client will continue but errors may happen - please report any issue");
            }
        }
    }

    // non-streaming path: a plain (mapped) install. The data layer was never
    // initialized above (uo_data_init lives in the streaming branch and used
    // to be folded into LoadGlobalConfig); without it s_ClientVersion stays 0
    // and UOFilePath() reads a stale/empty path, so CFileManager::Load() runs
    // the mul fallback against the wrong directory and fails. Do it here, once
    // g_UOPath and the (possibly auto-detected) client version are final.
    const auto *const uopath = fs_path_ascii(g_UOPath);
    if (uopath && uopath[0] && fs_path_exists(g_UOPath))
    {
        uo_data_init(uopath, g_Config.ClientVersion, g_Config.UseVerdata);
        art_replacer_init(g_UOPath);
    }

    return true;
}

// Optional frame statistics, enabled with the XUO_FPS_LOG environment variable.
// Prints aggregated frame timings and renderer counters every 5 seconds to stdout.
static void FrameStatsTick()
{
#if defined(USE_GL3) || defined(USE_GLES)
    static const bool enabled = getenv("XUO_FPS_LOG") != nullptr;
    if (!enabled)
    {
        return;
    }

    static uint32_t lastFrameTick = 0;
    static uint32_t windowTick = 0;
    static uint32_t frames = 0;
    static uint32_t minMs = 0xFFFFFFFF;
    static uint32_t maxMs = 0;
    static uint64_t sumMs = 0;

    const uint32_t now = SDL_GetTicks();
    if (lastFrameTick != 0)
    {
        const uint32_t ms = now - lastFrameTick;
        frames++;
        sumMs += ms;
        if (ms < minMs)
        {
            minMs = ms;
        }
        if (ms > maxMs)
        {
            maxMs = ms;
        }
    }
    lastFrameTick = now;

    if (windowTick == 0)
    {
        windowTick = now;
        return;
    }

    if (now - windowTick >= 5000)
    {
        const uint32_t elapsed = now - windowTick;
        RenderFrameStats stats;
        Render_GetFrameStats(&stats);
        printf(
            "[fps] %ums: frames=%u fps=%.1f frame avg=%.2fms min=%ums max=%ums | "
            "draws=%llu uploads=%llu bytes=%llukB batches=%llu batchedQuads=%llu\n",
            elapsed,
            frames,
            frames * 1000.0 / elapsed,
            frames ? double(sumMs) / frames : 0.0,
            minMs == 0xFFFFFFFF ? 0 : minMs,
            maxMs,
            (unsigned long long)stats.drawCalls,
            (unsigned long long)stats.vertexUploads,
            (unsigned long long)(stats.bytesUploaded / 1024),
            (unsigned long long)stats.batchFlushes,
            (unsigned long long)stats.batchedQuads);
        fflush(stdout);
        Render_ResetFrameStats();
        frames = 0;
        sumMs = 0;
        minMs = 0xFFFFFFFF;
        maxMs = 0;
        windowTick = now;
    }
#endif
}

// test harness (XUO_AUTO_HELP): fires the client's help request once, 15s
// after the world was entered, then captures the framebuffer ~6s later, so the
// server-sent Help gump (network gump path: server-authored scissors, scrolling
// content) can be validated automatically and compared between render paths.
// Combine with XUO_DUMP_FRAME_DELAY for a command-stream dump and
// XUO_GUMP_LEGACY to A/B against the framebuffer path.
// chat test harness (XUO_CHAT_TEST): drives the conference gump with
// synthetic clicks on a fixed timeline after world entry - select channel,
// join, leave, create a channel, leave again - logging every step, so the
// wire exchange can be correlated with the server-side chat log
static void ChatTestTick()
{
    static const bool enabled = getenv("XUO_CHAT_TEST") != nullptr;
    if (!enabled || g_GameState != GS_GAME)
    {
        return;
    }

    struct Step
    {
        uint32_t delay;
        int action; // 0=done, 1=click, 2=open chat, 3=create channel
        int id;
        const char *name;
    };
    static const Step steps[] = {
        { 2000, 2, 0, nullptr },      // open the conference gump
        { 4000, 1, 0x0100, nullptr }, // select first channel row
        { 6000, 1, 1, nullptr },      // join
        { 10000, 1, 2, nullptr },     // leave
        { 13000, 1, 3, nullptr },     // open creation box
        { 15000, 3, 6, "XUOTest" },   // fill + confirm creation box
        { 18000, 1, 2, nullptr },     // leave again
        { 21000, 1, 0x0100, nullptr }, // select first channel row
        { 23000, 1, 1, nullptr },      // join
        { 26000, 4, 0, "XUO chat test message" }, // speak in the conference
        { 0, 0, 0, nullptr },
    };
    static uint32_t base = 0;
    static size_t next = 0;

    if (base == 0)
    {
        base = g_Ticks;
        Info(Client, "XUO_CHAT_TEST: timeline started");
    }

    while (next < (sizeof(steps) / sizeof(steps[0])) - 1 && (g_Ticks - base) >= steps[next].delay)
    {
        const Step &step = steps[next];
        next++;
        switch (step.action)
        {
            case 2:
            {
                Info(Client, "CHATTEST: open chat");
                g_Game.OpenChat();
                break;
            }
            case 1:
            {
                CGump *gump = g_GumpManager.GetGump(0, 0, GT_CHAT);
                if (gump != nullptr)
                {
                    ((CGumpChat *)gump)->DebugClick(step.id);
                }
                else
                {
                    Info(Client, "CHATTEST: conference gump not open for click %d", step.id);
                }
                break;
            }
            case 3:
            {
                CGump *gump = g_GumpManager.GetGump(0, 0, GT_CHAT);
                if (gump != nullptr)
                {
                    ((CGumpChat *)gump)->DebugCreateChannel(step.name);
                }
                break;
            }
            case 4:
            {
                CGump *gump = g_GumpManager.GetGump(0, 0, GT_CHAT);
                if (gump != nullptr)
                {
                    ((CGumpChat *)gump)->DebugSendMessage(step.name);
                }
                break;
            }
            default:
                break;
        }
    }
}

static void AutoHelpTick()
{
    static const bool enabled = getenv("XUO_AUTO_HELP") != nullptr;
    if (!enabled)
    {
        return;
    }

    static bool sent = false;
    static uint32_t requestAt = 0;
    static uint32_t captureAt = 0;

    if (!sent)
    {
        if (g_GameState < GS_GAME)
        {
            return;
        }

        if (requestAt == 0)
        {
            requestAt = g_Ticks + 15000;
            Info(Client, "XUO_AUTO_HELP: requesting the help gump in 15s");
        }
        else if (g_Ticks >= requestAt)
        {
            sent = true;
            Info(Client, "XUO_AUTO_HELP: sending the help request");
            CPacketHelpRequest().Send();
            captureAt = g_Ticks + 6000;
        }
    }
    else if (captureAt != 0 && g_Ticks >= captureAt)
    {
        captureAt = 0;
        Info(Client, "XUO_AUTO_HELP: capturing the help gump");
        g_ScreenshotBuilder.SaveScreen();
    }
}

#if defined(XUO_EMSC)
#include <emscripten.h>
#endif

// one frame of the client loop; returns true when the client wants to quit
#if defined(XUO_EMSC)
// the phone keyboard bridge is web-only
#define XUO_POLL_WEB_KEYBOARD() g_GameWindow.PollWebKeyboard()
#else
#define XUO_POLL_WEB_KEYBOARD() ((void)0)
#endif

// test harness (XUO_AUTO_QUIT=<seconds>): requests a clean client shutdown
// (the normal quit path, including the config save) after the given number
// of seconds - lets automated runs exercise the exact "quit" behavior that
// writes crossuo.cfg instead of killing the process. Queued from the frame
// head, so the window procedure translates it before the game step of the
// same frame: the last frame runs against a live world.
static void AutoQuitRequest()
{
    static const char *value = getenv("XUO_AUTO_QUIT");
    if (value == nullptr || value[0] == '\0')
    {
        return;
    }
    static const uint32_t quitAt = (uint32_t)(atof(value) * 1000.0f);
    static uint32_t startTick = 0;
    if (startTick == 0)
    {
        startTick = g_Ticks;
        return;
    }
    static bool requested = false; // one post only: the teardown is not repeatable
    if (requested || g_Ticks - startTick >= quitAt)
    {
        requested = true;
        // the clean path: the window proc translates SDL_EVENT_QUIT into the
        // normal shutdown (config save included)
        SDL_Event ev;
        memset(&ev, 0, sizeof(ev));
        ev.type = SDL_EVENT_QUIT;
        SDL_PushEvent(&ev);
        Warning(Client, "auto-quit: clean shutdown requested (XUO_AUTO_QUIT=%s)", value);
    }
}

#if defined(XUO_EMSC)
// set once the first (splash) frame of the web boot hand-off was presented
static bool g_WebBootContinuationStarted = false;
#endif

static bool RunFrame(bool &raised)
{
    bool quit = false;
    FrameStatsTick();

#if defined(XUO_EMSC)
    // web boot hand-off (see CGame::Install): the install is streamed and
    // materialized from InstallContinue(), which blocks for seconds. That work
    // runs from a frame callback here so the boot splash is presented first -
    // a worker-owned OffscreenCanvas only composites when a callback returns.
    // Two phases: present the splash on the first frame, run the boot on the
    // next one.
    if (g_WebBootPending)
    {
        if (!g_WebBootContinuationStarted)
        {
            g_WebBootContinuationStarted = true;
            g_Game.InstallWebBootPoll(); // draws + commits the splash frame
            return false;
        }
        if (!g_GameWindow.ContinueWebBoot())
        {
            return true; // the boot failed: quit through the normal path
        }
    }
#endif

    // 1] Handle all SDL events. Mouse, keyboard, windows etc..
    SDL_Event event;
    while (SDL_PollEvent(&event) != 0)
    {
#if defined(XUO_LAUNCHER_EMBEDDED)
        // events for the launcher window (and the launcher hotkey) never
        // reach the game window procedure
        if (LauncherWindow_ProcessEvent(event))
            continue;
#endif
#if defined(XUO_ASSISTANT)
        // events for assistant pop-out windows (and assistant key
        // bindings) are consumed before the game window procedure sees
        // them; while the
        // assistant is up it also keeps the events ImGui captured
        if (AssistantWindow_ProcessEvent(event))
            continue;
#endif
        quit = g_GameWindow.OnWindowProc(event);
        if (quit)
        {
            break;
        }
    }

    // 2] Run main loop, packets, rendering etc..
    g_Ticks = SDL_GetTicks();
    AutoQuitRequest(); // queued BEFORE the game step: the quit frame stays whole
    g_ConnectionManager.Recv();
    g_PacketManager.SendMegaClilocRequests();
    XUO_POLL_WEB_KEYBOARD();
    g_Game.Process(true);
    AutoHelpTick();
    ChatTestTick();

#if defined(XUO_LAUNCHER_EMBEDDED)
    LauncherWindow_Render();
#endif

    // 3] Calculate proper delay based on settings and frame time. A frame
    // that already went through the window procedure's teardown (quit event)
    // is the last one: sleeping on a destroyed window only delays the exit.
    // The test harness (XUO_AUTO_LOGIN) runs uncapped: the window is not
    // focused during automated runs, which would apply the inactive-window
    // delay and mask the real frame cost being benchmarked
    if (!quit && !TestAutoLogin())
    {
        int32_t iDelay = g_GameWindow.GetRenderDelay();

        // a frame delay of 0 means uncapped; otherwise only sleep to hit
        // the configured cap (the old 2ms floor forced ~140fps ceilings)
        if (iDelay > 0)
        {
            const int32_t delay = iDelay - (SDL_GetTicks() - g_Ticks);
            if (delay > 0)
            {
                SDL_Delay(delay);
            }
        }
    }

    if (!raised)
    {
        raised = true;
        g_GameWindow.Raise(); // once, now that the first frame is on screen
    }
    if (quit && g_GameWindow.m_window != nullptr)
    {
        // the quit event was already translated by the window procedure: the
        // frame inside the same iteration ran with the game already unloaded.
        // SDL only delivers close/quit through the loop, so the window is
        // still alive after a clean teardown - destroy it now, or sleeping at
        // the bottom of this frame delays the actual exit (a test harness
        // reads that as a hang and SIGKILLs the process between the unload
        // and the process exit)
        g_GameWindow.Destroy();
    }
    return quit;
}

static int Run()
{
    // one-time bring-to-front after the first frame is shown: the raise in
    // CWindow::Create runs before the window is mapped and some window
    // managers ignore it, leaving the client behind other applications
    bool raised = false;
#if defined(XUO_EMSC)
    // the browser owns the thread: hand the loop over (0 fps =
    // requestAnimationFrame pacing). simulate_infinite_loop keeps the stack
    // alive across frames; the shutdown path below runs when the loop is
    // cancelled (via an UNWIND on quit, teardown is handled by the runtime)
    emscripten_set_main_loop_arg(
        [](void *arg)
        {
            if (RunFrame(*static_cast<bool *>(arg)))
            {
                emscripten_cancel_main_loop();
            }
        },
        &raised,
        0,
        1);
    // rAF pacing in a worker is quantized: a frame that misses its 1/60s
    // slot is pushed to the NEXT slot, so any frame cost over ~18.7ms
    // locks the cadence at 33.3ms (~30fps). Switch to setTimeout(0)
    // pacing: the loop then runs as fast as frames complete (browser
    // clamps nested timers to ~4ms), still implicitly capped by WebGL
    // present throttling.
    emscripten_set_main_loop_timing(EM_TIMING_SETTIMEOUT, 0);
#else
    while (!RunFrame(raised))
    {
    }
#endif
#if defined(XUO_LAUNCHER_EMBEDDED)
    LauncherWindow_Shutdown();
#endif
#if defined(XUO_ASSISTANT)
    AssistantWindow_Shutdown();
    // after the assistant shutdown: the ImGui context is gone, so this only
    // releases the viewer's CPU-side texture pixels
    AssetViewer_Shutdown();
#endif
    return EXIT_SUCCESS;
}

#if defined(XUO_EMSC)
#endif

// LogInit opens the log with mode 'w' (truncate): without rotation the failed
// launch's log is gone by the time the user retries - the evidence for the
// report is lost. Shift the previous generations aside first so the failed
// run survives: crossuo.log -> crossuo-1.log -> ... -> crossuo-3.log (oldest
// dropped).
static void RotateLogFileGenerations(const fs_path &logPath)
{
    constexpr int kGenerations = 3;
    char name[32];

    // drop the oldest generation
    snprintf(name, sizeof(name), "crossuo-%d.log", kGenerations);
    const fs_path oldest = FilePath(name);
    if (fs_path_exists(oldest))
    {
        fs_del(oldest);
    }

    // shift crossuo-(i).log -> crossuo-(i+1).log, newest first so no target
    // collides with a not-yet-shifted source; Windows' rename refuses an
    // existing target (POSIX overwrites), so remove it first
    for (int i = kGenerations - 1; i >= 1; --i)
    {
        snprintf(name, sizeof(name), "crossuo-%d.log", i);
        const fs_path from = FilePath(name);
        snprintf(name, sizeof(name), "crossuo-%d.log", i + 1);
        const fs_path to = FilePath(name);
        if (!fs_path_exists(from))
        {
            continue;
        }
        if (fs_path_exists(to))
        {
            fs_del(to);
        }
        std::rename(fs_path_ascii(from), fs_path_ascii(to));
    }

    // the live log becomes the newest generation
    if (fs_path_exists(logPath))
    {
        const fs_path to = FilePath("crossuo-1.log");
        if (fs_path_exists(to))
        {
            fs_del(to);
        }
        std::rename(fs_path_ascii(logPath), fs_path_ascii(to));
    }
}

// first boot experience: when no crossuo:// handler is registered yet, offer
// to register one (user-scope, no elevation) so shard config hotlinks work
// straight from the browser (`crossuo://host/path/config.cfg`). Skipped on
// the web build (no OS handler concept), headless runs and when the user
// already declined (AskUrlHandler=no, persisted at shutdown; "Not now" only
// skips this boot - the next one asks again).
static void MaybePromptUrlSchemeRegistration(bool isHeadless)
{
#if defined(XUO_EMSC)
    (void)isHeadless;
#else
    if (isHeadless || !g_Config.AskUrlHandler || Platform::IsUrlSchemeRegistered())
    {
        return;
    }
    SDL_MessageBoxButtonData buttons[2] = {
        { 0, 0, "Not now" },
        { SDL_MESSAGEBOX_BUTTON_RETURNKEY_DEFAULT, 1, "Register" },
    };
    SDL_MessageBoxData data = {};
    data.buttons = buttons;
    data.numbuttons = 2;
    data.title = "CrossUO";
    data.message =
        "Register a crossuo:// URL handler for quick shard launching?\n"
        "\n"
        "Websites can then link shard configs directly"
        " (crossuo://host/path/shard.cfg) and CrossUO opens with the shard"
        " loaded.";
    int choice = 0;
    if (!SDL_ShowMessageBox(&data, &choice))
    {
        return;
    }
    if (choice == 1)
    {
        const bool ok = Platform::RegisterUrlScheme();
        Info(
            Client,
            "crossuo:// url handler registration: %s",
            ok ? "done" : "failed");
        return;
    }
    // "Not now" defers to the next boot: nothing is persisted. Users who
    // never want the prompt set AskUrlHandler=no in crossuo.cfg (it is only
    // written back when explicitly no, so default installs keep asking)
    Info(Client, "crossuo:// url handler prompt: deferred to next boot");
#endif
}

int main(int argc, char **argv)
{
#if defined(XUO_EMSC)
    web_install_alert_shim();
    #endif
#if 0 // TEST encoding
    str_init();
    // Add some tests, this cliloc message seems to use broken UTF8
    // "Hey buddy... Looking for work?"
    uint8_t d[] = {
        0x48, 0x65, 0x79, 0x20, 0x62, 0x75, 0x64, 0x64, 0x79, 0x2E, 0xC2,
        0xA0, 0x20, 0x4C, 0x6F, 0x6F, 0x6B, 0x69, 0x6E, 0x67, 0x20, 0x66,
        0x6F, 0x72, 0x20, 0x77, 0x6F, 0x72, 0x6B, 0x3F
    };
    // cp1250 - issue #221
    //unsigned char a[] = { 0x56, 0xE1, 0x6c, 0x65, 0xE8, 0x6E, 0xED, 0x6B }; // input
    astr_t s1( reinterpret_cast< char const* >( d ), sizeof( d ) );
    str_terminate();
    exit(0);
#endif

#if defined(XUO_EMSC)
    web_install_alert_shim();
    // force library_websocket.js inclusion: Sockets.cpp calls the
    // emscripten_websocket_* functions from a different TU and the
    // JS optimizer only scans the main compilation unit
    emscripten_websocket_is_supported();
#endif
    g_fatalErrorCb = &fatal_error_dialog;
#if defined(XUO_EMSC)
    // headless test harness: env.* URL parameters become real environment
    // variables (index.html?env.XUO_AUTO_LOGIN=1,1&env.XUO_FPS_LOG=1), the
    // same ones the native harnesses read. main() runs on the pthread
    // worker, which already has the page's environment block, so this runs
    // here, after the runtime handoff, and the flags read later in the boot
    // see them
    web_import_env();
#endif
    // hotlinking: the OS URL handler launches the client as
    // `crossuo <crossuo://host/path/config.cfg>` - the link arrives as a
    // bare positional argument the CLI parser ignores, so it is rewritten
    // to --config=<url> (the config loader accepts remote urls) before
    // parsing. `--config crossuo://...` / `--config http(s)://...` work too.
    std::vector<char *> launchArgv(argv, argv + argc);
    for (int i = 1; i < argc; i++)
    {
        if (strncmp(argv[i], "crossuo://", 10) == 0)
        {
            static std::string configArg = std::string("--config=") + argv[i];
            launchArgv[i] = &configArg[0];
            Info(Client, "hotlink launch: %s", argv[i]);
            break;
        }
    }
    if (!InitCli((int)launchArgv.size(), launchArgv.data()))
    {
        return 0;
    }
#if defined(XUO_LAUNCHER_EMBEDDED)
    xuol::client_set_restart_args(argc, argv);
#endif

    // --packet-dump: enable the Network system and raise the stderr cutoff so
    // the compiled-in hex dumps (DEBUG_DUMP/SAFE_DEBUG_DUMP in
    // CPacketManager::OnPacket and CGame::ProcessPacket) actually print.
    // The dump level is 2 (SAFE_*) / 1 (DEBUG_*); both need the system bit,
    // and SAFE needs cutoff >= 2. g_LogEnabled is the runtime gate.
    // the log file goes into the appdata folder, NOT the process working
    // directory: on macOS a Finder/bundle launch runs with the working
    // directory at '/', where fopen fails (SIP-protected root) and the log
    // silently vanishes - the exact "there is no crossuo.log" report. Next
    // to the config files it is also where a player is told to look
    const auto logPath = FilePath("crossuo.log");
    // keep the previous runs' logs: a failed launch must not lose its log to
    // the retry's truncating open
    RotateLogFileGenerations(logPath);
    if (g_cli["packet-dump"].was_set())
    {
        g_LogEnabled = eLogSystem::LogSystemAll;
        LogInit(argc, argv, fs_path_ascii(logPath), 3);
    }
    else
    {
        LogInit(argc, argv, fs_path_ascii(logPath));
    }
    // --log-verbose: the CLI is parsed after LogInit, so the cutoff is
    // raised here; DEBUG lines (streaming transfer timing) become visible
    if (g_cli["log-verbose"].was_set())
    {
        g_LogEnabled = eLogSystem::LogSystemAll;
        LogSetVerbosity(2, fs_path_ascii(logPath));
    }

    // window hints (GL profile/version, and the forced EGL backend on the
    // desktop GLES build) have to be in place before SDL's video subsystem
    // starts, or its first picks stick for the whole process
#if defined(XUO_GLES_DESKTOP) && !defined(XUO_EMSC)
    win_gfx_context_attrbutes(false);
#endif
    if (!SDL_Init(0))
    {
        ErrorMessage(
            Client,
            "Window initialization failure.",
            "unable to initialize SDL %s",
            SDL_GetError());
        return EXIT_FAILURE;
    }
    Info(Client, "SDL initialized");

    str_init();
    Info(Client, "initializing application");
    g_MainThread = SDL_ThreadID();
    g_ExePath = fs_path_current();
    g_UOPath = fs_path_current();

    const bool isHeadless = g_cli["headless"].was_set();

    MaybePromptUrlSchemeRegistration(isHeadless);

    if (!load_config())
    {
#if defined(XUO_LAUNCHER_EMBEDDED)
        // no valid configuration: the validation already ran once, open the
        // launcher and wait; the configuration is only validated again when
        // the user applies a profile (save or launch) from the launcher
        if (isHeadless || !LauncherWindow_Init())
            return EXIT_FAILURE;
        bool valid_config = false;
        while (!valid_config)
        {
            if (!LauncherWindow_Pump())
                break; // user closed the launcher
            if (xuol_app_consume_profile_applied())
                valid_config = load_config();
        }
        if (!valid_config)
        {
            LauncherWindow_Shutdown();
            return EXIT_FAILURE;
        }
#else
        return EXIT_FAILURE;
#endif
    }

    if (g_cli["dump-uop"].was_set())
    {
        g_dumpUopFile = g_cli["dump-uop"].get().string;
    }

    if (!isHeadless)
    {
#if defined(USE_GL3) || defined(USE_GLES) || defined(USE_GL1)
        gfx_render_list_init();
#endif // #if defined(USE_GL3) || defined(USE_GLES) || defined(USE_GL1)
        if (!g_GameWindow.Create(ClientWindowTitle().c_str(), false, 640, 480))
        {
            // Create() covers video init, the GL probe, window creation, the
            // renderer AND the data install, and SDL errors are sticky: the
            // stage it recorded plus the (cleared-per-stage) SDL error together
            // say WHERE boot died - the old text blamed the configuration or
            // graphics for every failure, which sent reports down the wrong path
            const char *sdlError = SDL_GetError();
            const astr_t &stage = g_GameWindow.GetCreateFailure();
            char message[768];
            snprintf(
                message,
                sizeof(message),
                "CrossUO failed to start.\n\n"
                "Failed stage: %s\n"
                "SDL error: %s\n\n"
                "Details were written to:\n%s",
                stage.empty() ? "unknown (stage not recorded)" : stage.c_str(),
                sdlError && sdlError[0] ? sdlError
                                        : "none - the failing stage reported no SDL error",
                fs_path_ascii(logPath));
            ErrorMessage(
                Client,
                message,
                "boot failed: stage=%s sdl=%s",
                stage.empty() ? "unknown" : stage.c_str(),
                sdlError && sdlError[0] ? sdlError : "");
            return -1;
        }
    }
    g_ConfigManager.Init();

    // FIXME: headless: lets end here so we can run on travis for now
    if (isHeadless)
    {
        return EXIT_SUCCESS;
    }

    g_Game.ProcessCommandLine();
    g_GameWindow.Raise();
#if !defined(XUO_EMSC)
    auto ret = Run();
    SDL_Quit();
    str_terminate();
#if defined(USE_GL3) || defined(USE_GLES) || defined(USE_GL1)
    gfx_render_list_destroy();
#endif // #if defined(USE_GL3) || defined(USE_GLES) || defined(USE_GL1)
    return ret;
#else
    Run();
    SDL_Quit();
    str_terminate();
#if defined(USE_GL3) || defined(USE_GLES) || defined(USE_GL1)
    gfx_render_list_destroy();
#endif
    return EXIT_SUCCESS; // the browser keeps the loop alive; main never returns
#endif
}
