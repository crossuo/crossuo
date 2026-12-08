// SPDX-License-Identifier: AGPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 CrossUO Team

// macOS gates the (deprecated) ucontext routines behind _XOPEN_SOURCE and the
// feature macro must be defined before any libc header
#if defined(__APPLE__)
#define _XOPEN_SOURCE 600
#endif

// vfs_trap implementation. See vfs_trap.h for the design contract.
//
// Threading and lock order: trap_lock (s_mutex) ->
// store_lock (the boot state mutex in vfs.cpp) -> fetch_lock (vfs_fetch).
// Resolution runs in three phases so the faulting thread never holds
// trap_lock across the backend call:
//   1. lookup/claim under trap_lock (mark covering blocks in-flight),
//   2. fetch + materialize with no trap lock held (backend),
//   3. commit + page flip under trap_lock, then wake dedup waiters.
// The backend (vfs.cpp) takes store_lock for the store write path and only
// touches fetch_lock inside the fetch, so a T1 thread holding store_lock can
// never form a cycle with a faulting thread (T1 never dereferences managed
// pages: it writes through FILE* handles only).
//
// Known async-signal-safety corners, deliberate trade-offs (a "pragmatic
// design": the handler is only async-signal-safe-ish by intent): the POSIX SIGSEGV handler takes s_mutex (a normal mutex, not a
// spinlock), waits on s_cv for in-flight dedup, and performs a blocking
// network fetch (curl) inside the handler. Everything else in the hot path
// is syscall or lock-free: mmap/mprotect/pwrite plus preallocated atomic
// counters; no logging, no allocation (fixed-size claim batches).
// Handlers are installed once; faults outside managed ranges chain to the
// previously installed action (SIG_IGN honored, default action restored and
// re-raised) - unrelated segfaults are never swallowed.

#define LOGGER_MODULE Vfs

#include "vfs_trap.h"

#include <inttypes.h>
#include <stdlib.h>
#include <string.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

#include "uop.h"

#include "common.h"
#include "vfs_stub.h"
#include <common/logging/logging.h>

// set once a refusal was reported, so a chain that re-enters (the kernel
// delivers one signal per instruction on Apple silicon, even from the same
// re-executed access) cannot loop the full dump and cannot "swallow" it.
// Declared outside the platform branch: the shared reset below clears it on
// every backend
static int s_chain_reported = 0;

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#if defined(__linux__) && defined(__GLIBC__)
#include <dlfcn.h>
#include <execinfo.h> // backtrace + dladdr, glibc only (musl has no execinfo)
#define VFS_TRAP_HAVE_BACKTRACE 1
#endif
#include <fcntl.h>
#include <stdio.h>
#include <signal.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <ucontext.h>
#include <unistd.h>
#endif

// resolution never spins past this waiting on other threads' in-flight work
#define VFS_TRAP_WAIT_DEADLINE_MS (120 * 1000)
// shutdown waits this long for in-flight resolutions before zombifying
#define VFS_TRAP_SHUTDOWN_WAIT_MS (5 * 1000)
// grace an unmap grants the last resolver after its pin drops: the faulting
// thread must return from the handler and re-execute its instruction against
// the flipped page before the pages may disappear
#define VFS_TRAP_UNMAP_SETTLE_MS 50
// transient mprotect failures get this many attempts before a page is
// declared stuck (no refault loop, no kill on transient ENOMEM)
#define VFS_TRAP_ZERO_ATTEMPTS 3
#define VFS_TRAP_ZERO_RETRY_MS 10
// fixed claim batch: keeps the fault path allocation-free; a page covered by
// more blocks than this resolves in several passes
#define VFS_TRAP_BATCH 64
// how long an unmap may wait for the kernel's own teardown of a managed
// mapping before the unmap is reported as suspicious
#define VFS_TRAP_UNMAP_SUSPICIOUS_MS 1500

namespace
{

// ---------------------------------------------------------------------------
// page state
// ---------------------------------------------------------------------------

enum vfs_trap_page_state : uint8_t
{
    trap_page_none = 0,     // protected (PROT_NONE / PAGE_NOACCESS)
    trap_page_readable = 1, // real bytes, readable
    trap_page_zeroed = 2,   // degraded: readable zeros (no stub content)
    trap_page_stubbed = 3,  // degraded: readable placeholder payload
};

enum vfs_trap_asset_state : uint8_t
{
    trap_asset_absent = 0,
    trap_asset_present = 1,
    trap_asset_inflight = 2,
};

struct vfs_trap_asset
{
    uint64_t start = 0;    // first byte of the block in the file
    uint64_t end = 0;      // one past the last byte
    uint64_t expected = 0; // exact on-wire blob size (0: unknown)
    uint32_t plan_index = 0; // asset index in the plan file (table position)
    uint8_t state = trap_asset_absent;
    // resolve-call epoch of the last failed attempt: bounds the retry loop
    // (a failed block is never re-claimed within the same resolution)
    uint32_t attempt = 0;
    // served from a stub payload; `reported` hands the transition to the
    // backend exactly once (state DB mark)
    uint8_t stubbed = 0;
    uint8_t reported = 0;
};

struct vfs_trap_mapping
{
    uint8_t *base = nullptr;
    size_t size = 0;      // mapped (file) size; pages beyond it are holes
    size_t table_end = 0; // header + section + entries (always present)
    fs_path path;
    const VfsPlan *plan = nullptr; // borrowed: the plan outlives its mappings
    size_t file_index = 0;
    bool is_pack = false;
    vfs_stub_kind stub_kind = vfs_stub_misc; // stub payload kind of the whole file
    bool sealed = false;
    // zombie: unmap/shutdown gave up waiting for a resolution and left the
    // mapping (object + pages) alive for the process lifetime; never unmapped
    // or erased again, so no in-flight resolver can touch freed state
    bool zombie = false;
    uint32_t resolve_epoch = 0;
    uint32_t resolving = 0; // resolutions in flight (pins against unmap)
    std::vector<vfs_trap_asset> assets; // pack: non-hole blocks, plan order
    std::vector<uint8_t> page_state;
    std::vector<uint32_t> page_pending; // absent blocks overlapping the page
    std::vector<uint8_t> page_stuck;    // pages whose zero-fill never landed
};

size_t os_page_size()
{
#if defined(_WIN32)
    SYSTEM_INFO info;
    GetSystemInfo(&info);
    return size_t(info.dwPageSize);
#else
    const long size = sysconf(_SC_PAGESIZE);
    return size_t(size > 0 ? size : 4096);
#endif
}

const size_t s_page_size = os_page_size();

size_t trap_page_count(size_t size)
{
    return (size + s_page_size - 1) / s_page_size;
}

size_t trap_page_of(uint64_t offset)
{
    return size_t(offset / s_page_size);
}

// bytes of `m` the page holds (the last page is only partially backed)
uint64_t trap_page_span(size_t page, const vfs_trap_mapping &m)
{
    const uint64_t start = uint64_t(page) * s_page_size;
    const uint64_t end = start + s_page_size;
    return (end > m.size ? m.size : end) - start;
}

// ---------------------------------------------------------------------------
// os primitives: RW-backed shared mapping + per-page protection
// ---------------------------------------------------------------------------

#if defined(_WIN32)

uint8_t *os_map_rw(const fs_path &path, size_t *out_size)
{
    *out_size = 0;
    const auto &wide = fs_path_wstr(path);
    HANDLE file = CreateFileW(
        wide.c_str(),
        GENERIC_READ | GENERIC_WRITE,
        FILE_SHARE_READ | FILE_SHARE_WRITE,
        nullptr,
        OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL,
        nullptr);
    if (file == INVALID_HANDLE_VALUE)
        return nullptr;
    LARGE_INTEGER size;
    if (!GetFileSizeEx(file, &size) || size.QuadPart <= 0)
    {
        CloseHandle(file);
        return nullptr;
    }
    HANDLE map = CreateFileMappingW(file, nullptr, PAGE_READWRITE, 0, 0, nullptr);
    CloseHandle(file);
    if (!map)
        return nullptr;
    // the view is write-backed (FILE_MAP_ALL_ACCESS): store writes through a
    // separate handle stay coherent with the mapping - the standard sparse
    // materialization technique on Windows
    void *view = MapViewOfFile(map, FILE_MAP_ALL_ACCESS, 0, 0, 0);
    CloseHandle(map);
    if (!view)
        return nullptr;
    *out_size = size_t(size.QuadPart);
    return static_cast<uint8_t *>(view);
}

void os_unmap(uint8_t *base, size_t size)
{
    (void)size;
    UnmapViewOfFile(base);
}

bool os_protect(uint8_t *base, size_t size, DWORD protection)
{
    DWORD old = 0;
    return VirtualProtect(base, size, protection, &old) != 0;
}

bool os_protect_none(uint8_t *base, size_t size)
{
    return os_protect(base, size, PAGE_NOACCESS);
}

bool os_protect_read(uint8_t *base, size_t size)
{
    return os_protect(base, size, PAGE_READONLY);
}

bool os_protect_read_write(uint8_t *base, size_t size)
{
    return os_protect(base, size, PAGE_READWRITE);
}

#else // POSIX

uint8_t *os_map_rw(const fs_path &path, size_t *out_size)
{
    *out_size = 0;
    // O_RDWR (not O_RDONLY): the mapping must observe store writes made
    // through a separate fd (coherent via the page cache), and must stay
    // MAP_SHARED - never COW
    const int fd = open(fs_path_ascii(path), O_RDWR);
    if (fd < 0)
        return nullptr;
    struct stat st;
    memset(&st, 0, sizeof(st));
    size_t size = 0;
    uint8_t *base = nullptr;
    if (fstat(fd, &st) == 0 && st.st_size > 0)
    {
        size = size_t(st.st_size);
        void *mapped = mmap(
            nullptr,
            trap_page_count(size) * s_page_size,
            PROT_READ | PROT_WRITE,
            MAP_SHARED,
            fd,
            0);
        if (mapped != MAP_FAILED)
            base = static_cast<uint8_t *>(mapped);
    }
    close(fd);
    if (!base)
        return nullptr;
    *out_size = size;
    return base;
}

void os_unmap(uint8_t *base, size_t size)
{
    munmap(base, trap_page_count(size) * s_page_size);
}

bool os_protect(uint8_t *base, size_t size, int protection)
{
    return mprotect(base, size, protection) == 0;
}

bool os_protect_none(uint8_t *base, size_t size)
{
    return os_protect(base, size, PROT_NONE);
}

bool os_protect_read(uint8_t *base, size_t size)
{
    return os_protect(base, size, PROT_READ);
}

bool os_protect_read_write(uint8_t *base, size_t size)
{
    return os_protect(base, size, PROT_READ | PROT_WRITE);
}

#endif // defined(_WIN32)

// ---------------------------------------------------------------------------
// module state
// ---------------------------------------------------------------------------

enum vfs_trap_counter
{
    trap_faults = 0,
    trap_resolved,
    trap_zeroed,
    trap_stubbed,
    trap_stub_served,
    trap_dedup_waits,
    trap_chained,
    trap_flips,
    trap_shutdown_faults, // faults handled after the handler was uninstalled
    trap_handler_entries, // every delivery of SIGSEGV/SIGBUS to our handler
    trap_counter_count
};

std::atomic<uint64_t> s_counters[trap_counter_count] = {};
std::mutex s_mutex; // trap_lock (lock order: see file head)
std::condition_variable s_cv; // in-flight commit notifications
std::vector<std::unique_ptr<vfs_trap_mapping>> s_mappings;
uint32_t s_resolving = 0; // resolutions in flight across all mappings
vfs_trap_backend s_backend;
bool s_handler_installed = false;
bool s_report_counters = false;
// escape hatch (--streaming-trap=off): new mappings never protect pages
bool s_traps = true;

// the last chained fault, kept for the end-of-run report: written by the
// fault path before it chains (so a report that follows a crash names the
// mapping, page and frame that were refused); "why" is a string literal, so
// storing its pointer is allocation-free and signal-path safe. `m` is null
// when the address is not inside a managed mapping.
const char *s_chain_reason = nullptr;
uint8_t *s_chain_addr = nullptr;
uint8_t *s_chain_base = nullptr;
uint64_t s_chain_offset = 0;
size_t s_chain_page = 0;
int s_chain_page_state = -1;
uint32_t s_chain_pending = 0;
uint8_t s_chain_stuck = 0;
uint8_t s_chain_flags = 0; // 1: sealed, 2: zombie, 4: traps enabled
#if defined(VFS_TRAP_HAVE_BACKTRACE)
void *s_chain_frames[4] = {};
#endif
int s_chain_frame_count = 0;

void trap_record_chain(const char *reason, const uint8_t *addr, const vfs_trap_mapping *m)
{
    s_chain_reason = reason;
    s_chain_addr = const_cast<uint8_t *>(addr);
    if (m != nullptr)
    {
        s_chain_base = m->base;
        s_chain_offset = addr != nullptr ? uint64_t(addr - m->base) : 0;
        s_chain_page = trap_page_of(s_chain_offset);
        if (s_chain_page < m->page_state.size())
        {
            s_chain_page_state = int(m->page_state[s_chain_page]);
            s_chain_pending = m->page_pending[s_chain_page];
            s_chain_stuck = m->page_stuck[s_chain_page];
        }
        s_chain_flags = uint8_t((m->sealed ? 1 : 0) | (m->zombie ? 2 : 0) | (s_traps ? 4 : 0));
    }
    else
    {
        s_chain_base = nullptr;
        s_chain_offset = 0;
        s_chain_page = 0;
        s_chain_page_state = -1;
        s_chain_pending = 0;
        s_chain_stuck = 0;
        s_chain_flags = uint8_t(s_traps ? 4 : 0);
    }
#if defined(VFS_TRAP_HAVE_BACKTRACE)
    s_chain_frame_count = backtrace(s_chain_frames, int(countof(s_chain_frames)));
#else
    s_chain_frame_count = 0; // symbols are resolved at the shutdown report instead
#endif
}

// increments and returns the new value (the shutdown-fault latch reads its
// first hit); relaxed is enough - only the owner thread compares
uint64_t trap_counter_inc(vfs_trap_counter which, uint64_t delta = 1)
{
    return s_counters[which].fetch_add(delta, std::memory_order_relaxed) + delta;
}

uint64_t trap_counter_get(vfs_trap_counter which)
{
    return s_counters[which].load(std::memory_order_relaxed);
}

uint64_t trap_now_ms()
{
    return uint64_t(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch())
            .count());
}

// ---------------------------------------------------------------------------
// registry
// ---------------------------------------------------------------------------

// the registry is small (one entry per managed file), so faults pay a linear
// scan under trap_lock; containment is [base, base + size)
vfs_trap_mapping *trap_find(const uint8_t *addr)
{
    for (auto &mapping : s_mappings)
    {
        if (addr >= mapping->base && addr < mapping->base + mapping->size)
            return mapping.get();
    }
    return nullptr;
}

vfs_trap_mapping *trap_find_base(const uint8_t *base)
{
    for (auto &mapping : s_mappings)
    {
        if (mapping->base == base)
            return mapping.get();
    }
    return nullptr;
}

// pins a mapping against unmap for the duration of a resolution; call and
// release under trap_lock (unmap waits for the pin to drop - or zombifies -
// before munmap, so a resolver can never run against a freed mapping)
void trap_pin(vfs_trap_mapping *m)
{
    m->resolving++;
    s_resolving++;
}

void trap_unpin(vfs_trap_mapping *m)
{
    std::lock_guard<std::mutex> lock(s_mutex);
    if (m->resolving == 0)
        return;
    m->resolving--;
    s_resolving--;
    if (m->resolving == 0)
        s_cv.notify_all();
}

// ---------------------------------------------------------------------------
// coverage updates (callers hold trap_lock)
// ---------------------------------------------------------------------------

// flips every fully-covered page overlapping [start, end) to readable; a
// page degraded to zeros is promoted to real when its last absent block
// lands - the MAP_SHARED mapping already shows the bytes the store writer put
// down (callers hold trap_lock)
void trap_flip_pages(vfs_trap_mapping &m, uint64_t start, uint64_t end)
{
    size_t page = trap_page_of(start);
    const size_t last = trap_page_of(end > 0 ? end - 1 : 0);
    for (; page <= last && page < m.page_state.size(); ++page)
    {
        if (m.page_pending[page] != 0 || m.page_state[page] == trap_page_readable)
            continue;
        const size_t len = size_t(trap_page_span(page, m));
        if (!os_protect_read(m.base + page * s_page_size, len))
        {
            LOG_WARN(
                "vfs_trap: flip failed page %zu of %s (offset %zu): errno %d",
                page,
                fs_path_ascii(m.path),
                page * s_page_size,
                errno);
            continue; // stays protected: the next fault re-runs resolution
        }
        if (m.page_state[page] == trap_page_none)
            trap_counter_inc(trap_flips);
        m.page_state[page] = trap_page_readable;
        m.page_stuck[page] = 0;
    }
}

void trap_mark_present(vfs_trap_mapping &m, size_t asset_index)
{
    auto &asset = m.assets[asset_index];
    asset.state = trap_asset_present;
    const size_t first = trap_page_of(asset.start);
    const size_t last = trap_page_of(asset.end > 0 ? asset.end - 1 : 0);
    for (size_t page = first; page <= last && page < m.page_pending.size(); ++page)
    {
        if (m.page_pending[page] > 0)
            m.page_pending[page]--;
    }
    trap_flip_pages(m, asset.start, asset.end);
}

// true when every byte of [start, end) sits on a readable page
bool trap_range_covered(const vfs_trap_mapping &m, uint64_t start, uint64_t end)
{
    if (m.sealed)
        return true;
    size_t page = trap_page_of(start);
    const size_t last = trap_page_of(end > 0 ? end - 1 : 0);
    for (; page <= last && page < m.page_state.size(); ++page)
    {
        if (m.page_state[page] == trap_page_none)
            return false;
    }
    return true;
}

// first asset whose range may cover `offset` (assets are ascending and
// non-overlapping in the planned layout)
size_t trap_first_candidate(const vfs_trap_mapping &m, uint64_t offset)
{
    size_t low = 0, high = m.assets.size();
    while (low < high)
    {
        const size_t mid = low + (high - low) / 2;
        if (m.assets[mid].end <= offset)
            low = mid + 1;
        else
            high = mid;
    }
    return low;
}

// rewrites the pack's on-disk entry as a stored (Flags=0) block of the stub
// bytes actually placed, so the asset becomes visible to UopLoadFile on the
// next boot (mid-session tables are already parsed and need no patch). The
// entry keeps the plan's DecompressedSize/Hash/Checksum and advertises only
// the stored span, so the presence check still reports the asset absent
// and a real blob heals it (the state DB stays the source of truth).
void trap_stub_patch_entry(vfs_trap_mapping &m, size_t index, uint32_t stored_len, size_t fill_page)
{
    if (!m.is_pack)
        return;
    const auto &trap_asset = m.assets[index];
    const auto &asset = m.plan->files[m.file_index].assets[trap_asset.plan_index];
    UopFileEntry entry;
    entry.Offset = asset.file_offset;
    entry.MetadataSize = asset.ml;
    entry.CompressedSize = stored_len;
    entry.DecompressedSize = uint32_t(asset.ul);
    entry.Hash = asset.uop_hash;
    entry.Checksum = asset.mc;
    entry.Flags = 0;
    // the record may straddle a page boundary: flip [pos, pos+size) writable
    const uint64_t pos = sizeof(UopHeader) + sizeof(UopSection) +
                         sizeof(UopFileEntry) * trap_asset.plan_index;
    if (pos + sizeof(entry) > m.table_end)
        return;
    const size_t first = trap_page_of(pos);
    const size_t last = trap_page_of(pos + sizeof(entry) - 1);
    for (size_t page = first; page <= last && page < m.page_state.size(); ++page)
    {
        const size_t len = size_t(trap_page_span(page, m));
        if (!os_protect_read_write(m.base + page * s_page_size, len))
            return; // leave the entry untouched: the asset stays invisible
    }
    memcpy(m.base + pos, &entry, sizeof(entry));
    for (size_t page = first; page <= last && page < m.page_state.size(); ++page)
    {
        const size_t len = size_t(trap_page_span(page, m));
        // a table page can also carry an absent block's payload: restore its
        // guard, or the patch would leave those bytes readable and the block
        // would silently read sparse zeros instead of healing on demand
        // (the page being filled is handled by the caller's own flip)
        if (page != fill_page && m.page_state[page] == trap_page_none)
            os_protect_none(m.base + page * s_page_size, len);
        else
            os_protect_read(m.base + page * s_page_size, len);
    }
}

// serves the still-absent sub-ranges of every protected page overlapping
// [start, end) with the file kind's stub payload (plain zeros when the
// kind has no payload content or the payload cannot fit), preserving
// entry-table and present-block bytes. Stubs only ever occupy the block's
// planned stored span ([start + ml, start + ml + min(ul, stored)): the
// decompressed readers take the memcpy path of DecompressBlock, which pads
// the tail with zeros, and raw-pointer readers never walk past what the
// header short-circuits. Deterministic generators write straight into the
// mapping: no allocation, and the cost is bounded by the page - the same
// guarantees the plain zero-fill path gave. Per-asset stub transitions are flagged
// (`stubbed`) and reported by trap_report_stubs once, with no trap lock
// held. Entry-table patches are deferred until the page is readable again:
// patching mid-fill would restore protection under the writer's feet.
// Transient mprotect failures (memory-pressure ENOMEM) are retried; a
// persistent failure leaves the page protected but marks it zeroed and
// stuck, so the next fault chains instead of refault-looping (no
// infinite loop, no process kill on a transient failure).
void trap_stub_fill(vfs_trap_mapping &m, uint64_t start, uint64_t end)
{
    size_t page = trap_page_of(start);
    const size_t last = trap_page_of(end > 0 ? end - 1 : 0);
    for (; page <= last && page < m.page_state.size(); ++page)
    {
        if (m.page_state[page] != trap_page_none)
            continue;
        const size_t page_offset = page * s_page_size;
        const size_t len = size_t(trap_page_span(page, m));
        uint8_t *const at = m.base + page_offset;
        struct vfs_trap_patch
        {
            size_t index;
            uint32_t stored_len;
        };
        vfs_trap_patch patches[VFS_TRAP_BATCH];
        size_t patch_count = 0;
        bool flipped = false;
        size_t page_nonzero = 0;
        for (int attempt = 0; attempt < VFS_TRAP_ZERO_ATTEMPTS && !flipped; ++attempt)
        {
            if (attempt > 0)
                std::this_thread::sleep_for(std::chrono::milliseconds(VFS_TRAP_ZERO_RETRY_MS));
            if (!os_protect_read_write(at, len))
                continue;
            patch_count = 0;
            page_nonzero = 0;
            for (size_t i = trap_first_candidate(m, page_offset); i < m.assets.size(); ++i)
            {
                auto &trap_asset = m.assets[i];
                if (trap_asset.start >= page_offset + len)
                    break;
                if (trap_asset.state == trap_asset_present)
                    continue;
                if (trap_asset.stubbed == 0)
                {
                    // the payload lives behind the block's metadata and can
                    // never exceed the block's planned stored span
                    const auto &asset =
                        m.plan->files[m.file_index].assets[trap_asset.plan_index];
                    const uint64_t payload = trap_asset.start + asset.ml;
                    const uint64_t stored =
                        trap_asset.end > payload ? trap_asset.end - payload : 0;
                    const uint64_t capacity =
                        stored < uint64_t(asset.ul) ? stored : uint64_t(asset.ul);
                    if (capacity >= vfs_stub_min_payload(m.stub_kind))
                    {
                        const uint64_t from =
                            payload > page_offset ? payload : page_offset;
                        const uint64_t to = payload + capacity < page_offset + len
                                                ? payload + capacity
                                                : page_offset + len;
                        if (to > from)
                        {
                            page_nonzero += vfs_stub_fill_slice(
                                m.stub_kind,
                                asset.ul,
                                m.is_pack,
                                from - payload,
                                at + size_t(from - page_offset),
                                size_t(to - from));
                        }
                        if (patch_count < VFS_TRAP_BATCH)
                        {
                            patches[patch_count].index = i;
                            patches[patch_count].stored_len = uint32_t(capacity);
                            ++patch_count;
                        }
                        // more than VFS_TRAP_BATCH blocks sharing one page is
                        // a degenerate layout: the surplus keeps a zeroed
                        // entry (the asset simply stays invisible)
                    }
                    trap_asset.stubbed = 1;
                }
            }
            flipped = os_protect_read(at, len);
        }
        if (!flipped)
        {
            // pragmatic corner: this logs from the fault path, but only
            // after retries against a persistent os failure
            LOG_ERROR("vfs_trap: stub fill stuck (mprotect failed) on %s", fs_path_ascii(m.path));
            m.page_state[page] = trap_page_zeroed;
            m.page_stuck[page] = 1;
            continue;
        }
        // the page is readable again: entry patches may flip table pages now
        for (size_t p = 0; p < patch_count; ++p)
            trap_stub_patch_entry(m, patches[p].index, patches[p].stored_len, page);
        m.page_state[page] = page_nonzero != 0 ? trap_page_stubbed : trap_page_zeroed;
        trap_counter_inc(trap_flips);
    }
}

// one covering block handed to the backend for resolution (definition below;
// the fill helper above only flags transitions)
void trap_block_of(const vfs_trap_mapping &m, size_t asset_index, uint64_t fault_offset, vfs_trap_block *out);

// hands every not-yet-reported stub transition overlapping [start, end) to
// hands every not-yet-reported stub transition overlapping [start, end) to
// the backend's `stubbed` hook (state DB mark, counters), with no trap lock
// held
void trap_report_stubs(vfs_trap_mapping &m, uint64_t start, uint64_t end)
{
    if (s_backend.stubbed == nullptr)
        return;
    for (;;)
    {
        vfs_trap_block blocks[VFS_TRAP_BATCH];
        size_t count = 0;
        {
            std::lock_guard<std::mutex> lock(s_mutex);
            for (size_t i = trap_first_candidate(m, start); i < m.assets.size(); ++i)
            {
                auto &trap_asset = m.assets[i];
                if (trap_asset.start >= end)
                    break;
                if (trap_asset.stubbed == 0 || trap_asset.reported != 0)
                    continue;
                trap_asset.reported = 1;
                trap_block_of(m, i, start, &blocks[count]);
                if (++count == VFS_TRAP_BATCH)
                    break;
            }
        }
        for (size_t i = 0; i < count; ++i)
        {
            if (s_backend.stubbed != nullptr)
                s_backend.stubbed(s_backend.context, &blocks[i]);
            trap_counter_inc(trap_stubbed);
        }
        if (count < VFS_TRAP_BATCH)
            break;
    }
}

// ---------------------------------------------------------------------------
// resolution (three phases, see file head)
// ---------------------------------------------------------------------------

void trap_block_of(
    const vfs_trap_mapping &m, size_t asset_index, uint64_t fault_offset, vfs_trap_block *out)
{
    const auto &asset = m.plan->files[m.file_index].assets[m.assets[asset_index].plan_index];
    out->file_index = uint32_t(m.file_index);
    out->asset_index = m.assets[asset_index].plan_index;
    out->tail = asset.blob.c_str();
    out->expected = asset.ct == 0 ? uint64_t(asset.ul) : uint64_t(asset.cl);
    out->offset = fault_offset;
    out->is_loose = !m.is_pack;
}

// claims up to `cap` absent covering blocks (marks them in-flight); returns
// the claimed count. `waited` reports whether some covering block is
// in-flight in another thread (dedup wait) even when nothing was claimed.
size_t trap_claim(
    vfs_trap_mapping &m,
    uint64_t start,
    uint64_t end,
    uint32_t epoch,
    vfs_trap_block *blocks,
    uint32_t *claimed,
    size_t cap,
    bool *waited)
{
    size_t count = 0;
    for (size_t i = trap_first_candidate(m, start); i < m.assets.size(); ++i)
    {
        auto &asset = m.assets[i];
        if (asset.start >= end)
            break;
        if (asset.state == trap_asset_present)
            continue;
        if (asset.state == trap_asset_inflight ||
            (asset.state == trap_asset_absent && asset.attempt == epoch))
        {
            if (asset.state == trap_asset_inflight)
                *waited = true;
            continue;
        }
        asset.state = trap_asset_inflight;
        trap_block_of(m, i, start, &blocks[count]);
        claimed[count] = uint32_t(i);
        if (++count == cap)
            break;
    }
    return count;
}

// one synchronous resolution of [start, end); returns true when every
// covering byte is readable afterwards (present, or degraded to zeros)
bool trap_resolve_range(vfs_trap_mapping &m, uint64_t start, uint64_t end, bool allow_zero)
{
    {
        std::lock_guard<std::mutex> lock(s_mutex);
        m.resolve_epoch++;
    }
    const uint32_t epoch = m.resolve_epoch;
    const uint64_t deadline = trap_now_ms() + VFS_TRAP_WAIT_DEADLINE_MS;
    bool any_failed = false;
    for (;;)
    {
        vfs_trap_block blocks[VFS_TRAP_BATCH];
        uint32_t claimed[VFS_TRAP_BATCH];
        bool waited = false;
        size_t count = 0;
        {
            // phase 1: claim work under trap_lock
            std::lock_guard<std::mutex> lock(s_mutex);
            count = trap_claim(m, start, end, epoch, blocks, claimed, VFS_TRAP_BATCH, &waited);
        }
        if (count == 0)
        {
            bool covered = false;
            {
                std::lock_guard<std::mutex> lock(s_mutex);
                covered = trap_range_covered(m, start, end);
            }
            if (covered || !waited || trap_now_ms() > deadline)
                break;
            // in-flight elsewhere: wait for the commit, then re-check (dedup)
            trap_counter_inc(trap_dedup_waits);
            std::unique_lock<std::mutex> lock(s_mutex);
            s_cv.wait_for(lock, std::chrono::milliseconds(VFS_TRAP_WAIT_DEADLINE_MS));
            continue;
        }
        // phase 2: backend call with no trap lock held (fetch + store writer)
        for (size_t i = 0; i < count; ++i)
        {
            const bool done =
                s_backend.ensure ? s_backend.ensure(s_backend.context, &blocks[i]) : false;
            // phase 3: commit + flip under trap_lock, wake dedup waiters
            {
                std::lock_guard<std::mutex> lock(s_mutex);
                auto &asset = m.assets[claimed[i]];
                if (done)
                {
                    trap_mark_present(m, claimed[i]);
                }
                else
                {
                    asset.state = trap_asset_absent;
                    asset.attempt = epoch; // do not re-claim within this call
                }
            }
            s_cv.notify_all();
            any_failed |= !done;
        }
    }
    if (any_failed)
    {
        if (!allow_zero)
            return false;
        {
            std::lock_guard<std::mutex> lock(s_mutex);
            trap_stub_fill(m, start, end);
        }
        trap_report_stubs(m, start, end);
        trap_counter_inc(trap_zeroed);
    }
    return true;
}

// initial presence: the entry table is the on-disk truth for packs (the
// store writer patches the block's Offset in place when the block lands); for
// loose files
// the state DB byte is the only truth (the sparse skeleton file matches the
// planned size but holds no content). Runs while every page is still
// readable, so the table reads cannot fault.
bool trap_asset_present_on_disk(
    const vfs_trap_mapping &m,
    size_t asset_index,
    const uint8_t *file_states)
{
    const auto &trap_asset_range = m.assets[asset_index];
    const auto &asset = m.plan->files[m.file_index].assets[trap_asset_range.plan_index];
    if (m.is_pack)
        return vfs_store_pack_asset_present(
            m.base, uint64_t(m.size), trap_asset_range.plan_index, asset);
    return file_states != nullptr && file_states[trap_asset_range.plan_index] == vfs_fetched;
}

// ---------------------------------------------------------------------------
// fault handling core
// ---------------------------------------------------------------------------

// a page whose zero-fill never landed (persistent mprotect failure): reads
// cannot be served, the caller must chain instead of refault-looping
bool trap_page_stuck_at(const vfs_trap_mapping &m, uint64_t offset)
{
    if (m.sealed)
        return false;
    const size_t page = trap_page_of(offset);
    return page < m.page_stuck.size() && m.page_stuck[page] != 0;
}

// address -> mapping -> covering page resolution; false when the address is
// not ours (caller chains to the previous handler)
bool trap_handle_fault(uint8_t *addr)
{
    vfs_trap_mapping *m = nullptr;
    uint64_t offset = 0;
    bool sealed = false;
    {
        std::lock_guard<std::mutex> lock(s_mutex);
        m = trap_find(addr);
        if (!m)
        {
            trap_record_chain("address outside every managed mapping", addr, nullptr);
            return false;
        }
        offset = uint64_t(addr - m->base);
        if (offset >= m->size)
        {
            trap_record_chain("address past the mapped file end", addr, nullptr);
            return false; // exact end-of-file boundary: not ours
        }
        trap_counter_inc(trap_faults);
        if (m->sealed)
        {
            sealed = true;
        }
        else if (trap_page_stuck_at(*m, offset))
        {
            // degraded page: chain (anti-loop)
            trap_record_chain("degraded page (mprotect never landed)", addr, m);
            return false;
        }
        else
        {
            trap_pin(m); // alive until the resolution completes
        }
    }
    if (sealed)
    {
        // cannot happen (sealed files map plain readable); make it so anyway
        std::lock_guard<std::mutex> lock(s_mutex);
        if (os_protect_read(m->base, trap_page_count(m->size) * s_page_size))
        {
            memset(m->page_state.data(), trap_page_readable, m->page_state.size());
            trap_counter_inc(trap_flips, m->page_state.size());
        }
        return true;
    }
    // resolve the whole faulting page: page granularity is the flip unit, so
    // every block touching it must land before the instruction can proceed
    const size_t page = trap_page_of(offset);
    const uint64_t start = uint64_t(page) * s_page_size;
    const uint64_t len = trap_page_span(page, *m);
    const bool ok = trap_resolve_range(*m, start, start + len, true);
    trap_unpin(m);
    if (!ok)
    {
        trap_record_chain("resolver refused the range (no backend / not registered)", addr, m);
        return false;
    }
    trap_counter_inc(trap_resolved);
    return true;
}

// ---------------------------------------------------------------------------
// fault handlers
// ---------------------------------------------------------------------------

#if defined(_WIN32)

long NTAPI trap_veh(PEXCEPTION_POINTERS info)
{
    if (!info || !info->ExceptionRecord)
        return EXCEPTION_CONTINUE_SEARCH;
    if (info->ExceptionRecord->ExceptionCode != EXCEPTION_ACCESS_VIOLATION)
        return EXCEPTION_CONTINUE_SEARCH;
    // ExceptionInformation[1] is the inaccessible address for both reads
    // ([0] == 0) and writes ([0] == 1); a write can never be satisfied by
    // resolving bytes - it would refault forever (livelock), so chain
    if (vfs_trap_fault_is_write(info->ExceptionRecord))
    {
        trap_counter_inc(trap_chained);
        return EXCEPTION_CONTINUE_SEARCH; // game bug: the default path crashes
    }
    auto *addr = reinterpret_cast<uint8_t *>(info->ExceptionRecord->ExceptionInformation[1]);
    if (trap_handle_fault(addr))
        return EXCEPTION_CONTINUE_EXECUTION; // the faulting access re-runs
    trap_counter_inc(trap_chained);
    return EXCEPTION_CONTINUE_SEARCH; // real bug: the default path crashes
}

#else // POSIX

// POSIX fault routes: Linux delivers protection faults on any mapping as
// SIGSEGV/SEGV_ACCERR, but macOS raises SIGBUS for permission faults on
// file-backed mappings (KERN_PROTECTION_FAILURE) and SIGSEGV for anonymous
// ones - both signals must carry the handler or a trap page kills the
// process. Each signal keeps its own previous action.
#ifdef __APPLE__
#define VFS_TRAP_SIG_COUNT 2
static const int s_trap_signals[VFS_TRAP_SIG_COUNT] = { SIGSEGV, SIGBUS };
#else
#define VFS_TRAP_SIG_COUNT 1
static const int s_trap_signals[VFS_TRAP_SIG_COUNT] = { SIGSEGV };
#endif

struct sigaction s_previous_action[VFS_TRAP_SIG_COUNT];
bool s_previous_valid[VFS_TRAP_SIG_COUNT] = {};

void trap_dump_panic(int sig, siginfo_t *info, void *context);
void trap_dump_panic_to(FILE *out, int sig);

// one line per refusal plus a symbolised stack, written to `path` when it can
// be opened (a build-flag switch names it) and always to stderr
void trap_dump_panic_to(FILE *out, int sig)
{
    const char *reason = s_chain_reason != nullptr ? s_chain_reason : "(not recorded)";
    fprintf(
        out,
        "vfs_trap: chained SIG%s (%s) at %p\n"
        "  mapping: base %p offset %llu page %zu page_state %d pending %u stuck %u "
        "sealed %d zombie %d traps %d\n",
        sig == SIGBUS ? "BUS" : (sig == SIGSEGV ? "SEGV" : "?"),
        reason,
        (void *)s_chain_addr,
        (void *)s_chain_base,
        (unsigned long long)s_chain_offset,
        s_chain_page,
        s_chain_page_state,
        s_chain_pending,
        s_chain_stuck,
        (s_chain_flags & 1) != 0,
        (s_chain_flags & 2) != 0,
        (s_chain_flags & 4) != 0);
    const uint64_t faults = trap_counter_get(trap_faults);
    const uint64_t resolved = trap_counter_get(trap_resolved);
    const uint64_t zeroed = trap_counter_get(trap_zeroed);
    const uint64_t stubbed = trap_counter_get(trap_stubbed);
    const uint64_t chained = trap_counter_get(trap_chained);
    const uint64_t flips = trap_counter_get(trap_flips);
    fprintf(
        out,
        "  counters: faults %" PRIu64 " resolved %" PRIu64 " zeroed %" PRIu64 " stubbed %" PRIu64
        " chained %" PRIu64 " flips %" PRIu64 " registry %zu\n",
        faults,
        resolved,
        zeroed,
        stubbed,
        chained,
        flips,
        s_mappings.size());
    for (int i = 0; i < s_chain_frame_count; ++i)
    {
#if defined(VFS_TRAP_HAVE_BACKTRACE)
        Dl_info info{};
        if (dladdr(s_chain_frames[i], &info) != 0 && info.dli_sname != nullptr)
        {
            fprintf(
                out,
                "  #%d %s + 0x%llx\n",
                i,
                info.dli_sname,
                (unsigned long long)(uintptr_t)((const char *)s_chain_frames[i] -
                                                (const char *)info.dli_saddr));
            continue;
        }
        // backtrace builds only: without VFS_TRAP_HAVE_BACKTRACE the
        // frames array does not exist and the chain loop never runs
        fprintf(out, "  #%d %p\n", i, s_chain_frames[i]);
#endif
    }
    fflush(out);
}

void trap_dump_panic(int sig, siginfo_t *info, void *context)
{
    (void)info;
    (void)context;
    if (__atomic_exchange_n(&s_chain_reported, 1, __ATOMIC_RELAXED) != 0)
        return;
    trap_dump_panic_to(stderr, sig);
    // the crash that follows is the pre-trap one: hand the signal to the
    // default disposition. Anything else round-trips through the very latch
    // that refused it (the kernel delivers one signal per faulting access,
    // and a raise() from our own handler is swallowed on Linux), which is how
    // a refused fault could kill the process without ever being reported
    if (sig == SIGSEGV || sig == SIGBUS || sig == SIGABRT || sig == SIGFPE || sig == SIGILL)
        signal(sig, SIG_DFL);
    const char *dump = getenv("VFS_TRAP_DUMP");
    if (dump != nullptr && *dump != '\0')
    {
        if (FILE *out = fopen(dump, "w"))
        {
            trap_dump_panic_to(out, sig);
            fclose(out);
        }
    }
}

// chains to whatever was installed before us; the default action is restored
// and re-raised (never returns) so a foreign segfault still crashes
void trap_chain(int sig, siginfo_t *info, void *context)
{
    int slot = -1;
    for (int i = 0; i < VFS_TRAP_SIG_COUNT; i++)
    {
        if (s_trap_signals[i] == sig)
            slot = i;
    }
    const bool valid = slot >= 0 && s_previous_valid[slot];
    const struct sigaction &previous = slot >= 0 ? s_previous_action[slot] : s_previous_action[0];
    if (valid && (previous.sa_flags & SA_SIGINFO))
    {
        previous.sa_sigaction(sig, info, context);
        return;
    }
    if (valid && previous.sa_handler != SIG_DFL)
    {
        if (previous.sa_handler != SIG_IGN)
            previous.sa_handler(sig);
        return;
    }
    // about to recreate the pre-trap crash: leave the refusal (mapping, page
    // state, reason) somewhere a crash report can be matched against
    trap_dump_panic(sig, info, context);
    signal(sig, SIG_DFL);
    raise(sig);
}

void trap_sigaction(int sig, siginfo_t *info, void *context)
{
    trap_counter_inc(trap_handler_entries);
    // protection faults (holes) arrive as SEGV_ACCERR; SEGV_MAPERR is for
    // addresses outside any mapping, which the range check rejects below.
    // macOS SIGBUS carries Apple's BUS_* codes (and reports protection
    // failures with KERN_PROTECTION_FAILURE), so the ownership range check
    // below is the only reliable discriminator there
    if (
        sig != SIGBUS && info->si_code != SEGV_ACCERR && info->si_code != SEGV_MAPERR)
    {
        trap_counter_inc(trap_chained);
        trap_record_chain("foreign signal (not an access/protection fault)", nullptr, nullptr);
        trap_chain(sig, info, context);
        return;
    }
    // a write to a flipped (PROT_READ) page of our mapping is a game bug: no
    // resolution can satisfy it and resolving would livelock - restore the
    // pre-trap crash behavior
    if (vfs_trap_fault_is_write(context))
    {
        trap_counter_inc(trap_chained);
        trap_record_chain(
            "write to a trap page", reinterpret_cast<uint8_t *>(info->si_addr), nullptr);
        trap_chain(sig, info, context);
        return;
    }
    if (trap_handle_fault(reinterpret_cast<uint8_t *>(info->si_addr)))
    {
        // the faulting instruction re-executes against the flipped page
        return;
    }
    trap_counter_inc(trap_chained);
    trap_chain(sig, info, context);
}

#endif // defined(_WIN32)

// prints what the run saw and rearms the counters for the next boot. Called
// with every mapping already forgotten (see vfs_trap_shutdown): the report
// exists so a shutdown-time crash has a readable "what was still protected"
// trace next to it. Idle by default.
void vfs_trap_report_and_reset()
{
    const uint64_t faults = trap_counter_get(trap_faults);
    const uint64_t chained = trap_counter_get(trap_chained);
    const uint64_t shutdown_faults = trap_counter_get(trap_shutdown_faults);
    const bool interesting = chained != 0 || shutdown_faults != 0;
    if (s_report_counters || interesting)
    {
        LOG_INFO(
            "vfs_trap: faults %" PRIu64 " resolved %" PRIu64 " zeroed %" PRIu64 " stubbed %" PRIu64
            " stub_served %" PRIu64 " dedup_waits %" PRIu64 " chained %" PRIu64 " flips %" PRIu64
            " shutdown_faults %" PRIu64 " handler_entries %" PRIu64,
            faults,
            trap_counter_get(trap_resolved),
            trap_counter_get(trap_zeroed),
            trap_counter_get(trap_stubbed),
            trap_counter_get(trap_stub_served),
            trap_counter_get(trap_dedup_waits),
            chained,
            trap_counter_get(trap_flips),
            shutdown_faults,
            trap_counter_get(trap_handler_entries));
        if (s_chain_reason != nullptr)
        {
            LOG_WARN(
                "vfs_trap: last chained fault at %p (%s) mapping %p offset %llu page %zu "
                "state %d pending %u stuck %u",
                (void *)s_chain_addr,
                s_chain_reason,
                (void *)s_chain_base,
                (unsigned long long)s_chain_offset,
                s_chain_page,
                s_chain_page_state,
                s_chain_pending,
                unsigned(s_chain_stuck));
        }
    }
    for (auto &counter : s_counters)
        counter.store(0, std::memory_order_relaxed);
    s_chain_reason = nullptr;
    s_chain_addr = nullptr;
    s_chain_base = nullptr;
    s_chain_offset = 0;
    s_chain_page = 0;
    s_chain_page_state = -1;
    s_chain_pending = 0;
    s_chain_stuck = 0;
    s_chain_flags = 0;
    s_chain_frame_count = 0;
    __atomic_store_n(&s_chain_reported, 0, __ATOMIC_RELAXED);
}

#if !defined(_WIN32)
static void trap_shutdown_dispatch_forward(void);
#endif

} // namespace

void vfs_trap_shutdown()
{
    // everything below needs the registry, so it runs on every call: an early
    // boot failure can call this twice, and a second no-op would hide the
    // counters the run produced
    std::unique_lock<std::mutex> lock(s_mutex);
    if (!s_handler_installed)
    {
        vfs_trap_report_and_reset();
        return;
    }
#if defined(_WIN32)
    RemoveVectoredExceptionHandler(reinterpret_cast<PVOID>(trap_veh));
#else
    // every mapping is forgotten below, but the game may still read through
    // CMappedFile base pointers at teardown: keep a forwarding disposition
    // that reports such a read (once per page) before handing the signal to
    // whoever was installed before the trap
    trap_shutdown_dispatch_forward();
#endif
    s_handler_installed = false;
    // bounded wait for in-flight resolutions: they hold pins against the
    // mappings they touch, and erasing a mapping under its resolver is a
    // use-after-free
    const uint64_t deadline = trap_now_ms() + VFS_TRAP_SHUTDOWN_WAIT_MS;
    while (s_resolving > 0 && trap_now_ms() <= deadline)
        s_cv.wait_for(lock, std::chrono::milliseconds(50));
    // idle mappings leave the registry (forgotten, never unmapped: the game
    // may still hold the base pointers at shutdown and unmap them through
    // CMappedFile::Unload after this point - the pages leak by design).
    // Mappings with resolutions still in flight turn zombie: the mapping
    // object and its pages stay alive so no resolver is left holding freed
    // state; they leak for the process teardown instead (see vfs_trap.h)
    for (size_t i = 0; i < s_mappings.size();)
    {
        auto &m = *s_mappings[i];
        if (m.resolving > 0)
        {
            m.zombie = true;
            LOG_ERROR(
                "vfs_trap: shutdown zombie for %s (%u resolution(s) still in flight)",
                fs_path_ascii(m.path),
                unsigned(m.resolving));
            ++i;
        }
        else
        {
            s_mappings.erase(s_mappings.begin() + ptrdiff_t(i));
        }
    }
    vfs_trap_report_and_reset();
}

namespace
{

#if !defined(_WIN32)
static void trap_shutdown_fault(int sig, siginfo_t *info, void *context);
static void trap_forward_previous(int sig, siginfo_t *info, void *context);

// routes the signal slots through the reporting latch. The previous actions
// are kept, not removed: the latch hands the original fault to them (or
// releases the page), so whatever was layered above the trap - the process's
// own crash reporter - still sees a real ucontext/siginfo.
static void trap_shutdown_dispatch_forward(void)
{
    for (int i = 0; i < VFS_TRAP_SIG_COUNT; i++)
    {
        if (!s_previous_valid[i])
            continue;
        struct sigaction action;
        memset(&action, 0, sizeof(action));
        action.sa_sigaction = trap_shutdown_fault;
        action.sa_flags = SA_SIGINFO | SA_ONSTACK;
        sigemptyset(&action.sa_mask);
        sigaction(s_trap_signals[i], &action, nullptr);
    }
}

static void trap_shutdown_fault(int sig, siginfo_t *info, void *context)
{
    const uint8_t *addr = reinterpret_cast<const uint8_t *>(info->si_addr);
    const uint64_t seen = trap_counter_inc(trap_shutdown_faults);
    if (seen == 1)
    {
        LOG_ERROR(
            "vfs_trap: read of a trap page after vfs_trap_shutdown at %p (signal %d, code %d); "
            "further faults on this page are silent",
            (void *)addr,
            int(sig),
            int(info->si_code));
        trap_record_chain("read of a trap page after vfs_trap_shutdown", addr, nullptr);
    }
    // the game-owned CMappedFile base is still mapped (forgotten, not
    // unmapped): hand the page its real bytes so the read can complete; a
    // page that cannot be released hands the original fault to the pre-trap
    // action, exactly as a crash there would have looked before the VFS
    const int page = int(reinterpret_cast<uintptr_t>(addr) / s_page_size) * s_page_size;
    if (os_protect_read(reinterpret_cast<uint8_t *>(page), s_page_size))
        return;
    trap_counter_inc(trap_chained);
    trap_forward_previous(sig, info, context);
}

// re-raises through the disposition installed before the trap: with SA_SIGINFO
// handlers the original siginfo/ucontext are restored, otherwise the plain
// handler/default action runs
static void trap_forward_previous(int sig, siginfo_t *info, void *context)
{
    int slot = -1;
    for (int i = 0; i < VFS_TRAP_SIG_COUNT; i++)
    {
        if (s_trap_signals[i] == sig)
            slot = i;
    }
    const struct sigaction &previous = slot >= 0 ? s_previous_action[slot] : s_previous_action[0];
    const bool valid = slot >= 0 && s_previous_valid[slot];
    trap_dump_panic(sig, info, context); // leaves the default action armed
    // a plain previous handler is the "no-VFS" action (a SA_SIGINFO one is the
    // reporter that called into the trap and already produced its own report)
    if (valid && !(previous.sa_flags & SA_SIGINFO) && previous.sa_handler != SIG_DFL &&
        previous.sa_handler != SIG_IGN)
        previous.sa_handler(sig);
    for (int i = 0; i < VFS_TRAP_SIG_COUNT; i++)
    {
        if (s_trap_signals[i] == sig)
            s_previous_valid[i] = false;
    }
    raise(sig);
}
#endif

} // namespace

// ---------------------------------------------------------------------------
// public API
// ---------------------------------------------------------------------------

// raw fault-context discriminator: true when the context describes a
// WRITE access - POSIX: the ucontext_t* a SA_SIGINFO handler received (the
// REG_ERR write bit, x86-64); Windows: the EXCEPTION_RECORD* of an access
// violation (ExceptionInformation[0] == 1). Unknown/null contexts report a
// read: writes must be chained, never resolved (resolving a write livelocks)
bool vfs_trap_fault_is_write(void *context)
{
#if defined(_WIN32)
    const auto *record = static_cast<const EXCEPTION_RECORD *>(context);
    if (!record || record->ExceptionCode != EXCEPTION_ACCESS_VIOLATION)
        return false;
    return record->ExceptionInformation[0] == 1;
#elif defined(__APPLE__)
    // Darwin: uc_mcontext is a pointer to __darwin_mcontext64; the err
    // register lives in the segment-register block (x86_64) / the esr field
    // (arm64), both carrying bit 0x2 for write faults like REG_ERR
    const auto *uc = static_cast<const ucontext_t *>(context);
    if (uc == nullptr || uc->uc_mcontext == nullptr)
        return false;
#if defined(__x86_64__)
    // x86_64: the err register sits in the segment-state block, bit 0x2 == write
    return (uc->uc_mcontext->__es.__err & 0x2) != 0;
#else
    // arm64: __darwin_mcontext64 exposes no ESR, so writes cannot be told
    // apart from reads - report a read (same policy as platforms without
    // REG_ERR); a game-bug write refaults instead of crashing
    return false;
#endif
#else
#if defined(REG_ERR)
    const auto *uc = static_cast<const ucontext_t *>(context);
    if (uc && (uc->uc_mcontext.gregs[REG_ERR] & 0x2))
        return true;
#endif
    return false;
#endif
}

void vfs_trap_set_backend(const vfs_trap_backend &backend)
{
    std::lock_guard<std::mutex> lock(s_mutex);
    s_backend = backend;
}

void vfs_trap_set_traps(bool enabled)
{
    s_traps = enabled;
}

void vfs_trap_stats_get(vfs_trap_stats *out)
{
    if (!out)
        return;
    out->faults = trap_counter_get(trap_faults);
    out->resolved = trap_counter_get(trap_resolved);
    out->zeroed = trap_counter_get(trap_zeroed);
    out->stubbed = trap_counter_get(trap_stubbed);
    out->stub_served = trap_counter_get(trap_stub_served);
    out->dedup_waits = trap_counter_get(trap_dedup_waits);
    out->chained = trap_counter_get(trap_chained);
    out->flips = trap_counter_get(trap_flips);
}

bool vfs_trap_install()
{
    std::lock_guard<std::mutex> lock(s_mutex);
    if (s_handler_installed)
        return true;
#if defined(_WIN32)
    if (!AddVectoredExceptionHandler(1, reinterpret_cast<PVECTORED_EXCEPTION_HANDLER>(trap_veh)))
    {
        LOG_ERROR("vfs_trap: AddVectoredExceptionHandler failed");
        return false;
    }
#else
    struct sigaction action;
    memset(&action, 0, sizeof(action));
    action.sa_sigaction = trap_sigaction;
    action.sa_flags = SA_SIGINFO;
    sigemptyset(&action.sa_mask);
    // deliver on the altstack when the process has one
    stack_t stack;
    if (sigaltstack(nullptr, &stack) == 0 && (stack.ss_flags & SS_DISABLE) == 0)
        action.sa_flags |= SA_ONSTACK;
    for (int i = 0; i < VFS_TRAP_SIG_COUNT; i++)
    {
        if (sigaction(s_trap_signals[i], &action, &s_previous_action[i]) != 0)
        {
            LOG_ERROR(
                "vfs_trap: sigaction(%d) failed", s_trap_signals[i]);
            // undo the slots already taken so a partial install never leaves
            // the handler armed for one signal and the default for the other
            for (int j = 0; j < i; j++)
                sigaction(s_trap_signals[j], &s_previous_action[j], nullptr);
            return false;
        }
        s_previous_valid[i] = true;
    }
#endif
    s_report_counters = getenv("VFS_FAULT_COUNTERS") != nullptr;
    s_handler_installed = true;
    LOG_INFO("vfs_trap: fault handler installed");
    return true;
}

// diagnostics knobs (environment; no effect on the fault path):
//   VFS_TRAP_DUMP=<path>  - the chain report of a refused fault is also written
//                           to <path> (always to stderr): "chained SIGSEGV/BUS
//                           (reason) at <addr>", the mapping base/offset/page/
//                           page_state/pending/stuck/sealed/zombie/traps, the
//                           counters and the last frames
//   VFS_FAULT_COUNTERS=1  - print the trap counters at every vfs_trap_shutdown
//                           (also printed when the run chained a fault or
//                           touched a trap page after shutdown)
uint8_t *vfs_trap_map(
    const fs_path &path,
    const VfsPlan &plan,
    size_t file_index,
    const uint8_t *file_states,
    size_t *out_size)
{
    if (out_size)
        *out_size = 0;
    if (file_index >= plan.files.size())
        return nullptr;
    size_t size = 0;
    uint8_t *base = os_map_rw(path, &size);
    if (!base)
        return nullptr;
    // escape hatch: no protection, so no fault handler is needed at all -
    // the process keeps its default SIGSEGV/VEH disposition untouched
    if (s_traps && !vfs_trap_install())
    {
        os_unmap(base, size);
        return nullptr;
    }

    auto owned = std::make_unique<vfs_trap_mapping>();
    vfs_trap_mapping &m = *owned;
    m.base = base;
    m.size = size;
    m.path = path;
    m.plan = &plan;
    m.file_index = file_index;
    const auto &file = plan.files[file_index];
    // a REFINED range pack is a pack even though refine keeps the file
    // loose-shaped (is_uop false): its assets are per-block ranges with
    // planned offsets, exactly the coverage model the trap resolves with.
    // A plain loose file is one whole-file asset with no source offset
    m.is_pack = file.is_uop;
    if (!m.is_pack)
    {
        for (const auto &asset : file.assets)
        {
            if (asset.blob_offset != 0)
            {
                m.is_pack = true;
                break;
            }
        }
    }
    m.stub_kind = vfs_stub_kind_for(file.name.c_str());

    // per-asset coverage model: packs cover [offset, offset + ml + payload)
    // (the whole block the store writer puts down); loose files resolve as one
    // whole-file range on first fault (HTTP Range fetch of the entire file;
    // idx-range streaming deferred)
    if (m.is_pack)
    {
        uint64_t table_end =
            sizeof(UopHeader) + sizeof(UopSection) + sizeof(UopFileEntry) * file.assets.size();
        m.table_end = table_end > size ? size : size_t(table_end);
        m.assets.reserve(file.assets.size());
        for (size_t ai = 0; ai < file.assets.size(); ++ai)
        {
            const auto &asset = file.assets[ai];
            if (vfs_asset_is_hole(asset))
                continue; // reserved slot, no bytes, no coverage
            vfs_trap_asset range;
            range.plan_index = uint32_t(ai);
            range.start = asset.file_offset;
            range.end = asset.file_offset + vfs_asset_block_size(asset);
            range.expected = asset.ct == 0 ? uint64_t(asset.ul) : uint64_t(asset.cl);
            m.assets.push_back(range);
        }
    }
    else
    {
        vfs_trap_asset range;
        range.plan_index = 0;
        range.start = 0;
        range.end = size; // coverage is the whole file: loose resolves whole
        range.expected = file.assets.empty() ? 0 : uint64_t(file.assets[0].cl);
        m.assets.push_back(range);
    }

    const size_t pages = trap_page_count(size);
    m.page_state.assign(pages, trap_page_none);
    m.page_pending.assign(pages, 0);
    m.page_stuck.assign(pages, 0);
    bool all_present = !m.assets.empty();
    for (size_t i = 0; i < m.assets.size(); ++i)
    {
        auto &asset = m.assets[i];
        asset.state =
            trap_asset_present_on_disk(m, i, file_states) ? trap_asset_present : trap_asset_absent;
        if (asset.state == trap_asset_absent)
        {
            all_present = false;
            const size_t first = trap_page_of(asset.start);
            const size_t last = trap_page_of(asset.end > 0 ? asset.end - 1 : 0);
            for (size_t page = first; page <= last && page < pages; ++page)
                m.page_pending[page]++;
        }
    }
    if (m.assets.empty())
        all_present = m.table_end >= size; // table-only pack (all holes)
    m.sealed = all_present;
    if (m.sealed)
        memset(m.page_state.data(), trap_page_readable, m.page_state.size());
    if (!s_traps && !m.sealed)
    {
        // trap-off: holes stay readable - pointer reads return the sparse
        // file's zeros; ensure/demand still fetch+flip (a no-op here)
        memset(m.page_state.data(), trap_page_readable, m.page_state.size());
    }

    // fault-safety ordering: the mapping enters the registry BEFORE the
    // first page is protected - the moment a hole becomes PROT_NONE a fault
    // can land, and it must find a resolvable mapping instead of chaining
    {
        std::lock_guard<std::mutex> lock(s_mutex);
        s_mappings.push_back(std::move(owned)); // `m` stays valid (registry owns it)
    }

    if (!m.sealed && s_traps)
    {
        // every page with absent bytes stays protected; pages covered by the
        // entry table (and present blocks) map readable right away
        bool protect_failed = false;
        for (size_t page = 0; page < pages; ++page)
        {
            if (m.page_pending[page] != 0)
            {
                if (m.page_state[page] != trap_page_none)
                    continue; // a concurrent resolution settled this page already
                if (!os_protect_none(m.base + page * s_page_size, s_page_size))
                {
                    LOG_ERROR(
                        "vfs_trap: could not protect page %zu/%zu (offset %zu) of %s: errno %d",
                        page,
                        pages,
                        page * s_page_size,
                        fs_path_ascii(path),
                        errno);
                    protect_failed = true;
                    break;
                }
            }
            else if (m.page_state[page] == trap_page_none)
            {
                m.page_state[page] = trap_page_readable;
            }
        }
        if (protect_failed)
        {
            LOG_ERROR("vfs_trap: could not protect page in %s", fs_path_ascii(path));
            bool leaked = false;
            std::unique_lock<std::mutex> lock(s_mutex);
            for (size_t i = 0; i < s_mappings.size(); ++i)
            {
                if (s_mappings[i].get() != &m)
                    continue;
                if (m.resolving > 0)
                {
                    // a resolver slipped in: keep the object alive (zombie)
                    m.zombie = true;
                    leaked = true;
                    LOG_ERROR("vfs_trap: map failure leaked %s (resolving)", fs_path_ascii(path));
                }
                else
                {
                    s_mappings.erase(s_mappings.begin() + ptrdiff_t(i));
                }
                break;
            }
            lock.unlock();
            if (!leaked)
                os_unmap(base, size);
            return nullptr;
        }
    }

    LOG_TRACE(
        "vfs_trap: mapped %s (%zu bytes, %zu assets, %s)",
        fs_path_ascii(path),
        size,
        m.assets.size(),
        m.sealed ? "sealed" : "streaming");

    if (out_size)
        *out_size = size;
    return base;
}

bool vfs_trap_unmap(uint8_t *base)
{
    std::unique_lock<std::mutex> lock(s_mutex);
    for (size_t i = 0; i < s_mappings.size(); ++i)
    {
        if (s_mappings[i]->base != base)
            continue;
        auto &m = *s_mappings[i];
        if (m.zombie)
            return true; // already defunct: stays mapped for the process lifetime
        // wait for in-flight resolutions so the pages cannot outlive the
        // mapping; bounded: on expiry the mapping turns zombie instead of
        // being unmapped/erased under a live resolver
        const uint64_t deadline = trap_now_ms() + VFS_TRAP_WAIT_DEADLINE_MS;
        bool raced = m.resolving > 0;
        const uint64_t wait_started = trap_now_ms();
        while (m.resolving > 0 && trap_now_ms() <= deadline)
            s_cv.wait_for(lock, std::chrono::milliseconds(50));
        if (trap_now_ms() - wait_started >= VFS_TRAP_UNMAP_SUSPICIOUS_MS)
        {
            // a resolver that holds a pin this long waited on the fetch
            // lane's own deadline: on macOS that wait also holds the trap
            // lock against the kernel's page teardown below
            LOG_WARN(
                "vfs_trap: unmap of %s waited %" PRIu64 "ms on a resolver",
                fs_path_ascii(m.path),
                trap_now_ms() - wait_started);
        }
        if (m.resolving > 0)
        {
            m.zombie = true;
            LOG_ERROR(
                "vfs_trap: unmap zombie for %s (%u resolution(s) still in flight)",
                fs_path_ascii(m.path),
                unsigned(m.resolving));
            return true; // never hand a live range back for fs_unmap
        }
        if (raced)
        {
            // the last resolver dropped its pin just before returning from
            // the handler; give the faulting thread a grace period to
            // re-execute its instruction against the now-flipped page
            // before the pages disappear
            s_cv.wait_for(lock, std::chrono::milliseconds(VFS_TRAP_UNMAP_SETTLE_MS));
        }
        os_unmap(m.base, m.size);
        s_mappings.erase(s_mappings.begin() + ptrdiff_t(i));
        return true;
    }
    return false;
}

bool vfs_trap_contains(const uint8_t *base, uint64_t offset, uint64_t length)
{
    std::lock_guard<std::mutex> lock(s_mutex);
    const auto *m = trap_find_base(base);
    if (!m)
        return false;
    return offset < m->size && length <= m->size - offset;
}

bool vfs_trap_range_present(const uint8_t *base, uint64_t offset, uint64_t length)
{
    std::lock_guard<std::mutex> lock(s_mutex);
    const auto *m = trap_find_base(base);
    if (!m)
        return false;
    if (offset >= m->size)
        return false;
    const uint64_t end = offset + length > m->size ? m->size : offset + length;
    return trap_range_covered(*m, offset, end);
}

void vfs_trap_flip(uint8_t *base, uint64_t offset, uint64_t length)
{
    std::lock_guard<std::mutex> lock(s_mutex);
    auto *m = trap_find_base(base);
    if (!m || m->sealed || offset >= m->size)
        return;
    const uint64_t end = offset + length > m->size ? m->size : offset + length;
    trap_flip_pages(*m, offset, end);
}

bool vfs_trap_resolve_range(uint8_t *base, uint64_t offset, uint64_t length)
{
    vfs_trap_mapping *m = nullptr;
    {
        std::lock_guard<std::mutex> lock(s_mutex);
        m = trap_find_base(base);
        if (!m)
            return false;
        if (offset >= m->size)
            return false;
        if (m->sealed)
            return true;
        trap_pin(m);
    }
    const uint64_t end = offset + length > m->size ? m->size : offset + length;
    const bool ok = trap_resolve_range(*m, offset, end, true);
    trap_unpin(m);
    if (!ok)
        return false;
    trap_counter_inc(trap_resolved);
    return true;
}

vfs_trap_page_mark vfs_trap_page_mark_at(const uint8_t *base, uint64_t offset)
{
    std::lock_guard<std::mutex> lock(s_mutex);
    const auto *m = trap_find_base(base);
    if (!m || offset >= m->size)
        return vfs_trap_mark_none;
    if (m->sealed)
        return vfs_trap_mark_real;
    return vfs_trap_page_mark(m->page_state[trap_page_of(offset)]);
}

bool vfs_trap_asset_healed(const uint8_t *addr)
{
    std::lock_guard<std::mutex> lock(s_mutex);
    const auto *m = trap_find(addr);
    if (!m || m->sealed)
        return false;
    const uint64_t offset = uint64_t(addr - m->base);
    const size_t index = trap_first_candidate(*m, offset);
    if (index >= m->assets.size())
        return false;
    const auto &asset = m->assets[index];
    if (offset < asset.start || offset >= asset.end)
        return false;
    // the fetch landed, the writer put the real bytes down and the pages
    // flipped: the cached placeholder can be dropped on the next access
    return asset.stubbed != 0 && asset.state == trap_asset_present;
}

vfs_stub_kind vfs_trap_stub_kind_at(const uint8_t *addr)
{
    std::lock_guard<std::mutex> lock(s_mutex);
    const auto *m = trap_find(addr);
    if (!m)
        return vfs_stub_misc;
    return m->stub_kind;
}

bool vfs_trap_file_of(const uint8_t *base, const VfsPlan **out_plan, size_t *out_file_index)
{
    std::lock_guard<std::mutex> lock(s_mutex);
    const auto *m = trap_find_base(base);
    if (!m || m->zombie)
        return false;
    if (out_plan)
        *out_plan = m->plan;
    if (out_file_index)
        *out_file_index = m->file_index;
    return true;
}

size_t vfs_trap_page_size()
{
    return s_page_size;
}
