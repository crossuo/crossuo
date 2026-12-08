// SPDX-License-Identifier: AGPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 CrossUO Team

// vfs: public VUOI core API (plan/state/materialize/verify over a local blob
// store; boot, fetch, trap and stub APIs). The install dir produced here is
// the future uo_data_init() target.

#pragma once

#include <atomic>
#include <common/fs.h>
#include <cstdint>
#include <memory>
#include <stdint.h>
#include <vector>

#include "uop.h"
#include "vfs_manifest.h"
#include "vfs_state.h"
#include "vfs_store.h"

struct VfsStats
{
    size_t files_total = 0;
    size_t files_done = 0;     // files with every expected asset present
    size_t bytes_total = 0;    // planned bytes (pack tables + blocks, loose files)
    size_t bytes_done = 0;     // bytes confirmed in place
    bool online = false;       // fetch engine connected to a repo
    uint64_t stubs_served = 0; // faults answered with a stub payload
    uint64_t stubs_active = 0; // assets currently in the stubbed state (HUD)
};

struct vfs_params
{
    bool enabled = false; // streaming install mode; false: no-op module
    bool offline = false; // never hit the network; cache/stubs only
    // update check at boot: an online boot refreshes the product manifest
    // every start so serial drift (upstream content changes) is applied;
    // false (--streaming-no-update) keeps the cached manifest and the
    // persisted plan - the install streams on unchanged (still over the
    // network where assets are missing; this is not the offline mode)
    bool update_check = true;
    // continuous background sweep: after the T1 tier (and the update wave)
    // converge, the background thread keeps downloading every remaining
    // on-demand asset (T2 then T3), strictly below demand priority, until
    // the install is complete. false (--streaming-no-sweep) keeps the
    // on-demand-only behavior for the on-demand tiers
    bool background_sweep = true;
    // escape hatch (--streaming-trap=off): managed files map
    // without hole protection - pointer reads of holes return the sparse
    // file's zeros; ensure/pre-resolve paths still fetch on demand
    bool traps = true;
    // disable request bundling (--streaming-no-bundle): every whole-blob
    // fetch goes out as its own GET. Diagnostic escape hatch for the
    // bundle transport
    bool no_bundle = false;
    uint32_t workers = 0; // download workers; 0: default (cpu-1, cap 8)
    fs_path blobs_dir;    // local blob store root (mirrors the remote URL tree)
    fs_path install_dir;  // materialized game files
    fs_path state_dir;    // state DB; default: <install_dir>/cache/state
    // product manifest; default: <blobs_dir>/uo-legacyrelease.prod, resolved
    // against the blobs root when the given value is not an existing path
    fs_path product_file;
    // where the product manifest is downloaded from when missing;
    // empty: the official EA legacyrelease patch server URL
    astr_t product_url;
    // deployment-time asset-access recorder (--streaming-record): appends
    // every resolved asset to a CSV that seeds the embedded T1 order;
    // empty: disabled
    fs_path record_path;
    astr_t record_scenario; // --streaming-record-scenario (default "default")
    // installation mode (--install, shard config InstallMode=install):
    // fetch every product file directly to the install dir - no blob store,
    // no state DB, no traps, no tiers, no background sweep; a full blocking
    // download with the splash covering every file. Web ignores it.
    bool full_install = false;
    // granule store backend: the native sparse materializer (default) or
    // the memory arena - web groundwork, where granules live in heap arenas
    // holding decompressed payload bytes instead of materialized files; on a
    // native build the arena is a memory-mode (no install files appear)
    vfs_store_backend_kind store_backend = vfs_store_backend_sparse;
    // product subset filter for the plan build: none is the full native
    // view, the web subset drops the large legacy patterns (anim*.mul,
    // facet*, verdata; music rides along, materialized on demand). Persisted
    // in plan.bin
    vfs_subset subset = vfs_subset_none;
};

void vfs_set_params(const vfs_params &params);
const vfs_params &vfs_get_params();
const char *vfs_install_path();
bool vfs_enabled();

// plan lifecycle: load the persisted plan when it matches the product
// manifest serial, (re)build and persist it otherwise
bool vfs_plan_ensure(VfsPlan &out_plan);
bool vfs_plan_rebuild(VfsPlan &out_plan);

// update check (no boot): downloads the product manifest into memory and
// compares its serial against the persisted plan (a subset change counts
// as drift too). Read-only: the cached manifest and the plan stay
// untouched - the next boot applies what this only reports. Returns false
// when the check could not run (unusable params, download failure,
// malformed manifest); `out` still carries what was learned (plan_found,
// serials)
struct vfs_update_info
{
    bool plan_found = false;       // a persisted plan.bin exists
    bool update_available = false; // remote serial/subset differ from the plan
    uint64_t local_serial = 0;     // the persisted plan's product serial
    uint64_t remote_serial = 0;    // the freshly downloaded product serial
};
bool vfs_update_check(vfs_update_info *out);

// materialize everything reachable from the blob store (idempotent, offline);
// returns false only on io failures or unusable blobs, missing blobs are not
// fatal (the fetch engine downloads them later)
bool vfs_materialize(vfs_materialize_stats *stats);

// verify materialized files against plan and blobs; per-file statuses in
// `out`; returns the number of corrupt assets (0 when clean, -1 when the
// plan cannot be built), which is what makes this a hard failure
int vfs_verify(vfs_verify_result *out);

// aggregate progress over the current plan and state DB
void vfs_stats(VfsStats *out);

// in-memory progress snapshot for the HUD: reads the boot-owned state
// and lock-free counters only - no disk io, no reconcile - so the game loop
// can poll it at a few Hz. zeros while no boot ran.
void vfs_hud_stats(VfsStats *out);

// arena residency probe (tests + web diagnostics): the tracked/resident
// granule counts of the params-selected backend; zeros when the sparse
// backend is active or no boot holds an arena
void vfs_arena_residency(size_t *out_granules, size_t *out_resident);

// ---------------------------------------------------------------------------
// boot: load/refresh the plan, then a blocking core-tier (T0)
// fetch+materialize (with progress), then the background tier (T1); returns
// false on fatal errors (offline mode
// with an insufficient store, unreachable repos, failed core assets)
// ---------------------------------------------------------------------------

bool vfs_boot(void (*progress)(float done01, const char *label));
// cancels a running boot: the in-flight T0 batch is unblocked (vfs_fetch_stop),
// the blocking tier unwinds through its regular failure path and vfs_boot
// returns false; vfs_boot_cancelled() tells a user cancel apart from a real
// failure. Window close during the splash uses this
void vfs_boot_cancel();
bool vfs_boot_cancelled();

#if defined(XUO_EMSC)
// web boot: the boot runs asynchronously (splash keeps rendering); poll
// until vfs_boot_web_poll() returns true (full streamed install on disk),
// reading vfs_boot_web_progress() for the live 0..1 download ratio - derived
// from the transport byte accounting (http.h), so it keeps moving after the
// boot completes while the session's streaming lanes keep fetching
bool vfs_boot_web_poll();
float vfs_boot_web_progress();

void vfs_boot_web_mirror_run();

// one-shot hold: flags the first frame and blocks the caller until the
// streamed install is fully materialized (never joins the background
// thread - the sweep keeps running)
void vfs_boot_web_wait();
#endif
// the game calls this once the first frame rendered: boot-critical work is
// over and the background worker may start post-frame convergence (store ->
// install materialization). Until then the worker only serves the boot tiers
void vfs_notify_first_frame();
// headless tools (vuoi): wait for the background tier to finish instead of
// leaving it running; the game never calls this (it must not block the loop).
// Implies vfs_notify_first_frame: the wait covers convergence too
void vfs_boot_wait();
// full install: fetches the blob of EVERY planned
// asset (all tiers) into the store; blocking, optional progress per tail.
// Requires a running boot (repos + engine); false when offline or idle.
// The caller materializes and verifies afterwards (xuoi --full).
bool vfs_fetch_all(void (*progress)(float done01, const char *label));

// ---------------------------------------------------------------------------
// install mode (params.full_install, --install / InstallMode=install):
// fetches every product file directly into the install dir - no blob store,
// no state DB, no traps, no tiers, no background sweep. Non-EA products
// (aops, uog) ship complete files: parallel whole-file downloads written
// verbatim; EA mft packs reconstruct from their block blobs (the same
// layout the streaming materializer produces). Incremental: a persisted
// plan.bin makes every run after the first download only what changed.
// Orthogonal to streaming: the streaming boot never reads any of this.
// On success params.enabled flips off, so the game plain-maps the real
// files (the pre-streaming behavior). Blocking; the progress callback
// reports file/byte counters and the current file name (splash text).
//
// HYBRID (EA mft manifests only): the install fetches only the whole files
// (everything the manifest ships as a single blob) - EA packs are per-block
// blob downloads, which would gate the splash behind the full EA data.
// After the whole files land it persists the plan, seeds the streaming
// state db (installed files = fetched, packs pending) and returns with
// params.enabled STILL ON: the caller then runs the streaming boot, which
// reuses the persisted plan, blocks only on the packs' boot-critical tier
// and fills everything else on demand (traps + background sweep) - the
// login screen unblocks while the packs fill. The install dir keeps its
// cache/state marks, so later launches stay in streaming mode.
// ---------------------------------------------------------------------------
struct vfs_install_progress
{
    const char *file_name = nullptr; // file just completed (may be null)
    size_t files_done = 0;
    size_t files_total = 0;
    uint64_t bytes_done = 0;
    uint64_t bytes_total = 0;
};
bool vfs_install_all(void (*progress)(const vfs_install_progress *progress));
// cancels a running install: workers stop between pieces (an in-flight
// download finishes first), the coordinator joins them and returns false;
// vfs_install_cancelled() tells a user cancel apart from a real failure
void vfs_install_cancel();
bool vfs_install_cancelled();
// stops the fetch engine and the background tier, saves the state DB
void vfs_shutdown();

// ---------------------------------------------------------------------------
// managed mappings: hole-paged mappings with
// fault-driven streaming. vfs_map_file routes install files known to the
// plan through vfs_trap (unreadable holes, first touch fetches the covering
// block); every other path - and the whole path when streaming is disabled -
// is a plain fs_map with identical semantics. vfs_ensure_range pre-resolves
// a byte range synchronously without faulting (GetData/GetRaw call it; the
// trap remains the safety net). No-op when streaming is disabled.
// ---------------------------------------------------------------------------

bool vfs_map_file(const fs_path &path, uint8_t *&out_start, size_t &out_size);
// unmap counterpart; routes through the trap when the base is registry-owned
void vfs_unmap_file(uint8_t *start, size_t size);
// makes [offset, offset + length) of a mapped managed base readable (fetch +
// materialize + flip, deduplicated); false when resolution failed hard
bool vfs_ensure_range(uint8_t *base, size_t offset, size_t length);

#if defined(XUO_EMSC)
// web file-backed reads (no mapped images on the web build - a MEMFS mmap
// allocates the full size inside the fixed wasm heap). The mapped-file API
// above resolves paths for them instead:
// materialized install path of a (possibly mixed-case) game file path; false
// when the path is not a managed artifact
bool vfs_managed_file_path(const fs_path &path, fs_path *out_install_path);
// (vfs_ensure_file_range removed: zero callers, and its span semantics only
// materialized the single covering asset - readers materialize per read)
// state-db base index / whole-file stub mark for a managed path (native
// resolves both through the trap registry by mapping base)
size_t vfs_file_state_base_path(const fs_path &path);
bool vfs_file_is_stubbed_path(const fs_path &path);
// planned byte range of a pack entry by uop name hash, no mapped base
// required (the hash resolves through the managed registry directly)
bool vfs_asset_by_hash_planned(uint64_t uop_hash, uint64_t *out_offset, uint32_t *out_size);
// hot-swap check for file-backed packs: true when the block was served a
// stub and its real bytes materialized since (one-shot per block, like the
// address-based vfs_refresh_block)
bool vfs_refresh_block_hash(uint64_t uop_hash);
#endif
// true when the byte at `offset` holds real materialized data (sealed
// or flipped pages). Unmanaged/native addresses are always ready. The cheap
// check behind stub-refresh decisions and diagnostics
bool vfs_is_ready(uint8_t *base, size_t offset);

// ---------------------------------------------------------------------------
// stubs and hot-swap: the trap serves syntactically
// valid placeholder payloads for missing ranges (zeros only when the kind has
// no payload content); zero-latency mode adds instant stubs + background
// healing. Cached game objects decoded from a stub go stale when the real
// bytes land - the refresh helpers below detect that and let the caller drop
// the cache so the next load decodes the real asset. All of them are no-ops
// when streaming is disabled, and refreshes only ever fire for objects the
// index build marked Stubbed.
// ---------------------------------------------------------------------------

// assets served from a stub payload since boot (HUD/telemetry counter)
uint64_t vfs_stub_count();
// true when the asset whose block contains `addr` was served a stub and its
// real bytes have since materialized (one-shot per check: the caller decides
// what to drop and reloads; the object's Stubbed flag must be cleared by it)
bool vfs_refresh_block(const uint8_t *addr);

struct CIndexObject;

// CIndexObject flavor: checks `io->Stubbed` + vfs_refresh_block(io->Address);
// when healed, releases the cached sprite through `destroy` (game-supplied,
// e.g. DestroySprite), clears UserData and the flag, and returns true so the
// caller falls through to the normal load. One-liner contract at every
// Execute*/cache entry point.
bool vfs_refresh_index(CIndexObject *io, void (*destroy)(CIndexObject *obj));

// gump dims resolution for streamed hole-baked entries: the index bakes the
// block's planned address with unknown dimensions (they ride in the block's
// first words) and the readers short-circuit on zero dims before touching
// the data - call this once per entry before the dims are read; the first
// call dereferences through the trap (fetching the block on demand) and
// caches the dims. Returns true when the dims are (now) valid.
bool vfs_gump_dims_resolve(CIndexObject *io);

// index-build markers: true when the pack asset with `uop_hash` (or
// the managed loose file mapped at `base`) was served a stub payload. The
// index build marks the CIndexObject so healed bytes hot-swap later. Always
// false when streaming is disabled.
bool vfs_asset_is_stubbed(uint64_t uop_hash);
bool vfs_file_is_stubbed(const uint8_t *base);

// planned payload bytes of one entry inside a managed pack mapping, resolved
// by the entry's uop name hash: the on-disk table entry of a block that was
// never materialized carries Offset == 0, but the plan fixes its byte range
// up front. Baking the returned address into the game's index exposes the
// entry, so raw-pointer reads fault into the trap and stream on demand.
// False when streaming is disabled, untracked, unknown to the plan, or a
// hole (reserved slot with no bytes - the index keeps Address == 0).
bool vfs_asset_by_hash(
    const uint8_t *mapping_base,
    uint64_t uop_hash,
    uint64_t *out_offset,
    uint32_t *out_size);

// full entry reconstruction for hashes the mapped table does not carry yet
// (their block never materialized, so UopLoadFile skipped the slot): fills
// `out_entry` exactly as the materialized pack's table would describe it
// (planned offset, sizes, checksum, materialized encoding) so the caller can
// index and decode the block from its planned address. `out_owner` (optional)
// receives the owning plan file's name ("AnimationFrame2.uop"). False when
// streaming is disabled or the hash is unknown to the plan.
bool vfs_asset_entry_by_hash(uint64_t uop_hash, const char **out_owner, UopFileEntry *out_entry);

#if defined(XUO_EMSC)
// web punctual block fetch: resolves the plan asset behind `uop_hash` and
// ranged-GETs its stored bytes ([ml metadata][payload]) from the file repo.
// The browser HTTP cache persists each range across sessions; a bounded LRU
// (wasm heap) serves repeats within one. `mapping_base` identifies the pack
// mapping the caller reads from (safety, the resolution is by hash).
// Returns null when the hash is unknown, a hole, offline, or the fetch fails.
std::shared_ptr<std::vector<uint8_t>> vfs_asset_fetch_block_range(uint64_t uop_hash);

// payload slice of the fetched range without the [ml] metadata prefix.
// decoded inflates zlib blocks (ct == 1); stored (0) and game-decoded
// encodings (3 = BWT) pass through untouched - the caller decodes those.
// `block` (optional) supplies the encoding; otherwise it resolves from the
// plan asset.
std::shared_ptr<std::vector<uint8_t>> vfs_asset_fetch_block_payload(
    uint64_t uop_hash, const UopFileEntry *block, bool decoded);

// warm-only payload: serves the block from the LRU or the local blob store
// (where the async fetch engine lands whole blobs) WITHOUT any network I/O.
// Returns null on a cold cache; pair it with vfs_asset_block_enqueue so the
// background pool streams the blob and a later call finds it warm. The
// renderer/packet-dispatch paths must use this instead of the punctual fetch:
// a cold punctual fetch is a synchronous transfer on the calling thread.
std::shared_ptr<std::vector<uint8_t>> vfs_asset_block_payload_warm(
    uint64_t uop_hash, const UopFileEntry *block, bool decoded);

// background-stream the blob behind `uop_hash` through the async fetch pool
// (demand precedence, deduplicated, no-op when the store already has the
// blob). Re-queues of a failing blob are rate-limited (one window per tail).
void vfs_asset_block_enqueue(uint64_t uop_hash);

// punctual fetch counters (log telemetry): LRU hits, network misses, failures
void vfs_block_fetch_stats(size_t *hits, size_t *miss, size_t *fails, size_t *lru_mb);
#endif

#if defined(XUO_EMSC)
// stream files (web-only; see the long comment at the implementation): the
// streamed subset keeps some loose files as plan metadata only
// (VfsFile::streamable - the legacy anim muls). The chunk transfers run in
// the fetch pool's stream lane (never on the render thread): a read miss
// or an ensure demands the file's chunk loop, the pool streams it down in
// paced ranged chunks (mid-stream resume on failed/corrupt chunks) into
// <install>/<name>, and the completed file then serves bounded window
// reads from that file.
//
// vfs_stream_file_read is WARM-ONLY: it returns a borrowed buffer (valid
// until the next read of the SAME file) once the file is complete, null
// while the file is cold/still streaming/in its failure cooldown (the
// caller keeps degrading exactly like today) - and never transfers.
const uint8_t *vfs_stream_file_read(const char *name, size_t offset, uint32_t size);

// true when the plan carries `name` as a streamable file (the registry can
// acquire its bytes on demand); the bodyconv pass uses this in place of the
// mapped-file check native does
bool vfs_stream_file_available(const char *name);

// demand the COMPLETE file now: queues the file's chunk loop at the demand
// tier and waits (bounded) for the pool to deliver it - the contract stays
// "ready when true" for boot-time loads (verdata, streamed index files)
// and rarely-opened UI (facet charts); the transfers stay off the render
// thread.
bool vfs_stream_file_ensure(const char *name);

// stream-on-demand range wait for file-backed readers: waits (bounded) for
// the paced lane front to pass [offset, offset+len) of `name`'s install
// file, then hands back a borrowed read descriptor. -1 on timeout/failure -
// the caller must fail the read loudly (hollow zeros are never served
// silently); the lane keeps its pacing and the .ready marker semantics
// (reads ahead of the front wait briefly; sequential-ish loaders converge).
int vfs_stream_file_ensure_fd(const char *name, uint64_t offset, uint64_t len);

// plan lookup for file-backed readers: true when `path` resolves to a plan
// file the web boot keeps as stream-on-demand metadata (*name = stream
// registry key, *size = planned unpacked bytes). 0-size for everything else.
bool vfs_stream_file_plan(const fs_path &path, const char **name, uint64_t *size);

// progress surfaced: per-file phase/bytes/health for diagnostics.
// phase: 0 probe, 1 streaming, 2 ready, 3 failed (cooldown). `name` points
// into the registry (instances live for the whole session).
struct vfs_stream_file_stats_entry
{
    const char *name = nullptr;
    int phase = 0;
    uint64_t compressed_off = 0;
    uint64_t compressed_total = 0;
    uint64_t inflated_total = 0;
    uint64_t chunks_ok = 0;
    uint64_t chunk_failures = 0;
    int restarts = 0;
    bool resumed = false; // the inflater runs on a mid-stream resume window
};
int vfs_stream_file_stats(vfs_stream_file_stats_entry *out, int max);
#endif

// music DATA lane: complete the mp3 through the stream-file registry
// (bounded, pool-driven) and copy the finished bytes out for a memory load
// (SoLoud must never re-open the file mid-mix). Native has no lane: returns
// false (the caller keeps the plain file load).
bool vfs_music_stream_bytes(const char *fileName, std::vector<uint8_t> &out);

// reads one asset's inflated payload bytes by its uop hash, fetching the
// block into the store on demand (blocking). Serves the arena backend (web:
// packs that never materialize into the heap, e.g. the sound archive);
// materialized installs keep the mapped-pointer/trap read path, so this
// returns false there. False when unknown to the plan, a hole, or the fetch
// failed.
bool vfs_asset_read(uint64_t uop_hash, std::vector<uint8_t> &out);

// iterates a plan pack file's non-hole assets by case-insensitive pack name
// ("soundLegacyMUL.uop"); the visitor returns false to stop early. False
// when streaming is disabled or the plan has no such pack file.
bool vfs_plan_for_each_asset(
    const char *pack_name, bool (*visit)(const VfsAsset &asset, void *ctx), void *ctx);

// materializes one plan file by case-insensitive name: fetches its missing
// assets (blocking) and writes the file into the install dir (a few MB for a
// music mp3; the game opens materialized files by path). `out_path`
// (optional) receives the written file's path - the plan's case-exact name,
// which matters on case-sensitive virtual filesystems. False when the plan
// has no such file or the fetch/write failed. `force` re-materializes even
// when a file already exists at the path - a streamed install's skeleton is
// a real zero-filled file, so mere existence says nothing about content.
bool vfs_ensure_file(const char *name, fs_path *out_path = nullptr, bool force = false);

// per-file bulk form of the markers above (perf): a mapped pack's plan
// file resolves once per index build - `vfs_file_state_base` returns the
// state DB base index of the plan file mapped at `mapping_base` (SIZE_MAX
// when untracked or streaming is disabled), and `vfs_asset_stubbed_at`
// answers the per-entry question with a single state read instead of a hash
// lookup + a plan walk per object
size_t vfs_file_state_base(const uint8_t *mapping_base);
bool vfs_asset_stubbed_at(size_t base, size_t asset_index);
