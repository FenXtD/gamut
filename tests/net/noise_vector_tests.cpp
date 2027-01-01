// SPDX-License-Identifier: Apache-2.0
// The noise-c build Gamut ships (cmake gamut_fetch_noise_c: reference backends, portable p448,
// Gamut's random hook) reproduces the published Noise test vector for the exact protocol the
// secure transport uses, Noise_NX_25519_ChaChaPoly_BLAKE2b (cacophony vectors, ADR-0467). A wrong
// backend, a miscompiled primitive or a changed pin fails here on every platform CI builds.
#include "doctest.h"

#include <noise/protocol.h>

#include <cstdint>
#include <ostream>
#include <string>
#include <string_view>
#include <vector>

namespace {

std::vector<std::uint8_t> hex(std::string_view s) {
    std::vector<std::uint8_t> out;
    for (std::size_t i = 0; i + 1 < s.size(); i += 2) out.push_back(static_cast<std::uint8_t>(std::stoi(std::string(s.substr(i, 2)), nullptr, 16)));
    return out;
}

struct Hs {
    NoiseHandshakeState* s{nullptr};
    ~Hs() { noise_handshakestate_free(s); }
};
struct Cs {
    NoiseCipherState* s{nullptr};
    ~Cs() { noise_cipherstate_free(s); }
};

void set_private(NoiseDHState* dh, const std::vector<std::uint8_t>& key) {
    REQUIRE(dh != nullptr);
    REQUIRE(noise_dhstate_set_keypair_private(dh, key.data(), key.size()) == NOISE_ERROR_NONE);
}

} // namespace

TEST_CASE("noise: Noise_NX_25519_ChaChaPoly_BLAKE2b matches the cacophony test vector") {
    // https://github.com/haskell-cryptography/cacophony vectors/cacophony.txt (also shipped in
    // noise-c tests/vector/cacophony.txt).
    const auto prologue = hex("4a6f686e2047616c74");
    const auto init_e = hex("893e28b9dc6ca8d611ab664754b8ceb7bac5117349a4439a6b0569da977c464a");
    const auto resp_s = hex("4a3acbfdb163dec651dfa3194dece676d437029c62a408b4c5ea9114246e4893");
    const auto resp_e = hex("bbdb4cdbd309f1a1f2e1456967fe288cadd6f712d65dc7b7793d5e63da6b375b");
    struct Msg {
        const char* payload;
        const char* ciphertext;
    };
    const Msg msgs[] = {
        {"4c756477696720766f6e204d69736573", "ca35def5ae56cec33dc2036731ab14896bc4c75dbb07a61f879f8e3afa4c79444c756477696720766f6e204d69736573"},
        {"4d757272617920526f746862617264",
         "95ebc60d2b1fa672c1f46a8aa265ef51bfe38e7ccb39ec5be34069f144808843fdaf85de47075ed5e21615917ab0102033d6d1386f48638b4a85564f1241fc9724442a45c3a4593c2807c7535264cb7c9e9cb8f278497efc16ced9b2105e10b89323f13d60f847508a32c040a993a5"},
        {"462e20412e20486179656b", "bbedcc446e8aea8a083113d1b32a290ba453cbdb7f18b3cbdc9e84"},
        {"4361726c204d656e676572", "a1a6f9f34b07e415516191df57e5dbc7c7e520e59077cf2b8bcd5f"},
        {"4a65616e2d426170746973746520536179", "b570f24ec64f2f1edc98a361c1e67e8df01e0c2267a59481ad41bb4ad0cbac11de"},
        {"457567656e2042f6686d20766f6e2042617765726b", "4492601a1fde255be23a84a895cf8581ede55d853e1e9e9a98930b8119b117dc6442d86252"},
    };

    REQUIRE(noise_init() == NOISE_ERROR_NONE);
    Hs init, resp;
    REQUIRE(noise_handshakestate_new_by_name(&init.s, "Noise_NX_25519_ChaChaPoly_BLAKE2b", NOISE_ROLE_INITIATOR) == NOISE_ERROR_NONE);
    REQUIRE(noise_handshakestate_new_by_name(&resp.s, "Noise_NX_25519_ChaChaPoly_BLAKE2b", NOISE_ROLE_RESPONDER) == NOISE_ERROR_NONE);
    for (Hs* h : {&init, &resp}) REQUIRE(noise_handshakestate_set_prologue(h->s, prologue.data(), prologue.size()) == NOISE_ERROR_NONE);
    set_private(noise_handshakestate_get_fixed_ephemeral_dh(init.s), init_e);
    set_private(noise_handshakestate_get_fixed_ephemeral_dh(resp.s), resp_e);
    set_private(noise_handshakestate_get_local_keypair_dh(resp.s), resp_s);
    REQUIRE(noise_handshakestate_start(init.s) == NOISE_ERROR_NONE);
    REQUIRE(noise_handshakestate_start(resp.s) == NOISE_ERROR_NONE);

    // Handshake messages 0 (-> e) and 1 (<- e, ee, s, es), each with a payload.
    for (int i = 0; i < 2; ++i) {
        CAPTURE(i);
        NoiseHandshakeState* writer = i == 0 ? init.s : resp.s;
        NoiseHandshakeState* reader = i == 0 ? resp.s : init.s;
        REQUIRE(noise_handshakestate_get_action(writer) == NOISE_ACTION_WRITE_MESSAGE);
        const auto payload = hex(msgs[i].payload);
        std::vector<std::uint8_t> out(512);
        NoiseBuffer mbuf, pbuf;
        noise_buffer_set_output(mbuf, out.data(), out.size());
        noise_buffer_set_input(pbuf, const_cast<std::uint8_t*>(payload.data()), payload.size());
        REQUIRE(noise_handshakestate_write_message(writer, &mbuf, &pbuf) == NOISE_ERROR_NONE);
        out.resize(mbuf.size);
        CHECK(out == hex(msgs[i].ciphertext));
        std::vector<std::uint8_t> got(512);
        NoiseBuffer in, pout;
        noise_buffer_set_input(in, out.data(), out.size());
        noise_buffer_set_output(pout, got.data(), got.size());
        REQUIRE(noise_handshakestate_read_message(reader, &in, &pout) == NOISE_ERROR_NONE);
        got.resize(pout.size);
        CHECK(got == payload);
    }
    // The initiator learned the responder's static key.
    std::uint8_t rs[32];
    REQUIRE(noise_dhstate_get_public_key(noise_handshakestate_get_remote_public_key_dh(init.s), rs, 32) == NOISE_ERROR_NONE);
    std::uint8_t expect_rs[32];
    REQUIRE(noise_dhstate_get_public_key(noise_handshakestate_get_local_keypair_dh(resp.s), expect_rs, 32) == NOISE_ERROR_NONE);
    CHECK(std::vector<std::uint8_t>(rs, rs + 32) == std::vector<std::uint8_t>(expect_rs, expect_rs + 32));

    // Transport messages alternate initiator -> responder, responder -> initiator.
    REQUIRE(noise_handshakestate_get_action(init.s) == NOISE_ACTION_SPLIT);
    REQUIRE(noise_handshakestate_get_action(resp.s) == NOISE_ACTION_SPLIT);
    Cs i_send, i_recv, r_send, r_recv;
    REQUIRE(noise_handshakestate_split(init.s, &i_send.s, &i_recv.s) == NOISE_ERROR_NONE);
    REQUIRE(noise_handshakestate_split(resp.s, &r_send.s, &r_recv.s) == NOISE_ERROR_NONE);
    for (int i = 2; i < 6; ++i) {
        CAPTURE(i);
        NoiseCipherState* send = i % 2 == 0 ? i_send.s : r_send.s;
        NoiseCipherState* recv = i % 2 == 0 ? r_recv.s : i_recv.s;
        const auto payload = hex(msgs[i].payload);
        std::vector<std::uint8_t> buf(payload.size() + 16);
        std::copy(payload.begin(), payload.end(), buf.begin());
        NoiseBuffer b;
        noise_buffer_set_inout(b, buf.data(), payload.size(), buf.size());
        REQUIRE(noise_cipherstate_encrypt(send, &b) == NOISE_ERROR_NONE);
        CHECK(std::vector<std::uint8_t>(buf.begin(), buf.begin() + static_cast<std::ptrdiff_t>(b.size)) == hex(msgs[i].ciphertext));
        REQUIRE(noise_cipherstate_decrypt(recv, &b) == NOISE_ERROR_NONE);
        CHECK(std::vector<std::uint8_t>(buf.begin(), buf.begin() + static_cast<std::ptrdiff_t>(b.size)) == payload);
    }

    // A tampered transport message is refused and does not consume the nonce.
    std::vector<std::uint8_t> buf(4 + 16, 0);
    NoiseBuffer b;
    noise_buffer_set_inout(b, buf.data(), 4, buf.size());
    REQUIRE(noise_cipherstate_encrypt(i_send.s, &b) == NOISE_ERROR_NONE);
    auto forged = buf;
    forged[0] ^= 1;
    NoiseBuffer fb;
    noise_buffer_set_inout(fb, forged.data(), b.size, forged.size());
    CHECK(noise_cipherstate_decrypt(r_recv.s, &fb) == NOISE_ERROR_MAC_FAILURE);
    NoiseBuffer ok;
    noise_buffer_set_inout(ok, buf.data(), b.size, buf.size());
    CHECK(noise_cipherstate_decrypt(r_recv.s, &ok) == NOISE_ERROR_NONE);
}
