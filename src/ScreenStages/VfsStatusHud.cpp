// SPDX-License-Identifier: AGPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 CrossUO Team

// CVfsStatusHud implementation. See the header for the drawing contract.
// State kept across frames: one stats copy (refreshed a few times a second,
// never per frame), the last activity tick and the previous byte count for
// the rate estimate. Nothing is drawn from a non-main thread: the fetch and
// demand workers only touch vfs internals, which vfs_hud_stats copies under
// the vfs state lock.

#include "VfsStatusHud.h"

#include <cmath>
#include <cstdint>
#include <stdio.h>
#include <string.h>

#include <external/gfx/glctx.h>
#include <xuocore/vfs.h>
#include <xuocore/vfs_fetch.h>

#include "../GameWindow.h"
#include "../Globals.h"
#include "../Managers/FontsManager.h"
#include "../Renderer/RenderAPI.h"

namespace
{
constexpr uint8_t VFS_HUD_FONT = 3;
constexpr uint16_t VFS_HUD_COLOR = 0x0386;         // restful blue-gray
constexpr uint16_t VFS_HUD_COLOR_WARN = 0x0034;    // placeholders in use
constexpr uint16_t VFS_HUD_COLOR_OFFLINE = 0x0028; // offline badge
constexpr uint16_t VFS_HUD_COLOR_STREAM = 0x0021;  // streaming: red, pulsing
constexpr int VFS_HUD_MARGIN = 6;
constexpr int VFS_HUD_REFRESH_MS = 250;   // stats poll period
constexpr int VFS_HUD_IDLE_MS = 2000;     // fade-out delay after activity
constexpr int VFS_HUD_PULSE_MS = 900;     // streaming pulse period
constexpr float VFS_HUD_PULSE_MIN = 0.3f; // pulse alpha floor (bright at 1.0)

// the font texture pixel order (mirrors CFontsManager's context-cached
// choice: desktop GL samples packed BGRA with alpha in the LOW byte, ES
// plain RGBA with alpha in the HIGH byte)
bool vfs_hud_font_rgba()
{
    static const bool es = glctx_caps_get()->is_es;
    return es;
}

// draws `text` in `color` with a scaled alpha (0..1): the glyph texture is
// regenerated per frame anyway (DrawA does the same), so only the alpha byte
// of each pixel is rewritten before upload
void vfs_hud_draw_faded(
    uint8_t font, const char *text, uint16_t color, int x, int y, float alpha)
{
    CTextSprite *th = g_FontManager.AllocateTextSprite();
    auto pixels = g_FontManager.GeneratePixelsA(font, *th, text, color, 0, TS_LEFT, 0);
    if (pixels.empty())
        return;
    const uint8_t alphaByte = uint8_t(alpha * 255.0f + 0.5f);
    for (auto &px : pixels)
    {
        if (px == 0u)
            continue;
        if (vfs_hud_font_rgba())
        {
            px = (px & 0x00FFFFFFu) | (uint32_t(alphaByte) << 24);
        }
        else
        {
            px = (px & 0xFFFFFF00u) | uint32_t(alphaByte);
        }
    }
    th->Init(th->Width, th->Height, pixels.data(), true);
    // blend is opt-in per draw in this renderer: without it the texture
    // alpha is ignored and the fade would not show
    RenderAdd_SetBlend(
        g_renderCmdList,
        BlendStateCmd{ BlendFactor::BlendFactor_SrcAlpha,
                       BlendFactor::BlendFactor_OneMinusSrcAlpha });
    th->Draw(x, y);
    RenderAdd_DisableBlend(g_renderCmdList);
}

// human-readable byte count ("1.2 MB"); small fixed buffer, called at the
// poll period only
void vfs_hud_size(uint64_t bytes, char *out, size_t cap)
{
    if (bytes >= uint64_t(1024) * 1024 * 1024)
        snprintf(out, cap, "%.1f GB", double(bytes) / (1024.0 * 1024.0 * 1024.0));
    else if (bytes >= 1024 * 1024)
        snprintf(out, cap, "%.1f MB", double(bytes) / (1024.0 * 1024.0));
    else if (bytes >= 1024)
        snprintf(out, cap, "%.0f KB", double(bytes) / 1024.0);
    else
        snprintf(out, cap, "%llu B", (unsigned long long)bytes);
}
} // namespace

void CVfsStatusHud::Draw()
{
    if (!vfs_enabled())
        return; // zero cost when streaming is off

    static VfsStats s_stats;
    static uint64_t s_last_poll = 0;
    static uint64_t s_last_activity = 0;
    static uint64_t s_prev_bytes = 0;
    static uint64_t s_bytes_per_sec = 0;

    const uint64_t now = g_Ticks;
    if (s_last_poll == 0 || s_last_poll + VFS_HUD_REFRESH_MS <= now)
    {
        vfs_hud_stats(&s_stats);
        vfs_fetch_stats fetch_stats;
        vfs_fetch_stats_get(&fetch_stats);
        // rate: bytes landed since the previous poll, smoothed towards 1s
        const uint64_t delta =
            s_stats.bytes_done > s_prev_bytes ? s_stats.bytes_done - s_prev_bytes : 0;
        s_bytes_per_sec = (s_bytes_per_sec * 3 + delta * (1000 / VFS_HUD_REFRESH_MS)) / 4;
        s_prev_bytes = s_stats.bytes_done;

        // activity: requests in flight, bytes landing, or placeholders held
        if (fetch_stats.inflight > 0 || delta > 0 || s_stats.stubs_active > 0)
            s_last_activity = now;
        s_last_poll = now;
    }

    // hidden entirely after the idle period (boot progress has its own path)
    if (s_last_activity == 0 || s_last_activity + VFS_HUD_IDLE_MS < now)
        return;

    const bool offline = vfs_get_params().offline;
    const bool streaming = s_stats.bytes_total > 0 && s_stats.bytes_done < s_stats.bytes_total;
    const bool placeholders = s_stats.stubs_active > 0;
    if (!streaming && !placeholders && !offline)
    {
        return; // complete and idle: nothing to say
    }

    // compose all active states: streaming progress, placeholders in use and
    // the offline badge ride along together
    char text[192] = {};
    if (streaming)
    {
        const int percent = int((s_stats.bytes_done * 100) / s_stats.bytes_total);
        if (s_bytes_per_sec > 0)
        {
            char rate[32];
            char total[32];
            vfs_hud_size(s_bytes_per_sec, rate, sizeof(rate));
            vfs_hud_size(s_stats.bytes_total, total, sizeof(total));
            snprintf(text, sizeof(text), "streaming %d%% (%s/s of %s)", percent, rate, total);
        }
        else
        {
            snprintf(text, sizeof(text), "streaming %d%%", percent);
        }
    }
    if (placeholders)
    {
        // warn while part of the world still lives on placeholders
        const size_t used = strlen(text);
        snprintf(
            text + used, sizeof(text) - used, "%splaceholders: %llu", used != 0 ? " | " : "",
            (unsigned long long)s_stats.stubs_active);
    }
    if (offline)
    {
        const size_t used = strlen(text);
        snprintf(text + used, sizeof(text) - used, "%soffline", used != 0 ? " | " : "");
    }

    // the most urgent state colors the whole line: placeholders in use, then
    // the offline badge, then the streaming line - which pulses red so it
    // is impossible to miss mid-game
    uint16_t color = VFS_HUD_COLOR;
    bool pulse = false;
    if (placeholders)
    {
        color = VFS_HUD_COLOR_WARN;
    }
    else if (offline)
    {
        color = VFS_HUD_COLOR_OFFLINE;
    }
    else
    {
        color = VFS_HUD_COLOR_STREAM;
        pulse = true;
    }

    const int width = g_FontManager.GetWidthA(VFS_HUD_FONT, text);
    const auto size = g_GameWindow.GetSize();
    const int x = size.Width - width - VFS_HUD_MARGIN;
    if (!pulse)
    {
        g_FontManager.DrawA(VFS_HUD_FONT, text, color, x, VFS_HUD_MARGIN);
        return;
    }
    // ~1.1 Hz sine fade between the alpha floor and full brightness
    const float phase = float(now % uint64_t(VFS_HUD_PULSE_MS)) / float(VFS_HUD_PULSE_MS);
    const float alpha =
        VFS_HUD_PULSE_MIN + (1.0f - VFS_HUD_PULSE_MIN) * (0.5f - 0.5f * cosf(phase * 6.2831853f));
    vfs_hud_draw_faded(VFS_HUD_FONT, text, color, x, VFS_HUD_MARGIN, alpha);
}
