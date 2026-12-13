// SPDX-License-Identifier: AGPL-3.0-or-later
// SPDX-FileCopyrightText: 2020 Danny Angelo Carminati Grein

#include "Config.h"
#include "Misc.h"

#include "Constants.h"
#include "Platform.h"

#include "Globals.h"
#include <cstdint>
#include <xuocore/uodata.h>
#include <xuocore/text_parser.h>
#include <xuocore/http.h>
#include <common/logging/logging.h>
#include <common/fs.h>
#include <common/str.h>
#include <sstream>
#include <cstdio>
#include <common/utils.h>
#include <xuocore/enumlist.h>
#include <xuocore/client_info.h>
#include "Managers/PacketManager.h"
#include "Managers/ConnectionManager.h"
#include "ScreenStages/BaseScreen.h"
#include "ScreenStages/MainScreen.h"
#include "white_label.h"

#include <external/popts.h>
extern po::parser g_cli;

#define CROSSUO_CONFIG "crossuo.cfg"

Config g_Config;

// parse scopes: which key groups a config file layer applies (see
// ParseConfigFile) - global client prefs, shard-scoped state, or both
enum
{
    MSCC_SCOPE_GLOBAL,
    MSCC_SCOPE_SHARD,
    MSCC_SCOPE_ALL
};

enum
{
    MSCC_NONE,
    MSCC_ACTID,
    MSCC_ACTPWD,
    MSCC_REMEMBERPWD,
    MSCC_AUTOLOGIN,
    MSCC_THE_ABYSS,
    MSCC_ASMUT,
    MSCC_CUSTOM_PATH,
    MSCC_LOGIN_SERVER,
    MSCC_CLIENT_VERSION,
    MSCC_PROTOCOL_CLIENT_VERSION,
    MSCC_USE_CRYPT,
    MSCC_USE_KEYS,
    MSCC_USE_VERDATA,
    MSCC_CLIENT_TYPE,
    MSCC_LOCALE_OVERRIDE,
    MSCC_REPORT_LANGUAGE,
    MSCC_SEED_OVERRIDE,
    MSCC_SYSTEM_CHECK_OVERRIDE,
    MSCC_SHARD_NAME,
    MSCC_DATA_PRODUCT_URL,
    MSCC_DATA_INSTALL_MODE,
    MSCC_SHARD_WEB,
    MSCC_SHARD_ACCOUNT,
    MSCC_SHARD_HELP,
    MSCC_SHARD_VIDEO,
    MSCC_SHARD_CREDITS,
    MSCC_SHARD_OTHER,
    MSCC_SHARD_COMMUNITY,
    MSCC_LOGIN_THEME,
    MSCC_IGNORE_RELAY,
    MSCC_SEND_PING,
    MSCC_ASSISTANT,
    MSCC_ASK_URL_HANDLER,
    MSCC_COUNT,
};

namespace config
{
struct Modified
{
    bool UseVerdata = false;
    bool ClientFlag = false;
    bool ProtocolVersion = false;
    bool ClientVersion = false;
};

struct ConfigEntry
{
    uint32_t key;
    const char *key_name;
};

static const ConfigEntry s_Keys[] = {
    { MSCC_ACTID, "acctid" },
    { MSCC_ACTPWD, "acctpassword" },
    { MSCC_REMEMBERPWD, "rememberacctpw" },
    { MSCC_AUTOLOGIN, "autologin" },
    { MSCC_THE_ABYSS, "theabyss" },
    { MSCC_ASMUT, "asmut" },
    { MSCC_CUSTOM_PATH, "custompath" },
    { MSCC_LOGIN_SERVER, "loginserver" },
    { MSCC_CLIENT_VERSION, "clientversion" },
    { MSCC_PROTOCOL_CLIENT_VERSION, "protocolclientversion" },
    { MSCC_USE_CRYPT, "crypt" },
    { MSCC_USE_KEYS, "keys" },
    { MSCC_USE_VERDATA, "useverdata" },
    { MSCC_CLIENT_TYPE, "clienttype" },
    { MSCC_LOCALE_OVERRIDE, "language" },
    { MSCC_REPORT_LANGUAGE, "reportlanguage" },
    { MSCC_SEED_OVERRIDE, "seedoverride" },
    { MSCC_SYSTEM_CHECK_OVERRIDE, "systemcheckoverride" },
    { MSCC_SHARD_NAME, "shardname" },
    { MSCC_DATA_PRODUCT_URL, "producturl" },
    { MSCC_DATA_INSTALL_MODE, "installmode" },
    { MSCC_SHARD_WEB, "shardweb" },
    { MSCC_SHARD_ACCOUNT, "shardaccount" },
    { MSCC_SHARD_HELP, "shardhelp" },
    { MSCC_SHARD_VIDEO, "shardvideo" },
    { MSCC_SHARD_CREDITS, "shardcredits" },
    { MSCC_SHARD_OTHER, "shardother" },
    { MSCC_SHARD_COMMUNITY, "shardcommunity" },
    { MSCC_LOGIN_THEME, "logintheme" },
    { MSCC_IGNORE_RELAY, "ignorerelay" },
    { MSCC_SEND_PING, "sendping" },
    { MSCC_ASSISTANT, "assistant" },
    { MSCC_ASK_URL_HANDLER, "askurlhandler" },
    { MSCC_COUNT, nullptr },
};
static_assert(countof(s_Keys) == MSCC_COUNT, "missing config entry");

// shard-scoped keys: everything that identifies a shard or belongs to its
// session (identity, presentation, credentials, protocol/data overrides).
// These persist per shard in crossuo-<shard>.cfg instead of the global
// crossuo.cfg, so shards stay independent of each other regardless of the
// order they are loaded in and of the keys their profiles carry
bool IsShardScopedKey(uint32_t key)
{
    switch (key)
    {
        case MSCC_ACTID:
        case MSCC_ACTPWD:
        case MSCC_REMEMBERPWD:
        case MSCC_AUTOLOGIN:
        case MSCC_THE_ABYSS:
        case MSCC_ASMUT:
        case MSCC_CLIENT_TYPE:
        case MSCC_IGNORE_RELAY:
        case MSCC_CUSTOM_PATH:
        case MSCC_LOGIN_SERVER:
        case MSCC_CLIENT_VERSION:
        case MSCC_PROTOCOL_CLIENT_VERSION:
        case MSCC_USE_CRYPT:
        case MSCC_USE_VERDATA:
        case MSCC_LOCALE_OVERRIDE:
        case MSCC_REPORT_LANGUAGE:
        case MSCC_SEED_OVERRIDE:
        case MSCC_SYSTEM_CHECK_OVERRIDE:
        case MSCC_SHARD_NAME:
        case MSCC_DATA_PRODUCT_URL:
        case MSCC_DATA_INSTALL_MODE:
        case MSCC_SHARD_WEB:
        case MSCC_SHARD_ACCOUNT:
        case MSCC_SHARD_HELP:
        case MSCC_SHARD_VIDEO:
        case MSCC_SHARD_CREDITS:
        case MSCC_SHARD_OTHER:
        case MSCC_SHARD_COMMUNITY:
        case MSCC_LOGIN_THEME:
            return true;
        default:
            return false;
    }
}

static uint32_t GetConfigKey(const astr_t &key)
{
    auto str = str_lower(key);
    for (int i = 0; s_Keys[i].key_name; i++)
    {
        if (str == s_Keys[i].key_name)
        {
            return s_Keys[i].key;
        }
    }
    return MSCC_NONE;
}

} // namespace config

static config::Modified s_Mark;

static uint32_t ParseVersion(const char *versionStr)
{
    if (!versionStr || !versionStr[0])
    {
        return CV_LATEST;
    }

    int a = 0, b = 0, c = 0, d = 0;
    char extra[16]{};
    char tok = 0;
    sscanf(versionStr, "%d.%d.%d%s", &a, &b, &c, extra);

    if (strlen(extra))
    {
        tok = extra[0];
        if (tok == '.')
        {
            sscanf(extra, ".%d", &d);
        }
        else if (tok >= 'a' && tok <= 'z')
        {
            d = tok;
        }
    }

    return VERSION(a, b, c, d);
}

static CLIENT_FLAG GetClientTypeFromString(const astr_t &str)
{
    auto client = str_lower(str);
    if (client == "t2a")
    {
        return CF_T2A;
    }
    if (client == "re")
    {
        return CF_RE;
    }
    if (client == "td")
    {
        return CF_TD;
    }
    if (client == "lbr")
    {
        return CF_LBR;
    }
    if (client == "aos")
    {
        return CF_AOS;
    }
    if (client == "se")
    {
        return CF_SE;
    }
    if (client == "sa")
    {
        return CF_SA;
    }

    return CF_UNDEFINED;
}

static const char *GetClientTypeString(uint16_t clientFlag)
{
    switch (clientFlag)
    {
        case CF_T2A:
            return "t2a";
        case CF_RE:
            return "re";
        case CF_TD:
            return "td";
        case CF_LBR:
            return "lbr";
        case CF_AOS:
            return "aos";
        case CF_SE:
            return "se";
        case CF_SA:
            return "sa";
        default:
            break;
    }
    return "";
}

uint32_t GetClientFlagMask()
{
    if (g_Config.ClientFlag == CF_UNDEFINED || g_Config.ClientFlag > CF_SA)
    {
        return 0;
    }
    return g_Config.ClientFlag ? (uint32_t(g_Config.ClientFlag) << 1) - 1 : 0;
}

static const char *GetClientTypeName(CLIENT_FLAG clientFlag)
{
    switch (clientFlag)
    {
        case CF_T2A:
            return "The Second Age (T2A)";
        case CF_RE:
            return "Renaissance";
        case CF_TD:
            return "Third Dawn";
        case CF_LBR:
            return "Lord Blackthorn's Revenge";
        case CF_AOS:
            return "Age Of Shadows";
        case CF_SE:
            return "Samurai Empire";
        case CF_SA:
            return "Stygian Abyss";
        default:
            break;
    }
    return "";
}

static CLIENT_FLAG GetClientType(uint32_t version)
{
    if (version < CV_200)
    {
        return CF_T2A;
    }
    if (version < CV_300)
    {
        return CF_RE;
    }
    if (version < CV_308)
    {
        return CF_TD;
    }
    if (version < CV_308Z)
    {
        return CF_LBR;
    }
    if (version < CV_405A)
    {
        // >=3.0.8z
        return CF_AOS;
    }
    if (version < CV_60144)
    {
        return CF_SE;
    }
    return CF_SA;
}

// Reference: https://github.com/polserver/polserver/blob/5c747bb88123945bb892d3d793b89afcb1dc645a/pol-core/pol/crypt/cryptkey.cpp
static void SetClientCrypt(uint32_t version)
{
    if (version == CV_200X)
    {
        if (!g_Config.ClientKeysSet)
        {
            g_Config.Key1 = 0x2D13A5FC;
            g_Config.Key2 = 0x2D13A5FD;
            g_Config.Key3 = 0xA39D527F;
        }
        g_Config.EncryptionType = ET_203;
        return;
    }

    if (!g_Config.ClientKeysSet)
    {
        int a = (version >> 24) & 0xff;
        int b = (version >> 16) & 0xff;
        int c = (version >> 8) & 0xff;

        int temp = ((a << 9 | b) << 10 | c) ^ ((c * c) << 5);
        g_Config.Key2 = (temp << 4) ^ (b * b) ^ (b * 0x0B000000) ^ (c * 0x380000) ^ 0x2C13A5FD;
        temp = (((a << 9 | c) << 10 | b) * 8) ^ (c * c * 0x0c00);
        g_Config.Key3 = temp ^ (b * b) ^ (b * 0x6800000) ^ (c * 0x1c0000) ^ 0x0A31D527F;

        // Configurator does this, not sure why
        // lets keep compatibility until we understand more
        g_Config.Key1 = g_Config.Key2 - 1;
    }

    if (version < VERSION(1, 25, 35, 0))
    {
        g_Config.EncryptionType = ET_OLD_BFISH;
    }
    else if (version == VERSION(1, 25, 36, 0))
    {
        g_Config.EncryptionType = ET_1_25_36;
    }
    else if (version < CV_200)
    {
        g_Config.EncryptionType = ET_BFISH;
    }
    else if (version <= VERSION(2, 0, 3, 0))
    {
        g_Config.EncryptionType = ET_203;
    }
    else
    {
        g_Config.EncryptionType = ET_TFISH;
    }
}

static void ClientVersionFixup(bool overrideProtocolVersion)
{
    g_Config.ClientVersion = ParseVersion(g_Config.ClientVersionString.c_str());
    g_Config.ProtocolClientVersion = g_Config.ClientVersion;
    if (overrideProtocolVersion)
    {
        g_Config.ProtocolClientVersion = ParseVersion(g_Config.ProtocolClientVersionString.c_str());
    }
    else
    {
        g_Config.ProtocolClientVersionString = g_Config.ClientVersionString;
    }
    SetClientCrypt(g_Config.ProtocolClientVersion);

    const bool useVerdata = g_Config.ClientVersion < CV_500A;
    const auto clientType = GetClientType(g_Config.ClientVersion);

    if (g_Config.ClientVersion < CV_500A)
    {
        g_MapSize[0].Width = 6144;
        g_MapSize[1].Width = 6144;
    }

    if (!g_Config.UseCrypt)
    {
        g_Config.EncryptionType = ET_NOCRYPT;
    }

    if (g_Config.ClientVersion >= CV_70331)
    {
        g_MaxViewRange = MAX_VIEW_RANGE_NEW;
    }
    else
    {
        g_MaxViewRange = MAX_VIEW_RANGE_OLD;
    }

    g_PacketManager.ConfigureClientVersion(g_Config.ProtocolClientVersion);

    if (!s_Mark.ClientFlag)
    {
        g_Config.ClientFlag = clientType;
    }
    if (!s_Mark.UseVerdata)
    {
        g_Config.UseVerdata = useVerdata;
    }
}

// apply the defaults a config file would have set up when there is none:
// the streamed install is always the current uop distribution, so the
// client version defaults to the latest known one and everything derived
// from it (cryptography, client type, packet layout, view range) follows
void ApplyClientVersionDefaults()
{
    char str[32] = {};
    client_version_string(CV_LATEST, str, sizeof(str));
    g_Config.ClientVersionString = str;
    g_Config.ClientVersion = CV_LATEST;
    ClientVersionFixup(false);
}

// command-line override of the version markers (--clientversion /
// --protocolversion / --clienttype): mirrors a config file entry - the
// strings are set and everything derived from them (cryptography, client
// type, packet layout, view range, verdata) is refixed. An empty argument
// leaves its marker untouched; a protocol version set by the config file
// keeps winning unless the command line sets one too.
void ApplyClientVersionOverride(
    const astr_t &client_version, const astr_t &protocol_version, const astr_t &client_type)
{
    if (client_version.empty() && protocol_version.empty() && client_type.empty())
    {
        return;
    }
    if (!client_version.empty())
    {
        g_Config.ClientVersionString = client_version;
        g_Config.ClientVersionModified = true;
    }
    bool protocol_overridden = false;
    if (!protocol_version.empty())
    {
        g_Config.ProtocolClientVersionString = protocol_version;
        protocol_overridden = true;
    }
    const auto flag = GetClientTypeFromString(client_type);
    if (flag != CF_UNDEFINED)
    {
        g_Config.ClientFlag = (uint16_t)flag;
        s_Mark.ClientFlag = true; // the CLI is the last word on the client type
    }
    ClientVersionFixup(protocol_overridden || s_Mark.ProtocolVersion);
}

static fs_path GetDefaultConfigFile()
{
#if defined(XUO_EMSC)
    // web: the config is per shard - each shard keeps its own saved
    // account/password instead of sharing the root crossuo.cfg (the shard
    // picker passes --shard; sessions without one fall through to the
    // shared root file, matching the previous behavior). The file lives
    // under FilePath() = /data/crossuo, the page-persisted tree, so the
    // idbfs whitelist picks it up with no shell changes
    if (g_cli["shard"].was_set() && !g_cli["shard"].get().string.empty())
    {
        const astr_t shard = SanitizeShardName(g_cli["shard"].get().string);
        return FilePath((astr_t("crossuo-") + shard + ".cfg").c_str());
    }
#endif
    const auto local_exe = ExeFilePath(CROSSUO_CONFIG);
    if (fs_path_exists(local_exe))
        return local_exe;
    return FilePath(CROSSUO_CONFIG);
}

// hotlinking: -c/--config (and bare crossuo:// links from the OS URL
// handler, rewritten to --config in main) accept remote configs:
// crossuo://<host>/<path>/<config>.cfg (https:// is used, http is tried as
// a fallback) and plain http:// / https:// urls. The fetched body is
// cached under the appdata tree as remote-<fnv1a(url)>.cfg; every boot
// re-fetches and the cache is only used when the fetch fails, so links
// always answer with the live config and keep working offline once seen.
// Saving never writes back into the cache: the session config lands on the
// default crossuo.cfg instead (same rule as the launcher's --config latch).
static bool IsConfigUrl(const astr_t &value)
{
    return value.rfind("crossuo://", 0) == 0 || value.rfind("http://", 0) == 0 ||
           value.rfind("https://", 0) == 0;
}

static astr_t ConfigUrlToHttp(const astr_t &url)
{
    if (url.rfind("crossuo://", 0) != 0)
    {
        return url;
    }
    // crossuo://host/path -> https://host/path (http is the fetch fallback)
    return "https://" + url.substr(strlen("crossuo://"));
}

static uint64_t ConfigUrlHash(const astr_t &url)
{
    uint64_t hash = 1469598103934665603ull;
    for (char c : url)
    {
        hash ^= uint8_t(c);
        hash *= 1099511628211ull;
    }
    return hash;
}

static fs_path FetchRemoteConfig(const astr_t &url)
{
    const auto http = ConfigUrlToHttp(url);
    char name[64] = {};
    snprintf(name, sizeof(name), "remote-%016llx.cfg", (unsigned long long)ConfigUrlHash(url));
    const auto cache = FilePath(name);
    Info(Config, "fetching remote config from: %s", http.c_str());

    http_init();
    http_response response;
    std::vector<astr_t> urls{ http };
    if (http.rfind("https://", 0) == 0)
    {
        // https refused (plain http server, no TLS): retry plain http once
        urls.push_back("http://" + http.substr(strlen("https://")));
    }
    bool fetched = false;
    for (const auto &candidate : urls)
    {
        if (http_get(candidate.c_str(), nullptr, 4 * 1024 * 1024, &response) &&
            response.status == 200)
        {
            fetched = true;
            break;
        }
    }
    if (!fetched)
    {
        Error(
            Config,
            "remote config fetch failed (status %ld): %s - using the last"
            " cached copy when available",
            response.status,
            http.c_str());
        return fs_path_exists(cache) ? cache : fs_path_from("");
    }
    // first run: the appdata tree may not exist yet (nothing else created
    // it before config load)
    fs_path_create(fs_path_from(fs_path_ascii(FilePath(""))));
    if (!fs_file_write(fs_path_ascii(cache), response.body.data(), response.body.size()))
    {
        Error(Config, "cannot write remote config cache: %s", fs_path_ascii(cache));
        return fs_path_from("");
    }
    return cache;
}

// priority order looking for a config file:
// 1. command line -c/--config option (local path or remote url)
// 2. crossuo.cfg on the side with executable
// 3. crossuo.cfg in the crossuo appdata
static fs_path GetConfigFile()
{
    if (!g_cli["config"].was_set())
    {
        return GetDefaultConfigFile();
    }

    const auto value = g_cli["config"].get().string;
    if (IsConfigUrl(value))
    {
        return FetchRemoteConfig(value);
    }
    return fs_path_from(value);
}

void ApplyLanguageSettings()
{
    if (g_Config.LocaleOverride.empty())
    {
        Platform::SetLanguageFromSystemLocale();
    }
    else
    {
        g_Language = str_lower(g_Config.LocaleOverride);
    }
    g_ServerLanguageReport = !g_Config.LocaleOverrideReport.empty()
                                 ? str_upper(g_Config.LocaleOverrideReport)
                                 : str_upper(g_Language);
}

size_t ParseByteList(const astr_t &text, uint8_t *out, size_t max)
{
    std::istringstream stream(text);
    size_t count = 0;
    astr_t token;
    while (count < max && stream >> token)
    {
        const auto value = std::stoul(token, nullptr, 16);
        if (value > 0xFF)
        {
            return 0;
        }
        out[count++] = uint8_t(value);
    }
    return count;
}

// parse one config file: scope filters which key groups apply
// (CONFIG_SCOPE_GLOBAL: client-wide keys only; CONFIG_SCOPE_SHARD:
// shard-scoped keys only; CONFIG_SCOPE_ALL: everything). ShardName is
// exempt from the GLOBAL filter: the global file's ShardName= is the
// last-used-shard pointer every load must see
static bool ParseConfigFile(const fs_path &configPath, uint32_t scope)
{
    fs_path cfg = configPath;
    Info(Config, "loading config from: '%s'", fs_path_ascii(cfg));
    if (!fs_path_exists(cfg))
    {
        cfg = fs_path_join(fs_path_current(), cfg);
    }

    if (!fs_path_exists(cfg))
    {
        Info(Config, "config not found");
        return false;
    }

    TextFileParser file(cfg, "=,", "#;", "");
    while (!file.IsEOF())
    {
        auto strings = file.ReadTokens(false); // Trim remove spaces from paths
        // section headers are a noop: the grammar is key-based, a file may
        // carry [crossuo] and/or [Shard] sections (a shards.cfg is directly
        // usable as a crossuo.cfg) and the keys are read regardless
        if (strings.empty())
            continue;
        if (strings[0][0] == '[')
            continue;
        const auto key = config::GetConfigKey(strings[0]);
        // scope filtering: a global load must not apply shard-scoped state
        // (a stale global ClientVersion would fight the shard's own), and a
        // shard-state load must not re-apply client-wide prefs
        if (scope == MSCC_SCOPE_GLOBAL && key != MSCC_SHARD_NAME &&
            config::IsShardScopedKey(key))
            continue;
        if (scope == MSCC_SCOPE_SHARD && key != MSCC_NONE && !config::IsShardScopedKey(key))
            continue;
        if (strings.size() == 1)
        {
            // the text parser drops empty values, so `key=` arrives as a
            // single token: assign the empty string as-is instead of keeping
            // the default (launcher profiles intentionally overwrite the
            // white-label defaults with shard-specific values)
            switch (key)
            {
                case MSCC_DATA_PRODUCT_URL:
                    g_Config.DataProductUrl.clear();
                    g_Config.DataProductUrlSet = true;
                    break;
                case MSCC_DATA_INSTALL_MODE:
                    g_Config.DataInstallMode.clear();
                    g_Config.DataInstallModeSet = true;
                    break;
                case MSCC_SHARD_WEB:
                    g_Config.ShardWeb.clear();
                    break;
                case MSCC_SHARD_ACCOUNT:
                    g_Config.ShardAccount.clear();
                    break;
                case MSCC_SHARD_HELP:
                    g_Config.ShardHelp.clear();
                    break;
                case MSCC_SHARD_VIDEO:
                    g_Config.ShardVideo.clear();
                    break;
                case MSCC_SHARD_CREDITS:
                    g_Config.ShardCredits.clear();
                    break;
                case MSCC_SHARD_OTHER:
                    g_Config.ShardOther.clear();
                    break;
                case MSCC_SHARD_COMMUNITY:
                    g_Config.ShardCommunity.clear();
                    break;
                default:
                    break;
            }
        }
        if (strings.size() >= 2)
        {
            if (key == MSCC_USE_KEYS)
            {
                Info(
                    Config,
                    "\t%s=%s,%s,%s,%s",
                    config::s_Keys[key - 1].key_name,
                    strings[1].c_str(),
                    strings[2].c_str(),
                    strings[3].c_str(),
                    strings[4].c_str());
            }
            else if (key != MSCC_NONE && key != MSCC_ACTPWD)
            {
                Info(Config, "\t%s=%s", config::s_Keys[key - 1].key_name, strings[1].c_str());
            }
            switch (key)
            {
                case MSCC_CLIENT_VERSION:
                {
                    g_Config.ClientVersionString = strings[1];
                    g_Config.ClientVersionModified = true;
                }
                break;
                case MSCC_PROTOCOL_CLIENT_VERSION:
                {
                    g_Config.ProtocolClientVersionString = strings[1];
                    s_Mark.ProtocolVersion = true;
                }
                break;
                case MSCC_CUSTOM_PATH:
                {
#if defined(XUO_EMSC)
                    // web: data always comes from the streaming install; a
                    // CustomPath here is a stale VFS path baked by an
                    // earlier session (or a native config) and must not
                    // disable streaming
#else
                    g_UOPath = fs_path_from(strings[1]);
                    fs_case_insensitive_init(g_UOPath);
                    g_Config.CustomPathSet = true;
#endif
                }
                break;
                case MSCC_ACTID:
                {
                    g_Config.Login = strings[1];
                    break;
                }
                case MSCC_ACTPWD:
                {
                    auto password = file.RawLine;
                    size_t pos = password.find_first_of('=');
                    g_Config.Password = password.substr(pos + 1, password.length() - (pos + 1));
                    break;
                }
                case MSCC_REMEMBERPWD:
                {
                    g_Config.SavePassword = str_to_bool(strings[1]);
                    break;
                }
                case MSCC_AUTOLOGIN:
                {
                    g_Config.AutoLogin = str_to_bool(strings[1]);
                    break;
                }
                case MSCC_THE_ABYSS:
                {
                    g_Config.TheAbyss = str_to_bool(strings[1]);
                    break;
                }
                case MSCC_ASMUT:
                {
                    g_Config.Asmut = str_to_bool(strings[1]);
                    break;
                }
                case MSCC_LOGIN_SERVER:
                {
                    g_Config.ServerAddress = strings[1];
                    if (strings.size() > 2)
                    {
                        g_Config.ServerPort = str_to_int(strings[2]);
                    }
                    break;
                }
                case MSCC_USE_CRYPT:
                {
                    g_Config.UseCrypt = str_to_bool(strings[1]);
                    break;
                }
                case MSCC_IGNORE_RELAY:
                {
                    g_Config.IgnoreRelay = str_to_bool(strings[1]);
                    break;
                }
                case MSCC_SEND_PING:
                {
                    g_Config.SendPing = str_to_bool(strings[1]);
                    break;
                }
                case MSCC_ASSISTANT:
                {
                    g_Config.AssistantEnabled = str_to_bool(strings[1]);
                    break;
                }
                case MSCC_ASK_URL_HANDLER:
                {
                    g_Config.AskUrlHandler = str_to_bool(strings[1]);
                    break;
                }
                case MSCC_USE_KEYS:
                {
                    g_Config.Key1 = str_to_int(strings[1], 16);
                    g_Config.Key2 = str_to_int(strings[2], 16);
                    g_Config.Key3 = str_to_int(strings[3], 16);
                    g_Config.Seed = str_to_int(strings[4], 16);
                    g_Config.UseCrypt = true;
                    g_Config.ClientKeysSet = true;
                    break;
                }
                case MSCC_USE_VERDATA:
                {
                    s_Mark.UseVerdata = true;
                    g_Config.UseVerdata = str_to_bool(strings[1]);
                    break;
                }
                case MSCC_CLIENT_TYPE:
                {
                    auto type = GetClientTypeFromString(strings[1]);
                    if (type != CF_UNDEFINED)
                    {
                        s_Mark.ClientFlag = true;
                        g_Config.ClientFlag = type;
                    }
                    break;
                }
                case MSCC_LOCALE_OVERRIDE:
                {
                    g_Config.LocaleOverride = str_upper(strings[1]);
                }
                break;
                case MSCC_REPORT_LANGUAGE:
                {
                    g_Config.LocaleOverrideReport = str_upper(strings[1]);
                }
                break;
                case MSCC_SEED_OVERRIDE:
                {
                    g_Config.SeedOverride = str_trim(strings[1]);
                }
                break;
                case MSCC_SYSTEM_CHECK_OVERRIDE:
                {
                    g_Config.SystemCheckOverride = str_trim(strings[1]);
                }
                break;
                case MSCC_SHARD_NAME:
                {
                    g_Config.ShardName = strings[1];
                    break;
                }
                case MSCC_DATA_PRODUCT_URL:
                {
                    g_Config.DataProductUrl = strings[1];
                    g_Config.DataProductUrlSet = true;
                    break;
                }
                case MSCC_DATA_INSTALL_MODE:
                {
                    // shard data-mode pin: "streaming" opts into the
                    // on-demand pipeline; "install" (or anything else - it
                    // is the default) uses the direct full download
                    g_Config.DataInstallMode = str_lower(str_trim(strings[1]));
                    g_Config.DataInstallModeSet = true;
                    break;
                }
                case MSCC_SHARD_WEB:
                {
                    g_Config.ShardWeb = strings[1];
                    break;
                }
                case MSCC_SHARD_ACCOUNT:
                {
                    g_Config.ShardAccount = strings[1];
                    break;
                }
                case MSCC_SHARD_HELP:
                {
                    g_Config.ShardHelp = strings[1];
                    break;
                }
                case MSCC_SHARD_VIDEO:
                {
                    g_Config.ShardVideo = strings[1];
                    break;
                }
                case MSCC_SHARD_CREDITS:
                {
                    g_Config.ShardCredits = strings[1];
                    break;
                }
                case MSCC_SHARD_OTHER:
                {
                    g_Config.ShardOther = strings[1];
                    break;
                }
                case MSCC_SHARD_COMMUNITY:
                {
                    // launcher-facing presentation link: accepted and stored,
                    // the client has no surface for it yet (see ShardHelp)
                    g_Config.ShardCommunity = strings[1];
                    break;
                }
                case MSCC_LOGIN_THEME:
                {
                    g_Config.LoginTheme = strings[1];
                    break;
                }
                default:
                    break;
            }
        }
    }
    return true;
}

// the per-shard state file name: crossuo-<shard>.cfg with the shard name
// lower-cased and underscore runs collapsed, so "UO Realms: Faerham
// Citadel" becomes crossuo-uo_realms_faerham_citadel.cfg
static astr_t ShardStateFileName(const astr_t &shard)
{
    astr_t name = str_lower(SanitizeShardName(shard));
    astr_t out;
    for (const char c : name)
    {
        if (c == '_')
        {
            if (out.empty() || out.back() != '_')
            {
                out += '_';
            }
        }
        else
        {
            out += c;
        }
    }
    while (!out.empty() && out.back() == '_')
    {
        out.pop_back();
    }
    if (!out.empty() && out.front() == '_')
    {
        out.erase(0, 1);
    }
    if (out.empty())
    {
        out = str_lower(SanitizeShardName(shard));
    }
    return out;
}

static fs_path ShardStateFile(const astr_t &shard)
{
    return FilePath((astr_t("crossuo-") + ShardStateFileName(shard) + ".cfg").c_str());
}

// pre-normalization naming: the sanitized name kept its original case and
// underscore runs ("crossuo-UO_Realms__Faerham_Citadel.cfg"). Older state
// files are still readable - the shutdown save relocates them under the
// new name
static fs_path LegacyShardStateFile(const astr_t &shard)
{
    return FilePath((astr_t("crossuo-") + SanitizeShardName(shard) + ".cfg").c_str());
}

static fs_path GetGlobalConfigFile()
{
#if defined(XUO_EMSC)
    // web: the per-shard state file is the --shard session file (see
    // GetDefaultConfigFile); the global layer is the shared root config
    return FilePath(CROSSUO_CONFIG);
#else
    const auto local_exe = ExeFilePath(CROSSUO_CONFIG);
    if (fs_path_exists(local_exe))
        return local_exe;
    return FilePath(CROSSUO_CONFIG);
#endif
}

// shard-scoped fields back to their defaults: used on a shard switch, so
// the previous shard's persisted state never bleeds into the new one (a
// themed shard must not hand its LoginTheme - or its login server,
// account, versions, links... - to a theme-less shard)
static void ResetShardScopedState()
{
    Config defaults;
    g_Config.Login = defaults.Login;
    g_Config.Password = defaults.Password;
    g_Config.SavePassword = defaults.SavePassword;
    g_Config.AutoLogin = defaults.AutoLogin;
    g_Config.CustomPath.clear();
    g_Config.CustomPathSet = false;
    g_Config.ServerAddress = defaults.ServerAddress;
    g_Config.ServerPort = defaults.ServerPort;
    g_Config.ClientVersionString = defaults.ClientVersionString;
    g_Config.ClientVersionModified = false;
    g_Config.ProtocolClientVersionString = defaults.ProtocolClientVersionString;
    s_Mark.ProtocolVersion = false;
    g_Config.UseCrypt = defaults.UseCrypt;
    g_Config.UseVerdata = defaults.UseVerdata;
    s_Mark.UseVerdata = false;
    g_Config.ClientFlag = defaults.ClientFlag;
    s_Mark.ClientFlag = false;
    g_Config.LocaleOverride.clear();
    g_Config.LocaleOverrideReport.clear();
    g_Config.SeedOverride.clear();
    g_Config.SystemCheckOverride.clear();
    g_Config.DataProductUrl = defaults.DataProductUrl;
    g_Config.DataProductUrlSet = false;
    g_Config.DataInstallMode.clear();
    g_Config.DataInstallModeSet = false;
    g_Config.ShardWeb = defaults.ShardWeb;
    g_Config.ShardAccount = defaults.ShardAccount;
    g_Config.ShardHelp = defaults.ShardHelp;
    g_Config.ShardVideo = defaults.ShardVideo;
    g_Config.ShardCredits = defaults.ShardCredits;
    g_Config.ShardOther.clear();
    g_Config.ShardCommunity.clear();
    g_Config.LoginTheme.clear();
}

bool LoadGlobalConfig()
{
    // layer 1: the global file carries client-wide preferences plus the
    // last-used shard identity (ShardName=)
    const auto globalPath = GetGlobalConfigFile();
    bool exists = ParseConfigFile(globalPath, MSCC_SCOPE_GLOBAL);

    // the active shard: the command line wins over the global pointer
    astr_t shard = g_Config.ShardName;
    if (g_cli["shard"].was_set() && !g_cli["shard"].get().string.empty())
    {
        shard = g_cli["shard"].get().string;
    }

    // layer 2: the shard's own state - independent of every other shard,
    // so a themed shard never bleeds its LoginTheme (or its login server,
    // account, versions, links...) into the next one
    fs_path stateFile = ShardStateFile(shard);
    if (!fs_path_exists(stateFile))
    {
        // adopt a pre-normalization state file when one exists
        const auto legacy = LegacyShardStateFile(shard);
        if (fs_path_exists(legacy))
        {
            stateFile = legacy;
        }
    }
    if (fs_path_exists(stateFile))
    {
        ParseConfigFile(stateFile, MSCC_SCOPE_SHARD);
    }
    else if (!shard.empty())
    {
        // migration bootstrap: a global file written before the shard
        // split carries the last shard's values inline - honor them for
        // this boot; the shutdown save relocates them into the shard file
        ParseConfigFile(globalPath, MSCC_SCOPE_SHARD);
    }
    else
    {
        // no shard: the pre-split single-config model - the global file
        // owns everything for this session (credentials, version, server)
        ParseConfigFile(globalPath, MSCC_SCOPE_ALL);
    }

    // layer 3: an explicit -c/--config profile is authoritative for the
    // keys it carries (launcher profiles, remote shard configs)
    if (g_cli["config"].was_set())
    {
        ParseConfigFile(GetConfigFile(), MSCC_SCOPE_ALL);
    }

    // the explicit profile may name a shard other than the boot identity:
    // that is a shard switch, so the state loaded for the old shard is
    // dropped (back to defaults) and the new shard's own profile is
    // re-applied - the surviving shard-scoped values are exactly the new
    // profile's, never the previous shard's leftovers
    if (SanitizeShardName(g_Config.ShardName) != SanitizeShardName(shard))
    {
        Info(Config, "shard switch: %s -> %s", shard.c_str(), g_Config.ShardName.c_str());
        ResetShardScopedState();
        if (g_cli["config"].was_set())
        {
            ParseConfigFile(GetConfigFile(), MSCC_SCOPE_ALL);
        }
    }

    ClientVersionFixup(s_Mark.ProtocolVersion);
    ApplyLanguageSettings();

    // create the shard state file on launch, not only on exit: a session
    // that never reaches the exit save (crash, force quit, a restart request
    // that tears the window down, or a player closing during the first data
    // download) would otherwise leave no crossuo-<shard>.cfg behind, and the
    // next boot would find the shard's identity gone (login server, version,
    // links, credentials all reset to defaults). Only a missing file is
    // created - an existing one keeps the values its session last saved
    if (!shard.empty() && !fs_path_exists(ShardStateFile(shard)))
    {
        SaveGlobalConfig();
    }
    return exists;
}

// the applied version markers and everything derived from them. Called AFTER
// the command-line override so the printed values are the ones in effect
// (the web shell passes the shard profile's version flags; there is no
// launcher report on that path)
void LogClientVersionInfo()
{
    char version[32];
    client_version_string(g_Config.ClientVersion, version, sizeof(version));

    Info(Client, "Client Emulation:");
    Info(Client, "\tClient Version: %s", g_Config.ClientVersionString.c_str());
    Info(Client, "\tEmulation Compatibility Version: %s (0x%08x)", version, g_Config.ClientVersion);
    Info(
        Client,
        "\tProtocol Compatibility Version: %s (0x%08x)",
        g_Config.ProtocolClientVersionString.c_str(),
        g_Config.ProtocolClientVersion);
    Info(
        Client,
        "\tCryptography: %08x %08x %08x %04x (%d)",
        g_Config.Key1,
        g_Config.Key2,
        g_Config.Key3,
        g_Config.Seed,
        g_Config.EncryptionType);
    Info(
        Client,
        "\tClient Type: %s (%d)",
        GetClientTypeName((CLIENT_FLAG)g_Config.ClientFlag),
        g_Config.ClientFlag);
    Info(Client, "\tUse Verdata: %d", g_Config.UseVerdata);
    Info(Client, "\tLanguage: %s (%s)", g_Language.c_str(), g_ServerLanguageReport.c_str());
    Info(Client, "\tUltima Online Path: %s", fs_path_ascii(g_UOPath));
}
void SaveGlobalConfig(bool launcher_apply)
{
    (void)launcher_apply;
    // the split config contract: the global file keeps client-wide
    // preferences plus the last-used shard pointer; everything scoped to
    // the active shard lands in its own crossuo-<shard>.cfg. Neither file
    // is ever a --config profile (those are read-only inputs): the latch
    // that used to redirect launcher/url sessions away from the profile
    // file is gone because the save targets are always client-owned files

    // 1] global file
    {
        const auto cfgPath = GetGlobalConfigFile();
        Info(Config, "saving global config to: %s", fs_path_ascii(cfgPath));
        FILE *cfg = fs_open(cfgPath, FS_WRITE);
        if (cfg != nullptr)
        {
            fprintf(cfg, "ShardName=%s\n", g_Config.ShardName.c_str());
            // the keys below are shard-scoped (config::IsShardScopedKey):
            // with an active shard they live in its own state file - a
            // global copy would survive shard switches and fight the shard's
            // own values on load. Only a shard-less session (the pre-split
            // single-config model) persists them here
            const bool no_shard = g_Config.ShardName.empty();
            if (no_shard)
            {
                fprintf(cfg, "AutoLogin=%s\n", (g_Config.AutoLogin ? "yes" : "no"));
                if (s_Mark.UseVerdata)
                {
                    fprintf(cfg, "UseVerdata=%s\n", (g_Config.UseVerdata ? "yes" : "no"));
                }
                if (g_Config.ClientVersionModified)
                {
                    fprintf(cfg, "ClientVersion=%s\n", g_Config.ClientVersionString.c_str());
                }
                if (s_Mark.ProtocolVersion)
                {
                    fprintf(
                        cfg,
                        "ProtocolClientVersion=%s\n",
                        g_Config.ProtocolClientVersionString.c_str());
                }
            }
            if (!g_Config.AskUrlHandler)
            {
                fprintf(cfg, "AskUrlHandler=no\n");
            }
            if (!g_Config.AssistantEnabled)
            {
                fprintf(cfg, "Assistant=no\n");
            }
            if (g_Config.ClientKeysSet)
            {
                fprintf(
                    cfg,
                    "Keys=0x%08x,0x%08x,0x%08x,0x%04x\n",
                    g_Config.Key1,
                    g_Config.Key2,
                    g_Config.Key3,
                    g_Config.Seed);
            }
            fflush(cfg);
            fs_close(cfg);
        }
        else
        {
            Error(Config, "cannot write global config: %s", fs_path_ascii(cfgPath));
        }
    }

    // 2] shard state file (the active shard's identity and session data);
    // no shard (the legacy single-config model) keeps everything in the
    // global file - writing here would create a junk "crossuo-.cfg"
    if (!g_Config.ShardName.empty())
    {
        const auto cfgPath = ShardStateFile(g_Config.ShardName);
        fs_path_create(fs_path_from(fs_path_ascii(FilePath(""))));
        Info(Config, "saving shard config to: %s", fs_path_ascii(cfgPath));
        FILE *cfg = fs_open(cfgPath, FS_WRITE);
        if (cfg == nullptr)
        {
            Error(Config, "cannot write shard config: %s", fs_path_ascii(cfgPath));
            return;
        }

        fprintf(cfg, "AcctID=%s\n", g_Config.Login.c_str());
        if (g_Config.SavePassword)
        {
            fprintf(cfg, "AcctPassword=%s\n", g_Config.Password.c_str());
            fprintf(cfg, "RememberAcctPW=yes\n");
        }
        else
        {
            fprintf(cfg, "AcctPassword=\n");
            fprintf(cfg, "RememberAcctPW=no\n");
        }
        fprintf(cfg, "AutoLogin=%s\n", (g_Config.AutoLogin ? "yes" : "no"));
        fprintf(cfg, "TheAbyss=%s\n", (g_Config.TheAbyss ? "yes" : "no"));
        fprintf(cfg, "Asmut=%s\n", (g_Config.Asmut ? "yes" : "no"));

        if (s_Mark.ClientFlag)
        {
            fprintf(cfg, "ClientType=%s\n", GetClientTypeString(g_Config.ClientFlag));
        }
        if (s_Mark.UseVerdata)
        {
            fprintf(cfg, "UseVerdata=%s\n", (g_Config.UseVerdata ? "yes" : "no"));
        }
        if (!g_Config.LocaleOverride.empty())
        {
            fprintf(cfg, "Language=%s\n", g_Config.LocaleOverride.c_str());
        }
        if (!g_Config.LocaleOverrideReport.empty())
        {
            fprintf(cfg, "ReportLanguage=%s\n", g_Config.LocaleOverrideReport.c_str());
        }
        if (!g_Config.SeedOverride.empty())
        {
            fprintf(cfg, "SeedOverride=%s\n", g_Config.SeedOverride.c_str());
        }
        if (!g_Config.SystemCheckOverride.empty())
        {
            fprintf(cfg, "SystemCheckOverride=%s\n", g_Config.SystemCheckOverride.c_str());
        }
        if (!g_Config.ShardName.empty())
        {
            fprintf(cfg, "ShardName=%s\n", g_Config.ShardName.c_str());
        }
        // shard presentation fields are only written when they differ from
        // the white-label defaults (ShardOther/ShardCommunity when
        // non-empty): baking defaults into every shard config would fight
        // shard switches driven by launcher profiles
        if (g_Config.DataProductUrl !=
            XUO_DEFAULT_DATA_PRODUCT_SERVER XUO_DEFAULT_DATA_PRODUCT_PATH)
        {
            fprintf(cfg, "ProductUrl=%s\n", g_Config.DataProductUrl.c_str());
        }
        // shard opt-in only: written when the shard set it, so the default
        // streaming mode stays the default on a fresh config
        if (g_Config.DataInstallModeSet && !g_Config.DataInstallMode.empty())
        {
            fprintf(cfg, "InstallMode=%s\n", g_Config.DataInstallMode.c_str());
        }
        if (g_Config.ShardWeb != XUO_DEFAULT_SHARD_WEB)
        {
            fprintf(cfg, "ShardWeb=%s\n", g_Config.ShardWeb.c_str());
        }
        if (g_Config.ShardAccount != XUO_DEFAULT_SHARD_ACCOUNT)
        {
            fprintf(cfg, "ShardAccount=%s\n", g_Config.ShardAccount.c_str());
        }
        if (g_Config.ShardHelp != XUO_DEFAULT_SHARD_HELP)
        {
            fprintf(cfg, "ShardHelp=%s\n", g_Config.ShardHelp.c_str());
        }
        if (g_Config.ShardVideo != XUO_DEFAULT_SHARD_VIDEO)
        {
            fprintf(cfg, "ShardVideo=%s\n", g_Config.ShardVideo.c_str());
        }
        if (g_Config.ShardCredits != XUO_DEFAULT_SHARD_CREDITS)
        {
            fprintf(cfg, "ShardCredits=%s\n", g_Config.ShardCredits.c_str());
        }
        if (!g_Config.ShardOther.empty())
        {
            fprintf(cfg, "ShardOther=%s\n", g_Config.ShardOther.c_str());
        }
        if (!g_Config.ShardCommunity.empty())
        {
            fprintf(cfg, "ShardCommunity=%s\n", g_Config.ShardCommunity.c_str());
        }
        // the login theme is shard presentation: written only when set, and
        // only into THIS shard's file, so a theme-less shard never inherits
        // a stale one regardless of load order
        if (!g_Config.LoginTheme.empty())
        {
            fprintf(cfg, "LoginTheme=%s\n", g_Config.LoginTheme.c_str());
        }
        fprintf(cfg, "Crypt=%s\n", (g_Config.UseCrypt ? "yes" : "no"));
        fprintf(cfg, "IgnoreRelay=%s\n", (g_Config.IgnoreRelay ? "yes" : "no"));

#if !defined(XUO_EMSC)
        // Streaming boots derive the data location from the shard name every
        // session, so the path is never persisted: a stale CustomPath pointing
        // at a deleted streamed install would bypass the streaming path on the
        // next launch (broken client / crash). Only a non-streaming session
        // (a real, player-managed install directory) saves it.
        if (!g_Config.StreamingMode && !fs_path_equal(g_UOPath, g_ExePath))
        {
            fprintf(cfg, "CustomPath=%s\n", fs_path_ascii(g_UOPath));
        }
#endif

        if (!g_Config.ServerAddress.empty())
        {
            fprintf(
                cfg, "LoginServer=%s,%d\n", g_Config.ServerAddress.c_str(), g_Config.ServerPort);
        }
        if (g_Config.ClientVersionModified)
        {
            fprintf(cfg, "ClientVersion=%s\n", g_Config.ClientVersionString.c_str());
        }
        if (s_Mark.ProtocolVersion)
        {
            fprintf(
                cfg, "ProtocolClientVersion=%s\n", g_Config.ProtocolClientVersionString.c_str());
        }
        fflush(cfg);
        fs_close(cfg);

        // a relocated pre-normalization state file has been superseded:
        // leaving it behind would resurrect stale state if the new file
        // is ever removed
        const auto legacy = LegacyShardStateFile(g_Config.ShardName);
        if (!fs_path_equal(legacy, cfgPath) && fs_path_exists(legacy))
        {
            fs_del(legacy);
        }
    }
}

bool ApplyClientProfile(
    const astr_t &login,
    const astr_t &password,
    bool save_password,
    bool autologin,
    const astr_t &character,
    const astr_t &loginserver,
    const astr_t &custom_path,
    const astr_t &client_version,
    const astr_t &client_type,
    bool crypt,
    const astr_t &shard_name)
{
    const bool connected = g_ConnectionManager.Connected();
    const bool booted = g_CurrentScreen != nullptr;
    const bool can_apply_live = !booted || (g_CurrentScreen == &g_MainScreen && !connected);

    const auto new_path = fs_path_from(custom_path);
    const bool path_changed = !custom_path.empty() && !fs_path_equal(g_UOPath, new_path);

    // 1] mirror the profile into the global configuration state
    if (!custom_path.empty())
    {
        g_UOPath = new_path;
        fs_case_insensitive_init(g_UOPath);
        g_Config.CustomPath = custom_path;
    }
    g_Config.Login = login;
    g_Config.Password = password;
    g_Config.SavePassword = save_password;
    g_Config.AutoLogin = autologin;
    g_Config.UseCrypt = crypt;
    if (!shard_name.empty())
    {
        g_Config.ShardName = shard_name;
    }

    // loginserver uses the config file format and may carry a port: "host,port"
    g_Config.ServerAddress = loginserver;
    g_Config.ServerPort = XUO_DEFAULT_SERVER_PORT;
    const auto comma = loginserver.find(',');
    if (comma != astr_t::npos)
    {
        g_Config.ServerAddress = loginserver.substr(0, comma);
        g_Config.ServerPort = (uint16_t)str_to_int(loginserver.substr(comma + 1));
    }

    if (!client_version.empty())
    {
        g_Config.ClientVersionString = client_version;
        g_Config.ClientVersionModified = true;
        s_Mark.ClientVersion = true;
    }
    const auto flag = GetClientTypeFromString(client_type);
    if (flag != CF_UNDEFINED)
    {
        g_Config.ClientFlag = (uint16_t)flag;
        s_Mark.ClientFlag = true;
    }

    ClientVersionFixup(s_Mark.ProtocolVersion);

    // 2] persist it, keeping the active configuration file in sync - as a
    // launcher apply it must not rewrite a --config profile: it lands on the
    // default crossuo.cfg instead (see SaveGlobalConfig)
    SaveGlobalConfig(true);

    // 3] apply live, when the client state allows it
    if (!can_apply_live)
    {
        return false;
    }

    if (booted)
    {
        g_MainScreen.SetAccounting(login, password);
        g_MainScreen.m_SavePassword->Checked = save_password;
        g_MainScreen.m_AutoLogin->Checked = autologin;
        if (!character.empty())
        {
            g_PacketManager.AutoLoginNames = astr_t("|") + character;
        }
        else
        {
            g_PacketManager.AutoLoginNames.clear();
        }
        // the login screen already loaded art from the old data path
        if (path_changed)
        {
            return false;
        }
    }
    return true;
}

bool ApplyShardProfile(const shard_profile &profile)
{
    // the shard name and the presentation links are applied directly; an
    // empty link resets to the white-label default so shard switches are
    // deterministic (see the contract in Config.h)
    g_Config.ShardName = profile.name;
    g_Config.ShardWeb = !profile.web.empty() ? profile.web : astr_t(XUO_DEFAULT_SHARD_WEB);
    g_Config.ShardAccount =
        !profile.account_page.empty() ? profile.account_page : astr_t(XUO_DEFAULT_SHARD_ACCOUNT);
    g_Config.ShardHelp = !profile.help.empty() ? profile.help : astr_t(XUO_DEFAULT_SHARD_HELP);
    g_Config.ShardVideo = !profile.video.empty() ? profile.video : astr_t(XUO_DEFAULT_SHARD_VIDEO);
    g_Config.ShardCredits =
        !profile.credits.empty() ? profile.credits : astr_t(XUO_DEFAULT_SHARD_CREDITS);
    g_Config.ShardOther = profile.other;
    g_Config.ShardCommunity = profile.community;
    // an empty theme keeps the current one (a shard without a themed login
    // screen must not wipe a theme the user picked)
    if (!str_trim(profile.login_theme).empty())
    {
        g_Config.LoginTheme = str_trim(profile.login_theme);
    }

    // shard-specific protocol overrides: a shard switch is deterministic, so
    // an empty value clears the override (a shard that needs one always
    // provides it in its profile) - same contract as the link resets above
    g_Config.SeedOverride = str_trim(profile.seed_override);
    g_Config.SystemCheckOverride = str_trim(profile.system_check_override);
    // the assistant is a client-local preference: only an explicit shard-level
    // constraint ("no") forces it off; an unconstrained profile keeps whatever
    // the client's crossuo.cfg currently says
    if (!str_trim(profile.assistant).empty())
    {
        g_Config.AssistantEnabled = str_to_bool(str_trim(profile.assistant));
    }
    g_Config.LocaleOverride = str_trim(profile.language);
    g_Config.LocaleOverrideReport = str_trim(profile.report_language);

    // an empty product url is not a reset: the launcher always sends a
    // complete profile, and live shard entries without an installer keep
    // whatever product url was in effect
    if (!profile.product_url.empty())
    {
        g_Config.DataProductUrl = profile.product_url;
        g_Config.DataProductUrlSet = true;
    }
    // same contract for the shard's data-mode pin: only a shard that set it
    // writes it ("streaming" = on-demand pipeline, "install" = direct full
    // download, which is the default anyway)
    if (!profile.install_mode.empty())
    {
        g_Config.DataInstallMode = str_lower(str_trim(profile.install_mode));
        g_Config.DataInstallModeSet = true;
    }

    // identity/credentials go through ApplyClientProfile for its live-apply
    // and needs-restart semantics. login/password/save_password/autologin
    // come from the current g_Config (assigning them back is a no-op), and
    // so does the data path: an empty custom_path is skipped there, and a
    // non-empty one is already reflected in g_UOPath, so a shard switch can
    // never report a data-path change (no spurious restart)
    //
    // `character` has no g_Config field: the live client keeps it in
    // g_PacketManager.AutoLoginNames ("|name[|name...]"), which
    // ApplyClientProfile rewrites as "|" + character - passing the current
    // list back (minus the leading separator) reproduces it byte for byte,
    // so shard selection leaves the auto-login character untouched
    auto character = g_PacketManager.AutoLoginNames;
    if (!character.empty() && character[0] == '|')
    {
        character.erase(0, 1);
    }

    return ApplyClientProfile(
        g_Config.Login,
        g_Config.Password,
        g_Config.SavePassword,
        g_Config.AutoLogin,
        character,
        profile.loginserver,
        g_Config.CustomPath,
        profile.clientversion,
        profile.clienttype,
        profile.crypt,
        profile.name);
}
