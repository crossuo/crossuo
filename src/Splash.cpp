// SPDX-License-Identifier: AGPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Danny Angelo Carminati Grein

#include "Splash.h"

#include "Renderer/RenderTypes.h"
#include "Renderer/RenderAPI.h"
#include "GameWindow.h"

#include <SDL3/SDL_video.h>
#include <common/logging/logging.h>
#include <cstdint>

// stb_image decodes the embedded cover; its implementation is instantiated
// here (the splash TU is always built, unlike the assistant that only uses
// the declarations)
#if defined(__GNUC__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-function"
#pragma GCC diagnostic ignored "-Wswitch-default"
#endif
#define STB_IMAGE_IMPLEMENTATION
#include <external/gfx/stb_image.h>
#if defined(__GNUC__)
#pragma GCC diagnostic pop
#endif

#include <stdlib.h>

#include <atomic>
#include <vector>
#include <cstring>

#include "cover.h" // generated: cover_png[], cover_png_size

#include <SDL3/SDL_events.h>

// The splash draws through the renderer's command list, which is the only
// API that exposes texture creation and quad drawing.

// The splash image is embedded at build time and decoded straight from memory.
// Everything here runs before the client's data files are loaded, so it must
// stay free of any dependency on CGame/g_FileManager/g_Index/...

namespace
{

struct SplashImage
{
    uint32_t width = 0;
    uint32_t height = 0;
    uint8_t *pixels = nullptr; // 32bpp, layout required by Render_CreateTexture2D
};

SplashImage s_image;
texture_handle_t s_texture = RENDER_TEXTUREHANDLE_INVALID;
bool s_decoded = false;
bool s_uploaded = false;

// a quit/close routed through the splash's event pump (see the pump): read
// by the boot stage from every backend (the web pump never sets it)
std::atomic<bool> s_quitRequested{ false };

// determinate progress bar (native bring-up): two 1x1 solid textures
// stretched into a bar under the splash image; web omits the bar - the
// browser shell page renders its own streaming progress line
#if !defined(XUO_EMSC)
texture_handle_t s_barBack = RENDER_TEXTUREHANDLE_INVALID;
texture_handle_t s_barFill = RENDER_TEXTUREHANDLE_INVALID;
float s_progress01 = 0.0f;
bool s_progressValid = false;

// install-mode progress line: a 6x10 bitmap font rasterized into one RGBA
// texture per text change (no font system exists at splash stage; ImGui has
// no context here either). White glyphs over a dark shadow, blended quads.
// two-line layout within the bar's width: the left slot carries the
// "Downloading <file>" part (left-aligned at the bar's left edge), the right
// slot the counters (right-aligned at the bar's right edge) - a single
// centered line would dance horizontally as the file name changes
char s_text[192] = {};
char s_textRight[96] = {};
bool s_textDirty = false;
texture_handle_t s_textTexture = RENDER_TEXTUREHANDLE_INVALID;
uint32_t s_textWidth = 0;
uint32_t s_textHeight = 0;
texture_handle_t s_textRightTexture = RENDER_TEXTUREHANDLE_INVALID;
uint32_t s_textRightWidth = 0;
uint32_t s_textRightHeight = 0;

// ASCII 32..126: 10 row bytes (6px wide, bit 5 = leftmost pixel) + advance
// width, baseline-anchored (generated from a monospace ttf, ~10px tall)
static const uint8_t kSplashFont[95][11] = {
    { 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x03, }, // ' '
    { 0x30, 0x30, 0x30, 0x30, 0x10, 0x10, 0x00, 0x00, 0x30, 0x30, 0x03, }, // '!'
    { 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x34, 0x34, 0x34, 0x34, 0x06, }, // '"'
    { 0x0A, 0x0A, 0x0A, 0x3F, 0x04, 0x14, 0x3E, 0x14, 0x14, 0x00, 0x07, }, // '#'
    { 0x08, 0x08, 0x3C, 0x20, 0x18, 0x0C, 0x02, 0x3C, 0x08, 0x08, 0x06, }, // '$'
    { 0x18, 0x28, 0x28, 0x1A, 0x04, 0x08, 0x16, 0x00, 0x01, 0x06, 0x07, }, // '%'
    { 0x0C, 0x10, 0x10, 0x10, 0x18, 0x29, 0x24, 0x26, 0x36, 0x1E, 0x07, }, // '&'
    { 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x10, 0x10, 0x10, 0x10, 0x03, }, // '''
    { 0x08, 0x10, 0x10, 0x10, 0x10, 0x10, 0x10, 0x10, 0x10, 0x08, 0x04, }, // '('
    { 0x30, 0x10, 0x10, 0x18, 0x18, 0x18, 0x18, 0x10, 0x10, 0x30, 0x04, }, // ')'
    { 0x00, 0x00, 0x00, 0x00, 0x08, 0x22, 0x1C, 0x1C, 0x22, 0x08, 0x07, }, // '*'
    { 0x00, 0x00, 0x00, 0x04, 0x04, 0x04, 0x3F, 0x04, 0x04, 0x04, 0x07, }, // '+'
    { 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x18, 0x18, 0x18, 0x10, 0x05, }, // ','
    { 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x3C, 0x05, }, // '-'
    { 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x30, 0x30, 0x04, }, // '.'
    { 0x02, 0x02, 0x06, 0x04, 0x04, 0x08, 0x08, 0x18, 0x10, 0x10, 0x07, }, // '/'
    { 0x0C, 0x1A, 0x13, 0x13, 0x13, 0x17, 0x13, 0x13, 0x1A, 0x0C, 0x07, }, // '0'
    { 0x1C, 0x1C, 0x0C, 0x0C, 0x0C, 0x0C, 0x0C, 0x0C, 0x0C, 0x1F, 0x07, }, // '1'
    { 0x1C, 0x26, 0x02, 0x02, 0x06, 0x04, 0x0C, 0x18, 0x30, 0x3E, 0x07, }, // '2'
    { 0x0C, 0x12, 0x02, 0x02, 0x0E, 0x02, 0x03, 0x03, 0x12, 0x1C, 0x07, }, // '3'
    { 0x06, 0x06, 0x0E, 0x0A, 0x12, 0x12, 0x3F, 0x02, 0x02, 0x02, 0x07, }, // '4'
    { 0x1E, 0x10, 0x10, 0x1C, 0x02, 0x02, 0x03, 0x02, 0x12, 0x1C, 0x07, }, // '5'
    { 0x0E, 0x18, 0x10, 0x10, 0x1E, 0x12, 0x13, 0x13, 0x12, 0x0E, 0x07, }, // '6'
    { 0x1F, 0x02, 0x02, 0x02, 0x06, 0x04, 0x04, 0x0C, 0x08, 0x08, 0x07, }, // '7'
    { 0x0E, 0x12, 0x13, 0x12, 0x0E, 0x12, 0x13, 0x13, 0x12, 0x0E, 0x07, }, // '8'
    { 0x0C, 0x12, 0x13, 0x13, 0x13, 0x0F, 0x03, 0x02, 0x02, 0x0C, 0x07, }, // '9'
    { 0x00, 0x00, 0x00, 0x30, 0x30, 0x00, 0x00, 0x00, 0x30, 0x30, 0x04, }, // ':'
    { 0x00, 0x18, 0x18, 0x00, 0x00, 0x00, 0x18, 0x18, 0x18, 0x10, 0x05, }, // ';'
    { 0x00, 0x00, 0x00, 0x01, 0x06, 0x1C, 0x30, 0x1C, 0x07, 0x01, 0x07, }, // '<'
    { 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x3F, 0x00, 0x00, 0x3F, 0x07, }, // '='
    { 0x00, 0x00, 0x00, 0x30, 0x18, 0x06, 0x03, 0x06, 0x18, 0x30, 0x07, }, // '>'
    { 0x1C, 0x12, 0x02, 0x06, 0x0C, 0x08, 0x08, 0x00, 0x08, 0x08, 0x07, }, // '?'
    { 0x0E, 0x12, 0x26, 0x2E, 0x29, 0x28, 0x2F, 0x24, 0x10, 0x0E, 0x07, }, // '@'
    { 0x0C, 0x0C, 0x0C, 0x14, 0x14, 0x12, 0x1E, 0x12, 0x22, 0x22, 0x07, }, // 'A'
    { 0x3E, 0x22, 0x23, 0x22, 0x3E, 0x22, 0x23, 0x23, 0x23, 0x3E, 0x07, }, // 'B'
    { 0x0E, 0x18, 0x10, 0x10, 0x10, 0x10, 0x10, 0x10, 0x18, 0x0E, 0x07, }, // 'C'
    { 0x1C, 0x12, 0x13, 0x13, 0x13, 0x13, 0x13, 0x13, 0x12, 0x1C, 0x07, }, // 'D'
    { 0x3F, 0x30, 0x30, 0x30, 0x3E, 0x30, 0x30, 0x30, 0x30, 0x3F, 0x07, }, // 'E'
    { 0x3F, 0x30, 0x30, 0x30, 0x3E, 0x30, 0x30, 0x30, 0x30, 0x30, 0x07, }, // 'F'
    { 0x0E, 0x18, 0x10, 0x10, 0x30, 0x33, 0x11, 0x11, 0x1B, 0x0E, 0x07, }, // 'G'
    { 0x13, 0x13, 0x13, 0x13, 0x1F, 0x13, 0x13, 0x13, 0x13, 0x13, 0x07, }, // 'H'
    { 0x3E, 0x08, 0x08, 0x08, 0x08, 0x08, 0x08, 0x08, 0x08, 0x3E, 0x07, }, // 'I'
    { 0x0F, 0x03, 0x03, 0x03, 0x03, 0x03, 0x03, 0x03, 0x12, 0x1E, 0x07, }, // 'J'
    { 0x32, 0x36, 0x34, 0x18, 0x18, 0x1C, 0x34, 0x36, 0x32, 0x32, 0x07, }, // 'K'
    { 0x30, 0x30, 0x30, 0x30, 0x30, 0x30, 0x30, 0x30, 0x30, 0x3F, 0x07, }, // 'L'
    { 0x33, 0x33, 0x33, 0x3F, 0x2D, 0x25, 0x31, 0x31, 0x31, 0x31, 0x07, }, // 'M'
    { 0x13, 0x1B, 0x1B, 0x19, 0x19, 0x15, 0x17, 0x13, 0x13, 0x13, 0x07, }, // 'N'
    { 0x0E, 0x12, 0x13, 0x13, 0x33, 0x33, 0x13, 0x13, 0x12, 0x0E, 0x07, }, // 'O'
    { 0x3E, 0x33, 0x33, 0x33, 0x33, 0x3E, 0x30, 0x30, 0x30, 0x30, 0x07, }, // 'P'
    { 0x0E, 0x12, 0x13, 0x13, 0x33, 0x13, 0x13, 0x1E, 0x06, 0x02, 0x07, }, // 'Q'
    { 0x1C, 0x16, 0x12, 0x12, 0x16, 0x1C, 0x14, 0x12, 0x12, 0x13, 0x07, }, // 'R'
    { 0x0E, 0x12, 0x10, 0x10, 0x1C, 0x06, 0x03, 0x03, 0x12, 0x1E, 0x07, }, // 'S'
    { 0x3E, 0x08, 0x08, 0x08, 0x08, 0x08, 0x08, 0x08, 0x08, 0x08, 0x07, }, // 'T'
    { 0x23, 0x23, 0x23, 0x23, 0x23, 0x23, 0x23, 0x23, 0x32, 0x1C, 0x07, }, // 'U'
    { 0x31, 0x31, 0x13, 0x12, 0x12, 0x1A, 0x0A, 0x0C, 0x0C, 0x0C, 0x07, }, // 'V'
    { 0x21, 0x23, 0x23, 0x2A, 0x2E, 0x3E, 0x16, 0x16, 0x16, 0x12, 0x07, }, // 'W'
    { 0x32, 0x12, 0x14, 0x0C, 0x0C, 0x0C, 0x1C, 0x16, 0x12, 0x22, 0x07, }, // 'X'
    { 0x22, 0x12, 0x16, 0x1C, 0x0C, 0x08, 0x08, 0x08, 0x08, 0x08, 0x07, }, // 'Y'
    { 0x3F, 0x03, 0x02, 0x06, 0x0C, 0x08, 0x18, 0x10, 0x30, 0x3F, 0x07, }, // 'Z'
    { 0x30, 0x20, 0x20, 0x20, 0x20, 0x20, 0x20, 0x20, 0x20, 0x30, 0x04, }, // '['
    { 0x10, 0x10, 0x18, 0x08, 0x08, 0x04, 0x04, 0x06, 0x02, 0x02, 0x07, }, // '\'
    { 0x38, 0x18, 0x18, 0x18, 0x18, 0x18, 0x18, 0x18, 0x18, 0x38, 0x04, }, // ']'
    { 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x0C, 0x0E, 0x12, 0x11, 0x07, }, // '^'
    { 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x3F, 0x07, }, // '_'
    { 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x18, 0x08, 0x04, 0x06, }, // '`'
    { 0x00, 0x00, 0x0E, 0x12, 0x03, 0x0E, 0x13, 0x13, 0x12, 0x1F, 0x07, }, // 'a'
    { 0x20, 0x20, 0x30, 0x3E, 0x32, 0x33, 0x33, 0x33, 0x32, 0x3E, 0x07, }, // 'b'
    { 0x00, 0x00, 0x0E, 0x10, 0x30, 0x30, 0x30, 0x30, 0x10, 0x0E, 0x07, }, // 'c'
    { 0x02, 0x02, 0x02, 0x1E, 0x12, 0x12, 0x12, 0x12, 0x12, 0x0E, 0x07, }, // 'd'
    { 0x00, 0x00, 0x0E, 0x12, 0x11, 0x1F, 0x10, 0x10, 0x18, 0x0E, 0x07, }, // 'e'
    { 0x06, 0x08, 0x0C, 0x3E, 0x08, 0x08, 0x08, 0x08, 0x08, 0x08, 0x07, }, // 'f'
    { 0x0E, 0x12, 0x12, 0x12, 0x12, 0x12, 0x1E, 0x02, 0x02, 0x0C, 0x07, }, // 'g'
    { 0x30, 0x20, 0x30, 0x3E, 0x32, 0x32, 0x32, 0x32, 0x32, 0x32, 0x07, }, // 'h'
    { 0x0C, 0x08, 0x00, 0x1C, 0x0C, 0x0C, 0x0C, 0x0C, 0x0C, 0x3F, 0x07, }, // 'i'
    { 0x0C, 0x00, 0x18, 0x0C, 0x0C, 0x0C, 0x0C, 0x0C, 0x0C, 0x38, 0x05, }, // 'j'
    { 0x30, 0x30, 0x30, 0x36, 0x34, 0x38, 0x38, 0x34, 0x36, 0x32, 0x07, }, // 'k'
    { 0x38, 0x08, 0x08, 0x08, 0x08, 0x08, 0x08, 0x08, 0x08, 0x06, 0x07, }, // 'l'
    { 0x00, 0x00, 0x3E, 0x3D, 0x35, 0x35, 0x35, 0x35, 0x35, 0x35, 0x07, }, // 'm'
    { 0x00, 0x00, 0x3E, 0x32, 0x32, 0x32, 0x32, 0x32, 0x32, 0x32, 0x07, }, // 'n'
    { 0x00, 0x00, 0x0E, 0x12, 0x13, 0x13, 0x13, 0x13, 0x12, 0x0E, 0x07, }, // 'o'
    { 0x3E, 0x32, 0x33, 0x33, 0x33, 0x32, 0x3E, 0x20, 0x20, 0x20, 0x07, }, // 'p'
    { 0x0F, 0x12, 0x13, 0x13, 0x13, 0x13, 0x1F, 0x03, 0x03, 0x03, 0x07, }, // 'q'
    { 0x00, 0x00, 0x3F, 0x38, 0x30, 0x30, 0x30, 0x30, 0x30, 0x30, 0x07, }, // 'r'
    { 0x00, 0x00, 0x1C, 0x32, 0x30, 0x18, 0x06, 0x02, 0x22, 0x1C, 0x07, }, // 's'
    { 0x08, 0x08, 0x1E, 0x08, 0x08, 0x08, 0x08, 0x08, 0x0C, 0x06, 0x07, }, // 't'
    { 0x00, 0x00, 0x32, 0x32, 0x32, 0x32, 0x32, 0x32, 0x32, 0x1E, 0x07, }, // 'u'
    { 0x00, 0x00, 0x31, 0x13, 0x12, 0x12, 0x0A, 0x0E, 0x0C, 0x0C, 0x07, }, // 'v'
    { 0x00, 0x00, 0x21, 0x23, 0x2A, 0x2A, 0x1E, 0x1E, 0x16, 0x16, 0x07, }, // 'w'
    { 0x00, 0x00, 0x13, 0x12, 0x0E, 0x0C, 0x0C, 0x0E, 0x12, 0x13, 0x07, }, // 'x'
    { 0x11, 0x13, 0x12, 0x1A, 0x0E, 0x0C, 0x0C, 0x04, 0x08, 0x18, 0x07, }, // 'y'
    { 0x00, 0x00, 0x3E, 0x02, 0x04, 0x0C, 0x08, 0x18, 0x30, 0x3E, 0x07, }, // 'z'
    { 0x06, 0x08, 0x08, 0x08, 0x18, 0x18, 0x08, 0x08, 0x08, 0x06, 0x06, }, // '{'
    { 0x20, 0x20, 0x20, 0x20, 0x20, 0x20, 0x20, 0x20, 0x20, 0x20, 0x02, }, // '|'
    { 0x18, 0x08, 0x08, 0x08, 0x0C, 0x0E, 0x08, 0x08, 0x08, 0x18, 0x06, }, // '}'
    { 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x19, 0x06, 0x07, }, // '~'
};
#endif

#if !defined(XUO_EMSC)
bool Splash_CreateSolidTexture(uint8_t r, uint8_t g, uint8_t b, texture_handle_t *out)
{
    uint8_t pixels[4] = { r, g, b, 0xff };
    if (!glctx_caps_get()->is_es)
    {
        // desktop GL samples this format as A,R,G,B (see DecodeCoverPng) -
        // rotate one byte, or the bar colors come out channel-swapped
        const uint8_t a = pixels[3];
        pixels[3] = pixels[2];
        pixels[2] = pixels[1];
        pixels[1] = pixels[0];
        pixels[0] = a;
    }
    *out = Render_CreateTexture2D(1, 1, TextureGPUFormat_RGBA4, pixels, TextureFormat_Unsigned_RGBA8);
    return *out != RENDER_TEXTUREHANDLE_INVALID;
}
#endif

// Decodes the embedded PNG into s_image: 32bpp in the byte order
// Render_CreateTexture2D expects for TextureFormat_Unsigned_RGBA8, which
// differs per backend:
//
//  - desktop GL (USE_GL): uploads GL_BGRA + GL_UNSIGNED_INT_8_8_8_8, which
//    samples the bytes as A,R,G,B (empirically verified against this
//    renderer's texture path).
//  - GLES: uploads GL_RGBA + GL_UNSIGNED_BYTE, i.e. plain R,G,B,A.
//
// Note this is NOT the ABGR8888 order the game's own 16/32bpp sprites
// use: those go through the RGB5_A1/Unsigned_A1_BGR5 format instead.
bool DecodeCoverPng()
{
    if (s_decoded)
    {
        return s_image.pixels != nullptr;
    }
    s_decoded = true;

    int width = 0;
    int height = 0;
    int channels = 0;
    // force the 4-component output the texture layout needs (stb expands
    // grayscale/RGB/palette inputs and frees its intermediate on its own)
    uint8_t *pixels =
        stbi_load_from_memory(cover_png, (int)cover_png_size, &width, &height, &channels, 4);
    if (pixels == nullptr)
    {
        Warning(Client, "splash: could not decode cover.png (%s)", stbi_failure_reason());
        return false;
    }

    if (!glctx_caps_get()->is_es)
    {
        // stb yields R,G,B,A; the desktop GL layout wants A,R,G,B - a rotation
        // by one byte, done in place
        const size_t count = (size_t)width * (size_t)height;
        for (size_t i = 0; i < count; ++i)
        {
            uint8_t *px = pixels + i * 4;
            const uint8_t alpha = px[3];
            px[3] = px[2];
            px[2] = px[1];
            px[1] = px[0];
            px[0] = alpha;
        }
    }

    s_image.width = (uint32_t)width;
    s_image.height = (uint32_t)height;
    s_image.pixels = pixels;
    return true;
}

} // namespace

bool Splash_Init()
{
    if (s_uploaded)
    {
        return true;
    }

    if (!DecodeCoverPng())
    {
        return false;
    }

    s_texture = Render_CreateTexture2D(
        s_image.width,
        s_image.height,
        TextureGPUFormat_RGBA4,
        s_image.pixels,
        TextureFormat_Unsigned_RGBA8);
    if (s_texture == RENDER_TEXTUREHANDLE_INVALID)
    {
        Warning(Client, "splash: could not create the cover texture");
        return false;
    }

    // The decoded copy is only needed for the upload.
    free(s_image.pixels);
    s_image.pixels = nullptr;

#if !defined(XUO_EMSC)
    if (!Splash_CreateSolidTexture(26, 18, 12, &s_barBack) ||
        !Splash_CreateSolidTexture(206, 166, 104, &s_barFill))
    {
        Warning(Client, "splash: could not create the progress bar textures");
    }
#endif

    s_uploaded = true;
    return true;
}

bool Splash_IsReady()
{
    return s_uploaded;
}

bool Splash_QuitRequested()
{
#if !defined(XUO_EMSC)
    return s_quitRequested;
#else
    return false;
#endif
}

void Splash_SetProgress(float done01)
{
#if !defined(XUO_EMSC)
    if (done01 < 0.0f)
        done01 = 0.0f;
    if (done01 > 1.0f)
        done01 = 1.0f;
    s_progress01 = done01;
    s_progressValid = true;
#else
    (void)done01;
#endif
}

#if !defined(XUO_EMSC)
void Splash_SetProgressText(const char *text, const char *textRight)
{
    const auto copy = [](char *dst, size_t cap, const char *srcText)
    {
        const char *src = srcText != nullptr ? srcText : "";
        size_t n = 0;
        while (src[n] != '\0' && n < cap - 1)
        {
            const char c = src[n];
            // the bitmap font covers ASCII printable only
            dst[n++] = (c >= 32 && c < 127) ? c : '?';
        }
        dst[n] = '\0';
    };
    copy(s_text, sizeof(s_text), text);
    copy(s_textRight, sizeof(s_textRight), textRight);
    s_textDirty = true;
}

// releases one text texture
static void Splash_DestroyTextTexture(texture_handle_t *texture, uint32_t *width, uint32_t *height)
{
    if (*texture != RENDER_TEXTUREHANDLE_INVALID)
    {
        Render_DestroyTexture(*texture);
        *texture = RENDER_TEXTUREHANDLE_INVALID;
        *width = 0;
        *height = 0;
    }
}

// rasterizes one line into an RGBA texture (white glyphs, dark shadow).
// Returns false when the text is empty or out of range.
// Byte layout follows DecodeCoverPng (desktop GL samples A,R,G,B)
static bool Splash_RasterizeText(
    const char *text, texture_handle_t *out_texture, uint32_t *out_width, uint32_t *out_height)
{
    if (text == nullptr || text[0] == '\0')
    {
        return false;
    }
    constexpr int kGlyphW = 6;
    constexpr int kGlyphH = 10;
    constexpr int kFontAdvance = 10; // row bytes; the advance byte follows
    constexpr int kShadow = 1; // shadow offset in device pixels
    int width = kShadow;
    for (const char *p = text; *p != '\0'; ++p)
    {
        width += int(kSplashFont[*p - 32][kFontAdvance]);
    }
    const int height = kGlyphH + kShadow;
    if (width <= 0 || width > 4096)
    {
        return false;
    }
    std::vector<uint8_t> pixels(size_t(width) * size_t(height) * 4, 0);
    const auto put = [&](int x, int y, uint8_t r, uint8_t g, uint8_t b, uint8_t a)
    {
        if (x < 0 || y < 0 || x >= width || y >= height)
            return;
        uint8_t *px = &pixels[(size_t(y) * size_t(width) + size_t(x)) * 4];
        px[0] = r;
        px[1] = g;
        px[2] = b;
        px[3] = a;
    };
    for (int pass = 0; pass < 2; ++pass)
    {
        const int ox = pass == 0 ? kShadow : 0;
        const int oy = pass == 0 ? kShadow : 0;
        const uint8_t lum = pass == 0 ? 16 : 255;
        int x = kShadow;
        for (const char *p = text; *p != '\0'; ++p)
        {
            const uint8_t *glyph = kSplashFont[*p - 32];
            for (int gy = 0; gy < kGlyphH; ++gy)
            {
                const uint8_t bits = glyph[gy];
                for (int gx = 0; gx < kGlyphW; ++gx)
                {
                    if (((bits >> (5 - gx)) & 1) == 0)
                        continue;
                    put(
                        x + gx + ox,
                        gy + oy,
                        lum,
                        lum,
                        lum,
                        0xff);
                }
            }
            x += int(glyph[kFontAdvance]);
        }
    }
    if (!glctx_caps_get()->is_es)
    {
        const size_t count = pixels.size() / 4;
        for (size_t i = 0; i < count; ++i)
        {
            uint8_t *px = &pixels[i * 4];
            const uint8_t alpha = px[3];
            px[3] = px[2];
            px[2] = px[1];
            px[1] = px[0];
            px[0] = alpha;
        }
    }
    *out_texture = Render_CreateTexture2D(
        uint32_t(width), uint32_t(height), TextureGPUFormat_RGBA4, pixels.data(), TextureFormat_Unsigned_RGBA8);
    if (*out_texture == RENDER_TEXTUREHANDLE_INVALID)
    {
        Warning(Client, "splash: could not create the progress text texture");
        return false;
    }
    *out_width = uint32_t(width);
    *out_height = uint32_t(height);
    return true;
}
#endif

void Splash_Shutdown()
{
    if (s_texture != RENDER_TEXTUREHANDLE_INVALID)
    {
        Render_DestroyTexture(s_texture);
        s_texture = RENDER_TEXTUREHANDLE_INVALID;
    }
#if !defined(XUO_EMSC)
    Splash_DestroyTextTexture(&s_textTexture, &s_textWidth, &s_textHeight);
    Splash_DestroyTextTexture(&s_textRightTexture, &s_textRightWidth, &s_textRightHeight);
    s_text[0] = '\0';
    s_textRight[0] = '\0';
    s_textDirty = false;
#endif
    s_uploaded = false;
}

void Splash_Render()
{
    if (s_quitRequested)
    {
        // a close was routed through the pump: OnDestroy may already have
        // torn the renderer down - never draw against it
        return;
    }
    if (!s_uploaded || s_texture == RENDER_TEXTUREHANDLE_INVALID)
    {
        return;
    }

    int windowWidth = 0;
    int windowHeight = 0;
    SDL_GetWindowSize(g_GameWindow.m_window, &windowWidth, &windowHeight);
    if (windowWidth <= 0 || windowHeight <= 0)
    {
        return;
    }

    // Aspect-fit the image into the window, centered (integer math only, this
    // runs before anything else is initialized and must not allocate).
    const int imageWidth = (int)s_image.width;
    const int imageHeight = (int)s_image.height;
    int width = windowWidth;
    int height = windowWidth * imageHeight / imageWidth;
    if (height > windowHeight)
    {
        height = windowHeight;
        width = windowHeight * imageWidth / imageHeight;
    }
    const int x = (windowWidth - width) / 2;
    const int y = (windowHeight - height) / 2;

    Render_ResetCmdList(g_renderCmdList, Render_DefaultState());
    RenderAdd_FlushState(g_renderCmdList);
    RenderAdd_ClearRT(g_renderCmdList, ClearRTCmd{});
    RenderAdd_SetViewParams(
        g_renderCmdList,
        SetViewParamsCmd{ 0, 0, windowWidth, windowHeight, windowWidth, windowHeight, -150, 150 });
    RenderAdd_DrawQuad(
        g_renderCmdList, DrawQuadCmd{ s_texture, x, y, (uint32_t)width, (uint32_t)height });
#if !defined(XUO_EMSC)
    if (s_progressValid)
    {
        // progress bar under the splash image (native bring-up); web omits it
        // - the browser shell page renders its own streaming progress line
        const int barWidth = (windowWidth * 3) / 5;
        const int barHeight = 10;
        const int barX = (windowWidth - barWidth) / 2;
        const int barY = windowHeight - (barHeight * 3);
        const int ty = barY + barHeight + 6;
        RenderAdd_DrawQuad(
            g_renderCmdList,
            DrawQuadCmd{ s_barBack, barX, barY, (uint32_t)barWidth, (uint32_t)barHeight });
        const int fill = (int)((int64_t)barWidth * s_progress01);
        if (fill > 0)
        {
            RenderAdd_DrawQuad(
                g_renderCmdList, DrawQuadCmd{ s_barFill, barX, barY, (uint32_t)fill, (uint32_t)barHeight });
        }
        // install-mode progress line below the bar (blended alpha textures):
        // the file name is left-aligned at the bar's left edge, the counters
        // right-aligned at its right edge, so neither dances as they change.
        // The name yields to the counters when the two would collide
        if (s_textDirty)
        {
            s_textDirty = false;
            Splash_DestroyTextTexture(&s_textTexture, &s_textWidth, &s_textHeight);
            Splash_DestroyTextTexture(&s_textRightTexture, &s_textRightWidth, &s_textRightHeight);
            if (Splash_RasterizeText(s_textRight, &s_textRightTexture, &s_textRightWidth, &s_textRightHeight))
            {
                int slack = int(barWidth) - int(s_textRightWidth);
                if (Splash_RasterizeText(s_text, &s_textTexture, &s_textWidth, &s_textHeight))
                {
                    // trim the name until both fit the bar's span
                    size_t len = strlen(s_text);
                    while (int(s_textWidth) > slack && len > 0)
                    {
                        s_text[--len] = '\0';
                        Splash_DestroyTextTexture(&s_textTexture, &s_textWidth, &s_textHeight);
                        Splash_RasterizeText(s_text, &s_textTexture, &s_textWidth, &s_textHeight);
                    }
                }
            }
            else
            {
                Splash_RasterizeText(s_text, &s_textTexture, &s_textWidth, &s_textHeight);
            }
        }
        if (s_textTexture != RENDER_TEXTUREHANDLE_INVALID ||
            s_textRightTexture != RENDER_TEXTUREHANDLE_INVALID)
        {
            RenderAdd_SetBlend(
                g_renderCmdList,
                BlendStateCmd{ BlendFactor::BlendFactor_SrcAlpha,
                               BlendFactor::BlendFactor_OneMinusSrcAlpha });
            if (s_textTexture != RENDER_TEXTUREHANDLE_INVALID)
            {
                RenderAdd_DrawQuad(
                    g_renderCmdList,
                    DrawQuadCmd{ s_textTexture, barX, ty, s_textWidth, s_textHeight });
            }
            if (s_textRightTexture != RENDER_TEXTUREHANDLE_INVALID)
            {
                RenderAdd_DrawQuad(
                    g_renderCmdList,
                    DrawQuadCmd{
                        s_textRightTexture,
                        barX + int(barWidth) - int(s_textRightWidth),
                        ty,
                        s_textRightWidth,
                        s_textRightHeight });
            }
            RenderAdd_DisableBlend(g_renderCmdList);
        }
    }
#endif
#if defined(USE_GL3) || defined(USE_GLES)
    RenderDraw_Execute(g_renderCmdList); // no-op in immediate mode (GL1)
#endif
    Render_SwapBuffers();
}

void Splash_RenderAndPumpEvents()
{
    Splash_Render();

    // The loading code ahead is a long uninterrupted stretch of work: without
    // this the window would be marked unresponsive by the window manager and
    // the splash would look frozen.
    SDL_Event event;
    while (SDL_PollEvent(&event) != 0)
    {
        // close/quit during the boot splash are handled HERE: routing them
        // through OnWindowProc would run OnDestroy while the install
        // workers are still using the game state (config saves, renderer,
        // http) - the boot stage cancels its work first and unwinds in
        // order once the workers have stopped
        if (event.type == SDL_EVENT_QUIT ||
            event.type == SDL_EVENT_WINDOW_CLOSE_REQUESTED ||
            (event.type == SDL_EVENT_USER && event.user.code == SDL_EVENT_QUIT))
        {
            s_quitRequested = true;
            continue;
        }
        if (g_GameWindow.OnWindowProc(event))
        {
            s_quitRequested = true;
            break;
        }
    }
}
