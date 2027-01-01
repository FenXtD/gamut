// SPDX-License-Identifier: Apache-2.0
#include "doctest.h"
#include "gamut/core/hash.hpp"
#include "gamut/core/pack.hpp"

#include <filesystem>
#include <fstream>
#include <algorithm>
#include <ostream>
#include <string_view>

using namespace gamut;

namespace {

struct TempDir {
    fs::Path path;
    explicit TempDir(const char* name) {
        path = std::filesystem::temp_directory_path() / (std::string(name) + "_" + Uuid::generate().to_string().substr(0, 8));
        std::filesystem::create_directories(path);
    }
    ~TempDir() {
        fs::unmount_all();
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
    }
};

std::string as_text(const std::vector<std::uint8_t>& b) { return std::string(b.begin(), b.end()); }

void patch_byte(const fs::Path& p, std::uint64_t offset, std::uint8_t xor_mask) {
    std::fstream f(p, std::ios::in | std::ios::out | std::ios::binary);
    REQUIRE(f.good());
    f.seekg(static_cast<std::streamoff>(offset));
    char c = 0;
    f.read(&c, 1);
    c = static_cast<char>(c ^ static_cast<char>(xor_mask));
    f.seekp(static_cast<std::streamoff>(offset));
    f.write(&c, 1);
}

} // namespace

TEST_CASE("pack: write, open, read, list; output is reproducible") {
    TempDir dir("gamut_pack");
    pack::PackWriter w;
    REQUIRE(w.add_text("gamut.project", "{\"name\":\"x\"}").ok());
    REQUIRE(w.add_text("assets/scripts/a.luau", "return {}").ok());
    REQUIRE(w.add_text("assets\\audio\\b.wav", "RIFF").ok()); // backslashes normalized
    std::vector<std::uint8_t> big(100000);
    for (std::size_t i = 0; i < big.size(); ++i) big[i] = static_cast<std::uint8_t>(i * 31u);
    REQUIRE(w.add("big.bin", big).ok());
    REQUIRE(w.add_text("empty.txt", "").ok());
    CHECK_FALSE(w.add_text("../escape.txt", "x").ok());
    CHECK_FALSE(w.add_text("/abs.txt", "x").ok());
    CHECK(w.size() == 5);
    REQUIRE(w.write(dir.path / "a.vpak").ok());
    REQUIRE(w.write(dir.path / "b.vpak").ok());
    CHECK(fs::read_binary(dir.path / "a.vpak").value() == fs::read_binary(dir.path / "b.vpak").value());

    auto p = pack::Pack::open(dir.path / "a.vpak");
    REQUIRE(p.ok());
    CHECK((*p)->entries().size() == 5);
    CHECK((*p)->contains("assets/audio/b.wav"));
    CHECK_FALSE((*p)->contains("assets/audio"));
    CHECK(as_text((*p)->read("assets/scripts/a.luau").value()) == "return {}");
    CHECK((*p)->read("big.bin").value() == big);
    CHECK((*p)->read("empty.txt").value().empty());
    CHECK((*p)->read("missing").error().code == ErrorCode::NotFound);
    CHECK((*p)->read("big.bin", 10).error().code == ErrorCode::LimitExceeded);
    for (const auto& e : (*p)->entries()) CHECK(e.offset % 16 == 0);
    const auto under = (*p)->list("assets");
    REQUIRE(under.size() == 2);
    CHECK(under[0] == "assets/audio/b.wav");
    CHECK(under[1] == "assets/scripts/a.luau");
    CHECK((*p)->list().size() == 5);
}

TEST_CASE("pack: corruption is detected") {
    TempDir dir("gamut_pack_bad");
    pack::PackWriter w;
    REQUIRE(w.add_text("a.txt", "hello world").ok());
    REQUIRE(w.add_text("b.txt", "second").ok());
    const fs::Path good = dir.path / "good.vpak";
    REQUIRE(w.write(good).ok());
    auto open_copy = [&](const char* name, auto mutate) {
        const fs::Path p = dir.path / name;
        std::filesystem::copy_file(good, p, std::filesystem::copy_options::overwrite_existing);
        mutate(p);
        return pack::Pack::open(p);
    };
    // Payload byte flipped: the pack opens, but reading that entry fails its checksum.
    auto payload = open_copy("payload.vpak", [&](const fs::Path& p) {
        auto g = pack::Pack::open(good);
        patch_byte(p, (*g)->find("a.txt")->offset + 2, 0x20);
    });
    REQUIRE(payload.ok());
    CHECK((*payload)->read("a.txt").error().code == ErrorCode::ParseError);
    CHECK(as_text((*payload)->read("b.txt").value()) == "second");
    // Header and TOC damage is rejected on open.
    CHECK_FALSE(open_copy("magic.vpak", [](const fs::Path& p) { patch_byte(p, 0, 0xff); }).ok());
    CHECK(open_copy("version.vpak", [](const fs::Path& p) { patch_byte(p, 4, 0x07); }).error().code == ErrorCode::VersionMismatch);
    CHECK_FALSE(open_copy("toc.vpak", [](const fs::Path& p) { patch_byte(p, std::filesystem::file_size(p) - 3, 0x01); }).ok());
    CHECK_FALSE(open_copy("trunc.vpak", [](const fs::Path& p) { std::filesystem::resize_file(p, std::filesystem::file_size(p) - 8); }).ok());
    CHECK_FALSE(open_copy("tiny.vpak", [](const fs::Path& p) { std::filesystem::resize_file(p, 12); }).ok());
    CHECK(pack::Pack::open(dir.path / "missing.vpak").error().code == ErrorCode::NotFound);
}

namespace {
void put_u16(std::vector<std::uint8_t>& b, std::uint16_t v) {
    for (int i = 0; i < 2; ++i) b.push_back(static_cast<std::uint8_t>(v >> (8 * i)));
}
void put_u32(std::vector<std::uint8_t>& b, std::uint32_t v) {
    for (int i = 0; i < 4; ++i) b.push_back(static_cast<std::uint8_t>(v >> (8 * i)));
}
void put_u64(std::vector<std::uint8_t>& b, std::uint64_t v) {
    for (int i = 0; i < 8; ++i) b.push_back(static_cast<std::uint8_t>(v >> (8 * i)));
}
std::vector<std::uint8_t> compressible(std::size_t n) {
    std::vector<std::uint8_t> v;
    const std::string line = "{\"entity\": 17, \"component\": \"Transform\", \"position\": [1.0, 2.0, 3.0]},\n";
    while (v.size() < n) v.insert(v.end(), line.begin(), line.end());
    v.resize(n);
    return v;
}
std::vector<std::uint8_t> noise(std::size_t n) {
    std::vector<std::uint8_t> v(n);
    std::uint64_t x = 0x9E3779B97F4A7C15ull;
    for (auto& b : v) {
        x ^= x << 13, x ^= x >> 7, x ^= x << 17;
        b = static_cast<std::uint8_t>(x >> 24);
    }
    return v;
}
} // namespace

TEST_CASE("pack v2: compressible entries are zstd frames, incompressible ones stay raw") {
    TempDir dir("gamut_pack_zstd");
    const auto text = compressible(200000);
    const auto rnd = noise(50000);
    pack::PackWriter w;
    REQUIRE(w.add("scene.json", text).ok());
    REQUIRE(w.add("music.ogg", rnd).ok());
    REQUIRE(w.add_text("tiny.txt", "x").ok());
    pack::WriteStats st;
    REQUIRE(w.write(dir.path / "a.vpak", {}, &st).ok());
    CHECK(st.entries == 3);
    CHECK(st.compressed_entries == 1);
    CHECK(st.payload_bytes == text.size() + rnd.size() + 1);
    CHECK(st.stored_bytes < st.payload_bytes / 2);
    // Deterministic, including with parallel compression.
    REQUIRE(w.write(dir.path / "b.vpak").ok());
    CHECK(fs::read_binary(dir.path / "a.vpak").value() == fs::read_binary(dir.path / "b.vpak").value());

    auto p = pack::Pack::open(dir.path / "a.vpak");
    REQUIRE(p.ok());
    CHECK((*p)->version() == pack::kPackVersion);
    CHECK_FALSE((*p)->signer().has_value());
    const auto* scene = (*p)->find("scene.json");
    REQUIRE(scene);
    CHECK(scene->codec == pack::Codec::Zstd);
    CHECK(scene->size == text.size());
    CHECK(scene->stored_size < text.size() / 10);
    CHECK((*p)->find("music.ogg")->codec == pack::Codec::Stored);
    CHECK((*p)->find("tiny.txt")->codec == pack::Codec::Stored);
    CHECK((*p)->read("scene.json").value() == text);
    CHECK((*p)->read("music.ogg").value() == rnd);
    // max_bytes is checked against the decoded size before decompressing.
    CHECK((*p)->read("scene.json", text.size() - 1).error().code == ErrorCode::LimitExceeded);

    // Uncompressed packs are larger and still read the same.
    pack::WriteOptions raw;
    raw.compress = false;
    pack::WriteStats rst;
    REQUIRE(w.write(dir.path / "raw.vpak", raw, &rst).ok());
    CHECK(rst.compressed_entries == 0);
    CHECK(rst.stored_bytes == rst.payload_bytes);
    auto rp = pack::Pack::open(dir.path / "raw.vpak");
    REQUIRE(rp.ok());
    CHECK((*rp)->read("scene.json").value() == text);
    CHECK(std::filesystem::file_size(dir.path / "raw.vpak") > std::filesystem::file_size(dir.path / "a.vpak"));
}

TEST_CASE("pack v2: a damaged zstd frame never decodes to wrong bytes") {
    TempDir dir("gamut_pack_zstd_bad");
    pack::PackWriter w;
    REQUIRE(w.add("scene.json", compressible(100000)).ok());
    const fs::Path good = dir.path / "good.vpak";
    REQUIRE(w.write(good).ok());
    auto good_pack = pack::Pack::open(good); // keep the pack alive: find() points into it
    REQUIRE(good_pack.ok());
    const auto* e = (*good_pack)->find("scene.json");
    REQUIRE(e);
    REQUIRE(e->codec == pack::Codec::Zstd);
    for (std::uint64_t at : {std::uint64_t{0}, std::uint64_t{5}, e->stored_size / 2, e->stored_size - 1}) {
        const fs::Path p = dir.path / "bad.vpak";
        std::filesystem::copy_file(good, p, std::filesystem::copy_options::overwrite_existing);
        patch_byte(p, e->offset + at, 0x41);
        auto opened = pack::Pack::open(p);
        REQUIRE(opened.ok()); // payload damage is found on read
        CHECK((*opened)->read("scene.json").error().code == ErrorCode::ParseError);
    }
}

TEST_CASE("pack v2: Ed25519 signatures") {
    TempDir dir("gamut_pack_sig");
    auto key = pack::generate_signing_key();
    REQUIRE(key.ok());
    auto other = pack::generate_signing_key();
    REQUIRE(other.ok());
    CHECK(key->public_key() != other->public_key());

    // Key files round-trip and are not readable by others on POSIX.
    const fs::Path key_file = dir.path / "game.key";
    REQUIRE(pack::save_signing_key(*key, key_file).ok());
    auto loaded = pack::load_signing_key(key_file);
    REQUIRE(loaded.ok());
    CHECK(loaded->seed == key->seed);
#ifndef _WIN32
    const auto perms = std::filesystem::status(key_file).permissions();
    CHECK((perms & (std::filesystem::perms::group_all | std::filesystem::perms::others_all)) == std::filesystem::perms::none);
#endif
    REQUIRE(fs::write_text_atomic(dir.path / "junk.key", "not a key\n").ok());
    CHECK_FALSE(pack::load_signing_key(dir.path / "junk.key").ok());
    const auto hex = pack::to_hex(key->public_key());
    CHECK(hex.size() == 64);
    CHECK(pack::public_key_from_hex(hex).value() == key->public_key());
    CHECK_FALSE(pack::public_key_from_hex("abc").ok());

    pack::PackWriter w;
    REQUIRE(w.add_text("gamut.project", "{\"name\":\"signed\"}").ok());
    REQUIRE(w.add("scene.json", compressible(30000)).ok());
    pack::WriteOptions o;
    o.signing_key = &*key;
    const fs::Path signed_pak = dir.path / "signed.vpak";
    REQUIRE(w.write(signed_pak, o).ok());
    // Ed25519 is deterministic, so signed packs are reproducible too.
    REQUIRE(w.write(dir.path / "signed2.vpak", o).ok());
    CHECK(fs::read_binary(signed_pak).value() == fs::read_binary(dir.path / "signed2.vpak").value());
    const fs::Path unsigned_pak = dir.path / "unsigned.vpak";
    REQUIRE(w.write(unsigned_pak).ok());

    auto any = pack::Pack::open(signed_pak);
    REQUIRE(any.ok());
    REQUIRE((*any)->signer().has_value());
    CHECK(*(*any)->signer() == key->public_key());
    pack::OpenOptions trust;
    trust.trusted_keys.push_back(key->public_key());
    CHECK(pack::Pack::open(signed_pak, trust).ok());
    pack::OpenOptions trust_other;
    trust_other.trusted_keys.push_back(other->public_key());
    CHECK(pack::Pack::open(signed_pak, trust_other).error().code == ErrorCode::InvalidArgument);
    CHECK(pack::Pack::open(unsigned_pak, trust).error().code == ErrorCode::InvalidArgument);
    pack::OpenOptions must;
    must.require_signature = true;
    CHECK(pack::Pack::open(signed_pak, must).ok());
    CHECK_FALSE(pack::Pack::open(unsigned_pak, must).ok());

    // Any modified byte of a signed pack is detected: header/TOC/signature on open, payload on read.
    const auto size = std::filesystem::file_size(signed_pak);
    const auto* scene = (*any)->find("scene.json");
    REQUIRE(scene);
    int rejected_on_open = 0, rejected_on_read = 0;
    for (std::uint64_t at = 0; at < size; at += (at < 64 || at + 128 > size) ? 1 : 97) {
        // Alignment padding is never read, so it carries no meaning to protect.
        const bool padding = std::none_of((*any)->entries().begin(), (*any)->entries().end(), [&](const pack::EntryInfo& e) {
            return at >= e.offset && at < e.offset + e.stored_size;
        }) && at >= 64 && at < (*any)->entries().back().offset + (*any)->entries().back().stored_size;
        if (padding) continue;
        const fs::Path p = dir.path / "tampered.vpak";
        std::filesystem::copy_file(signed_pak, p, std::filesystem::copy_options::overwrite_existing);
        patch_byte(p, at, 0x01);
        auto opened = pack::Pack::open(p, trust);
        if (!opened) {
            ++rejected_on_open;
            continue;
        }
        bool all_ok = true;
        for (const auto& e : (*opened)->entries()) all_ok = all_ok && (*opened)->read(e.path).ok();
        CHECK_FALSE(all_ok);
        ++rejected_on_read;
    }
    CHECK(rejected_on_open > 64);
    CHECK(rejected_on_read > 0);
    // Stripping the signature (clearing the flag and cutting the block) breaks the trust check.
    {
        const fs::Path p = dir.path / "stripped.vpak";
        std::filesystem::copy_file(signed_pak, p, std::filesystem::copy_options::overwrite_existing);
        patch_byte(p, 12, 0x01); // flags bit 0
        std::filesystem::resize_file(p, size - 104);
        auto opened = pack::Pack::open(p);
        REQUIRE(opened.ok()); // a valid unsigned pack...
        CHECK_FALSE(pack::Pack::open(p, trust).ok()); // ...that a reader trusting the key refuses
    }
}

TEST_CASE("pack: version 1 archives are still read") {
    TempDir dir("gamut_pack_v1");
    // Hand-built v1 archive: 40-byte header, FNV-1a 64 checksums, stored entries.
    const std::string a = "hello v1", b = "{\"name\":\"old\"}";
    std::vector<std::uint8_t> file(40, 0);
    auto align = [&] { while (file.size() % 16) file.push_back(0); };
    align();
    const std::uint64_t off_a = file.size();
    file.insert(file.end(), a.begin(), a.end());
    align();
    const std::uint64_t off_b = file.size();
    file.insert(file.end(), b.begin(), b.end());
    std::vector<std::uint8_t> toc;
    auto entry = [&](std::string_view path, std::uint64_t off, const std::string& data) {
        put_u16(toc, static_cast<std::uint16_t>(path.size()));
        toc.insert(toc.end(), path.begin(), path.end());
        put_u64(toc, off);
        put_u64(toc, data.size());
        put_u64(toc, fnv1a64(std::string_view(data)));
        put_u32(toc, 0);
    };
    entry("a.txt", off_a, a);
    entry("gamut.project", off_b, b);
    const std::uint64_t toc_off = file.size();
    file.insert(file.end(), toc.begin(), toc.end());
    std::vector<std::uint8_t> header;
    header.insert(header.end(), {'V', 'P', 'A', 'K'});
    put_u32(header, 1);
    put_u32(header, 2);
    put_u32(header, 0);
    put_u64(header, toc_off);
    put_u64(header, toc.size());
    put_u64(header, fnv1a64(std::span<const std::uint8_t>(toc)));
    REQUIRE(header.size() == 40);
    std::copy(header.begin(), header.end(), file.begin());
    const fs::Path p = dir.path / "v1.vpak";
    REQUIRE(fs::write_atomic(p, file).ok());

    auto opened = pack::Pack::open(p);
    REQUIRE(opened.ok());
    CHECK((*opened)->version() == 1);
    CHECK(as_text((*opened)->read("a.txt").value()) == a);
    CHECK(as_text((*opened)->read("gamut.project").value()) == b);
    CHECK((*opened)->find("a.txt")->hash == fnv1a64(std::string_view(a)));
    // A v1 pack can never satisfy a signature requirement.
    pack::OpenOptions must;
    must.require_signature = true;
    CHECK_FALSE(pack::Pack::open(p, must).ok());
    // v1 payload corruption is still caught.
    patch_byte(p, off_a, 0x20);
    CHECK((*pack::Pack::open(p))->read("a.txt").error().code == ErrorCode::ParseError);
}

TEST_CASE("fs: mounted packs overlay a folder") {
    TempDir dir("gamut_mount");
    const fs::Path game = dir.path / "game";
    std::filesystem::create_directories(game / "scenes");
    REQUIRE(fs::write_text_atomic(game / "loose.txt", "loose").ok());
    REQUIRE(fs::write_text_atomic(game / "shadowed.txt", "disk").ok());
    REQUIRE(fs::write_text_atomic(game / "scenes" / "disk.vscene", "{}").ok());
    pack::PackWriter w;
    REQUIRE(w.add_text("gamut.project", "{}").ok());
    REQUIRE(w.add_text("shadowed.txt", "pack").ok());
    REQUIRE(w.add_text("scenes/main.vscene", "{\"a\":1}").ok());
    REQUIRE(w.add_text("assets/scripts/x.luau", "return {}").ok());
    REQUIRE(w.add_text("..data/v.txt", "dots").ok()); // a name, not a parent step (ADR-1395)
    REQUIRE(w.write(dir.path / "game.vpak").ok());
    auto p = pack::Pack::open(dir.path / "game.vpak");
    REQUIRE(p.ok());

    CHECK_FALSE(fs::exists(game / "gamut.project"));
    fs::mount(game, *p);
    CHECK(fs::is_mounted(game));
    CHECK(fs::is_mounted(game / "scenes" / ".."));
    CHECK(fs::exists(game / "gamut.project"));
    CHECK(fs::is_virtual(game / "gamut.project"));
    CHECK_FALSE(fs::is_virtual(game / "loose.txt"));
    CHECK(fs::exists(game / "loose.txt"));
    CHECK_FALSE(fs::exists(game / "assets")); // directories are not files
    CHECK(fs::read_text(game / "shadowed.txt").value() == "pack");
    CHECK(fs::read_text(game / "loose.txt").value() == "loose");
    CHECK(fs::read_text(game / "scenes" / "main.vscene").value() == "{\"a\":1}");
    CHECK(fs::read_text(game / "assets" / "scripts" / ".." / "scripts" / "x.luau").value() == "return {}");
    CHECK_FALSE(fs::read_text(game / "nope.txt").ok());
    CHECK(fs::is_virtual(game / "..data" / "v.txt"));
    CHECK(fs::read_text(game / "..data" / "v.txt").value() == "dots");

    const auto scenes = fs::list_files(game / "scenes");
    REQUIRE(scenes.size() == 2);
    CHECK(scenes[0] == "disk.vscene");
    CHECK(scenes[1] == "main.vscene");
    const auto all = fs::list_files(game);
    CHECK(std::find(all.begin(), all.end(), "assets/scripts/x.luau") != all.end());
    CHECK(std::find(all.begin(), all.end(), "loose.txt") != all.end());

    fs::unmount(game);
    CHECK_FALSE(fs::is_mounted(game));
    CHECK_FALSE(fs::exists(game / "gamut.project"));
    CHECK(fs::read_text(game / "shadowed.txt").value() == "disk");
}

TEST_CASE("pack layers: a patch replaces, adds and removes entries of the game pack (ADR-2451)") {
    TempDir dir("gamut_pack_layer");
    const auto make = [&](const char* name, std::vector<std::pair<std::string, std::string>> files, int level = 12) {
        pack::PackWriter w;
        for (const auto& [p, t] : files) REQUIRE(w.add_text(p, t));
        pack::WriteOptions o;
        o.level = level;
        REQUIRE(w.write(dir.path / name, o));
        auto pk = pack::Pack::open(dir.path / name);
        REQUIRE(pk.ok());
        return std::move(pk).value();
    };
    const std::string big(4000, 'x'); // compressible, so a different level changes stored bytes
    auto base = make("game.vpak", {{"gamut.project", "v1"}, {"scenes/a.vscene", "A"}, {"scenes/old.vscene", "OLD"}, {"big.bin", big}});
    auto target = make("new.vpak", {{"gamut.project", "v2"}, {"scenes/a.vscene", "A"}, {"scenes/b.vscene", "B"}, {"big.bin", big}}, 3);

    // content_id ignores the file and follows the contents.
    const std::string id = pack::content_id(*base);
    CHECK(id.size() == 64);
    CHECK(pack::content_id(*make("same.vpak", {{"gamut.project", "v1"}, {"scenes/a.vscene", "A"}, {"scenes/old.vscene", "OLD"}, {"big.bin", big}})) == id);
    CHECK(pack::content_id(*target) != id);
    auto plain = pack::read_layer(*base);
    REQUIRE(plain.ok());
    CHECK_FALSE(plain->has_value());

    auto st = pack::write_layer(*base, *target, pack::LayerKind::Patch, "1.0.1", dir.path / "patch.vpak");
    REQUIRE(st.ok());
    CHECK(st->added == 1);     // scenes/b
    CHECK(st->changed == 1);   // gamut.project; big.bin differs only in compression
    CHECK(st->removed == 1);   // scenes/old
    CHECK(st->unchanged == 2);
    auto patch = pack::Pack::open(dir.path / "patch.vpak");
    REQUIRE(patch.ok());
    CHECK((*patch)->entries().size() == 3); // two payloads and the manifest
    auto info = pack::read_layer(**patch);
    REQUIRE(info.ok());
    REQUIRE(info->has_value());
    CHECK((*info)->kind == pack::LayerKind::Patch);
    CHECK((*info)->name == "1.0.1");
    CHECK((*info)->base == id);
    CHECK((*info)->removed == std::vector<std::string>{"scenes/old.vscene"});

    // Mounted over the game pack, the patch gives the target's view of the files.
    const fs::Path game = dir.path / "game";
    fs::mount(game, base);
    CHECK(fs::exists(game / "scenes/old.vscene"));
    fs::mount_layer(game, *patch, (*info)->removed);
    CHECK(as_text(*fs::read_binary(game / "gamut.project")) == "v2");
    CHECK(as_text(*fs::read_binary(game / "scenes/a.vscene")) == "A");
    CHECK(as_text(*fs::read_binary(game / "scenes/b.vscene")) == "B");
    CHECK(fs::read_binary(game / "big.bin")->size() == big.size());
    CHECK_FALSE(fs::exists(game / "scenes/old.vscene"));
    CHECK_FALSE(fs::read_binary(game / "scenes/old.vscene").ok());
    CHECK_FALSE(fs::is_virtual(game / "scenes/old.vscene"));
    CHECK(fs::list_files(game / "scenes") == std::vector<std::string>{"a.vscene", "b.vscene"});
    CHECK(fs::list_files(game) == std::vector<std::string>{"big.bin", "gamut.project", "scenes/a.vscene", "scenes/b.vscene"});

    // A DLC layer adds; it may not touch the game's entries.
    auto with_dlc = make("dlc_src.vpak", {{"gamut.project", "v1"}, {"scenes/a.vscene", "A"}, {"scenes/old.vscene", "OLD"}, {"big.bin", big}, {"dlc/desert.vscene", "D"}});
    auto dst = pack::write_layer(*base, *with_dlc, pack::LayerKind::Dlc, "Desert", dir.path / "desert.vpak");
    REQUIRE(dst.ok());
    CHECK(dst->added == 1);
    auto dlc = pack::Pack::open(dir.path / "desert.vpak");
    REQUIRE(dlc.ok());
    auto dinfo = pack::read_layer(**dlc);
    REQUIRE(dinfo.ok());
    CHECK((*dinfo)->kind == pack::LayerKind::Dlc);
    CHECK((*dinfo)->base.empty());
    fs::mount_layer(game, *dlc);
    CHECK(as_text(*fs::read_binary(game / "dlc/desert.vscene")) == "D");
    CHECK_FALSE(fs::exists(game / "scenes/old.vscene")); // the patch's removal still holds below it
    CHECK(pack::write_layer(*base, *target, pack::LayerKind::Dlc, "bad", dir.path / "bad.vpak").error().message.find("make a patch") != std::string::npos);

    fs::unmount(game); // every layer goes
    CHECK_FALSE(fs::exists(game / "scenes/a.vscene"));
    CHECK_FALSE(fs::is_mounted(game));
}

TEST_CASE("pack layers: a patch made on top of an earlier patch holds only what changed since it (ADR-2516)") {
    TempDir dir("gamut_pack_chain");
    const auto make = [&](const char* name, std::vector<std::pair<std::string, std::string>> files) {
        pack::PackWriter w;
        for (const auto& [p, t] : files) REQUIRE(w.add_text(p, t));
        REQUIRE(w.write(dir.path / name));
        auto pk = pack::Pack::open(dir.path / name);
        REQUIRE(pk.ok());
        return std::move(pk).value();
    };
    std::string big(64 * 1024, ' '); // varied bytes that compress poorly alone, so a delta pays
    std::uint64_t x = 0x2545f4914f6cdd1dull;
    for (char& c : big) {
        x ^= x << 13, x ^= x >> 7, x ^= x << 17;
        c = static_cast<char>('a' + x % 26);
    }
    auto v1 = make("game.vpak", {{"gamut.project", "v1"}, {"a.txt", "A"}, {"old.txt", "OLD"}, {"big.bin", big}, {"gone2.txt", "G"}});
    auto v2 = make("v2.vpak", {{"gamut.project", "v2"}, {"a.txt", "A"}, {"b.txt", "B"}, {"big.bin", big}, {"gone2.txt", "G"}});
    auto v3 = make("v3.vpak", {{"gamut.project", "v3"}, {"a.txt", "A2"}, {"b.txt", "B"}, {"big.bin", big + "!"}, {"c.txt", "C"}, {"old.txt", "BACK"}});
    REQUIRE(pack::write_layer(*v1, *v2, pack::LayerKind::Patch, "1.0.1", dir.path / "p1.vpak"));
    auto p1 = pack::Pack::open(dir.path / "p1.vpak");
    REQUIRE(p1.ok());

    pack::LayerExtras chain;
    chain.after = p1->get();
    auto st = pack::write_layer(*v1, *v3, pack::LayerKind::Patch, "1.0.2", dir.path / "p2.vpak", {}, chain);
    REQUIRE_MESSAGE(st.ok(), (st.ok() ? "" : st.error().message));
    CHECK(st->changed == 3);   // gamut.project (from p1), a.txt and big.bin (from the game pack)
    CHECK(st->added == 2);     // c.txt, and old.txt, which p1 removed
    CHECK(st->removed == 1);   // gone2.txt
    CHECK(st->unchanged == 1); // b.txt: p1 already added it
    CHECK(st->write.delta_entries >= 1); // big.bin against the game pack
    auto p2 = pack::Pack::open(dir.path / "p2.vpak");
    REQUIRE(p2.ok());
    CHECK((*p2)->find("big.bin")->codec == pack::Codec::ZstdDelta);
    CHECK((*p2)->find("gamut.project")->codec != pack::Codec::ZstdDelta); // p1's bytes: stored whole
    CHECK_FALSE((*p2)->contains("b.txt"));
    auto info = pack::read_layer(**p2);
    REQUIRE(info.ok());
    REQUIRE(info->has_value());
    CHECK((*info)->base == pack::content_id(*v1));
    CHECK((*info)->parent == pack::content_id(**p1));
    CHECK((*info)->removed == std::vector<std::string>{"gone2.txt"});
    auto p1info = pack::read_layer(**p1);
    REQUIRE(p1info.ok());
    CHECK((*p1info)->parent.empty());

    // Game + p1 + p2 reads exactly as v3.
    const fs::Path game = dir.path / "game";
    fs::mount(game, v1);
    fs::mount_layer(game, *p1, (*p1info)->removed);
    (*p2)->set_delta_base(v1);
    fs::mount_layer(game, *p2, (*info)->removed);
    CHECK(fs::list_files(game) == std::vector<std::string>{"a.txt", "b.txt", "big.bin", "c.txt", "gamut.project", "old.txt"});
    for (const pack::EntryInfo& e : v3->entries()) CHECK(*fs::read_binary(game / e.path) == *v3->read(e.path));
    fs::unmount(game);

    // Only a patch of the same game pack can be the parent.
    auto dlc = make("dlc.vpak", {{"x.txt", "X"}});
    pack::LayerExtras bad;
    bad.after = dlc.get();
    CHECK(pack::write_layer(*v1, *v3, pack::LayerKind::Patch, "bad", dir.path / "bad.vpak", {}, bad).error().message.find("not a patch") != std::string::npos);
    REQUIRE(pack::write_layer(*v2, *v3, pack::LayerKind::Patch, "other", dir.path / "other.vpak"));
    auto other = pack::Pack::open(dir.path / "other.vpak");
    REQUIRE(other.ok());
    bad.after = other->get();
    CHECK(pack::write_layer(*v1, *v3, pack::LayerKind::Patch, "bad", dir.path / "bad.vpak", {}, bad).error().message.find("different game pack") != std::string::npos);
    CHECK_FALSE(pack::write_layer(*v1, *v3, pack::LayerKind::Dlc, "bad", dir.path / "bad.vpak", {}, chain).ok());
}

TEST_CASE("pack layers: a changed entry ships as a delta against the game pack (ADR-2507)") {
    TempDir dir("gamut_pack_delta");
    // 256 KiB of varied bytes that compress poorly alone, then the same file with a few edits.
    std::vector<std::uint8_t> old_bytes(256 * 1024);
    std::uint64_t x = 0x9e3779b97f4a7c15ull;
    for (auto& b : old_bytes) {
        x ^= x << 13;
        x ^= x >> 7;
        x ^= x << 17;
        b = static_cast<std::uint8_t>(x);
    }
    std::vector<std::uint8_t> new_bytes = old_bytes;
    for (std::size_t i = 1000; i < 1100; ++i) new_bytes[i] ^= 0x5a;
    new_bytes.insert(new_bytes.begin() + 100000, 512, 7);
    const auto make = [&](const char* name, const std::vector<std::uint8_t>& level_bytes, std::string_view project) {
        pack::PackWriter w;
        REQUIRE(w.add("levels/one.bin", level_bytes));
        REQUIRE(w.add_text("gamut.project", project));
        REQUIRE(w.write(dir.path / name));
        auto pk = pack::Pack::open(dir.path / name);
        REQUIRE(pk.ok());
        return std::move(pk).value();
    };
    auto base = make("game.vpak", old_bytes, "v1");
    auto target = make("new.vpak", new_bytes, "v2");
    CHECK(target->find("levels/one.bin")->codec == pack::Codec::Stored); // incompressible alone

    auto st = pack::write_layer(*base, *target, pack::LayerKind::Patch, "1.0.1", dir.path / "patch.vpak");
    REQUIRE(st.ok());
    CHECK(st->changed == 2);
    CHECK(st->write.delta_entries == 1); // the tiny gamut.project is not worth a delta
    auto patch = pack::Pack::open(dir.path / "patch.vpak");
    REQUIRE(patch.ok());
    const pack::EntryInfo* e = (*patch)->find("levels/one.bin");
    REQUIRE(e != nullptr);
    CHECK(e->codec == pack::Codec::ZstdDelta);
    CHECK(e->size == new_bytes.size());
    CHECK(e->stored_size < new_bytes.size() / 20); // the delta is a few KiB, not 256 KiB
    CHECK((*patch)->has_delta_entries());
    CHECK(pack::to_string(e->codec) == "zstd-delta");

    // Without its base a delta cannot be read; with it, it decodes to the new bytes.
    auto orphan = (*patch)->read("levels/one.bin");
    REQUIRE_FALSE(orphan.ok());
    CHECK(orphan.error().message.find("delta") != std::string::npos);
    (*patch)->set_delta_base(base);
    auto read = (*patch)->read("levels/one.bin");
    REQUIRE(read.ok());
    CHECK(*read == new_bytes);

    // Mounted over the game, the player sees the new file.
    const fs::Path game = dir.path / "game";
    fs::mount(game, base);
    fs::mount_layer(game, *patch);
    CHECK(*fs::read_binary(game / "levels/one.bin") == new_bytes);
    CHECK(as_text(*fs::read_binary(game / "gamut.project")) == "v2");
    fs::unmount(game);

    // A wrong base of the same size fails the frame checksum instead of returning wrong bytes.
    std::vector<std::uint8_t> other = old_bytes;
    other[50] ^= 1;
    (*patch)->set_delta_base(make("other.vpak", other, "v1"));
    CHECK_FALSE((*patch)->read("levels/one.bin").ok());

    // delta = false stores changed files whole, as before.
    pack::WriteOptions whole;
    whole.delta = false;
    auto st2 = pack::write_layer(*base, *target, pack::LayerKind::Patch, "1.0.1", dir.path / "whole.vpak", whole);
    REQUIRE(st2.ok());
    CHECK(st2->write.delta_entries == 0);
    auto w = pack::Pack::open(dir.path / "whole.vpak");
    REQUIRE(w.ok());
    CHECK_FALSE((*w)->has_delta_entries());
    CHECK(*(*w)->read("levels/one.bin") == new_bytes);

    // The delta patch is byte-identical when written again (reproducible layers).
    REQUIRE(pack::write_layer(*base, *target, pack::LayerKind::Patch, "1.0.1", dir.path / "again.vpak").ok());
    CHECK(*fs::read_binary(dir.path / "again.vpak") == *fs::read_binary(dir.path / "patch.vpak"));
}

TEST_CASE("pack layers: malformed layer manifests are rejected") {
    TempDir dir("gamut_pack_layer_bad");
    const auto manifest = [&](const char* text) {
        pack::PackWriter w;
        REQUIRE(w.add_text(pack::kLayerManifest, text));
        REQUIRE(w.write(dir.path / "l.vpak"));
        auto pk = pack::Pack::open(dir.path / "l.vpak");
        REQUIRE(pk.ok());
        return pack::read_layer(**pk);
    };
    CHECK_FALSE(manifest("not json").ok());
    CHECK_FALSE(manifest(R"({"kind":"mod"})").ok());
    CHECK_FALSE(manifest(R"({"kind":"patch"})").ok()); // no base
    CHECK_FALSE(manifest(R"({"kind":"patch","base":"0000000000000000000000000000000000000000000000000000000000000000","removed":["../escape"]})").ok());
    CHECK_FALSE(manifest(R"({"kind":"dlc","removed":["a"]})").ok());
    auto ok = manifest(R"({"kind":"dlc","name":"x"})");
    REQUIRE(ok.ok());
    CHECK((*ok)->kind == pack::LayerKind::Dlc);
}
