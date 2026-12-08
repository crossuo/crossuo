// SPDX-License-Identifier: AGPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 CrossUO Team

#define LOGGER_MODULE Vfs

#include <inttypes.h>
#include <stdio.h>
#include <string.h>
#include <atomic>
#include <chrono>
#include <map>
#include <thread>
#include <vector>

#include "mft.h"
#include "vfs_manifest.h"
#include "vfs_source_aops.h"
#include "vfs_source_uog.h"
#include "vfs_transport.h"
#include "uop.h"

#include <algorithm>

#include "common.h"
#include <common/fs.h>
#include <common/logging/logging.h>
#include <common/utils.h>

#include <external/zlib_amalg.h>

#define UOI_AGENT_NAME "EAMythic Patch Client"
// manifest blobs are small; the mft engine sizes its buffers from this
#define VFS_MANIFEST_BUFFER_SIZE (16 * 1024 * 1024)

// Blob-store acquisition for the mft fetch seam (offline path): the store
// mirrors the
// remote URL tree 1:1, so the resource path is used as-is. No network is
// ever touched here; cache files are not consulted (the store is the truth).
static bool vfs_fetch_blob(
    void *context,
    const char *url,
    const char *rel_path,
    const char *local_path,
    uint8_t *buffer,
    size_t *size)
{
    (void)url;
    (void)local_path;
    const auto *blobs = static_cast<const fs_path *>(context);
    const auto path = fs_path_join(*blobs, rel_path);
    if (fs_file_read(fs_path_ascii(path), buffer, size))
    {
        LOG_TRACE("blob: %s (%zu bytes)", rel_path, *size);
        return true;
    }
    LOG_ERROR("blob not found in store: %s", rel_path);
    return false;
}

// Manifest-controlled strings are joined under the blob store and install
// dir with plain concatenation, so every component must be a plain name:
// anything that could climb out of the root ("..", absolute, drive letters)
// or smuggle separators (backslashes) is rejected up front.
bool vfs_path_component_ok(const char *s)
{
    if (!s || !*s || *s == '/' || *s == '\\')
        return false;
    for (const char *p = s; *p; ++p)
    {
        const auto c = uint8_t(*p);
        if (c < 0x20 || c == 0x7f || c == uint8_t('\\') || c == uint8_t(':'))
            return false; // control chars, backslashes and drive prefixes
    }
    const char *component = s;
    while (true)
    {
        const char *slash = strchr(component, '/');
        const size_t len = slash ? size_t(slash - component) : strlen(component);
        // empty (duplicate slashes), "." and ".." components escape the root
        if (len == 0 || (len == 1 && component[0] == '.') ||
            (len == 2 && component[0] == '.' && component[1] == '.'))
            return false;
        if (!slash)
            return true;
        component = slash + 1;
    }
}

static void vfs_plan_asset_load(const mft_entry &entry, VfsAsset &asset)
{
    asset.ul = entry.uncompressed_len;
    asset.cl = entry.compressed_len;
    asset.ct = entry.compression_type;
    asset.ml = entry.meta_len;
    asset.mc = entry.meta_crc;
    asset.rh = entry.hash;
    asset.timestamp = entry.timestamp;
}

// pack parts come from the per-pack manifests ("<packs><p ...><files><f .../>");
// parts of the same pack accumulate into one VfsFile, in first-appearance
// (manifest consumption) order, which fixes the entry table layout
static void vfs_plan_build_packs(mft_product &prod, VfsPlan &plan)
{
    std::map<astr_t, size_t> pack_index;
    char rpath[512] = {};
    for (auto &part : prod.parts)
    {
        if (!part.pack_name || !part.remote_path)
        {
            LOG_WARN("skipping pack part without pack name or remote path");
            continue;
        }
        // the pack name names the output file and the rpath composes the blob
        // tail: both are manifest-controlled, so both must be safe joins
        if (!vfs_path_component_ok(part.pack_name))
        {
            LOG_WARN("skipping pack part with unsafe pack rpath=\"%s\"", part.pack_name);
            continue;
        }
        if (!vfs_path_component_ok(part.remote_path))
        {
            LOG_WARN("skipping pack part with unsafe rpath=\"%s\"", part.remote_path);
            continue;
        }
        size_t file_index = 0;
        const astr_t pack_name = part.pack_name;
        const auto found = pack_index.find(pack_name);
        if (found != pack_index.end())
        {
            file_index = found->second;
        }
        else
        {
            VfsPlan::VfsFile file;
            file.name = pack_name;
            file.is_uop = true;
            plan.files.emplace_back(file);
            file_index = plan.files.size() - 1;
            pack_index[pack_name] = file_index;
        }

        VfsAsset asset;
        vfs_plan_asset_load(part, asset);
        asset.uop_hash = UOP_HASH(part.sh, part.ph);
        asset.uop_file = pack_name;
        mft_entry_remote_path(part, rpath);
        asset.blob = astr_t(rpath);
        plan.files[file_index].assets.emplace_back(asset);
    }
}

// loose files come from the "<files>" sections; each becomes its own VfsFile,
// materialized whole from its (decompressed) blob
static void vfs_plan_build_files(mft_product &prod, VfsPlan &plan)
{
    char rpath[512] = {};
    for (auto &file_entry : prod.files)
    {
        if (!file_entry.name || !file_entry.remote_path)
        {
            LOG_WARN("skipping file without name or remote path");
            continue;
        }
        // "n" names the output file and "rpath" composes the blob tail: both
        // are manifest-controlled, so both must be safe joins
        if (!vfs_path_component_ok(file_entry.name))
        {
            LOG_WARN("skipping file with unsafe n=\"%s\"", file_entry.name);
            continue;
        }
        if (!vfs_path_component_ok(file_entry.remote_path))
        {
            LOG_WARN("skipping file with unsafe rpath=\"%s\"", file_entry.remote_path);
            continue;
        }
        VfsPlan::VfsFile file;
        file.name = file_entry.name;
        file.is_uop = false;
        VfsAsset asset;
        vfs_plan_asset_load(file_entry, asset);
        asset.name = file_entry.name;
        mft_entry_remote_path(file_entry, rpath); // also fills ph/sh from the name
        asset.blob = astr_t(rpath);
        file.assets.emplace_back(asset);
        file.size = file_entry.uncompressed_len;
        plan.files.emplace_back(file);
    }
}

// deterministic layout for one pack: planned offsets depend only on asset
// order and sizes. One section chain (capacity == entry count, as UopLoadFile
// expects), blocks packed in manifest order after the entry table. Holes
// (zero-size blocks) reserve their table slot but no bytes: their planned
// offset stays 0 and the on-disk entry keeps Offset == 0 until (if ever)
// written.
static void vfs_plan_layout_file(VfsPlan::VfsFile &file)
{
    uint64_t offset =
        sizeof(UopHeader) + sizeof(UopSection) + sizeof(UopFileEntry) * file.assets.size();
    for (auto &asset : file.assets)
    {
        const uint64_t block = vfs_asset_block_size(asset);
        if (block == 0)
        {
            asset.file_offset = 0;
            continue;
        }
        asset.file_offset = offset;
        offset += block;
    }
    file.size = offset;
}

static void vfs_plan_layout(VfsPlan &plan)
{
    for (auto &file : plan.files)
    {
        if (!file.is_uop)
        {
            continue;
        }
        vfs_plan_layout_file(file);
    }

    // packs without entries produce no file at all
    for (size_t i = plan.files.size(); i > 0; --i)
    {
        const size_t index = i - 1;
        if (plan.files[index].is_uop && plan.files[index].assets.empty())
        {
            plan.files.erase(plan.files.begin() + ptrdiff_t(index));
        }
    }
}

bool vfs_manifest_build(const vfs_manifest_params &params, VfsPlan &out_plan)
{
    out_plan = VfsPlan();

    vfs_manifest_params p = params; // the fetch context outlives this call
    mft_config cfg;
    cfg.agent_name = UOI_AGENT_NAME;
    cfg.download_buffer_size = VFS_MANIFEST_BUFFER_SIZE;
    cfg.dump_extracted = false;
    cfg.fetch = p.fetch ? p.fetch : vfs_fetch_blob;
    cfg.fetch_context = p.fetch ? p.fetch_context : &p.blobs_dir;

    std::vector<uint8_t> data;
    if (!fs_file_read(fs_path_ascii(params.product_file), data))
    {
        LOG_ERROR("could not read product manifest: %s", fs_path_ascii(params.product_file));
        return false;
    }

    // format dispatch: the official MythicMFT product walks the manifest
    // tree below; the streaming json (uog) and the aops patchlist build
    // through their sources (json first: cheap and unambiguous)
    if (vfs_uog_sniff_manifest(data.data(), data.size()))
    {
        return vfs_uog_build_plan(p, data, p.product_url, out_plan);
    }
    if (vfs_aops_sniff_patchlist(data.data(), data.size()))
    {
        return vfs_aops_build_plan(p, data, p.product_url, out_plan);
    }

    mft_product prod;
    mft_init(prod, cfg);
    mft_result res = mft_load(prod, data.data(), data.size());
    if (res == mft_ok)
    {
        res = mft_consume_manifests(prod);
    }
    if (res == mft_ok)
    {
        out_plan.product_serial = prod.timestamp;
        // the repos are the fetch engine's URL bases; empty means the
        // product manifest carried none (nothing can be downloaded)
        out_plan.manifest_repo = prod.manifest_repo ? prod.manifest_repo : "";
        out_plan.file_repo = prod.file_repo ? prod.file_repo : "";
        vfs_plan_build_packs(prod, out_plan);
        vfs_plan_build_files(prod, out_plan);
        vfs_plan_layout(out_plan);
        LOG_INFO(
            "plan: %zu files, serial %" PRIu64, out_plan.files.size(), out_plan.product_serial);
    }
    mft_cleanup(prod);
    return res == mft_ok;
}

// EA product sniff: anything that is not a uog json or an aops patchlist is
// the MythicMFT XML tree (the same dispatch vfs_manifest_build uses, so both
// agree on the format)
bool vfs_manifest_product_is_ea(const fs_path &product_file)
{
    std::vector<uint8_t> data;
    if (!fs_file_read(fs_path_ascii(product_file), data) || data.empty())
        return false;
    return !vfs_uog_sniff_manifest(data.data(), data.size()) &&
           !vfs_aops_sniff_patchlist(data.data(), data.size());
}

// ---------------------------------------------------------------------------
// plan diff
// ---------------------------------------------------------------------------

// content identity of one asset: everything the fetch/materialize pipeline
// consumes. Same identity => same blob tail, same planned bytes, no work.
static bool vfs_plan_asset_same(const VfsAsset &a, const VfsAsset &b)
{
    return a.ul == b.ul && a.cl == b.cl && a.ct == b.ct && a.ml == b.ml && a.mc == b.mc &&
           a.rh == b.rh && a.timestamp == b.timestamp;
}

// pack assets are identified by their uop hash inside their pack; loose files
// by their output name. The uop hash alone can collide across packs (art
// legacy land tiles), so the pack name prefixes the key.
static astr_t vfs_plan_asset_key(const VfsAsset &asset)
{
    char suffix[24];
    snprintf(suffix, sizeof(suffix), "/%016" PRIx64, asset.uop_hash);
    if (vfs_asset_is_loose(asset))
        return astr_t("loose/") + asset.name;
    return astr_t("pack/") + asset.uop_file + suffix;
}

bool vfs_plan_diff(
    const VfsPlan &old_plan, const VfsPlan &new_plan, vfs_plan_diff_result *out)
{
    if (out == nullptr)
        return false;
    *out = vfs_plan_diff_result();

    std::map<astr_t, vfs_plan_index> old_index;
    for (size_t fi = 0; fi < old_plan.files.size(); ++fi)
    {
        const auto &file = old_plan.files[fi];
        for (size_t ai = 0; ai < file.assets.size(); ++ai)
            old_index[vfs_plan_asset_key(file.assets[ai])] = { uint32_t(fi), uint32_t(ai) };
    }

    std::map<astr_t, bool> new_ids;
    for (size_t fi = 0; fi < new_plan.files.size(); ++fi)
    {
        const auto &file = new_plan.files[fi];
        for (size_t ai = 0; ai < file.assets.size(); ++ai)
        {
            const auto &asset = file.assets[ai];
            const astr_t key = vfs_plan_asset_key(asset);
            new_ids[key] = true;
            const auto found = old_index.find(key);
            if (found == old_index.end())
                out->added.push_back({ uint32_t(fi), uint32_t(ai) });
            else if (!vfs_plan_asset_same(old_plan.files[found->second.file_index]
                                              .assets[found->second.asset_index],
                                          asset))
                out->changed.push_back({ uint32_t(fi), uint32_t(ai) });
        }
    }

    for (const auto &file : old_plan.files)
    {
        for (const auto &asset : file.assets)
        {
            if (new_ids.find(vfs_plan_asset_key(asset)) == new_ids.end())
                ++out->removed;
        }
    }
    return true;
}

// ---------------------------------------------------------------------------
// tiers
// ---------------------------------------------------------------------------
// ---------------------------------------------------------------------------
// embedded T1 manifest seam: consumers read through the override (set
// by tests / future resource loading) or the embedded file's compiled table
// ---------------------------------------------------------------------------

static std::vector<vfs_embedded_entry> s_embedded_override;

const std::vector<vfs_embedded_entry> &vfs_manifest_embedded_table()
{
    static const std::vector<vfs_embedded_entry> s_empty;
    return s_embedded_override.empty() ? vfs_manifest_embedded() : s_embedded_override;
}

void vfs_manifest_embedded_set(std::vector<vfs_embedded_entry> table)
{
    s_embedded_override = std::move(table);
}

// boot-critical loose files: never stubbed, fetched before Load() returns
static const char *const VFS_TIER_T0_FILES[] = {
    "tiledata.mul", "animdata.mul", "hues.mul",    "radarcol.mul", "skills.idx",
    "skills.mul",   "speech.mul",   "langcode.iff", "multimap.rle", "texidx.mul",
    "lightidx.mul", "light.mul",    "unifont.mul",  // + art/gump/sound/multi indexes
    "artidx.mul",   "gumpidx.mul",  "soundidx.mul", "multi.idx",    "multi.mul",
};

static bool vfs_tier_name_is(const astr_t &name, const char *const *table, size_t count)
{
    for (size_t i = 0; i < count; ++i)
    {
        if (strcasecmp(name.c_str(), table[i]) == 0)
            return true;
    }
    return false;
}

// T1 loose files: everything Load() itself reads before the first frame that
// is worth overlapping with it - the map-0 index (block table), anim.idx
// (LoadCommon requires it) and the first fonts. soundLegacyMUL rides along so
// its 133MB download overlaps Load instead of stalling it at the sound index.
// The rest of the map set (statics/facet/texmaps, difs) streams after the
// first frame (convergence materializes it, traps fetch it on first use).
static bool vfs_tier_t1_file(const astr_t &lower)
{
    static const char *const names[] = {
        "staidx0.mul",
        "anim.idx",
        "soundlegacymul.uop",
    };
    if (vfs_tier_name_is(lower, names, sizeof(names) / sizeof(names[0])))
        return true;
    // image replacements are boot-critical: they are typically login-screen
    // art, and the file is only a few MB across a whole product
    if (lower.rfind("externalimages/", 0) == 0)
        return true;
    for (int i = 1; i <= 6; ++i)
    {
        char buf[32];
        snprintf(buf, sizeof(buf), "unifont%d.mul", i);
        if (lower == buf)
            return true;
    }
    return false;
}

// MainMisc.uop core assets (boot-critical), keyed by their UOP name hashes
static const uint64_t VFS_TIER_T0_MAINMISC[] = {
    Asset::Strings,
    Asset::CommandsTranslate,
    Asset::TileAnimData,
    Asset::WearableLayers,
    Asset::AssetMap,
};

// the legacy animation mul set (anim.mul..anim6.mul): fully replaced by the
// AnimationFrame*.uop block packs on >= 7.0 clients and kept only as the
// pre-7.0 fallback. A repacked product ships ~730 MB of it near the top of
// the manifest, so plan-order sweeping led with it - T3 converges it last,
// after every file a modern client demands (traps still fetch on use)
static const char *const VFS_TIER_T3_ANIM_MULS[] = {
    "anim.mul", "anim2.mul", "anim3.mul", "anim4.mul", "anim5.mul", "anim6.mul",
};

uint8_t vfs_manifest_tier_of(const VfsPlan::VfsFile &file, const VfsAsset &asset)
{
    // the name tables key on the file and apply to BOTH shapes: the loose
    // asset and the per-block pack assets the range refinement turns loose
    // uop files into (refined files would otherwise fall into the pack
    // defaults below and lose their boot tier - soundlegacymul.uop's T1
    // ride-along degraded to sweep order)
    const astr_t lower = str_lower(vfs_asset_is_loose(asset) ? asset.name : file.name);
    if (lower.rfind("music/", 0) == 0)
        return vfs_tier_t3; // deferred to idle bandwidth
    if (vfs_tier_name_is(
            lower, VFS_TIER_T3_ANIM_MULS, sizeof(VFS_TIER_T3_ANIM_MULS) / sizeof(*VFS_TIER_T3_ANIM_MULS)))
        return vfs_tier_t3;
    if (vfs_tier_name_is(lower, VFS_TIER_T0_FILES, sizeof(VFS_TIER_T0_FILES) / sizeof(*VFS_TIER_T0_FILES)))
        return vfs_tier_t0;
    if (vfs_tier_t1_file(lower))
        return vfs_tier_t1;

    // pack assets keep one hash-keyed special case: the MainMisc core set
    // is boot-critical; every other pack block defaults to on-demand
    if (!vfs_asset_is_loose(asset) && strcasecmp(file.name.c_str(), "MainMisc.uop") == 0)
    {
        for (uint64_t hash : VFS_TIER_T0_MAINMISC)
        {
            if (asset.uop_hash == hash)
                return vfs_tier_t0;
        }
    }
    return vfs_tier_t2;
}

void vfs_manifest_assign_tiers(VfsPlan &plan)
{
    for (auto &file : plan.files)
    {
        for (auto &asset : file.assets)
        {
            asset.tier = vfs_manifest_tier_of(file, asset);
        }
    }

    // the embedded (recorded) manifest promotes its entries to T1; unknown
    // assets keep their static tier, so stale recordings only reorder
    const auto &embedded = vfs_manifest_embedded_table();
    size_t unmatched = 0;
    for (const auto &entry : embedded)
    {
        bool found = false;
        for (auto &file : plan.files)
        {
            if (entry.uop_file.empty() || file.name != entry.uop_file)
                continue;
            for (auto &asset : file.assets)
            {
                if (asset.uop_hash == entry.uop_hash)
                {
                    // a recording may mention boot-critical assets: T0 wins
                    if (asset.tier != vfs_tier_t0)
                        asset.tier = vfs_tier_t1;
                    found = true;
                    break;
                }
            }
            if (found)
                break;
        }
        if (!found)
            ++unmatched; // stale recording: pack/asset no longer in the plan
    }
    LOG_INFO("tiers: %zu embedded T1 entries", embedded.size());
    if (unmatched != 0)
    {
        LOG_WARN(
            "tiers: %zu embedded entries not in the plan (stale recording, advisory only)",
            unmatched);
    }
}

// ---------------------------------------------------------------------------
// product subsets: one manifest tree, one granule model, a
// per-build view over it. The web plan simply excludes what the browser
// build does not carry (see vfs_manifest.h for the pattern list).
// ---------------------------------------------------------------------------

bool vfs_subset_web_excludes(const astr_t &name)
{
    if (name.empty())
        return false;
    const astr_t lower = str_lower(name);
    const auto starts = [&lower](const char *prefix)
    {
        return lower.rfind(prefix, 0) == 0;
    };
    // anim*.mul: the legacy MUL animation set (560 MB across anim + anim2-5)
    // is not part of the web boot install. The files stay in the plan as
    // streamable metadata: the stream-file lane (vfs_stream_file_read)
    // acquires their bytes on demand (paced ranged chunks, whole-stream zlib
    // inflated into the install). anim.idx stays materialized: it is
    // KB-sized and boot-critical for the MUL decode. animdata.mul is NOT the
    // legacy animation set - it is a ~4.5MB boot-critical table (Load aborts
    // without it), so it stays
    if (starts("anim") && lower.size() >= 4 && lower.compare(lower.size() - 4, 4, ".mul") == 0 &&
        lower != "animdata.mul")
    {
        return true;
    }
    // Music/**: deferred on the web build
    if (starts("music/"))
        return true;
    // facet*: the facet maps are not part of the web view
    if (starts("facet"))
        return true;
    // verdata*: the legacy patch file (the UOP data supersedes it)
    if (starts("verdata"))
        return true;
    return false;
}

void vfs_manifest_apply_subset(VfsPlan &plan, vfs_subset subset)
{
    if (subset == vfs_subset_none)
        return;
    plan.subset = uint8_t(subset);
    size_t retained = 0;
    size_t removed = 0;
    for (size_t i = plan.files.size(); i > 0; --i)
    {
        const size_t index = i - 1;
        if (!vfs_subset_web_excludes(plan.files[index].name))
            continue;
        // loose whole-file entries keep their metadata (name, sizes, blob
        // tail): the stream-file lane resolves its URL from it. The bytes
        // stay out of boot - every byte-touching path skips streamable
        // files. UOP packs excluded here drop out entirely (no consumer).
        if (!plan.files[index].is_uop)
        {
            plan.files[index].streamable = true;
            ++retained;
            continue;
        }
        plan.files.erase(plan.files.begin() + ptrdiff_t(index));
        ++removed;
    }
    LOG_INFO(
        "subset: web view keeps %zu of %zu files (%zu streamable, %zu packs removed)",
        plan.files.size(),
        plan.files.size() + removed,
        retained,
        removed);
}

// ---------------------------------------------------------------------------
// plan refinement: whole-file range assets that are UOP archives become
// per-block range packs. The original file keeps its bytes exactly; the plan
// just stops treating it as one indivisible blob. A fault then streams one
// block ([ml metadata][payload]) by HTTP Range instead of the whole file -
// the difference between 264MB and ~10KB on the boot path.
// ---------------------------------------------------------------------------

namespace
{
// span-cached reader over the original file: local blob store when cached,
// ranged GETs against the file repo otherwise. `view` keeps the last window,
// so sequential chain walks that stay inside one window cost a single
// transfer (contiguous section chains collapse into few requests).
struct vfs_refine_reader
{
    FILE *local_fp = nullptr;
    astr_t url; // absolute URL of the source file (repo + blob tail)
    astr_t tail;
    std::vector<uint8_t> span;
    uint64_t span_off = 0;
    uint64_t source_size = 0;
    bool failed = false;
    size_t transfers = 0;
    // diagnostics (XUO_VFS_REFINE_LOG): wall time inside ranged transfers vs
    // the whole walk, so a sequential-window bottleneck is distinguishable
    // from transfer latency
    uint64_t span_bytes = 0;
    double span_ms = 0.0;
    std::chrono::steady_clock::time_point walk_start {}; // set by vfs_refine_file
    bool logged_url = false;
    const char *label = nullptr; // plan file name, diagnostics only
    const bool trace = loguru::current_verbosity_cutoff() >= loguru::Verbosity_1;

#if defined(XUO_EMSC)
    // web: keep the window small. Sync XHR responses past a few MB spill to
    // temp files in Firefox (NS_ERROR_FILE_TOO_BIG), and the whole transfer
    // buffers in JS memory before any client-side check can abort it.
    static const size_t CHUNK = 256 * 1024;
#else
    // native: transfers are latency-bound (~28ms per round-trip on a reused
    // connection), so a wider window amortizes the per-request cost. Measured
    // on a live aops shard, whole-refine wall over 3 cold boots each:
    //   256KB -> 2.43-2.57s, 512KB -> 2.21-2.33s, 1MB -> 3.3-4.0s,
    //   2MB -> 4.2-5.2s (total bytes fetched ballooned ~50MB -> ~285MB).
    // Table chains come in two shapes: contiguous (animationframe2, 11MB of
    // table) where big windows win, and spread (artlegacymul, 40 sections
    // ~250KB apart) where every window byte beyond the stride is waste - the
    // spread chains dominate past 512KB. 512KB doubles the bytes per
    // round-trip while keeping the waste bounded.
    static const size_t CHUNK = 512 * 1024;
#endif

    static bool span_sink(void *context, const uint8_t *data, size_t size)
    {
        static_cast<std::vector<uint8_t> *>(context)->assign(data, data + size);
        return true;
    }

    ~vfs_refine_reader()
    {
        if (local_fp)
            fclose(local_fp);
    }

    const uint8_t *view(uint64_t offset, size_t length)
    {
        if (failed)
            return nullptr;
        if (offset >= span_off && offset + length <= span_off + span.size())
            return span.data() + size_t(offset - span_off);
        const uint64_t want = std::min<uint64_t>(
            std::max<uint64_t>(length, CHUNK), source_size - offset);
        span.assign(size_t(want), 0);
        span_off = offset;
        if (local_fp != nullptr)
        {
            if (fseeko(local_fp, off_t(offset), SEEK_SET) != 0 ||
                fread(span.data(), 1, span.size(), local_fp) != span.size())
            {
                failed = true;
                return nullptr;
            }
        }
        else
        {
            if (!logged_url)
            {
                logged_url = true;
                LOG_INFO("refine reader: source %s (%" PRIu64 " bytes)", url.c_str(), source_size);
            }
            // per-span timing only while DEBUG verbosity is on
            const auto t0 = trace ? std::chrono::steady_clock::now()
                                  : std::chrono::steady_clock::time_point{};
            vfs_transport_result res = vfs_transport_active()->range(
                url.c_str(), tail.c_str(), offset, span.size(), &vfs_refine_reader::span_sink,
                &span, 0, false);
            if (trace)
            {
                const double ms =
                    std::chrono::duration<double, std::milli>(
                        std::chrono::steady_clock::now() - t0)
                        .count();
                span_ms += ms;
                span_bytes += span.size();
                // LOG_DEBUG is compiled out of release builds; gate the INFO
                // line on the runtime verbosity instead
                LOG_INFO(
                    "refine span: %s +%" PRIu64 " %zu bytes in %.1fms (%.2f MB/s)",
                    label ? label : "?",
                    offset,
                    span.size(),
                    ms,
                    ms > 0.0 ? (double(span.size()) / 1048576.0) / (ms / 1000.0) : 0.0);
            }
            if (!res.ok || res.bytes != span.size())
            {
                failed = true;
                return nullptr;
            }
        }
        ++transfers;
        return span.data();
    }
};

// C++14: the in-class initializer is not a definition; debug builds odr-use
// CHUNK through std::max's reference parameter, so the symbol must exist
const size_t vfs_refine_reader::CHUNK;

bool vfs_refine_walk_table(vfs_refine_reader &reader, std::vector<UopFileEntry> &entries)
{
    // header: [0, sizeof(UopHeader))
    const uint8_t *raw = reader.view(0, sizeof(UopHeader));
    if (raw == nullptr)
        return false;
    UopHeader header;
    memcpy(&header, raw, sizeof(header));
    if (header.Magic != MYP_MAGIC || header.Version < 4 || header.Version > 5)
        return false;
    uint64_t cur = header.SectionOffset;
    size_t guard = 0;
    while (cur != 0)
    {
        if (++guard > 100000)
            return false;
        // section: FileCount + NextSection, then its entry table
        const uint8_t *sec = reader.view(cur, sizeof(UopSection));
        if (sec == nullptr)
            return false;
        UopSection section;
        memcpy(&section, sec, sizeof(section));
        if (section.FileCount == 0)
            return false; // a chain never carries empty sections
        const uint8_t *table =
            reader.view(cur + sizeof(UopSection), size_t(section.FileCount) * sizeof(UopFileEntry));
        if (table == nullptr)
            return false;
        for (uint32_t i = 0; i < section.FileCount; ++i)
        {
            UopFileEntry entry;
            memcpy(&entry, table + size_t(i) * sizeof(entry), sizeof(entry));
            if (entry.Offset == 0)
                continue; // hole: reserved slot, no bytes anywhere
            if (uint64_t(entry.MetadataSize) + entry.DecompressedSize > reader.source_size ||
                entry.Offset + entry.MetadataSize + entry.CompressedSize > reader.source_size)
                return false; // entry points outside the file: not a table we trust
            // only encodings the materializer round-trips: stored (0) and
            // zlib (1). BWT blocks (3, e.g. gumpart) keep their file whole
            // until the writer learns to relocate them
            if (entry.Flags != 0 && entry.Flags != 1)
                return false;
            entries.push_back(entry);
        }
        cur = section.NextSection;
    }
    return !entries.empty();
}

bool vfs_refine_file(VfsPlan::VfsFile &file, const fs_path &blobs_dir, const astr_t &file_repo)
{
    const auto &loose = file.assets.front();
    const auto blob_path = fs_path_join(blobs_dir, loose.blob);

    vfs_refine_reader reader;
    reader.source_size = file.size;
    reader.tail = loose.blob;
    reader.label = file.name.c_str();
    if (reader.trace)
        reader.walk_start = std::chrono::steady_clock::now();
    if (fs_path_exists(blob_path))
    {
        reader.local_fp = fopen(fs_path_ascii(blob_path), "rb");
        if (reader.local_fp == nullptr)
        {
            LOG_WARN("refine: %s could not open the cached blob", file.name.c_str());
            return false;
        }
    }
    else
    {
        if (file_repo.empty())
        {
            LOG_WARN("refine: %s is not cached and no file repo is set", file.name.c_str());
            return false;
        }
        reader.url = file_repo + loose.blob; // repo + tail, the fetch engine's join
    }

    std::vector<UopFileEntry> entries;
    entries.reserve(1024);
    if (!vfs_refine_walk_table(reader, entries))
    {
        LOG_WARN(
            "refine: could not walk %s (%zu transfers), keeping it whole", file.name.c_str(), reader.transfers);
        return false;
    }

    if (reader.trace)
    {
        const double walk_ms = std::chrono::duration<double, std::milli>(
                                   std::chrono::steady_clock::now() - reader.walk_start)
                                   .count();
        LOG_INFO(
            "refine timing: %s %zu transfers, %.1f MB in %.1fms wall (%.1fms in transfers, "
            "%.2f MB/s transfer, %.0f%% of wall)",
            file.name.c_str(),
            reader.transfers,
            double(reader.span_bytes) / 1048576.0,
            walk_ms,
            reader.span_ms,
            reader.span_ms > 0.0
                ? (double(reader.span_bytes) / 1048576.0) / (reader.span_ms / 1000.0)
                : 0.0,
            walk_ms > 0.0 ? (reader.span_ms * 100.0) / walk_ms : 0.0);
    }

    VfsPlan::VfsFile refined;
    refined.name = file.name;
    refined.is_uop = true;
    refined.assets.reserve(entries.size());
    for (const auto &entry : entries)
    {
        VfsAsset asset;
        asset.uop_hash = entry.Hash;
        asset.uop_file = file.name;
        asset.ul = entry.DecompressedSize;
        // the source block's payload encoding travels with the asset: the
        // range fetch delivers metadata + (zlib?) payload, the writer inflates
        asset.ct = entry.Flags;
        asset.cl = entry.CompressedSize;
        asset.ml = entry.MetadataSize;
        asset.mc = entry.Checksum;
        asset.blob = loose.blob;
        asset.blob_offset = entry.Offset;
        asset.tier = loose.tier;
        refined.assets.push_back(asset);
    }
    if (refined.assets.empty())
        return false;

    // deterministic synthesized layout (same as manifest-built packs): one
    // section, blocks packed in entry order after the table
    vfs_plan_layout_file(refined);

    const uint64_t original = file.size;
    const astr_t source_tail = loose.blob; // copied: `loose` moves with `file`
    file = std::move(refined);
    LOG_INFO(
        "refine: %s -> %zu block assets (range source kept: %s), %" PRIu64 " -> %" PRIu64
        " bytes, %zu transfers",
        file.name.c_str(),
        file.assets.size(),
        source_tail.c_str(),
        original,
        file.size,
        reader.transfers);
    return true;
}
} // namespace

// how many archives refine at once. Each worker walks its own table over its
// own connection, so this is bounded by the server's tolerance, not by CPU -
// 4 keeps the tail latency of a cold boot low while making the per-file
// sequential walks overlap.
static const size_t VFS_REFINE_WORKERS = 4;

bool vfs_manifest_refine_ranges(
    VfsPlan &plan, const fs_path &blobs_dir, const astr_t &file_repo, uint64_t min_size)
{
    // candidates first: the walk below only touches each one's own file
    std::vector<VfsPlan::VfsFile *> candidates;
    size_t skipped = 0;
    for (auto &file : plan.files)
    {
        if (file.is_uop || file.streamable || file.assets.size() != 1 || file.size < min_size)
            continue;
        const astr_t lower = str_lower(file.name);
        if (lower.rfind(".uop") != lower.size() - 4)
            continue;
        if (file.assets.front().ct != 0)
        {
            LOG_WARN("refine: skipping %s (compressed source, ct=%u)", file.name.c_str(), file.assets.front().ct);
            ++skipped;
            continue; // compressed sources cannot be ranged (zlib is not seekable)
        }
        candidates.push_back(&file);
    }

    // Every archive's walk is a dependent chain (header -> section -> table),
    // so a single file cannot be split; the FILES are independent of each
    // other, and that is where the idle time was. One worker per file keeps
    // its own keep-alive connection busy instead of N archives queueing on one.
    std::atomic<size_t> next{ 0 };
    std::atomic<size_t> refined{ 0 };
    const auto run = [&]() {
        for (;;)
        {
            const size_t index = next.fetch_add(1);
            if (index >= candidates.size())
                return;
            if (vfs_refine_file(*candidates[index], blobs_dir, file_repo))
                refined.fetch_add(1);
        }
    };
    const size_t workers = std::min(VFS_REFINE_WORKERS, candidates.size());
    if (workers <= 1)
    {
        run();
    }
    else
    {
        std::vector<std::thread> pool;
        pool.reserve(workers);
        for (size_t i = 0; i < workers; ++i)
            pool.emplace_back(run);
        for (auto &thread : pool)
            thread.join();
    }
    LOG_INFO(
        "refine: %zu of %zu candidates split into block range assets (%zu workers)",
        refined.load(),
        candidates.size() + skipped,
        workers);
    return true;
}
