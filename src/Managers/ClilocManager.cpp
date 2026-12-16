// SPDX-License-Identifier: MIT
// SPDX-FileCopyrightText: 2016 Hotride

#include <algorithm>
#include <cassert>
#include <common/str.h>
#include "ClilocManager.h"
#include <map>
#include <xuocore/uodata.h>
#include "../Globals.h" // g_Language
#include "common/logging/logging.h"

CClilocManager g_ClilocManager;

// System (id < 1000000)
// Regular (id >= 1000000 && id < 3000000)
// Support (id >= 3000000)
typedef std::map<uint32_t, astr_t> ClilocMap;
static ClilocMap s_Cache;

#define CONVERT_CASE(b, x) b ? str_camel_case(x) : x

CCliloc::CCliloc(const astr_t &lang)
{
    Loaded = false;
    Language = lang;
    if (Language.length() != 0)
    {
        auto file = astr_t("Cliloc.") + lang;
        auto path = UOFilePath(file.c_str());
        Loaded = m_File.Load(path);
        if (Loaded && m_File.Loaded() && m_File.Size > 4)
        {
            // peek the magic at offset 3 (window peek on web, mapped byte on
            // native): the bwt-coded layout must decode into owned heap memory
            // up front - the sequential parser cannot walk the coded stream
            m_File.Seek(3);
            if (m_File.WindowByte() == 0x8E)
            {
                std::vector<uint8_t> coded = m_File.FileReadWhole();
                std::vector<uint8_t> out;
                if (bwt_decompress(coded, out))
                {
                    m_File.Attach(std::move(out));
                }
                else
                {
                    Error(Data, "%s: bwt decompression failed", file.c_str());
                    Loaded = false;
                }
            }
        }
    }
}

CCliloc::~CCliloc()
{
    m_File.Unload();
}

astr_t CCliloc::Load(uint32_t id, bool *found)
{
    astr_t result;
    if (Loaded)
    {
        m_File.ResetPtr();
        m_File.Move(6);
        while (!m_File.IsEOF())
        {
            auto currentID = m_File.ReadUInt32LE();
            m_File.Move(1);
            short len = m_File.ReadUInt16LE();
            if (currentID == id)
            {
                if (found != nullptr)
                {
                    *found = true;
                }
                if (len > 0)
                {
                    result = m_File.ReadString(len);
                    s_Cache[currentID] = result;
                }
                return result;
            }

            m_File.Move(len);
        }
    }
    return result;
}

astr_t CCliloc::GetX(int id, bool toCamelCase, const char *default_value)
{
    auto it = s_Cache.find(id);
    if (it != s_Cache.end() && !(*it).second.empty())
    {
        return CONVERT_CASE(toCamelCase, (*it).second);
    }

    bool found = false;
    astr_t result = Load(id, &found);
    if (Language != "enu")
    {
        result = g_ClilocManager.Cliloc("enu")->GetX(id, toCamelCase, default_value);
    }

    if (result.length() == 0)
    {
        if (default_value != nullptr)
        {
            result = default_value;
        }
        else if (!found)
        {
            // only an id absent from the file is a missing cliloc; an entry
            // present with an empty string stays empty (nothing to render)
            char str[50];
            snprintf(str, sizeof(str), "Unknown Cliloc #%i", id);
            result = str;
        }
    }
    return CONVERT_CASE(toCamelCase, result);
}

astr_t CCliloc::GetA(int id, bool toCamelCase, const char *default_value)
{
    return GetX(id, toCamelCase, default_value);
}

wstr_t CCliloc::GetW(int id, bool toCamelCase, const char *default_value)
{
    return wstr_from_utf8(GetX(id, toCamelCase, default_value));
}

CClilocManager::~CClilocManager()
{
    m_ENUCliloc = nullptr;
    m_LastCliloc = nullptr;
}

CCliloc *CClilocManager::Cliloc(const astr_t &lang)
{
    assert(str_lower(lang) == lang);
    auto language = lang.length() == 0 ? "enu" : lang;
    if (language == "enu")
    {
        if (m_ENUCliloc == nullptr)
        {
            m_ENUCliloc = (CCliloc *)Add(new CCliloc(language));
        }
        return m_ENUCliloc;
    }

    if (m_LastCliloc != nullptr && m_LastCliloc->Language == language)
    {
        if (!m_LastCliloc->Loaded)
        {
            return m_ENUCliloc;
        }
        return m_LastCliloc;
    }

    for (CCliloc *obj = (CCliloc *)m_Items; obj != nullptr; obj = (CCliloc *)obj->m_Next)
    {
        if (obj->Language == language)
        {
            if (!obj->Loaded)
            {
                return m_ENUCliloc;
            }
            m_LastCliloc = obj;
            return obj;
        }
    }

    auto *obj = (CCliloc *)Add(new CCliloc(language));
    if (!obj->Loaded)
    {
        return Cliloc("enu");
    }

    m_LastCliloc = obj;
    return obj;
}

wstr_t CClilocManager::ParseArgumentsToClilocString(int cliloc, bool toCamelCase, wstr_t args)
{
    while (args.length() != 0 && args[0] == L'\t')
    {
        args.erase(args.begin());
    }
    return ParseArgumentsToCliloc(cliloc, toCamelCase, args);
}

wstr_t CClilocManager::ParseXmfHtmlArgumentsToCliloc(int cliloc, bool toCamelCase, wstr_t args)
{
    while (args.length() != 0 && args[0] == L'@')
    {
        args.erase(std::remove(args.begin(), args.end(), L'@'), args.end());
    }
    return ParseArgumentsToCliloc(cliloc, toCamelCase, args);
}

wstr_t CClilocManager::ParseArgumentsToCliloc(int cliloc, bool toCamelCase, wstr_t args)
{
    auto message = Cliloc(g_Language)->GetW(cliloc, toCamelCase);
    std::vector<wstr_t> arguments;
    while (true)
    {
        size_t pos = args.find(L'\t');
        if (pos != astr_t::npos)
        {
            arguments.push_back(args.substr(0, pos));
            args = args.substr(pos + 1);
        }
        else
        {
            arguments.push_back(args);
            break;
        }
    }

    for (int i = 0; i < (int)arguments.size(); i++)
    {
        size_t pos1 = message.find(L'~');
        if (pos1 == astr_t::npos)
        {
            break;
        }

        size_t pos2 = message.find(L'~', pos1 + 1);
        if (pos2 == astr_t::npos)
        {
            break;
        }

        if (arguments[i].length() > 1 && *arguments[i].c_str() == L'#')
        {
            uint32_t id = str_to_int(arguments[i].c_str() + 1);
            arguments[i] = Cliloc(g_Language)->GetW(id, toCamelCase);
        }
        message.replace(pos1, pos2 - pos1 + 1, arguments[i]);
    }

    if (toCamelCase)
    {
        return wstr_camel_case(message);
    }
    return message;
}
