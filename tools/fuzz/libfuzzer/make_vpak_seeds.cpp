// SPDX-License-Identifier: Apache-2.0
// Writes the stored `.vpak` corpus of vpak_libfuzzer (ADR-2497) into the directory given as
// argv[1]: a stored pack, a zstd pack, a signed pack and a patch layer over the first, so the
// fuzzer starts from every branch of the reader. Every output is deterministic (fixed contents,
// a fixed signing key, Ed25519 signatures are deterministic), so rerunning it changes no file.
// Run by tools/fuzz/libfuzzer.sh --seeds.
#include "gamut/core/pack.hpp"

#include <cstdio>
#include <string>

using namespace gamut;

namespace {
bool fill(pack::PackWriter& w, int variant) {
    std::string big;
    for (int i = 0; i < 64; ++i) big += "gamut pack fuzz seed line " + std::to_string(i) + "\n";
    return w.add_text("scenes/main.json", "{\"entities\":[]}") && w.add_text("text/big.txt", big) &&
           w.add_text(variant ? "audio/b.txt" : "audio/a.txt", "x");
}
int fail(const char* what) {
    std::fprintf(stderr, "make_vpak_seeds: %s\n", what);
    return 1;
}
} // namespace

int main(int argc, char** argv) {
    if (argc != 2) return fail("usage: make_vpak_seeds <dir>");
    const fs::Path dir = argv[1];
    pack::PackWriter w;
    if (!fill(w, 0)) return fail("cannot add entries");
    pack::WriteOptions stored;
    stored.compress = false;
    if (!w.write(dir / "stored.vpak", stored)) return fail("cannot write stored.vpak");
    if (!w.write(dir / "zstd.vpak")) return fail("cannot write zstd.vpak");
    pack::SigningKey key;
    for (std::size_t i = 0; i < key.seed.size(); ++i) key.seed[i] = static_cast<std::uint8_t>(i * 7 + 1);
    pack::WriteOptions signed_opts;
    signed_opts.signing_key = &key;
    if (!w.write(dir / "signed.vpak", signed_opts)) return fail("cannot write signed.vpak");
    pack::PackWriter w2;
    if (!fill(w2, 1)) return fail("cannot add entries");
    const fs::Path target = dir / "target.tmp";
    if (!w2.write(target, stored)) return fail("cannot write the layer target");
    auto base = pack::Pack::open(dir / "stored.vpak");
    auto next = pack::Pack::open(target);
    if (!base || !next) return fail("cannot reopen the seeds");
    const bool layered = static_cast<bool>(pack::write_layer(**base, **next, pack::LayerKind::Patch, "1.0.1", dir / "patch.vpak", stored));
    std::remove(target.string().c_str());
    return layered ? 0 : fail("cannot write patch.vpak");
}
