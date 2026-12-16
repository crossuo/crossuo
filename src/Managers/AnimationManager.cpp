// SPDX-License-Identifier: MIT
// SPDX-FileCopyrightText: 2016 Hotride

#include <cassert>
#include <common/utils.h>
#include "../Misc.h" // RandomInt
#include <common/str.h>
#include <cstdint>
#include <unordered_set>
#include "AnimationManager.h"
#include "ItemDrawOrder.h"
#include "Globals.h"
#include "MouseManager.h"
#include "ConfigManager.h"
#include "ColorManager.h"
#include <xuocore/uodata_color.h>
#include "CorpseManager.h"
#include <vector>
#include <xuocore/uodata.h>
#include "../Target.h"
#include "../Constants.h"
#include "../CrossUO.h"
#include "../TargetGump.h"
#include "../SelectedObject.h"
#include "../GameWindow.h"
#include "../ScreenStages/GameScreen.h"
#include "../GameObjects/GameCharacter.h"
#include "../Renderer/RenderAPI.h"
#include "../Utility/PerfMarker.h"
#include "../Managers/FontsManager.h"
#include "xuocore/enumlist.h"

CAnimationManager g_AnimationManager;

// the highest animation id the current data set can resolve: the extended
// range exists only in uop form (AnimationFrame assets, >= 7.0.0 clients)
uint16_t MaxAnimationGraphic()
{
    return g_Config.ClientVersion >= CV_7000 ? uint16_t(MAX_ANIMATIONS_DATA_INDEX_COUNT)
                                             : uint16_t(0x0800);
}

void *LoadSpritePixels(int width, int height, uint16_t *pixels)
{
    auto *spr = new CSprite();
    spr->LoadSprite16(width, height, pixels);
    return spr;
}

void DeleteSprite(void *ptr)
{
    auto *spr = (CSprite *)ptr;
    delete spr;
}

// a group decoded from a streaming placeholder is dropped as soon as its real
// bytes land, so the next ExecuteAnimation reloads it. The drop decision is
// the trap's healed query (stub-served AND bytes landed), not the state DB
// byte: the heal itself moves the asset to fetched, so a live
// `vfs_asset_is_stubbed` check here would never fire. The one-shot set keeps
// the drop from looping - the trap keeps its
// stubbed+present marks after the heal, so the group must be dropped only
// once. Groups drop whole (all directions share the group's block), like the
// index build marks whole entries; every check exits immediately for
// non-streaming installs.
static std::unordered_set<uint64_t> s_anim_refreshed_groups;

static void AnimationRefreshStub(const AnimationState &anim)
{
    const auto *block = uo_animation_group_get(anim);
    if (block == nullptr || block->Hash == 0)
    {
        return;
    }
    const auto group_id = uint64_t{GroupId(anim.Graphic, anim.Group)};
    if (s_anim_refreshed_groups.count(group_id) != 0u)
    {
        return; // already dropped once: the reload below is authoritative
    }
    // the healed check runs by the block's uop hash on web (file-backed packs
    // keep no mapping address) and by the mapped address on native - the
    // platform split lives in the core helper
    if (!uo_animation_group_healed(anim, block))
    {
        return; // not (yet) healed
    }
    s_anim_refreshed_groups.insert(group_id);
    for (uint8_t dir = 0; dir < MAX_MOBILE_DIRECTIONS; ++dir)
    {
        uo_animation_destroy(AnimId(anim.Graphic, anim.Group, dir), DeleteSprite);
    }
}

struct FRAME_OUTPUT_INFO
{
    int StartX = 0;
    int StartY = 0;
    int EndX = 0;
    int EndY = 0;
};

void CalculateFrameInformation(
    FRAME_OUTPUT_INFO &info, CGameObject *obj, bool mirror, uint8_t animIndex)
{
    const auto dir = g_AnimationManager.Anim.Direction;
    const auto grp = g_AnimationManager.Anim.Group;
    const AnimationState anim = { obj->GetGraphicForAnimation(), grp, dir };
    const auto dim = g_AnimationManager.GetAnimationDimensions(
        obj->AnimIndex, anim, obj->IsMounted(), obj->IsCorpse());
    int y = -(dim.Height + dim.CenterY + 3);
    int x = -dim.CenterX;
    if (mirror)
    {
        x = -(dim.Width - dim.CenterX);
    }

    if (x < info.StartX)
    {
        info.StartX = x;
    }

    if (y < info.StartY)
    {
        info.StartY = y;
    }

    if (info.EndX < x + dim.Width)
    {
        info.EndX = x + dim.Width;
    }

    if (info.EndY < y + dim.Height)
    {
        info.EndY = y + dim.Height;
    }
}
CAnimationManager::CAnimationManager()
{
    memset(m_CharacterLayerGraphic, 0, sizeof(m_CharacterLayerGraphic));
    memset(m_CharacterLayerAnimID, 0, sizeof(m_CharacterLayerAnimID));
}

CAnimationManager::~CAnimationManager()
{
    // NOTE: static destruction order across translation units is unspecified; by
    // the time this destructor runs during __cxa_finalize, g_Index (xuocore) and
    // s_AnimationLifetime may already be destroyed, and touching them here crashes
    // (SIGSEGV at exit). Animations are freed in CGame::ClearWorld instead, while
    // all globals are still alive.
}

uint8_t CAnimationManager::GetRandomIdleAnimation(uint16_t graphic) const
{
    ANIMATION_GROUPS groupIndex = GetGroupIndex(graphic);
    const uint8_t fidgetAnimTable[3][3] = { { LAG_FIDGET_1, LAG_FIDGET_2, LAG_FIDGET_1 },
                                            { HAG_FIDGET_1, HAG_FIDGET_2, HAG_FIDGET_1 },
                                            { PAG_FIDGET_1, PAG_FIDGET_2, PAG_FIDGET_3 } };
    // bodies flagged to use the second animation when hit while running play
    // the second fidget instead of a random pick
    if (g_Index.m_Anim[graphic].Flags & AF_USE_2_IF_HITTED_WHILE_RUNNING)
    {
        return fidgetAnimTable[groupIndex - 1][1];
    }
    return fidgetAnimTable[groupIndex - 1][RandomInt(3)];
}

uint8_t CAnimationManager::GetStandingGroupForGraphic(uint16_t graphic) const
{
    switch (GetGroupIndex(graphic))
    {
        case AG_LOW:
        {
            return LAG_STAND;
        }
        case AG_HIGH:
        {
            return HAG_STAND;
        }
        case AG_PEOPLE:
        {
            return PAG_STAND;
        }
        default:
            break;
    }
    assert(false && "unknown group index for graphic");
    return 0;
}

ANIMATION_GROUPS CAnimationManager::GetGroupIndex(uint16_t graphic) const
{
    // legacy index table bound: shards can hand out ids beyond the range
        if (graphic >= MaxAnimationGraphic())
    {
        return AG_HIGH;
    }
    switch (g_Index.m_Anim[graphic].Type)
    {
        case AGT_ANIMAL:
            return AG_LOW;
        case AGT_MONSTER:
        case AGT_SEA_MONSTER:
            return AG_HIGH;
        case AGT_HUMAN:
        case AGT_EQUIPMENT:
            return AG_PEOPLE;
        case AGT_UNKNOWN:
            break;
        default:
            break;
    }
    return AG_HIGH;
}

uint8_t CAnimationManager::GetDieGroupIndex(uint16_t graphic, bool running, bool third)
{
    // legacy index table bound: shards can hand out ids beyond the range
        if (graphic >= MaxAnimationGraphic())
    {
        return running ? LAG_DIE_2 : LAG_DIE_1;
    }
    auto flags = g_Index.m_Anim[graphic].Flags;
    auto type = g_Index.m_Anim[graphic].Type;
    // low-group offset flags decide which group table the death groups come
    // from, regardless of the body's mobtype classification
    if (flags & AF_CALCULATE_OFFSET_BY_LOW_GROUP)
    {
        type = AGT_ANIMAL;
    }
    else if (flags & AF_CALCULATE_OFFSET_LOW_GROUP_EXTENDED)
    {
        type = AGT_MONSTER;
    }
    switch (type)
    {
        case AGT_ANIMAL:
        {
            if (flags & AF_USE_2_IF_HITTED_WHILE_RUNNING || flags & AF_CAN_FLYING)
            {
                return 2;
            }
            if (flags & AF_USE_UOP_ANIMATION)
            {
                return running ? 3 : 2;
            }
            return running ? LAG_DIE_2 : LAG_DIE_1;
        }
        case AGT_SEA_MONSTER:
        {
            if (!third)
                return 8;
        }
            // fall through
        case AGT_MONSTER:
        {
            if (flags & AF_USE_UOP_ANIMATION)
            {
                return running ? 3 : 2;
            }
            return running ? HAG_DIE_2 : HAG_DIE_1;
        }
        case AGT_HUMAN:
        case AGT_EQUIPMENT:
        {
            return running ? PAG_DIE_2 : PAG_DIE_1;
        }
        case AGT_UNKNOWN:
        default:
            break;
    }

    return 0;
}

void CAnimationManager::GetAnimDirection(uint8_t &dir, bool &mirror)
{
    switch (dir)
    {
        case 2:
        case 4:
        {
            mirror = (dir == 2);
            dir = 1;
            break;
        }
        case 1:
        case 5:
        {
            mirror = (dir == 1);
            dir = 2;
            break;
        }
        case 0:
        case 6:
        {
            mirror = (dir == 0);
            dir = 3;
            break;
        }
        case 3:
        {
            dir = 0;
            break;
        }
        case 7:
        {
            dir = 4;
            break;
        }
        default:
            break;
    }
}

void CAnimationManager::GetSittingAnimDirection(uint8_t &dir, bool &mirror, int &x, int &y)
{
    switch (dir)
    {
        case 0:
        {
            mirror = true;
            dir = 3;
            break;
        }
        case 2:
        {
            mirror = true;
            dir = 1;
            break;
        }
        case 4:
        {
            mirror = false;
            dir = 1;
            break;
        }
        case 6:
        {
            mirror = false;
            dir = 3;
            break;
        }
        default:
            break;
    }
}

static const int CLEAR_ANIMATION_TEXTURES_DELAY = 10000;
static const int MAX_ANIMATIONS_OBJECT_REMOVED_BY_GARBAGE_COLLECTOR = 5;
static std::unordered_map<uint32_t, uint32_t> s_AnimationLifetime;

AnimationDirFrames *CAnimationManager::ExecuteAnimation(AnimationState anim, uint32_t ticks)
{
    // shards can hand out animation ids that out-range the legacy index
    // table: drawing one must be a clean miss, not an out-of-bounds read
    // (release builds strip the assert in uo_animation_create, so the table
    // index is unchecked there). The extended range (0x800..0xFFF) only has
    // assets on uop installs: classic (< 7.0.0) data addresses nothing
    // beyond 0x7FF, so it keeps the legacy cap
    if (anim.Graphic >= MaxAnimationGraphic() ||
        anim.Group >= MAX_ANIMATION_GROUPS_COUNT || anim.Direction >= MAX_MOBILE_DIRECTIONS)
    {
        // draw runs per frame: report each offending id only once
        static std::unordered_set<uint16_t> s_reported;
        if (s_reported.insert(anim.Graphic).second)
        {
            Warning(
                Data,
                "animation out of range: graphic=0x%04x group=%u dir=%u",
                anim.Graphic,
                anim.Group,
                anim.Direction);
        }
        return nullptr;
    }
    Anim = anim;
    AnimationRefreshStub(anim); // drop a healed placeholder frame set
    auto *animation = uo_animation_get(anim);
    if (animation == nullptr)
    {
        if (g_FileManager.LoadAnimation(Anim, LoadSpritePixels))
        {
            animation = uo_animation_get(anim);
        }
    }
    s_AnimationLifetime[AnimId(anim)] = ticks;
    return animation;
}

void CAnimationManager::ClearUnusedAnimations(uint32_t ticks)
{
    ticks -= CLEAR_ANIMATION_TEXTURES_DELAY;
    int count = 0;
    for (auto it = s_AnimationLifetime.begin(); it != s_AnimationLifetime.end();)
    {
        const auto lastAccessTime = it->second;
        if (lastAccessTime < ticks || ticks == ~0)
        {
            const auto animId = it->first;
            uo_animation_destroy(animId, DeleteSprite);
            it = s_AnimationLifetime.erase(it);
            if (++count >= MAX_ANIMATIONS_OBJECT_REMOVED_BY_GARBAGE_COLLECTOR)
            {
                break;
            }
        }
        else
        {
            ++it;
        }
    }
    if (count)
    {
        Info(Data, "removed %d animation textures", count);
    }
}

void CAnimationManager::GarbageCollect()
{
    static uint32_t removeUnusedAnimationTexturesTime = 0;
    if (removeUnusedAnimationTexturesTime < g_Ticks)
    {
        g_AnimationManager.ClearUnusedAnimations(g_Ticks);
        removeUnusedAnimationTexturesTime = g_Ticks + CLEAR_ANIMATION_TEXTURES_DELAY;
    }
}

bool CAnimationManager::TestPixels(
    CGameObject *obj, int x, int y, bool mirror, uint8_t &frameIndex, uint16_t graphic)
{
    if (obj == nullptr)
    {
        return false;
    }

    if (graphic == 0)
    {
        graphic = obj->GetGraphicForAnimation();
    }

    if (graphic >= MAX_ANIMATIONS_DATA_INDEX_COUNT)
    {
        return false;
    }

    auto *const anim = ExecuteAnimation({ graphic, Anim.Group, Anim.Direction }, g_Ticks);
    if (!anim)
    {
        //Info(Data, "Test: couldn't get animation: 0x%04x", id);
        return false;
    }
    const int fc = anim->FrameCount;
    if (fc > 0 && frameIndex >= fc)
    {
        if (obj->IsCorpse())
        {
            frameIndex = fc - 1;
        }
        else
        {
            frameIndex = 0;
        }
    }

    if (frameIndex >= fc)
    {
        return false;
    }

    auto &frame = anim->Frames[frameIndex];
    auto *spr = (CSprite *)frame.UserData;

    if (!spr)
    {
        // FIXME: before we had CSprite in the struct, we need cleanup how to construct these objects
        spr = new CSprite();
    }

    assert(spr);

    y -= spr->Height + frame.CenterY;
    x = g_MouseManager.Position.X - x;
    if (mirror)
    {
        x += spr->Width - frame.CenterX;
    }
    else
    {
        x += frame.CenterX;
    }

    if (mirror)
    {
        x = spr->Width - x;
    }
    x = g_MouseManager.Position.X - x;
    return spr->Select(x, y);
}

void CAnimationManager::Draw(
    CGameObject *obj,
    int x,
    int y,
    bool mirror,
    uint8_t &frameIndex,
    uint16_t graphic,
    bool isShadow,
    uint16_t convColor,
    int mountOffsetY)
{
    ScopedPerfMarker(__FUNCTION__);
    SCOPED_GL_DEBUG_MARKER_LABEL("CAnimationManager::Draw");
    if (obj == nullptr)
    {
        return;
    }

    if (graphic == 0)
    {
        graphic = obj->GetGraphicForAnimation();
    }

    assert(graphic < MAX_ANIMATIONS_DATA_INDEX_COUNT);
    auto *const anim = ExecuteAnimation({ graphic, Anim.Group, Anim.Direction }, g_Ticks);
    if (!anim)
    {
        //Info(Data, "Draw: couldn't get animation: 0x%04x", id);
        return;
    }
    const int fc = anim->FrameCount;
    if (fc > 0 && frameIndex >= fc)
    {
        if (obj->IsCorpse())
        {
            frameIndex = fc - 1;
        }
        else
        {
            frameIndex = 0;
        }
    }

    if (frameIndex >= fc)
    {
        return;
    }

    auto &frame = anim->Frames[frameIndex];
    auto *spr = (CSprite *)frame.UserData;
    if (!spr) //spr->Texture == 0)
    {
        return;
    }

    if (mirror)
    {
        x -= spr->Width - frame.CenterX;
    }
    else
    {
        x -= frame.CenterX;
    }

    y -= spr->Height + frame.CenterY;
    // every animated band is drawn relative to it, and it is restored before returning (see the sliced draw below)
    const float baseDepth = g_WorldObjectDepth;
    auto sdmNoColor = true;
    if (isShadow)
    {
        SCOPED_GL_DEBUG_MARKER_LABEL("CAnimationManager::Draw Shadow");
        auto *tex = spr->Texture;
        RenderAdd_SetDrawMode(g_renderCmdList, SetDrawModeCmd{SDM_SHADOW});
        RenderAdd_DrawShadow(
            g_renderCmdList,
            DrawShadowCmd{ tex->Texture,
                           x,
                           y,
                           tex->Width,
                           tex->Height,
                           mirror,
                           m_UseBlending });
        sdmNoColor = false;
    }
    else
    {
        bool spectralColor = false;
        if (!g_GrayedPixels)
        {
            uint16_t color = Color;
            bool partialHue = false;
            if (color == 0u)
            {
                color = obj->Color;
                partialHue = obj->IsPartialHue();
                if ((color & 0x8000) != 0)
                {
                    partialHue = true;
                    color &= 0x7FFF;
                }

                if (color == 0u)
                {
                    //if (direction.Address != direction.PatchedAddress) // FIXME
                    {
                        color = g_Index.m_Anim[graphic].Color;
                    }
                    if (color == 0 && convColor != 0)
                    {
                        color = convColor;
                    }
                    partialHue = false;
                }
            }

            if ((color & SPECTRAL_COLOR_FLAG) != 0)
            {
                SCOPED_GL_DEBUG_MARKER_LABEL("CAnimationManager::Draw SpectralColor");
                spectralColor = true;
                auto uniformValue = SDM_SPECTRAL;
                auto blendSrc = BlendFactor::BlendFactor_Zero;
                auto blendDst = BlendFactor::BlendFactor_SrcColor;
                if (color == SPECTRAL_COLOR_SPECIAL)
                {
                    blendDst = BlendFactor::BlendFactor_OneMinusSrcColor;
                    uniformValue = SDM_SPECIAL_SPECTRAL;
                }

                RenderAdd_SetBlend(g_renderCmdList, BlendStateCmd{ blendSrc, blendDst });
                RenderAdd_SetDrawMode(g_renderCmdList, SetDrawModeCmd{uniformValue});
                sdmNoColor = false;
            }
            else if (color != 0u)
            {
                SCOPED_GL_DEBUG_MARKER_LABEL("CAnimationManager::Draw Colored");
{
    SCOPED_GL_DEBUG_MARKER_LABEL(partialHue?"CAnimationManager::Draw SDM_PARTIAL_HUE":"CAnimationManager::Draw SDM_COLORED");
                RenderAdd_SetDrawMode(g_renderCmdList, SetDrawModeCmd{partialHue ? SDM_PARTIAL_HUE : SDM_COLORED});
}
                g_ColorManager.SendColorsToShader(color);
                sdmNoColor = false;
            }
        }

        if (sdmNoColor)
        {
            SCOPED_GL_DEBUG_MARKER_LABEL("CAnimationManager::Draw NoColor");
            RenderAdd_SetDrawMode(g_renderCmdList, SetDrawModeCmd{SDM_NO_COLOR});
        }

        if (m_Transform)
        {
            if (obj->IsHuman())
            {
                short frameHeight = spr->Height;
                m_CharacterFrameStartY = y;
                m_CharacterFrameHeight = spr->Height;
                m_StartCharacterWaistY =
                    (int)(frameHeight * UPPER_BODY_RATIO) + m_CharacterFrameStartY;
                m_StartCharacterKneesY =
                    (int)(frameHeight * MID_BODY_RATIO) + m_CharacterFrameStartY;
                m_StartCharacterFeetY =
                    (int)(frameHeight * LOWER_BODY_RATIO) + m_CharacterFrameStartY;
            }

            float h3mod = UPPER_BODY_RATIO;
            float h6mod = MID_BODY_RATIO;
            float h9mod = LOWER_BODY_RATIO;
            if (!obj->NPC)
            {
                float itemsEndY = (float)(y + spr->Height);
                // Compute the upper part's ratio, up to the waist break.
                if (y >= m_StartCharacterWaistY)
                {
                    h3mod = 0;
                }
                else if (itemsEndY <= m_StartCharacterWaistY)
                {
                    h3mod = 1.0f;
                }
                else
                {
                    float upperBodyDiff = (float)(m_StartCharacterWaistY - y);
                    h3mod = upperBodyDiff / spr->Height;
                    if (h3mod < 0)
                    {
                        h3mod = 0;
                    }
                }

                // Compute the middle part's ratio, where the deformation stretches along X.
                if (m_StartCharacterWaistY >= itemsEndY || y >= m_StartCharacterKneesY)
                {
                    h6mod = 0;
                }
                else if (m_StartCharacterWaistY <= y && itemsEndY <= m_StartCharacterKneesY)
                {
                    h6mod = 1.0f;
                }
                else
                {
                    float midBodyDiff = 0.0f;
                    if (y >= m_StartCharacterWaistY)
                    {
                        midBodyDiff = (float)(m_StartCharacterKneesY - y);
                    }
                    else if (itemsEndY <= m_StartCharacterKneesY)
                    {
                        midBodyDiff = (float)(itemsEndY - m_StartCharacterWaistY);
                    }
                    else
                    {
                        midBodyDiff = (float)(m_StartCharacterKneesY - m_StartCharacterWaistY);
                    }

                    h6mod = h3mod + midBodyDiff / spr->Height;
                    if (h6mod < 0)
                    {
                        h6mod = 0;
                    }
                }

                // Compute the lower part's ratio; it is offset by 8 in X.
                if (itemsEndY <= m_StartCharacterKneesY)
                {
                    h9mod = 0;
                }
                else if (y >= m_StartCharacterKneesY)
                {
                    h9mod = 1.0f;
                }
                else
                {
                    float lowerBodyDiff = itemsEndY - m_StartCharacterKneesY;
                    h9mod = h6mod + lowerBodyDiff / spr->Height;
                    if (h9mod < 0)
                    {
                        h9mod = 0;
                    }
                }
            }
            auto cmd = DrawCharacterSittingCmd{ spr->Texture->Texture,
                                                x,
                                                y,
                                                spr->Texture->Width,
                                                spr->Texture->Height,
                                                h3mod,
                                                h6mod,
                                                h9mod,
                                                mirror };
            // seated characters are drawn one diagonal nearer than the anchor, like the sliced standing bands
            g_WorldObjectDepth = baseDepth + 1.0f;
            RenderAdd_DrawCharacterSitting(g_renderCmdList, cmd);
        }
        else
        {
            SCOPED_GL_DEBUG_MARKER_LABEL("CAnimationManager::Draw Mirrored");
            // The frame is drawn as horizontal depth bands. This shared path
            // covers characters, mounts, corpse items (DrawCorpse) and their
            // equipped layers (DrawEquippedLayers) - each layer bands over the
            // same anchor depth, so corpse gear stays aligned with the body.
            // Band offsets are spread 0.99..1.99 relative to the anchor (see
            // the band loop below for the exact constraint window); a uniform
            // per-band jump would push tall frames far past the window and
            // draw them over characters standing in front (playtest).
            // mountOffsetY shrinks the band height for mounted riders so the
            // rider slices above the mount. Unmounted frames are ALWAYS a
            // single band: the deeper (+3, +5, ...) bands of a tall frame
            // would outrank a player standing on the front diagonal (+2) and
            // draw over them.
            int bandHeight = (int)spr->Height;
            if (mountOffsetY > 0)
            {
                bandHeight = (int)spr->Height + frame.CenterY - mountOffsetY;
            }
            if (bandHeight > (int)spr->Height)
            {
                bandHeight = (int)spr->Height;
            }
            if (bandHeight < 1)
            {
                bandHeight = 1;
            }

            const float invHeight = 1.0f / (float)spr->Height;
            int remains = (int)spr->Height;
            // bands progress from 0.99 (top/rear of the sprite) up to 1.99
            // (bottom/forward part):
            // - > 0.98: beats side-diagonal ground (the corpse's right/left
            //   flanks draw over adjacent ground)
            // - < 1.0 top band: a character standing on a side diagonal (NE/E
            //   quadrant of the sprite) wins by 0.01
            // - > 1.99 bottom band: the forward-lying body draws over
            //   front-diagonal ground
            // - < 2.01 every band: a character on the front diagonal wins
            const int bandCount = (remains + bandHeight - 1) / bandHeight;
            const float bandStep =
                (bandCount > 1) ? 1.0f / (float)(bandCount - 1) : 0.0f;
            uint32_t bandTop = 0;
            for (int band = 0; remains > 0; band++)
            {
                const int bandSize = (bandHeight < remains) ? bandHeight : remains;
                g_WorldObjectDepth = baseDepth + 0.99f + (float)band * bandStep;
                DrawQuadCmd textureCmd{ spr->Texture->Texture,
                                        x,
                                        y + (int)bandTop,
                                        spr->Texture->Width,
                                        (uint32_t)bandSize,
                                        1.f,
                                        (float)bandSize * invHeight,
                                        g_ColorWhite,
                                        mirror };
                textureCmd.v0 = (float)bandTop * invHeight;
                RenderAdd_DrawQuad(g_renderCmdList, textureCmd);
                bandTop += (uint32_t)bandSize;
                remains -= bandSize;
            }
            g_WorldObjectDepth = baseDepth;
        }

        if (spectralColor)
        {
            if (m_UseBlending)
            {
                SCOPED_GL_DEBUG_MARKER_LABEL("CAnimationManager::Draw UseBlending");
                RenderAdd_SetBlend(
                    g_renderCmdList,
                    BlendStateCmd{ BlendFactor::BlendFactor_SrcAlpha,
                                   BlendFactor::BlendFactor_OneMinusSrcAlpha });
            }
            else
            {
                SCOPED_GL_DEBUG_MARKER_LABEL("CAnimationManager::Draw NoBlending");
                RenderAdd_DisableBlend(g_renderCmdList);
            }
        }
    }
}

void CAnimationManager::FixSittingDirection(uint8_t &layerDirection, bool &mirror, int &x, int &y)
{
    if (m_Sitting <= 0 || size_t(m_Sitting) > countof(SITTING_INFO))
    {
        return;
    }
    const SITTING_INFO_DATA &data = SITTING_INFO[m_Sitting - 1];
    auto dir = Anim.Direction;
    switch (dir)
    {
        case 7:
        case 0:
        {
            if (data.Direction1 == INVALID_DIRECTION)
            {
                if (dir == 7)
                {
                    dir = data.Direction4;
                }
                else
                {
                    dir = data.Direction2;
                }
            }
            else
            {
                dir = data.Direction1;
            }
            break;
        }
        case 1:
        case 2:
        {
            if (data.Direction2 == INVALID_DIRECTION)
            {
                if (dir == 1)
                {
                    dir = data.Direction1;
                }
                else
                {
                    dir = data.Direction3;
                }
            }
            else
            {
                dir = data.Direction2;
            }
            break;
        }
        case 3:
        case 4:
        {
            if (data.Direction3 == INVALID_DIRECTION)
            {
                if (dir == 3)
                {
                    dir = data.Direction2;
                }
                else
                {
                    dir = data.Direction4;
                }
            }
            else
            {
                dir = data.Direction3;
            }
            break;
        }
        case 5:
        case 6:
        {
            if (data.Direction4 == INVALID_DIRECTION)
            {
                if (dir == 5)
                {
                    dir = data.Direction3;
                }
                else
                {
                    dir = data.Direction1;
                }
            }
            else
            {
                dir = data.Direction4;
            }
            break;
        }
        default:
            break;
    }

    layerDirection = dir;
    GetSittingAnimDirection(dir, mirror, x, y);
    const int offsX = SITTING_OFFSET_X;
    if (mirror)
    {
        if (dir == 3)
        {
            y += 25 + data.MirrorOffsetY;
            x += offsX - 4;
        }
        else
        {
            y += data.OffsetY + 9;
        }
    }
    else
    {
        if (dir == 3)
        {
            y += 23 + data.MirrorOffsetY;
            x -= 3;
        }
        else
        {
            y += 10 + data.OffsetY;
            x -= offsX + 1;
        }
    }

    Anim.Direction = dir;
}

void CAnimationManager::DrawCharacter(CGameCharacter *obj, int x, int y)
{
    SCOPED_GL_DEBUG_MARKER_LABEL("CAnimationManager::DrawCharacter");
    m_Transform = false;

    int drawX = x + obj->OffsetX;
    int drawY = y + obj->OffsetY - obj->OffsetZ - 3;

    uint16_t targetColor = 0;
    bool needHPLine = false;
    uint32_t serial = obj->Serial;
    bool drawShadow = !obj->IsDead();
    m_UseBlending = false;

    if (g_DrawAura)
    {
        uint32_t auraColor = uo_hue_get_color_poly(
            16, g_ConfigManager.GetColorByNotoriety(obj->Notoriety));
        RenderAdd_SetBlend(
            g_renderCmdList,
            BlendStateCmd{ BlendFactor::BlendFactor_One,
                           BlendFactor::BlendFactor_OneMinusSrcAlpha });
        RenderAdd_SetColor(
            g_renderCmdList,
            SetColorCmd{ { ToColorR(auraColor) / 255.f,
                           ToColorG(auraColor) / 255.f,
                           ToColorB(auraColor) / 255.f,
                           ToColorA(auraColor) / 255.f } });

        RenderAdd_SetDrawMode(g_renderCmdList, SetDrawModeCmd{SDM_NO_COLOR});
        g_AuraTexture.Draw(drawX - g_AuraTexture.Width / 2, drawY - g_AuraTexture.Height / 2);

        RenderAdd_SetColor(g_renderCmdList, SetColorCmd{ g_ColorWhite });
        RenderAdd_DisableBlend(g_renderCmdList);
    }

    if (obj->Hidden())
    {
        drawShadow = false;
        Color = 0x038E;

        if (obj->IsPlayer() || !g_ConfigManager.UseHiddenModeOnlyForSelf)
        {
            switch (g_ConfigManager.HiddenCharactersRenderMode)
            {
                case HCRM_ALPHA_BLENDING:
                {
                    m_UseBlending = true;

                    RenderAdd_SetColor(
                        g_renderCmdList,
                        SetColorCmd{ { 1.f, 1.f, 1.f, g_ConfigManager.HiddenAlpha / 255.f } });
                    RenderAdd_SetBlend(
                        g_renderCmdList,
                        BlendStateCmd{ BlendFactor::BlendFactor_SrcAlpha,
                                       BlendFactor::BlendFactor_OneMinusSrcAlpha });

                    Color = 0x038C;

                    break;
                }
                case HCRM_SPECTRAL_COLOR:
                {
                    Color = 0x4001;
                    break;
                }
                case HCRM_SPECIAL_SPECTRAL_COLOR:
                {
                    Color = 0x4666;
                    break;
                }
                default:
                    break;
            }
        }
    }
    else if (g_StatusbarUnderMouse == serial)
    {
        Color = g_ConfigManager.GetColorByNotoriety(obj->Notoriety);
    }
    else
    {
        Color = 0;

        if (g_ConfigManager.GetApplyStateColorOnCharacters() &&
            (obj->IsPlayer() || g_ConfigManager.GetApplyStateColorOnNPCs()))
        {
            if (obj->IsPoisoned() || obj->SA_Poisoned)
            {
                Color = 0x0044;
            }
            else if (obj->IsParalyzed())
            {
                Color = 0x014C;
            }
            else if (obj->Notoriety != NT_INVULNERABLE && obj->YellowHits())
            {
                Color = 0x0030;
            }
            else if (obj->pvpCaller)
            {
                Color = 0x080D;
            }
        }

        if (obj->IsDead())
        {
            Color = 0x0386;
        }
    }

    uint8_t *drawTextureColor = obj->m_DrawTextureColor;

    if (!m_UseBlending && drawTextureColor[3] != 0xFF)
    {
        m_UseBlending = true;
        RenderAdd_SetBlend(
            g_renderCmdList,
            BlendStateCmd{ BlendFactor::BlendFactor_SrcAlpha,
                           BlendFactor::BlendFactor_OneMinusSrcAlpha });
        RenderAdd_SetColor(
            g_renderCmdList,
            SetColorCmd{ { drawTextureColor[0] / 255.f,
                           drawTextureColor[1] / 255.f,
                           drawTextureColor[2] / 255.f,
                           drawTextureColor[3] / 255.f } });
    }

    bool isAttack = (serial == g_LastAttackObject);
    bool underMouseTarget = (g_SelectedObject.Object == obj && g_Target.IsTargeting());

    if (!obj->IsPlayer() && (isAttack || underMouseTarget || serial == g_LastTargetObject))
    {
        targetColor = g_ConfigManager.GetColorByNotoriety(obj->Notoriety);

        if (isAttack || serial == g_LastTargetObject)
        {
            needHPLine = (serial != g_NewTargetSystem.Serial);
        }

        if (isAttack || underMouseTarget)
        {
            Color = targetColor;
        }
    }

    Anim.Direction = 0;
    obj->UpdateAnimationInfo_ProcessSteps(Anim.Direction);

    bool mirror = false;
    uint8_t layerDir = Anim.Direction;

    GetAnimDirection(Anim.Direction, mirror);

    const auto graphic = /*GetGraphicForAnimation*/ obj->Graphic;
    uint8_t frameIndex = obj->AnimIndex;
    uint8_t animGroup = obj->GetGroupForAnimation(graphic, true);
    Anim.Group = animGroup;

    CGameItem *goi = obj->FindLayer(OL_MOUNT);
    // vertical mount offset: shrinks the rider's slice band height so the rider bands above the mount
    int mountOffsetY = 0;
    int lightOffset = 20;
    if (obj->IsHuman() && goi != nullptr && !obj->IsDrivingBoat()) //Draw mount
    {
        m_Sitting = 0;
        lightOffset += 20;

        uint16_t mountID = goi->GetGraphicForAnimation();
        int mountedHeightOffset = 0;
        if (mountID < MAX_ANIMATIONS_DATA_INDEX_COUNT)
        {
            mountedHeightOffset = g_Index.m_Anim[mountID].MountedHeightOffset;
            mountOffsetY = mountedHeightOffset;
        }

        if (drawShadow)
        {
            Draw(obj, drawX, drawY + 10 + mountedHeightOffset, mirror, frameIndex, 0, true);
            Anim.Group = obj->GetGroupForAnimation(mountID, false);
            Draw(goi, drawX, drawY, mirror, frameIndex, mountID + 0x10000);
        }
        else
        {
            Anim.Group = obj->GetGroupForAnimation(mountID, false);
        }

        Draw(goi, drawX, drawY, mirror, frameIndex, mountID);
        drawY += mountedHeightOffset;
    }
    else
    {
        m_Sitting = obj->IsSitting();

        if (m_Sitting != 0)
        {
            animGroup = PAG_STAND;
            frameIndex = 0;

            obj->UpdateAnimationInfo_ProcessSteps(Anim.Direction);

            FixSittingDirection(layerDir, mirror, drawX, drawY);

            if (Anim.Direction == 3)
            {
                animGroup = 25;
            }
            else
            {
                m_Transform = true;
            }
        }
        else if (drawShadow)
        {
            Draw(obj, drawX, drawY, mirror, frameIndex, 0, true);
        }
    }

    Anim.Group = animGroup;

    Draw(obj, drawX, drawY, mirror, frameIndex, 0, false, 0, mountOffsetY); //Draw character
    if (g_DeveloperMode == DM_DEBUGGING)
    {
        char buf[100] = { 0 };
        sprintf(buf, "A:0x%04X G:%02d D:%02d", Anim.Graphic, Anim.Group, Anim.Direction);
        const auto py = drawY - 72;
        const auto px = drawX - 50;
        g_FontManager.DrawA(3, buf, 0x35, px, py, 100, TS_CENTER);
    }

    if (obj->IsHuman()) //Draw layered objects
    {
        DrawEquippedLayers(false, obj, drawX, drawY, mirror, layerDir, frameIndex, lightOffset);

        const bool validSitting =
            (m_Sitting > 0) && (size_t(m_Sitting) <= countof(SITTING_INFO));
        const SITTING_INFO_DATA &sittingData =
            SITTING_INFO[validSitting ? m_Sitting - 1 : 0];

        if (validSitting && Anim.Direction == 3 && sittingData.DrawBack &&
            obj->FindLayer(OL_CLOAK) == nullptr)
        {
            for (CRenderWorldObject *ro = obj->m_PrevXY; ro != nullptr; ro = ro->m_PrevXY)
            {
                if ((ro->Graphic & 0x3FFF) == sittingData.Graphic)
                {
                    // scissor-test offsets
                    int xOffset = mirror ? -20 : 0;
                    int yOffset = -70;

                    Render_PushScissor(
                        drawX + xOffset,
                        g_GameWindow.GetSize().Height - drawY + yOffset - 40,
                        20,
                        40);
                    bool selected = g_SelectedObject.Object == ro;
                    g_Game.DrawStaticArt(
                        sittingData.Graphic,
                        selected ? 0x0035 : ro->Color,
                        ro->RealDrawX,
                        ro->RealDrawY,
                        !selected);
                    Render_PopScissor();
                    break;
                }
            }
        }
    }

    if (m_UseBlending)
    {
        m_UseBlending = false;
        RenderAdd_SetColor(g_renderCmdList, SetColorCmd{ g_ColorWhite });
        RenderAdd_DisableBlend(g_renderCmdList);
    }

    if (!g_ConfigManager.DisableNewTargetSystem && g_NewTargetSystem.Serial == obj->Serial)
    {
        const auto id = obj->GetGraphicForAnimation();
        const auto group = Anim.Group;
        const auto dir = Anim.Direction;
        auto *const animation = ExecuteAnimation({ id, group, dir }, g_Ticks);
        if (animation != nullptr && animation->Frames != nullptr)
        {
            auto &frame = animation->Frames[0];
            auto *spr = (CSprite *)frame.UserData;
            assert(spr);

            int frameWidth = spr->Width;
            int frameHeight = spr->Height;

            if (frameWidth >= 80)
            {
                g_NewTargetSystem.GumpTop = 0x756D;
                g_NewTargetSystem.GumpBottom = 0x756A;
            }
            else if (frameWidth >= 40)
            {
                g_NewTargetSystem.GumpTop = 0x756E;
                g_NewTargetSystem.GumpBottom = 0x756B;
            }
            else
            {
                g_NewTargetSystem.GumpTop = 0x756F;
                g_NewTargetSystem.GumpBottom = 0x756C;
            }

            switch (obj->Notoriety)
            {
                case NT_INNOCENT:
                {
                    g_NewTargetSystem.ColorGump = 0x7570;
                    break;
                }
                case NT_FRIENDLY:
                {
                    g_NewTargetSystem.ColorGump = 0x7571;
                    break;
                }
                case NT_SOMEONE_GRAY:
                case NT_CRIMINAL:
                {
                    g_NewTargetSystem.ColorGump = 0x7572;
                    break;
                }
                case NT_ENEMY:
                {
                    g_NewTargetSystem.ColorGump = 0x7573;
                    break;
                }
                case NT_MURDERER:
                {
                    g_NewTargetSystem.ColorGump = 0x7576;
                    break;
                }
                case NT_INVULNERABLE:
                {
                    g_NewTargetSystem.ColorGump = 0x7575;
                    break;
                }
                default:
                    break;
            }

            int per = obj->MaxHits;

            if (per > 0)
            {
                per = (obj->Hits * 100) / per;

                if (per > 100)
                {
                    per = 100;
                }

                if (per < 1)
                {
                    per = 0;
                }
                else
                {
                    per = (34 * per) / 100;
                }
            }

            g_NewTargetSystem.Hits = per;
            g_NewTargetSystem.X = drawX;
            g_NewTargetSystem.TopY = drawY - frameHeight - 8;
            g_NewTargetSystem.BottomY = drawY + 7;
            g_NewTargetSystem.TargetedCharacter = obj;
            if (obj->IsPoisoned() || obj->SA_Poisoned)
            {
                g_NewTargetSystem.HealthColor = 63; //Character status line (green)
            }
            else if (obj->YellowHits())
            {
                g_NewTargetSystem.HealthColor = 53; //Character status line (green)
            }
            else
            {
                g_NewTargetSystem.HealthColor = 90; //Character status line (blue)
            }
        }
    }

    if (needHPLine)
    {
        int per = obj->MaxHits;

        if (per > 0)
        {
            per = (obj->Hits * 100) / per;

            if (per > 100)
            {
                per = 100;
            }

            if (per < 1)
            {
                per = 0;
            }
            else
            {
                per = (34 * per) / 100;
            }
        }

        if (isAttack)
        {
            PrepareTargetAttackGump(g_AttackTargetGump, drawX, drawY, targetColor, per, *obj);
        }
        else
        {
            PrepareTargetAttackGump(g_TargetGump, drawX, drawY, targetColor, per, *obj);
        }
    }
}

void CAnimationManager::PrepareTargetAttackGump(
    CTargetGump &gump, int drawX, int drawY, uint16_t targetColor, int per, CGameCharacter &obj)
{
    gump.X = drawX - 20;
    gump.Y = drawY;
    gump.Color = targetColor;
    gump.Hits = per;
    gump.TargetedCharacter = &obj;
    if (obj.IsPoisoned() || obj.SA_Poisoned)
    {
        gump.HealthColor = 63; //Character status line (green)
    }
    else if (obj.YellowHits())
    {
        gump.HealthColor = 53; //Character status line (green)
    }
    else
    {
        gump.HealthColor = 90; //Character status line (blue)
    }
}

bool CAnimationManager::CharacterPixelsInXY(CGameCharacter *obj, int x, int y)
{
    y -= 3;
    m_Sitting = obj->IsSitting();
    Anim.Direction = 0;
    obj->UpdateAnimationInfo_ProcessSteps(Anim.Direction);

    bool mirror = false;
    uint8_t layerDir = Anim.Direction;

    GetAnimDirection(Anim.Direction, mirror);

    uint8_t animIndex = obj->AnimIndex;
    uint8_t animGroup = obj->GetGroupForAnimation(0, true);

    CGameItem *goi = obj->FindLayer(OL_MOUNT);

    int drawX = x - obj->OffsetX;
    int drawY = y - obj->OffsetY - obj->OffsetZ;

    if (obj->IsHuman() && goi != nullptr) //Check mount
    {
        uint16_t mountID = goi->GetGraphicForAnimation();
        Anim.Group = obj->GetGroupForAnimation(mountID, false);
        if (TestPixels(goi, drawX, drawY, mirror, animIndex, mountID))
        {
            return true;
        }

        if (mountID < MAX_ANIMATIONS_DATA_INDEX_COUNT)
        {
            drawY += g_Index.m_Anim[mountID].MountedHeightOffset;
        }
    }
    else if (m_Sitting != 0)
    {
        animGroup = PAG_STAND;
        animIndex = 0;
        obj->UpdateAnimationInfo_ProcessSteps(Anim.Direction);
        FixSittingDirection(layerDir, mirror, drawX, drawY);
        if (Anim.Direction == 3)
        {
            animGroup = 25;
        }
    }

    Anim.Group = animGroup;

    return TestPixels(obj, drawX, drawY, mirror, animIndex) ||
           DrawEquippedLayers(true, obj, drawX, drawY, mirror, layerDir, animIndex, 0);
}

void CAnimationManager::DrawCorpse(CGameItem *obj, int x, int y)
{
    SCOPED_GL_DEBUG_MARKER_LABEL("CAnimationManager::DrawCorpse");
    if (g_CorpseManager.InList(obj->Serial, 0))
    {
        return;
    }

    m_Sitting = 0;
    Anim.Direction = (obj->Layer & 0x7F) & 7;
    bool mirror = false;
    GetAnimDirection(Anim.Direction, mirror);
    Color = obj->Hidden() ? 0x038E : 0;
    uint8_t animIndex = obj->AnimIndex;
    const uint16_t graphic = g_AnimationManager.ConvertBodyIfNeeded(obj->GetGraphicForAnimation());
    Anim.Group = GetDieGroupIndex(graphic, obj->UsedLayer != 0);
    if (obj->Count <= 1999) // large amounts skip body frame resolution
    {
        Draw(obj, x, y, mirror, animIndex); //Draw animation
    }
    DrawEquippedLayers(false, obj, x, y, mirror, Anim.Direction, animIndex, 0);
}

bool CAnimationManager::CorpsePixelsInXY(CGameItem *obj, int x, int y)
{
    if (g_CorpseManager.InList(obj->Serial, 0))
    {
        return false;
    }

    m_Sitting = 0;
    Anim.Direction = (obj->Layer & 0x7F) & 7;
    bool mirror = false;

    GetAnimDirection(Anim.Direction, mirror);

    uint8_t animIndex = obj->AnimIndex;
    Anim.Group = GetDieGroupIndex(obj->GetGraphicForAnimation(), obj->UsedLayer != 0);

    return TestPixels(obj, x, y, mirror, animIndex) ||
           DrawEquippedLayers(true, obj, x, y, mirror, Anim.Direction, animIndex, 0);
}

uint16_t CAnimationManager::ConvertBodyIfNeeded(uint16_t graphic, bool isParent)
{
    uint16_t newGraphic = graphic;
    uo_find_body_replacement(newGraphic, isParent);
    return newGraphic;
}

/*
AnimationGroup &CAnimationManager::GetBodyAnimationGroup(uint16_t graphic, uint8_t group, uint16_t &outHue, bool isParent)
{
    uint16_t newGraphic = graphic;
    outHue = g_Index.m_Anim[graphic].Color;
    if (!uo_find_body_replacement(newGraphic, isParent))
    {
        return g_Index.m_Anim[graphic].Groups[group];
    }

    return g_Index.m_Anim[newGraphic].Groups[group];
}
*/

static std::unordered_map<AnimationId, AnimationFrameInfo> s_DimensionsCache;

AnimationFrameInfo
CAnimationManager::GetAnimationDimensions(uint8_t frameIndex, AnimationState anim, bool isCorpse)
{
    AnimationFrameInfo result = {};
    const auto animId = AnimId(anim);
    auto *const animation = uo_animation_get(animId);
    if (animation == nullptr)
        return result;

    const auto it = s_DimensionsCache.find(animId);
    if (it != s_DimensionsCache.end())
        return it->second;

    int fc = animation->FrameCount;
    if (fc > 0)
    {
        if (frameIndex >= fc)
        {
            frameIndex = 0;
        }

        if (animation->Frames != nullptr)
        {
            auto &frame = animation->Frames[frameIndex];
            auto *spr = (CSprite *)frame.UserData;
            if (spr)
            {
                result.Width = spr->Width;
                result.Height = spr->Height;
                result.CenterX = frame.CenterX;
                result.CenterY = frame.CenterY;
                s_DimensionsCache[animId] = result;
                return result;
            }
        }
    }

    g_FileManager.LoadAnimationFrameInfo(result, anim, frameIndex, isCorpse);
    s_DimensionsCache[animId] = result;
    return result;
}

AnimationFrameInfo CAnimationManager::GetAnimationDimensions(
    uint8_t animIndex, AnimationState anim, bool isMounted, bool isCorpse, uint8_t frameIndex)
{
    anim.Direction &= 0x7F;
    bool mirror = false;
    GetAnimDirection(anim.Direction, mirror);
    if (frameIndex == 0xFF)
    {
        frameIndex = animIndex;
    }

    auto frame = GetAnimationDimensions(frameIndex, anim, isCorpse);
    if (frame.Width == 0 && frame.Height == 0 && frame.CenterX == 0 && frame.CenterY == 0)
    {
        frame.Height = isMounted ? 100 : 60;
    }
    if (isCorpse)
    {
        // corpse draw fixups: a mirrored direction folds the center into the
        // width, and a non-negative vertical center extends the sprite
        // downward instead of shifting it
        if (mirror)
        {
            frame.CenterX = frame.Width - frame.CenterX;
        }
        if (frame.CenterY >= 0)
        {
            frame.Height += frame.CenterY;
        }
    }
    return frame;
}

DRAW_FRAME_INFORMATION
CAnimationManager::CollectFrameInformation(CGameObject *gameObject, bool checkLayers)
{
    m_Sitting = 0;
    Anim.Direction = 0;

    DRAW_FRAME_INFORMATION dfInfo = {};

    std::vector<CGameItem *> &list = gameObject->m_DrawLayeredObjects;

    if (checkLayers)
    {
        list.clear();

        memset(&m_CharacterLayerGraphic[0], 0, sizeof(m_CharacterLayerGraphic));
        memset(&m_CharacterLayerAnimID[0], 0, sizeof(m_CharacterLayerAnimID));

        for (CGameItem *item = (CGameItem *)gameObject->m_Items; item != nullptr; item = (CGameItem *)item->m_Next)
        {
            if (item->Layer < OL_MOUNT)
            {
                m_CharacterLayerGraphic[item->Layer] = item->Graphic;
                m_CharacterLayerAnimID[item->Layer] = item->AnimID;
            }
        }
    }

    if (gameObject->NPC)
    {
        CGameCharacter *obj = (CGameCharacter *)gameObject;
        obj->UpdateAnimationInfo_ProcessSteps(Anim.Direction);

        bool mirror = false;
        // raw facing direction for the cloak draw-order rule (before the
        // animation-direction remap)
        const uint8_t rawDir = Anim.Direction & 7;

        GetAnimDirection(Anim.Direction, mirror);

        uint8_t animIndex = obj->AnimIndex;
        uint8_t animGroup = obj->GetGroupForAnimation(0, true);

        FRAME_OUTPUT_INFO info = {};

        CGameItem *goi = obj->FindLayer(OL_MOUNT);
        if (goi != nullptr) //Check mount
        {
            uint16_t mountID = goi->GetGraphicForAnimation();
            Anim.Group = obj->GetGroupForAnimation(mountID, false);
            CalculateFrameInformation(info, goi, mirror, animIndex);
            switch (animGroup)
            {
                case PAG_FIDGET_1:
                case PAG_FIDGET_2:
                case PAG_FIDGET_3:
                {
                    animGroup = PAG_ONMOUNT_STAND;
                    animIndex = 0;
                    break;
                }
                default:
                    break;
            }
        }

        Anim.Group = animGroup;

        CalculateFrameInformation(info, obj, mirror, animIndex);

        if (obj->IsHuman() && checkLayers) //Check layred objects
        {
            // graphic-driven equipment draw order (ItemDrawOrder.h)
            int layerOrder[USED_LAYER_COUNT > ItemDrawOrder::LAYER_SLOTS ? USED_LAYER_COUNT : ItemDrawOrder::LAYER_SLOTS];
            const int layerCount = ItemDrawOrder::ResolveWorldOrder(obj, rawDir, layerOrder);
            for (int l = 0; l < layerCount; l++)
            {
                goi = obj->FindLayer(layerOrder[l]);

                if (goi == nullptr || (goi->AnimID == 0u))
                {
                    continue;
                }

                if (!IsCovered(goi->Layer, obj))
                {
                    list.push_back(goi);
                    CalculateFrameInformation(info, goi, mirror, animIndex);
                }
            }
        }

        dfInfo.OffsetX = abs(info.StartX);
        dfInfo.OffsetY = abs(info.StartY);
        dfInfo.Width = dfInfo.OffsetX + info.EndX;
        dfInfo.Height = dfInfo.OffsetY + info.EndY;
    }
    else if (gameObject->IsCorpse())
    {
        CGameItem *obj = (CGameItem *)gameObject;

        Anim.Direction = (obj->Layer & 0x7F) & 7;
        const uint8_t rawDir = Anim.Direction;
        bool mirror = false;

        GetAnimDirection(Anim.Direction, mirror);

        uint8_t animIndex = obj->AnimIndex;
        Anim.Group = GetDieGroupIndex(obj->GetGraphicForAnimation(), obj->UsedLayer != 0u);

        FRAME_OUTPUT_INFO info = {};

        CalculateFrameInformation(info, obj, mirror, animIndex);

        if (checkLayers)
        {
            // graphic-driven equipment draw order (ItemDrawOrder.h)
            int layerOrder[USED_LAYER_COUNT > ItemDrawOrder::LAYER_SLOTS ? USED_LAYER_COUNT : ItemDrawOrder::LAYER_SLOTS];
            const int layerCount = ItemDrawOrder::ResolveWorldOrder(obj, rawDir, layerOrder);
            for (int l = 0; l < layerCount; l++)
            {
                CGameItem *goi = obj->FindLayer(layerOrder[l]);

                if (goi != nullptr && (goi->AnimID != 0u))
                {
                    if (!IsCovered(goi->Layer, obj))
                    {
                        list.push_back(goi);
                        CalculateFrameInformation(info, goi, mirror, animIndex);
                    }
                }
            }
        }

        dfInfo.OffsetX = abs(info.StartX);
        dfInfo.OffsetY = abs(info.StartY);
        dfInfo.Width = dfInfo.OffsetX + info.EndX;
        dfInfo.Height = dfInfo.OffsetY + info.EndY;
    }

    return dfInfo;
}

bool CAnimationManager::DrawEquippedLayers(
    bool selection,
    CGameObject *obj,
    int drawX,
    int drawY,
    bool mirror,
    uint8_t layerDir,
    uint8_t animIndex,
    int lightOffset)
{
    SCOPED_GL_DEBUG_MARKER_LABEL("CAnimationManager::DrawEquippedLayers");
    bool result = false;
    const auto &list = obj->m_DrawLayeredObjects;
    uint16_t bodyGraphic = obj->Graphic;
    if (obj->IsCorpse())
    {
        bodyGraphic = obj->Count;
    }

    if (selection)
    {
        for (auto i = list.begin(); i != list.end() && !result; ++i)
        {
            uint16_t id = (*i)->AnimID;
            const auto *const conv = uo_get_equipconv(bodyGraphic, id);
            if (conv != nullptr)
            {
                id = conv->Graphic;
            }
            result = TestPixels(*i, drawX, drawY, mirror, animIndex, id);
        }
    }
    else
    {
        for (auto i = list.begin(); i != list.end(); ++i)
        {
            CGameItem *item = *i;
            uint16_t id = item->AnimID;
            uint16_t convColor = 0;
            const auto *const conv = uo_get_equipconv(bodyGraphic, id);
            if (conv != nullptr)
            {
                id = conv->Graphic;
                convColor = conv->Color;
            }
            Draw(item, drawX, drawY, mirror, animIndex, id, convColor);
            if (item->IsLightSource() && g_GameScreen.UseLight)
            {
                g_GameScreen.AddLight(obj, item, drawX, drawY - lightOffset);
            }
        }
    }

    return result;
}

bool CAnimationManager::IsCovered(int layer, CGameObject *owner)
{
    // Explicit per-layer occlusion. The paint order alone is not enough: a
    // layer's gump can paint outside the bounds of the item meant to cover it
    // (oversized custom art leaks past the occluder), so layers that an
    // occluder is expected to fully hide are culled here. Robe graphics are
    // compared raw (item Graphic); pants/skirt/robe AnimIDs use the equip
    // AnimID. The exception robe graphics are open/half robes that leave the
    // chest/arms visible.
    const uint16_t robeGfx = m_CharacterLayerGraphic[OL_ROBE];
    const uint16_t robeAnim = m_CharacterLayerAnimID[OL_ROBE];

    const bool robeLeavesChestVisible =
        robeGfx == 0x9985 || robeGfx == 0x9986 || robeGfx == 0xA2CA ||
        robeGfx == 0xA2CB || robeGfx == 0xA412 || robeGfx == 0xB1DE;

    switch (layer)
    {
        case OL_SHOES:
        {
            return true;
        }
        case OL_PANTS:
        {
            if (m_CharacterLayerGraphic[OL_LEGS] != 0 || robeAnim == 0x504)
            {
                return true;
            }

            const uint16_t pantsAnim = m_CharacterLayerAnimID[OL_PANTS];
            if (pantsAnim != 0x1EB && pantsAnim != 0x1FA && pantsAnim != 0x200)
            {
                return false;
            }

            const uint16_t skirtAnim = m_CharacterLayerAnimID[OL_SKIRT];
            if (skirtAnim != 0 && skirtAnim != 0x1C7 && skirtAnim != 0x1E4)
            {
                return true;
            }

            if (robeAnim == 0)
            {
                return false;
            }

            if (robeAnim < 0x4EC)
            {
                if (robeAnim > 0x4E7)
                {
                    return false;
                }
                return robeAnim != 0x229;
            }

            return (uint16_t)(robeAnim - 0x5E2) > 3;
        }
        case OL_TUNIC:
        {
            // tunic AnimID 0x238 is moved on top of the robe (surcoat); hide
            // it when a full robe is worn underneath
            if (m_CharacterLayerAnimID[OL_TUNIC] == 0x238)
            {
                return robeGfx != 0 && !robeLeavesChestVisible;
            }

            return false;
        }
        case OL_TORSO:
        {
            if (robeGfx != 0 && !robeLeavesChestVisible)
            {
                return true;
            }

            const uint16_t tunic = m_CharacterLayerGraphic[OL_TUNIC];
            if (tunic != 0 && tunic != 0x1541 && tunic != 0x1542)
            {
                const uint16_t torso = m_CharacterLayerGraphic[OL_TORSO];
                if (torso == 0x782A || torso == 0x782B)
                {
                    return true;
                }
            }

            return false;
        }
        case OL_ARMS:
        {
            return robeGfx != 0 && !robeLeavesChestVisible;
        }
        case OL_NECKLACE:
        {
            if (robeGfx == 0)
            {
                return false;
            }

            // open/half robes leave a neck item (AnimID 0x5EC) visible
            if (robeAnim == 0x5F2 || robeAnim == 0x5F5 ||
                (robeAnim >= 0x4E8 && robeAnim <= 0x4EB) ||
                (robeAnim >= 0x5E2 && robeAnim <= 0x5E5))
            {
                return false;
            }

            return m_CharacterLayerAnimID[OL_NECKLACE] == 0x5EC;
        }
        case OL_BRACELET:
        {
            return m_CharacterLayerGraphic[OL_BRACELET] == 0xB1C0 &&
                   m_CharacterLayerGraphic[OL_ARMS] != 0;
        }
        case OL_HELMET:
            if (g_ConfigManager.DrawHelmetsOnShroud)
            {
                return false;
            }
            // fall through
        case OL_HAIR:
        {
            // a 0xA42B/0xA42C helmet hides the hair as well. The layer graphic is
            // 0 when nothing is worn on the helmet slot, so require the item to be
            // present: `uint16_t - 0xA42B` promotes to int and a missing helmet
            // would wrap negative and match `< 2`, hiding every character's hair.
            const uint16_t helmetGfx = m_CharacterLayerGraphic[OL_HELMET];
            if (layer == OL_HAIR && helmetGfx != 0 && (uint16_t)(helmetGfx - 0xA42B) < 2)
            {
                return true;
            }

            // hood-style robes hide hair and helmet
            bool covered;
            if (robeGfx < 0x4B9E)
            {
                if (robeGfx != 0x4B9D)
                {
                    if (robeGfx < 0x2FBA)
                    {
                        if (robeGfx != 0x2FB9)
                        {
                            if (robeGfx > 0x2687)
                            {
                                return false;
                            }
                            if (robeGfx < 0x2683 &&
                                (robeGfx < 0x204E || robeGfx > 0x204F))
                            {
                                return false;
                            }
                        }
                    }
                    else if (robeGfx != 0x3173)
                    {
                        return false;
                    }
                    covered = true;
                }
                else
                {
                    covered = true;
                }
            }
            else if (robeGfx < 0xA0B0)
            {
                covered = (robeGfx >= 0xA0AB || robeGfx == 0x7816);
            }
            else
            {
                covered = (robeGfx == 0xB2B7);
            }

            if (!covered)
            {
                return false;
            }

            // these hoods cover the head on every body except gargoyles
            uint16_t body = owner->Graphic;
            if (owner->IsCorpse())
            {
                body = ((CGameItem *)owner)->Count;
            }
            const bool isGargoyle = body == 0x029A || body == 0x029B ||
                                    body == 0x02B6 || body == 0x02B7;
            return !isGargoyle;
        }
        case OL_SKIRT:
        {
            const uint16_t skirtAnim = m_CharacterLayerAnimID[OL_SKIRT];
            if (skirtAnim != 0x1C7 && skirtAnim != 0x1E4)
            {
                return false;
            }

            const uint16_t pantsAnim = m_CharacterLayerAnimID[OL_PANTS];
            return pantsAnim == 0x1EB || pantsAnim == 0x1FA || pantsAnim == 0x200;
        }
        default:
            break;
    }

    return false;
}

uint8_t CAnimationManager::GetReplacedObjectAnimation(CGameCharacter *obj, uint16_t index) const
{
    auto getReplaceGroup = [](const auto &list, uint16_t animIndex) -> uint8_t {
        for (const auto &item : list)
        {
            if (item.first == animIndex)
            {
                return checked_cast<uint8_t>(item.second == 0xff ? 0 : item.second);
            }
        }
        return checked_cast<uint8_t>(animIndex);
    };

    const ANIMATION_GROUPS group = GetGroupIndex(obj->Graphic);
    if (group == AG_LOW)
    {
        return getReplaceGroup(g_FileManager.m_GroupReplaces[0], index) % LAG_ANIMATION_COUNT;
    }
    if (group == AG_PEOPLE)
    {
        return getReplaceGroup(g_FileManager.m_GroupReplaces[1], index) % PAG_ANIMATION_COUNT;
    }
    return (uint8_t)(index % HAG_ANIMATION_COUNT);
}

bool CAnimationManager::IsReplacedObjectAnimation(uint8_t anim, uint16_t v13) const
{
    if (anim >= countof(g_FileManager.m_GroupReplaces))
        return false;

    for (const auto &item : g_FileManager.m_GroupReplaces[anim])
    {
        if (item.first == v13)
        {
            return item.second != 0xff;
        }
    }
    return false;
}

uint8_t
CAnimationManager::GetObjectNewAnimationType_0(
    CGameCharacter *obj, uint16_t action, uint8_t mode, uint16_t *outFrameCount)
{
    if (action <= 10)
    {
        const IndexAnimation &ia = g_Index.m_Anim[obj->Graphic];
        ANIMATION_GROUPS_TYPE type = AGT_MONSTER;
        if (ia.Flags & AF_FOUND)
        {
            type = ia.Type;
        }

        if (type == AGT_MONSTER)
        {
            switch (mode % 4)
            {
                case 1:
                    return 5;
                case 2:
                    return 6;
                case 3:
                    if (ia.Flags & AF_UNKNOWN_1)
                    {
                        return 12;
                    }
                    // fall through
                case 0:
                    return 4;
                default:
                    break;
            }
        }
        else if (type == AGT_SEA_MONSTER)
        {
            // sea creature attacks carry their own frame counts
            if ((mode % 2) != 0)
            {
                if (outFrameCount != nullptr)
                {
                    *outFrameCount = 20;
                }
                return 6;
            }
            if (outFrameCount != nullptr)
            {
                *outFrameCount = 15;
            }
            return 5;
        }
        else if (type != AGT_ANIMAL)
        {
            if (obj->IsMounted())
            {
                if (action > 0)
                {
                    if (action == 1)
                    {
                        return 27;
                    }
                    if (action == 2)
                    {
                        return 28;
                    }
                    return 26;
                }
                return 29;
            }

            switch (action)
            {
                case 1:
                    return 18;
                case 2:
                    return 19;
                case 6:
                    return 12;
                case 7:
                    return 13;
                case 8:
                    return 14;
                case 3:
                    return 11;
                case 4:
                    return 9;
                case 5:
                    return 10;
                default:
                    return 31;
            }
        }

        if (ia.Flags & AF_USE_2_IF_HITTED_WHILE_RUNNING)
        {
            return 2;
        }

        if ((mode % 2) != 0)
        {
            return 6;
        }
        return 5;
    }
    return 0;
}

uint8_t
CAnimationManager::GetObjectNewAnimationType_1_2(CGameCharacter *obj, uint16_t action, uint8_t mode)
{
    const IndexAnimation &ia = g_Index.m_Anim[obj->Graphic];
    // bodies absent from mobtypes classify as human (the client's absent
    // entry default), not monster
    ANIMATION_GROUPS_TYPE type = AGT_HUMAN;
    if (ia.Flags & AF_FOUND)
    {
        type = ia.Type;
    }

    if (type != AGT_MONSTER)
    {
        if (type <= AGT_ANIMAL || obj->IsMounted())
        {
            return 0xff;
        }
        return 30;
    }
    if ((mode % 2) != 0)
    {
        return 15;
    }
    return 16;
}

uint8_t
CAnimationManager::GetObjectNewAnimationType_3(CGameCharacter *obj, uint16_t action, uint8_t mode)
{
    const IndexAnimation &ia = g_Index.m_Anim[obj->Graphic];
    // bodies absent from mobtypes classify as human (the client's absent
    // entry default), not monster
    ANIMATION_GROUPS_TYPE type = AGT_HUMAN;
    if (ia.Flags & AF_FOUND)
    {
        type = ia.Type;
    }

    if (type != AGT_MONSTER)
    {
        if (type == AGT_SEA_MONSTER)
        {
            return 8;
        }
        if (type == AGT_ANIMAL)
        {
            if ((mode % 2) != 0)
            {
                return 8;
            }
            return 12;
        }

        if ((mode % 2) != 0)
        {
            return 21;
        }
        return 22;
    }
    if ((mode % 2) != 0)
    {
        return 2;
    }
    return 3;
}

uint8_t
CAnimationManager::GetObjectNewAnimationType_4(CGameCharacter *obj, uint16_t action, uint8_t mode)
{
    const IndexAnimation &ia = g_Index.m_Anim[obj->Graphic];
    // bodies absent from mobtypes classify as human (the client's absent
    // entry default), not monster
    ANIMATION_GROUPS_TYPE type = AGT_HUMAN;
    if (ia.Flags & AF_FOUND)
    {
        type = ia.Type;
    }

    if (type != AGT_MONSTER)
    {
        if (type > AGT_ANIMAL)
        {
            if (obj->IsMounted())
            {
                return 0xff;
            }
            return 20;
        }
        return 7;
    }
    return 10;
}

uint8_t
CAnimationManager::GetObjectNewAnimationType_5(CGameCharacter *obj, uint16_t action, uint8_t mode)
{
    const IndexAnimation &ia = g_Index.m_Anim[obj->Graphic];
    // bodies absent from mobtypes classify as human (the client's absent
    // entry default), not monster
    ANIMATION_GROUPS_TYPE type = AGT_HUMAN;
    if (ia.Flags & AF_FOUND)
    {
        type = ia.Type;
    }

    if (type <= AGT_SEA_MONSTER)
    {
        if ((mode % 2) != 0)
        {
            return 18;
        }
        return 17;
    }

    if (type != AGT_ANIMAL)
    {
        if (obj->IsMounted())
        {
            return 0xff;
        }

        if ((mode % 2) != 0)
        {
            return 6;
        }
        return 5;
    }

    switch (mode % 3)
    {
        case 1:
            return 10;
        case 2:
            return 3;
        default:
            break;
    }
    return 9;
}

uint8_t CAnimationManager::GetObjectNewAnimationType_6_14(
    CGameCharacter *obj, uint16_t action, uint8_t mode)
{
    const IndexAnimation &ia = g_Index.m_Anim[obj->Graphic];
    // bodies absent from mobtypes classify as human (the client's absent
    // entry default), not monster
    ANIMATION_GROUPS_TYPE type = AGT_HUMAN;
    if (ia.Flags & AF_FOUND)
    {
        type = ia.Type;
    }

    if (type != AGT_MONSTER)
    {
        if (type != AGT_SEA_MONSTER)
        {
            if (type == AGT_ANIMAL)
            {
                return 3;
            }

            if (obj->IsMounted())
            {
                return 0xff;
            }
            return 34;
        }
        return 5;
    }
    return 11;
}

uint8_t
CAnimationManager::GetObjectNewAnimationType_7(CGameCharacter *obj, uint16_t action, uint8_t mode)
{
    // only human/equipment bodies emote on this action, and only unmounted;
    // bodies with no mobtypes entry are treated as human (the client defaults
    // absent entries to the human group table)
    const IndexAnimation &ia = g_Index.m_Anim[obj->Graphic];
    if ((ia.Flags & AF_FOUND) && ia.Type != AGT_HUMAN && ia.Type != AGT_EQUIPMENT)
    {
        return 0xff;
    }
    if (obj->IsMounted())
    {
        return 0xff;
    }

    if (action > 0)
    {
        if (action == 1)
        {
            return 33;
        }
    }
    else
    {
        return 32;
    }
    return 0;
}

uint8_t
CAnimationManager::GetObjectNewAnimationType_8(CGameCharacter *obj, uint16_t action, uint8_t mode)
{
    const IndexAnimation &ia = g_Index.m_Anim[obj->Graphic];
    // bodies absent from mobtypes classify as human (the client's absent
    // entry default), not monster
    ANIMATION_GROUPS_TYPE type = AGT_HUMAN;
    if (ia.Flags & AF_FOUND)
    {
        type = ia.Type;
    }

    if (type != AGT_MONSTER)
    {
        if (type != AGT_SEA_MONSTER)
        {
            if (type == AGT_ANIMAL)
            {
                return 9;
            }

            if (obj->IsMounted())
            {
                return 0xff;
            }
            return 33;
        }
        return 3;
    }
    return 11;
}

uint8_t CAnimationManager::GetObjectNewAnimationType_9_10(
    CGameCharacter *obj, uint16_t action, uint8_t mode)
{
    const IndexAnimation &ia = g_Index.m_Anim[obj->Graphic];
    // bodies absent from mobtypes classify as human (the client's absent
    // entry default), not monster
    ANIMATION_GROUPS_TYPE type = AGT_HUMAN;
    if (ia.Flags & AF_FOUND)
    {
        type = ia.Type;
    }

    // the gargoyle fly-over group is played only for monster-table bodies
    // when the gargoyle fly client feature is enabled (the StygianAbyss
    // feature bit of the locked-features packet)
    if (type == AGT_MONSTER && (g_LockedClientFeatures & LFF_SA) != 0)
    {
        return 20;
    }
    return 0xff;
}

uint8_t
CAnimationManager::GetObjectNewAnimationType_11(CGameCharacter *obj, uint16_t action, uint8_t mode)
{
    const IndexAnimation &ia = g_Index.m_Anim[obj->Graphic];
    // bodies absent from mobtypes classify as human (the client's absent
    // entry default), not monster
    ANIMATION_GROUPS_TYPE type = AGT_HUMAN;
    if (ia.Flags & AF_FOUND)
    {
        type = ia.Type;
    }

    if (type != AGT_MONSTER)
    {
        if (type >= AGT_ANIMAL)
        {
            if (obj->IsMounted())
            {
                return 0xff;
            }

            switch (action)
            {
                case 1:
                case 2:
                    return 17;
                default:
                    break;
            }
            return 16;
        }
        return 5;
    }
    return 12;
}

uint8_t CAnimationManager::GetObjectNewAnimation(
    CGameCharacter *obj, uint16_t type, uint16_t action, uint8_t mode, uint16_t *outFrameCount)
{
    assert(obj->Graphic < MAX_ANIMATIONS_DATA_INDEX_COUNT);
    switch (type)
    {
        case 0:
            return GetObjectNewAnimationType_0(obj, action, mode, outFrameCount);
        case 1:
        case 2:
            return GetObjectNewAnimationType_1_2(obj, action, mode);
        case 3:
            return GetObjectNewAnimationType_3(obj, action, mode);
        case 4:
            return GetObjectNewAnimationType_4(obj, action, mode);
        case 5:
            return GetObjectNewAnimationType_5(obj, action, mode);
        case 6:
        case 14:
            return GetObjectNewAnimationType_6_14(obj, action, mode);
        case 7:
            return GetObjectNewAnimationType_7(obj, action, mode);
        case 8:
            return GetObjectNewAnimationType_8(obj, action, mode);
        case 9:
        case 10:
            return GetObjectNewAnimationType_9_10(obj, action, mode);
        case 11:
            return GetObjectNewAnimationType_11(obj, action, mode);
        default:
            break;
    }
    return 0;
}

static void LABEL_222(ANIMATION_FLAGS flags, uint16_t &v13)
{
    if (flags & AF_CALCULATE_OFFSET_LOW_GROUP_EXTENDED)
    {
        switch (v13)
        {
            case 0:
                v13 = 0;
                goto LABEL_243;
            case 1:
                v13 = 19;
                goto LABEL_243;
            case 5:
            case 6:
                if (flags & AF_IDLE_AT_8_FRAME)
                    v13 = 4;
                else
                    v13 = uint16_t(6 - (RandomInt(2) & 1));
                goto LABEL_243;
            case 8:
                v13 = 2;
                goto LABEL_243;
            case 9:
                v13 = 17;
                goto LABEL_243;
            case 10:
                v13 = 18;
                if (flags & AF_IDLE_AT_8_FRAME)
                    v13--;
                goto LABEL_243;
            case 12:
                v13 = 3;
                goto LABEL_243;
            default:
                break;
        }
        // LABEL_241
        v13 = 1;
    }
    else
    {
        if (flags & AF_CALCULATE_OFFSET_BY_LOW_GROUP)
        {
            switch (v13)
            {
                case 0:
                    // LABEL_232
                    v13 = 0;
                    break;
                case 2:
                    v13 = 8;
                    break;
                case 3:
                    v13 = 12;
                    break;
                case 4:
                case 6:
                case 7:
                case 8:
                case 9:
                case 12:
                case 13:
                case 14:
                    v13 = 5;
                    break;
                case 5:
                    v13 = 6;
                    break;
                case 10:
                case 21:
                    v13 = 7;
                    break;
                case 11:
                    //LABEL_238:
                    v13 = 3;
                    break;
                case 17:
                    v13 = 9;
                    break;
                case 18:
                    v13 = 10;
                    break;
                case 19:
                    v13 = 1;
                    break;
                default:
                    //LABEL_242:
                    v13 = 2;
                    break;
            }
        }
    }

LABEL_243:
    v13 = uint16_t(v13 & 0x7F);
    if (v13 > 34)
        v13 = 0;
    //return uint8_t(v13);
}

static void LABEL_190(ANIMATION_FLAGS flags, uint16_t &v13)
{
    if (flags & AF_UNKNOWN_80 && v13 == 4)
    {
        v13 = 5;
    }

    if (flags & AF_UNKNOWN_200)
    {
        if (v13 - 7 > 9)
        {
            if (v13 == 19)
            {
                //LABEL_196
                v13 = 0;
            }
            else if (v13 > 19)
            {
                v13 = 1;
            }
            LABEL_222(flags, v13);
            return;
        }
    }
    else
    {
        if (flags & AF_UNKNOWN_100)
        {
            switch (v13)
            {
                case 10:
                case 15:
                case 16:
                    v13 = 1;
                    LABEL_222(flags, v13);
                    return;
                case 11:
                    v13 = 17;
                    LABEL_222(flags, v13);
                    return;
                default:
                    break;
            }
            LABEL_222(flags, v13);
            return;
        }

        if (flags & AF_UNKNOWN_1)
        {
            if (v13 == 21)
            {
                v13 = 10;
            }
            LABEL_222(flags, v13);
            return;
        }

        if (flags & AF_CALCULATE_OFFSET_BY_PEOPLE_GROUP)
        {
            //LABEL_222:
            LABEL_222(flags, v13);
            return;
        }

        switch (v13)
        {
            case 0:
                v13 = 0;
                break;
            case 2:
                v13 = 21;
                LABEL_222(flags, v13);
                return;
            case 3:
                v13 = 22;
                LABEL_222(flags, v13);
                return;
            case 4:
            case 9:
                v13 = 9;
                LABEL_222(flags, v13);
                return;
            case 5:
                v13 = 11;
                LABEL_222(flags, v13);
                return;
            case 6:
                v13 = 13;
                LABEL_222(flags, v13);
                return;
            case 7:
                v13 = 18;
                LABEL_222(flags, v13);
                return;
            case 8:
                v13 = 19;
                LABEL_222(flags, v13);
                return;
            case 10:
            case 21:
                v13 = 20;
                LABEL_222(flags, v13);
                return;
            case 11:
                v13 = 3;
                LABEL_222(flags, v13);
                return;
            case 12:
            case 14:
                v13 = 16;
                LABEL_222(flags, v13);
                return;
            case 13:
                //LABEL_202:
                v13 = 17;
                LABEL_222(flags, v13);
                return;
            case 15:
            case 16:
                v13 = 30;
                LABEL_222(flags, v13);
                return;
            case 17:
                v13 = 5;
                LABEL_222(flags, v13);
                return;
            case 18:
                v13 = 6;
                LABEL_222(flags, v13);
                return;
            case 19:
                //LABEL_201:
                v13 = 1;
                LABEL_222(flags, v13);
                return;
            default:
                break;
        }
    }
    v13 = 4;
    LABEL_222(flags, v13);
}

uint8_t CAnimationManager::CorrectAnimationGroupServer(
    ANIMATION_GROUPS_TYPE type,
    ANIMATION_GROUPS_TYPE originalType,
    ANIMATION_FLAGS flags,
    uint16_t v13) const
{
    if (v13 == 12)
    {
        if (!(type == AGT_HUMAN || type == AGT_EQUIPMENT || flags & AF_UNKNOWN_1000))
        {
            if (type != AGT_MONSTER)
            {
                if (type == AGT_HUMAN || type == AGT_EQUIPMENT)
                {
                    v13 = 16;
                }
                else
                    v13 = 5;
            }
            else
                v13 = 4;
        }
    }

    if (type != AGT_MONSTER)
    {
        if (type != AGT_SEA_MONSTER)
        {
            if (type == AGT_ANIMAL)
            {
                if (IsReplacedObjectAnimation(0, v13))
                {
                    originalType = AGT_UNKNOWN;
                }
                if (v13 > 12)
                {
                    v13 = 0; // 2
                }
            }
            else
            {
                if (IsReplacedObjectAnimation(1, v13))
                {
                    // LABEL_190:
                    LABEL_190(flags, v13);
                    return uint8_t(v13);
                }
            }
        }
        else
        {
            if (IsReplacedObjectAnimation(3, v13))
            {
                originalType = AGT_UNKNOWN;
            }
            if (v13 > 8)
            {
                v13 = 2;
            }
        }
    }
    else
    {
        if (IsReplacedObjectAnimation(2, v13))
        {
            originalType = AGT_UNKNOWN;
        }
        if (v13 > 21)
        {
            v13 = 1;
        }
    }

    if (originalType == AGT_UNKNOWN)
    {
        LABEL_190(flags, v13);
        return uint8_t(v13);
    }

    if (originalType != 0)
    {
        if (originalType == AGT_ANIMAL && type == AGT_MONSTER)
        {
            switch (v13)
            {
                case 0:
                    v13 = 0;
                    LABEL_190(flags, v13);
                    return uint8_t(v13);
                case 1:
                    v13 = 19;
                    LABEL_190(flags, v13);
                    return uint8_t(v13);
                case 3:
                    v13 = 11;
                    LABEL_190(flags, v13);
                    return uint8_t(v13);
                case 5:
                    v13 = 4;
                    LABEL_190(flags, v13);
                    return uint8_t(v13);
                case 6:
                    v13 = 5;
                    LABEL_190(flags, v13);
                    return uint8_t(v13);
                case 7:
                case 11:
                    v13 = 10;
                    LABEL_190(flags, v13);
                    return uint8_t(v13);
                case 8:
                    v13 = 2;
                    LABEL_190(flags, v13);
                    return uint8_t(v13);
                case 9:
                    v13 = 17;
                    LABEL_190(flags, v13);
                    return uint8_t(v13);
                case 10:
                    v13 = 18;
                    LABEL_190(flags, v13);
                    return uint8_t(v13);
                case 12:
                    v13 = 3;
                    LABEL_190(flags, v13);
                    return uint8_t(v13);
                default:
                    break;
            }
            // LABEL_187
            v13 = 1;
        }
        LABEL_190(flags, v13);
        return uint8_t(v13);
    }

    switch (type)
    {
        case AGT_HUMAN:
        {
            switch (v13)
            {
                case 0:
                    v13 = 0;
                    goto LABEL_189;
                case 2:
                    v13 = 21;
                    goto LABEL_189;
                case 3:
                    v13 = 22;
                    goto LABEL_189;
                case 4:
                case 9:
                    v13 = 9;
                    goto LABEL_189;
                case 5:
                    //LABEL_163:
                    v13 = 11;
                    goto LABEL_189;
                case 6:
                    v13 = 13;
                    goto LABEL_189;
                case 7:
                    //LABEL_165:
                    v13 = 18;
                    goto LABEL_189;
                case 8:
                    //LABEL_172:
                    v13 = 19;
                    goto LABEL_189;
                case 10:
                case 21:
                    v13 = 20;
                    goto LABEL_189;
                case 12:
                case 14:
                    v13 = 16;
                    goto LABEL_189;
                case 13:
                    //LABEL_164:
                    v13 = 17;
                    goto LABEL_189;
                case 15:
                case 16:
                    v13 = 30;
                    goto LABEL_189;
                case 17:
                    v13 = 5;
                    LABEL_190(flags, v13);
                    return uint8_t(v13);
                case 18:
                    v13 = 6;
                    LABEL_190(flags, v13);
                    return uint8_t(v13);
                case 19:
                    v13 = 1;
                    LABEL_190(flags, v13);
                    return uint8_t(v13);
                default:
                    break;
            }
            //LABEL_161:
            v13 = 4;
            goto LABEL_189;
        }
        case AGT_ANIMAL:
        {
            switch (v13)
            {
                case 0:
                    v13 = 0;
                    goto LABEL_189;
                case 2:
                    v13 = 8;
                    LABEL_190(flags, v13);
                    return uint8_t(v13);
                case 3:
                    v13 = 12;
                    goto LABEL_189;
                case 4:
                case 6:
                case 7:
                case 8:
                case 9:
                case 12:
                case 13:
                case 14:
                    v13 = 5;
                    LABEL_190(flags, v13);
                    return uint8_t(v13);
                case 5:
                    v13 = 6;
                    LABEL_190(flags, v13);
                    return uint8_t(v13);
                case 10:
                case 21:
                    v13 = 7;
                    LABEL_190(flags, v13);
                    return uint8_t(v13);
                case 11:
                    v13 = 3;
                    LABEL_190(flags, v13);
                    return uint8_t(v13);
                case 17:
                    //LABEL_170:
                    v13 = 9;
                    goto LABEL_189;
                case 18:
                    //LABEL_162:
                    v13 = 10;
                    goto LABEL_189;
                case 19:
                    v13 = 1;
                    LABEL_190(flags, v13);
                    return uint8_t(v13);
                default:
                    break;
            }
            v13 = 2;
            LABEL_190(flags, v13);
            return uint8_t(v13);
        }
        case AGT_SEA_MONSTER:
        {
            switch (v13)
            {
                case 0:
                    //LABEL_182:
                    v13 = 0;
                    goto LABEL_189;
                case 2:
                case 3:
                    //LABEL_178:
                    v13 = 8;
                    goto LABEL_189;
                case 4:
                case 6:
                case 7:
                case 8:
                case 9:
                case 12:
                case 13:
                case 14:
                    //LABEL_183:
                    v13 = 5;
                    goto LABEL_189;
                case 5:
                    //LABEL_184:
                    v13 = 6;
                    goto LABEL_189;
                case 10:
                case 21:
                    //LABEL_185:
                    v13 = 7;
                    goto LABEL_189;
                case 17:
                    //LABEL_186:
                    v13 = 3;
                    goto LABEL_189;
                case 18:
                    v13 = 4;
                    goto LABEL_189;
                case 19:
                    LABEL_190(flags, v13);
                    return uint8_t(v13);
                default:
                    break;
            }
            v13 = 2;
            LABEL_190(flags, v13);
            return uint8_t(v13);
        }
        default:
        {
        LABEL_189:
            LABEL_190(flags, v13);
            return uint8_t(v13);
        }
    }
    // LABEL_188
    v13 = 2;
    LABEL_190(flags, v13);
    return uint8_t(v13);
}

// mount layer item graphic -> body graphic (the client's hardcoded table,
// 0x3E90..0x3EE5 with a horse fallback for unknown ids inside the range)
uint16_t MountItemId_ToBodyGraphic(uint16_t itemGraphic)
{
    switch (itemGraphic)
    {
        case 0x3E90: return 0x0114;
        case 0x3E91: return 0x0115;
        case 0x3E92: return 0x011C;
        case 0x3E94: return 0x00F3;
        case 0x3E95: return 0x00A9;
        case 0x3E97: return 0x00C3;
        case 0x3E98: return 0x00C2;
        case 0x3E9A: return 0x00C1;
        case 0x3E9B: // both map to the same body in the client
        case 0x3E9D: return 0x00C0;
        case 0x3E9C: return 0x00BF;
        case 0x3E9E: return 0x00BE;
        case 0x3EA0: return 0x00E2;
        case 0x3EA1: return 0x00E4;
        case 0x3EA2: return 0x00CC;
        case 0x3EA3: return 0x00D2;
        case 0x3EA4: return 0x00DA;
        case 0x3EA5: return 0x00DB;
        case 0x3EA6: return 0x00DC;
        case 0x3EA7: return 0x0074;
        case 0x3EA8: return 0x0075;
        case 0x3EA9: return 0x0072;
        case 0x3EAA: return 0x0073;
        case 0x3EAB: return 0x00AA;
        case 0x3EAC: return 0x00AB;
        case 0x3EAD: return 0x0084;
        case 0x3EAF: return 0x0078;
        case 0x3EB0: return 0x0079;
        case 0x3EB1: return 0x0077;
        case 0x3EB2: return 0x0076;
        case 0x3EB3: return 0x0090;
        case 0x3EB4: return 0x007A;
        case 0x3EB5: return 0x00B1;
        case 0x3EB6: return 0x00B2;
        case 0x3EB7: return 0x00B3;
        case 0x3EB8: return 0x00BC;
        case 0x3EBA: return 0x00BB;
        case 0x3EBB: return 0x0319;
        case 0x3EBC: return 0x0317;
        case 0x3EBD: return 0x031A;
        case 0x3EBE: return 0x031F;
        case 0x3EC5: return 0x00D5;
        case 0x3EC6: return 0x01B0;
        case 0x3EC7: return 0x04E6;
        case 0x3EC8: return 0x04E7;
        case 0x3EC9: return 0x042D;
        case 0x3ECA: return 0x0579;
        case 0x3ECB: return 0x057F;
        case 0x3ECC: return 0x0582;
        case 0x3ECD: return 0x0580;
        case 0x3ECE: return 0x059A;
        case 0x3ECF: return 0x05A0;
        case 0x3ED0: return 0x05A1;
        case 0x3ED1: return 0x05E6;
        case 0x3ED2: return 0x05F6;
        case 0x3ED3: return 0x05F7;
        case 0x3ED4: return 0x060A;
        case 0x3ED5: return 0x060B;
        case 0x3ED6: return 0x060C;
        case 0x3ED7: return 0x060D;
        case 0x3ED8: return 0x060F;
        case 0x3ED9: return 0x0610;
        case 0x3EDA: return 0x0590; // out of numeric order in the client too
        case 0x3EDB: return 0x0611;
        case 0x3EDC: return 0x0666;
        case 0x3EDD: return 0x0581;
        case 0x3EDE: return 0x0673;
        case 0x3EDF: return 0x0674;
        case 0x3EE0: return 0x0675;
        case 0x3EE1: return 0x0678;
        case 0x3EE2: return 0x0679;
        case 0x3EE4: return 0x06C1;
        case 0x3EE5: return 0x06CA; // 7.0.117.33
        default:
            break;
    }
    if (IN_RANGE(itemGraphic, 0x3E90, 0x3EE5))
    {
        return 0xC8; // horse
    }
    return itemGraphic; // custom mounts: the raw item graphic stays
}

// membership set of the client's mount body validity test: the table bodies
// plus two contiguous ranges and the plain horse
bool MountBodyGraphic_IsValid(uint16_t bodyGraphic)
{
    if (bodyGraphic == 0xC8 || IN_RANGE(bodyGraphic, 0x031A, 0x042C) ||
        IN_RANGE(bodyGraphic, 0x04E7, 0x0578))
    {
        return true;
    }
    switch (bodyGraphic)
    {
        case 0x072:
        case 0x073:
        case 0x074:
        case 0x075:
        case 0x076:
        case 0x077:
        case 0x078:
        case 0x079:
        case 0x07A:
        case 0x084:
        case 0x090:
        case 0x0A9:
        case 0x0AA:
        case 0x0AB:
        case 0x0B1:
        case 0x0B2:
        case 0x0B3:
        case 0x0BB:
        case 0x0BC:
        case 0x0BE:
        case 0x0BF:
        case 0x0C0:
        case 0x0C1:
        case 0x0C2:
        case 0x0C3:
        case 0x0CC:
        case 0x0D2:
        case 0x0D5:
        case 0x0DA:
        case 0x0DB:
        case 0x0DC:
        case 0x0E2:
        case 0x0E4:
        case 0x0F3:
        case 0x114:
        case 0x115:
        case 0x11C:
        case 0x1B0:
        case 0x317:
        case 0x319:
        case 0x42D:
        case 0x4E6:
        case 0x579:
        case 0x57F:
        case 0x580:
        case 0x581:
        case 0x582:
        case 0x590:
        case 0x59A:
        case 0x5A0:
        case 0x5A1:
        case 0x5E6:
        case 0x5F6:
        case 0x5F7:
        case 0x60A:
        case 0x60B:
        case 0x60C:
        case 0x60D:
        case 0x60F:
        case 0x610:
        case 0x611:
        case 0x666:
        case 0x673:
        case 0x674:
        case 0x675:
        case 0x678:
        case 0x679:
        case 0x6C1:
            return true;
        default:
            return false;
    }
}
