// SPDX-License-Identifier: AGPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 CrossUO Team

// fetch tests: the streaming boot pipeline against the local fixture
// server (tests/vfs/http_server.py, ephemeral port, no external network):
//   - plan + fetch + materialize over HTTP, verified through the production
//     UopLoadFile/GetData path and byte-compare of the loose files
//   - hit-counter proves a second boot performs zero new requests
//   - 404: a missing T0 blob fails the boot naming the file, a missing T1
//     blob is logged and skipped (retried on the next boot)
//   - offline mode never issues a request and fails cleanly on an empty store
//   - in-flight dedup: two waiters on the same tail produce one GET
//   - the asset recorder writes a valid CSV (explicit and default scenario)
//   - a body far larger than the expected size aborts at the transfer cap

#define LOGGER_MODULE TestVfs

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <atomic>
#include <chrono>
#include <map>
#include <string>
#include <thread>
#include <vector>

#include "test_main.h"
#include "test_product.h"
#include "test_server.h"

#include <external/process.h>
#include <xuocore/common.h>
#include <common/logging/logging.h>
#include <xuocore/http.h>
#include <xuocore/uodata.h>
#include <xuocore/uop.h>
#include <xuocore/vfs.h>
#include <xuocore/vfs_fetch.h>
#include <xuocore/vfs_transport.h>
#include <xuocore/vfs_source_aops.h>
#include <common/checksum.h>
#include <xuocore/uop.h>

// ---------------------------------------------------------------------------
// helpers
// ---------------------------------------------------------------------------

static bool test_read_file(const fs_path &path, std::vector<uint8_t> &out)
{
    FILE *fp = fopen(fs_path_ascii(path), "rb");
    if (!fp)
        return false;
    fseek(fp, 0, SEEK_END);
    const long size = ftell(fp);
    fseek(fp, 0, SEEK_SET);
    out.resize(size_t(size));
    const size_t read = fread(out.data(), 1, out.size(), fp);
    fclose(fp);
    return read == out.size();
}

// streaming params pointed at a fixture product over HTTP: the fetch store
// (<root>/fetch-blobs) starts empty, the server serves the product tree
static vfs_params test_fetch_params(const test_product_data &prod, const test_server &srv)
{
    vfs_params params;
    params.enabled = true;
    params.install_dir = fs_path_join(prod.root, "fetch-install");
    params.blobs_dir = fs_path_join(prod.root, "fetch-blobs");
    params.product_url = test_server_url(srv, "/prod.xml");
    return params;
}

static astr_t test_loose_tail(const char *name)
{
    uint32_t ph = 0, sh = 0;
    vfs_name_hash(name, ph, sh);
    char buf[128];
    snprintf(buf, sizeof(buf), "base/unpacked/%08x%08x", ph, sh);
    return astr_t(buf);
}

// loads a materialized pack through the exact production boot path
static bool test_load_pack(const vfs_params &params, const char *name, CUopMappedFile &file)
{
    uo_data_init(fs_path_ascii(params.install_dir), 0, false);
    fetch_log_mute mute;
    return g_FileManager.UopLoadFile(file, name, false);
}

// ---------------------------------------------------------------------------
// tests
// ---------------------------------------------------------------------------

// keeps the module state clean even when an assertion returns early
// (test_vfs_shutdown lives in test_server.h)

// the full pipeline: plan over HTTP, T0 fetch + materialize, T1 background,
// production pack parsing; then a request-free second boot
VFS_TEST(fetch_http_end_to_end)
{
    test_vfs_shutdown guard;
    test_product_data prod;
    prod.pack_name = "MainMisc.uop";
    // the first part becomes the Asset::Strings hash => a T0 (MainMisc core)
    // asset, so the blocking tier fetches + materializes one real block
    prod.first_part_ph = 0x9612dc85;
    prod.first_part_sh = 0x00e53aa2;
    prod.extra_valid_loose.push_back({ "unifont1.mul", 1, 1024 }); // T1 static set
    TEST_CHECK(test_build_product(prod, "fetch_e2e"));

    test_server srv;
    TEST_CHECK(test_server_start(srv, prod.root, false));
    TEST_CHECK(test_product_patch_repos(
        prod, test_server_url(srv, "/blobs/"), test_server_url(srv, "/blobs/")));

    const vfs_params params = test_fetch_params(prod, srv);
    vfs_set_params(params);

    TEST_CHECK(vfs_enabled());
    TEST_CHECK_MSG(vfs_boot(nullptr), "boot over http failed"); // plan + T0 + start T1
    vfs_boot_wait();                                            // headless: also finish T1

    // T0 loose file byte-correct; T1 fetched by the background tier; T2/T3
    // converged by the continuous sweep (boot_wait waits for it)
    const auto tiledata = fs_path_join(params.install_dir, "tiledata.mul");
    const auto unifont = fs_path_join(params.install_dir, "unifont1.mul");
    const auto music = fs_path_join(params.install_dir, "Music", "Digital", "Britainpos.mp3");

    std::vector<uint8_t> bytes;
    TEST_CHECK_MSG(test_read_file(tiledata, bytes), "tiledata.mul not materialized");
    TEST_CHECK_MSG(bytes == prod.loose[0].payload, "tiledata.mul bytes differ");
    TEST_CHECK_MSG(test_read_file(unifont, bytes), "unifont1.mul not materialized");
    TEST_CHECK_MSG(bytes == prod.loose[2].payload, "unifont1.mul bytes differ");
    // T3 (music) was deferred at boot, then the continuous sweep fetched it
    // behind the game: by boot_wait the file materializes with real bytes
    std::vector<uint8_t> music_bytes;
    TEST_CHECK_MSG(test_read_file(music, music_bytes), "music file missing");
    TEST_CHECK_MSG(
        music_bytes == prod.loose[1].payload,
        "the sweep must have fetched + materialized T3 by boot_wait");

    // the pack was skeleton-prepared, parses through the production path and
    // its T0 (Strings) block decodes to the exact payload
    CUopMappedFile pack;
    TEST_CHECK_MSG(test_load_pack(params, "MainMisc.uop", pack), "UopLoadFile failed");
    const auto &strings_part = prod.parts[0];
    const auto *entry = pack.GetAsset(strings_part.uop_hash());
    TEST_CHECK_MSG(entry != nullptr, "the T0 block is not materialized");
    TEST_CHECK(pack.GetData(entry) == strings_part.payload);
    // trap: the T2 block does not share a page with the entry table under
    // the stored layout (blocks space by the decompressed payload), so the
    // table walk does not reach it; touching its planned bytes faults, the
    // handler streams the blob from the still-running fixture server and
    // patches the entry - exactly the on-demand streaming the trap provides
    const auto &streamed_part = prod.parts[1];
    const uint64_t table_end =
        sizeof(UopHeader) + sizeof(UopSection) + sizeof(UopFileEntry) * prod.parts.size();
    const uint64_t streamed_at = table_end + prod.parts[0].ml + prod.parts[0].payload.size() +
                                 streamed_part.ml;
    volatile uint8_t probe = pack.Start[streamed_at];
    (void)probe;

    CUopMappedFile reloaded;
    TEST_CHECK_MSG(test_load_pack(params, "MainMisc.uop", reloaded), "pack reload failed");
    const auto *streamed = reloaded.GetAsset(streamed_part.uop_hash());
    TEST_CHECK_MSG(streamed != nullptr, "the T2 block was not streamed on access");
    TEST_CHECK(reloaded.GetData(streamed) == streamed_part.payload);
    reloaded.Unload();

    vfs_shutdown();
    test_server_stop(srv);
}

// hybrid install (EA manifest): the whole files install in the blocking
// phase, the pack stays out (its blocks are per-blob downloads); streaming
// stays enabled, the handoff boot reuses the persisted plan and the seeded
// state so no installed whole file is requested again, and the pack fills
// on demand (T0 blocking, the rest by the background sweep)
VFS_TEST(install_hybrid_ea_whole_files_then_streaming)
{
    test_vfs_shutdown guard;
    test_product_data prod;
    prod.pack_name = "MainMisc.uop";
    prod.first_part_ph = 0x9612dc85; // part 0 becomes the T0 (Strings) asset
    prod.first_part_sh = 0x00e53aa2;
    prod.extra_valid_loose.push_back({ "unifont1.mul", 1, 1024 }); // T1 static set
    TEST_CHECK(test_build_product(prod, "hybrid_install"));

    test_server srv;
    TEST_CHECK(test_server_start(srv, prod.root, false));
    TEST_CHECK(test_product_patch_repos(
        prod, test_server_url(srv, "/blobs/"), test_server_url(srv, "/blobs/")));

    vfs_params params = test_fetch_params(prod, srv);
    params.full_install = true;
    vfs_set_params(params);
    TEST_CHECK_MSG(vfs_install_all(nullptr), "hybrid install phase failed");

    // streaming stayed enabled: the caller runs the handoff boot next
    TEST_CHECK_MSG(vfs_enabled(), "the hybrid install must keep streaming enabled");

    // whole files on disk, byte-exact; the pack was not touched (no
    // skeleton yet - the streaming boot prepares it)
    std::vector<uint8_t> bytes;
    const auto tiledata = fs_path_join(params.install_dir, "tiledata.mul");
    TEST_CHECK_MSG(
        test_read_file(tiledata, bytes) && bytes == prod.loose[0].payload,
        "tiledata.mul not installed byte-exact");
    TEST_CHECK_MSG(!fs_path_exists(fs_path_join(params.install_dir, "MainMisc.uop")),
                   "the pack must stay out of the hybrid install phase");

    const uint64_t tile_hits_after_install =
        test_server_hits(srv, ("/blobs/" + prod.loose[0].blob_rel).c_str());

    // handoff boot: the seeded state lines up with the persisted plan, the
    // T0 pack asset blocks, boot_wait converges the rest (sweep)
    TEST_CHECK_MSG(vfs_boot(nullptr), "handoff boot failed");
    vfs_boot_wait();

    // the installed whole files were never re-requested
    TEST_CHECK_MSG(
        test_server_hits(srv, ("/blobs/" + prod.loose[0].blob_rel).c_str()) ==
            tile_hits_after_install,
        "the hybrid handoff re-downloaded an installed whole file");

    // and the pack content verifies through the production path: the T0
    // block materialized during the boot, the T2 block by the sweep
    {
        fetch_log_mute mute;
        CUopMappedFile pack;
        TEST_CHECK_MSG(test_load_pack(params, "MainMisc.uop", pack), "UopLoadFile failed");
        const auto *entry = pack.GetAsset(prod.parts[0].uop_hash());
        TEST_CHECK_MSG(entry != nullptr, "the T0 block is not materialized");
        TEST_CHECK(pack.GetData(entry) == prod.parts[0].payload);
        pack.Unload();

        CUopMappedFile reloaded;
        TEST_CHECK_MSG(test_load_pack(params, "MainMisc.uop", reloaded), "pack reload failed");
        const auto *streamed = reloaded.GetAsset(prod.parts[1].uop_hash());
        TEST_CHECK_MSG(streamed != nullptr, "the T2 block was not streamed by the sweep");
        TEST_CHECK(reloaded.GetData(streamed) == prod.parts[1].payload);
        reloaded.Unload();
    }

    // relaunch parity: the install dir now carries cache/state marks, so the
    // launcher keeps streaming on the next run. The boot reuses the
    // persisted plan and the seeded/fetched states: no blob re-downloads
    // (only the cached product manifest refreshes)
    vfs_shutdown();
    const uint64_t tile_hits_before_relaunch =
        test_server_hits(srv, ("/blobs/" + prod.loose[0].blob_rel).c_str());
    const uint64_t pack_hits_before_relaunch =
        test_server_hits(srv, ("/blobs/" + prod.parts[0].blob_rel).c_str());
    TEST_CHECK_MSG(vfs_boot(nullptr), "relaunch boot failed");
    vfs_boot_wait();
    TEST_CHECK_MSG(
        test_server_hits(srv, ("/blobs/" + prod.loose[0].blob_rel).c_str()) ==
                tile_hits_before_relaunch &&
            test_server_hits(srv, ("/blobs/" + prod.parts[0].blob_rel).c_str()) ==
                pack_hits_before_relaunch,
        "the relaunch re-downloaded installed data");

    vfs_shutdown();
    test_server_stop(srv);
}

// downloads are whole-blob GETs (pack parts and loose files alike), so a
// server without Range support behaves identically; documented contract for
// the range-streaming fallback (whole-file GET + per-range stub fill)
VFS_TEST(fetch_http_no_range_whole_gets)
{
    test_product_data prod;
    prod.pack_name = "MainMisc.uop";
    prod.first_part_ph = 0x9612dc85;
    prod.first_part_sh = 0x00e53aa2;
    TEST_CHECK(test_build_product(prod, "fetch_norange"));

    test_server srv;
    TEST_CHECK(test_server_start(srv, prod.root, true /*no range*/));
    TEST_CHECK(test_product_patch_repos(
        prod, test_server_url(srv, "/blobs/"), test_server_url(srv, "/blobs/")));

    fetch_log_mute mute;
    vfs_set_params(test_fetch_params(prod, srv));
    TEST_CHECK_MSG(vfs_boot(nullptr), "boot against a no-range server failed");
    vfs_boot_wait();
    vfs_shutdown();

    std::vector<uint8_t> bytes;
    TEST_CHECK(test_read_file(fs_path_join(vfs_get_params().install_dir, "tiledata.mul"), bytes));
    TEST_CHECK(bytes == prod.loose[0].payload);
    test_server_stop(srv);
}

VFS_TEST(fetch_second_boot_zero_requests)
{
    test_vfs_shutdown guard;
    test_product_data prod;
    prod.pack_name = "MainMisc.uop";
    prod.extra_valid_loose.push_back({ "unifont1.mul", 1, 1024 });
    TEST_CHECK(test_build_product(prod, "fetch_hits"));

    test_server srv;
    TEST_CHECK(test_server_start(srv, prod.root, false));
    TEST_CHECK(test_product_patch_repos(
        prod, test_server_url(srv, "/blobs/"), test_server_url(srv, "/blobs/")));

    vfs_set_params(test_fetch_params(prod, srv));
    TEST_CHECK(vfs_boot(nullptr));
    vfs_boot_wait();
    vfs_shutdown();

    const uint64_t after_first = test_server_total_hits(srv);
    TEST_CHECK(after_first > 0);

    // second boot: the store is complete and the serial matches, so the
    // pipeline itself is request-free. The product refresh is the
    // one allowed exception: an online boot re-fetches the ~1.6 KB product
    // manifest to detect serial drift (and nothing else may be requested)
    TEST_CHECK(vfs_boot(nullptr));
    vfs_boot_wait();
    vfs_shutdown();
    const uint64_t after_second = test_server_total_hits(srv);
    TEST_CHECK_MSG(
        after_second - after_first == 1,
        "second boot issued %" PRIu64 " extra requests (only the product refresh is allowed)",
        after_second - after_first);
    TEST_CHECK_MSG(
        test_server_hits(srv, "/prod.xml") == 2,
        "the product manifest must be the only second-boot request");

    // and the install still verifies without corruption (only T2/T3 missing)
    vfs_verify_result result;
    const int corrupt = vfs_verify(&result);
    TEST_CHECK_MSG(corrupt == 0, "verify reported %d corrupt assets", corrupt);
    test_server_stop(srv);
}

VFS_TEST(fetch_t0_missing_fails_boot)
{
    test_vfs_shutdown guard;
    test_product_data prod;
    TEST_CHECK(test_build_product(prod, "fetch_t0_404"));

    // the boot-critical tiledata blob 404s
    const astr_t tiledata_rel = test_loose_tail("tiledata.mul");
    test_product_remove_blob(prod, tiledata_rel);

    test_server srv;
    TEST_CHECK(test_server_start(srv, prod.root, false));
    TEST_CHECK(test_product_patch_repos(
        prod, test_server_url(srv, "/blobs/"), test_server_url(srv, "/blobs/")));

    fetch_log_mute mute;
    vfs_set_params(test_fetch_params(prod, srv));
    TEST_CHECK_MSG(!vfs_boot(nullptr), "boot must fail when a T0 blob is missing");
    vfs_shutdown();

    // the server really answered the request for it
    TEST_CHECK(test_server_hits(srv, ("/blobs/" + tiledata_rel).c_str()) > 0);
    test_server_stop(srv);
}

VFS_TEST(fetch_t1_missing_is_logged_and_skipped)
{
    test_vfs_shutdown guard;
    test_product_data prod;
    prod.extra_valid_loose.push_back({ "unifont1.mul", 1, 1024 }); // T1
    TEST_CHECK(test_build_product(prod, "fetch_t1_404"));

    const astr_t tail = test_loose_tail("unifont1.mul");
    test_product_remove_blob(prod, tail);

    test_server srv;
    TEST_CHECK(test_server_start(srv, prod.root, false));
    TEST_CHECK(test_product_patch_repos(
        prod, test_server_url(srv, "/blobs/"), test_server_url(srv, "/blobs/")));

    fetch_log_mute mute;
    vfs_set_params(test_fetch_params(prod, srv));
    TEST_CHECK_MSG(vfs_boot(nullptr), "a missing T1 blob must not fail the boot");
    vfs_boot_wait();
    vfs_shutdown();

    // the skeleton still sized the file (Load() finds a valid, sparse,
    // zero-filled file); the asset simply stays pending for the next boot
    std::vector<uint8_t> bytes;
    TEST_CHECK_MSG(
        test_read_file(fs_path_join(vfs_get_params().install_dir, "unifont1.mul"), bytes),
        "unifont1.mul skeleton missing");
    bool zeroed = bytes.size() == 1024;
    for (uint8_t b : bytes)
        zeroed = zeroed && b == 0;
    TEST_CHECK_MSG(zeroed, "unifont1.mul must stay unfetched (zero-filled)");
    vfs_verify_result result;
    TEST_CHECK(vfs_verify(&result) == 0);                               // sized files verify clean
    TEST_CHECK(test_server_hits(srv, ("/blobs/" + tail).c_str()) == 1); // the 404
    test_server_stop(srv);
}

VFS_TEST(fetch_offline_empty_store_fails_cleanly)
{
    test_vfs_shutdown guard;
    test_product_data prod;
    TEST_CHECK(test_build_product(prod, "fetch_offline"));

    test_server srv;
    TEST_CHECK(test_server_start(srv, prod.root, false));

    fetch_log_mute mute;
    vfs_params params = test_fetch_params(prod, srv);
    params.offline = true; // never hit the network; the store is empty
    vfs_set_params(params);
    TEST_CHECK_MSG(!vfs_boot(nullptr), "offline boot with an empty store must fail");
    vfs_shutdown();
    TEST_CHECK_MSG(
        test_server_total_hits(srv) == 0,
        "offline mode issued requests (%" PRIu64 ")",
        test_server_total_hits(srv));
    test_server_stop(srv);
}

VFS_TEST(fetch_offline_store_only)
{
    test_vfs_shutdown guard;
    test_product_data prod;
    TEST_CHECK(test_build_product(prod, "fetch_offline_ok"));

    test_server srv;
    TEST_CHECK(test_server_start(srv, prod.root, false));

    fetch_log_mute mute;
    vfs_params params = test_fetch_params(prod, srv);
    params.offline = true;
    // a complete local store: boot materializes without a single request
    params.blobs_dir = prod.blobs;
    params.product_file = fs_path_join(prod.root, "prod.xml");
    vfs_set_params(params);
    TEST_CHECK_MSG(vfs_boot(nullptr), "offline boot with a full store must succeed");
    vfs_boot_wait();
    vfs_shutdown();

    std::vector<uint8_t> bytes;
    TEST_CHECK(test_read_file(fs_path_join(params.install_dir, "tiledata.mul"), bytes));
    TEST_CHECK(bytes == prod.loose[0].payload);
    TEST_CHECK_MSG(
        test_server_total_hits(srv) == 0,
        "offline mode issued requests (%" PRIu64 ")",
        test_server_total_hits(srv));
    test_server_stop(srv);
}

VFS_TEST(fetch_dedup_same_tail)
{
    test_vfs_shutdown guard;
    test_product_data prod;
    TEST_CHECK(test_build_product(prod, "fetch_dedup"));

    test_server srv;
    TEST_CHECK(test_server_start(srv, prod.root, false));

    fetch_log_mute mute;
    // direct engine use: this test owns its curl globals (no boot ran yet)
    http_init();
    // one tail, two racing waiters
    vfs_fetch_params fetch_params;
    fetch_params.workers = 2;
    TEST_CHECK(vfs_fetch_start(fetch_params));
    vfs_fetch_set_store(fs_path_join(prod.root, "fetch-blobs"));
    const auto repo = test_server_url(srv, "/blobs/");
    vfs_fetch_set_repos(repo.c_str(), repo.c_str());

    const astr_t tail = test_loose_tail("tiledata.mul");

    std::atomic<bool> ok_a{ false }, ok_b{ false };
    std::thread ta([&] { ok_a = vfs_fetch_blob_to_store(tail.c_str(), 2048, false); });
    std::thread tb([&] { ok_b = vfs_fetch_blob_to_store(tail.c_str(), 2048, false); });
    ta.join();
    tb.join();
    TEST_CHECK_MSG(ok_a && ok_b, "both waiters must succeed");
    vfs_fetch_stop();

    TEST_CHECK_MSG(
        test_server_hits(srv, ("/blobs/" + tail).c_str()) == 1,
        "dedup failed: more than one GET for the same tail");
    test_server_stop(srv);
}

VFS_TEST(fetch_body_cap_aborts_oversized)
{
    test_vfs_shutdown guard;
    test_product_data prod;
    TEST_CHECK(test_build_product(prod, "fetch_bodycap"));

    test_server srv;
    TEST_CHECK(test_server_start(srv, prod.root, false));

    fetch_log_mute mute;
    http_init(); // engine-level use: this test owns its curl globals
    vfs_fetch_params fetch_params;
    fetch_params.workers = 1;
    TEST_CHECK(vfs_fetch_start(fetch_params));
    vfs_fetch_set_store(fs_path_join(prod.root, "fetch-blobs"));
    const auto repo = test_server_url(srv, "/blobs/");
    vfs_fetch_set_repos(repo.c_str(), repo.c_str());

    // the served body is exactly ONE byte over the expected size: the exact
    // body cap must abort the transfer mid-flight - the legacy 64 KB slack of
    // the unseamed engine would have let this body complete, failing only at
    // the engine's post-transfer size check
    const astr_t tail = test_loose_tail("tiledata.mul");
    std::vector<uint8_t> big(2048 + 1, 0xAB);
    TEST_CHECK(test_write_file(fs_path_join(prod.blobs, tail), big));
    TEST_CHECK_MSG(
        !vfs_fetch_blob_to_store(tail.c_str(), 2048, false),
        "an oversized body must fail the fetch");
    TEST_CHECK_MSG(
        !fs_path_exists(fs_path_join(prod.root, "fetch-blobs", tail)),
        "an aborted body must not land in the store");
    vfs_fetch_stop();
    test_server_stop(srv);
}

// fake transport for the bundling test: speaks the bundle framing the web
// transport speaks, and counts how many requests each shape cost
struct bundle_test_transport : vfs_transport
{
    astr_t repo;
    fs_path store;  // destination (the engine writes here)
    fs_path source; // fixture blobs the server "serves"
    std::atomic<uint64_t> gets{ 0 };
    std::atomic<uint64_t> bundles{ 0 };

    vfs_transport_result fetch(
        const char *url,
        const char *tail,
        uint64_t,
        vfs_transport_sink sink,
        void *sink_context,
        uint32_t,
        bool) override
    {
        gets++;
        vfs_transport_result r;
        std::vector<uint8_t> body;
        // the file the test wrote lives under prod.blobs; the store is the
        // destination, so serve from the test product through the url
        const astr_t u = url ? url : "";
        const auto slash = u.find("/blobs/");
        if (slash == astr_t::npos)
            return r;
        const astr_t rel = u.substr(slash + 7);
        if (!test_read_file(fs_path_join(source, rel), body))
            return r; // the fixture does not have it
        r.ok = sink(sink_context, body.data(), body.size());
        r.status = 200;
        r.bytes = body.size();
        return r;
    }

    vfs_transport_result fetch_bundled(
        const char *url,
        const char *,
        uint64_t,
        vfs_transport_sink sink,
        void *sink_context,
        uint32_t,
        bool) override
    {
        bundles++;
        vfs_transport_result r;
        const astr_t u = url ? url : "";
        // members arrive as ?m=<pct-encoded tail>
        std::vector<astr_t> members;
        size_t at = u.find("?m=");
        while (at != astr_t::npos)
        {
            at += 3;
            const size_t end = u.find("&m=", at);
            astr_t enc = u.substr(at, end == astr_t::npos ? astr_t::npos : end - at);
            astr_t dec;
            for (size_t i = 0; i < enc.size(); ++i)
            {
                if (enc[i] == '%' && i + 2 < enc.size())
                {
                    dec += char(std::stoi(enc.substr(i + 1, 2), nullptr, 16));
                    i += 2;
                }
                else
                    dec += enc[i];
            }
            // the engine sends server-resolvable references (<member_ref> +
            // tail), the fake resolves them against its own repo root
            const size_t rel = dec.find("/blobs/");
            if (rel == astr_t::npos)
                return r;
            members.push_back(dec.substr(rel + 7));
            at = end;
        }
        if (members.empty())
            return r;
        std::vector<uint8_t> out;
        const uint32_t n = uint32_t(members.size());
        out.insert(out.end(), {(uint8_t)(n), (uint8_t)(n >> 8), (uint8_t)(n >> 16), (uint8_t)(n >> 24)});
        std::vector<std::vector<uint8_t>> bodies;
        for (const auto &m : members)
        {
            std::vector<uint8_t> body;
            if (!test_read_file(fs_path_join(source, m), body))
                return r; // not served: the engine settles it as failed
            const uint32_t len = uint32_t(body.size());
            out.insert(out.end(), {(uint8_t)(len), (uint8_t)(len >> 8), (uint8_t)(len >> 16), (uint8_t)(len >> 24)});
            out.insert(out.end(), body.begin(), body.end());
            bodies.push_back(std::move(body));
        }
        r.ok = sink(sink_context, out.data(), out.size());
        r.status = 200;
        return r;
    }
};

// installs the fake transport for the test's lifetime
struct bundle_transport_guard
{
    vfs_transport *prev;
    explicit bundle_transport_guard(vfs_transport *t) { prev = vfs_transport_set(t); }
    ~bundle_transport_guard() { vfs_transport_set(prev); }
};

VFS_TEST(fetch_bundles_small_blobs)
{
    test_vfs_shutdown guard;
    test_product_data prod;
    TEST_CHECK(test_build_product(prod, "fetch_bundle"));

    test_server srv;
    TEST_CHECK(test_server_start(srv, prod.root, false));

    fetch_log_mute mute;
    http_init(); // engine-level use: this test owns its curl globals
    vfs_fetch_params fetch_params;
    fetch_params.workers = 1;
    TEST_CHECK(vfs_fetch_start(fetch_params));
    const auto store = fs_path_join(prod.root, "fetch-blobs");
    vfs_fetch_set_store(store);
    const auto repo = test_server_url(srv, "/blobs/");
    vfs_fetch_set_repos(repo.c_str(), repo.c_str());

    // a transport that answers bundles and plain GETs the same way (the
    // real one is the web XHR transport; the seam is what is tested here)
    bundle_test_transport transport;
    transport.repo = repo;
    transport.store = store;
    transport.source = prod.blobs;
    bundle_transport_guard swap(&transport);

    vfs_fetch_bundle_params bundle;
    bundle.url = test_server_url(srv, "/bundle");
    bundle.member_ref = "/blobs"; // same root the repos hang from
    bundle.max_members = 8;
    vfs_fetch_set_bundle(bundle);

    // three small blobs, fetched concurrently: the engine must fold them
    std::vector<astr_t> tails;
    std::vector<uint64_t> sizes;
    for (size_t i = 0; i < 3; ++i)
    {
        const astr_t tail = test_loose_tail(("bundle" + std::to_string(i) + ".mul").c_str());
        std::vector<uint8_t> body(100 + i, uint8_t(0x40 + i));
        TEST_CHECK(test_write_file(fs_path_join(prod.blobs, tail), body));
        tails.push_back(tail);
        sizes.push_back(body.size());
    }
    // all in flight at once: the batch enqueues them together
    std::thread runner([&] { vfs_fetch_batch(tails, sizes, VFS_FETCH_PRIO_BG, false, nullptr); });
    runner.join();

    TEST_CHECK_MSG(
        transport.bundles >= 1,
        "no bundle was used (%llu plain gets, %llu bundles)",
        (unsigned long long)transport.gets,
        (unsigned long long)transport.bundles);
    for (size_t i = 0; i < tails.size(); ++i)
    {
        std::vector<uint8_t> stored;
        TEST_CHECK_MSG(
            test_read_file(fs_path_join(store, tails[i]), stored), "missing blob: %s", tails[i].c_str());
        TEST_CHECK_MSG(stored.size() == sizes[i], "bundle member size mismatch: %s", tails[i].c_str());
    }
    vfs_fetch_clear_bundle();
    vfs_fetch_stop();
    test_server_stop(srv);
}

VFS_TEST(fetch_recorder_writes_csv)
{
    test_vfs_shutdown guard;
    test_product_data prod;
    TEST_CHECK(test_build_product(prod, "fetch_record"));

    test_server srv;
    TEST_CHECK(test_server_start(srv, prod.root, false));
    TEST_CHECK(test_product_patch_repos(
        prod, test_server_url(srv, "/blobs/"), test_server_url(srv, "/blobs/")));

    fetch_log_mute mute;
    vfs_params params = test_fetch_params(prod, srv);
    const auto csv = fs_path_join(prod.root, "record.csv");
    params.record_path = csv;
    params.record_scenario = "fixture-run"; // explicit scenario
    vfs_set_params(params);
    TEST_CHECK(vfs_boot(nullptr)); // boot fetches are cache-warming: not recorded
    vfs_boot_wait();
    // game demand: resolving an asset through the store records it
    VfsPlan plan;
    TEST_CHECK(vfs_plan_ensure(plan));
    size_t tiledata_index = SIZE_MAX;
    for (size_t i = 0; i < plan.files.size(); ++i)
    {
        if (!plan.files[i].is_uop && plan.files[i].name == "tiledata.mul")
        {
            tiledata_index = i;
            break;
        }
    }
    TEST_CHECK_MSG(tiledata_index != SIZE_MAX, "tiledata.mul not in the plan");
    std::vector<uint8_t> states;
    vfs_store_params store_params;
    store_params.blobs_dir = params.blobs_dir;
    store_params.install_dir = params.install_dir;
    TEST_CHECK_MSG(
        vfs_store_rematerialize_asset(plan, store_params, states, nullptr, uint32_t(tiledata_index), 0),
        "demand resolution failed");
    vfs_shutdown();

    std::vector<uint8_t> bytes;
    TEST_CHECK_MSG(test_read_file(csv, bytes), "record csv missing");
    const astr_t text(bytes.begin(), bytes.end());
    TEST_CHECK_MSG(
        text.rfind("hash,pack,ul,tier_hint,first_access_ms,scenario\n", 0) == 0,
        "unexpected csv header");
    // the T0 loose file was materialized this run: record with T0 hint
    TEST_CHECK_MSG(text.find(",tiledata.mul,") != astr_t::npos, "tiledata record missing");
    TEST_CHECK_MSG(text.find("fixture-run\n") != astr_t::npos, "scenario column missing");

    // no scenario configured: the column defaults to "default"; a fresh
    // store+install reruns the full flow so a transition is recorded again
    vfs_params again = test_fetch_params(prod, srv);
    again.install_dir = fs_path_join(prod.root, "fetch-install2");
    again.blobs_dir = fs_path_join(prod.root, "fetch-blobs2");
    const auto csv2 = fs_path_join(prod.root, "record-default.csv");
    again.record_path = csv2;
    vfs_set_params(again);
    TEST_CHECK(vfs_boot(nullptr));
    vfs_boot_wait();
    TEST_CHECK(vfs_plan_ensure(plan));
    std::vector<uint8_t> states2;
    TEST_CHECK_MSG(
        vfs_store_rematerialize_asset(plan, store_params, states2, nullptr, uint32_t(tiledata_index), 0),
        "second demand resolution failed");
    vfs_shutdown();
    TEST_CHECK(test_read_file(csv2, bytes));
    const astr_t text2(bytes.begin(), bytes.end());
    TEST_CHECK_MSG(text2.find("default\n") != astr_t::npos, "default scenario missing");
    test_server_stop(srv);
}

// ---------------------------------------------------------------------------
// the continuous background sweep (T2/T3) and the in-game pool demotion
// ---------------------------------------------------------------------------

static uint64_t test_now_ms()
{
    return uint64_t(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch())
            .count());
}

// the sweep: a plain online boot converges the whole plan behind the game -
// on-demand tiers included, no game-side demand and no fetch_all involved
VFS_TEST(fetch_sweep_converges_ondemand_tiers)
{
    test_vfs_shutdown guard;
    test_product_data prod;
    TEST_CHECK(test_build_product(prod, "fetch_sweep"));
    test_server srv;
    TEST_CHECK(test_server_start(srv, prod.root, false));
    TEST_CHECK(test_product_patch_repos(
        prod, test_server_url(srv, "/blobs/"), test_server_url(srv, "/blobs/")));

    const auto params = test_fetch_params(prod, srv); // background_sweep defaults on
    vfs_set_params(params);
    TEST_CHECK_MSG(vfs_boot(nullptr), "boot failed");
    vfs_boot_wait(); // T1 + convergence + the sweep
    vfs_shutdown();

    // every pack asset with content (T2 by default; the fixture's zero-byte
    // part is the planned hole and stays one) materialized with real bytes
    CUopMappedFile pack;
    TEST_CHECK_MSG(test_load_pack(params, prod.pack_name.c_str(), pack), "pack load failed");
    for (const auto &part : prod.parts)
    {
        if (part.payload.empty())
            continue; // the planned hole
        const auto *entry = pack.GetAsset(part.uop_hash());
        TEST_CHECK_MSG(entry != nullptr, "a pack block is missing after the sweep");
        if (entry != nullptr)
            TEST_CHECK(pack.GetData(entry) == part.payload);
    }
    // the T3 music file (deferred at boot) converged too
    const auto music = fs_path_join(params.install_dir, "Music", "Digital", "Britainpos.mp3");
    std::vector<uint8_t> bytes;
    TEST_CHECK_MSG(test_read_file(music, bytes), "T3 music not materialized");
    TEST_CHECK_MSG(bytes == prod.loose[1].payload, "T3 music bytes differ");
    test_server_stop(srv);
}

// --streaming-no-sweep (params.background_sweep = false) restores the old
// on-demand-only contract: the on-demand tiers stay untouched after boot
VFS_TEST(fetch_no_sweep_keeps_ondemand_untouched)
{
    test_vfs_shutdown guard;
    test_product_data prod;
    TEST_CHECK(test_build_product(prod, "fetch_nosweep"));
    test_server srv;
    TEST_CHECK(test_server_start(srv, prod.root, false));
    TEST_CHECK(test_product_patch_repos(
        prod, test_server_url(srv, "/blobs/"), test_server_url(srv, "/blobs/")));

    auto params = test_fetch_params(prod, srv);
    params.background_sweep = false;
    vfs_set_params(params);
    TEST_CHECK_MSG(vfs_boot(nullptr), "boot failed");
    vfs_boot_wait();
    vfs_shutdown();

    // the T2 pack blob and the T3 music blob were never requested
    TEST_CHECK_MSG(
        !fs_path_exists(fs_path_join(params.blobs_dir, prod.parts[1].blob_rel)),
        "the sweep-off boot must not fetch T2 pack blobs");
    TEST_CHECK_MSG(
        !fs_path_exists(fs_path_join(params.blobs_dir, prod.loose[1].blob_rel)),
        "the sweep-off boot must not fetch T3 blobs");
    test_server_stop(srv);
}

// the in-game demotion parks one worker (N -> N-1 active, clamped at 1)
VFS_TEST(fetch_ingame_parks_one_worker)
{
    test_vfs_shutdown guard;
    vfs_fetch_params params;
    params.workers = 4;
    TEST_CHECK(vfs_fetch_start(params));
    TEST_CHECK_MSG(vfs_fetch_active_workers() == 4, "the pool starts at full size");
    vfs_fetch_set_ingame();
    TEST_CHECK_MSG(vfs_fetch_active_workers() == 3, "in-game parks exactly one worker");
    vfs_fetch_stop();

    // single-worker pools clamp: the last worker never parks
    params.workers = 1;
    TEST_CHECK(vfs_fetch_start(params));
    vfs_fetch_set_ingame();
    TEST_CHECK_MSG(vfs_fetch_active_workers() == 1, "the last worker must stay active");
    vfs_fetch_stop();
}

// the sweep lane: with 2 workers the sweep runs one job at a time (cap =
// active-1), so a demand request enqueued mid-sweep always jumps the queue -
// it completes before any not-yet-started sweep job (the lane blocks the
// second worker from taking sweep work, and the stalled S1 holds the lane)
VFS_TEST(fetch_demand_beats_sweep)
{
    test_vfs_shutdown guard;
    test_product_data prod;
    TEST_CHECK(test_build_product(prod, "fetch_lane"));
    test_server srv;
    TEST_CHECK(test_server_start(srv, prod.root, false));
    TEST_CHECK(test_product_patch_repos(
        prod, test_server_url(srv, "/blobs/"), test_server_url(srv, "/blobs/")));

    vfs_fetch_params fparams;
    fparams.workers = 2;
    http_init();
    TEST_CHECK(vfs_fetch_start(fparams));
    vfs_fetch_set_store(fs_path_join(prod.root, "lane-blobs"));
    const astr_t repo = test_server_url(srv, "/blobs/");
    vfs_fetch_set_repos(repo.c_str(), repo.c_str());

    // three sweep blobs saturate the lane; the demand blob races them. S1
    // rides the server's /slow/ stall so the first sweep stays in flight
    // while demand is enqueued (deterministic ordering). Threads only
    // record outcomes - the test framework is not thread-safe
    const astr_t slow_rel = astr_t("slow/") + prod.parts[0].blob_rel;
    std::atomic<uint64_t> done_at[4] = {{0}, {0}, {0}, {0}};
    std::atomic<bool> ok[4] = {{false}, {false}, {false}, {false}};
    const auto sweep_job = [&prod, &done_at, &ok](const astr_t &rel, size_t slot) {
        ok[slot] = vfs_fetch_blob_to_store(
            rel.c_str(), prod.parts[slot].blob.size(), false, 0, VFS_FETCH_PRIO_SWEEP);
        done_at[slot] = test_now_ms();
    };
    const auto demand_job = [&prod, &done_at, &ok]() {
        const auto &tile = prod.loose[0];
        ok[3] = vfs_fetch_blob_to_store(
            tile.blob_rel.c_str(), tile.blob.size(), false, 0, VFS_FETCH_PRIO_DEMAND);
        done_at[3] = test_now_ms();
    };
    std::thread s0(sweep_job, slow_rel, 0), s1(sweep_job, prod.parts[1].blob_rel, 1),
        s2(sweep_job, prod.parts[2].blob_rel, 2);
    for (int i = 0; i < 5000 && vfs_fetch_sweep_running() == 0; ++i)
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    TEST_CHECK_MSG(vfs_fetch_sweep_running() == 1, "the lane must cap sweeps below the pool");

    std::thread d(demand_job);
    d.join();
    s0.join();
    s1.join();
    s2.join();
    vfs_fetch_stop();
    for (int i = 0; i < 4; ++i)
        TEST_CHECK_MSG(ok[i], "every lane test fetch must succeed");
    TEST_CHECK_MSG(
        done_at[3] <= done_at[1] && done_at[3] <= done_at[2],
        "demand must complete before not-yet-started sweep jobs");
    test_server_stop(srv);
}

// dedup promotion: the game demanding a tail that the sweep already has
// QUEUED (lane full, not started) must jump the queue - the demand call
// promotes the queued job and completes while the sweep still holds the
// lane on the stalled first blob. Without promotion this demand waits
// behind the lane and lands after the stalled sweep finishes
VFS_TEST(fetch_demand_promotes_queued_sweep)
{
    test_vfs_shutdown guard;
    test_product_data prod;
    TEST_CHECK(test_build_product(prod, "fetch_promote"));
    test_server srv;
    TEST_CHECK(test_server_start(srv, prod.root, false));
    TEST_CHECK(test_product_patch_repos(
        prod, test_server_url(srv, "/blobs/"), test_server_url(srv, "/blobs/")));

    vfs_fetch_params fparams;
    fparams.workers = 2;
    http_init();
    TEST_CHECK(vfs_fetch_start(fparams));
    vfs_fetch_set_store(fs_path_join(prod.root, "promote-blobs"));
    const astr_t repo = test_server_url(srv, "/blobs/");
    vfs_fetch_set_repos(repo.c_str(), repo.c_str());

    // S1 stalls in flight holding the lane; S2/S3 sit queued behind it
    const astr_t slow_rel = astr_t("slow/") + prod.parts[0].blob_rel;
    std::atomic<uint64_t> done_at[3] = {{0}, {0}, {0}};
    std::atomic<bool> ok[3] = {{false}, {false}, {false}};
    const auto sweep_job = [&prod, &done_at, &ok](const astr_t &rel, size_t slot) {
        ok[slot] = vfs_fetch_blob_to_store(
            rel.c_str(), prod.parts[slot].blob.size(), false, 0, VFS_FETCH_PRIO_SWEEP);
        done_at[slot] = test_now_ms();
    };
    std::thread s0(sweep_job, slow_rel, 0), s1(sweep_job, prod.parts[1].blob_rel, 1),
        s2(sweep_job, prod.parts[2].blob_rel, 2);
    for (int i = 0; i < 5000 && vfs_fetch_sweep_running() == 0; ++i)
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    TEST_CHECK_MSG(vfs_fetch_sweep_running() == 1, "the lane must cap sweeps below the pool");

    // demand the QUEUED S2's tail: the dedup must promote it to the demand
    // lane so it fetches now, on the idle second worker, while S1 stalls
    TEST_CHECK(vfs_fetch_blob_to_store(
        prod.parts[1].blob_rel.c_str(), prod.parts[1].blob.size(), false, 0,
        VFS_FETCH_PRIO_DEMAND));

    s0.join();
    s1.join();
    s2.join();
    vfs_fetch_stop();
    for (int i = 0; i < 3; ++i)
        TEST_CHECK_MSG(ok[i], "every promotion test fetch must succeed");
    TEST_CHECK_MSG(
        done_at[1] < done_at[0],
        "the promoted tail must complete while the stalled sweep holds the lane");
    test_server_stop(srv);
}

// shutdown mid-streaming: vfs_shutdown must SIGNAL the background tier.
// Pre-fix the flag was never set: quitting before the first frame hung
// forever on the tier's frame gate, and quitting mid-sweep walked every
// remaining chunk against the dead pool inside the join (the materialize
// + "pool not running" spam)
VFS_TEST(fetch_shutdown_stops_the_background_tier)
{
    test_vfs_shutdown guard;
    test_product_data prod;
    TEST_CHECK(test_build_product(prod, "fetch_shutdown"));
    test_server srv;
    TEST_CHECK(test_server_start(srv, prod.root, false));
    TEST_CHECK(test_product_patch_repos(
        prod, test_server_url(srv, "/blobs/"), test_server_url(srv, "/blobs/")));

    const auto params = test_fetch_params(prod, srv);
    vfs_set_params(params);
    TEST_CHECK_MSG(vfs_boot(nullptr), "boot failed");
    // deliberately NO first-frame notification: the background tier drains
    // its (empty) T1 list and parks on the frame gate
    std::this_thread::sleep_for(std::chrono::milliseconds(200));

    const auto start = test_now_ms();
    vfs_shutdown();
    const auto elapsed = test_now_ms() - start;
    TEST_CHECK_MSG(
        elapsed < 10000,
        "shutdown must signal the background tier (took %" PRIu64 "ms)",
        elapsed);
    test_server_stop(srv);
}

// quitting mid-sweep (the live case): shutdown aborts the sweep promptly
// and the interrupted install stays bootable - the journal replays the
// marks that landed, the next boot re-sweeps the rest
VFS_TEST(fetch_shutdown_mid_sweep_returns_promptly)
{
    test_vfs_shutdown guard;
    test_product_data prod;
    TEST_CHECK(test_build_product(prod, "fetch_shutdown_sweep"));
    test_server srv;
    TEST_CHECK(test_server_start(srv, prod.root, false));
    TEST_CHECK(test_product_patch_repos(
        prod, test_server_url(srv, "/blobs/"), test_server_url(srv, "/blobs/")));

    const auto params = test_fetch_params(prod, srv);
    vfs_set_params(params);
    TEST_CHECK_MSG(vfs_boot(nullptr), "boot failed");
    vfs_notify_first_frame(); // the sweep starts behind the game
    // wait until the sweep made progress: a T2 blob landed in the store
    const auto t2_blob = fs_path_join(params.blobs_dir, prod.parts[1].blob_rel);
    for (int i = 0; i < 5000 && !fs_path_exists(t2_blob); ++i)
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    TEST_CHECK_MSG(fs_path_exists(t2_blob), "the sweep never started");

    const auto start = test_now_ms();
    vfs_shutdown();
    const auto elapsed = test_now_ms() - start;
    TEST_CHECK_MSG(
        elapsed < 10000,
        "shutdown must abort the sweep promptly (took %" PRIu64 "ms)",
        elapsed);

    // the interrupted install must remain bootable
    vfs_set_params(params);
    TEST_CHECK_MSG(vfs_boot(nullptr), "reboot after a mid-sweep shutdown failed");
    vfs_boot_wait();
    vfs_shutdown();
    test_server_stop(srv);
}

// ---------------------------------------------------------------------------
// the aops patch format: patchcfg + UTF-16 patchlist -> the same vfs plan
// ---------------------------------------------------------------------------

// writes the patchlist as UTF-16LE with BOM and CRLF (the wire format)
static void test_aops_write_patchlist(const fs_path &path, const std::vector<astr_t> &lines)
{
    astr_t utf16;
    utf16.push_back(char(0xFF));
    utf16.push_back(char(0xFE));
    for (const auto &line : lines)
    {
        for (const char c : line)
        {
            utf16.push_back(c);
            utf16.push_back(char(0));
        }
        utf16.push_back('\r');
        utf16.push_back(char(0));
        utf16.push_back('\n');
        utf16.push_back(char(0));
    }
    std::vector<uint8_t> payload(utf16.begin(), utf16.end());
    fs_file_write(path, payload);
}

// the offline plan build: the patchlist filters down to UO data files,
// lowercased, deduped; launcher/web files stay out
VFS_TEST(aops_plan_filters_and_normalizes)
{
    test_vfs_shutdown guard;
    const auto root = test_dir("aops_plan");
    const auto patchlist = fs_path_join(root, "patchlist");
    const auto blobs = fs_path_join(root, "blobs");
    TEST_CHECK(fs_path_create(fs_path_join(blobs, "aops")));
    vfs_aops_config cfg;
    TEST_CHECK(vfs_aops_parse_patchcfg(
        reinterpret_cast<const uint8_t *>("[project]\ncustom_extension=aops\n"
                                         "[patch_system_configuration]\n"
                                         "online_patch_directory=/data/\n"),
        strlen("[project]\ncustom_extension=aops\n"
               "[patch_system_configuration]\n"
               "online_patch_directory=/data/\n"),
        "https://shard.test/fc", &cfg));
    TEST_CHECK_MSG(
        cfg.patch_directory == "https://shard.test/fc/data/",
        "the data url must resolve against the root");
    TEST_CHECK_MSG(cfg.custom_extension == "aops", "the extension must carry");

    test_aops_write_patchlist(patchlist, {
        "test1\\tiledata.mul|01012024|12|0|0|0|3072|No|No|aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa",
        "test1\\Cliloc.enu|02022024|1|2|3|0|654|No|No|bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb",
        "data\\Launcher.exe|03032025|1|2|3|0|123|Yes|No|cccccccccccccccccccccccccccccccc",
        "test1\\shard art.png|04042025|1|2|3|0|999|No|No|dddddddddddddddddddddddddddddddd",
        "Faerham Citadel\\ExternalImages\\gumps\\83.png|06062025|1|2|3|0|2048|No|No|ffffffffffffffffffffffffffffffff",
        "test1\\TILEDATA.MUL|05052025|1|2|3|0|111|No|No|eeeeeeeeeeeeeeeeeeeeeeeeeeeeeeee",
    });

    vfs_params params;
    params.enabled = true;
    params.install_dir = fs_path_join(root, "install");
    params.blobs_dir = blobs;
    params.product_file = patchlist;
    vfs_set_params(params);

    VfsPlan plan;
    TEST_CHECK_MSG(vfs_plan_rebuild(plan), "the aops plan build failed");
    TEST_CHECK_MSG(plan.files.size() == 3, "data files plus the ExternalImages entry plan");
    bool have_tile = false, have_cliloc = false, have_image = false;
    for (const auto &file : plan.files)
    {
        if (file.name == "externalimages/gumps/83.png")
        {
            have_image = true;
            TEST_CHECK_MSG(
                file.assets.front().blob == "Faerham%20Citadel/ExternalImages/gumps/83.pngaops",
                "the image tail keeps the encoded path and the aops extension");
        }
        else if (file.name == "tiledata.mul")
        {
            have_tile = true;
            TEST_CHECK_MSG(file.size == 3072, "the first entry wins the dedup");
        }
        else if (file.name == "cliloc.enu")
        {
            have_cliloc = true;
        }
        TEST_CHECK_MSG(file.name == str_lower(file.name), "names install lowercase");
    }
    TEST_CHECK_MSG(
        have_tile && have_cliloc && have_image,
        "the UO data entries and the image replacement must plan");
    TEST_CHECK_MSG(
        plan.files[0].assets.front().blob == "test1/tiledata.mulaops",
        "the tail carries the url-encoded path and the aops extension");
}

// patch servers declare plain http:// data urls while the origin redirects to
// https://; a followed redirect is a different origin, so the HTTP client
// loses keep-alive and every ranged window pays a fresh handshake. When the
// product manifest itself arrived over https from the same host, the data
// urls are upgraded in place - host and path stay byte-identical.
VFS_TEST(aops_upgrades_data_urls_to_https)
{
    test_vfs_shutdown guard;
    struct aops_case
    {
        const char *manifest;   // product url (scheme decides the upgrade)
        const char *directory;  // patch server's declared data url
        const char *expected;   // the url the plan must carry afterwards
    };
    static const aops_case cases[] = {
        // https manifest, same host: upgraded (the redirect-avoidance fix)
        { "https://shard.test/fc/patchlist", "http://shard.test/fc/data/",
          "https://shard.test/fc/data/" },
        // https manifest, DIFFERENT host: untouched (no proof that host has TLS)
        { "https://shard.test/fc/patchlist", "http://other.test/data/",
          "http://other.test/data/" },
        // http manifest: the server genuinely serves plain http, untouched
        { "http://shard.test/fc/patchlist", "http://shard.test/fc/data/",
          "http://shard.test/fc/data/" },
        // already https: idempotent
        { "https://shard.test/fc/patchlist", "https://shard.test/fc/data/",
          "https://shard.test/fc/data/" },
    };

    size_t index = 0;
    for (const auto &c : cases)
    {
        const std::string dir_name = "aops_https_" + std::to_string(index++);
        const auto root = test_dir(dir_name.c_str());
        const auto blobs = fs_path_join(root, "blobs");
        const auto patchlist = fs_path_join(root, "patchlist");
        TEST_CHECK(fs_path_create(fs_path_join(blobs, "aops")));

        test_aops_write_patchlist(patchlist, { "test1\\tiledata.mul|01012024|12|0|0|0|3072|No|"
                                               "No|aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa" });
        // cached patchcfg so the build never needs the fetch seam
        const astr_t ini = astr_t("[project]\ncustom_extension=aops\n"
                                  "[patch_system_configuration]\nonline_patch_directory=") +
                           c.directory + "\n";
        std::vector<uint8_t> ini_bytes(ini.begin(), ini.end());
        TEST_CHECK(fs_file_write(
            fs_path_ascii(fs_path_join(blobs, "aops", "patchcfg")), ini_bytes));
        std::vector<uint8_t> patchlist_bytes;
        TEST_CHECK(fs_file_read(fs_path_ascii(patchlist), patchlist_bytes));

        vfs_manifest_params params;
        params.blobs_dir = blobs;
        VfsPlan plan;
        TEST_CHECK_MSG(
            vfs_aops_build_plan(params, patchlist_bytes, c.manifest, plan),
            "the aops plan build failed");
        TEST_CHECK_MSG(
            plan.file_repo == c.expected,
            ("data url mismatch for " + astr_t(c.manifest) + " + " + astr_t(c.directory) +
             ": got " + plan.file_repo + ", want " + astr_t(c.expected))
                .c_str());
    }
}

// the full pipeline over http: patchcfg + patchlist fetch, T0 blocking
// install of the core file, fetch_all converging the rest - and the
// update flow (serial drift re-fetches exactly the changed file)
VFS_TEST(aops_boot_installs_and_drifts)
{
    test_vfs_shutdown guard;
    const auto root = test_dir("aops_boot");
    const auto blobs = fs_path_join(root, "data");
    test_server srv;
    TEST_CHECK(test_server_start(srv, root, false));

    const astr_t repo = test_server_url(srv, "/data/");
    const auto patchlist = fs_path_join(root, "patchlist");
    const auto patchcfg = fs_path_join(root, "patchcfg");
    const auto tile_blob = fs_path_join(blobs, "test1", "tiledata.mulaops");
    const auto cliloc_blob = fs_path_join(blobs, "test1", "cliloc.enuaops");

    const std::vector<uint8_t> tile_payload(3072, 0xAB);
    std::vector<uint8_t> cliloc_payload(654, 0xCD);
    const std::vector<uint8_t> cliloc_payload_v2(700, 0xEF);

    // a minimal gumpartlegacymul.uop: header + one section + one stored
    // block (a 10x20 gump) so the plan refines it into a hashed range asset
    uint32_t gump_hash_ph = 0, gump_hash_sh = 0;
    const astr_t gump_virtual = "build/gumpartlegacymul/000000.tga";
    {
        // the entry hash is the virtual name's jenkins hash (UOP word order)
        uint64_t h = uo_jenkins_hash(gump_virtual.c_str());
        gump_hash_ph = UOP_HASH_SH(h);
        gump_hash_sh = UOP_HASH_PH(h);
    }
    astr_t gump_uop;
    const auto push_u16 = [&gump_uop](uint16_t v) {
        gump_uop.push_back(char(v & 0xFF));
        gump_uop.push_back(char((v >> 8) & 0xFF));
    };
    const auto push_u32 = [&gump_uop](uint32_t v) {
        for (int i = 0; i < 4; ++i)
            gump_uop.push_back(char((v >> (8 * i)) & 0xFF));
    };
    const auto push_u64 = [&gump_uop](uint64_t v) {
        for (int i = 0; i < 8; ++i)
            gump_uop.push_back(char((v >> (8 * i)) & 0xFF));
    };
    push_u32(0x0050594D); // MYP\0
    push_u32(4);          // version
    push_u32(0x12345678); // signature
    push_u64(40);         // section offset
    push_u32(1);          // capacity
    push_u32(1);          // count
    push_u32(1);          // section count
    push_u32(1);          // unk1
    push_u32(0);          // unk2
    push_u32(1);          // section: file count
    push_u64(0);          // section: next section
    // the block sits right after the 34-byte entry: 40 + 12 + 34 = 86
    push_u64(86);         // entry: offset (after the 6-byte metadata)
    push_u32(6);          // entry: metadata size
    push_u32(16);         // entry: compressed size (stored)
    push_u32(16);         // entry: decompressed size
    push_u64((uint64_t(gump_hash_sh) << 32) | gump_hash_ph); // entry: hash
    push_u32(0);          // entry: checksum
    push_u16(0);          // entry: flags (stored)
    // block @64: [6-byte metadata][16-byte payload: 10x20 dims + filler]
    gump_uop.push_back(char(3));
    gump_uop.push_back(char(0));
    gump_uop.push_back(char(2));
    gump_uop.push_back(char(0));
    gump_uop.push_back(char(0));
    gump_uop.push_back(char(0));
    push_u32(10);
    push_u32(20);
    for (int i = 0; i < 8; ++i)
        gump_uop.push_back(char(0x5A));
    // pad to the declared patchlist size (>= the refine minimum) so the
    // declared size, the blob and the ranged block all agree
    while (gump_uop.size() < 600000)
        gump_uop.push_back(char(0));

    const auto write_product = [&](uint64_t cliloc_size) {
        test_aops_write_patchlist(patchlist, {
            "test1\\tiledata.mul|01012024|12|0|0|0|3072|No|No|aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa",
            "test1\\Cliloc.enu|02022024|1|2|3|0|" + std::to_string(cliloc_size) +
                "|No|No|bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb",
            "test1\\gumpartlegacymul.uop|03032025|1|2|3|0|600000|No|No|cccccccccccccccccccccccccccccccc",
        });
    };
    TEST_CHECK(fs_path_create(fs_path_join(blobs, "test1")));
    const auto gump_blob = fs_path_join(blobs, "test1", "gumpartlegacymul.uopaops");
    TEST_CHECK(fs_file_write(fs_path_ascii(tile_blob), tile_payload));
    TEST_CHECK(fs_file_write(fs_path_ascii(cliloc_blob), cliloc_payload));
    std::vector<uint8_t> gump_bytes(gump_uop.begin(), gump_uop.end());
    TEST_CHECK(fs_file_write(fs_path_ascii(gump_blob), gump_bytes));
    write_product(654);
    const astr_t ini = "[project]\nname=t\n\n[patch_system_configuration]\n"
                       "online_patch_directory=" + repo + "\n";
    std::vector<uint8_t> ini_bytes(ini.begin(), ini.end());
    TEST_CHECK(fs_file_write(fs_path_ascii(patchcfg), ini_bytes));

    vfs_params params;
    params.enabled = true;
    params.install_dir = fs_path_join(root, "install");
    params.blobs_dir = fs_path_join(root, "install", "cache", "blobs");
    params.product_url = test_server_url(srv, "/patchlist");
    vfs_set_params(params);

    // boot: product + patchcfg fetch, aops plan, T0 blocking install
    TEST_CHECK_MSG(vfs_boot(nullptr), "the aops boot failed");
    std::vector<uint8_t> bytes;
    TEST_CHECK_MSG(
        test_read_file(fs_path_join(params.install_dir, "tiledata.mul"), bytes),
        "the core file must install before the first frame");
    TEST_CHECK_MSG(bytes == tile_payload, "the installed bytes must match the aops blob");
    vfs_shutdown();

    // converge the rest
    vfs_set_params(params);
    TEST_CHECK(vfs_boot(nullptr));
    TEST_CHECK(vfs_fetch_all(nullptr));
    vfs_boot_wait();
    TEST_CHECK_MSG(
        test_read_file(fs_path_join(params.install_dir, "cliloc.enu"), bytes),
        "cliloc must materialize");
    TEST_CHECK_MSG(bytes == cliloc_payload, "cliloc bytes must match");

    // the game requests mixed-case names ("Skills.idx"): the managed
    // mapping resolves them against the lowercase install
    uint8_t *mapped = nullptr;
    size_t mapped_size = 0;
    TEST_CHECK_MSG(
        vfs_map_file(fs_path_join(params.install_dir, "TileData.MUL"), mapped, mapped_size),
        "a case-variant request must map the lowercase install");
    TEST_CHECK_MSG(mapped_size == 3072, "the mapped size must match the plan");
    vfs_unmap_file(mapped, mapped_size);

    // hole-baked gump entries resolve their dimensions through the trap on
    // first use (the GetGumpPixels "bad size:0,0" fix): bake one exactly
    // like UopReadIndexFile does, then resolve through vfs_gump_dims_resolve
    VfsPlan bound_plan;
    TEST_CHECK(vfs_plan_ensure(bound_plan));
    const VfsAsset *gump_asset = nullptr;
    for (const auto &file : bound_plan.files)
    {
        if (file.name == "gumpartlegacymul.uop")
        {
            for (const auto &asset : file.assets)
            {
                if (asset.uop_hash == UOP_HASH(gump_hash_sh, gump_hash_ph))
                    gump_asset = &asset;
            }
        }
    }
    TEST_CHECK_MSG(gump_asset != nullptr, "the refined gump block must be in the plan");
    uint8_t *gump_base = nullptr;
    size_t gump_size = 0;
    TEST_CHECK(vfs_map_file(
        fs_path_join(params.install_dir, "gumpartlegacymul.uop"), gump_base, gump_size));
    uint64_t gump_offset = 0;
    uint32_t gump_data_size = 0;
    TEST_CHECK_MSG(
        vfs_asset_by_hash(gump_base, UOP_HASH(gump_hash_sh, gump_hash_ph), &gump_offset, &gump_data_size),
        "the planned gump block must resolve by hash");
    CIndexObject baked;
    baked.Address = uintptr_t(gump_base) + gump_offset;
    baked.DataSize = gump_data_size;
    TEST_CHECK_MSG(
        vfs_gump_dims_resolve(&baked), "the hole-baked gump must resolve dims on first use");
    TEST_CHECK_MSG(
        baked.Width == 10 && baked.Height == 20,
        "the resolved dims must come from the block (got %dx%d)",
        baked.Width,
        baked.Height);
    vfs_unmap_file(gump_base, gump_size);
    // update check: same patchlist is up to date
    vfs_set_params(params);
    vfs_update_info info;
    TEST_CHECK_MSG(vfs_update_check(&info), "the aops update check failed");
    TEST_CHECK_MSG(!info.update_available, "the same patchlist is up to date");
    TEST_CHECK_MSG(
        info.remote_serial == info.local_serial, "both sides fingerprint the patchlist");

    // upstream change: the cliloc entry bumps - exactly that file re-fetches
    vfs_shutdown(); // the drift boot is a fresh boot cycle
    TEST_CHECK(fs_file_write(fs_path_ascii(cliloc_blob), cliloc_payload_v2));
    write_product(700);
    const uint64_t tile_hits =
        test_server_hits(srv, ("/data/test1/tiledata.mulaops"));
    TEST_CHECK(vfs_boot(nullptr));
    vfs_boot_wait();
    TEST_CHECK_MSG(
        test_server_hits(srv, ("/data/test1/tiledata.mulaops")) == tile_hits,
        "an unchanged file must not re-download on drift");
    TEST_CHECK_MSG(
        test_read_file(fs_path_join(params.install_dir, "cliloc.enu"), bytes) &&
            bytes == cliloc_payload_v2,
        "the changed file must update");
    vfs_shutdown();
    test_server_stop(srv);
}
