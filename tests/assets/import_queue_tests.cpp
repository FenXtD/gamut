// SPDX-License-Identifier: Apache-2.0
// Background import queue (ADR-0189): imports run on worker threads with their own database,
// report per-file state and errors, can be cancelled and retried, and leave cooked files the
// caller's database treats as up to date.
#include "doctest.h"
#include "gamut/assets/database.hpp"
#include "gamut/assets/import_cancel.hpp"
#include "gamut/assets/import_queue.hpp"
#include "gamut/assets/texture_compression.hpp"
#include "gamut/render/image.hpp"

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <format>
#include <functional>
#include <mutex>
#include <ostream>
#include <thread>

using namespace gamut;
using namespace gamut::assets;

namespace {

struct Project {
    fs::Path path;
    explicit Project(const char* name) {
        path = std::filesystem::temp_directory_path() / (std::string(name) + "_" + Uuid::generate().to_string().substr(0, 8));
        std::filesystem::remove_all(path);
        std::filesystem::create_directories(path / "assets" / "textures");
    }
    ~Project() {
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
    }
    void texture(const std::string& name, std::uint32_t size, std::uint32_t colour) const {
        auto bytes = render::encode_png(render::make_checker(size, 4, colour, 0xff000000u));
        REQUIRE(bytes.ok());
        REQUIRE(fs::write_atomic(path / "assets" / "textures" / name, *bytes).ok());
    }
    // Noise: every 4x4 block differs, so block compression takes its full time. Seeded per run so
    // the shared cooked cache never already holds the result.
    void noise(const std::string& name, std::uint32_t size) const {
        render::Image img;
        img.width = img.height = size;
        img.pixels.resize(std::size_t{size} * size * 4);
        std::uint32_t x = static_cast<std::uint32_t>(std::hash<std::string>{}(Uuid::generate().to_string())) | 1u;
        for (std::size_t i = 0; i < img.pixels.size(); ++i) {
            x ^= x << 13;
            x ^= x >> 17;
            x ^= x << 5;
            img.pixels[i] = i % 4 == 3 ? std::uint8_t{255} : static_cast<std::uint8_t>(x);
        }
        auto bytes = render::encode_png(img);
        REQUIRE(bytes.ok());
        REQUIRE(fs::write_atomic(path / "assets" / "textures" / name, *bytes).ok());
    }
    void broken(const std::string& name) const {
        REQUIRE(fs::write_text_atomic(path / "assets" / "textures" / name, "not a png").ok());
    }
};

const ImportItem* item(const std::vector<ImportItem>& items, std::string_view path) {
    const auto it = std::find_if(items.begin(), items.end(), [&](const ImportItem& i) { return i.path == path; });
    return it == items.end() ? nullptr : &*it;
}

} // namespace

TEST_CASE("import queue: imports in the background, reports per-file results and errors") {
    Project p("gamut_import_queue");
    for (int i = 0; i < 6; ++i) p.texture(std::format("t{}.png", i), 64, 0xff0000ffu + static_cast<std::uint32_t>(i) * 0x100u);
    p.broken("bad.png");
    auto db = AssetDatabase::open(p.path);
    REQUIRE(db.ok());
    (void)(*db)->refresh();

    auto q = ImportQueue::open(p.path, 2);
    REQUIRE(q.ok());
    CHECK((*q)->worker_count() == 2);
    // Paused, so the second call deterministically sees queued items (a finished item is queued again by design).
    (*q)->set_paused(true);
    CHECK((*q)->enqueue_all() == 7);
    (void)(*q)->enqueue_all();
    CHECK((*q)->progress().total == 7); // not listed twice
    (*q)->set_paused(false);
    REQUIRE((*q)->wait_idle());
    const ImportProgress pr = (*q)->progress();
    CHECK(pr.total == 7);
    CHECK(pr.imported == 6);
    CHECK(pr.failed == 1);
    CHECK_FALSE(pr.busy());
    CHECK(pr.fraction() == doctest::Approx(1.0f));
    const auto items = (*q)->items();
    const ImportItem* bad = item(items, "textures/bad.png");
    REQUIRE(bad != nullptr);
    CHECK(bad->state == ImportState::Failed);
    CHECK_FALSE(bad->error.empty());
    CHECK(bad->attempts == 1);
    const ImportItem* good = item(items, "textures/t3.png");
    REQUIRE(good != nullptr);
    CHECK(good->state == ImportState::Imported);
    CHECK(good->seconds >= 0.0);

    // The caller's database sees the cooked results as current.
    for (const auto& r : (*db)->records())
        if (r.path != "textures/bad.png") CHECK((*db)->is_up_to_date(r.uuid).value());
    // Each finished item is reported once.
    const auto finished = (*q)->take_finished();
    CHECK(finished.size() == 7);
    CHECK((*q)->take_finished().empty());

    // Fix the broken file and retry only it; a second pass over everything is up to date.
    p.texture("bad.png", 32, 0xff00ff00u);
    CHECK((*q)->retry_failed() == 1);
    REQUIRE((*q)->wait_idle());
    CHECK(item((*q)->items(), "textures/bad.png")->state == ImportState::Imported);
    CHECK(item((*q)->items(), "textures/bad.png")->attempts == 2);
    (*q)->clear_finished();
    CHECK((*q)->progress().total == 0);
    CHECK((*q)->enqueue_all() == 7);
    REQUIRE((*q)->wait_idle());
    CHECK((*q)->progress().up_to_date == 7);
}

TEST_CASE("import queue: cancelling drops queued work, pausing holds it, settings changes are seen") {
    Project p("gamut_import_cancel");
    for (int i = 0; i < 8; ++i) p.texture(std::format("c{}.png", i), 256, 0xff112233u + static_cast<std::uint32_t>(i));
    auto db = AssetDatabase::open(p.path);
    REQUIRE(db.ok());
    (void)(*db)->refresh();
    auto q = ImportQueue::open(p.path, 1);
    REQUIRE(q.ok());

    (*q)->set_paused(true);
    CHECK((*q)->paused());
    CHECK((*q)->enqueue_all() == 8);
    CHECK_FALSE((*q)->wait_idle(std::chrono::milliseconds(50))); // paused with work left
    CHECK((*q)->progress().queued == 8);
    const Uuid first = (*q)->items().front().uuid;
    CHECK((*q)->cancel(first));
    CHECK_FALSE((*q)->cancel(first)); // already cancelled
    CHECK((*q)->cancel_all() == 7);
    CHECK((*q)->progress().cancelled == 8);
    (*q)->set_paused(false);
    REQUIRE((*q)->wait_idle());
    CHECK((*q)->progress().imported == 0);
    for (const auto& r : (*db)->records()) CHECK_FALSE((*db)->is_up_to_date(r.uuid).value());

    // Retry one cancelled item, then everything.
    CHECK((*q)->retry(first));
    REQUIRE((*q)->wait_idle());
    CHECK((*q)->progress().imported == 1);
    CHECK((*q)->retry_failed() == 7);
    REQUIRE((*q)->wait_idle());
    CHECK((*q)->progress().imported == 8);

    // Import settings changed through the caller's database are picked up by the queue.
    const AssetRecord* rec = (*db)->find(first);
    REQUIRE(rec != nullptr);
    json::Value settings = rec->settings.is_object() ? rec->settings : json::Value::object();
    settings.set("max_size", json::Value(64.0));
    REQUIRE((*db)->set_settings(first, settings).ok());
    CHECK_FALSE((*db)->is_up_to_date(first).value());
    CHECK((*q)->enqueue({{first, ""}}) == 1);
    REQUIRE((*q)->wait_idle());
    CHECK(item((*q)->items(), rec->path)->state == ImportState::Imported);
    CHECK((*db)->is_up_to_date(first).value());
    auto tex = (*db)->load_texture(first);
    REQUIRE(tex.ok());
    REQUIRE_FALSE(tex->mips.empty());
    CHECK(tex->mips[0].width <= 64);

    // A destroyed queue with pending work joins cleanly.
    (*q)->set_paused(true);
    (void)(*q)->retry_failed();
    (*q)->clear_finished();
    CHECK((*q)->enqueue_all() == 8);
    q->reset();
}

TEST_CASE("import cancel: a set flag stops encoders and importers, scopes nest") {
    const render::Image image = render::make_checker(256, 4, 0xff336699u, 0xff000000u);
    std::atomic<bool> stop{true};
    CHECK(import_cancel_flag() == nullptr);
    {
        const ImportCancelScope scope(&stop);
        CHECK(import_cancel_requested());
        for (const auto codec : {TextureCodec::BC1, TextureCodec::BC7, TextureCodec::ASTC4x4}) {
            auto enc = encode_texture(image, codec, true);
            REQUIRE_FALSE(enc.ok());
            CHECK(enc.error().code == ErrorCode::Cancelled);
        }
        {
            const ImportCancelScope inner(nullptr); // not cancellable inside
            CHECK_FALSE(import_cancel_requested());
            CHECK(encode_texture(image, TextureCodec::BC1, true).ok());
        }
        CHECK(import_cancel_flag() == &stop);
    }
    CHECK(import_cancel_flag() == nullptr);
    std::atomic<bool> go{false};
    const ImportCancelScope scope(&go);
    CHECK(encode_texture(image, TextureCodec::ASTC4x4, true).ok()); // the watcher exits cleanly
}

TEST_CASE("asset database: a cancelled import keeps the previous cooked file") {
    Project p("gamut_import_cancel_keep");
    p.texture("keep.png", 256, 0xff445566u);
    auto db = AssetDatabase::open(p.path);
    REQUIRE(db.ok());
    (void)(*db)->refresh();
    REQUIRE((*db)->records().size() == 1);
    const Uuid id = (*db)->records().front().uuid;
    REQUIRE((*db)->import(id).value());
    const auto before = fs::read_binary((*db)->cooked_path(id));
    REQUIRE(before.ok());

    json::Value settings = json::Value::object();
    settings.set("max_size", json::Value(64.0));
    settings.set("compression", json::Value("bc7"));
    REQUIRE((*db)->set_settings(id, settings).ok());
    std::atomic<bool> stop{true};
    auto cancelled = (*db)->import(id, nullptr, &stop);
    REQUIRE_FALSE(cancelled.ok());
    CHECK(cancelled.error().code == ErrorCode::Cancelled);
    CHECK(fs::read_binary((*db)->cooked_path(id)).value() == *before);
    CHECK_FALSE((*db)->is_up_to_date(id).value());
    CHECK(import_cancel_flag() == nullptr); // the scope ended with the import

    stop = false;
    CHECK((*db)->import(id, nullptr, &stop).value());
    CHECK((*db)->is_up_to_date(id).value());
}

TEST_CASE("import queue: cancelling a running import stops it and keeps the previous result") {
    Project p("gamut_import_cancel_running");
    p.noise("big.png", 2048);
    auto db = AssetDatabase::open(p.path);
    REQUIRE(db.ok());
    (void)(*db)->refresh();
    REQUIRE((*db)->records().size() == 1);
    const Uuid id = (*db)->records().front().uuid;
    json::Value settings = json::Value::object();
    settings.set("compression", json::Value("bc7+astc4x4"));
    settings.set("compression_thorough", json::Value(true)); // seconds of work: plenty of time to cancel
    REQUIRE((*db)->set_settings(id, settings).ok());

    auto q = ImportQueue::open(p.path, 1);
    REQUIRE(q.ok());
    CHECK((*q)->enqueue({{id, ""}}) == 1);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
    while ((*q)->progress().running == 0 && std::chrono::steady_clock::now() < deadline)
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    REQUIRE((*q)->progress().running == 1);
    CHECK((*q)->cancel(id));
    CHECK_FALSE((*q)->cancel(id)); // already stopping
    const auto items = (*q)->items();
    REQUIRE(items.size() == 1);
    CHECK((items[0].state == ImportState::Running ? items[0].cancel_requested : true));
    REQUIRE((*q)->wait_idle(std::chrono::seconds(30)));
    const ImportItem done = (*q)->items().front();
    INFO(done.error);
    CHECK(done.state == ImportState::Cancelled);
    CHECK(done.error.empty());
    CHECK_FALSE(done.cancel_requested);
    CHECK(done.seconds < 5.0);
    CHECK((*q)->progress().cancelled == 1);
    CHECK_FALSE(std::filesystem::exists((*db)->cooked_path(id)));

    // Retrying runs it again from the start (cheaper settings so the test stays quick).
    settings.set("compression", json::Value("none"));
    settings.set("compression_thorough", json::Value(false));
    REQUIRE((*db)->set_settings(id, settings).ok());
    CHECK((*q)->retry(id));
    REQUIRE((*q)->wait_idle());
    CHECK((*q)->items().front().state == ImportState::Imported);
    CHECK((*q)->items().front().attempts == 2);
    CHECK((*db)->is_up_to_date(id).value());

    // cancel_all reaches running imports too, and a queue destroyed mid-import stops it.
    settings.set("compression", json::Value("bc7"));
    settings.set("compression_thorough", json::Value(true));
    REQUIRE((*db)->set_settings(id, settings).ok());
    CHECK((*q)->enqueue({{id, ""}}) == 1);
    while ((*q)->progress().running == 0 && std::chrono::steady_clock::now() < deadline)
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    CHECK((*q)->cancel_all() == 1);
    REQUIRE((*q)->wait_idle(std::chrono::seconds(30)));
    CHECK((*q)->items().front().state == ImportState::Cancelled);
    CHECK_FALSE((*db)->is_up_to_date(id).value()); // the uncompressed import is still on disk
    CHECK((*q)->retry(id));
    while ((*q)->progress().running == 0 && std::chrono::steady_clock::now() < deadline)
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    const auto t0 = std::chrono::steady_clock::now();
    q->reset();
    // termination bound: reset() cancels the running import instead of waiting for it.
    CHECK(std::chrono::steady_clock::now() - t0 < std::chrono::seconds(5));
}

TEST_CASE("import queue: a deleted asset fails with a plain reason") {
    Project p("gamut_import_gone");
    p.texture("gone.png", 16, 0xffffffffu);
    auto db = AssetDatabase::open(p.path);
    REQUIRE(db.ok());
    (void)(*db)->refresh();
    const Uuid id = (*db)->find_path("textures/gone.png")->uuid;
    std::filesystem::remove(p.path / "assets" / "textures" / "gone.png");
    std::filesystem::remove(p.path / "assets" / "textures" / "gone.png.meta");
    auto q = ImportQueue::open(p.path);
    REQUIRE(q.ok());
    CHECK((*q)->enqueue({{id, "textures/gone.png"}}) == 1);
    REQUIRE((*q)->wait_idle());
    const auto items = (*q)->items();
    REQUIRE(items.size() == 1);
    CHECK(items[0].state == ImportState::Failed);
    CHECK(items[0].error == "the asset is no longer in the project");
    CHECK(std::string(import_state_name(ImportState::UpToDate)) == "up to date");
}

TEST_CASE("asset database: cached source hashes notice edits to files with old timestamps") {
    // Source hashes are cached per (path, size, mtime); files edited in the last few seconds are
    // never cached. Back-date the source so the cache is used, then change it.
    Project p("gamut_hash_cache");
    p.texture("t.png", 64, 0xff0000ffu);
    const fs::Path file = p.path / "assets" / "textures" / "t.png";
    const auto old = std::filesystem::file_time_type::clock::now() - std::chrono::hours(1);
    std::filesystem::last_write_time(file, old);
    auto db = AssetDatabase::open(p.path);
    REQUIRE(db.ok());
    (void)(*db)->refresh();
    const AssetRecord* rec = (*db)->find_path("textures/t.png");
    REQUIRE(rec != nullptr);
    const Uuid id = rec->uuid;
    REQUIRE((*db)->import(id).ok());
    CHECK((*db)->is_up_to_date(id).value());
    CHECK((*db)->is_up_to_date(id).value()); // served from the cache

    p.texture("t.png", 64, 0xff00ff00u); // new pixels
    std::filesystem::last_write_time(file, old + std::chrono::minutes(5));
    CHECK_FALSE((*db)->is_up_to_date(id).value());
    REQUIRE((*db)->import(id).ok());
    CHECK((*db)->is_up_to_date(id).value());
}

TEST_CASE("import queue: the after-import hook runs on the worker for each successful import (ADR-2610)") {
    Project p("gamut_import_queue_hook");
    for (int i = 0; i < 3; ++i) p.texture(std::format("h{}.png", i), 32, 0xff00ff00u + static_cast<std::uint32_t>(i));
    p.broken("bad.png");
    auto q = ImportQueue::open(p.path, 2);
    REQUIRE(q.ok());
    std::mutex m;
    std::vector<std::string> seen;
    bool cooked_present = true, off_main = true;
    const auto main_thread = std::this_thread::get_id();
    (*q)->set_after_import([&](const AssetRecord& r, const fs::Path& cooked) {
        std::lock_guard lock(m);
        seen.push_back(r.path);
        cooked_present = cooked_present && std::filesystem::is_regular_file(cooked);
        off_main = off_main && std::this_thread::get_id() != main_thread;
    });
    CHECK((*q)->enqueue_all() == 4);
    REQUIRE((*q)->wait_idle());
    {
        std::lock_guard lock(m);
        CHECK(seen.size() == 3); // not for the failed import
        CHECK(cooked_present);
        CHECK(off_main);
        seen.clear();
    }
    // Up-to-date assets run it too (Studio warms a whole project this way); cleared, it runs nothing.
    CHECK((*q)->enqueue_all() == 4);
    REQUIRE((*q)->wait_idle());
    {
        std::lock_guard lock(m);
        CHECK(seen.size() == 3);
        seen.clear();
    }
    (*q)->set_after_import(nullptr);
    CHECK((*q)->enqueue_all() == 4);
    REQUIRE((*q)->wait_idle());
    std::lock_guard lock(m);
    CHECK(seen.empty());
}
