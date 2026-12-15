// SPDX-License-Identifier: AGPL-3.0-or-later
// SPDX-FileCopyrightText: 2020 Danny Angelo Carminati Grein

#pragma once

#undef ERROR

#if defined(XUO_EMSC)
#define LOGURU_STACKTRACES 0
#endif

#if !defined(DISABLE_LOG)

#define LOG_HEADER

#include <stdint.h>
#include <external/loguru.h>

#define STRINGIFY(x) #x
#define TOSTRING(x) STRINGIFY(x)
#define LOG_DECLARE_EXTERN(name) extern int g_log##name;
#define LOG_DECLARE_SYSTEM(name) int g_log##name;
#define LOG_DEFINE_SYSTEM(name) g_log##name = (int)eLogSystem::LogSystem##name;

using LogSystem = uint32_t;

enum eLogSystem : LogSystem
{
#define LOG_SYSTEM(id, name) LogSystem##name = 1 << id,
#include "loggers.h"
#undef LOG_SYSTEM
    LogSystemAll = ~0u,
    LogSystemNone = 0,
};

extern eLogSystem g_LogEnabled;

#define LOG_SYSTEM(id, name) LOG_DECLARE_EXTERN(name)
#include "loggers.h"
#undef LOG_SYSTEM

#define LOG_(system, level, ...)                                                                   \
    VLOG_IF_F(                                                                                     \
        (int)eLogSystem::LogSystem##system,                                                        \
        loguru::Verbosity_##level,                                                                 \
        (g_LogEnabled & eLogSystem::LogSystem##system),                                            \
        __VA_ARGS__)

#define LOG_DUMP_(system, level, ...)                                                              \
    if ((g_LogEnabled & eLogSystem::LogSystem##system) &&                                          \
        ((loguru::Verbosity_##level) <= loguru::current_verbosity_cutoff()))                       \
    LogHexBuffer(eLogSystem::LogSystem##system, int(level), __VA_ARGS__)

#define Info(system, ...) LOG_(system, INFO, __VA_ARGS__)
#define Warning(system, ...) LOG_(system, WARNING, __VA_ARGS__)
#define Error(system, ...) LOG_(system, ERROR, __VA_ARGS__)

typedef void (*fatalErrorCb)(const char *msg);
extern fatalErrorCb g_fatalErrorCb;
#define Fatal(system, friendly_msg, ...)                                                           \
    do                                                                                             \
    {                                                                                              \
        /* log BEFORE the modal dialog: the dialog blocks the thread, and a user who kills the    \
         * process at it must not lose the details (the log is the report evidence) */             \
        LOG_(system, FATAL, __VA_ARGS__);                                                          \
        if (g_fatalErrorCb)                                                                        \
        {                                                                                          \
            g_fatalErrorCb(friendly_msg);                                                          \
        }                                                                                          \
    } while (0);

#define ErrorMessage(system, friendly_msg, ...)                                                    \
    do                                                                                             \
    {                                                                                              \
        /* log BEFORE the modal dialog (see Fatal) */                                              \
        LOG_(system, ERROR, __VA_ARGS__);                                                          \
        if (g_fatalErrorCb)                                                                        \
        {                                                                                          \
            g_fatalErrorCb(friendly_msg);                                                          \
        }                                                                                          \
    } while (0);

#define INFO_DUMP(system, ...) LOG_DUMP_(system, 0, __VA_ARGS__)

#if defined(XUO_DEBUG)
#define TRACE(system, ...) LOG_(system, 9, __VA_ARGS__)
#define DEBUG(system, ...) LOG_(system, 1, __VA_ARGS__)
#define TRACE_DUMP(system, ...) LOG_DUMP_(system, 9, __VA_ARGS__)
#define DEBUG_DUMP(system, ...) LOG_DUMP_(system, 1, __VA_ARGS__)
#define SAFE_DEBUG_DUMP(system, ...) LOG_DUMP_(system, 2, __VA_ARGS__)
#else
#define TRACE(...)
#define DEBUG(...)
#define TRACE_DUMP(...)
// The packet hex dumps stay COMPILED IN for the emscripten build even in
// Release: the web client is diagnosed from its console log, and the only
// way to see packet flow there is these dumps. The runtime gate is
// g_LogEnabled (a build with logging stripped still costs nothing, and the
// callers guard on it via --packet-dump). Native release keeps them compiled
// out.
#if defined(XUO_EMSC)
#define DEBUG_DUMP(system, ...) LOG_DUMP_(system, 1, __VA_ARGS__)
#define SAFE_DEBUG_DUMP(system, ...) LOG_DUMP_(system, 2, __VA_ARGS__)
#else
#define DEBUG_DUMP(...)
#define SAFE_DEBUG_DUMP(...)
#endif
#endif

#else

#define TRACE(...)
#define DEBUG(...)
#define Info(...)
#define Warning(...)
#define Error(...)
#define Fatal(...)
#define TRACE_DUMP(...)
#define DEBUG_DUMP(...)
#define INFO_DUMP(...)
#define SAFE_DEBUG_DUMP(...)

#endif

void LogHexBuffer(eLogSystem system, int level, const char *title, uint8_t *buf, int size);
// `verbosity` raises loguru's stderr cutoff (default 1); level 2+ lets the
// hex packet dumps (SAFE_DEBUG_DUMP) through when their system is enabled
void LogInit(int argc, char *argv[], const char *filename, int verbosity = 1);
// raises the verbosity of an already-initialized log (CLI flags parsed after
// LogInit choose it)
void LogSetVerbosity(int verbosity, const char *file = nullptr);
