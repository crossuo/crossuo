// SPDX-License-Identifier: AGPL-3.0-or-later
// SPDX-FileCopyrightText: 2020 Danny Angelo Carminati Grein

#include "uodata.h"
#include "mappedfile.h"
#include "mulstruct.h"
#include "text_parser.h"
#include "revision.h" // CLIENT_APPNAME
#include "client_info.h" // client_version (version auto-detect by data folder)
#include "vfs.h"

#include <stdarg.h>
#include <thread>
#include <mutex>
#include <condition_variable>
#include <map>
#include <vector>
#include <array>
#include <algorithm>
#include <inttypes.h>
#include <unordered_set>

#include <external/zlib_amalg.h>
#include <external/cbase64.h>
#include <external/lookup3.h>

#include <common/utils.h>
#include <common/fs.h>
#include <common/checksum.h>

// FIXME: Animation data: group and direction are protected and can be refactored
#define ANIMATION_DEBUG 0
#define ANIMATION_DUMP 0

// clang-format off
#if ANIMATION_DEBUG
#define ANIMATION_ID 10
#define DBG_ANIM(...) if (ANIMATION_ID != 0) DEBUG(Data, __VA_ARGS__);
#define DBG_ANIM_ID(id, ...) if (id == ANIMATION_ID) DEBUG(Data, __VA_ARGS__);
#define DBG_ANIM_DECLARE(x) x;
#define DBG_ANIM_BLOCK(x) if (ANIMATION_ID != 0) { x; }
#define DBG_ANIM_ID_BLOCK(id, x) if (id == ANIMATION_ID) { x; }
#else // #if ANIMATION_DEBUG
#define DBG_ANIM(...)
#define DBG_ANIM_ID(...)
#define DBG_ANIM_DECLARE(...)
#define DBG_ANIM_BLOCK(...)
#define DBG_ANIM_ID_BLOCK(...)
#endif // #else // #if ANIMATION_DEBUG
// clang-format on

#define PALETTE_SIZE (sizeof(uint16_t) * 256)

enum
{
    PatchMap0 = 0x00,
    PatchStaIdx0 = 0x01,
    PatchStatics0 = 0x02,
    PatchArtiIdx = 0x03,
    PatchArt = 0x04,
    PatchAnimIdx = 0x05,
    PatchAnim = 0x06,
    PatchSoundIdx = 0x07,
    PatchSound = 0x08,
    PatchTexIdx = 0x09,
    PatchTexMaps = 0x0A,
    PatchGumpIdx = 0x0B,
    PatchGumpArt = 0x0C,
    PatchMultiIdx = 0x0D,
    PatchMulti = 0x0E,
    PatchSkillsIdx = 0x0F,
    PatchSkills = 0x10,
    PatchTileData = 0x1E,
    PatchAnimData = 0x1F,
    PatchHues = 0x20,
};

astr_t g_dumpUopFile;
UOData g_Data;
Index g_Index;
CFileManager g_FileManager;

fs_path g_UOPath;
fs_path g_ExePath;

MapSize g_MapSize[MAX_MAPS_COUNT] = {
    // Felucca      Trammel         Ilshenar        Malas           Tokuno          TerMur
    { 7168, 4096 }, { 7168, 4096 }, { 2304, 1600 }, { 2560, 2048 }, { 1448, 1448 }, { 1280, 4096 },
};
MapSize g_MapBlockSize[MAX_MAPS_COUNT];

static uint32_t s_ClientVersion = 0;
static bool s_UseVerdata = false;

void uo_data_init(const char *path, uint32_t client_version, bool use_verdata)
{
    g_UOPath = fs_path_from(path);
    s_ClientVersion = client_version;
    s_UseVerdata = use_verdata;
}

uint32_t uo_data_client_version()
{
    return s_ClientVersion;
}

uint32_t uo_data_detect_client_version(const char *dataPath)
{
    // the data folder's client.exe carries the version signature (the client
    // does the same auto-detect at boot); anything else falls back to the
    // modern default the loaders expect
    if (dataPath != nullptr && dataPath[0] != '\0')
    {
        const fs_path exe = fs_path_join(fs_path_from(dataPath), "client.exe");
        client_info info;
        if (client_version(fs_path_ascii(exe), info) != 0 && info.version != 0)
        {
            char str[32] = {};
            client_version_string(info.version, str, sizeof(str));
            Info(Data, "detected client version %s in %s", str, dataPath);
            return info.version;
        }
    }
    return CV_UNKNOWN;
}

void uo_index_prepare_reload()
{
    // standalone data-set switching (the asset viewer app): every mapping and
    // decoded table of the previous install is released so a fresh
    // CFileManager::Load() starts from the same empty state the client boots
    // with
    Info(Data, "releasing the loaded data set for a reload");

    // g_Index is ~24 MB of tables, so it is reset in place: assigning a value
    // initialized Index{} would materialise that whole struct as a stack
    // temporary and overflow the stack
    for (auto &it : g_Index.m_Animations)
    {
        AnimationDirFrames *dir = it.second;
        if (dir != nullptr)
        {
            delete[] dir->Frames;
            delete dir;
        }
    }
    g_Index.m_Animations.clear();
    g_Index.m_AnimationGroupFile.clear();

    for (int i = 0; i < MAX_LAND_DATA_INDEX_COUNT; i++)
        g_Index.m_Land[i] = {};
    for (int i = 0; i < MAX_STATIC_DATA_INDEX_COUNT; i++)
        g_Index.m_Static[i] = {};
    for (int i = 0; i < MAX_GUMP_DATA_INDEX_COUNT; i++)
        g_Index.m_Gump[i] = {};
    for (int i = 0; i < MAX_LAND_TEXTURES_DATA_INDEX_COUNT; i++)
        g_Index.m_Texture[i] = {};
    for (int i = 0; i < MAX_SOUND_DATA_INDEX_COUNT; i++)
        g_Index.m_Sound[i] = {};
    for (int i = 0; i < MAX_MUSIC_DATA_INDEX_COUNT; i++)
        g_Index.m_MP3[i] = {};
    for (int i = 0; i < MAX_MULTI_DATA_INDEX_COUNT; i++)
        g_Index.m_Multi[i] = {};
    for (int i = 0; i < MAX_LIGHTS_DATA_INDEX_COUNT; i++)
        g_Index.m_Light[i] = {};
    for (int i = 0; i < MAX_ANIMATIONS_DATA_INDEX_COUNT; i++)
        g_Index.m_Anim[i] = {};
    g_Index.m_MultiIndexCount = 0;

    g_Data.m_Land.clear();
    g_Data.m_Static.clear();
    g_Data.m_StumpTiles.clear();
    g_Data.m_CaveTiles.clear();
    g_Data.m_Anim.clear();
}

static fs_path file_path(const fs_path &path, const char *str, va_list arg)
{
    char out[FS_MAX_PATH] = { 0 };
    vsnprintf(out, sizeof(out) - 1, str, arg);
    return fs_insensitive(fs_path_join(path, out));
}

// To use with any data generated by the client itself
// eg. .xuo files, .cfg files.
fs_path FilePath(const char *str, ...)
{
    va_list arg;
    va_start(arg, str);
    fs_path res = file_path(fs_path_join(fs_path_appdata(), CLIENT_APPNAME), str, arg);
    va_end(arg);
    return res;
}

// Only for ephemeral data that needs to be easily accessible to the user
// eg. screenshots, log files, plugins?
fs_path ExeFilePath(const char *str, ...)
{
    va_list arg;
    va_start(arg, str);
    fs_path res = file_path(g_ExePath, str, arg);
    va_end(arg);
    return res;
}

fs_path UOFilePath(const char *str, ...)
{
    va_list arg;
    va_start(arg, str);
    fs_path res = file_path(g_UOPath, str, arg);
    va_end(arg);
    return res;
}

void uo_animation_dump(const char *file)
{
#if ANIMATION_DUMP
    auto fp = fs_open(fs_path_from(file), FS_WRITE);
    fprintf(
        fp,
        "anim,group,dir,framecount,file,uop,verdata,address,size,patched,base_address,base_size,patched_address,patched_size\n");
    for (int a = 0; a < MAX_ANIMATIONS_DATA_INDEX_COUNT; a++)
    {
        const auto &data = g_Index.m_Anim[a];
        for (int g = 0; g < MAX_ANIMATION_GROUPS_COUNT; g++)
        {
            const auto &group = data.Groups[g];
            for (int d = 0; d < MAX_MOBILE_DIRECTIONS; d++)
            {
                const auto &dir = group.Direction[d];
                const auto patched = dir.Address == dir.PatchedAddress;
                fprintf(
                    fp,
                    "0x%04X,%d,%d,%d,%d,%d,%d,0x%016" PRIx64 ",%u,%d,0x%016" PRIx64
                    ",%u,0x%016" PRIx64 ",%u\n",
                    a,
                    g,
                    d,
                    dir.FrameCount,
                    dir.FileIndex,
                    dir.IsUOP,
                    dir.IsVerdata,
                    (uint64_t)dir.Address,
                    dir.Size,
                    patched,
                    (uint64_t)dir.BaseAddress,
                    dir.BaseSize,
                    (uint64_t)dir.PatchedAddress,
                    dir.PatchedSize);
            }
        }
    }
    fs_close(fp);
#endif // ANIMATION_DUMP
}

void CIndexObject::ReadIndexFile(size_t address, IndexBlock *ptr)
{
    Address = ptr->Position;
    DataSize = ptr->Size;
    if (Address == 0xFFFFFFFF || (DataSize == 0) || DataSize == 0xFFFFFFFF)
    {
        Address = 0;
        DataSize = 0;
    }
    else
    {
        Address = Address + address;
    }
};

void CIndexMulti::ReadIndexFile(size_t address, IndexBlock *block)
{
    CIndexObject::ReadIndexFile(address, block);
    if (s_ClientVersion >= VERSION(7, 0, 9, 0))
    {
        Count = (uint16_t)(DataSize / sizeof(MULTI_BLOCK_NEW));
    }
    else
    {
        Count = (uint16_t)(DataSize / sizeof(MULTI_BLOCK));
    }
};

void CIndexLight::ReadIndexFile(size_t address, IndexBlock *block)
{
    CIndexObject::ReadIndexFile(address, block);
    Width = block->LightData.Width;
    Height = block->LightData.Height;
};

void CIndexGump::ReadIndexFile(size_t address, IndexBlock *block)
{
    CIndexObject::ReadIndexFile(address, block);
    Width = block->LightData.Width;
    Height = block->LightData.Height;
};

void CUopMappedFile::AddAsset(const UopFileEntry *item)
{
    m_NameHashes.push_back(item->Hash);
    m_FileOffsets.push_back(item->Offset);
    m_MapByHash[item->Hash] = item;
    m_MapByOffset[item->Offset] = item;
}

bool CUopMappedFile::HasAsset(uint64_t hash) const
{
    return m_MapByHash.find(hash) != m_MapByHash.end();
}

const UopFileEntry *CUopMappedFile::GetAsset(uint64_t hash) const
{
    auto found = m_MapByHash.find(hash);
    if (found != m_MapByHash.end())
    {
        return found->second;
    }

    return nullptr;
}

const UopFileEntry *CUopMappedFile::GetAsset(const char *filename) const
{
    const uint64_t nameHash = uo_jenkins_hash(filename);
    return GetAsset(nameHash);
}

size_t CUopMappedFile::FileCount() const
{
    return m_MapByHash.size();
}

// ---------------------------------------------------------------------------
// Burrows-Wheeler based decoder for MYP entries compressed with Flags == 3:
// the zlib stream inflates to a BWT/MTF coded stream that decodes again into
// the payload. This is the layout the current official distribution uses for
// gumpartLegacyMUL.uop.
// ---------------------------------------------------------------------------
bool bwt_decompress(const std::vector<uint8_t> &coded, std::vector<uint8_t> &out)
{
    if (coded.size() < 6)
    {
        return false;
    }

    // a 16-bit move-to-front table; the reference builds the ascending
    // 16-bit sequence and sorts it, which is exactly the identity
    std::vector<uint16_t> table(256 * 256);
    for (size_t ti = 0; ti < table.size(); ti++)
    {
        table[ti] = uint16_t(ti);
    }

    std::vector<uint8_t> list(coded.size() - 4, 0);
    uint8_t first = coded[4];
    size_t li = 0;
    for (size_t pos = 5; pos < coded.size() && li < list.size(); pos++, li++)
    {
        const uint8_t currentValue = first;
        const uint16_t value = table[currentValue];
        if (currentValue > 0)
        {
            for (int cv = currentValue; cv > 0; cv--)
            {
                table[size_t(cv)] = table[size_t(cv) - 1];
            }
        }
        table[0] = value;
        list[li] = uint8_t(value);
        first = coded[pos];
    }

    // the coded stream carries a 1KB frequency header followed by the two
    // coded streams, laid out exactly as ClassicUO reads it
    if (list.size() < 2048)
    {
        return false;
    }

    int partialInput[256 * 3] = {};
    memcpy(partialInput, list.data(), 1024);

    int sum = 0;
    for (int i = 0; i < 256; i++)
    {
        sum += partialInput[i];
    }
    if (sum <= 0)
    {
        return false;
    }

    // the coded reads below index list across [1024, sum + 1024): a coded
    // stream always carries the frequency header plus at least sum payload
    // bytes - garbage headers must not walk past the buffer
    if (uint64_t(sum) + 1024 > list.size())
    {
        return false;
    }

    out.assign(size_t(sum), 0);

    int nonZeroCount = 0;
    for (int fi = 0; fi < 256; fi++)
    {
        if (partialInput[fi] != 0)
        {
            nonZeroCount++;
        }
    }

    uint8_t frequency[256] = {};
    {
        int tmp[256];
        memcpy(tmp, partialInput, sizeof(tmp));
        for (int fi = 0; fi < 256; fi++)
        {
            uint32_t bestValue = 0;
            uint8_t bestIndex = 0;
            for (int fj = 0; fj < 256; fj++)
            {
                if (tmp[fj] > bestValue)
                {
                    bestIndex = uint8_t(fj);
                    bestValue = uint32_t(tmp[fj]);
                }
            }
            if (bestValue == 0)
            {
                break;
            }
            frequency[fi] = bestIndex;
            tmp[bestIndex] = 0;
        }
    }

    uint8_t symbolTable[256];
    for (int i = 0; i < 256; i++)
    {
        symbolTable[i] = uint8_t(i);
    }

    int m = 0;
    for (int i = 0; i < nonZeroCount; ++i)
    {
        const uint8_t freq = frequency[i];
        symbolTable[list[size_t(m) + 1024]] = freq;
        partialInput[freq + 256] = m + 1;
        m += partialInput[freq];
        partialInput[freq + 512] = m;
    }

    auto shiftLeft = [&symbolTable](int max)
    {
        for (int i = 0; i < max; ++i)
        {
            symbolTable[i] = symbolTable[i + 1];
        }
    };

    uint8_t val = symbolTable[0];
    int count = 0;
    while (count < sum)
    {
        const int firstVal = partialInput[val + 256];
        out[size_t(count)] = val;
        if (firstVal >= partialInput[val + 512])
        {
            if (nonZeroCount-- > 0)
            {
                shiftLeft(nonZeroCount);
                val = symbolTable[0];
            }
        }
        else
        {
            const uint8_t idx = list[size_t(firstVal) + 1024];
            partialInput[val + 256]++;
            if (idx != 0)
            {
                shiftLeft(idx);
                symbolTable[idx] = val;
                val = symbolTable[0];
            }
        }
        count++;
    }
    return true;
}

// decodes a Flags == 3 entry: plain zlib into the coded stream, then the BWT
// pass. The output length is discovered from the coded stream itself and can
// differ from DecompressedSize (which sizes the zlib stage).
static bool DecompressBlockBwt(const UopFileEntry *block, std::vector<uint8_t> &dst, uint8_t *src)
{
    std::vector<uint8_t> coded(size_t(block->DecompressedSize), 0);
    uLongf dLen = block->DecompressedSize;
    const auto *p = reinterpret_cast<unsigned char const *>(src);
    if (uncompress(coded.data(), &dLen, p, block->CompressedSize) != Z_OK)
    {
        Error(Data, "decompression failed %d (bwt zlib stage)", Z_DATA_ERROR);
        return false;
    }
    coded.resize(dLen);
    if (!bwt_decompress(coded, dst))
    {
        Error(Data, "decompression failed (bwt stage)");
        return false;
    }
    return true;
}

static bool DecompressBlock(const UopFileEntry *block, uint8_t *dst, uint8_t *src)
{
    assert(block);
    uLongf cLen = block->CompressedSize;
    uLongf dLen = block->DecompressedSize;
    if (cLen == 0)
    {
        return false;
    }
    if (block->Flags == 0)
    {
        // stored uncompressed; the client memcpy's the raw bytes (Flags 0 -> memcpy)
        memcpy(dst, src, cLen <= dLen ? cLen : dLen);
        return true;
    }

    auto p = reinterpret_cast<unsigned char const *>(src);
    int z_err = uncompress(dst, &dLen, p, cLen);
    if (z_err != Z_OK)
    {
        Error(Data, "decompression failed %d", z_err);
        return false;
    }
    return true;
}

static bool UopDecompressBlock(const UopFileEntry *block, uint8_t *dst, int fileId)
{
    assert(block);
    assert(fileId >= 0 && fileId <= countof(g_FileManager.m_AnimationFrame));
#if defined(XUO_EMSC)
    // web: punctual fetch of the stored (compressed) block, then decode
    const auto payload =
        vfs_asset_fetch_block_payload(block->Hash, block, false);
    if (payload == nullptr || payload->empty())
    {
        return false;
    }
    return DecompressBlock(block, dst, payload->data());
#else
    uint8_t *src =
        g_FileManager.m_AnimationFrame[fileId].Start + block->Offset + block->MetadataSize;
    return DecompressBlock(block, dst, src);
#endif
}

// vector form for Flags == 3 entries: the BWT output length is discovered
// while decoding and can differ from DecompressedSize
static bool UopDecompressBlockBwt(const UopFileEntry *block, std::vector<uint8_t> &dst, int fileId)
{
    assert(block);
    assert(fileId >= 0 && fileId <= countof(g_FileManager.m_AnimationFrame));
#if defined(XUO_EMSC)
    // web: punctual fetch of the stored (compressed) block, then decode
    const auto payload =
        vfs_asset_fetch_block_payload(block->Hash, block, false);
    if (payload == nullptr || payload->empty())
    {
        return false;
    }
    return DecompressBlockBwt(block, dst, payload->data());
#else
    uint8_t *src =
        g_FileManager.m_AnimationFrame[fileId].Start + block->Offset + block->MetadataSize;
    return DecompressBlockBwt(block, dst, src);
#endif
}

std::vector<uint8_t> CUopMappedFile::GetMeta(const UopFileEntry *block)
{
    assert(block);
#if defined(XUO_EMSC)
    // web: the pack is a table-only skeleton - the block comes from the
    // punctual fetch layer (browser-cached ranged GET), never from Start
    const auto range = vfs_asset_fetch_block_range(block->Hash);
    if (range == nullptr || range->size() < block->MetadataSize)
    {
        return {};
    }
    return std::vector<uint8_t>(range->begin(), range->begin() + block->MetadataSize);
#else
    // streaming: resolve the metadata range before reading it (same pre-resolve
    // as GetRaw/GetData; the trap remains the safety net for raw-pointer reads)
    vfs_ensure_range(Start, size_t(block->Offset), size_t(block->MetadataSize));
    uint8_t *src = Start + block->Offset;
    std::vector<uint8_t> dst;
    dst.assign(src, src + block->MetadataSize);
    return dst;
#endif
}

std::vector<uint8_t> CUopMappedFile::GetRaw(const UopFileEntry *block)
{
    assert(block);
#if defined(XUO_EMSC)
    // web: punctual fetch of the stored (still compressed) payload
    const auto payload = vfs_asset_fetch_block_payload(block->Hash, block, false);
    if (payload == nullptr)
    {
        return {};
    }
    return *payload;
#else
    // streaming: resolve the block's byte range before reading it (no-op
    // when the range is present or streaming is disabled); the trap remains
    // the safety net for raw-pointer reads
    vfs_ensure_range(
        Start, size_t(block->Offset + block->MetadataSize), size_t(block->CompressedSize));
    uint8_t *src = Start + block->Offset + block->MetadataSize;
    std::vector<uint8_t> dst;
    dst.assign(src, src + block->CompressedSize);
    return dst;
#endif
}

std::vector<uint8_t> CUopMappedFile::GetData(const UopFileEntry *block)
{
    assert(block);
#if defined(XUO_EMSC)
    // web: punctual fetch of the stored payload, decompressed per the
    // block's own encoding (0 stored / 1 zlib / 3 BWT) - identical to the
    // native decode below, but the source bytes come from the fetch layer
    const auto payload = vfs_asset_fetch_block_payload(block->Hash, block, false);
    if (payload == nullptr || payload->empty())
    {
        return {};
    }
    uint8_t *src = payload->data();
    if (block->Flags == 3)
    {
        std::vector<uint8_t> dst;
        if (DecompressBlockBwt(block, dst, src))
        {
            return dst;
        }
        dst.clear();
        return dst;
    }
    std::vector<uint8_t> dst(block->DecompressedSize, 0);
    if (DecompressBlock(block, dst.data(), src))
    {
        return dst;
    }
    dst.clear();
    return dst;
#else
    vfs_ensure_range(
        Start, size_t(block->Offset + block->MetadataSize), size_t(block->CompressedSize));
    uint8_t *src = Start + block->Offset + block->MetadataSize;
    if (block->Flags == 3)
    {
        std::vector<uint8_t> dst;
        if (DecompressBlockBwt(block, dst, src))
        {
            return dst;
        }
        dst.clear();
        return dst;
    }
    std::vector<uint8_t> dst(block->DecompressedSize, 0);
    if (DecompressBlock(block, dst.data(), src))
    {
        return dst;
    }
    dst.clear();
    return dst;
#endif
}

// FileIndex -> legacy MUL animation file name, mirroring
// CFileManager's own loads exactly: LoadCommon maps index 0 ("anim.mul") and
// the load loop only loads "anim%i.mul" for i > 1 (anim2-anim10; the product
// has no anim1.mul and the bodyconv pass never routes to FileIndex 1)
static const char *const ANIM_MUL_FILE_NAMES[11] = {
    "anim.mul",  nullptr,     "anim2.mul",  "anim3.mul",  "anim4.mul",  "anim5.mul",
    "anim6.mul", "anim7.mul", "anim8.mul",  "anim9.mul",  "anim10.mul",
};

#if defined(XUO_EMSC)
static const char *anim_mul_file_name(int fileIndex)
{
    return fileIndex >= 0 && fileIndex < int(countof(ANIM_MUL_FILE_NAMES))
               ? ANIM_MUL_FILE_NAMES[fileIndex]
               : nullptr;
}
#endif

bool CFileManager::Load()
{
    DBG_ANIM("Animation debugging tracing enabled");
    if (s_ClientVersion >= CV_7000)
    {
        g_FileManager.UopReadAnimations();
    }

    g_Index.m_Animations.reserve(2 * 1024);
    bool r = false;
    const bool useUop =
        s_ClientVersion >= VERSION(7, 0, 0, 0) && UopLoadFile(m_MainMisc, "MainMisc.uop");
    Info(Data, "load trace: MainMisc useUop=%d", useUop ? 1 : 0);
    if (!useUop)
    {
        Warning(Data, "Load: useUop=false (MainMisc skeleton load failed or old client)");
    }

    if (useUop)
    {
        r = LoadWithUop();
        Info(Data, "load trace: LoadWithUop -> %d", r ? 1 : 0);
    }
    else
    {
        r = LoadWithMul();
        Info(Data, "load trace: LoadWithMul -> %d", r ? 1 : 0);
    }

    const bool common_ok = LoadCommon();
    Info(Data, "load trace: LoadCommon -> %d", common_ok ? 1 : 0);
    r &= common_ok;

    // legacy animation files anim2-anim10: the ANIM_MUL_FILE_NAMES table is
    // the single authority for this file set (index 0 loads in LoadCommon
    // and index 1 is intentionally unused); the web build keys its stream
    // registry by the same names
    static_assert(
        countof(m_AnimMul) == countof(ANIM_MUL_FILE_NAMES) &&
            countof(m_AnimIdx) == countof(ANIM_MUL_FILE_NAMES),
        "animation file arrays and name table disagree");
    for (int i = 1; i < countof(m_AnimMul); i++)
    {
        if (ANIM_MUL_FILE_NAMES[i] == nullptr)
        {
            continue;
        }
        m_AnimIdx[i].Load(UOFilePath("anim%i.idx", i));
        m_AnimMul[i].Load(UOFilePath("%s", ANIM_MUL_FILE_NAMES[i]));
    }

    // map/statics/dif files exist for maps 0-5 only; these arrays are sized
    // for the map count and must not ride the animation file loop
    for (int i = 0; i < countof(m_MapMul); i++)
    {
        if (useUop)
        {
            char uopMapName[64];
            snprintf(uopMapName, sizeof(uopMapName) - 1, "map%dLegacyMUL.uop", i);
            // pattern: "build/map%dlegacymul/%08d.dat"
            if (!UopLoadFile(m_MapUOP[i], uopMapName))
            {
                m_MapMul[i].Load(UOFilePath("map%d.mul", i));
            }
        }
        else
        {
            m_MapMul[i].Load(UOFilePath("map%d.mul", i));
        }

        m_StaticIdx[i].Load(UOFilePath("staidx%i.mul", i));
        m_StaticMul[i].Load(UOFilePath("statics%i.mul", i));
        m_FacetMul[i].Load(UOFilePath("facet0%i.mul", i));

        m_MapDifl[i].Load(UOFilePath("mapdifl%i.mul", i));
        m_MapDif[i].Load(UOFilePath("mapdif%i.mul", i));

        m_StaDifl[i].Load(UOFilePath("stadifl%i.mul", i));
        m_StaDifi[i].Load(UOFilePath("stadifi%i.mul", i));
        m_StaDif[i].Load(UOFilePath("stadif%i.mul", i));
    }

    for (int i = 0; i < countof(m_UnifontMul); i++)
    {
        auto s = i != 0 ? UOFilePath("unifont%i.mul", i) : UOFilePath("unifont.mul");
        if (m_UnifontMul[i].Load(s))
        {
            UnicodeFontsCount++;
        }
    }

    if (s_UseVerdata && !m_VerdataMul.Load(UOFilePath("verdata.mul")))
    {
#if defined(XUO_EMSC)
        // stream-file lane: the legacy patch overlay is boot-time data (its
        // consumers store absolute pointers into the mapped file), so when
        // the plan carries it, stream it to completion here (blocking-with-
        // retry, no prefetch loop) and map the result once. A plan without
        // verdata keeps today's tolerated absence.
        if (vfs_stream_file_ensure("verdata.mul"))
        {
            s_UseVerdata = m_VerdataMul.Load(UOFilePath("verdata.mul"));
            if (s_UseVerdata)
            {
                Info(Data, "verdata.mul streamed and mapped");
            }
        }
        else
#endif
        {
            s_UseVerdata = false;
        }
    }

#if defined(XUO_EMSC)
    // web: verdata consumers (load_verdata, PatchFiles, the MUL animation
    // readers) bake and dereference absolute pointers into the file - adopt
    // it as owned heap memory so the pointer math stays valid. The file is
    // bounded (it streams to completion first), so the copy is acceptable.
    if (m_VerdataMul.FileBacked)
    {
        m_VerdataMul.Attach(m_VerdataMul.FileReadWhole());
    }
#endif

    if (!m_AnimdataMul.Size)
    {
        // the client tolerates a missing animdata.mul: it boots with a
        // pre-zeroed table (every record's unknown byte preset); the
        // animation frame timings just fall back to defaults
        Warning(Data, "could not load 'animdata.mul' - using a zeroed anim data table");
    }

#if defined(XUO_EMSC)
    // web: the file is not mapped - read the table through the windowed
    // reader (one large read, direct pread into the destination)
    if (m_AnimdataMul.Size != 0)
    {
        g_Data.m_Anim.resize(m_AnimdataMul.Size);
        if (m_AnimdataMul.FileBacked)
        {
            m_AnimdataMul.Seek(0);
            m_AnimdataMul.ReadDataLE(&g_Data.m_Anim[0], m_AnimdataMul.Size);
        }
        else
        {
            memcpy(&g_Data.m_Anim[0], &m_AnimdataMul.Start[0], m_AnimdataMul.Size);
        }
    }
    else
    {
        // zeroed fallback table (0x10000 records, the client's preset size)
        g_Data.m_Anim.resize(0x10000);
    }
#else
    if (m_AnimdataMul.Size != 0)
    {
        g_Data.m_Anim.resize(m_AnimdataMul.Size);
        memcpy(&g_Data.m_Anim[0], &m_AnimdataMul.Start[0], m_AnimdataMul.Size);
    }
    else
    {
        g_Data.m_Anim.resize(0x10000);
    }
#endif
    LoadTiledata();
    LoadIndexFiles();

    Info(Data, "loading skills");
    LoadSkills();
    Info(Data, "loading hues");
    LoadHues();
    Info(Client, "creating map blocksTable");
    CreateBlocksTable();

    Info(Data, "patching files");
    PatchFiles();
    Info(Data, "replacing indexes");
    IndexReplaces();
    // classic installs gate IndexReplaces behind CV_305D: the music fallback
    // (digital tracks named after the classic table) must run for them too
    uo_classic_music_fallback();

    LoadAnimations();

    if (s_ClientVersion >= CV_7000)
    {
        g_FileManager.ProcessAnimSequeceData();
    }

    return r;
}

bool CFileManager::LoadCommon()
{
    if (!m_AnimIdx[0].Load(UOFilePath("anim.idx")))
    {
        Warning(Data, "file load: required file missing/failed (line 4)");
        return false;
    }
    if (!m_LightIdx.Load(UOFilePath("lightidx.mul")))
    {
        Warning(Data, "file load: required file missing/failed (line 9)");
        return false;
    }
    if (!m_SkillsIdx.Load(UOFilePath("Skills.idx")))
    {
        Warning(Data, "file load: required file missing/failed (line 14)");
        return false;
    }
    if (!m_MultiMap.Load(UOFilePath("Multimap.rle")))
    {
        if (!m_MultiMap.Load(UOFilePath("multimap.rle")))
        {
            Warning(Data, "file load: required file missing/failed (line 21)");
            return false;
        }
    }
    if (!m_TextureIdx.Load(UOFilePath("texidx.mul")))
    {
#if defined(XUO_EMSC)
        // stream-file lane: a plan that keeps texidx.mul as streamable
        // metadata (custom shards) demands it in LoadIndexFiles below
        if (vfs_stream_file_available("texidx.mul"))
        {
            Warning(Data, "texidx.mul left to the stream-file lane");
        }
        else
#endif
        {
            Warning(Data, "file load: required file missing/failed (line 27)");
            return false;
        }
    }
#if defined(XUO_EMSC)
    // web: anim.mul is materialized lazily by the stream-file lane (see
    // vfs_stream_file_read) and must never be mapped - the fixed 1GB heap
    // cannot hold the ~190MB image next to the other install files, and the
    // MUL reads go through the streamed file directly
    m_AnimMul[0].Unload();
#else
    if (!m_AnimMul[0].Load(UOFilePath("anim.mul")))
    {
        // the legacy animation set is optional on a >=7.0 client: the UOP
        // animations supersede it (the streaming web subset does not even
        // ship the 190MB file). A pre-7 client still hard-requires it.
        if (s_ClientVersion < CV_7000)
        {
            Warning(Data, "file load: required file missing/failed (line 37)");
            return false;
        }
    }
#endif
    if (!m_AnimdataMul.Load(UOFilePath("animdata.mul")))
    {
        Warning(Data, "file load: animdata.mul missing/failed (line 43) - tolerated");
    }
    if (!m_HuesMul.Load(UOFilePath("hues.mul")))
    {
        Warning(Data, "file load: required file missing/failed (line 48)");
        return false;
    }
    if (!m_LightMul.Load(UOFilePath("light.mul")))
    {
        Warning(Data, "file load: required file missing/failed (line 53)");
        return false;
    }
    if (!m_RadarcolMul.Load(UOFilePath("radarcol.mul")))
    {
        Warning(Data, "file load: required file missing/failed (line 58)");
        return false;
    }
    if (!m_SkillsMul.Load(UOFilePath("skills.mul")))
    {
        if (!m_SkillsMul.Load(UOFilePath("Skills.mul")))
        {
            Warning(Data, "file load: required file missing/failed (line 65)");
            return false;
        }
    }
    if (!m_TextureMul.Load(UOFilePath("texmaps.mul")))
    {
#if defined(XUO_EMSC)
        // stream-file lane: a plan that keeps texmaps.mul as streamable
        // metadata (custom shards ship bigger ones) leaves the file unmapped
        // at boot; land texture reads route through the registry instead
        if (vfs_stream_file_available("texmaps.mul"))
        {
            Warning(Data, "texmaps.mul left to the stream-file lane");
        }
        else
#endif
        {
            Warning(Data, "file load: required file missing/failed (line 71)");
            return false;
        }
    }
    if (!m_TiledataMul.Load(UOFilePath("tiledata.mul")))
    {
        Warning(Data, "file load: required file missing/failed (line 76)");
        return false;
    }

    m_SpeechMul.Load(UOFilePath("speech.mul"));
    m_LangcodeIff.Load(UOFilePath("Langcode.iff"));

    return true;
}

bool CFileManager::LoadWithMul()
{
    if (!m_ArtIdx.Load(UOFilePath("artidx.mul")))
    {
        Warning(Data, "LoadWithMul: required file missing (case 0)");
        return false;
    }
    if (!m_ArtMul.Load(UOFilePath("art.mul")))
    {
        Warning(Data, "LoadWithMul: required file missing (case 1)");
        return false;
    }
    if (!m_GumpIdx.Load(UOFilePath("gumpidx.mul")))
    {
        Warning(Data, "LoadWithMul: required file missing (case 2)");
        return false;
    }
    if (!m_GumpMul.Load(UOFilePath("gumpart.mul")))
    {
        Warning(Data, "LoadWithMul: required file missing (case 3)");
        return false;
    }
    if (!m_SoundIdx.Load(UOFilePath("soundidx.mul")))
    {
        Warning(Data, "LoadWithMul: required file missing (case 4)");
        return false;
    }
    if (!m_SoundMul.Load(UOFilePath("sound.mul")))
    {
        Warning(Data, "LoadWithMul: required file missing (case 5)");
        return false;
    }
    if (!m_MultiIdx.Load(UOFilePath("multi.idx")))
    {
        Warning(Data, "LoadWithMul: required file missing (case 6)");
        return false;
    }
    if (!m_MultiMul.Load(UOFilePath("multi.mul")))
    {
        Warning(Data, "LoadWithMul: required file missing (case 7)");
        return false;
    }

    return true;
}

// plan-driven sound index visitor (see LoadWithUop): entries the streamed
// product carries as "build/soundlegacymul/%08d.dat" blocks resolve through
// the vfs store on first use instead of pack pointers. The plan does not
// carry per-asset names, so the visitor hashes the id space once and looks
// the block's hash up in it.
static bool SoundPlanEntryVisit(const VfsAsset &asset, void *ctx)
{
    static const std::map<uint64_t, int> s_soundIds = []()
    {
        std::map<uint64_t, int> ids;
        char name[64];
        for (int id = 0; id < MAX_SOUND_DATA_INDEX_COUNT; ++id)
        {
            snprintf(name, sizeof(name), "build/soundlegacymul/%08d.dat", id);
            uint32_t ph = 0, sh = 0;
            hashlittle2(name, strlen(name), &ph, &sh);
            ids.emplace(UOP_HASH(sh, ph), id);
        }
        return ids;
    }();
    auto *count = static_cast<int *>(ctx);
    const auto found = s_soundIds.find(asset.uop_hash);
    if (found == s_soundIds.end())
    {
        return true;
    }
    CIndexSound &in = g_Index.m_Sound[found->second];
    if (in.UopHash != 0)
    {
        return true;
    }
    in.UopHash = asset.uop_hash;
    in.DataSize = uint32_t(asset.ul);
    ++*count;
    return true;
}

// streaming builds that never materialize the sound archive at boot (web:
// the ~170MB pack does not fit the boot budget): fetch + write it, then build
// the sound index from it. The background sweep usually has the whole blob
// resident by the time the first sound plays, so this is mostly inflate +
// write. Per-block products skip the download entirely (planned index).
bool CFileManager::EnsureSoundIndex()
{
#if defined(XUO_EMSC)
    if (m_SoundLegacyMUL.Loaded())
#else
    if (m_SoundLegacyMUL.Start != nullptr)
#endif
    {
        return true;
    }
    if (!m_SoundLazyTried)
    {
        m_SoundLazyTried = true;
        if (vfs_enabled())
        {
            const auto started = std::chrono::steady_clock::now();
            if (vfs_ensure_file("soundLegacyMUL.uop"))
            {
                Info(
                    Data,
                    "sound pack materialized in %.1fs",
                    std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count());
            }
        }
    }
    if (!UopLoadFile(m_SoundLegacyMUL, "soundLegacyMUL.uop"))
    {
        return false;
    }
    UopReadIndexFile(
        MAX_SOUND_DATA_INDEX_COUNT,
        [](int i) { return &g_Index.m_Sound[i]; },
        "soundLegacyMUL",
        8,
        ".dat",
        m_SoundLegacyMUL);
    return true;
}

bool CFileManager::LoadWithUop()
{
    if (UopLoadFile(m_StringDictionary, "string_dictionary.uop"))
    {
        LoadStringDictionary();
    }

    //Try to use map uop files first, if we can, we will use them.
    // pattern: "build/artlegacymul/%08d.tga"
    if (!UopLoadFile(m_ArtLegacyMUL, "artLegacyMUL.uop"))
    {
        if (!m_ArtIdx.Load(UOFilePath("artidx.mul")))
        {
            Warning(Data, "LoadWithUop: required pack/mul missing (line 0)");
            return false;
        }
        if (!m_ArtMul.Load(UOFilePath("art.mul")))
        {
            Warning(Data, "LoadWithUop: required pack/mul missing (line 1)");
            return false;
        }
    }

    // pattern: "build/gumpartlegacymul/%08d.tga"
    // streaming installs keep unrefined packs as zero-filled skeletons (a
    // BWT-compressed source cannot be split into block assets), so the
    // boot-time load reads zeros: fetch the archive once, then retry the
    // load before falling back to the legacy muls (mirrors EnsureSoundIndex)
    bool gumpartLoaded = UopLoadFile(m_GumpartLegacyMUL, "gumpartLegacyMUL.uop");
    if (!gumpartLoaded && vfs_enabled() && !m_GumpartLazyTried)
    {
        m_GumpartLazyTried = true;
        const auto started = std::chrono::steady_clock::now();
        if (vfs_ensure_file("gumpartLegacyMUL.uop", nullptr, true))
        {
            Info(
                Data,
                "gumpart pack materialized in %.1fs",
                std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count());
            gumpartLoaded = UopLoadFile(m_GumpartLegacyMUL, "gumpartLegacyMUL.uop");
        }
        else
        {
            Warning(Data, "gumpart pack materialization failed");
        }
    }
    if (!gumpartLoaded) // extra width,height
    {
        if (!m_GumpIdx.Load(UOFilePath("gumpidx.mul")))
        {
            Warning(Data, "LoadWithUop: required pack/mul missing (line 2)");
            return false;
        }
        if (!m_GumpMul.Load(UOFilePath("gumpart.mul")))
        {
            Warning(Data, "LoadWithUop: required pack/mul missing (line 3)");
            return false;
        }

        UseUOPGumps = false;
    }
    else
    {
        UseUOPGumps = true;
    }

    // pattern: "build/soundlegacymul/%08d.dat"
    if (!UopLoadFile(m_SoundLegacyMUL, "soundLegacyMUL.uop"))
    {
        // streaming shapes, in order:
        //  - per-block products: the plan carries every block's hash, so the
        //    entries resolve through on-demand vfs reads (CIndexSound::UopHash)
        //    and no pack file ever exists
        //  - whole-blob products (the official web product): the pack
        //    materializes on first sound use (EnsureSoundIndex, hooked in
        //    PlaySoundEffect); the sweep usually has the blob resident by then
        //  - otherwise the legacy muls, else the client runs mute
        int plannedCount = 0;
        const bool visited =
            vfs_plan_for_each_asset("soundLegacyMUL.uop", SoundPlanEntryVisit, &plannedCount);
        if (visited && plannedCount != 0)
        {
            Info(Data, "sound index: %d planned blocks (on-demand reads)", plannedCount);
        }
        else if (vfs_enabled())
        {
            Info(Data, "sound pack streams on first use");
        }
        else if (
            !m_SoundIdx.Load(UOFilePath("soundidx.mul")) ||
            !m_SoundMul.Load(UOFilePath("sound.mul")))
        {
            Warning(Data, "no sound data found - running without sound");
        }
    }

    // pattern: "build/multicollection/%06d.bin"
    // same streaming shape as gumpart: a pack the plan keeps whole boots as
    // a zero-filled skeleton, so fetch it once before falling back
    bool multiLoaded = UopLoadFile(m_MultiCollection, "MultiCollection.uop");
    if (!multiLoaded && vfs_enabled() && !m_MultiLazyTried)
    {
        m_MultiLazyTried = true;
        const auto started = std::chrono::steady_clock::now();
        if (vfs_ensure_file("MultiCollection.uop", nullptr, true))
        {
            Info(
                Data,
                "multicollection pack materialized in %.1fs",
                std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count());
            multiLoaded = UopLoadFile(m_MultiCollection, "MultiCollection.uop");
        }
        else
        {
            Warning(Data, "multicollection pack materialization failed");
        }
    }
    if (!multiLoaded)
    {
#if defined(XUO_EMSC)
        // stream-file lane: a plan that keeps the multi muls as streamable
        // metadata (custom shards) loads them below through the registry
        // (LoadIndexFiles); only a plan without them fails the boot here
        if (!vfs_stream_file_available("multi.idx") && !vfs_stream_file_available("multi.mul"))
#endif
        {
            if (!m_MultiIdx.Load(UOFilePath("multi.idx")))
            {
                Warning(Data, "LoadWithUop: required pack/mul missing (line 4)");
                return false;
            }
            if (!m_MultiMul.Load(UOFilePath("multi.mul")))
            {
                Warning(Data, "LoadWithUop: required pack/mul missing (line 5)");
                return false;
            }
        }
    }

    //UopLoadFile(m_AnimationSequence, "AnimationSequence.uop");
    UopLoadFile(m_Tileart, "tileart.uop"); // FIXME: parse tileart definitions

    // animdata has no UOP home: the product ships it as a loose file and
    // Load() aborts without it (streamed installs: it travels in the web
    // subset - the anim*.mul exclusion only covers the legacy animation set)
    if (!m_AnimdataMul.Load(UOFilePath("animdata.mul")))
    {
        Warning(Data, "LoadWithUop: animdata.mul missing (line 6) - tolerated");
    }

    /* These files are not used by the latest client version, 7.0.52.2
	if (!m_tileart.Load(UOFilePath("tileart.uop")))
	Warning(Data, "LoadWithUop: required pack/mul missing (line 7)");
	return false;
	if (!m_AnimationSequence.Load(UOFilePath("AnimationSequence.uop")))
	Warning(Data, "LoadWithUop: required pack/mul missing (line 8)");
	return false;
	*/

    return true;
}

void CFileManager::Unload()
{
    m_ArtIdx.Unload();
    m_GumpIdx.Unload();
    m_SoundIdx.Unload();
    m_ArtMul.Unload();
    m_GumpMul.Unload();
    m_SoundMul.Unload();
    m_ArtLegacyMUL.Unload();
    m_GumpartLegacyMUL.Unload();
    m_SoundLegacyMUL.Unload();
    m_Tileart.Unload();
    m_MultiCollection.Unload();
    m_AnimationSequence.Unload();
    m_StringDictionary.Unload();
    for (int i = 0; i < countof(m_AnimationFrame); i++)
    {
        m_AnimationFrame[i].Unload();
    }
    m_MainMisc.Unload();

    m_LightIdx.Unload();
    m_MultiIdx.Unload();
    m_SkillsIdx.Unload();

    m_MultiMap.Unload();
    m_TextureIdx.Unload();
    m_SpeechMul.Unload();
    m_AnimdataMul.Unload();

    m_HuesMul.Unload();

    m_LightMul.Unload();
    m_MultiMul.Unload();
    m_RadarcolMul.Unload();
    m_SkillsMul.Unload();

    m_TextureMul.Unload();
    m_TiledataMul.Unload();

    m_LangcodeIff.Unload();

    for (int i = 0; i < countof(m_AnimIdx); i++)
    {
        m_AnimIdx[i].Unload();
        m_AnimMul[i].Unload();
    }

    for (int i = 0; i < countof(m_MapUOP); i++)
    {
        m_MapUOP[i].Unload();
        m_MapXUOP[i].Unload();
        m_MapMul[i].Unload();
        m_StaticIdx[i].Unload();
        m_StaticMul[i].Unload();
        m_FacetMul[i].Unload();

        m_MapDifl[i].Unload();
        m_MapDif[i].Unload();

        m_StaDifl[i].Unload();
        m_StaDifi[i].Unload();
        m_StaDif[i].Unload();
    }

    for (int i = 0; i < countof(m_UnifontMul); i++)
    {
        m_UnifontMul[i].Unload();
    }

    m_VerdataMul.Unload();

    for (int i = 0; i < countof(m_GroupReplaces); i++)
    {
        m_GroupReplaces[i].clear();
    }
    for (int i = 0; i < countof(m_AddressIdx); i++)
    {
        m_AddressIdx[i] = 0;
        m_SizeIdx[i] = 0;
    }

    m_Skills.clear();
}

static const UopFileEntry *UopGetAnimationAsset(uint64_t hash, int &fileIndex)
{
    const static int count = countof(CFileManager::m_AnimationFrame);
    auto getAssetOwner = [](uint64_t assetHash) -> int {
        for (int i = 0; i < count; ++i)
        {
            if (g_FileManager.m_AnimationFrame[i].HasAsset(assetHash))
                return i;
        }
        return -1;
    };

    fileIndex = getAssetOwner(hash);
    if (fileIndex == -1)
        return nullptr;

    return g_FileManager.m_AnimationFrame[fileIndex].GetAsset(hash);
}

void CFileManager::UopReadAnimations()
{
    // pattern: "build/animationsequence/%08d.bin"
    DBG_ANIM("Reading AnimationSequence.uop");
    UopLoadFile(m_AnimationSequence, "AnimationSequence.uop");
    const static int count = countof(m_AnimationFrame);
    for (int i = 0; i < count; i++)
    {
        char name[64];
        // pattern: "build/animationlegacyframe/%06d/%02d.bin"
        snprintf(name, sizeof(name), "AnimationFrame%d.uop", i + 1);
        auto &file = m_AnimationFrame[i];
        DBG_ANIM("Reading %s", name);
        UopLoadFile(file, name);
    }

    char filename[200];
    const char *pattern = "build/animationlegacyframe/%06d/%02d.bin";
    g_Index.m_AnimationGroupFile.reserve(16 * 1024);
    // streamed installs: blocks that never materialized are missing from the
    // mapped tables (their slots carry Offset == 0 and UopLoadFile skips
    // them), but the plan knows every block. Reconstruct the entry and
    // register it, so the decode reads fault into the trap and the block
    // streams on demand (mirrors the gump index's planned-address bake).
    static std::map<uint64_t, UopFileEntry> s_streamedEntries;
    int extendedCount = 0;
    int extendedMin = -1;
    int extendedMax = -1;
    for (int animId = 0; animId < MAX_ANIMATIONS_DATA_INDEX_COUNT; animId++)
    {
        DBG_ANIM_ID(animId, "Loading animation asset:");
        auto &idx = g_Index.m_Anim[animId];
        for (int grpId = 0; grpId < MAX_ANIMATION_GROUPS_COUNT; ++grpId)
        {
            auto &group = idx.Groups[grpId];
            snprintf(filename, sizeof(filename), pattern, animId, grpId);
            const auto asset = uo_jenkins_hash(filename);
            int fileIndex;
            const auto data = UopGetAnimationAsset(asset, fileIndex);
            if (data != nullptr)
            {
                DBG_ANIM_ID(
                    animId,
                    "\tGroup: %d (%d:%s) hash: %016" PRIx64,
                    grpId,
                    fileIndex,
                    filename,
                    asset);
                g_Index.m_AnimationGroupFile.emplace(GroupId(animId, grpId), data);
                idx.IsUOP = true;
                if (animId >= 0x800)
                {
                    if (extendedCount++ == 0)
                    {
                        extendedMin = animId;
                    }
                    extendedMax = animId;
                }
                for (int dirId = 0; dirId < 5; dirId++)
                {
                    auto &dir = group.Direction[dirId];
                    dir.IsUOP = true;
                    dir.BaseAddress = 0;
                    dir.Address = 0;
                    dir.FileIndex = fileIndex;
                }
                continue;
            }
            const char *owner = nullptr;
            UopFileEntry baked;
            if (!vfs_asset_entry_by_hash(asset, &owner, &baked) || owner == nullptr)
            {
                continue;
            }
            int index = 0;
            if (sscanf(owner, "AnimationFrame%d.uop", &index) != 1 || index < 1 ||
                index > countof(m_AnimationFrame))
            {
                continue;
            }
            const auto inserted = s_streamedEntries.emplace(asset, baked).first;
            g_Index.m_AnimationGroupFile.emplace(GroupId(animId, grpId), &inserted->second);
            idx.IsUOP = true;
            if (animId >= 0x800)
            {
                if (extendedCount++ == 0)
                {
                    extendedMin = animId;
                }
                extendedMax = animId;
            }
            for (int dirId = 0; dirId < 5; dirId++)
            {
                auto &dir = group.Direction[dirId];
                dir.IsUOP = true;
                dir.BaseAddress = 0;
                dir.Address = 0;
                dir.FileIndex = index - 1;
            }
        }
    }
    // probe the full 32-bit body range the shard might reference: assets
    // for ids outside the dense index table still matter to know about
    {
        int probeCount = 0;
        int probeMin = -1;
        int probeMax = -1;
        for (int animId = 0x1000; animId < 0x10000; animId += 4)
        {
            int fileIndex = -1;
            if (UopGetAnimationAsset(
                    uo_jenkins_hash(
                        ("build/animationlegacyframe/" + std::to_string(animId) + "/04.bin")
                            .c_str()),
                    fileIndex) != nullptr)
            {
                if (probeCount++ == 0)
                {
                    probeMin = animId;
                }
                probeMax = animId;
            }
        }
        if (probeCount != 0)
        {
            Info(
                Data,
                "animation index: %d uop assets beyond the dense table"
                " (0x1000..%04X), max id 0x%04X",
                probeCount,
                probeMin,
                probeMax);
        }
    }
    if (extendedCount != 0)
    {
        Info(
            Data,
            "animation index: %d extended-range groups (0x800..%04X), max id 0x%04X",
            extendedCount,
            extendedMin,
            extendedMax);
    }
    else
    {
        Info(Data, "animation index: no extended-range (0x800+) groups in the uop data");
    }
}

// TODO: use map structure instead byte peeking
// pattern: "build/animationsequence/%08d.bin"
void CFileManager::ProcessAnimSequeceData() // "AnimationSequence.uop"
{
    TRACE(Data, "processing AnimationSequence data");
    for (const auto /*&[hash, block]*/ &kvp : m_AnimationSequence.m_MapByHash)
    {
        //const auto hash = kvp.first;
        const auto block = kvp.second;
        auto data = m_AnimationSequence.GetData(block);
        SetData(reinterpret_cast<uint8_t *>(&data[0]), data.size());
        const auto entry = (UopAnimationSequence *)Ptr;
        Move(sizeof(UopAnimationSequence));
        assert(entry->Unk1 == 0 && entry->Unk2 == 0);
        assert(entry->Unk3 == 0 && entry->Unk4 == 0);
        assert(entry->Unk5 == 0 && entry->Unk6 == 0);

        // FIXME
        // amount of replaced indices, values seen in files so far: 29, 31, 32, 48, 68
        // human and gargoyle are complicated, skip for now
        // offset 52
        if (entry->Replaces == 0x30 /*48*/ || entry->Replaces == 0x44 /*68*/)
        {
            // 0x30 0xc070396e5a7ec7f4 0x029A (666) // GENDER_MALE RT_GARGOYLE
            // 0x30 0xc6c811fa536c8b62 0x04E5 (1253) // ?
            // 0x44 0x6c1031f63255845a 0x0190 (400) // GENDER_MALE RT_HUMAN
            continue;
        }
        if (entry->Graphic >= MAX_ANIMATIONS_DATA_INDEX_COUNT)
        {
            // an out-of-range graphics id would address past the animation
            // table: skip the whole replacement list instead
            for (uint32_t replaceIdx = 0; replaceIdx < entry->Replaces; ++replaceIdx)
            {
                Move(sizeof(UopAnimationSequenceReplacement));
            }
            continue;
        }
        auto anim = &g_Index.m_Anim[entry->Graphic];
        const bool canPatch = (anim->Flags & AF_USE_UOP_ANIMATION) != 0;
        for (uint32_t replaceIdx = 0; replaceIdx < entry->Replaces; ++replaceIdx)
        {
            const auto seq = (UopAnimationSequenceReplacement *)Ptr;
            const bool groupValid = seq->Group < MAX_ANIMATION_GROUPS_COUNT;
            const bool newGroupValid = seq->NewGroup < MAX_ANIMATION_GROUPS_COUNT;
            if (seq->FrameCount == 0)
            {
                // the source frames can only be copied from a valid peer
                // group: a self-replacement or an out-of-range id means the
                // entry carries no usable source
                if (canPatch && groupValid && newGroupValid && seq->NewGroup != seq->Group)
                {
                    anim->Groups[seq->Group] = anim->Groups[seq->NewGroup];
                    // update replaced file blocks with replacement entries
                    auto file = uo_animation_group_get(GroupId(entry->Graphic, seq->NewGroup));
                    g_Index.m_AnimationGroupFile.emplace(GroupId(entry->Graphic, seq->Group), file);
                }
            }
            else if (groupValid)
            {
                auto &group = anim->Groups[seq->Group];
                for (int k = 0; k < MAX_MOBILE_DIRECTIONS; ++k)
                {
                    group.Direction[k].FrameCount = seq->FrameCount;
                }
            }
            Move(sizeof(UopAnimationSequenceReplacement));
        }
        switch (entry->Graphic)
        {
            case 0x042D:
            case 0x04E6: // Tiger
            case 0x04E7: // Tiger
            {
                anim->MountedHeightOffset = 18;
            }
            break;
            case 0x01B0: // a boura // && oldIdx == 23 // newIdx = 29
            case 0x0579:
            case 0x05F6:
            case 0x05A0:
            {
                anim->MountedHeightOffset = 9;
            }
            break;
            default:
                break;
        }
    }
    Info(Data, "AnimationSequence processed %zd entries", m_AnimationSequence.FileCount());
    m_AnimationSequence.Unload(); // also drops the entry table read above
}

static void DateFromTimestamp(const time_t rawtime, char *out, int maxLen)
{
    struct tm *dt = localtime(&rawtime);
    strftime(out, maxLen, "%c", dt);
}

#define MAX_STRINGS (128 * 1000)
static const char *g_strings[MAX_STRINGS];
static std::vector<uint8_t> g_stringData;
// walks the flat dictionary layout: a UopDictionary header followed by
// Count - 1 length-prefixed strings (slot 0 is reserved). Valid only when
// the walk lands exactly on the payload end - the discriminator between
// the raw payload and anything coded, because the coded layouts share the
// raw's byte shapes (the magic's byte 3 was the old tell and is just a
// per-build value: 0xe6 on 7.0.85.15, 0x8e on newer builds)
bool uop_dictionary_walks(const std::vector<uint8_t> &data)
{
    if (data.size() < sizeof(UopDictionary) + 2)
    {
        return false;
    }
    uint32_t count = 0;
    memcpy(&count, &data[offsetof(UopDictionary, Count)], sizeof(count));
    if (count == 0 || count - 1 >= MAX_STRINGS)
    {
        return false;
    }
    size_t at = sizeof(UopDictionary);
    for (uint32_t i = 0; i + 1 < count; ++i)
    {
        if (at + 2 > data.size())
        {
            return false;
        }
        uint16_t len = 0;
        memcpy(&len, &data[at], sizeof(len));
        at += sizeof(len) + len; // size_t math: no overflow from the u16
        if (at > data.size())
        {
            return false;
        }
    }
    return at == data.size();
}

void CFileManager::LoadStringDictionary()
{
#if defined(XUO_EMSC)
    if (m_StringDictionary.Loaded())
#else
    if (m_StringDictionary.Start != nullptr)
#endif
    {
        auto block = g_FileManager.m_StringDictionary.GetAsset(Asset::Strings);
        if (block != nullptr)
        {
            g_stringData = g_FileManager.m_StringDictionary.GetData(block);
            if (!uop_dictionary_walks(g_stringData) && g_stringData.size() > 4 &&
                g_stringData[3] == 0x8E)
            {
                // the payload walks as nothing raw: the legacy bwt-coded
                // layout is the only remaining shape (current builds carry
                // the plain dictionary and their magic can carry the 0x8e
                // byte the old tell keyed on)
                std::vector<uint8_t> out;
                if (bwt_decompress(g_stringData, out) && uop_dictionary_walks(out))
                {
                    g_stringData = std::move(out);
                }
                else
                {
                    Error(Data, "string dictionary: bwt decompression failed");
                    g_stringData.clear();
                }
            }
            // two terminators for the last string (its end is the payload
            // end): the walk keeps every read below in bounds and the parse
            // never runs on an empty payload
            if (!g_stringData.empty())
            {
                g_stringData.push_back(0);
                g_stringData.push_back(0);
            }
        }
    }
    if (g_stringData.empty())
    {
        Error(Data, "string dictionary: no usable payload");
        return;
    }
    CDataReader reader;
    reader.SetData(&g_stringData[0], g_stringData.size());
    auto header = (UopDictionary *)reader.Start;
    Info(
        Data,
        "dictionary: %016" PRIx64 " - strings: %u (build value %u)",
        header->Unk1,
        header->Count,
        header->Unk2);
    reader.Move(sizeof(UopDictionary));

    assert(header->Count - 1 < MAX_STRINGS);
    for (int i = 0; i < int(header->Count - 1) && i < MAX_STRINGS; ++i)
    {
        const auto len = reader.ReadInt16LE();
        *(reader.Ptr - 2) = '\0';
        g_strings[i + 1] = (const char *)reader.Ptr;
        reader.Move(len);
    }
}

bool CFileManager::UopLoadFile(CUopMappedFile &file, const char *uopFilename, bool dumpInfo)
{
    auto path{ UOFilePath(uopFilename) };
    // the managed install materializes lowercase names (aops plans lowercase
    // every entry) while the game asks for the stock client's mixed-case
    // names, so the literal check only passes once a previous boot restored
    // the install; when streaming is on the map below resolves the request
    // through the case-normalized managed lookup (CMappedFile::Load). A
    // plain-mapped install (install mode, manual installs on a case-sensitive
    // filesystem) resolves through the case-insensitive data-path index
    // instead: the literal name never exists there
    if (!fs_path_exists(path))
    {
        const fs_path resolved = fs_insensitive(path);
        if (fs_path_exists(resolved))
        {
            path = resolved;
        }
        else if (!vfs_enabled())
        {
            return false;
        }
    }

    if (!file.Load(path))
    {
        return false;
    }

    // a previously loaded pack leaves its entry table behind (Unload only
    // releases the mapping), and those UopFileEntry pointers would then point
    // into the replaced mapping: start every load from an empty table so the
    // entries registered below are the only ones visible
    file.m_MapByHash.clear();
    file.m_MapByOffset.clear();
    file.m_NameHashes.clear();
    file.m_FileOffsets.clear();
#if defined(XUO_EMSC)
    file.m_OwnedEntries.clear();
#endif

    const char *filename = fs_path_ascii(path);
    DEBUG(Data, "loading UOP: %s", filename);
#if defined(XUO_EMSC)
    if (file.FileBacked)
    {
        // web: the pack is file-backed (nothing is mapped) - parse the table
        // through the windowed reader into an owned, stable copy; the asset
        // pointers handed out below must outlive this parse
        file.m_MapByHash.clear();
        file.m_MapByOffset.clear();
        file.m_NameHashes.clear();
        file.m_FileOffsets.clear();
        file.m_OwnedEntries.clear();

        UopHeader &header = file.m_OwnedHeader;
        file.Seek(0);
        header.Magic = file.ReadUInt32LE();
        header.Version = file.ReadUInt32LE();
        header.Signature = file.ReadUInt32LE();
        header.SectionOffset = file.ReadUInt64LE();
        header.FileCapacity = file.ReadUInt32LE();
        header.FileCount = file.ReadUInt32LE();
        header.SectionCount = file.ReadUInt32LE();
        header.Unk1 = file.ReadUInt32LE();
        header.Unk2 = file.ReadUInt32LE();
        file.Header = &header;
        if (header.Magic != MYP_MAGIC)
        {
            Error(Data, "%s:unknown file format 0x%08x", filename, header.Magic);
            return false;
        }
        if (header.Version < 4 || header.Version > 5)
        {
            Error(Data, "%s:unsupported version %d (client supports 4-5)", filename, header.Version);
            return false;
        }
        TRACE(Data, "%s:signature is 0x%08x", filename, header.Signature);
        TRACE(Data, "%s:file_count is %d", filename, header.FileCount);

        dumpInfo = dumpInfo || (g_dumpUopFile.compare(uopFilename) == 0);

        uint64_t next = header.SectionOffset;
        do
        {
            if (next + sizeof(UopSection) > uint64_t(file.Size))
            {
                Error(Data, "%s:corrupt section chain (offset %llu)", filename, (unsigned long long)next);
                break;
            }
            file.Seek(size_t(next));
            UopSection section{};
            section.FileCount = file.ReadUInt32LE();
            section.NextSection = file.ReadUInt64LE();
            const uint64_t entriesBegin = next + sizeof(UopSection);
            for (uint32_t i = 0; i < section.FileCount; i++)
            {
                const uint64_t at = entriesBegin + uint64_t(i) * sizeof(UopFileEntry);
                if (at + sizeof(UopFileEntry) > uint64_t(file.Size))
                {
                    break;
                }
                file.Seek(size_t(at));
                UopFileEntry entry{};
                entry.Offset = file.ReadUInt64LE();
                entry.MetadataSize = file.ReadUInt32LE();
                entry.CompressedSize = file.ReadUInt32LE();
                entry.DecompressedSize = file.ReadUInt32LE();
                entry.Hash = file.ReadUInt64LE();
                entry.Checksum = file.ReadUInt32LE();
                entry.Flags = file.ReadUInt16LE();
                if (entry.Offset == 0)
                {
                    continue;
                }
                file.m_OwnedEntries.push_back(entry);
            }
            next = section.NextSection;
        } while (next != 0);

        // stable storage first, then the maps (AddAsset copies the pointer)
        const size_t count = file.m_OwnedEntries.size();
        file.m_NameHashes.reserve(count);
        file.m_FileOffsets.reserve(count);
        for (size_t i = 0; i < count; i++)
        {
            file.AddAsset(&file.m_OwnedEntries[i]);
        }
        file.Seek(0);

        if (dumpInfo)
        {
            // debug-only: the metadata walk reads through the window too
            std::sort(file.m_NameHashes.begin(), file.m_NameHashes.end());
            for (const auto it : file.m_NameHashes)
            {
                const auto block = file.m_MapByHash[it];
                std::vector<uint8_t> meta(std::min(size_t(block->MetadataSize), size_t(4096)), 0);
                file.Seek(size_t(block->Offset));
                file.ReadDataLE(meta.data(), meta.size());
                fprintf(stderr, "%s: block %016" PRIX64 " offset %llu\n", uopFilename, block->Hash, (unsigned long long)block->Offset);
                if (meta.size() >= sizeof(UopFileMetadata))
                {
                    // only interpret the header when the blob can carry it:
                    // MetadataSize can be smaller than the 4-byte header, and
                    // the read below would overrun the buffer (debug-only)
                    auto *m = (UopFileMetadata *)meta.data();
                    fprintf(stderr, "\tType: %d Size: %d\n", m->Type, m->Size);
                }
            }
        }
        return true;
    }
#endif
    file.Header = (UopHeader *)file.Start;
    if (file.Header->Magic != MYP_MAGIC)
    {
        Error(Data, "%s:unknown file format 0x%08x", filename, file.Header->Magic);
        return false;
    }

    // the client only accepts versions 4 and 5 (MypArchive::Open @0x4288c2:
    // "3 < version && version < 6", else "Version [%d] did not match code version range")
    if (file.Header->Version < 4 || file.Header->Version > 5)
    {
        Error(Data, "%s:unsupported version %d (client supports 4-5)", filename, file.Header->Version);
        return false;
    }
    TRACE(Data, "%s:signature is 0x%08x", filename, file.Header->Signature);
    TRACE(Data, "%s:file_count is %d", filename, file.Header->FileCount);

    dumpInfo = dumpInfo || (g_dumpUopFile.compare(uopFilename) == 0);

    file.ResetPtr();
    uint64_t next = file.Header->SectionOffset;
    file.Move(checked_cast<intptr_t>(next));
    do
    {
        auto section = (UopSection *)file.Ptr;
        file.Move(sizeof(UopSection));

        for (uint32_t i = 0; i < section->FileCount; i++)
        {
            auto entry = (UopFileEntry *)file.Ptr;
            file.Move(sizeof(UopFileEntry));
            if (entry->Offset == 0)
            {
                continue;
            }
            file.AddAsset(entry);
        }
        next = section->NextSection;
        file.ResetPtr();
        file.Move(checked_cast<intptr_t>(next));
    } while (next != 0);
    file.ResetPtr();

    if (dumpInfo)
    {
        std::sort(file.m_NameHashes.begin(), file.m_NameHashes.end());
        std::sort(file.m_FileOffsets.begin(), file.m_FileOffsets.end());

        char outname[FS_MAX_PATH];
        snprintf(outname, sizeof(outname), "%s.log", uopFilename);
        auto fp = fs_open(fs_path_from(outname), FS_WRITE);

        fprintf(fp, "MypHeader for %s\n", uopFilename);
        fprintf(fp, "\tVersion......: %d\n", file.Header->Version);
        fprintf(fp, "\tSignature....: %08X\n", file.Header->Signature);
        fprintf(fp, "\tSectionOffset: %016" PRIx64 "\n", file.Header->SectionOffset);
        fprintf(fp, "\tFileCapacity.: %d\n", file.Header->FileCapacity);
        fprintf(fp, "\tFileCount....: %d (Real: %zu)\n", file.Header->FileCount, file.FileCount());
        fprintf(fp, "\tSectionCount.: %08x\n", file.Header->SectionCount);
        fprintf(fp, "\tUnk1.........: %08x\n", file.Header->Unk1);
        fprintf(fp, "\tUnk2.........: %08x\n", file.Header->Unk2);
        fprintf(fp, "\tBlocks:\n");
        //for (const auto /*&[hash, block]*/ &kvp : file.m_Map)
        for (const auto it : file.m_NameHashes)
        //for (const auto it : file.m_FileOffsets)
        {
            //const auto hash = kvp.first;
            //const auto block = kvp.second;
            //const auto block = file.m_Map[it];
            const auto block = file.m_MapByHash[it];

            auto meta = (UopFileMetadata *)(file.Start + block->Offset);
            fprintf(fp, "\t\tBlock Header %08X_%016" PRIX64 ":\n", block->Checksum, block->Hash);
            fprintf(fp, "\t\t\tOffset..........: %016" PRIx64 "\n", block->Offset);
            fprintf(fp, "\t\t\tMetadataSize....: %d\n", block->MetadataSize);
            fprintf(fp, "\t\t\tCompressedSize..: %d\n", block->CompressedSize);
            fprintf(fp, "\t\t\tDecompressedSize: %d\n", block->DecompressedSize);
            fprintf(
                fp,
                "\t\t\tHash............: %016" PRIx64 " (%08x%08x)\n",
                block->Hash,
                UOP_HASH_SH(block->Hash),
                UOP_HASH_PH(block->Hash));
            fprintf(fp, "\t\t\tChecksum........: %08X\n", block->Checksum);
            fprintf(fp, "\t\t\tFlags...........: %d\n", block->Flags);

            fprintf(fp, "\t\t\tMetadata........:\n");
            fprintf(fp, "\t\t\t\tType....: %d\n", meta->Type);
            fprintf(fp, "\t\t\t\tSize....: %d\n", meta->Size);
            if (sizeof(UopFileMetadata) + meta->Size != block->MetadataSize)
            {
                Warning(Data, "%s: unexpected metadata chain (type %d size %d, metadata size %d)",
                        uopFilename, meta->Type, meta->Size, block->MetadataSize);
            }
            switch (meta->Type)
            {
                case 3:
                {
                    auto meta3 = (UopFileMetadata3 *)(meta);
                    assert(sizeof(UopFileMetadata3) == block->MetadataSize);
                    char date[128];
                    DateFromTimestamp(meta3->Timestamp / 100000000, date, sizeof(date));
                    fprintf(fp, "\t\t\t\tTimestamp: %s (%" PRIu64 ")\n", date, meta3->Timestamp);
                }
                break;

                case 4:
                {
                    assert(sizeof(UopFileMetadata) + meta->Size == block->MetadataSize);
                    auto data = (uint8_t *)(file.Start + block->Offset + sizeof(UopFileMetadata));
                    cbase64_encodestate state;
                    cbase64_init_encodestate(&state);
                    char buf[2048] = {};
                    cbase64_encode_block(data, meta->Size, buf, &state);
                    fprintf(fp, "\t\t\t\tData....: %s\n", buf);
                }
                break;

                case 5:
                {
                }
                break;

                default:
                {
                    fprintf(fp, "Unknown Meta Type: %d\n", meta->Type);
                    // the client does not reject unknown types; it just walks the chain
                }
                break;
            };
        }
        fs_close(fp);
        file.ResetPtr();
    }
    return true;
}


bool CFileManager::IsMulFileOpen(int idx) const
{
    if (idx < 0 || idx >= countof(m_AnimMul))
        return false;
#if defined(XUO_EMSC)
    // web: anim2-anim5.mul are stream-on-demand and never mapped, so the
    // mapped-pointer check below is always false for them. The plan decides:
    // the bodyconv pass may route bodies to these files when the web plan
    // carries them as streamable (native checks the mapped image here)
    if (idx >= 2)
    {
        const char *name = anim_mul_file_name(idx);
        return name != nullptr && vfs_stream_file_available(name);
    }
#endif
    return m_AnimMul[idx].Start != 0;
}

uint8_t *CFileManager::MulReadAnimationData(const AnimationDirection &direction) const
{
#if defined(XUO_EMSC)
    // web: the streamed install serves the legacy MUL animation set through
    // the stream-file registry (anim.mul, and anim2-anim5.mul for bodyconv
    // bodies) - never as a mapped image (the fixed 1GB heap cannot hold the
    // ~190MB anim.mul alongside the other install files, and the UOP
    // AnimationFrame packs do not carry legacy bodies). Bounded window reads
    // once the streamed file is complete; null (the same "no data" the
    // mapped guard below yields) while it is cold or still streaming.
    uint8_t *result = nullptr;
    if (const char *name = anim_mul_file_name(direction.FileIndex))
    {
        const uint8_t *window =
            vfs_stream_file_read(name, size_t(direction.Address), direction.Size);
        // the parse cursor (SetData) wants a mutable pointer; the stream
        // window is borrowed read-only and is never written through it
        result = const_cast<uint8_t *>(window);
    }
    return result;
#else
    auto &file = m_AnimMul[direction.FileIndex];
    // web streaming hardening: a bogus/unlanded index entry used to hand out
    // a pointer outside the mapping; the palette/frame reads in
    // LoadAnimationFrame then walked off the wasm heap and trapped the client
    if (file.Start == nullptr || size_t(direction.Address) + direction.Size > file.Size)
    {
        return nullptr;
    }
    return file.Start + direction.Address;
#endif
}

// tiledata.mul
// MulLandTileGroup[512] // land tile groups
// MulStaticTileGroup[...] // static tile groups to the end of the file
void CFileManager::LoadTiledata()
{
    auto &file = m_TiledataMul;
    Info(Data, "loading tiledata");
    // the record layout is a property of the FILE, not of the configured
    // client version: an install without client.exe (or a mismatched version
    // setting) still has to pick the right stride, otherwise the flags/first
    // fields are read at the wrong offsets. A file that divides evenly into
    // 836-byte land + 1188-byte static groups is the 32-bit-flag layout
    // (<7.0.9); anything else (including 7.x, whose 964/1316 layout does not
    // divide the same way) keeps the 64-bit one
    static constexpr size_t kOldLandGroup = 836;
    static constexpr size_t kOldStaticGroup = 1188;
    const bool oldRecordLayout =
        file.Size > kOldLandGroup * 512 &&
        ((file.Size - kOldLandGroup * 512) % kOldStaticGroup) == 0;
    const bool isOldVersion = oldRecordLayout || (s_ClientVersion < VERSION(7, 0, 9, 0));
    g_Data.m_Tiledata64Flags = !isOldVersion;
    const int landSize = 512;
    const auto landGroup = isOldVersion ? sizeof(MulLandTileGroup1) : sizeof(MulLandTileGroup2);
    const auto staticsGroup =
        isOldVersion ? sizeof(MulStaticTileGroup1) : sizeof(MulStaticTileGroup2);
    size_t staticsSize = (file.Size - (landSize * landGroup)) / staticsGroup;
    if (staticsSize > 2048)
    {
        staticsSize = 2048;
    }
    Info(Data, "landCount=%d", landSize);
    Info(Data, "staticsCount=%zu", staticsSize);

    if (file.Size != 0u)
    {
        file.ResetPtr();
        g_Data.m_Land.resize(landSize * 32);
        g_Data.m_Static.resize(staticsSize * 32);
        // the runtime tables always use the 64-bit record layout: a pre-7.0.9
        // file stores 4-byte flags, which are widened here instead of leaving
        // the record stride to every consumer (it would read the following
        // fields at the 8-byte-flag offsets)
        for (int i = 0; i < landSize; i++)
        {
            file.ReadUInt32LE();
            for (int j = 0; j < 32; j++)
            {
                auto &tile = g_Data.m_Land[(i * 32) + j];
                if (isOldVersion)
                {
                    tile.Flags = file.ReadUInt32LE();
                }
                else
                {
                    tile.Flags = file.ReadInt64LE();
                }
                tile.TexID = file.ReadUInt16LE();
                file.ReadBuffer(tile.Name);
            }
        }

        for (size_t i = 0; i < staticsSize; i++)
        {
            file.ReadUInt32LE();
            for (int j = 0; j < 32; j++)
            {
                auto &tile = g_Data.m_Static[(i * 32) + j];
                if (isOldVersion)
                {
                    tile.Flags = file.ReadUInt32LE();
                }
                else
                {
                    tile.Flags = file.ReadInt64LE();
                }
                tile.Weight = file.ReadInt8();
                tile.Layer = file.ReadInt8();
                tile.Count = file.ReadInt32LE();
                tile.AnimID = file.ReadInt16LE();
                tile.Hue = file.ReadInt16LE();
                tile.LightIndex = file.ReadInt16LE();
                tile.Height = file.ReadInt8();
                file.ReadBuffer(tile.Name);
            }
        }
    }
}

#if defined(XUO_EMSC)
// web: the idx tables are file-backed - read each block through the windowed
// reader instead of walking a mapped image. All legacy idx blocks share the
// 12-byte IndexBlock layout (position, size, kind data), so one reader serves
// every table; Address bakes as a file offset (base 0).
static void MulReadIndexFileWindowed(
    size_t indexMaxCount,
    const std::function<CIndexObject *(int index)> &getIdxObj,
    CMappedFile &idxFile,
    size_t tableOffset)
{
    if (!idxFile.Loaded())
    {
        return;
    }
    // perf: one stub lookup per file (the whole loose file stubs as one)
    const bool file_stubbed = vfs_file_is_stubbed_path(idxFile.Path());
    for (int i = 0; i < (int)indexMaxCount; i++)
    {
        CIndexObject *obj = getIdxObj((int)i);
        IndexBlock block{};
        idxFile.Seek(tableOffset + size_t(i) * sizeof(IndexBlock));
        idxFile.ReadDataLE((uint8_t *)&block, sizeof(block));
        obj->ReadIndexFile(0, &block);
        obj->Stubbed = file_stubbed ? 1 : 0;
    }
}
#endif // XUO_EMSC

void CFileManager::LoadIndexFiles()
{
    Info(Data, "loading indexes");

#if defined(XUO_EMSC)
    // stream-file lane: index files the plan keeps as streamable metadata are
    // boot-time tables (the index objects snapshot their entries once below)
    // - demand them now (blocking-with-retry, same contract as verdata) and
    // map the streamed result before the table walk
    if (!m_TextureIdx.Loaded() && vfs_stream_file_available("texidx.mul"))
    {
        if (vfs_stream_file_ensure("texidx.mul"))
        {
            m_TextureIdx.Load(UOFilePath("texidx.mul"));
        }
    }
    if (!m_MultiIdx.Loaded() && vfs_stream_file_available("multi.idx"))
    {
        if (vfs_stream_file_ensure("multi.idx"))
        {
            m_MultiIdx.Load(UOFilePath("multi.idx"));
        }
    }
#endif

#if defined(XUO_EMSC)
    // web: the idx files are file-backed - walk them through the windowed
    // reader; Address bakes as a file offset into the (also file-backed) mul
    const bool artMulOpen = m_ArtMul.Loaded();
    const bool gumpMulOpen = m_GumpMul.Loaded();
    const bool soundMulOpen = m_SoundMul.Loaded();
    const bool multiMulOpen = m_MultiMul.Loaded();
    const size_t landBlocks = g_Data.m_Land.size();
#else
    auto *LandArtPtr = (ArtIdxBlock *)m_ArtIdx.Start;
    auto *StaticArtPtr =
        (ArtIdxBlock *)((size_t)m_ArtIdx.Start + (g_Data.m_Land.size() * sizeof(ArtIdxBlock)));
    auto *GumpArtPtr = (GumpIdxBlock *)m_GumpIdx.Start;
    auto *TexturePtr = (TexIdxBlock *)m_TextureIdx.Start;
    auto *MultiPtr = (MultiIdxBlock *)m_MultiIdx.Start;
    auto *SoundPtr = (SoundIdxBlock *)m_SoundIdx.Start;
    auto *LightPtr = (LightIdxBlock *)m_LightIdx.Start;
    const bool artMulOpen = m_ArtMul.Start != nullptr;
    const bool gumpMulOpen = m_GumpMul.Start != nullptr;
    const bool soundMulOpen = m_SoundMul.Start != nullptr;
    const bool multiMulOpen = m_MultiMul.Start != nullptr;
#endif

#if defined(XUO_EMSC)
    if (m_MultiCollection.Loaded())
#else
    if (m_MultiCollection.Start != nullptr)
#endif
    {
        g_Index.m_MultiIndexCount = MAX_MULTI_DATA_INDEX_COUNT;
    }
    else
    {
        g_Index.m_MultiIndexCount = (int)(m_MultiIdx.Size / sizeof(MultiIdxBlock));
        if (g_Index.m_MultiIndexCount > MAX_MULTI_DATA_INDEX_COUNT)
        {
            g_Index.m_MultiIndexCount = MAX_MULTI_DATA_INDEX_COUNT;
        }
    }

    int maxGumpsCount = (int)(
#if defined(XUO_EMSC)
        !m_GumpIdx.Loaded() ? (int)MAX_GUMP_DATA_INDEX_COUNT
                            : m_GumpIdx.Size / sizeof(GumpIdxBlock)
#else
        m_GumpIdx.Start == nullptr ? (int)MAX_GUMP_DATA_INDEX_COUNT
                                   : (m_GumpIdx.End - m_GumpIdx.Start) / sizeof(GumpIdxBlock)
#endif
    );
    if (artMulOpen)
    {
#if defined(XUO_EMSC)
        MulReadIndexFileWindowed(
            MAX_LAND_DATA_INDEX_COUNT,
            [&](int i) { return &g_Index.m_Land[i]; },
            m_ArtIdx,
            0);
        MulReadIndexFileWindowed(
            g_Data.m_Static.size(),
            [&](int i) { return &g_Index.m_Static[i]; },
            m_ArtIdx,
            landBlocks * sizeof(IndexBlock));
#else
        MulReadIndexFile(
            MAX_LAND_DATA_INDEX_COUNT,
            [&](int i) { return &g_Index.m_Land[i]; },
            (size_t)m_ArtMul.Start,
            LandArtPtr,
            [&LandArtPtr]() { return ++LandArtPtr; });
        MulReadIndexFile(
            g_Data.m_Static.size(),
            [&](int i) { return &g_Index.m_Static[i]; },
            (size_t)m_ArtMul.Start,
            StaticArtPtr,
            [&StaticArtPtr]() { return ++StaticArtPtr; });
#endif
    }
    else
    {
        UopReadIndexFile(
            MAX_LAND_DATA_INDEX_COUNT,
            [&](int i) { return &g_Index.m_Land[i]; },
            "artLegacyMUL",
            8,
            ".tga",
            m_ArtLegacyMUL);
        UopReadIndexFile(
            g_Data.m_Static.size() + MAX_LAND_DATA_INDEX_COUNT,
            [&](int i) { return &g_Index.m_Static[i - MAX_LAND_DATA_INDEX_COUNT]; },
            "artLegacyMUL",
            8,
            ".tga",
            m_ArtLegacyMUL,
            MAX_LAND_DATA_INDEX_COUNT);
    }

    if (soundMulOpen)
    {
#if defined(XUO_EMSC)
        MulReadIndexFileWindowed(
            MAX_SOUND_DATA_INDEX_COUNT,
            [&](int i) { return &g_Index.m_Sound[i]; },
            m_SoundIdx,
            0);
#else
        MulReadIndexFile(
            MAX_SOUND_DATA_INDEX_COUNT,
            [&](int i) { return &g_Index.m_Sound[i]; },
            (size_t)m_SoundMul.Start,
            SoundPtr,
            [&SoundPtr]() { return ++SoundPtr; });
#endif
    }
    else
    {
        UopReadIndexFile(
            MAX_SOUND_DATA_INDEX_COUNT,
            [&](int i) { return &g_Index.m_Sound[i]; },
            "soundLegacyMUL",
            8,
            ".dat",
            m_SoundLegacyMUL);
    }

    if (gumpMulOpen)
    {
#if defined(XUO_EMSC)
        MulReadIndexFileWindowed(
            maxGumpsCount, [&](int i) { return &g_Index.m_Gump[i]; }, m_GumpIdx, 0);
#else
        MulReadIndexFile(
            maxGumpsCount,
            [&](int i) { return &g_Index.m_Gump[i]; },
            (size_t)m_GumpMul.Start,
            GumpArtPtr,
            [&GumpArtPtr]() { return ++GumpArtPtr; });
#endif
    }
    else
    {
        UopReadIndexFile(
            maxGumpsCount,
            [&](int i) { return &g_Index.m_Gump[i]; },
            "gumpartLegacyMUL",
            8,
            ".tga",
            m_GumpartLegacyMUL);
    }

#if defined(XUO_EMSC)
    // web: the texture/light idx tables are file-backed; the entries keep the
    // relative file offset (base 0) whichever lane serves the mul at read time
    MulReadIndexFileWindowed(
        m_TextureIdx.Size / sizeof(TexIdxBlock),
        [&](int i) { return &g_Index.m_Texture[i]; },
        m_TextureIdx,
        0);
    MulReadIndexFileWindowed(
        MAX_LIGHTS_DATA_INDEX_COUNT,
        [&](int i) { return &g_Index.m_Light[i]; },
        m_LightIdx,
        0);
#else
    MulReadIndexFile(
        m_TextureIdx.Size / sizeof(TexIdxBlock),
        [&](int i) { return &g_Index.m_Texture[i]; },
        (size_t)m_TextureMul.Start,
        TexturePtr,
        [&TexturePtr]() { return ++TexturePtr; });
    MulReadIndexFile(
        MAX_LIGHTS_DATA_INDEX_COUNT,
        [&](int i) { return &g_Index.m_Light[i]; },
        (size_t)m_LightMul.Start,
        LightPtr,
        [&LightPtr]() { return ++LightPtr; });
#endif

    if (multiMulOpen)
    {
#if defined(XUO_EMSC)
        MulReadIndexFileWindowed(
            g_Index.m_MultiIndexCount,
            [&](int i) { return &g_Index.m_Multi[i]; },
            m_MultiIdx,
            0);
#else
        MulReadIndexFile(
            g_Index.m_MultiIndexCount,
            [&](int i) { return &g_Index.m_Multi[i]; },
            (size_t)m_MultiMul.Start,
            MultiPtr,
            [&MultiPtr]() { return ++MultiPtr; });
#endif
    }
#if defined(XUO_EMSC)
    else if (vfs_stream_file_available("multi.mul"))
    {
        // stream-file lane: multi.mul is streamable metadata and not mapped.
        // The index entries keep the RELATIVE file offset as their address
        // (base 0); the multi consumers resolve windows through the registry
        // at read time (vfs_stream_read_multi), null while the stream is cold.
        Info(Data, "multi.mul left to the stream-file lane");
        MulReadIndexFileWindowed(
            g_Index.m_MultiIndexCount,
            [&](int i) { return &g_Index.m_Multi[i]; },
            m_MultiIdx,
            0);
    }
#endif
    else
    {
        CUopMappedFile &file = m_MultiCollection;
        for (const auto /*&[hash, block]*/ &kvp : file.m_MapByHash)
        {
            //const auto hash = kvp.first;
            const auto block = kvp.second;
            std::vector<uint8_t> data = file.GetData(block);
            if (data.empty())
            {
                continue;
            }

            CDataReader reader(&data[0], data.size());
            uint32_t id = reader.ReadUInt32LE();
            if (id < MAX_MULTI_DATA_INDEX_COUNT)
            {
                CIndexMulti &index = g_Index.m_Multi[id];
#if defined(XUO_EMSC)
                // file-backed pack: the address is the payload's file offset
                index.Address = size_t(block->Offset + block->MetadataSize);
#else
                index.Address = size_t(file.Start + block->Offset + block->MetadataSize);
#endif
                index.DataSize = block->DecompressedSize;
                index.UopBlock = block;
                //index.ID = -1;
                index.Count = reader.ReadUInt32LE();
            }
        }
        //UopReadIndexFile(g_Index.m_MultiIndexCount, [&](int i){ return &g_Index.m_Multi[i]; }, "MultiCollection", 6, ".bin", m_MultiCollection);
    }
}

void CFileManager::MulReadIndexFile(
    size_t indexMaxCount,
    const std::function<CIndexObject *(int index)> &getIdxObj,
    size_t address,
    IndexBlock *ptr,
    const std::function<IndexBlock *()> &getNewPtrValue)
{
    // perf: one stub lookup per file (the whole loose file stubs as one)
    const bool file_stubbed = vfs_file_is_stubbed(reinterpret_cast<const uint8_t *>(address));
    for (int i = 0; i < (int)indexMaxCount; i++)
    {
        CIndexObject *obj = getIdxObj((int)i);
        obj->ReadIndexFile(address, ptr);
        obj->Stubbed = file_stubbed ? 1 : 0;
        ptr = getNewPtrValue();
    }
}

// web punctual map access: fetches the map group asset behind a CIndexMap
// entry (LRU-backed ranged GET) and returns a pointer into it, valid until
// the next punctual fetch. Native builds read through the mapped pack.

// a map group holds at most 4096 blocks of sizeof(MAP_BLOCK) each (the last
// group of a facet may hold fewer). A plan entry claiming a larger payload
// is a corrupt part-manifest record: fetching it would block the client
// thread on a multi-megabyte transfer that no reader can use.
#if defined(XUO_EMSC)
static constexpr uint32_t vfsMapGroupMaxBytes = uint32_t(4096 * sizeof(MAP_BLOCK)) + 4096;

// the bytes a punctual fetch transfers for this entry ([ml] + stored or
// compressed payload)
static inline bool vfsMapGroupSizeValid(const UopFileEntry &entry)
{
    const uint32_t transfer =
        entry.Flags == 1 ? entry.CompressedSize : entry.DecompressedSize;
    return entry.DecompressedSize >= sizeof(MAP_BLOCK) && transfer <= vfsMapGroupMaxBytes;
}
#endif

bool uo_animation_group_healed(AnimationState anim, const UopFileEntry *block)
{
    if (block == nullptr || block->Hash == 0)
    {
        return false;
    }
#if defined(XUO_EMSC)
    // web: file-backed packs keep no mapping address - heal by uop hash
    (void)anim;
    return vfs_refresh_block_hash(block->Hash);
#else
    auto &direction = g_Index.m_Anim[anim.Graphic].Groups[anim.Group].Direction[anim.Direction];
    const auto *base = g_FileManager.m_AnimationFrame[direction.FileIndex].Start;
    if (base == nullptr)
    {
        return false;
    }
    return vfs_refresh_block(base + block->Offset);
#endif
}

// sound block data resolver (CreateWaveFile's platform split): native keeps
// the raw mapped index pointer (the mapping is the whole file, the trap
// resolves ranges on fault); web fetches the real block through the punctual
// layer (the pack materializes as a table-only skeleton there) or reads the
// file-backed classic sound mul through the windowed reader. `fetched` keeps
// the payload alive for the caller's scope; blockSize becomes the payload
// size. Null = fetch failed (the caller warns/skips).
const uint8_t *uo_sound_block_data(
    CIndexSound &is, std::vector<uint8_t> &fetched, size_t &blockSize)
{
#if !defined(XUO_EMSC)
    (void)fetched;
    blockSize = is.DataSize;
    return reinterpret_cast<const uint8_t *>(is.Address);
#else
    blockSize = is.DataSize;
    if (is.UopBlock != nullptr)
    {
        fetched = g_FileManager.m_SoundLegacyMUL.GetData(is.UopBlock);
        if (fetched.size() < sizeof(SOUND_BLOCK))
        {
            return nullptr;
        }
        blockSize = fetched.size();
        return fetched.data();
    }
    if (is.UopHash != 0 && vfs_asset_read(is.UopHash, fetched) &&
        fetched.size() >= sizeof(SOUND_BLOCK))
    {
        // planned index (no table entry): the whole block by hash
        blockSize = fetched.size();
        return fetched.data();
    }
    if (is.UopBlock == nullptr && is.UopHash == 0 && g_FileManager.m_SoundMul.FileBacked &&
        g_FileManager.m_SoundMul.Loaded())
    {
        // classic MUL sound: the file is file-backed - read through the
        // windowed reader (Address is the payload's file offset)
        fetched.resize(is.DataSize);
        g_FileManager.m_SoundMul.Seek(is.Address);
        g_FileManager.m_SoundMul.ReadDataLE(fetched.data(), is.DataSize);
        if (fetched.size() < sizeof(SOUND_BLOCK))
        {
            return nullptr;
        }
        blockSize = fetched.size();
        return fetched.data();
    }
    return nullptr; // planned but unfetchable (web): no data to decode
#endif
}

const MAP_BLOCK *vfs_index_map_block(const CIndexMap *index)
{
    if (index == nullptr)
        return nullptr;
#if !defined(XUO_EMSC)
    // native: the mapping is the whole file - the entry's address IS the
    // block (the read guard checks MapAddress != 0)
    return reinterpret_cast<const MAP_BLOCK *>(index->MapAddress);
#else
    if (index->WebMapInPatch != 0)
    {
        // map-diff lane (the terrain counterpart of the statics patch lane):
        // the block was patched by mapdif<map>.mul - a loose, materialized
        // file - so the bytes serve through a plain windowed read at the
        // offset ApplyPatches baked (no fetch pool involved). The scratch is
        // zeroed first: a short read must never serve the previous block's
        // bytes, and an all-zero result trips the caller's zeroed-payload
        // rejection instead of drawing corrupt terrain. Valid until the next
        // read on this thread (the statics lane contract).
        const int map = index->WebMapStreamFile;
        if (map >= MAX_MAPS_COUNT || !g_FileManager.m_MapDif[map].Loaded())
        {
            return nullptr;
        }
        auto &dif = g_FileManager.m_MapDif[map];
        if (uint64_t(index->WebMapDifOffset) + sizeof(MAP_BLOCK) > uint64_t(dif.Size))
        {
            return nullptr; // truncated dif: out-of-range entry, no data
        }
        static thread_local MAP_BLOCK tls_map_patch_block{};
        memset(&tls_map_patch_block, 0, sizeof(MAP_BLOCK));
        dif.Seek(size_t(index->WebMapDifOffset));
        dif.ReadDataLE((uint8_t *)&tls_map_patch_block, sizeof(MAP_BLOCK));
        return &tls_map_patch_block;
    }
    if (index->WebMapStreamFile != 0xFF)
    {
        // classic MUL lane (file-backed reads): the block lives at a file
        // offset in map<map>.mul (MapAddress carries the offset and doubles
        // as the non-zero presence marker the callers check). The mul may
        // be a stream-on-demand source - the windowed read below waits out
        // the stream lane for its span (bounded) or serves no block.
        const int map = index->WebMapStreamFile;
        if (map >= MAX_MAPS_COUNT || !g_FileManager.m_MapMul[map].Loaded())
        {
            return nullptr;
        }
        auto &mul = g_FileManager.m_MapMul[map];
        if (uint64_t(index->MapAddress) + sizeof(MAP_BLOCK) > uint64_t(mul.Size))
        {
            return nullptr; // out-of-range entry: no data
        }
        static thread_local MAP_BLOCK tls_map_mul_block{};
        memset(&tls_map_mul_block, 0, sizeof(MAP_BLOCK));
        mul.Seek(size_t(index->MapAddress));
        mul.ReadDataLE((uint8_t *)&tls_map_mul_block, sizeof(MAP_BLOCK));
        return &tls_map_mul_block;
    }
    if (index->WebMapGroupHash == 0)
        return nullptr;
    // web map groups stream through the async fetch pool: serve only warm
    // bytes (LRU / blob store, never the network). A cold group would fault
    // to a punctual ranged GET here - a synchronous WAN transfer on the
    // calling thread - and the callers sit in packet dispatch (0x1B
    // EnterWorld Init), the per-frame Init pass, the radar and the walking
    // path: on a cold cache every read parked the frame for the whole
    // transfer, crawling the client to ~0.1fps with a black world and
    // starving the login handshake behind dispatch. A miss enqueues the
    // group into the background pool instead and reports no data; the
    // per-frame Init pass (and every other reader) retries and picks the
    // group up when the blob lands in the store, so terrain and radar
    // populate progressively while frames keep running.
    //
    // The decoded group payload is memoized BELOW at this boundary: terrain
    // probes every neighbor cell of all 64 tiles per map block (GetLandZ),
    // and the LRU holds the compressed transfer, so a memo-less read
    // re-inflates the whole group every time - measured ~3.8-7.6s of frame
    // time PER streamed block (one LoadBlock per frame => a frozen canvas at
    // ~1 frame / 5s right after entering the world). The memo is
    // deliberately kept out of the shared block LRU (raw-transfer semantics
    // for every other reader) and holds the decoded bytes alive so the
    // returned MAP_BLOCK pointer stays valid for the reader - without it the
    // pointer aliased a temporary that died at return.
    static std::mutex s_group_memo_mutex;
    // 32 direct-mapped slots: the hot set is the 3x3 block neighborhood
    // (9 groups) plus the walking/radar look-ahead; collisions merely
    // re-decode (identical to the memo-less path), never stall
    constexpr size_t XUO_GROUP_MEMO_SLOTS = 32;
    struct xuoGroupMemoSlot
    {
        uint64_t hash = 0;
        std::shared_ptr<const std::vector<uint8_t>> decoded;
    };
    static std::array<xuoGroupMemoSlot, XUO_GROUP_MEMO_SLOTS> s_group_memo;
    const size_t memoSlot = size_t(index->WebMapGroupHash) % XUO_GROUP_MEMO_SLOTS;
    std::shared_ptr<const std::vector<uint8_t>> payload;
    {
        std::lock_guard<std::mutex> lock(s_group_memo_mutex);
        auto &slot = s_group_memo[memoSlot];
        if (slot.hash == index->WebMapGroupHash && slot.decoded != nullptr)
        {
            payload = slot.decoded;
        }
    }
    if (payload == nullptr)
    {
        auto decoded = vfs_asset_block_payload_warm(index->WebMapGroupHash, nullptr, true);
        if (decoded == nullptr)
        {
            vfs_asset_block_enqueue(index->WebMapGroupHash);
            return nullptr;
        }
        payload = std::const_pointer_cast<const std::vector<uint8_t>>(decoded);
        std::lock_guard<std::mutex> lock(s_group_memo_mutex);
        auto &slot = s_group_memo[memoSlot];
        slot.hash = index->WebMapGroupHash;
        slot.decoded = payload;
    }
    const size_t block = size_t(index->WebMapGroupBlock);
    // the group payload holds 4096 consecutive blocks; seek the one this
    // entry covers (native reads base + groupOffset + block * sizeof). An
    // oversized payload means a corrupt plan entry slipped through - refuse
    // it rather than trusting the bytes
    if (payload->size() > vfsMapGroupMaxBytes || payload->size() < (block + 1) * sizeof(MAP_BLOCK))
    {
        return nullptr;
    }
    return reinterpret_cast<const MAP_BLOCK *>(payload->data() + block * sizeof(MAP_BLOCK));
#endif
}

// classic map file presence, platform-split: native answers from the mapped
// files; web also accepts the stream-file lane (plan-streamable staidx/
// statics metadata, custom shards)
#if defined(XUO_EMSC)
static const char *statics_stream_name(int map)
{
    static char name[16];
    snprintf(name, sizeof(name), "statics%i.mul", map);
    return name;
}

static const char *staidx_stream_name(int map)
{
    static char name[16];
    snprintf(name, sizeof(name), "staidx%i.mul", map);
    return name;
}
#endif // XUO_EMSC

bool vfs_map_files_present(int map)
{
    if (map < 0 || map >= MAX_MAPS_COUNT)
    {
        return false;
    }
    auto &mgr = g_FileManager;
#if defined(XUO_EMSC)
    const bool idx =
        mgr.m_StaticIdx[map].Loaded() || vfs_stream_file_available(staidx_stream_name(map));
    const bool mul =
        mgr.m_StaticMul[map].Loaded() || vfs_stream_file_available(statics_stream_name(map));
    return idx && mul;
#else
    return mgr.m_StaticIdx[map].Start != nullptr && mgr.m_StaticMul[map].Start != nullptr;
#endif
}

#if defined(XUO_EMSC)
// stream-file statics lane: when a plan keeps the classic statics muls as
// streamable metadata (custom shards ship bigger ones), block table entries
// capture their statics position instead of a mapped address and this
// accessor serves the bytes as registry windows. With the file-backed reads
// the same entry shape serves the materialized case: the position resolves
// through a windowed read of the statics (or map-diff staDif) store file.
// The returned block is valid until the next read on this thread.
static std::vector<STATICS_BLOCK> &tls_statics_scratch()
{
    static thread_local std::vector<STATICS_BLOCK> scratch;
    return scratch;
}
#endif

const STATICS_BLOCK *vfs_index_statics_block(const CIndexMap *index)
{
    if (index == nullptr)
    {
        return nullptr;
    }
#if !defined(XUO_EMSC)
    // native: the mapped statics mul backs the entry's address directly
    return reinterpret_cast<const STATICS_BLOCK *>(index->StaticAddress);
#else
    auto &mgr = g_FileManager;
    const int map = index->WebStaticsStreamFile;
    if (index->WebStaticsInPatch != 0)
    {
        // map-diff lane: the entry's statics live in staDif<map>.mul at the
        // (file-relative) StaticAddress captured by ApplyPatches
        if (map >= MAX_MAPS_COUNT || !mgr.m_StaDif[map].Loaded())
        {
            // a bad entry must not leave the previous read's bytes reachable:
            // drop the scratch so the failure can only ever yield no statics
            tls_statics_scratch().clear();
            return nullptr;
        }
        auto &scratch = tls_statics_scratch();
        scratch.resize(index->StaticCount);
        // zero before the read: a failed/short read (out-of-range entry,
        // truncated dif) serves zeros - every consumer filters Color 0 - so
        // a bad idx draws no statics instead of the previous block's window
        if (!scratch.empty())
        {
            memset(scratch.data(), 0, scratch.size() * sizeof(STATICS_BLOCK));
        }
        if (!mgr.m_StaDif[map].Seek(size_t(index->StaticAddress)))
        {
            return nullptr; // offset past the dif: no statics (native guard parity)
        }
        mgr.m_StaDif[map].ReadDataLE(
            (uint8_t *)scratch.data(), index->StaticCount * sizeof(STATICS_BLOCK));
        return scratch.data();
    }
    if (map != 0xFF && index->WebStaticsBytes != 0)
    {
        if (map >= 0 && map < MAX_MAPS_COUNT && mgr.m_StaticMul[map].Loaded())
        {
            // file-backed classic statics mul: resolve through the windowed
            // reader (one bounded read per block visit). Zero the scratch
            // first - a failed/short read (out-of-range entry, truncated
            // mul) must serve zeros, not the previous block's bytes
            auto &scratch = tls_statics_scratch();
            const uint32_t count = index->WebStaticsBytes / sizeof(STATICS_BLOCK);
            scratch.resize(count);
            if (!scratch.empty())
            {
                memset(scratch.data(), 0, scratch.size() * sizeof(STATICS_BLOCK));
            }
            mgr.m_StaticMul[map].Seek(index->WebStaticsOffset);
            mgr.m_StaticMul[map].ReadDataLE((uint8_t *)scratch.data(), index->WebStaticsBytes);
            return scratch.data();
        }
        // stream lane: the entry captured its statics position at table build
        const uint8_t *window = vfs_stream_file_read(
            statics_stream_name(map), index->WebStaticsOffset, index->WebStaticsBytes);
        return reinterpret_cast<const STATICS_BLOCK *>(window);
    }
    return nullptr;
#endif
}

#if defined(XUO_EMSC)
bool vfs_stream_texmaps_windowed()
{
    return !g_FileManager.m_TextureMul.Loaded() && vfs_stream_file_available("texmaps.mul");
}

const uint8_t *vfs_stream_read_texmaps(size_t offset, uint32_t size)
{
    if (!vfs_stream_texmaps_windowed())
    {
        return nullptr;
    }
    return vfs_stream_file_read("texmaps.mul", offset, size);
}

bool vfs_stream_multi_windowed()
{
    return !g_FileManager.m_MultiMul.Loaded() && vfs_stream_file_available("multi.mul");
}

const uint8_t *vfs_stream_read_multi(size_t offset, uint32_t size)
{
    if (!vfs_stream_multi_windowed())
    {
        return nullptr;
    }
    return vfs_stream_file_read("multi.mul", offset, size);
}
#endif // XUO_EMSC

void CFileManager::UopReadIndexFile(
    size_t indexMaxCount,
    const std::function<CIndexObject *(int)> &getIdxObj,
    const char *uopFileName,
    int padding,
    const char *extesion,
    CUopMappedFile &uopFile,
    int startIndex)
{
    astr_t p = uopFileName;
    std::transform(p.begin(), p.end(), p.begin(), ::tolower);

    bool isGump = (astr_t("gumpartlegacymul") == p);
    char basePath[100];
    snprintf(basePath, sizeof(basePath), "build/%s/%%0%ii%s", p.c_str(), padding, extesion);

    // perf: one plan-file resolution per pack - the per-entry stub check
    // below is a single state read instead of a hash lookup + plan walk
#if defined(XUO_EMSC)
    // web: file-backed packs have no mapping base to resolve - the path (the
    // pack's managed install path) identifies the plan file instead
    const size_t state_base = vfs_file_state_base_path(uopFile.Path());
#else
    const size_t state_base = vfs_file_state_base(uopFile.Start);
#endif

    for (int i = startIndex; i < (int)indexMaxCount; i++)
    {
        char filename[200];
        snprintf(filename, sizeof(filename), basePath, (int)i);

        auto block = uopFile.GetAsset(filename);
        if (block == nullptr && state_base != SIZE_MAX)
        {
            // streamed installs: the block may not be materialized yet (its
            // on-disk table entry is a skeleton, Offset == 0, skipped by
            // UopLoadFile). The plan still fixes the block's bytes: bake the
            // planned address so reads fault into the trap and stream on
            // demand (holes keep Address == 0, the nodraw-banned semantics)
            uint32_t ph = 0, sh = 0;
            hashlittle2(filename, strlen(filename), &ph, &sh);
            uint64_t offset = 0;
            uint32_t size = 0;
#if defined(XUO_EMSC)
            if (!vfs_asset_by_hash_planned(UOP_HASH(sh, ph), &offset, &size))
                continue;
#else
            if (!vfs_asset_by_hash(uopFile.Start, UOP_HASH(sh, ph), &offset, &size))
                continue;
#endif
            CIndexObject *obj = getIdxObj((int)i);
#if defined(XUO_EMSC)
            // file-backed pack: the baked address is the payload's file offset
            obj->Address = offset;
#else
            obj->Address = uintptr_t(uopFile.Start) + offset;
#endif
            obj->DataSize = size;
            obj->UopBlock = nullptr;
            obj->Stubbed = vfs_asset_is_stubbed(UOP_HASH(sh, ph)) ? 1 : 0;
            continue;
        }
        if (block == nullptr)
        {
            continue;
        }

        {
            CIndexObject *obj = getIdxObj((int)i);
#if defined(XUO_EMSC)
            // file-backed pack: the baked address is the payload's file offset
            obj->Address = size_t(block->Offset + block->MetadataSize);
#else
            obj->Address = uintptr_t(uopFile.Start + block->Offset + block->MetadataSize);
#endif
            obj->DataSize = block->DecompressedSize;
            obj->UopBlock = block;
            //obj->ID = -1;
            obj->Stubbed = 0;
            if (state_base != SIZE_MAX)
            {
                // the state DB is in plan order while the index walks by
                // name: ask by hash instead of assuming the orders agree
                uint32_t ph = 0, sh = 0;
                hashlittle2(filename, strlen(filename), &ph, &sh);
                obj->Stubbed = vfs_asset_is_stubbed(UOP_HASH(sh, ph)) ? 1 : 0;
            }

            if (isGump)
            {
                // stored entries carry [width][height] in the first payload
                // words; compressed entries (flags 1/3) only reveal them after
                // decoding, which the gump read path does on first use
                if (block->Flags == 0)
                {
#if defined(XUO_EMSC)
                    if (state_base != SIZE_MAX)
                    {
                        // web: the pack is a table-only skeleton - the payload
                        // bytes live in the fetch layer and the virtual table
                        // offset reads the mapping's zero page. Keep the block
                        // (its hash drives the punctual fetch) with Address 0;
                        // the dims resolve punctually on first use
                        obj->Address = 0;
                        obj->DataSize = 0;
                    }
                    else
#endif
                    {
                        uopFile.ResetPtr();
                        uopFile.Move(checked_cast<intptr_t>(block->Offset + block->MetadataSize));

                        const uint32_t width = uopFile.ReadUInt32LE();
                        const uint32_t height = uopFile.ReadUInt32LE();

                        constexpr uint32_t maxGumpDimension = 2048;
                        if (width > 0 && width <= maxGumpDimension && height > 0 && height <= maxGumpDimension)
                        {
                            obj->Address += 8;
                            obj->DataSize -= 8;
                            obj->Width = int32_t(width);
                            obj->Height = int32_t(height);
                        }
                        else
                        {
                            Warning(
                                Data,
                                "gump %i: unsupported payload layout (w=%u h=%u), entry ignored",
                                i,
                                width,
                                height);
                            obj->Address = 0;
                            obj->DataSize = 0;
                            obj->UopBlock = nullptr;
                        }
                    }
                }
            }
        }
    }
}

UopAnimationHeader CFileManager::UopReadAnimationHeader()
{
    UopAnimationHeader hdr;
    hdr.Format = ReadUInt32LE();
    hdr.Version = ReadUInt32LE();
    hdr.DecompressedSize = ReadUInt32LE();
    hdr.AnimationId = ReadUInt32LE();
    hdr.Unk1 = ReadUInt32LE();
    hdr.Unk2 = ReadUInt32LE();
    hdr.Unk3 = ReadInt16LE();
    hdr.Unk4 = ReadInt16LE();
    hdr.HeaderSize = ReadUInt32LE();
    hdr.FrameCount = ReadUInt32LE();
    hdr.Offset = ReadUInt32LE();
    Ptr = Start + hdr.Offset;
    return hdr;
}

UopAnimationFrame CFileManager::UopReadAnimationFrame()
{
    UopAnimationFrame frame;
    frame.DataStart = Ptr;
    frame.GroupId = ReadInt16LE();
    frame.FrameId = ReadInt16LE();
    frame.Unk1 = ReadUInt32LE();
    frame.Unk2 = ReadUInt32LE();
    frame.PixelDataOffset = ReadUInt32LE();
    return frame;
}

std::vector<UopAnimationFrame> CFileManager::UopReadAnimationFramesData()
{
    auto header = UopReadAnimationHeader();
    std::vector<UopAnimationFrame> data;
    data.reserve(header.FrameCount);
    for (uint32_t i = 0; i < header.FrameCount; i++)
    {
        data.emplace_back(UopReadAnimationFrame());
    }
    return data;
}

void CFileManager::UopReadAnimationFrameInfo(
    AnimationFrameInfo &result,
    AnimationDirection &direction,
    const UopFileEntry *block,
    bool isCorpse,
    const AnimationState &anim,
    uint8_t frameIndex)
{
    if (block == nullptr || block->Hash == 0)
    {
        return;
    }

    std::vector<uint8_t> scratchBuffer;
    size_t scratchSize = block->DecompressedSize;
    if (block->Flags == 3)
    {
        if (!UopDecompressBlockBwt(block, scratchBuffer, direction.FileIndex))
        {
            return;
        }
        scratchSize = scratchBuffer.size();
    }
    else
    {
        scratchBuffer.reserve(block->DecompressedSize);
        if (!UopDecompressBlock(block, scratchBuffer.data(), direction.FileIndex))
        {
            return;
        }
    }
    // FIXME: CFileManager SHOULD not be a DataReader! In fact, no class need to be. Clean up!
    SetData(scratchBuffer.data(), scratchSize);
    const auto header = UopReadAnimationHeader();
    // frame records carry their (group, frame) ids: search for the requested
    // one (dimensions are per record) and fall back to the first record when
    // the pack has no entry for it
    UopAnimationFrame frame = UopReadAnimationFrame();
    // frame ids are 1-based and sequential across the stored directions
    const uint32_t perDirection =
        header.FrameCount != 0 ? header.FrameCount / MAX_MOBILE_DIRECTIONS : 0;
    const uint16_t wantFrameId =
        uint16_t(perDirection != 0 ? anim.Direction * perDirection + frameIndex + 1 : 1);
    for (uint32_t i = 1; i < header.FrameCount; i++)
    {
        auto candidate = UopReadAnimationFrame();
        if (candidate.FrameId == wantFrameId)
        {
            frame = candidate;
            break;
        }
    }
    Ptr = frame.DataStart + frame.PixelDataOffset + PALETTE_SIZE;
    // corrupt/truncated block hardening: validate before dereferencing (a
    // garbage offset used to trap the heap here)
    if (
        frame.DataStart == nullptr || frame.DataStart < scratchBuffer.data() ||
        Ptr + sizeof(AnimationFrameInfo) > scratchBuffer.data() + scratchSize)
    {
        return;
    }
    auto frameInfo = (AnimationFrameInfo *)Ptr;
    // the client refuses zero-sized frames outright (silent no-draw)
    if (frameInfo->Width == 0 || frameInfo->Height == 0)
    {
        return;
    }
    result = *frameInfo;
    Move(sizeof(AnimationFrameInfo));
}

inline bool
CFileManager::UopReadAnimationFrames(const AnimationState &anim, LoadPixelData16Cb pLoadFunc)
{
    const auto block = uo_animation_group_get(anim);
    if (block == nullptr || block->Hash == 0)
    {
        return false;
    }

    std::vector<uint8_t> scratchBuffer;
    assert(anim.Group < MAX_ANIMATION_GROUPS_COUNT);
    auto &direction = g_Index.m_Anim[anim.Graphic].Groups[anim.Group].Direction[anim.Direction];
    size_t scratchSize = block->DecompressedSize;
    if (block->Flags == 3)
    {
        if (!UopDecompressBlockBwt(block, scratchBuffer, direction.FileIndex))
        {
            return false;
        }
        scratchSize = scratchBuffer.size();
    }
    else
    {
        scratchBuffer.reserve(block->DecompressedSize);
        if (!UopDecompressBlock(block, scratchBuffer.data(), direction.FileIndex))
        {
            return false;
        }
    }
    SetData(scratchBuffer.data(), scratchSize);

    const auto framesData = UopReadAnimationFramesData();

    // packs list frames as sequential FrameIds that may skip slots (sparse
    // frame ids); synthesize empty entries for the gaps so the per-direction
    // split below stays aligned with what the standard client computes
    std::vector<UopAnimationFrame> ordered;
    ordered.reserve(framesData.size() + 16);
    int lastFrameId = 1;
    for (const auto &fd : framesData)
    {
        while (int(fd.FrameId) - lastFrameId > 1)
        {
            lastFrameId += 1;
            UopAnimationFrame gap; // null DataStart == empty frame
            gap.FrameId = uint16_t(lastFrameId);
            ordered.push_back(gap);
        }
        ordered.push_back(fd);
        lastFrameId = fd.FrameId;
    }

    const int maxFrameCount = int(ordered.size());
    const int type = g_Index.m_Anim[anim.Graphic].Type;
    int frameCount = (maxFrameCount + MAX_MOBILE_DIRECTIONS / 2) / MAX_MOBILE_DIRECTIONS;
    if (type == AGT_EQUIPMENT)
    {
        // equipment animations always expose at least 10 frames
        frameCount = std::max(10, frameCount);
    }
    frameCount = std::max(1, std::min(frameCount, 0xFF));
    direction.FrameCount = uint8_t(frameCount);

    if (uo_animation_get(anim) != nullptr)
    {
        return true;
    }
    auto animation = uo_animation_create(anim);

    // corrupt/truncated block hardening: every frame offset below comes from
    // the (possibly garbage) block bytes - a bad offset used to walk the
    // palette/frame-header reads out of the scratch buffer and trap the whole
    // wasm heap ("memory access out of bounds") instead of degrading to a
    // missing frame
    const uint8_t *scratchBegin = scratchBuffer.data();
    const uint8_t *scratchEnd = scratchBegin + scratchSize;
    for (const auto &frameData : ordered)
    {
        const int frameDirection = (int(frameData.FrameId) - 1) / frameCount;
        if (frameDirection < anim.Direction)
        {
            continue;
        }
        if (frameDirection > anim.Direction)
        {
            break;
        }
        const int i = (int(frameData.FrameId) - 1) % frameCount;
        if (frameData.DataStart == nullptr)
        {
            continue;
        }
        if (frameData.DataStart < scratchBegin ||
            frameData.DataStart + frameData.PixelDataOffset + PALETTE_SIZE +
                    sizeof(AnimationFrameInfo) >
                scratchEnd)
        {
            Error(
                Data,
                "animation frame out of bounds (graphic %d group %d dir %d frame %d)",
                anim.Graphic,
                anim.Group,
                anim.Direction,
                i);
            continue;
        }

        Ptr = frameData.DataStart + frameData.PixelDataOffset;
        auto palette = (uint16_t *)Ptr;
        Move(PALETTE_SIZE);

        auto &frame = animation->Frames[i];
        LoadAnimationFrame(frame, palette, pLoadFunc);
    }
    return true;
}

void CFileManager::MulReadAnimationFrameInfo(
    AnimationFrameInfo &result, AnimationDirection &direction, uint8_t frameIndex, bool isCorpse)
{
    auto ptr = (uint8_t *)direction.Address;
    if (!direction.IsVerdata)
    {
        ptr = MulReadAnimationData(direction);
        if (ptr == nullptr || direction.Size < PALETTE_SIZE + sizeof(uint32_t))
        {
            return;
        }
    }
    SetData(ptr, direction.Size);

    Move(PALETTE_SIZE);
    uint8_t *dataStart = Ptr;
    int frameCount = ReadUInt32LE();
    if (frameCount > 0 && frameIndex >= frameCount)
    {
        frameIndex = 0;
    }

    if (frameIndex < frameCount)
    {
        uint32_t *frameOffset = (uint32_t *)Ptr;
        Ptr = dataStart + frameOffset[frameIndex];
        // corrupt index hardening: validate before dereferencing (a garbage
        // offset used to read outside the mapped data)
        if (Ptr == nullptr || Ptr + sizeof(AnimationFrameInfo) > End)
        {
            return;
        }
        auto frameInfo = (AnimationFrameInfo *)Ptr;
        result = *frameInfo;
    }
}

inline bool
CFileManager::MulReadAnimationFrames(const AnimationState &anim, LoadPixelData16Cb pLoadFunc)
{
    assert(anim.Group < MAX_ANIMATION_GROUPS_COUNT);
    auto &direction = g_Index.m_Anim[anim.Graphic].Groups[anim.Group].Direction[anim.Direction];
    auto ptr = (uint8_t *)direction.Address;
    if (!direction.IsVerdata)
    {
        ptr = MulReadAnimationData(direction);
        if (ptr == nullptr || direction.Size < PALETTE_SIZE + sizeof(uint32_t))
        {
            return false;
        }
    }
    SetData(ptr, direction.Size);

    uint16_t *palette = (uint16_t *)Start;
    Move(PALETTE_SIZE);

    uint8_t *dataStart = Ptr;
    uint32_t frameCount = ReadUInt32LE();
    // the count and its offset table come from the file: bound both against
    // the block data before indexing them, and clamp the stored per-direction
    // count to what the frame array can hold
    const size_t maxFrameCount = size_t(End - dataStart - 4) / sizeof(uint32_t);
    if (frameCount > maxFrameCount)
    {
        frameCount = uint32_t(maxFrameCount);
    }
    frameCount = std::min<uint32_t>(frameCount, 0xFF);
    uint32_t *frameOffset = (uint32_t *)Ptr;
    Ptr += frameCount * sizeof(uint32_t);
    //uint16_t color = g_Index.m_Anim[graphic].Color;

    direction.FrameCount = uint8_t(frameCount);
    if (uo_animation_get(anim) != nullptr)
    {
        return true;
    }
    auto animation = uo_animation_create(anim);

    for (uint32_t i = 0; i < frameCount; i++)
    {
        auto &frame = animation->Frames[i];
        if (frame.UserData != nullptr)
        {
            continue;
        }
        Ptr = dataStart + frameOffset[i];
        LoadAnimationFrame(frame, palette, pLoadFunc);
    }

    return true;
}

void CFileManager::LoadAnimationFrame(
    AnimationFrame &frame, uint16_t *palette, LoadPixelData16Cb pLoadFunc)
{
    // central bounds guard: callers hand out pointers computed from data that
    // can be garbage on the web streaming paths (an unlanded index block
    // yields a bogus direction.Address/Size); without this check the frame
    // header read below walks off the mapped data and traps the whole wasm
    // heap ("memory access out of bounds"), killing the client
    if (Ptr == nullptr || Ptr + sizeof(AnimationFrameInfo) > End)
    {
        Error(Data, "animation frame data out of bounds");
        return;
    }
    auto frameInfo = (AnimationFrameInfo *)Ptr;
    Move(sizeof(AnimationFrameInfo));

    frame.CenterX = frameInfo->CenterX;
    frame.CenterY = frameInfo->CenterY;
    if (frameInfo->Width == 0 || frameInfo->Height == 0)
    {
        Error(Data, "image data invalid (%d,%d)", frameInfo->Width, frameInfo->Height);
        return;
    }
    // corrupt/short data hardening: garbage dimensions (negative or absurd)
    // used to drive `pixels[block++]` far out of the pixel buffer below and
    // corrupt the heap / trap the wasm memory - degrade to a missing frame
    // instead. Legitimate UO animation frames are far smaller than this cap.
    if (
        frameInfo->Width < 0 || frameInfo->Height < 0 || frameInfo->Width > 1024 ||
        frameInfo->Height > 1024)
    {
        Error(Data, "image data out of range (%d,%d)", frameInfo->Width, frameInfo->Height);
        return;
    }

    const auto imageWidth = frameInfo->Width;
    const auto imageHeight = frameInfo->Height;
    const auto imageCenterX = frameInfo->CenterX;
    const auto imageCenterY = frameInfo->CenterY;
    const int textureSize = imageWidth * imageHeight;
    std::vector<uint16_t> pixels(textureSize, 0);
    if (pixels.size() != textureSize)
    {
        Error(Data, "couldn't allocate pixel data (%d bytes)", textureSize);
        return;
    }

    uint32_t header = ReadUInt32LE();
    while (header != 0x7FFF7FFF && !IsEOF())
    {
        const uint16_t runLength = (header & 0x0FFF);
        int x = (header >> 22) & 0x03FF;
        if ((x & 0x0200) != 0)
        {
            x |= 0xFFFFFE00;
        }

        int y = (header >> 12) & 0x03FF;
        if ((y & 0x0200) != 0)
        {
            y |= 0xFFFFFE00;
        }

        x += imageCenterX;
        y += imageCenterY + imageHeight;
        int block = (y * imageWidth) + x;
        for (int k = 0; k < runLength; k++)
        {
            const uint8_t paletteIndex = ReadUInt8();
            uint16_t val = palette[paletteIndex];
            if (val != 0)
            {
                val |= 0x8000;
            }
            // per-pixel bounds: a corrupt header/offset used to write out of
            // the pixel buffer (heap corruption / wasm trap)
            if (block >= 0 && block < textureSize)
            {
                pixels[block] = val;
            }
            block++;
        }
        header = ReadUInt32LE();
    }

    assert(pLoadFunc);
    assert(frame.UserData == nullptr);
    frame.UserData = pLoadFunc(imageWidth, imageHeight, pixels.data());
    if (frame.UserData != nullptr)
    {
    }
}

void CFileManager::LoadAnimationFrameInfo(
    AnimationFrameInfo &result, const AnimationState &anim, uint8_t frameIndex, bool isCorpse)
{
    assert(anim.Group < MAX_ANIMATION_GROUPS_COUNT);
    auto &direction = g_Index.m_Anim[anim.Graphic].Groups[anim.Group].Direction[0];
#if defined(XUO_EMSC)
    // web: source availability routing (see LoadAnimation). Legacy bodies
    // decode from the streamed anim.mul; the UOP AnimationFrame fallback
    // covers bodies the legacy set never carried (no anim.idx entry).
    if (direction.Size != 0)
    {
        MulReadAnimationFrameInfo(result, direction, frameIndex, isCorpse);
        if (result.Width != 0 || result.Height != 0)
        {
            return;
        }
    }
    UopReadAnimationFrameInfo(
        result, direction, uo_animation_group_get(anim), isCorpse, anim, frameIndex);
#else
    if (direction.Size != 0)
    {
        MulReadAnimationFrameInfo(result, direction, frameIndex, isCorpse);
    }
    else
    {
        auto file = uo_animation_group_get(anim);
        UopReadAnimationFrameInfo(result, direction, file, isCorpse, anim, frameIndex);
    }
#endif
}

bool CFileManager::LoadAnimation(const AnimationState &anim, LoadPixelData16Cb pLoadFunc)
{
    assert(anim.Group < MAX_ANIMATION_GROUPS_COUNT);
    auto &direction = g_Index.m_Anim[anim.Graphic].Groups[anim.Group].Direction[anim.Direction];
    bool res = false;
    if (direction.Size != 0)
    {
        res = MulReadAnimationFrames(anim, pLoadFunc);
    }
    else
    {
        res = UopReadAnimationFrames(anim, pLoadFunc);
    }
    return res;
}

ANIMATION_GROUPS_TYPE uo_type_by_graphic(uint16_t graphic)
{
    return graphic < 200 ? AGT_MONSTER : (graphic < 400 ? AGT_ANIMAL : AGT_HUMAN);
}

uint32_t uo_get_group_offset(ANIMATION_GROUPS group, uint16_t graphic)
{
    switch (group)
    {
        case AG_LOW:
        {
            return ((graphic - 200) * 65 + 22000) * sizeof(AnimIdxBlock);
        }
        break;

        case AG_HIGH:
        {
            return graphic * 110 * sizeof(AnimIdxBlock);
        }
        break;

        case AG_PEOPLE:
        {
            return ((graphic - 400) * 175 + 35000) * sizeof(AnimIdxBlock);
        }
        break;

        case AG_NONE:
        case AG_INVALID:
        default:
        {
            assert(false && "Invalid group parameter");
        }
    }
    return -1;
}

static bool uo_anim_group_is_die(ANIMATION_GROUPS_TYPE type, uint8_t group)
{
    switch (type)
    {
        case AGT_MONSTER:
        case AGT_SEA_MONSTER:
        {
            return (group == HAG_DIE_1 || group == HAG_DIE_2);
        }
        case AGT_HUMAN:
        case AGT_EQUIPMENT:
        {
            return (group == PAG_DIE_1 || group == PAG_DIE_2);
        }
        case AGT_ANIMAL:
        {
            return (group == LAG_DIE_1 || group == LAG_DIE_2);
        }
        default:
            break;
    }
    return false;
}

/* AnimationLoader */

static uint32_t uo_group_count_by_type[] = {
    HAG_ANIMATION_COUNT, // AGT_MONSTER
    HAG_ANIMATION_COUNT, // AGT_SEA_MONSTER
    LAG_ANIMATION_COUNT, // AGT_ANIMAL
    PAG_ANIMATION_COUNT, // AGT_HUMAN
    PAG_ANIMATION_COUNT, // AGT_EQUIPMENT
};
static_assert(countof(uo_group_count_by_type) == AGT_COUNT, "missing count for group");

/*
static uint32_t uo_group_count_by_group[] = {
    0, // AG_NONE
    LAG_ANIMATION_COUNT, // AG_LOW
    HAG_ANIMATION_COUNT, // AG_HIGH
    PAG_ANIMATION_COUNT, // AG_PEOPLE
};
*/

uint64_t
uo_get_anim_offset(uint16_t graphic, uint32_t flags, ANIMATION_GROUPS_TYPE type, int &groupCount)
{
    uint64_t result = 0;
    groupCount = 0;
    ANIMATION_GROUPS group = AG_NONE;
    switch (type)
    {
        case AGT_MONSTER:
        {
            if (flags & AF_CALCULATE_OFFSET_BY_PEOPLE_GROUP)
            {
                group = AG_PEOPLE;
            }
            else if (flags & AF_CALCULATE_OFFSET_BY_LOW_GROUP)
            {
                group = AG_LOW;
            }
            else
            {
                group = AG_HIGH;
            }
        }
        break;

        case AGT_SEA_MONSTER:
        {
            result = uo_get_group_offset(AG_HIGH, graphic);
            groupCount = LAG_ANIMATION_COUNT;
        }
        break;

        case AGT_ANIMAL:
        {
            if (flags & AF_CALCULATE_OFFSET_LOW_GROUP_EXTENDED)
            {
                if (flags & AF_CALCULATE_OFFSET_BY_PEOPLE_GROUP)
                {
                    group = AG_PEOPLE;
                }
                else if (flags & AF_CALCULATE_OFFSET_BY_LOW_GROUP)
                {
                    group = AG_LOW;
                }
                else
                {
                    group = AG_HIGH;
                }
            }
            else
            {
                group = AG_LOW;
            }
        }
        break;

        default:
        {
            group = AG_PEOPLE;
        }
        break;
    }

    switch (group)
    {
        case AG_LOW:
        {
            groupCount = LAG_ANIMATION_COUNT;
            result = uo_get_group_offset(group, graphic);
        }
        break;

        case AG_HIGH:
        {
            groupCount = HAG_ANIMATION_COUNT;
            result = uo_get_group_offset(group, graphic);
        }
        break;

        case AG_PEOPLE:
        {
            groupCount = PAG_ANIMATION_COUNT;
            result = uo_get_group_offset(group, graphic);
        }
        break;

        case AG_NONE:
        case AG_INVALID:
        default:
            break;
    }

    return result;
}

static void load_mobtype()
{
    static const astr_t typeNames[] = { "monster", "sea_monster", "animal", "human", "equipment" };
    static_assert(countof(typeNames) == AGT_UNKNOWN, "update group types");
    DBG_ANIM_DECLARE(bool dbgEntryFound = false);
    DBG_ANIM("mobtype.txt");

    TextFileParser mobtypesParser(UOFilePath("mobtypes.txt"), " \t", "#;//", "");
    while (!mobtypesParser.IsEOF())
    {
        const auto strings = mobtypesParser.ReadTokens();
        if (strings.size() >= 3)
        {
            // body 0 cannot be a mobile: the client accepts only
            // (u32)(body - 1) < 0x7FF, entries for 0 are skipped entirely
            const uint16_t index = str_to_int(strings[0]);
            if (index == 0 || index >= MAX_ANIMATIONS_DATA_INDEX_COUNT)
            {
                DBG_ANIM("\tdetected invalid entry in mobtypes.txt: %d", index);
                continue;
            }

            const auto entryType = str_lower(strings[1]);
            char *endP = nullptr;
            const auto number = strtoul(("0x" + strings[2]).c_str(), &endP, 16);
            DBG_ANIM_ID(
                index, "\tentry type: %s with: 0x%04x | AF_FOUND", entryType.c_str(), (int)number);
            // the group type is matched on the first character only and
            // case-insensitively ('m' 's' 'a' 'h' 'e'); a misspelled but
            // recognizable name like "humann" is accepted. No match means the
            // whole entry is skipped - neither the type nor the flags land.
            if (!entryType.empty())
            {
                const char first = entryType[0];
                for (int i = 0; i < countof(typeNames); i++)
                {
                    if (first == typeNames[i][0])
                    {
                        DBG_ANIM_BLOCK(dbgEntryFound = true);
                        g_Index.m_Anim[index].Type = ANIMATION_GROUPS_TYPE(i);
                        g_Index.m_Anim[index].Flags = ANIMATION_FLAGS(AF_FOUND | number);
                        break;
                    }
                }
            }
        }
    }
    DBG_ANIM("\twas anim entry found in mobtypes.txt? %s", dbgEntryFound ? "yes" : "no");
}

static void load_animations(CFileManager *mgr)
{
    DBG_ANIM("load_animations");
#if defined(XUO_EMSC)
    // web: anim.idx is file-backed - read the walked blocks through a
    // windowed reader bound to it (positions stay file-relative, exactly the
    // values the stream-lane read path resolves at decode time)
    CDataReader idxReader;
    if (mgr->m_AnimIdx[0].FileBacked)
    {
        idxReader.BeginFile(mgr->m_AnimIdx[0].Fd(), 0, mgr->m_AnimIdx[0].Size);
    }
#endif
    size_t maxAddress = mgr->m_AddressIdx[0] + mgr->m_SizeIdx[0];
    for (int i = 0; i < MAX_ANIMATIONS_DATA_INDEX_COUNT; i++)
    {
        IndexAnimation &index = g_Index.m_Anim[i];
        if (index.Type == AGT_UNKNOWN)
        {
            // bodies with no mobtypes entry keep the graphic-range heuristic:
            // the classic MUL layout is range-based (low/high/people tables in
            // ANIM.IDX), so this type decides where the body's blocks live,
            // unlike the client's runtime group-type lookup (which answers
            // human for absent bodies but never computes file offsets)
            index.Type = uo_type_by_graphic(i);
        }
        index.Graphic = (int)i;
        index.CorpseGraphic = i;
        int count = 0;
        const auto dataOffset = uo_get_anim_offset(i, index.Flags, index.Type, count);
        DBG_ANIM_ID(
            i,
            "\tload mul animation %d type: %d, group count: %d",
            i,
            index.Type,
            uo_group_count_by_type[index.Type]);
        if (dataOffset >= mgr->m_SizeIdx[0])
            continue;

        DBG_ANIM_ID(i, "\t\toffset: %" PRId64, dataOffset);
        bool isValid = false;
        size_t address = mgr->m_AddressIdx[0] + dataOffset;
        DBG_ANIM_ID(i, "\t\taddress: %" PRId64, address);
        int block = 0;
        for (int j = 0; j < count; j++)
        {
            assert(j < MAX_ANIMATION_GROUPS_COUNT);
            auto &group = index.Groups[j];
            DBG_ANIM_ID(i, "\t\tgroup: %d", j);
            for (int d = 0; d < MAX_MOBILE_DIRECTIONS; d++)
            {
                auto &direction = group.Direction[d];
#if defined(XUO_EMSC)
                AnimIdxBlock blk{};
                const size_t at = address + size_t(block) * sizeof(AnimIdxBlock);
                block++;
                if (!idxReader.IsFileBacked() || at >= maxAddress)
                    break;
                idxReader.Seek(at);
                idxReader.ReadDataLE((uint8_t *)&blk, sizeof(blk));
                if (blk.Size > 0 && blk.Position != -1 && blk.Size != -1)
                {
                    direction.BaseAddress = blk.Position;
                    direction.BaseSize = blk.Size;
                    direction.Address = direction.BaseAddress;
                    direction.Size = direction.BaseSize;
                    isValid = true;
                    DBG_ANIM_ID(i, "\t\t\tdir: %d address: %d size: %d", d, blk.Position, blk.Size);
                }
#else
                const auto *file = (AnimIdxBlock *)(address + block * sizeof(AnimIdxBlock));
                block++;
                if ((size_t)file >= maxAddress)
                    break;
                if (file->Size > 0 && file->Position != -1 && file->Size != -1)
                {
                    direction.BaseAddress = file->Position;
                    direction.BaseSize = file->Size;
                    direction.Address = direction.BaseAddress;
                    direction.Size = direction.BaseSize;
                    isValid = true;
                    DBG_ANIM_ID(
                        i, "\t\t\tdir: %d address: %d size: %d", d, file->Position, file->Size);
                }
#endif
            }
        }
        index.IsValidMUL = isValid;
    }
}

static void load_verdata(CFileManager *mgr)
{
    DBG_ANIM("load_verdata");
    auto verdata = (uint32_t *)g_FileManager.m_VerdataMul.Start;
    if (verdata == nullptr)
        return;

    int dataCount = *verdata;
    for (int j = 0; j < dataCount; j++)
    {
        const auto *vh = (VERDATA_HEADER *)((size_t)verdata + 4 + (j * sizeof(VERDATA_HEADER)));
        if (vh->FileID == PatchAnim)
        {
            ANIMATION_GROUPS_TYPE groupType = AGT_HUMAN;
            uint32_t graphic = vh->BlockID;
            uint16_t id = 0xFFFF;
            uint32_t group = 0;
            uint32_t dir = 0;
            uint32_t offset = 0;
            int count = 0;

            TRACE(Data, "vh->ID = 0x%02X vh->BlockID = 0x%08X", vh->FileID, graphic);
            DBG_ANIM_ID(graphic, "\tpatching anim using verdata");

            // FIXME: uo_get_group_offset?
            if (graphic < 35000)
            {
                if (graphic < 22000) //monsters
                {
                    count = HAG_ANIMATION_COUNT;
                    groupType = AGT_MONSTER;
                    id = graphic / 110;
                    offset = graphic - (id * 110);
                }
                else //animals
                {
                    count = LAG_ANIMATION_COUNT;
                    groupType = AGT_ANIMAL;
                    id = (graphic - 22000) / 65;
                    offset = graphic - ((id * 65) + 22000);
                    id += 200;
                }
            }
            else //humans
            {
                groupType = AGT_HUMAN;
                count = PAG_ANIMATION_COUNT;
                id = (graphic - 35000) / 175;
                offset = graphic - ((id * 175) + 35000);
                id += 400;
            }

            group = offset / MAX_MOBILE_DIRECTIONS;
            dir = offset % MAX_MOBILE_DIRECTIONS;
            if (id >= MAX_ANIMATIONS_DATA_INDEX_COUNT)
            {
                Warning(Data, "Invalid animation patch 0x%04X (0x%08X)", id, graphic);
                continue;
            }
            if (group >= (uint32_t)count)
            {
                Warning(
                    Data,
                    "Invalid group index: %i in animation patch 0x%04X (0x%08X)",
                    group,
                    id,
                    graphic);
                continue;
            }

            DBG_ANIM_ID(
                id,
                "\tverdata animation patch: 0x%04X (0x%08X) group: %d dir: %d",
                id,
                graphic,
                group,
                dir);
            auto &index = g_Index.m_Anim[id];
            assert(group < MAX_ANIMATION_GROUPS_COUNT);
            auto &direction = index.Groups[group].Direction[dir];
            direction.IsVerdata = true;
            direction.BaseAddress = (size_t)g_FileManager.m_VerdataMul.Start + vh->Position;
            direction.BaseSize = vh->Size;
            direction.Address = direction.BaseAddress;
            direction.Size = direction.BaseSize;
            DBG_ANIM_ID(id, "\t\taddress: %" PRId64, direction.Address);
            DBG_ANIM_ID(id, "\t\tsize: %d", direction.Size);
            index.Graphic = id;
            index.Type = groupType;
            index.IsValidMUL = true;
        }
    }
}

static void load_animdef(CFileManager *mgr)
{
    // the client resolves group replaces from all four tables, keyed on the
    // body's mobtypes group type: anim1.def animal, anim2.def human,
    // anim3.def bodies absent from mobtypes, anim4.def monster
    TextFileParser animParser[] = {
        TextFileParser(UOFilePath("Anim1.def"), " \t", "#;//", "{}"), // animal
        TextFileParser(UOFilePath("Anim2.def"), " \t", "#;//", "{}"), // human
        TextFileParser(UOFilePath("Anim3.def"), " \t", "#;//", "{}"), // absent
        TextFileParser(UOFilePath("Anim4.def"), " \t", "#;//", "{}"), // monster
    };
    for (int i = 0; i < countof(animParser); i++)
    {
        while (!animParser[i].IsEOF())
        {
            const auto strings = animParser[i].ReadTokens();
            if (strings.size() < 2)
            {
                continue;
            }
            const auto group = uint16_t(str_to_int(strings[0]));
            if (group == 0xffff)
            {
                continue;
            }
            const auto replaceGroup = uint8_t(str_to_int(strings[1]));
            mgr->m_GroupReplaces[i].push_back({ group, replaceGroup });
        }
    }
}

static EQUIP_CONV_BODY_MAP s_EquipConv;

const EQUIP_CONV_BODY_MAP::iterator uo_get_equip_body_conv(uint16_t bodyGraphic)
{
    return s_EquipConv.find(bodyGraphic);
}

const CEquipConvData *
uo_get_equipconv(const EQUIP_CONV_BODY_MAP::iterator bodyMapIter, uint16_t graphic)
{
    if (bodyMapIter != s_EquipConv.end())
    {
        auto dataIter = bodyMapIter->second.find(graphic);
        if (dataIter != bodyMapIter->second.end())
        {
            return &dataIter->second;
        }
    }
    return nullptr;
}

const CEquipConvData *uo_get_equipconv(uint16_t bodyGraphic, uint16_t graphic)
{
    const auto bodyMapIter = uo_get_equip_body_conv(bodyGraphic);
    return uo_get_equipconv(bodyMapIter, graphic);
}

static void load_equipconv(CFileManager *mgr)
{
    TextFileParser equipConvParser(UOFilePath("Equipconv.def"), " \t", "#;//", "");
    while (!equipConvParser.IsEOF())
    {
        const auto strings = equipConvParser.ReadTokens();
        if (strings.size() >= 5)
        {
            const auto body = (uint16_t)str_to_int(strings[0]);
            if (body >= MAX_ANIMATIONS_DATA_INDEX_COUNT)
            {
                continue;
            }

            const auto graphic = (uint16_t)str_to_int(strings[1]);
            if (graphic >= MAX_ANIMATIONS_DATA_INDEX_COUNT)
            {
                continue;
            }

            auto newGraphic = (uint16_t)str_to_int(strings[2]);
            if (newGraphic >= MAX_ANIMATIONS_DATA_INDEX_COUNT)
            {
                continue;
            }

            const auto gumpId = (uint32_t)str_to_int(strings[3]);
            if (gumpId >= MAX_GUMP_DATA_INDEX_COUNT)
            {
                continue;
            }

            auto gump = checked_cast<uint16_t>(gumpId);
            if (gump == 0)
            {
                gump = graphic; // +50000;
            }
            else if (gump == 0xFFFF)
            {
                gump = newGraphic; // +50000;
            }

            auto color = (uint16_t)str_to_int(strings[4]);
            auto bodyMapIter = s_EquipConv.find(body);
            if (bodyMapIter == s_EquipConv.end())
            {
                s_EquipConv.insert({ body, {} });
                bodyMapIter = s_EquipConv.find(body);
                assert(bodyMapIter != s_EquipConv.end());
            }
            bodyMapIter->second.insert({ graphic, { newGraphic, gump, color } });
        }
    }
}

static void load_bodyconv(CFileManager *mgr)
{
    DBG_ANIM("load_bodyconv");
    TextFileParser bodyconvParser(UOFilePath("Bodyconv.def"), " \t", "#;//", "");
    while (!bodyconvParser.IsEOF())
    {
        const auto strings = bodyconvParser.ReadTokens();
        if (strings.size() >= 2)
        {
            const uint16_t index = str_to_int(strings[0]);
            if (index >= MAX_ANIMATIONS_DATA_INDEX_COUNT)
            {
                continue;
            }

            int anim[4] = { str_to_int(strings[1]), -1, -1, -1 };
            if (strings.size() >= 3)
            {
                anim[1] = str_to_int(strings[2]);
                if (strings.size() >= 4)
                {
                    anim[2] = str_to_int(strings[3]);
                    if (strings.size() >= 5)
                    {
                        anim[3] = str_to_int(strings[4]);
                    }
                }
            }

            DBG_ANIM_ID(index, "\tbodyconv {%d, %d, %d, %d}", anim[0], anim[1], anim[2], anim[3]);
            int animFile = 1;
            uint16_t realAnimId = -1;
            char mountedHeightOffset = 0;
            for (int slot = 0; slot < 8; slot++)
            {
                const int fileIdx = slot + 2;
                int candidate = -1;
                if (slot < 4)
                {
                    candidate = anim[slot];
                }
                else if (strings.size() >= size_t(2 + slot))
                {
                    candidate = str_to_int(strings[1 + slot]);
                }
                if (candidate == -1)
                {
                    continue;
                }
#if defined(XUO_EMSC)
                const bool fileOpen = g_FileManager.m_AnimIdx[fileIdx].Loaded() &&
                                      g_FileManager.IsMulFileOpen(fileIdx);
#else
                const bool fileOpen =
                    mgr->m_AddressIdx[fileIdx] != 0 && g_FileManager.IsMulFileOpen(fileIdx);
#endif
                if (!fileOpen)
                {
                    continue;
                }
                animFile = fileIdx;
                realAnimId = uint16_t(candidate);
                if (animFile == 2 && (index == 192 || index == 793)) // 0x00C0 || 0x0319
                {
                    mountedHeightOffset = -9;
                }
                else if (animFile == 3 && index == 1401) // 0x0579
                {
                    mountedHeightOffset = 9;
                }
                else if (animFile == 5)
                {
                    switch (index)
                    {
                        case 192: // 0x00C0
                        case 277: // 0x0115
                            mountedHeightOffset = 0;
                            break;
                        case 1069: // 0x042D
                            mountedHeightOffset = 3;
                            break;
                        default:
                            mountedHeightOffset = -9;
                            break;
                    }
                }
                break;
            }
            DBG_ANIM_ID(index, "\treal anim is %d is in animFile %d", realAnimId, animFile);
            if (animFile > 1 && realAnimId != 0xFFFF)
            {
                auto &dataIndex = g_Index.m_Anim[index];
                const auto realType =
                    (s_ClientVersion < CV_500A) ? uo_type_by_graphic(realAnimId) : dataIndex.Type;
                int count = 0;
                auto dataOffset = uo_get_anim_offset(realAnimId, dataIndex.Flags, realType, count);
                if (dataOffset < mgr->m_SizeIdx[animFile])
                {
                    dataIndex.Type = realType;
                    assert(realAnimId < APF_GROUP);
                    dataIndex.GraphicConversion = realAnimId | APF_BODYCONV;
                    dataIndex.FileIndex = animFile;
                    DBG_ANIM_ID(index, "\t\toffset: %" PRId64, dataOffset);
                    DBG_ANIM_ID(index, "\t\ttype: %d", dataIndex.Type);
                    DBG_ANIM_ID(
                        index, "\t\tgraphic conversion: 0x%04X", dataIndex.GraphicConversion);
                    if (dataIndex.MountedHeightOffset == 0)
                    {
                        dataIndex.MountedHeightOffset = mountedHeightOffset;
                    }

                    dataOffset += mgr->m_AddressIdx[animFile];
                    const auto maxAddress = mgr->m_AddressIdx[animFile] + mgr->m_SizeIdx[animFile];
#if defined(XUO_EMSC)
                    // web: the anim idx files are file-backed - read the
                    // walked blocks through a windowed reader (positions stay
                    // file-relative; IsMulFileOpen already gated this lane on
                    // the streamed files being complete)
                    CDataReader aidxReader;
                    auto &aidxFile = g_FileManager.m_AnimIdx[animFile];
                    if (aidxFile.FileBacked)
                    {
                        aidxReader.BeginFile(aidxFile.Fd(), 0, aidxFile.Size);
                    }
#endif
                    int block = 0;
                    for (int j = 0; j < count; j++)
                    {
                        assert(j < MAX_ANIMATION_GROUPS_COUNT);
                        auto &group = dataIndex.Groups[j];
                        for (int d = 0; d < MAX_MOBILE_DIRECTIONS; d++)
                        {
#if defined(XUO_EMSC)
                            AnimIdxBlock blk{};
                            const size_t at = size_t(dataOffset) + size_t(block) * sizeof(AnimIdxBlock);
                            block++;
                            if (!aidxReader.IsFileBacked() || at >= maxAddress)
                            {
                                continue;
                            }
                            aidxReader.Seek(at);
                            aidxReader.ReadDataLE((uint8_t *)&blk, sizeof(blk));
                            const AnimIdxBlock *aidx = &blk;
#else
                            const auto *aidx =
                                (AnimIdxBlock *)(dataOffset + block * sizeof(AnimIdxBlock));
                            block++;
                            if ((size_t)aidx >= maxAddress)
                            {
                                continue;
                            }
#endif
                            DBG_ANIM_ID(
                                index,
                                "\t\tpatch group: %d dir: %d offset: %d size: %d",
                                j,
                                d,
                                aidx->Position,
                                aidx->Size);
                            if (aidx->Size != 0 && aidx->Position != -1 && aidx->Size != -1)
                            {
                                dataIndex.GraphicConversion |= APF_GROUP;
                                auto &direction = group.Direction[d];
                                direction.PatchedAddress = aidx->Position;
                                direction.PatchedSize = aidx->Size;
                                direction.FileIndex = animFile;
                            }
                        }
                    }
                }
            }
        }
    }
}

static void load_body_corpse_def(fs_path file, bool alive)
{
    TextFileParser newParser({}, " \t,{}", "#;//", "");
    TextFileParser parser(file, " \t", "#;//", "{}");
    std::unordered_set<uint16_t> used = {};
    while (!parser.IsEOF())
    {
        const auto strings = parser.ReadTokens();
        if (strings.size() >= 3)
        {
            // the raw value is range-checked before it is narrowed: a
            // 16-bit cast would wrap an out-of-range body id (some def sets
            // ship ids well past the animation table) into a valid index and
            // silently rewrite an unrelated body
            const int origGraphic = str_to_int(strings[0]);
            if (origGraphic <= 0 || origGraphic >= MAX_ANIMATIONS_DATA_INDEX_COUNT)
            {
                continue;
            }
            const auto graphic = checked_cast<uint16_t>(origGraphic);

            const auto replaces = newParser.GetTokens(strings[1]);
            if (replaces.empty())
            {
                continue;
            }

            if (used.find(graphic) != used.end())
            {
                continue;
            }

            // FIXME: there is something missing here: { anim1, anim2, anim3, anim4 }
            const int newGraphicValue =
                replaces.size() >= 3 ? str_to_int(replaces[2]) : str_to_int(replaces[0]);
            if (newGraphicValue <= 0 || newGraphicValue >= MAX_ANIMATIONS_DATA_INDEX_COUNT)
            {
                continue;
            }
            const auto newGraphic = checked_cast<uint16_t>(newGraphicValue);

            DBG_ANIM_ID(graphic, "\tnew graphic: 0x%04X", newGraphic);
            auto &dataIndex = g_Index.m_Anim[graphic];
            const auto type = dataIndex.Type;
            if ((size_t)type >= countof(uo_group_count_by_type))
            {
                // no group table for this entry (the animation index was not
                // loaded for this graphic): nothing to remap
                continue;
            }
            auto &newDataIndex = g_Index.m_Anim[newGraphic];
            const auto count = (int)uo_group_count_by_type[type];
            for (int grpId = 0; grpId < count; grpId++)
            {
                const bool die = uo_anim_group_is_die(type, grpId);
                const bool skip = !(alive ^ die);
                if (skip)
                    continue;

                DBG_ANIM_ID(graphic, "\tgroup: %d", grpId);
                assert(grpId < MAX_ANIMATION_GROUPS_COUNT);
                auto &group = dataIndex.Groups[grpId];
                const auto &newGroup = newDataIndex.Groups[grpId];
                for (int dirId = 0; dirId < MAX_MOBILE_DIRECTIONS; dirId++)
                {
                    auto &direction = group.Direction[dirId];
                    const auto &newDirection = newGroup.Direction[dirId];
                    direction.BaseAddress = newDirection.BaseAddress;
                    direction.BaseSize = newDirection.BaseSize;
                    direction.Address = direction.BaseAddress;
                    direction.Size = direction.BaseSize;
                    if (direction.PatchedAddress == 0)
                    {
                        direction.PatchedAddress = newDirection.PatchedAddress;
                        direction.PatchedSize = newDirection.PatchedSize;
                        direction.FileIndex = newDirection.FileIndex;
                        DBG_ANIM_ID(
                            graphic,
                            "\t\tpatch address: %" PRId64 ", size: %d file: %d",
                            direction.PatchedAddress,
                            direction.PatchedSize,
                            direction.FileIndex);
                    }
                    if (direction.BaseAddress == 0)
                    {
                        direction.BaseAddress = direction.PatchedAddress;
                        direction.BaseSize = direction.PatchedSize;
                        direction.Address = direction.BaseAddress;
                        direction.Size = direction.BaseSize;
                    }
                    DBG_ANIM_ID(
                        graphic,
                        "\t\tdir: %d, address: %" PRId64 ", size: %d file: %d",
                        dirId,
                        direction.Address,
                        direction.Size,
                        direction.FileIndex);
                }
            }
            // do not overwrite type or flags, this is just graphics replacement
            //dataIndex.Type = newDataIndex.Type;
            //dataIndex.Flags = newDataIndex.Flags;
            dataIndex.Graphic = newGraphic;
            dataIndex.Color = checked_cast<uint16_t>(str_to_int(strings[2]));
            dataIndex.IsValidMUL = true;
            DBG_ANIM_ID(
                graphic,
                "\tmul anim type: %d, flags: 0x%08x, color: 0x%04x",
                dataIndex.Type,
                dataIndex.Flags,
                dataIndex.Color);
            used.insert(graphic);
        }
    }
}

static void load_bodydef()
{
    const bool alive = true;
    DBG_ANIM("load_bodydef");
    load_body_corpse_def(UOFilePath("Body.def"), alive);
}

static void load_corpsedef()
{
    const bool alive = false;
    DBG_ANIM("load_corpsedef");
    load_body_corpse_def(UOFilePath("Corpse.def"), alive);
}

void static load_data_patches(CFileManager *mgr)
{
    if (s_ClientVersion >= CV_500A)
    {
        load_mobtype();
    }
    load_animations(mgr);
    load_verdata(mgr); // <-- TODO: REFACTOR
    load_animdef(mgr);
    if (s_ClientVersion < CV_305D)
    {
        return;
    }
    load_equipconv(mgr);
    load_bodyconv(mgr);
    load_bodydef();
    load_corpsedef();
}

void CFileManager::LoadAnimations()
{
    memset(m_AddressIdx, 0, sizeof(m_AddressIdx));
    memset(m_SizeIdx, 0, sizeof(m_SizeIdx));
    for (int i = 0; i < countof(m_AnimIdx); i++)
    {
        m_AddressIdx[i] = (size_t)m_AnimIdx[i].Start;
        m_SizeIdx[i] = (size_t)m_AnimIdx[i].Size;
    }
    load_data_patches(this);
    uo_animation_dump("anim-pre.csv");
}

void CFileManager::LoadSkills()
{
    if (m_SkillsIdx.Size == 0 || m_SkillsMul.Size == 0)
        return;

    m_Skills.clear();
    auto &idx = m_SkillsIdx;
    auto &mul = m_SkillsMul;
#if defined(XUO_EMSC)
    // web: both files are file-backed - walk the idx table by logical
    // position and resolve the name through the windowed reader
    while (!idx.IsEOF())
    {
        SkillIdxBlock idxBlock{};
        idx.ReadDataLE((uint8_t *)&idxBlock, sizeof(idxBlock));
        if (idxBlock.Size != 0 && idxBlock.Position != ~0 && idxBlock.Size != ~0)
        {
            mul.Seek(idxBlock.Position);
            const bool haveButton = (mul.ReadUInt8() != 0);
            SkillData data = { mul.ReadString(idxBlock.Size - 1), haveButton };
            m_Skills.emplace_back(data);
        }
    }
#else
    while (!idx.IsEOF())
    {
        const auto idxBlock = (SkillIdxBlock *)idx.Ptr;
        idx.Move(sizeof(SkillIdxBlock));
        if (idxBlock->Size != 0 && idxBlock->Position != ~0 && idxBlock->Size != ~0)
        {
            mul.Ptr = mul.Start + idxBlock->Position;
            const bool haveButton = (mul.ReadUInt8() != 0);
            SkillData data = { mul.ReadString(idxBlock->Size - 1), haveButton };
            m_Skills.emplace_back(data);
        }
    }
#endif
}

void CFileManager::LoadHues()
{
#if defined(XUO_EMSC)
    // web: the file is not mapped - read the hues through the windowed
    // reader (one large read, direct pread into the destination)
    const auto size = m_HuesMul.Size;
    if (size == 0)
        return;

    const size_t count = size / sizeof(HUES_GROUP);
    m_Hues.resize(count * 8);
    if (m_HuesMul.FileBacked)
    {
        m_HuesMul.Seek(0);
        m_HuesMul.ReadDataLE((uint8_t *)&m_Hues[0], count * sizeof(HUES_GROUP));
    }
    else
    {
        memcpy(&m_Hues[0], (void *)m_HuesMul.Start, count * sizeof(HUES_GROUP));
    }
#else
    const auto addr = (intptr_t)m_HuesMul.Start;
    const auto size = m_HuesMul.Size;
    if (addr == 0 || size == 0)
        return;

    const size_t count = size / sizeof(HUES_GROUP);
    m_Hues.resize(count * 8);
    memcpy(&m_Hues[0], (void *)addr, count * sizeof(HUES_GROUP));
#endif
}

void CFileManager::CreateBlocksTable()
{
    for (int i = 0; i < MAX_MAPS_COUNT; i++)
    {
        g_MapBlockSize[i].Width = g_MapSize[i].Width / 8;
        g_MapBlockSize[i].Height = g_MapSize[i].Height / 8;
    }

    for (int map = 0; map < MAX_MAPS_COUNT; map++)
    {
        const auto &size = g_MapBlockSize[map];
        CreateBlockTable((int)map, size.Width, size.Height);
    }
}

void CFileManager::CreateBlockTable(int map, int width, int height)
{
    MAP_INDEX_LIST &list = m_BlockData[map];
    const int maxBlockCount = width * height;
    if (maxBlockCount < 1)
    {
        return;
    }

    list.resize(maxBlockCount);

#if defined(XUO_EMSC)
    // web: files are file-backed - the walk uses file-relative offsets and a
    // windowed reader over the staidx table instead of mapped pointers
    const bool mapMulOpen = g_FileManager.m_MapMul[map].Loaded();
    CUopMappedFile &uopFile = g_FileManager.m_MapUOP[map];
    const bool isUop = uopFile.Loaded();
    const size_t mapAddress = 0;
    const size_t endMapAddress = isUop ? uopFile.Size : g_FileManager.m_MapMul[map].Size;
    if (!g_FileManager.m_StaticIdx[map].Loaded() && vfs_stream_file_available(staidx_stream_name(map)))
    {
        // stream-file lane: a plan that keeps staidx<map>.mul as streamable
        // metadata (custom shards) still needs its positions at table build -
        // the index is small relative to the statics mul, so demand the whole
        // file here (blocking-with-retry, the same boot-time contract verdata
        // uses) and read the streamed result
        if (vfs_stream_file_ensure(staidx_stream_name(map)))
        {
            g_FileManager.m_StaticIdx[map].Load(UOFilePath(staidx_stream_name(map)));
        }
    }
    CDataReader staticIdxReader;
    if (g_FileManager.m_StaticIdx[map].FileBacked)
    {
        staticIdxReader.BeginFile(
            g_FileManager.m_StaticIdx[map].Fd(), 0, g_FileManager.m_StaticIdx[map].Size);
    }
    const size_t staticIdxSize = g_FileManager.m_StaticIdx[map].Size;
    const bool staticMulOpen = g_FileManager.m_StaticMul[map].Loaded();
    const bool staticsWindowed =
        !staticMulOpen && vfs_stream_file_available(statics_stream_name(map));
    if ((!mapMulOpen && !isUop) || !staticIdxReader.IsFileBacked())
    {
        return;
    }
#else
    size_t mapAddress = (size_t)g_FileManager.m_MapMul[map].Start;
    size_t endMapAddress = mapAddress + g_FileManager.m_MapMul[map].Size;

    CUopMappedFile &uopFile = g_FileManager.m_MapUOP[map];
    const bool isUop = (uopFile.Start != nullptr);
    if (isUop)
    {
        mapAddress = (size_t)uopFile.Start;
        endMapAddress = mapAddress + uopFile.Size;
    }

    size_t staticIdxAddress = (size_t)g_FileManager.m_StaticIdx[map].Start;
    size_t endStaticIdxAddress = staticIdxAddress + g_FileManager.m_StaticIdx[map].Size;
    size_t staticAddress = (size_t)g_FileManager.m_StaticMul[map].Start;
    size_t endStaticAddress = staticAddress + g_FileManager.m_StaticMul[map].Size;
    if ((mapAddress == 0u) || (staticIdxAddress == 0u) || (staticAddress == 0u))
    {
        return;
    }
#endif

    int fileNumber = -1;
    size_t uopOffset = 0;
    uint64_t uopOffset64 = 0;
#if defined(XUO_EMSC)
    // web: fetch hash of the group the walk is currently inside; stamped on
    // every entry below - the walk only revisits a group once per 4096 blocks
    uint64_t groupHash = 0;
#endif
    for (int blockIdx = 0; blockIdx < maxBlockCount; blockIdx++)
    {
        CIndexMap &index = list[blockIdx];
        size_t realMapAddress = 0;
        size_t realStaticAddress = 0;
        int realStaticCount = 0;
        int blockNumber = (int)blockIdx;
        if (isUop)
        {
            blockNumber &= 4095;
            int shifted = (int)blockIdx >> 12;
            if (fileNumber != shifted)
            {
                fileNumber = shifted;
                char mapFilePath[200];
                snprintf(
                    mapFilePath,
                    sizeof(mapFilePath),
                    "build/map%dlegacymul/%08d.dat",
                    map,
                    shifted);
                auto file = uopFile.GetAsset(mapFilePath);
#if defined(XUO_EMSC)
                groupHash = 0; // a missed group leaves its whole range nodraw
#endif
                if (file != nullptr)
                {
                    uopOffset = size_t(file->Offset + file->MetadataSize);
#if defined(XUO_EMSC)
                    // web skeleton: remember the group asset hash - the block
                    // bytes come from the punctual fetch layer at read time
                    if (vfsMapGroupSizeValid(*file))
                    {
                        groupHash = file->Hash;
                    }
                    else
                    {
                        Warning(
                            Data,
                            "map group %s: corrupt entry size (%u/%u bytes), skipped",
                            mapFilePath,
                            file->DecompressedSize,
                            file->CompressedSize);
                    }
#endif
                }
                else
                {
                    uint32_t ph = 0, sh = 0;
                    hashlittle2(mapFilePath, strlen(mapFilePath), &ph, &sh);
#if defined(XUO_EMSC)
                    if (vfs_asset_by_hash_planned(UOP_HASH(sh, ph), &uopOffset64, nullptr))
#else
                    if (vfs_asset_by_hash(uopFile.Start, UOP_HASH(sh, ph), &uopOffset64, nullptr))
#endif
                    {
                        // streamed installs: the chunk is not materialized
                        // yet - its planned bytes come from the plan and
                        // read through the trap (streamed on demand)
                        uopOffset = size_t(uopOffset64);
#if defined(XUO_EMSC)
                        const char *owner = nullptr;
                        UopFileEntry entry{};
                        if (vfs_asset_entry_by_hash(UOP_HASH(sh, ph), &owner, &entry) &&
                            vfsMapGroupSizeValid(entry))
                        {
                            groupHash = UOP_HASH(sh, ph);
                        }
#endif
                    }
                    else
                    {
                        Warning(Data, "couldn't find asset %s", mapFilePath);
                    }
                }
            }
        }

        const size_t address = mapAddress + uopOffset + (blockNumber * sizeof(MAP_BLOCK));
        const bool mapAddressInRange = address < endMapAddress;
        if (mapAddressInRange)
        {
            realMapAddress = address;
        }

#if defined(XUO_EMSC)
        StaIdxBlock sidxBlk{};
        const size_t sidxAt = size_t(blockIdx) * sizeof(StaIdxBlock);
        if (sidxAt + sizeof(StaIdxBlock) <= staticIdxSize)
        {
            staticIdxReader.Seek(sidxAt);
            staticIdxReader.ReadDataLE((uint8_t *)&sidxBlk, sizeof(sidxBlk));
        }
        const StaIdxBlock *sidx = &sidxBlk;
        if (sidxBlk.Size > 0 && sidxBlk.Position != 0xFFFFFFFF)
#else
        const auto *sidx = (StaIdxBlock *)(staticIdxAddress + blockIdx * sizeof(StaIdxBlock));
        if ((size_t)sidx < endStaticIdxAddress && sidx->Size > 0 && sidx->Position != 0xFFFFFFFF)
#endif
        {
#if defined(XUO_EMSC)
            if (staticsWindowed)
            {
                // stream lane: the statics mul is not materialized - record where
                // this block's statics live in the streamed file instead of
                // computing a mapped address (vfs_index_statics_block serves
                // the window at read time, null while the stream is cold)
                int count = int(sidx->Size / sizeof(STATICS_BLOCK));
                if (count > 1024)
                {
                    count = 1024;
                }
                index.WebStaticsStreamFile = uint8_t(map & 0xFF);
                index.WebStaticsOffset = uint32_t(sidx->Position);
                index.WebStaticsBytes = uint32_t(count * sizeof(STATICS_BLOCK));
                realStaticCount = count;
            }
            else
            {
                // file-backed statics mul: the entry records the file offset
                // (served through the windowed statics reader at read time;
                // never a dereferenceable pointer)
                const size_t address2 = sidx->Position;
                if (address2 < g_FileManager.m_StaticMul[map].Size)
                {
                    int count = int(sidx->Size / sizeof(STATICS_BLOCK));
                    if (count > 1024)
                    {
                        count = 1024;
                    }
                    realStaticAddress = address2;
                    realStaticCount = count;
                    index.WebStaticsStreamFile = uint8_t(map & 0xFF);
                    index.WebStaticsOffset = uint32_t(address2);
                    index.WebStaticsBytes = uint32_t(count * sizeof(STATICS_BLOCK));
                }
            }
#else
            {
                const size_t address2 = staticAddress + sidx->Position;
                if (address2 < endStaticAddress)
                {
                    realStaticAddress = address2;
                    realStaticCount = sidx->Size / sizeof(STATICS_BLOCK);
                    if (realStaticCount > 1024)
                    {
                        realStaticCount = 1024;
                    }
                }
            }
#endif
        }
#if defined(XUO_EMSC)
        // the entry carries no statics lane when it has no data (0xFF file
        // slot); the classic statics mul lane is the default either way
        if (realStaticCount == 0)
        {
            index.WebStaticsStreamFile = 0xFF;
            index.WebStaticsOffset = 0;
            index.WebStaticsBytes = 0;
        }
        index.WebStaticsInPatch = 0;
#endif
        index.OriginalMapAddress = realMapAddress;
        index.OriginalStaticAddress = realStaticAddress;
        index.OriginalStaticCount = realStaticCount;
        index.MapAddress = realMapAddress;
        index.StaticAddress = realStaticAddress;
        index.StaticCount = realStaticCount;
#if defined(XUO_EMSC)
        // web: the table-only skeleton never maps block bytes, so the native
        // address computed above is always past the mapping end and the group
        // hash used to be stamped on the group's first block only - leaving
        // 4095 of every 4096 blocks without a hash and everyone with
        // MapAddress == 0 (the guards then skipped the whole map silently).
        // Keep the presence marker for the guards and give every block of
        // the group the same fetch hash plus its position inside the group.
        index.WebMapGroupHash = groupHash;
        index.WebMapGroupBlock = uint32_t(blockNumber);
        if (isUop)
        {
            index.MapAddress = groupHash != 0 ? 1 : 0; // presence marker only
            index.WebMapStreamFile = 0xFF;
            index.WebMapBlockValid = groupHash != 0;
        }
        else
        {
            // classic MUL lane: the block lives at a file offset in the
            // (file-backed, possibly stream-on-demand) map mul - MapAddress
            // carries the offset; vfs_index_map_block serves it through a
            // windowed read that waits out the stream lane when the mul is
            // not materialized. Presence rides WebMapBlockValid: block (0,0)
            // sits at file offset 0 and a MapAddress != 0 sentinel would
            // read it as absent.
            index.MapAddress = realMapAddress;
            index.WebMapStreamFile = uint8_t(map & 0xFF);
            index.WebMapBlockValid = mapAddressInRange;
        }
        index.WebMapDifOffset = 0;
        index.WebMapInPatch = 0;
#endif
    }
}

void CFileManager::PatchFiles()
{
    auto &file = g_FileManager.m_VerdataMul;
    if (!s_UseVerdata || file.Size == 0)
    {
        return;
    }

    const auto dataCount = *(int32_t *)file.Start;
    const auto vAddr = (size_t)file.Start;
    for (int i = 0; i < dataCount; i++)
    {
        VERDATA_HEADER *vh = (VERDATA_HEADER *)(vAddr + 4 + (i * sizeof(VERDATA_HEADER)));
        if (vh->FileID == PatchMap0)
        {
            const auto &size = g_MapBlockSize[0];
            const int maxBlockCount = size.Width * size.Height;
            if (maxBlockCount < 1)
                continue;

            const auto block = vh->BlockID;
            const auto address = vAddr + vh->Position;
            auto &data = m_BlockData[0];
            data[block].OriginalMapAddress = address;
            data[block].MapAddress = address;
        }
        else if (vh->FileID == PatchArt)
        {
            if (vh->BlockID >= MAX_LAND_DATA_INDEX_COUNT) //Run
            {
                uint16_t ID = (uint16_t)vh->BlockID - MAX_LAND_DATA_INDEX_COUNT;
                g_Index.m_Static[ID].Address = vAddr + vh->Position;
                g_Index.m_Static[ID].DataSize = vh->Size;
            }
            else //Raw
            {
                g_Index.m_Land[vh->BlockID].Address = vAddr + vh->Position;
                g_Index.m_Land[vh->BlockID].DataSize = vh->Size;
            }
        }
        else if (vh->FileID == PatchGumpArt)
        {
            g_Index.m_Gump[vh->BlockID].Address = vAddr + vh->Position;
            g_Index.m_Gump[vh->BlockID].DataSize = vh->Size;
            g_Index.m_Gump[vh->BlockID].Width = vh->GumpData >> 16;
            g_Index.m_Gump[vh->BlockID].Height = vh->GumpData & 0xFFFF;
        }
        else if (vh->FileID == PatchMulti && (int)vh->BlockID < g_Index.m_MultiIndexCount)
        {
            g_Index.m_Multi[vh->BlockID].Address = vAddr + vh->Position;
            g_Index.m_Multi[vh->BlockID].DataSize = vh->Size;
            g_Index.m_Multi[vh->BlockID].Count = uint16_t(vh->Size / sizeof(MultiIdxBlock));
        }
        else if (vh->FileID == PatchSkills && vh->BlockID < m_Skills.size())
        {
            const auto skillIdx = vh->BlockID;
            auto &skill = m_Skills[skillIdx];
            CDataReader reader((uint8_t *)vAddr + vh->Position, vh->Size);
            skill.Iteractive = reader.ReadUInt8() != 0;
            skill.Name = reader.ReadString(vh->Size - 1);
        }
        else if (vh->FileID == PatchTileData)
        {
            file.ResetPtr();
            file.Move(vh->Position);
            if (vh->Size == 836)
            {
                const int offset = vh->BlockID * 32;
                if (offset + 32 > (int)g_Data.m_Land.size())
                {
                    continue;
                }
                file.ReadUInt32LE();
                for (int j = 0; j < 32; j++)
                {
                    MulLandTile &tile = g_Data.m_Land[offset + j];
                    if (s_ClientVersion < CV_7090)
                    {
                        tile.Flags = file.ReadUInt32LE();
                    }
                    else
                    {
                        tile.Flags = file.ReadInt64LE();
                    }
                    tile.TexID = file.ReadUInt16LE();
                    file.ReadBuffer(tile.Name);
                }
            }
            else if (vh->Size == 1188)
            {
                int offset = (vh->BlockID - 0x0200) * 32;
                if (offset + 32 > (int)g_Data.m_Static.size())
                {
                    continue;
                }
                file.ReadUInt32LE();
                for (int j = 0; j < 32; j++)
                {
                    MulStaticTile &tile = g_Data.m_Static[offset + j];
                    if (s_ClientVersion < CV_7090)
                    {
                        tile.Flags = file.ReadUInt32LE();
                    }
                    else
                    {
                        tile.Flags = file.ReadInt64LE();
                    }
                    tile.Weight = file.ReadInt8();
                    tile.Layer = file.ReadInt8();
                    tile.Count = file.ReadInt32LE();
                    tile.AnimID = file.ReadInt16LE();
                    tile.Hue = file.ReadInt16LE();
                    tile.LightIndex = file.ReadInt16LE();
                    tile.Height = file.ReadInt8();
                    file.ReadBuffer(tile.Name);
                }
            }
        }
        else if (vh->FileID == PatchHues)
        {
            const auto hueIdx = vh->BlockID;
            if (hueIdx < m_Hues.size())
            {
                const auto group = (VERDATA_HUES_GROUP *)(vAddr + vh->Position);
                m_Hues[hueIdx].Header = group->Header;
                for (int entry = 0; entry < 8; entry++)
                {
                    memcpy(
                        &m_Hues[hueIdx].Entries[entry].ColorTable[0],
                        &group->Entries[entry].ColorTable[0],
                        sizeof(HUES_BLOCK::ColorTable));
                }
            }
        }
        else if (vh->FileID != PatchAnimIdx && vh->FileID != PatchAnim)
        {
            Warning(
                Client, "Unused verdata block (fileID) = %i (BlockID+ %i", vh->FileID, vh->BlockID);
        }
    }
}

// FIXME: there is some issue here - looks like this does not work correctly
// need further investigation
void uo_classic_music_fallback()
{
// installs without Music/Digital/Config.txt (classic shards like uo1998)
// ship the digital tracks beside the midis under music/ using the classic
// track names: map the same table so old clients play the mp3s too
static const struct
{
    const char *name;
    bool loop;
}
classicMusic[] = {
    { "oldult01.mid", true },  { "create1.mid", false },  { "dragflit.mid", false },
    { "oldult02.mid", true },  { "oldult03.mid", true },  { "oldult04.mid", true },
    { "oldult05.mid", true },  { "oldult06.mid", true },  { "stones2.mid", true },
    { "britain1.mid", true },  { "britain2.mid", true },  { "bucsden.mid", true },
    { "jhelom.mid", false },   { "lbcastle.mid", false }, { "linelle.mid", false },
    { "magincia.mid", true },  { "minoc.mid", true },     { "ocllo.mid", true },
    { "samlethe.mid", false }, { "serpents.mid", true },  { "skarabra.mid", true },
    { "trinsic.mid", true },   { "vesper.mid", true },    { "wind.mid", true },
    { "yew.mid", true },       { "cave01.mid", false },   { "dungeon9.mid", false },
    { "forest_a.mid", false }, { "intown01.mid", false }, { "jungle_a.mid", false },
    { "mountn_a.mid", false }, { "plains_a.mid", false }, { "sailing.mid", false },
    { "swamp_a.mid", false },  { "tavern01.mid", false }, { "tavern02.mid", false },
    { "tavern03.mid", false }, { "tavern04.mid", false }, { "combat1.mid", false },
    { "combat2.mid", false },  { "combat3.mid", false },  { "approach.mid", false },
    { "death.mid", false },    { "victory.mid", false },  { "btcastle.mid", false },
    { "nujelm.mid", true },    { "dungeon2.mid", false }, { "cove.mid", true },
    { "moonglow.mid", true },  { "oldult02.mid", false }, { "serpents.mid", true },
    { "oldult04.mid", false }, { "dragflit.mid", false }, { "create1.mid", false },
    { "approach.mid", false }, { "combat3.mid", false },  { "jungle_a.mid", false },
};
int count = sizeof(classicMusic) / sizeof(classicMusic[0]);
if (count > MAX_MUSIC_DATA_INDEX_COUNT)
{
    count = MAX_MUSIC_DATA_INDEX_COUNT;
}
int digitalCount = 0;
int classicCount = 0;
for (int i = 0; i < MAX_MUSIC_DATA_INDEX_COUNT; i++)
{
    if (!g_Index.m_MP3[i].FilePath.empty())
    {
        digitalCount++;
    }
}
for (int i = 0; i < count; i++)
{
    CIndexMusic &mp3 = g_Index.m_MP3[i];
    if (!mp3.FilePath.empty())
    {
        continue;
    }
    astr_t name = "music/";
    name += classicMusic[i].name;
    name = name.substr(0, name.size() - 3) + "mp3";
    if (fs_path_exists(UOFilePath(name.c_str())))
    {
        mp3.FilePath = fs_path_str(UOFilePath(name.c_str()));
        mp3.Loop = classicMusic[i].loop;
        classicCount++;
    }
    }
    Info(Data, "music tracks: %d from config, %d classic mp3s", digitalCount, classicCount);
}

void CFileManager::IndexReplaces()
{
    if (s_ClientVersion < CV_305D)
    { //CV_204C
        return;
    }

    TextFileParser newDataParser({}, " \t,{}", "#;//", "");
    TextFileParser artParser(UOFilePath("art.def"), " \t", "#;//", "{}");
    TextFileParser textureParser(UOFilePath("TexTerr.def"), " \t", "#;//", "{}");
    TextFileParser gumpParser(UOFilePath("gump.def"), " \t", "#;//", "{}");
    TextFileParser multiParser(UOFilePath("Multi.def"), " \t", "#;//", "{}");
    TextFileParser soundParser(UOFilePath("Sound.def"), " \t", "#;//", "{}");
#if defined(XUO_EMSC)
    // stream-file lane: the music config is plan-streamable metadata on web;
    // the sound system needs it at index build (PlayMusic resolves file
    // paths through it) - demand it like the other boot-time streamed files
    if (!fs_path_exists(UOFilePath("Music/Digital/Config.txt")) &&
        vfs_stream_file_available("Music/Digital/Config.txt"))
    {
        if (vfs_stream_file_ensure("Music/Digital/Config.txt"))
        {
            Info(Data, "music config streamed (Music/Digital/Config.txt)");
        }
    }
#endif
    TextFileParser mp3Parser(UOFilePath("Music/Digital/Config.txt"), " ,", "#;", "");

    Info(Data, "replacing arts");
    while (!artParser.IsEOF())
    {
        auto strings = artParser.ReadTokens();
        if (strings.size() >= 3)
        {
            int index = str_to_int(strings[0]);
            if (index < 0 || index >= MAX_LAND_DATA_INDEX_COUNT + (int)g_Data.m_Static.size())
            {
                continue;
            }

            auto newArt = newDataParser.GetTokens(strings[1]);
            int size = (int)newArt.size();
            for (int i = 0; i < size; i++)
            {
                int checkIndex = str_to_int(newArt[i]);
                if (checkIndex < 0 ||
                    checkIndex >= MAX_LAND_DATA_INDEX_COUNT + (int)g_Data.m_Static.size())
                {
                    continue;
                }

                if (index < MAX_LAND_DATA_INDEX_COUNT && checkIndex < MAX_LAND_DATA_INDEX_COUNT &&
                    g_Index.m_Land[checkIndex].Address != 0 && g_Index.m_Land[index].Address == 0)
                {
                    g_Index.m_Land[index] = g_Index.m_Land[checkIndex];
                    assert(g_Index.m_Land[index].UserData == nullptr);
                    g_Index.m_Land[index].UserData = nullptr;
                    g_Index.m_Land[index].Color = str_to_int(strings[2]);
                    break;
                }
                if (index >= MAX_LAND_DATA_INDEX_COUNT && checkIndex >= MAX_LAND_DATA_INDEX_COUNT)
                {
                    checkIndex -= MAX_LAND_DATA_INDEX_COUNT;
                    checkIndex &= 0x3FFF;
                    index -= MAX_LAND_DATA_INDEX_COUNT;
                    if (g_Index.m_Static[index].Address == 0 &&
                        g_Index.m_Static[checkIndex].Address != 0)
                    {
                        g_Index.m_Static[index] = g_Index.m_Static[checkIndex];
                        assert(g_Index.m_Static[index].UserData == nullptr);
                        g_Index.m_Static[index].UserData = nullptr;
                        g_Index.m_Static[index].Color = str_to_int(strings[2]);
                        break;
                    }
                }
            }
        }
    }

    Info(Data, "replacing textures");
    while (!textureParser.IsEOF())
    {
        auto strings = textureParser.ReadTokens();
        if (strings.size() >= 3)
        {
            int index = str_to_int(strings[0]);
            if (index < 0 || index >= MAX_LAND_TEXTURES_DATA_INDEX_COUNT ||
                g_Index.m_Texture[index].Address != 0)
            {
                continue;
            }

            auto newTexture = newDataParser.GetTokens(strings[1]);
            const int size = (int)newTexture.size();
            for (int i = 0; i < size; i++)
            {
                int checkIndex = str_to_int(newTexture[i]);
                if (checkIndex < 0)
                {
                    continue;
                }

                if (index < TexturesDataCount && checkIndex < TexturesDataCount &&
                    g_Index.m_Texture[checkIndex].Address != 0)
                {
                    g_Index.m_Texture[index] = g_Index.m_Texture[checkIndex];
                    assert(g_Index.m_Texture[index].UserData == nullptr);
                    g_Index.m_Texture[index].UserData = nullptr;
                    g_Index.m_Texture[index].Color = str_to_int(strings[2]);
                    break;
                }
            }
        }
    }

    Info(Data, "replacing gumps");
    while (!gumpParser.IsEOF())
    {
        auto strings = gumpParser.ReadTokens();
        if (strings.size() >= 3)
        {
            int index = str_to_int(strings[0]);
            if (index < 0 || index >= MAX_GUMP_DATA_INDEX_COUNT ||
                g_Index.m_Gump[index].Address != 0)
            {
                continue;
            }

            auto newGump = newDataParser.GetTokens(strings[1]);
            const int size = (int)newGump.size();
            for (int i = 0; i < size; i++)
            {
                const int checkIndex = str_to_int(newGump[i]);
                if (checkIndex < 0 || checkIndex >= MAX_GUMP_DATA_INDEX_COUNT ||
                    g_Index.m_Gump[checkIndex].Address == 0)
                {
                    continue;
                }
                g_Index.m_Gump[index] = g_Index.m_Gump[checkIndex];
                assert(g_Index.m_Gump[index].UserData == nullptr);
                g_Index.m_Gump[index].UserData = nullptr;
                g_Index.m_Gump[index].Color = str_to_int(strings[2]);
                break;
            }
        }
    }

    Info(Data, "replacing multi");
    while (!multiParser.IsEOF())
    {
        auto strings = multiParser.ReadTokens();
        if (strings.size() >= 3)
        {
            int index = str_to_int(strings[0]);
            if (index < 0 || index >= g_Index.m_MultiIndexCount ||
                g_Index.m_Multi[index].Address != 0)
            {
                continue;
            }

            auto newMulti = newDataParser.GetTokens(strings[1]);
            const int size = (int)newMulti.size();
            for (int i = 0; i < size; i++)
            {
                const int checkIndex = str_to_int(newMulti[i]);
                if (checkIndex < 0 || checkIndex >= g_Index.m_MultiIndexCount ||
                    g_Index.m_Multi[checkIndex].Address == 0)
                {
                    continue;
                }
                g_Index.m_Multi[index] = g_Index.m_Multi[checkIndex];
                break;
            }
        }
    }

    Info(Data, "replacing sounds");
    while (!soundParser.IsEOF())
    {
        auto strings = soundParser.ReadTokens();
        if (strings.size() >= 2)
        {
            int index = str_to_int(strings[0]);
            if (index < 0 || index >= MAX_SOUND_DATA_INDEX_COUNT ||
                g_Index.m_Sound[index].Address != 0)
            {
                continue;
            }

            auto newSound = newDataParser.GetTokens(strings[1]);
            const int size = (int)newSound.size();
            for (int i = 0; i < size; i++)
            {
                const int checkIndex = str_to_int(newSound[i]);
                if (checkIndex < -1 || checkIndex >= MAX_SOUND_DATA_INDEX_COUNT)
                {
                    continue;
                }

                CIndexSound &in = g_Index.m_Sound[index];
                if (checkIndex == -1)
                {
                    in.Address = 0;
                    in.DataSize = 0;
                    in.Delay = 0;
                    in.LastAccessTime = 0;
                }
                else
                {
                    CIndexSound &out = g_Index.m_Sound[checkIndex];
                    if (out.Address == 0)
                    {
                        continue;
                    }
                    in.Address = out.Address;
                    in.DataSize = out.DataSize;
                    in.Delay = out.Delay;
                    in.LastAccessTime = out.LastAccessTime;
                }

                free(in.m_WaveFile); // FIXME!!!
                in.m_WaveFile = nullptr;
                in.UserData = nullptr;
                break;
            }
        }
    }

    Info(Data, "loading music config");
    while (!mp3Parser.IsEOF())
    {
        auto strings = mp3Parser.ReadTokens();
        const size_t size = strings.size();
        if (size > 0)
        {
            const int index = str_to_int(strings[0]);
            if (index < 0 || index >= MAX_MUSIC_DATA_INDEX_COUNT)
            {
                continue;
            }

            CIndexMusic &mp3 = g_Index.m_MP3[index];
            astr_t name = "music/digital/" + strings[1];
            astr_t extension = ".mp3";
            if (name.find(extension) == astr_t::npos)
            {
                name += extension;
            }
            if (size > 1)
            {
                mp3.FilePath = fs_path_str(UOFilePath(name.c_str()));
            }
            if (size > 2)
            {
                mp3.Loop = true;
            }
        }
    }

}

bool uo_animation_exists(uint16_t graphic, uint8_t group)
{
    assert(graphic < MAX_ANIMATIONS_DATA_INDEX_COUNT && group < MAX_ANIMATION_GROUPS_COUNT);
    const auto dir = g_Index.m_Anim[graphic].Groups[group].Direction[0];
    return dir.Size != 0 || dir.IsUOP;
}

void uo_update_animation_tables(uint32_t lockedFlags)
{
    for (int i = 0; i < MAX_ANIMATIONS_DATA_INDEX_COUNT; i++)
    {
        auto &data = g_Index.m_Anim[i];
        for (int g = 0; g < MAX_ANIMATION_GROUPS_COUNT; g++)
        {
            auto &group = data.Groups[g];
            for (int d = 0; d < MAX_MOBILE_DIRECTIONS; d++)
            {
                auto &direction = group.Direction[d];
                bool replace = (direction.FileIndex >= 4);
                if (direction.FileIndex == 2)
                {
                    replace = lockedFlags & LFF_LBR;
                }
                else if (direction.FileIndex == 3)
                {
                    replace = lockedFlags & LFF_AOS;
                }

                if (replace)
                {
                    direction.Address = direction.PatchedAddress;
                    direction.Size = direction.PatchedSize;
                }
                else
                {
                    direction.Address = direction.BaseAddress;
                    direction.Size = direction.BaseSize;
                }

                if (replace && !uo_has_body_conversion(data))
                {
                    data.GraphicConversion &= ~APF_BODYCONV;
                }
            }
        }
    }
    uo_animation_dump("anim-post.csv");
}
