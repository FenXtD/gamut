// SPDX-License-Identifier: Apache-2.0
// MIMIC material review (ADR-0613): generates a MIMIC body, bakes its materials and renders a
// textured, normal-mapped, lit image (perspective software rasteriser, GGX specular, wrapped
// diffuse) so skin, eye and mouth materials can be judged without the editor.
//
//   mimic_look OUT.ppm [seed=N] [tone=F] [warmth=F] [freckles=F] [stubble=F] [size=2048] [yaw=DEG]
//                      [dist=M] [pitch=DEG] [tx=M] [ty=M] [w=PX] [h=PX] [ss=3] [expr=name:w,...] [maps=DIR]
//                      [hide=part,...] [lod=N] [pose=ID] [corr=1] [hair=STYLE (mimic::hair_style_names())] [hair_len=1]
//                      [groom=name:value,...] [beard=STYLE (mimic::beard_style_names())] [bgroom=name:value,...]
//                      [hair_rgb=r,g,b] [fibres=1 (ADR-0784: the scalp groom as fibres, mimic::grow_hair_fibres)]
//                      [fibre_density=1] [fibre_radius=0.04 (mm)] [hair_bm=0.28] [hair_bn=0.35] [hair_tilt=2.5 (deg)]
//                      [hair_ms=1] [hair_shadow=0.9]
//
// `maps=DIR` also writes the baked textures there as PPM. Not part of the build; compile with
//   g++ -std=c++23 -O2 -pthread -Iengine/anatomy/include -Iengine/core/include -Iengine/groom/include -I<build>/engine/core/include \
//       tools/anatomy/review/mimic_look.cpp <build>/engine/anatomy/libgamut_anatomy.a
//       <build>/engine/core/libgamut_core.a
#include "gamut/anatomy/anatomy.hpp"
#include "gamut/anatomy/mimic.hpp"
#include "fibre_render.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

using namespace gamut;
using namespace gamut::anatomy;
using math::Vec3;

namespace {

void write_ppm(const std::string& path, int w, int h, const std::vector<std::uint8_t>& rgb, int channels) {
    FILE* f = std::fopen(path.c_str(), "wb");
    if (!f) return;
    std::fprintf(f, "P6\n%d %d\n255\n", w, h);
    for (int i = 0; i < w * h; ++i) std::fwrite(&rgb[std::size_t(i * channels)], 1, 3, f);
    std::fclose(f);
}

float s2l(std::uint8_t c) {
    const float x = float(c) / 255.0f;
    return x <= 0.04045f ? x / 12.92f : std::pow((x + 0.055f) / 1.055f, 2.4f);
}

// Box-filtered mip chain of a texture (level 0 = itself), so tiling fabric maps do not alias.
std::vector<Texture> mip_chain(const Texture& t) {
    std::vector<Texture> c{t};
    while (c.back().width > 1 && c.back().height > 1) {
        const Texture& a = c.back();
        Texture b{a.name, a.width / 2, a.height / 2, {}};
        b.rgba.resize(std::size_t(b.width) * b.height * 4);
        for (std::uint32_t y = 0; y < b.height; ++y)
            for (std::uint32_t x = 0; x < b.width; ++x)
                for (int k = 0; k < 4; ++k) {
                    int sum = 0;
                    for (int q = 0; q < 4; ++q) sum += a.rgba[((std::size_t(2 * y + (q >> 1))) * a.width + 2 * x + (q & 1)) * 4 + std::size_t(k)];
                    b.rgba[(std::size_t(y) * b.width + x) * 4 + std::size_t(k)] = std::uint8_t((sum + 2) / 4);
                }
        c.push_back(std::move(b));
    }
    return c;
}

struct Tex {
    const Texture* t{nullptr};
    // Bilinear sample, returns 4 channels (raw 0..1).
    std::array<float, 4> at(float u, float v) const {
        const float x = u * float(t->width) - 0.5f, y = v * float(t->height) - 0.5f;
        const int x0 = int(std::floor(x)), y0 = int(std::floor(y));
        const float fx = x - float(x0), fy = y - float(y0);
        std::array<float, 4> r{};
        for (int k = 0; k < 4; ++k) {
            // Repeat, as glTF's default sampler (tiled material maps).
            const int tw = int(t->width), th = int(t->height);
            const int xx = (((x0 + (k & 1)) % tw) + tw) % tw, yy = (((y0 + (k >> 1)) % th) + th) % th;
            const float w = ((k & 1) ? fx : 1 - fx) * ((k >> 1) ? fy : 1 - fy);
            const std::uint8_t* p = &t->rgba[(std::size_t(yy) * t->width + std::size_t(xx)) * 4];
            for (int c = 0; c < 4; ++c) r[std::size_t(c)] += w * float(p[c]) / 255.0f;
        }
        return r;
    }
};

} // namespace

// Night-city backdrop (portrait renders, ADR-0782): towers in three depth layers with grids of
// lit windows (mostly warm, some cool, a few red beacons) against a navy sky glow, then defocused
// like a long lens at f/1.8: a separable box blur repeated three times (about Gaussian), with
// the brightest windows kept as soft discs. All from a fixed hash.
static void city_backdrop(std::vector<Vec3>& col, int W, int H) {
    const auto hsh = [](std::uint32_t x) {
        x ^= x >> 16, x *= 0x7feb352du, x ^= x >> 15, x *= 0x846ca68bu, x ^= x >> 16;
        return float(x & 0xffffffu) / float(0xffffff);
    };
    std::vector<Vec3> img(std::size_t(W) * std::size_t(H));
    for (int y = 0; y < H; ++y)
        for (int x = 0; x < W; ++x) {
            const float fy = float(y) / float(H);
            img[std::size_t(y * W + x)] = Vec3{0.006f, 0.011f, 0.026f} * (0.6f + 1.2f * fy * fy) + Vec3{0.010f, 0.012f, 0.020f} * std::exp(-std::pow((fy - 0.75f) / 0.2f, 2.0f));
        }
    std::vector<std::array<float, 4>> beacons; // x, y, radius, kind
    for (int layer = 0; layer < 3; ++layer) {
        const float scale = float(H) * (0.035f + 0.025f * float(layer)); // tower width
        const float base_dark = 0.5f + 0.25f * float(layer);
        float x0 = -hsh(std::uint32_t(layer) * 77 + 1) * scale;
        for (std::uint32_t t = 0; x0 < float(W); ++t) {
            const std::uint32_t id = std::uint32_t(layer) * 1000 + t;
            const float tw = scale * (0.6f + 0.9f * hsh(id * 5 + 1));
            const float top = float(H) * (0.05f + 0.55f * hsh(id * 5 + 2) * (1.0f - 0.3f * float(layer)) + 0.1f * float(2 - layer));
            const float lit = 0.06f + 0.4f * hsh(id * 5 + 3) * hsh(id * 5 + 8);
            const bool cool = hsh(id * 5 + 4) > 0.7f;
            const float ww = std::max(2.0f, scale * 0.07f), wh = std::max(2.0f, scale * 0.05f);
            for (int y = std::max(0, int(top)); y < H; ++y)
                for (int x = std::max(0, int(x0)); x < std::min(W, int(x0 + tw)); ++x) {
                    Vec3& c = img[std::size_t(y * W + x)];
                    c = Vec3{0.010f, 0.016f, 0.034f} * base_dark;
                    const float lx = (float(x) - x0) / (ww * 1.8f), ly = (float(y) - top) / (wh * 2.0f);
                    const int cx = int(lx), cy = int(ly);
                    if (lx - float(cx) > 0.55f || ly - float(cy) > 0.5f || cy < 1) continue;
                    const float r = hsh(id * 9176 + std::uint32_t(cx) * 131 + std::uint32_t(cy) * 7919);
                    if (r > lit) continue;
                    const float b = (0.2f + 0.8f * r / lit) * (layer == 2 ? 1.6f : 0.9f);
                    c = cool ? Vec3{0.30f, 0.45f, 0.75f} * b : Vec3{0.95f, 0.62f, 0.32f} * b;
                }
            if (hsh(id * 5 + 9) > 0.75f) beacons.push_back({x0 + tw * 0.5f, top, scale * 0.08f, 1});
            x0 += tw + scale * (0.1f + 0.8f * hsh(id * 5 + 7));
        }
    }
    // Defocus: three box passes per axis.
    const int rad = std::max(1, int(float(H) * 0.011f));
    std::vector<Vec3> tmp(img.size());
    for (int pass = 0; pass < 3; ++pass) {
        for (int y = 0; y < H; ++y) {
            Vec3 acc{0, 0, 0};
            for (int k = -rad; k <= rad; ++k) acc = acc + img[std::size_t(y * W + std::clamp(k, 0, W - 1))];
            for (int x = 0; x < W; ++x) {
                tmp[std::size_t(y * W + x)] = acc * (1.0f / float(2 * rad + 1));
                acc = acc + img[std::size_t(y * W + std::min(W - 1, x + rad + 1))] - img[std::size_t(y * W + std::max(0, x - rad))];
            }
        }
        for (int x = 0; x < W; ++x) {
            Vec3 acc{0, 0, 0};
            for (int k = -rad; k <= rad; ++k) acc = acc + tmp[std::size_t(std::clamp(k, 0, H - 1) * W + x)];
            for (int y = 0; y < H; ++y) {
                img[std::size_t(y * W + x)] = acc * (1.0f / float(2 * rad + 1));
                acc = acc + tmp[std::size_t(std::min(H - 1, y + rad + 1) * W + x)] - tmp[std::size_t(std::max(0, y - rad) * W + x)];
            }
        }
    }
    // Red aircraft beacons on some rooftops and a few bright windows as soft bokeh discs.
    for (std::size_t i = 0; i < beacons.size() + 18; ++i) {
        float cx, cy, r;
        Vec3 c;
        if (i < beacons.size()) cx = beacons[i][0], cy = beacons[i][1], r = float(H) * 0.012f, c = Vec3{1.0f, 0.22f, 0.15f} * 0.35f;
        else {
            const std::uint32_t q = std::uint32_t(i) * 3;
            cx = hsh(q + 101) * float(W), cy = (0.2f + 0.75f * hsh(q + 102)) * float(H), r = float(H) * (0.008f + 0.012f * hsh(q + 103));
            c = hsh(q + 104) > 0.3f ? Vec3{1.0f, 0.75f, 0.45f} * 0.22f : Vec3{0.6f, 0.75f, 1.0f} * 0.2f;
        }
        for (int y = std::max(0, int(cy - r - 2)); y < std::min(H, int(cy + r + 2)); ++y)
            for (int x = std::max(0, int(cx - r - 2)); x < std::min(W, int(cx + r + 2)); ++x) {
                const float d = std::hypot(float(x) - cx, float(y) - cy) / r;
                if (d < 1.0f) img[std::size_t(y * W + x)] = img[std::size_t(y * W + x)] + c * (std::clamp((1.0f - d) / 0.25f, 0.0f, 1.0f) * (0.7f + 0.3f * d));
            }
    }
    for (std::size_t i = 0; i < img.size(); ++i) col[i] = img[i];
}

int main(int argc, char** argv) {
    if (argc < 2) return std::fprintf(stderr, "usage: mimic_look OUT.ppm [key=value...]\n"), 2;
    const std::string out = argv[1];
    mimic::SkinLook look;
    mimic::BakeOptions opt;
    float roll = 0;
    float keydir[3] = {0, 0, 0}; // keydir=x,y,z overrides the rig's key direction (towards the light)
    float rim_dir[3] = {0, 0, 0}; // rim_dir=x,y,z overrides the rim direction
    float light_k[3] = {1, 1, 1}; // key_k= fill_k= rim_k=: scale each light (diagnosis)
    float fov_deg = 24.0f; // fov=DEG: vertical field of view (a long portrait lens is about 10)
    float keyrgb[3] = {-1, -1, -1}; // keyrgb=r,g,b overrides the rig's key radiance (linear)
    float sss = 1.0f;     // sss=S: skin scattering width scale (0 off; ADR-0779)
    float envspec = 1.0f; // envspec=E: studio reflections on dielectrics (0 off; ADR-0779)
    float refract_ior = 1.336f; // refract=IOR: cornea refraction into the aqueous (0 off; ADR-1509)
    float wrap_k = 1.0f;        // wrap=K: scale of the skin red wrap with the scattering blur on
    float micro_k = 1.0f;       // micro=K: micro-shadowing of direct light by the baked occlusion (0 off; ADR-1511)
    float peach = 1.0f;         // peach=K: vellus sheen on the skin (0 off; ADR-1510)
    int shadow = -1; // key-light shadow map: -1 = on for light=portrait, 0 off, 1 on
    float yaw = 0, dist = 0.55f, pitch = 0, target_dy = -0.03f, target_dx = 0, target_dz = 0, exposure = 1;
    std::string recipe_path;
    std::string bg, light_rig, exprs, maps, hide, pose_id, hair_style, preset_id, faces, faceside, brows, groom, beard_style, bgroom, ids, sliders, gbody, makeup, acc, asym, genitals;
    bool occ_mesh = false, aa_off = false;
    float hair_len = 1.0f, hair_density = 1.0f;
    bool fibres = false;
    bool brow_fibres = true; // brow_fibres=0: keep the ribbon brows under fibres=1 (ADR-1621)
    mimic::FibreOptions fibre_opt;
    review_fibre::Look fibre_look;
    std::optional<mimic::HairOptions> grown_hair; // the options the scalp hair was grown with
    std::uint32_t hair_seed = 0; // 0: seed + 1
    std::array<float, 3> hair_rgb{-1, -1, -1};
    bool corr = true, posefit = true, clay = false, nonormal = false;
    float wrinkles = -1; // wrinkles=DEPTH (ADR-0696): bake animated wrinkle maps and blend them for expr=
    std::uint64_t seed = 0;
    int W = 640, H = 800, ss = 3, lod = 0;
    // rlook=N (ADR-0632): start from mimic::random_look(N); later keys override it.
    for (int i = 2; i < argc; ++i)
        if (const std::string a = argv[i]; a.starts_with("rlook=")) {
            const mimic::Look rl = mimic::random_look(std::strtoull(a.c_str() + 6, nullptr, 10));
            look = rl.skin;
            hair_style = std::string(mimic::hair_style_names()[std::size_t(rl.hair_style)]);
            hair_len = rl.hair_length;
        }
    for (int i = 2; i < argc; ++i) {
        const std::string a = argv[i];
        const auto e = a.find('=');
        const std::string k = a.substr(0, e), v = e == std::string::npos ? "" : a.substr(e + 1);
        const float f = std::strtof(v.c_str(), nullptr);
        if (k == "seed") seed = std::strtoull(v.c_str(), nullptr, 10);
        else if (k == "rlook")
            continue;
        else if (k == "tone") look.tone = f;
        else if (k == "warmth") look.warmth = f;
        else if (k == "freckles") look.freckles = f;
        else if (k == "creases") look.creases = f;
        else if (k == "age") look.age = f;
        else if (k == "moles") look.moles = f;
        else if (k == "pores") look.pores = f; // micro relief strength (0 shows the bare geometry)
        else if (k == "stubble")
            look.stubble = f;
        else if (k == "flush") look.flush = f;
        else if (k == "sheen") look.sheen = f;
        else if (k == "fantasy") look.fantasy = f; // ADR-1927: fantasy skin amount
        else if (k == "fcol") { // fcol=R,G,B linear fantasy skin colour
            float c[3] = {0, 0, 0};
            if (std::sscanf(v.c_str(), "%f,%f,%f", &c[0], &c[1], &c[2]) == 3) look.fantasy_color = {c[0], c[1], c[2]};
        }
        else if (k == "sss") sss = f;
        else if (k == "envspec") envspec = f;
        else if (k == "refract") refract_ior = f;
        else if (k == "peach") peach = f;
        else if (k == "micro") micro_k = f;
        else if (k == "wrap") wrap_k = f;
        else if (k == "size") opt.skin_size = std::uint32_t(f);
        else if (k == "yaw") yaw = f;
        else if (k == "pitch") pitch = f;
        else if (k == "roll") roll = f; // camera roll about the view axis, degrees (ADR-0670 photo matching)
        else if (k == "dist") dist = f;
        else if (k == "keydir") std::sscanf(v.c_str(), "%f,%f,%f", &keydir[0], &keydir[1], &keydir[2]);
        else if (k == "fov") fov_deg = std::clamp(f, 2.0f, 90.0f);
        else if (k == "keyrgb") std::sscanf(v.c_str(), "%f,%f,%f", &keyrgb[0], &keyrgb[1], &keyrgb[2]);
        else if (k == "shadow") shadow = int(f); // 0 or 1: soft key-light shadows (default on for light=portrait)
        else if (k == "exposure")
            exposure = f;
        else if (k == "expr") exprs = v;
        else if (k == "wrinkles") wrinkles = f;
        else if (k == "maps") maps = v;
        else if (k == "skin_aa") aa_off = f == 0; // ADR-1631 normal filtering off for comparison
        else if (k == "occ_mesh") occ_mesh = f != 0; // keep the stepped eye-occlusion shells (ADR-1630)
        else if (k == "hide") hide = "," + v + ","; // part-name prefixes to skip, comma separated
        else if (k == "w") W = int(f);
        else if (k == "h") H = int(f);
        else if (k == "ss") ss = std::max(1, int(f));
        else if (k == "lod") lod = std::max(0, int(f)); // draw baked LOD N (ADR-0620); 0 = full detail
        else if (k == "hair") hair_style = v; // ADR-0622 scalp hair cards
        else if (k == "fibres") fibres = f != 0.0f; // ADR-0784
        else if (k == "brow_fibres") brow_fibres = f != 0.0f;
        else if (k == "fibre_density") fibre_opt.density = f;
        else if (k == "fibre_radius") fibre_opt.radius_mm = f;
        else if (k == "hair_bm") fibre_look.beta_m = f;
        else if (k == "hair_bn") fibre_look.beta_n = f;
        else if (k == "hair_tilt") fibre_look.alpha_deg = f;
        else if (k == "hair_ms") fibre_look.ms = f;
        else if (k == "hair_shadow") fibre_look.shadow_k = f;
        else if (k == "hair_wide") fibre_look.wide = f != 0.0f;
        else if (k == "hair_ellipse") fibre_look.ellipse = f;
        else if (k == "key_k") light_k[0] = f;
        else if (k == "fill_k") light_k[1] = f;
        else if (k == "rim_k") light_k[2] = f;
        else if (k == "rim_dir") std::sscanf(v.c_str(), "%f,%f,%f", &rim_dir[0], &rim_dir[1], &rim_dir[2]);
        else if (k == "hair_ms") fibre_look.ms = f;
        else if (k == "fibre_wander") fibre_opt.wander = f;
        else if (k == "fibre_fly") fibre_opt.flyaways = f;
        else if (k == "hair_len") hair_len = f;
        else if (k == "hair_density") hair_density = f; // cards per area (HairOptions::density)
        else if (k == "hair_seed") hair_seed = std::uint32_t(f);
        else if (k == "groom") groom = v; // name:value,... (mimic::hair_controls(), ADR-0638)
        else if (k == "beard") beard_style = v; // facial hair (ADR-0638)
        else if (k == "bgroom") bgroom = v;     // name:value,... (mimic::beard_controls())
        else if (k == "hair_rgb") std::sscanf(v.c_str(), "%f,%f,%f", &hair_rgb[0], &hair_rgb[1], &hair_rgb[2]);
        else if (k == "pose") pose_id = v; // anatomy::poses() id, skinned on the CPU
        else if (k == "posefit") posefit = f != 0.0f; // fit hanging arms to the body (ADR-0649)
        else if (k == "corr") corr = f != 0.0f; // apply MIMIC pose correctives (ADR-0621) when posed
        else if (k == "nonormal") nonormal = f != 0.0f; // skip the normal maps: judge the mesh alone
        else if (k == "clay") clay = f != 0.0f; // neutral grey skin, no colour maps: judge the shape alone
        else if (k == "ty") target_dy = f;
        else if (k == "tx") target_dx = f;
        else if (k == "tz") target_dz = f;
        else if (k == "face")
            faces = v; // name:value,... (mimic::face_shapes(), ADR-0629)
        else if (k == "faceside")
            faceside = v; // name:value,... per-side face shapes (Params::face_side, ADR-0723)
        else if (k == "genitals")
            genitals = v; // name:value,... (mimic::genital_controls(), ADR-0790)
        else if (k == "brows")
            brows = v; // name:value,... (mimic::brow_controls(), ADR-0630)
        else if (k == "id")
            ids = v; // index:value,... raw identity coefficients (mimic::identity_names())
        else if (k == "slider")
            sliders = v; // name:value,... (mimic::sliders())
        else if (k == "preset")
            preset_id = v; // mimic::presets() id (ignored when seed is set)
        else if (k == "recipe") recipe_path = v; // a full .gbody (design and look lines), generated as is
        else if (k == "bg") bg = v;       // "city": night-city bokeh backdrop
        else if (k == "light") light_rig = v; // "portrait": soft key, cool and warm rims; "back": raking key from behind; "cinematic": low-key short light (ADR-1924)
        else if (k == "acc") acc = v; // accessories (ADR-0673): name[:v1,v2..];... e.g. glasses;choker;glasses.wire_mm:1
        else if (k == "makeup") makeup = v; // name:value,... (mimic::makeup_controls(), ADR-0671)
        else if (k == "iris") std::sscanf(v.c_str(), "%f,%f,%f", &look.iris_color[0], &look.iris_color[1], &look.iris_color[2]);
        else if (k == "lip_rgb") std::sscanf(v.c_str(), "%f,%f,%f", &look.makeup.lip_color[0], &look.makeup.lip_color[1], &look.makeup.lip_color[2]);
        else if (k == "shadow_rgb") std::sscanf(v.c_str(), "%f,%f,%f", &look.makeup.shadow_color[0], &look.makeup.shadow_color[1], &look.makeup.shadow_color[2]);
        else if (k == "blush_rgb") std::sscanf(v.c_str(), "%f,%f,%f", &look.makeup.blush_color[0], &look.makeup.blush_color[1], &look.makeup.blush_color[2]);
        else if (k == "asym")
            asym = v; // natural asymmetry (ADR-0648): STRENGTH or STRENGTH,SEED
        else if (k == "gbody")
            gbody = v; // a MIMIC .gbody design (ADR-0670 photo fits write one); look lines are ignored
        else return std::fprintf(stderr, "unknown option %s\n", k.c_str()), 2;
    }
    mimic::Design d = seed ? mimic::random(seed) : mimic::Design{};
    if (!seed && !preset_id.empty()) {
        const mimic::Preset* pr = mimic::find_preset(preset_id);
        if (!pr) return std::fprintf(stderr, "unknown preset %s\n", preset_id.c_str()), 2;
        d = pr->design;
    }
    if (!gbody.empty()) {
        FILE* gf = std::fopen(gbody.c_str(), "rb");
        if (!gf) return std::fprintf(stderr, "cannot open %s\n", gbody.c_str()), 2;
        std::string text;
        char buf[4096];
        for (std::size_t got; (got = std::fread(buf, 1, sizeof buf, gf)) > 0;) text.append(buf, got);
        std::fclose(gf);
        d = mimic::parse_text(text).design;
    }
    if (!asym.empty()) {
        d.raw.asymmetry = std::strtof(asym.c_str(), nullptr);
        if (const auto c = asym.find(','); c != std::string::npos)
            d.raw.asymmetry_seed = std::uint32_t(std::strtoul(asym.c_str() + c + 1, nullptr, 10));
    }
    for (std::size_t at = 0; at < ids.size();) {
        const std::size_t comma = std::min(ids.find(',', at), ids.size());
        const std::string kv = ids.substr(at, comma - at);
        const auto c = kv.find(':');
        const long ii = std::strtol(kv.c_str(), nullptr, 10);
        if (c == std::string::npos || ii < 0 || ii >= long(mimic::kIdentityCount)) return std::fprintf(stderr, "bad identity %s\n", kv.c_str()), 2;
        d.raw.identity[std::size_t(ii)] = std::strtof(kv.c_str() + c + 1, nullptr);
        at = comma + 1;
    }
    for (std::size_t at = 0; at < sliders.size();) {
        const std::size_t comma = std::min(sliders.find(',', at), sliders.size());
        const std::string kv = sliders.substr(at, comma - at);
        const auto c = kv.find(':');
        const int si = mimic::slider_index(kv.substr(0, c));
        if (si < 0 || c == std::string::npos) return std::fprintf(stderr, "bad slider %s\n", kv.c_str()), 2;
        d.sliders.value[std::size_t(si)] = std::strtof(kv.c_str() + c + 1, nullptr);
        at = comma + 1;
    }
    for (std::size_t at = 0; at < faces.size();) {
        const std::size_t comma = std::min(faces.find(',', at), faces.size());
        const std::string kv = faces.substr(at, comma - at);
        const auto c = kv.find(':');
        const int fi = mimic::face_shape_index(kv.substr(0, c));
        if (fi < 0) return std::fprintf(stderr, "unknown face shape %s\n", kv.c_str()), 2;
        d.raw.face[std::size_t(fi)] = c == std::string::npos ? 1.0f : std::strtof(kv.c_str() + c + 1, nullptr);
        at = comma + 1;
    }
    for (std::size_t at = 0; at < faceside.size();) {
        const std::size_t comma = std::min(faceside.find(',', at), faceside.size());
        const std::string kv = faceside.substr(at, comma - at);
        const auto c = kv.find(':');
        const int fi = mimic::face_shape_index(kv.substr(0, c));
        if (fi < 0 || c == std::string::npos) return std::fprintf(stderr, "bad face side %s\n", kv.c_str()), 2;
        d.raw.face_side[std::size_t(fi)] = std::strtof(kv.c_str() + c + 1, nullptr);
        at = comma + 1;
    }
    for (std::size_t at = 0; at < brows.size();) {
        const std::size_t comma = std::min(brows.find(',', at), brows.size());
        const std::string kv = brows.substr(at, comma - at);
        const auto c = kv.find(':');
        const int bi = mimic::brow_control_index(kv.substr(0, c));
        if (bi < 0 || c == std::string::npos) return std::fprintf(stderr, "bad brow control %s\n", kv.c_str()), 2;
        d.raw.brows.*mimic::brow_controls()[std::size_t(bi)].field = std::strtof(kv.c_str() + c + 1, nullptr);
        at = comma + 1;
    }
    for (std::size_t at = 0; at < genitals.size();) {
        const std::size_t comma = std::min(genitals.find(',', at), genitals.size());
        const std::string kv = genitals.substr(at, comma - at);
        const auto c = kv.find(':');
        const int gi = mimic::genital_control_index(kv.substr(0, c));
        if (gi < 0 || c == std::string::npos) return std::fprintf(stderr, "bad genital control %s\n", kv.c_str()), 2;
        d.raw.genitals.*mimic::genital_controls()[std::size_t(gi)].field = std::strtof(kv.c_str() + c + 1, nullptr);
        at = comma + 1;
    }
    for (std::size_t at = 0; at < makeup.size();) {
        const std::size_t comma = std::min(makeup.find(',', at), makeup.size());
        const std::string kv = makeup.substr(at, comma - at);
        const auto c = kv.find(':');
        const auto mc = mimic::makeup_controls();
        const auto it = std::find_if(mc.begin(), mc.end(), [&](const mimic::MakeupControlInfo& m) { return m.name == kv.substr(0, c); });
        if (it == mc.end() || c == std::string::npos) return std::fprintf(stderr, "bad makeup %s\n", kv.c_str()), 2;
        look.makeup.*it->field = std::strtof(kv.c_str() + c + 1, nullptr);
        at = comma + 1;
    }
    Body body;
    PoseEdit recipe_pose;
    if (!recipe_path.empty()) {
        // A full .gbody (design and look lines: hair, makeup, accessories), as mimic::generate makes it.
        const auto t0r = std::chrono::steady_clock::now();
        FILE* rf = std::fopen(recipe_path.c_str(), "rb");
        if (!rf) return std::fprintf(stderr, "cannot read %s\n", recipe_path.c_str()), 2;
        std::string text;
        char buf[4096];
        for (std::size_t n; (n = std::fread(buf, 1, sizeof buf, rf)) > 0;) text.append(buf, n);
        std::fclose(rf);
        mimic::LookResult rl = mimic::parse_look(text);
        rl.look.texture_size = opt.skin_size;
        look = rl.look.skin;
        body = mimic::generate(mimic::parse_text(text).design, rl.look, true);
        if (rl.look.hair_style != mimic::HairStyle::None) {
            grown_hair = mimic::look_hair_options(body, rl.look);
            fibre_look.tip_light = 0.5f * std::max(0.0f, rl.look.hair.tips);
        }
        recipe_pose = rl.look.pose; // ADR-0772: shown in the recipe's pose unless pose= says otherwise
        std::fprintf(stderr, "recipe %s %.0f ms, %zu vertices, %zu triangles\n", recipe_path.c_str(),
                     std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0r).count(), body.positions.size(), body.indices.size() / 3);
    } else {
    body = mimic::generate(d.resolve());
    (void)mimic::apply_mascara(body, look.makeup.mascara);
    if (hair_rgb[0] >= 0) look.hair_color = hair_rgb;
    if (!hair_style.empty() && hair_style != "none") {
        mimic::HairOptions ho;
        const auto names = mimic::hair_style_names();
        const auto it = std::find(names.begin(), names.end(), hair_style);
        if (it == names.end()) return std::fprintf(stderr, "unknown hair style %s\n", hair_style.c_str()), 2;
        ho.style = mimic::HairStyle(it - names.begin());
        ho.length_scale = hair_len;
        ho.density = hair_density;
        ho.color = look.hair_color;
        ho.seed = hair_seed ? hair_seed : std::uint32_t(seed + 1);
        for (std::size_t at = 0; at < groom.size();) {
            const std::size_t comma = std::min(groom.find(',', at), groom.size());
            const std::string kv = groom.substr(at, comma - at);
            const std::size_t colon = kv.find(':');
            const int gi = colon == std::string::npos ? -1 : mimic::hair_control_index(kv.substr(0, colon));
            if (gi < 0) return std::fprintf(stderr, "unknown groom control %s\n", kv.c_str()), 2;
            ho.shape.*mimic::hair_controls()[std::size_t(gi)].field = std::strtof(kv.c_str() + colon + 1, nullptr);
            at = comma + 1;
        }
        const auto h0 = std::chrono::steady_clock::now();
        if (!mimic::add_hair(body, ho)) return std::fprintf(stderr, "add_hair failed\n"), 1;
        grown_hair = ho;
        fibre_look.tip_light = 0.5f * std::max(0.0f, ho.shape.tips);
        std::fprintf(stderr, "hair %.0f ms, %u triangles\n", std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - h0).count(),
                     body.parts.back().index_count / 3);
    }
    if (!beard_style.empty() && beard_style != "none") {
        mimic::BeardOptions bo;
        const auto names = mimic::beard_style_names();
        const auto it = std::find(names.begin(), names.end(), beard_style);
        if (it == names.end()) return std::fprintf(stderr, "unknown beard style %s\n", beard_style.c_str()), 2;
        bo.style = mimic::BeardStyle(it - names.begin());
        bo.color = look.hair_color;
        bo.seed = std::uint32_t(seed + 3);
        for (std::size_t at = 0; at < bgroom.size();) {
            const std::size_t comma = std::min(bgroom.find(',', at), bgroom.size());
            const std::string kv = bgroom.substr(at, comma - at);
            const std::size_t colon = kv.find(':');
            const int gi = colon == std::string::npos ? -1 : mimic::beard_control_index(kv.substr(0, colon));
            if (gi < 0) return std::fprintf(stderr, "unknown beard control %s\n", kv.c_str()), 2;
            bo.shape.*mimic::beard_controls()[std::size_t(gi)].field = std::strtof(kv.c_str() + colon + 1, nullptr);
            at = comma + 1;
        }
        const auto b0 = std::chrono::steady_clock::now();
        if (!mimic::add_beard(body, bo)) return std::fprintf(stderr, "add_beard failed\n"), 1;
        std::fprintf(stderr, "beard %.0f ms, %u triangles\n", std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - b0).count(),
                     body.parts.back().index_count / 3);
    }
    if (!acc.empty()) { // ADR-0673
        mimic::Accessories ac;
        for (std::size_t at = 0; at < acc.size();) {
            const std::size_t semi = std::min(acc.find(';', at), acc.size());
            const std::string item = acc.substr(at, semi - at);
            const std::size_t colon = item.find(':');
            std::vector<float> vals;
            if (colon == std::string::npos) vals.push_back(1.0f);
            else
                for (std::size_t q = colon + 1; q <= item.size();) {
                    const std::size_t cm = std::min(item.find(',', q), item.size());
                    vals.push_back(std::strtof(item.substr(q, cm - q).c_str(), nullptr));
                    q = cm + 1;
                }
            if (!mimic::set_accessory(ac, item.substr(0, colon), vals)) return std::fprintf(stderr, "bad accessory %s\n", item.c_str()), 2;
            at = semi + 1;
        }
        if (!mimic::add_accessories(body, ac)) std::fprintf(stderr, "no accessory added\n");
    }
    } // recipe_path.empty()
    // Wrinkle maps (ADR-0696) are baked on the neutral body, before the expression moves it.
    std::optional<Body> neutral;
    if (wrinkles >= 0) {
        neutral = body;
        if (recipe_path.empty() && !mimic::bake_materials(*neutral, look, opt)) return std::fprintf(stderr, "bake failed\n"), 1;
        const auto w0 = std::chrono::steady_clock::now();
        mimic::WrinkleOptions wo;
        wo.depth = wrinkles;
        if (!mimic::bake_wrinkles(*neutral, wo)) return std::fprintf(stderr, "bake_wrinkles failed\n"), 1;
        std::fprintf(stderr, "wrinkles %.0f ms\n", std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - w0).count());
    }
    std::vector<float> expr_weights(expression_names().size(), 0.0f);
    // Expressions after hair and beard: the beard has rows of its own (it rides the jaw).
    if (!exprs.empty()) {
        const std::vector<Expression> ex = expressions(body);
        std::size_t at = 0;
        while (at < exprs.size()) {
            const std::size_t comma = std::min(exprs.find(',', at), exprs.size());
            const std::string kv = exprs.substr(at, comma - at);
            const auto c = kv.find(':');
            const float w = c == std::string::npos ? 1.0f : std::strtof(kv.c_str() + c + 1, nullptr);
            for (std::size_t q = 0; q < expression_names().size(); ++q)
                if (expression_names()[q] == kv.substr(0, c)) expr_weights[q] += w;
            for (const Expression& x : ex)
                if (x.name == kv.substr(0, c))
                    for (std::size_t i = 0; i < x.indices.size(); ++i) {
                        body.positions[x.indices[i]] = body.positions[x.indices[i]] + x.position_deltas[i] * w;
                        body.normals[x.indices[i]] = math::normalize(body.normals[x.indices[i]] + x.normal_deltas[i] * w);
                    }
            at = comma + 1;
        }
    }
    const auto t0 = std::chrono::steady_clock::now();
    if (neutral) { // the neutral body's maps, with the expression's wrinkles blended in
        body.textures = neutral->textures;
        body.wrinkles = neutral->wrinkles;
        for (std::size_t k = 0; k < body.parts.size() && k < neutral->parts.size(); ++k) body.parts[k] = neutral->parts[k];
        const auto rw = mimic::wrinkle_weights(expr_weights);
        for (std::size_t r = 0; r < rw.size(); ++r)
            if (rw[r] > 0) std::fprintf(stderr, "  wrinkle %s %.2f\n", std::string(mimic::wrinkle_regions()[r].name).c_str(), rw[r]);
        Texture n, c;
        if (!mimic::compose_wrinkles(body, rw, n, &c)) return std::fprintf(stderr, "compose_wrinkles failed\n"), 1;
        body.textures[std::size_t(body.parts[0].normal_texture)] = std::move(n);
        body.textures[std::size_t(body.parts[0].base_color_texture)] = std::move(c);
    } else if (recipe_path.empty() && !mimic::bake_materials(body, look, opt)) return std::fprintf(stderr, "bake failed\n"), 1;
    const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    std::fprintf(stderr, "bake %.0f ms (%u px)\n", ms, opt.skin_size);
    if (lod > 0) { // swap in the level's index ranges; vertices, normals and UVs are shared
        mimic::build_lods(body);
        const BodyLod& l = body.lods[std::min<std::size_t>(std::size_t(lod), body.lods.size()) - 1];
        for (std::size_t k = 0; k < body.parts.size(); ++k) {
            body.parts[k].first_index = l.parts[k][0];
            body.parts[k].index_count = l.parts[k][1];
        }
        body.indices = l.indices;
        std::fprintf(stderr, "LOD%d: %zu triangles, max error %.2f mm, face %.2f mm, coverage %.3f\n", lod,
                     l.indices.size() / 3, l.max_error * 1e3, l.face_error * 1e3, l.screen_coverage);
    }
    // ADR-0784: the scalp groom as fibres, grown from the same locks as the cards (which are hidden).
    mimic::HairFibres hair_fib;
    std::vector<float> scalp_tint;
    Vec3 scalp_rgb{};
    std::vector<Vec3> fib_pos;
    if (fibres && grown_hair) {
        const auto f0 = std::chrono::steady_clock::now();
        if (!mimic::grow_hair_fibres(body, *grown_hair, hair_fib, fibre_opt)) return std::fprintf(stderr, "grow_hair_fibres failed\n"), 1;
        std::fprintf(stderr, "fibres %zu, %zu points, %.0f ms\n", hair_fib.fibres(), hair_fib.points.size(),
                     std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - f0).count());
        fib_pos = hair_fib.points;
        // Under fibres, the scalp is painted with the root colour as productions do (a bare
        // scalp shows through partings and the crown as bright skin).
        scalp_tint = mimic::scalp_mask(body);
        scalp_rgb = Vec3{grown_hair->color[0], grown_hair->color[1], grown_hair->color[2]};
        hide += hide.empty() ? ",hair_scalp,hair_strands," : "hair_scalp,hair_strands,";
    } else if (fibres) std::fprintf(stderr, "fibres=1 needs scalp hair (hair= or a recipe with hair.style)\n");
    if (pose_id == "none") pose_id.clear(), recipe_pose = {};
    if (!pose_id.empty() || !recipe_pose.empty()) {
        float miss = 0;
        const std::optional<Pose> P = !recipe_pose.empty() && pose_id.empty() ? pose(body, recipe_pose, &miss)
                                      : posefit                            ? pose(body, pose_id)
                                                                           : pose(body.joints, pose_id);
        if (miss > 0.002f) std::fprintf(stderr, "pose: a reach misses its target by %.1f mm\n", miss * 1e3);
        if (!P) return std::fprintf(stderr, "unknown pose %s\n", pose_id.c_str()), 2;
        std::vector<Vec3> pos, nrm;
        if (corr) mimic::skin_corrected(body, *P, pos, nrm);
        else skin(body, *P, pos, nrm);
        body.positions = std::move(pos);
        body.normals = std::move(nrm);
        if (!hair_fib.points.empty()) { // fibres follow Head, Neck and Chest as the cards do
            Body hb;
            hb.joints = body.joints;
            hb.positions = hair_fib.points;
            hb.normals.assign(hair_fib.points.size(), Vec3{0, 1, 0});
            hb.skin_joints = hair_fib.skin_joints;
            hb.skin_weights = hair_fib.skin_weights;
            std::vector<Vec3> hn;
            skin(hb, *P, fib_pos, hn);
        }
    }
    // ADR-1621: with fibres on, the brows are drawn as fibres too (the same Chiang BSDF, deep
    // shadows and root shading as the scalp), not as flat-shaded ribbons. Each brow hair is a
    // ribbon of kSeg + 1 vertex pairs (mimic_brows.cpp); its centre line and half-width become a
    // fibre, posed and expressed with the mesh.
    if (fibres && brow_fibres) {
        for (const BodyPart& bp : body.parts) {
            const bool lashes = bp.name == "eye_lashes";
            if ((bp.name != "eye_brows" && !lashes) || bp.index_count == 0) continue;
            std::uint32_t v0 = ~0u, v1 = 0;
            for (std::uint32_t i = 0; i < bp.index_count; ++i) {
                const std::uint32_t v = body.indices[bp.first_index + i];
                v0 = std::min(v0, v), v1 = std::max(v1, v);
            }
            // Brows: 4 vertex pairs per hair (mimic_brows.cpp); lashes: 5 (mimic_lashes.cpp).
            const std::uint32_t kPairs = lashes ? 5 : 4, kVerts = 2 * kPairs;
            if (hair_fib.first.empty()) hair_fib.first.push_back(0);
            const Vec3 bc{bp.base_color[0], bp.base_color[1], bp.base_color[2]};
            std::size_t added = 0;
            for (std::uint32_t h = v0; h + kVerts - 1 <= v1; h += kVerts) {
                for (std::uint32_t k = 0; k < kPairs; ++k) {
                    const Vec3 a = body.positions[h + 2 * k], b = body.positions[h + 2 * k + 1];
                    const Vec3 m = (a + b) * 0.5f;
                    hair_fib.points.push_back(m);
                    fib_pos.push_back(m);
                    // Ribbons are drawn wider than the hair to read at a distance; a fibre needs
                    // the true radius (35-50 um at the root), tapering to the tip.
                    // Lashes are thicker (60-120 um across at the root) and taper to a point.
                    const float r = lashes ? std::clamp(0.5f * math::length(a - b), 0.00004f, 0.00007f) * (1.0f - 0.75f * float(k) / float(kPairs - 1))
                                           : std::clamp(0.5f * math::length(a - b), 0.00002f, 0.000045f) * (1.0f - 0.6f * float(k) / float(kPairs - 1));
                    hair_fib.radius.push_back(r);
                    hair_fib.skin_joints.push_back({});
                    hair_fib.skin_weights.push_back({});
                }
                hair_fib.first.push_back(std::uint32_t(hair_fib.points.size()));
                // Per-hair tone variation (a few hairs lighter, a few darker), as in real brows.
                const std::uint32_t hs = (h * 2654435761u) >> 8;
                // Lashes are near-black at the root whatever the hair colour (and often have mascara).
                const float var = (lashes ? 0.45f : 1.0f) * (0.8f + 0.45f * float(hs & 0xffff) / 65535.0f);
                hair_fib.color.push_back({std::clamp(bc.x * var, 0.004f, 0.9f), std::clamp(bc.y * var, 0.004f, 0.9f), std::clamp(bc.z * var, 0.004f, 0.9f)});
                hair_fib.layer.push_back(0);
                ++added;
            }
            std::fprintf(stderr, "%s fibres %zu\n", bp.name.c_str(), added);
        }
        hide += hide.empty() ? ",eye_brows,eye_lashes," : "eye_brows,eye_lashes,";
    }
    // ADR-1630: the screen-space eye occlusion (ADR-1620) replaces the three stepped shells, whose
    // outer step read as a grey glass band across the iris in close-ups.
    if (!occ_mesh) hide += hide.empty() ? ",eye_occlusion," : "eye_occlusion,";
    if (!maps.empty())
        for (const Texture& t : body.textures) write_ppm(maps + "/" + t.name + ".ppm", int(t.width), int(t.height), t.rgba, 4);

    // Camera: orbit the face centre (between the eyes, a little lower).
    Vec3 eyes{};
    int ne = 0;
    for (const BodyPart& p : body.parts)
        if (p.name == "eye_sclera")
            for (std::uint32_t i = 0; i < p.index_count; ++i) eyes = eyes + body.positions[body.indices[p.first_index + i]], ++ne;
    const Vec3 target = eyes / float(std::max(ne, 1)) + Vec3{target_dx, target_dy, target_dz};
    const int OW = W, OH = H;
    W *= ss, H *= ss;
    const float ya = yaw * 3.14159265f / 180.0f, pa = pitch * 3.14159265f / 180.0f;
    const Vec3 fwd = math::normalize(Vec3{-std::sin(ya) * std::cos(pa), -std::sin(pa), -std::cos(ya) * std::cos(pa)});
    const Vec3 eye = target - fwd * dist;
    const Vec3 right0 = math::normalize(math::cross(fwd, Vec3{0, 1, 0})), up0 = math::cross(right0, fwd);
    const float ra = roll * 3.14159265f / 180.0f;
    const Vec3 right = right0 * std::cos(ra) + up0 * std::sin(ra), up = up0 * std::cos(ra) - right0 * std::sin(ra);
    const float focal = 1.0f / std::tan(0.5f * fov_deg * 3.14159265f / 180.0f); // vertical fov (default 24 degrees)
    std::vector<float> depth(std::size_t(W * H), 1e9f);
    std::vector<Vec3> col(std::size_t(W * H), Vec3{0.08f, 0.085f, 0.09f});
    for (int y = 0; y < H; ++y)
        for (int x = 0; x < W; ++x) col[std::size_t(y * W + x)] = Vec3{0.10f, 0.105f, 0.11f} * (1.0f - 0.5f * float(y) / float(H));
    if (bg == "city") city_backdrop(col, W, H);
    if (bg == "black" || (bg.empty() && light_rig == "cinematic")) // ADR-1924: a near-black stage
        for (int y = 0; y < H; ++y)
            for (int x = 0; x < W; ++x) col[std::size_t(y * W + x)] = Vec3{0.006f, 0.007f, 0.008f};
    // Skin subsurface scattering (ADR-0779): skin pixels keep their diffuse light apart, divided by
    // the square root of the albedo, blurred after the raster with the measured six-Gaussian skin
    // profile (d'Eon & Luebke 2007) as a separable, depth-aware screen-space filter (Jimenez 2015),
    // then multiplied back by the square root of the albedo: half pre-, half post-scatter texturing.
    std::vector<Vec3> sss_irr, sss_alb;
    std::vector<float> sss_z;
    std::vector<std::uint8_t> sss_mask;
    if (sss > 0) sss_irr.assign(std::size_t(W * H), Vec3{}), sss_alb = sss_irr, sss_z.assign(std::size_t(W * H), 0), sss_mask.assign(std::size_t(W * H), 0);
    Vec3 key = math::normalize(Vec3{0.55f, 0.55f, 0.65f}), fill = math::normalize(Vec3{-0.7f, 0.1f, 0.5f}),
         rim = math::normalize(Vec3{-0.3f, 0.4f, -0.9f});
    Vec3 key_rad{2.6f, 2.5f, 2.35f}, fill_rad{0.55f, 0.6f, 0.7f}, rim_rad{0.9f, 0.9f, 1.0f};
    float ambient = 0.12f;
    if (light_rig == "portrait") { // night portrait: soft warm-neutral key from camera left-above, cool rims behind
        key = math::normalize(Vec3{-0.25f, 0.6f, 0.76f}), key_rad = Vec3{1.75f, 1.62f, 1.5f}; // high and near the camera, as in the Nova photo
        fill = math::normalize(Vec3{0.7f, 0.0f, 0.6f}), fill_rad = Vec3{0.30f, 0.36f, 0.50f};
        // ADR-1619: the rim sits further behind (was 0.75, 0.35, -0.6). From the side it grazed the whole
        // camera-facing side of the hair, and the R lobe of the surface fibres lit it up as blue-white frost.
        rim = math::normalize(Vec3{0.4f, 0.35f, -0.87f}), rim_rad = Vec3{1.4f, 1.6f, 2.1f};
        ambient = 0.07f;
    }
    if (light_rig == "cinematic") { // ADR-1924: low-key short light, as in MetaHuman's key art
        // A soft key high and in front of the face on the side away from a yaw<0 camera (short
        // lighting: the cheek turned to the camera falls into shadow), almost no fill, a cool
        // edge light from behind on the camera side, and little ambient.
        key = math::normalize(Vec3{0.62f, 0.5f, 0.6f}), key_rad = Vec3{1.6f, 1.5f, 1.4f};
        fill = math::normalize(Vec3{-0.5f, 0.05f, 0.85f}), fill_rad = Vec3{0.06f, 0.07f, 0.09f};
        rim = math::normalize(Vec3{-0.55f, 0.35f, -0.76f}), rim_rad = Vec3{0.45f, 0.55f, 0.75f};
        ambient = 0.03f;
    }
    if (light_rig == "back") { // raking key from behind and to one side, for back views (yaw near 180)
        key = math::normalize(Vec3{-0.8f, 0.55f, -0.25f});
        fill = math::normalize(Vec3{0.6f, 0.1f, -0.6f}), fill_rad = Vec3{0.35f, 0.4f, 0.5f};
        rim = math::normalize(Vec3{0.3f, 0.4f, 0.9f});
    }
    if (rim_dir[0] != 0 || rim_dir[1] != 0 || rim_dir[2] != 0) rim = math::normalize(Vec3{rim_dir[0], rim_dir[1], rim_dir[2]});
    key_rad = key_rad * light_k[0], fill_rad = fill_rad * light_k[1], rim_rad = rim_rad * light_k[2];
    const auto hidden = [&](const BodyPart& part) {
        for (std::size_t a = 1; a < hide.size();) {
            const std::size_t b = hide.find(',', a);
            if (b > a && part.name.starts_with(hide.substr(a, b - a))) return true;
            a = b + 1;
        }
        return false;
    };
    // Key-light shadow map: an orthographic depth map along the key direction over every opaque,
    // shown part (hair cards alpha-tested), sampled with a normal offset and a wide PCF kernel, so
    // the bust, fringe, chin and jacket cast soft shadows as in a softbox portrait. Only the key
    // light is shadowed; the fill and rims stay unshadowed, as bounce light would be.
    if (keydir[0] != 0 || keydir[1] != 0 || keydir[2] != 0) key = math::normalize(Vec3{keydir[0], keydir[1], keydir[2]});
    if (keyrgb[0] >= 0) key_rad = Vec3{keyrgb[0], keyrgb[1], keyrgb[2]};
    if (shadow < 0) shadow = light_rig == "portrait" || light_rig == "cinematic" ? 1 : 0;
    constexpr int kSM = 2048;
    std::vector<float> smap;
    Vec3 lx{}, ly{};
    float sm_x0 = 0, sm_y0 = 0, sm_scale = 1;
    if (shadow > 0) {
        lx = math::normalize(math::cross(Vec3{0, 1, 0}, key));
        ly = math::cross(key, lx);
        float bx0 = 1e9f, bx1 = -1e9f, by0 = 1e9f, by1 = -1e9f;
        for (const Vec3& q : body.positions) {
            const float a = math::dot(q, lx), b = math::dot(q, ly);
            bx0 = std::min(bx0, a), bx1 = std::max(bx1, a), by0 = std::min(by0, b), by1 = std::max(by1, b);
        }
        sm_x0 = bx0 - 0.01f, sm_y0 = by0 - 0.01f;
        sm_scale = float(kSM - 1) / std::max(bx1 - bx0, by1 - by0 + 0.0f) * 0.98f;
        smap.assign(std::size_t(kSM) * kSM, -1e9f);
        for (const BodyPart& part : body.parts) {
            if (part.base_color[3] < 1.0f || hidden(part) || part.hidden) continue;
            const Tex tc{part.alpha_cutoff > 0 && part.base_color_texture >= 0 ? &body.textures[std::size_t(part.base_color_texture)] : nullptr};
            for (std::uint32_t t = 0; t + 2 < part.index_count; t += 3) {
                const std::uint32_t id[3] = {body.indices[part.first_index + t], body.indices[part.first_index + t + 1], body.indices[part.first_index + t + 2]};
                float sx[3], sy[3], sd[3];
                for (int k = 0; k < 3; ++k) {
                    const Vec3& q = body.positions[id[k]];
                    sx[k] = (math::dot(q, lx) - sm_x0) * sm_scale, sy[k] = (math::dot(q, ly) - sm_y0) * sm_scale, sd[k] = math::dot(q, key);
                }
                const float area = (sx[1] - sx[0]) * (sy[2] - sy[0]) - (sx[2] - sx[0]) * (sy[1] - sy[0]);
                if (std::abs(area) < 1e-9f) continue;
                const int x0 = std::max(0, int(std::min({sx[0], sx[1], sx[2]}))), x1 = std::min(kSM - 1, int(std::max({sx[0], sx[1], sx[2]})) + 1);
                const int y0 = std::max(0, int(std::min({sy[0], sy[1], sy[2]}))), y1 = std::min(kSM - 1, int(std::max({sy[0], sy[1], sy[2]})) + 1);
                for (int y = y0; y <= y1; ++y)
                    for (int x = x0; x <= x1; ++x) {
                        const float px = float(x) + 0.5f, py = float(y) + 0.5f;
                        const float b0 = ((sx[1] - px) * (sy[2] - py) - (sx[2] - px) * (sy[1] - py)) / area;
                        const float b1 = ((sx[2] - px) * (sy[0] - py) - (sx[0] - px) * (sy[2] - py)) / area;
                        const float b2 = 1 - b0 - b1;
                        if (b0 < 0 || b1 < 0 || b2 < 0) continue;
                        const float d = sd[0] * b0 + sd[1] * b1 + sd[2] * b2;
                        float& m = smap[std::size_t(y) * kSM + std::size_t(x)];
                        if (d <= m) continue;
                        if (tc.t) {
                            const float u = body.uvs[id[0]][0] * b0 + body.uvs[id[1]][0] * b1 + body.uvs[id[2]][0] * b2;
                            const float v = body.uvs[id[0]][1] * b0 + body.uvs[id[1]][1] * b1 + body.uvs[id[2]][1] * b2;
                            if (tc.at(u, v)[3] < part.alpha_cutoff) continue;
                        }
                        m = d;
                    }
            }
        }
    }
    // Fraction of the key light reaching p (normal n): 7x7 taps two texels apart (about a 1.2 cm
    // penumbra on a standing body), 3 mm normal offset and 4 mm depth bias against acne.
    review_fibre::Segs fib_segs;
    std::vector<review_fibre::DeepMap> fib_maps;
    if (!fib_pos.empty()) {
        const auto d0 = std::chrono::steady_clock::now();
        fib_segs = review_fibre::segments(hair_fib, fib_pos);
        for (const Vec3 L : {key, fill, rim}) fib_maps.push_back(review_fibre::build_deep_map(fib_segs, L));
        std::fprintf(stderr, "fibre shadow maps %.0f ms\n", std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - d0).count());
    }
    // Hair over a surface point: the key light through the fibres in front of it (ADR-0784).
    const auto hair_vis = [&](Vec3 p) {
        return fib_maps.empty() ? 1.0f : std::exp(-fibre_look.shadow_k * fib_maps[0].area_before(p));
    };
    const auto key_vis_opaque = [&](Vec3 p, Vec3 n) {
        if (smap.empty()) return 1.0f;
        const Vec3 q = p + n * 0.003f;
        const float cx = (math::dot(q, lx) - sm_x0) * sm_scale, cy = (math::dot(q, ly) - sm_y0) * sm_scale, d = math::dot(q, key) + 0.004f;
        int lit = 0, all = 0;
        for (int j = -3; j <= 3; ++j)
            for (int i = -3; i <= 3; ++i) {
                const int x = int(cx) + 2 * i, y = int(cy) + 2 * j;
                ++all;
                if (x < 0 || y < 0 || x >= kSM || y >= kSM || smap[std::size_t(y) * kSM + std::size_t(x)] <= d) ++lit;
            }
        return float(lit) / float(all);
    };
    const auto key_vis = [&](Vec3 p, Vec3 n) { return key_vis_opaque(p, n) * hair_vis(p); };
    // The body's shadow on fibres: fibres lie within millimetres of the scalp at every angle to
    // the light, so the surface kernel's 4 mm bias and coarse taps band them. Offset 12 mm toward
    // the light (hair shadows itself through the deep maps) and filter bilinearly.
    const auto fibre_opaque_vis = [&](Vec3 p) {
        if (smap.empty()) return 1.0f;
        const Vec3 q = p + key * 0.012f;
        const float cx = (math::dot(q, lx) - sm_x0) * sm_scale - 0.5f, cy = (math::dot(q, ly) - sm_y0) * sm_scale - 0.5f;
        const float d = math::dot(q, key);
        float lit = 0, all = 0;
        for (int j = -2; j <= 2; ++j)
            for (int i = -2; i <= 2; ++i) {
                const float sx = cx + float(i), sy = cy + float(j);
                const int x0 = int(std::floor(sx)), y0 = int(std::floor(sy));
                const float fx = sx - float(x0), fy = sy - float(y0);
                for (int k = 0; k < 4; ++k) {
                    const int x = x0 + (k & 1), y = y0 + (k >> 1);
                    const float w = ((k & 1) ? fx : 1 - fx) * ((k >> 1) ? fy : 1 - fy);
                    all += w;
                    if (x < 0 || y < 0 || x >= kSM || y >= kSM || smap[std::size_t(y) * kSM + std::size_t(x)] <= d) lit += w;
                }
            }
        return all > 0 ? lit / all : 1.0f;
    };
    const auto project = [&](Vec3 p, float& sx, float& sy, float& z) {
        const Vec3 r = p - eye;
        z = math::dot(r, fwd);
        sx = float(W) * 0.5f + math::dot(r, right) / z * focal * float(H) * 0.5f;
        sy = float(H) * 0.5f - math::dot(r, up) / z * focal * float(H) * 0.5f;
    };
    // Opaque parts first, then translucent ones (cornea, tear line) blended over them without
    // writing depth: their diffuse is weighted by alpha, their specular is added in full.
    std::unordered_map<int, std::vector<Texture>> mips;
    // Corneal refraction (ADR-1509): the translucent pass sees the opaque image through the
    // cornea along the refracted ray, marched in screen space against the opaque depth until it
    // meets the iris, pupil or sclera, so the iris shifts and magnifies with the view as through a
    // real 7.8 mm cornea instead of showing as if painted on its inside.
    std::vector<Vec3> opaque_col;
    const auto refracted = [&](Vec3 p, Vec3 n, Vec3 V, Vec3 fallback) {
        const Vec3 I = V * -1.0f;
        const float eta = 1.0f / refract_ior, ci = -math::dot(n, I);
        const float k = 1 - eta * eta * (1 - ci * ci);
        if (k < 0) return fallback;
        const Vec3 Rr = math::normalize(I * eta + n * (eta * ci - std::sqrt(k)));
        constexpr int kSteps = 96;
        constexpr float kStep = 0.00006f; // 0.06 mm: 5.8 mm of aqueous and lens
        for (int s = 1; s <= kSteps; ++s) {
            const Vec3 q = p + Rr * (kStep * float(s));
            const Vec3 r = q - eye;
            const float z = math::dot(r, fwd);
            const float fx = float(W) * 0.5f + math::dot(r, right) / z * focal * float(H) * 0.5f;
            const float fy = float(H) * 0.5f - math::dot(r, up) / z * focal * float(H) * 0.5f;
            const int ix = int(fx), iy = int(fy);
            if (ix < 0 || iy < 0 || ix >= W || iy >= H) return fallback;
            if (z >= depth[std::size_t(iy * W + ix)]) {
                // Skin keeps its diffuse apart until the scattering blur: keep the direct view there.
                if (!sss_mask.empty() && sss_mask[std::size_t(iy * W + ix)]) return fallback;
                // Bilinear in the opaque image at the hit.
                const int x0 = std::clamp(int(fx - 0.5f), 0, W - 2), y0 = std::clamp(int(fy - 0.5f), 0, H - 2);
                const float tx = std::clamp(fx - 0.5f - float(x0), 0.0f, 1.0f), ty = std::clamp(fy - 0.5f - float(y0), 0.0f, 1.0f);
                const auto at = [&](int xx, int yy) { return opaque_col[std::size_t(yy * W + xx)]; };
                return (at(x0, y0) * (1 - tx) + at(x0 + 1, y0) * tx) * (1 - ty) + (at(x0, y0 + 1) * (1 - tx) + at(x0 + 1, y0 + 1) * tx) * ty;
            }
        }
        return fallback;
    };
    // ADR-1618: mouth-cavity occlusion. The lips rest 0.1 mm apart (seal_lips), and the teeth behind
    // the slit were lit as if the mouth were open, so closed lips showed a white line of enamel.
    // Light reaches the cavity only through the opening: each visible interior pixel (teeth, gums,
    // tongue, lining) is darkened by the share of its 5 mm screen neighbourhood that is also open
    // mouth, as MetaHuman's teeth and mouth materials darken with the lip aperture.
    std::vector<char> mouth_px(std::size_t(W * H), 0);
    const auto mouth_part = [](const BodyPart& bp) {
        return bp.name.starts_with("teeth_") || bp.name.starts_with("gum_") || bp.name == "tongue" || bp.name == "mouth_bag";
    };
    bool mouth_done = false;
    // ADR-1620: eye occlusion, as MetaHuman's eye-occlusion mesh does. The upper lid, its lashes and
    // the lid margins shade the globe: light from above is cut off by the lid's 1-2 mm overhang, and
    // everywhere along the lids the contact line sits in shadow. The key shadow map is far too coarse
    // for a millimetre lid, so the eye was lit edge to edge and read as pasted in. Each visible globe
    // pixel (sclera, iris, pupil) is darkened by its distance up to the lid (fading over 3 mm) and to
    // the nearest lid in any direction (over 0.9 mm), with a slight warm tint from light through the lid.
    std::vector<char> eye_px(std::size_t(W * H), 0);
    const auto eye_part = [](const BodyPart& bp) { return bp.name == "eye_sclera" || bp.name == "eye_iris" || bp.name == "eye_pupil"; };
    const auto occlude_eyes = [&] {
        constexpr int kDirs = 16;
        std::vector<Vec3> out = col;
        for (int y = 0; y < H; ++y)
            for (int x = 0; x < W; ++x) {
                const std::size_t pi = std::size_t(y * W + x);
                if (!eye_px[pi]) continue;
                const float mm = 0.001f / std::max(depth[pi], 1e-3f) * focal * float(H) * 0.5f; // pixels per mm
                const int up_max = std::max(2, int(std::ceil(3.5f * mm)));
                int up = up_max;
                for (int k = 1; k <= up_max; ++k)
                    if (y - k < 0 || !eye_px[std::size_t((y - k) * W + x)]) { up = k; break; }
                const float r_any = std::max(1.0f, 0.9f * mm);
                float near = 1.0f;
                for (int k = 0; k < kDirs; ++k) {
                    const float a = 6.2831853f * (float(k) + 0.5f) / float(kDirs);
                    for (const float rr : {0.33f, 0.66f, 1.0f}) {
                        const int sx = x + int(std::lround(std::cos(a) * rr * r_any)), sy = y + int(std::lround(std::sin(a) * rr * r_any));
                        if (sx < 0 || sy < 0 || sx >= W || sy >= H || !eye_px[std::size_t(sy * W + sx)]) { near = std::min(near, rr); break; }
                    }
                }
                const float tu = std::clamp(float(up) / float(up_max), 0.0f, 1.0f);
                const float su = tu * tu * (3 - 2 * tu);
                const float occ = (1.0f - 0.7f * (1.0f - su)) * (1.0f - 0.5f * (1.0f - near));
                const Vec3 tint{1.0f - 0.0f * occ, 0.86f + 0.14f * occ, 0.80f + 0.20f * occ};
                out[pi] = Vec3{col[pi].x * tint.x, col[pi].y * tint.y, col[pi].z * tint.z} * occ;
            }
        col = std::move(out);
    };
    const auto occlude_mouth = [&] {
        mouth_done = true;
        occlude_eyes();
        constexpr int kDirs = 24;
        for (int y = 0; y < H; ++y)
            for (int x = 0; x < W; ++x) {
                const std::size_t pi = std::size_t(y * W + x);
                if (!mouth_px[pi]) continue;
                const float rpx = std::max(1.5f, 0.005f / std::max(depth[pi], 1e-3f) * focal * float(H) * 0.5f);
                int open = 0, total = 0;
                for (int k = 0; k < kDirs; ++k) {
                    const float a = 6.2831853f * (float(k) + 0.5f) / float(kDirs);
                    for (const float rr : {0.35f, 0.7f, 1.0f}) {
                        const int sx = x + int(std::lround(std::cos(a) * rr * rpx)), sy = y + int(std::lround(std::sin(a) * rr * rpx));
                        ++total;
                        if (sx >= 0 && sy >= 0 && sx < W && sy < H && mouth_px[std::size_t(sy * W + sx)]) ++open;
                    }
                }
                const float f = float(open) / float(total);
                const float t = std::clamp((f - 0.12f) / (0.6f - 0.12f), 0.0f, 1.0f);
                col[pi] = col[pi] * (0.04f + 0.96f * t * t * (3 - 2 * t));
            }
    };
    for (int pass = 0; pass < 2; ++pass)
    for (const BodyPart& part : body.parts) {
        if (pass == 1 && !mouth_done) occlude_mouth();
        if (pass == 1 && opaque_col.empty()) opaque_col = col;
        const float alpha = part.base_color[3];
        if ((pass == 0) != (alpha >= 1.0f)) continue;
        if (hidden(part) || part.hidden) continue; // part.hidden: skin under clothing (ADR-0770)
        const bool cloth = part.name.starts_with("cloth_");
        // Fabric maps tile many times across a garment: sample them from a mip level chosen per
        // triangle by its texel-to-pixel ratio.
        std::array<const std::vector<Texture>*, 3> chain{};
        const int slot[3] = {part.base_color_texture, part.normal_texture, part.orm_texture};
        for (int k = 0; k < 3; ++k)
            if (cloth && slot[k] >= 0) {
                auto it = mips.find(slot[k]);
                if (it == mips.end()) it = mips.emplace(slot[k], mip_chain(body.textures[std::size_t(slot[k])])).first;
                chain[std::size_t(k)] = &it->second;
            }
        Tex tc{part.base_color_texture >= 0 ? &body.textures[std::size_t(part.base_color_texture)] : nullptr};
        Tex tn{part.normal_texture >= 0 ? &body.textures[std::size_t(part.normal_texture)] : nullptr};
        Tex to{part.orm_texture >= 0 ? &body.textures[std::size_t(part.orm_texture)] : nullptr};
        const bool skin = part.name == "skin";
        const float metal = part.metallic;
        const bool hair = part.name.starts_with("hair_");
        // Hair: smooth per-vertex strand tangents (dP/dv summed over each vertex's triangles), as a
        // GPU gets from its tangent attribute. A per-triangle tangent switched the narrow highlight
        // lobes on and off per card segment and read as blocks.
        std::unordered_map<std::uint32_t, Vec3> hair_t;
        if (hair)
            for (std::uint32_t t = 0; t + 2 < part.index_count; t += 3) {
                const std::uint32_t q[3] = {body.indices[part.first_index + t], body.indices[part.first_index + t + 1],
                                            body.indices[part.first_index + t + 2]};
                const Vec3 e1 = body.positions[q[1]] - body.positions[q[0]],
                           e2 = body.positions[q[2]] - body.positions[q[0]];
                const float du1 = body.uvs[q[1]][0] - body.uvs[q[0]][0], dv1 = body.uvs[q[1]][1] - body.uvs[q[0]][1];
                const float du2 = body.uvs[q[2]][0] - body.uvs[q[0]][0], dv2 = body.uvs[q[2]][1] - body.uvs[q[0]][1];
                const float det = du1 * dv2 - du2 * dv1;
                if (std::abs(det) < 1e-12f) continue;
                const Vec3 tv = (e2 * du1 - e1 * du2) / det;
                for (const std::uint32_t k : q)
                    hair_t[k] = hair_t[k] + tv;
            }
        for (std::uint32_t t = 0; t + 2 < part.index_count; t += 3) {
            const std::uint32_t id[3] = {body.indices[part.first_index + t], body.indices[part.first_index + t + 1], body.indices[part.first_index + t + 2]};
            float sx[3], sy[3], sz[3];
            for (int k = 0; k < 3; ++k) project(body.positions[id[k]], sx[k], sy[k], sz[k]);
            if (sz[0] < 0.05f || sz[1] < 0.05f || sz[2] < 0.05f) continue;
            const float area = (sx[1] - sx[0]) * (sy[2] - sy[0]) - (sx[2] - sx[0]) * (sy[1] - sy[0]);
            if (std::abs(area) < 1e-8f) continue;
            const Vec3 P0 = body.positions[id[0]], e1 = body.positions[id[1]] - P0, e2 = body.positions[id[2]] - P0;
            const auto& U0 = body.uvs[id[0]];
            const float du1 = body.uvs[id[1]][0] - U0[0], dv1 = body.uvs[id[1]][1] - U0[1], du2 = body.uvs[id[2]][0] - U0[0], dv2 = body.uvs[id[2]][1] - U0[1];
            const float det = du1 * dv2 - du2 * dv1;
            const Vec3 dPdu = std::abs(det) > 1e-12f ? (e1 * dv2 - e2 * dv1) / det : Vec3{1, 0, 0};
            const Vec3 dPdv = std::abs(det) > 1e-12f ? (e2 * du1 - e1 * du2) / det : Vec3{0, 1, 0};
            // Normal-map texels per pixel (one axis) over this triangle (ADR-1631).
            const float skin_fp = skin && tn.t && !aa_off ? std::sqrt(std::abs(det) * float(tn.t->width) * float(tn.t->height) / std::abs(area)) : 0.0f;
            if (cloth) {
                Tex* tt[3] = {&tc, &tn, &to};
                for (int k = 0; k < 3; ++k) {
                    if (!chain[std::size_t(k)]) continue;
                    const auto& ch = *chain[std::size_t(k)];
                    const float texels = std::abs(det) * float(ch[0].width) * float(ch[0].height);
                    const int lv = std::clamp(int(std::floor(0.5f * std::log2(std::max(texels / std::abs(area), 1.0f)) + 0.5f)), 0, int(ch.size()) - 1);
                    tt[k]->t = &ch[std::size_t(lv)];
                }
            }
            const int x0 = std::max(0, int(std::min({sx[0], sx[1], sx[2]}))), x1 = std::min(W - 1, int(std::max({sx[0], sx[1], sx[2]})) + 1);
            const int y0 = std::max(0, int(std::min({sy[0], sy[1], sy[2]}))), y1 = std::min(H - 1, int(std::max({sy[0], sy[1], sy[2]})) + 1);
            for (int y = y0; y <= y1; ++y)
                for (int x = x0; x <= x1; ++x) {
                    const float px = float(x) + 0.5f, py = float(y) + 0.5f;
                    float b0 = ((sx[1] - px) * (sy[2] - py) - (sx[2] - px) * (sy[1] - py)) / area;
                    float b1 = ((sx[2] - px) * (sy[0] - py) - (sx[0] - px) * (sy[2] - py)) / area;
                    float b2 = 1 - b0 - b1;
                    if (b0 < 0 || b1 < 0 || b2 < 0) continue;
                    // Perspective-correct weights.
                    float w0 = b0 / sz[0], w1 = b1 / sz[1], w2 = b2 / sz[2];
                    const float ws = w0 + w1 + w2;
                    w0 /= ws, w1 /= ws, w2 /= ws;
                    const float z = 1.0f / ws;
                    float& zb = depth[std::size_t(y * W + x)];
                    if (z >= zb) continue;
                    Vec3 n = math::normalize(body.normals[id[0]] * w0 + body.normals[id[1]] * w1 + body.normals[id[2]] * w2);
                    const Vec3 p = body.positions[id[0]] * w0 + body.positions[id[1]] * w1 + body.positions[id[2]] * w2;
                    const float u = body.uvs[id[0]][0] * w0 + body.uvs[id[1]][0] * w1 + body.uvs[id[2]][0] * w2;
                    const float v = body.uvs[id[0]][1] * w0 + body.uvs[id[1]][1] * w1 + body.uvs[id[2]][1] * w2;
                    Vec3 alb{part.base_color[0], part.base_color[1], part.base_color[2]};
                    float px_alpha = alpha; // blended parts: the factor times the texture's alpha, as in glTF BLEND
                    if (tc.t) {
                        const auto c = tc.at(u, v);
                        if (part.alpha_cutoff > 0 && c[3] < part.alpha_cutoff) continue; // alpha mask (hair cards)
                        if (alpha < 1.0f && part.alpha_cutoff <= 0) px_alpha = alpha * c[3]; // ADR-1901: eye-occlusion fade
                        alb = Vec3{alb.x * s2l(std::uint8_t(c[0] * 255)), alb.y * s2l(std::uint8_t(c[1] * 255)), alb.z * s2l(std::uint8_t(c[2] * 255))};
                    }
                    if (clay && part.name == "skin") alb = Vec3{0.42f, 0.42f, 0.42f};
                    if (skin && !scalp_tint.empty() && id[0] < scalp_tint.size() && id[1] < scalp_tint.size() && id[2] < scalp_tint.size()) {
                        const float m = std::clamp(scalp_tint[id[0]] * w0 + scalp_tint[id[1]] * w1 + scalp_tint[id[2]] * w2, 0.0f, 1.0f);
                        const float k = 0.9f * m * m * (3 - 2 * m);
                        alb = alb * (1 - k) + (scalp_rgb * 1.6f + Vec3{0.01f, 0.008f, 0.007f}) * k;
                    }
                    float rough = part.roughness, ao = 1, fuzz = 0;
                    if (to.t) {
                        const auto o = to.at(u, v);
                        ao = o[0], rough = o[1] * (part.name.starts_with("cloth_") ? part.roughness : 1.0f);
                        if (skin) fuzz = (1.0f - o[3]) * peach; // vellus density (ADR-1510)
                    }
                    if (tn.t && !nonormal) {
                        auto m = tn.at(u, v);
                        // ADR-1631: skin normal-map filtering with Toksvig specular anti-aliasing. Pores
                        // (0.05-0.2 mm) are finer than a pixel at portrait range, so a point sample
                        // aliased into glitter on the nose. The map is box-filtered over the pixel's
                        // texel footprint; the shortening of the mean normal is the bump variance the
                        // pixel averages, which widens the specular lobe (Toksvig 2005), as filtered
                        // normal and roughness maps do in Unreal.
                        if (skin && skin_fp > 1.0f) {
                            const int N = std::min(4, int(std::ceil(skin_fp)));
                            const float su = skin_fp / float(tn.t->width), sv = skin_fp / float(tn.t->height);
                            Vec3 acc{0, 0, 0};
                            for (int j = 0; j < N; ++j)
                                for (int i = 0; i < N; ++i) {
                                    const auto mm = tn.at(u + ((float(i) + 0.5f) / float(N) - 0.5f) * su, v + ((float(j) + 0.5f) / float(N) - 0.5f) * sv);
                                    acc = acc + math::normalize(Vec3{2 * mm[0] - 1, 2 * mm[1] - 1, 2 * mm[2] - 1});
                                }
                            acc = acc * (1.0f / float(N * N));
                            const float L = std::max(math::length(acc), 1e-3f);
                            m = {0.5f + 0.5f * acc.x / L, 0.5f + 0.5f * acc.y / L, 0.5f + 0.5f * acc.z / L, 1};
                            const float s2 = std::min(0.25f, (1 - L) / L);
                            const float a = rough * rough;
                            rough = std::min(1.0f, std::sqrt(std::sqrt(a * a + 2 * s2)));
                        }
                        const Vec3 T = math::normalize(dPdu - n * math::dot(n, dPdu));
                        Vec3 B = math::cross(n, T);
                        if (math::dot(B, dPdv) > 0) B = B * -1.0f;
                        n = math::normalize(T * (2 * m[0] - 1) + B * (2 * m[1] - 1) + n * (2 * m[2] - 1));
                    }
                    const Vec3 V = math::normalize(eye - p);
                    const bool cornea = part.name == "eye_cornea" && refract_ior > 0;
                    if (cornea && math::dot(n, V) < 0) continue; // the lens's back disc: the front cap refracts
                    if (math::dot(n, V) < 0 && !skin) n = n * -1.0f;
                    if (hair) { // Kajiya-Kay with two shifted lobes (Scheuermann 2004)
                        Vec3 T = hair_t[id[0]] * w0 + hair_t[id[1]] * w1 + hair_t[id[2]] * w2;
                        T = math::length(T) > 1e-9f ? math::normalize(T - n * math::dot(n, T)) : math::normalize(dPdv);
                        Vec3 hc{};
                        // Fibre variation across the card (u): each strand's highlight is
                        // shifted and scaled on its own, so the lobes break into fine lines
                        // instead of reading as one flat grey band per card segment.
                        const float fib = std::sin(u * 157.0f + std::sin(u * 41.0f) * 2.0f) * 0.5f + 0.5f;
                        const float fshift = (fib - 0.5f) * 0.16f, fgain = 0.35f + 0.9f * fib * fib;
                        const auto kk = [&](Vec3 L, Vec3 rad) {
                            const float tl = math::dot(T, L), nl = math::dot(n, L);
                            const float diff = std::sqrt(std::max(0.0f, 1 - tl * tl)) * std::clamp(0.35f + 0.65f * nl, 0.0f, 1.0f);
                            const Vec3 Hh = math::normalize(L + V);
                            const Vec3 T1 = math::normalize(T + n * (0.08f + fshift)), T2 = math::normalize(T - n * (0.12f - fshift));
                            const float th1 = math::dot(T1, Hh), th2 = math::dot(T2, Hh);
                            // The part's roughness (hair.shine, ADR-0777) sharpens and brightens both lobes; 0.6 is neutral.
                            const float gl = std::clamp((1.0f - part.roughness) / 0.4f, 0.3f, 2.0f);
                            const float s1 = std::pow(std::sqrt(std::max(0.0f, 1 - th1 * th1)), 160.0f * gl) * 0.09f * fgain * gl * gl;
                            const float s2 = std::pow(std::sqrt(std::max(0.0f, 1 - th2 * th2)), 24.0f * gl) * 0.22f * fgain * gl;
                            const float vis = std::clamp(nl * 0.5f + 0.5f, 0.0f, 1.0f);
                            hc = hc + Vec3{rad.x * (alb.x * diff + (s1 + s2 * alb.x * 2.0f) * vis), rad.y * (alb.y * diff + (s1 + s2 * alb.y * 2.0f) * vis),
                                           rad.z * (alb.z * diff + (s1 + s2 * alb.z * 2.0f) * vis)};
                        };
                        const float ks = key_vis(p, n);
                        kk(key, key_rad * ks);
                        kk(fill, fill_rad);
                        kk(rim, rim_rad);
                        // Roots and inner layers sit in the hair's own shadow.
                        const float occl = 0.8f + 0.2f * std::clamp(v * 8.0f, 0.0f, 1.0f);
                        zb = z;
                        mouth_px[std::size_t(y * W + x)] = 0;
                        eye_px[std::size_t(y * W + x)] = 0;
                        if (!sss_mask.empty()) sss_mask[std::size_t(y * W + x)] = 0;
                        col[std::size_t(y * W + x)] = (hc + alb * 0.10f) * occl;
                        continue;
                    }
                    Vec3 c{}, spec_sum{};
                    const auto light = [&](Vec3 L, Vec3 rad) {
                        const float nl = math::dot(n, L);
                        if (fuzz > 0 && nl > 0) {
                            // Peach fuzz (ADR-1510): vellus hairs lying on the skin forward- and
                            // back-scatter at grazing angles, a soft Charlie sheen lobe (Estevez and
                            // Kulla 2017, alpha 0.35) in a pale skin-tinted colour.
                            const Vec3 Hh = math::normalize(L + V);
                            const float nh = std::clamp(math::dot(n, Hh), 0.0f, 1.0f), nv = std::max(1e-3f, math::dot(n, V));
                            constexpr float ia = 1.0f / 0.35f;
                            const float sh = std::sqrt(std::max(0.0f, 1 - nh * nh));
                            const float Dc = (2 + ia) * std::pow(sh, ia) / (2 * 3.14159f);
                            const float Vc = 1.0f / (4 * (nl + nv - nl * nv));
                            const Vec3 tint = alb * 0.5f + Vec3{0.20f, 0.18f, 0.16f};
                            spec_sum = spec_sum + Vec3{rad.x * tint.x, rad.y * tint.y, rad.z * tint.z} * (fuzz * 0.35f * Dc * Vc * nl);
                        }
                        // Wrapped diffuse with a red-shifted wrap for skin (cheap subsurface look).
                        Vec3 diff;
                        if (skin) {
                            // ADR-1567: with the scattering blur on, the blur is the subsurface
                            // light; the full wrap on top softened the skin twice (wrap and blur both
                            // bleed light past the terminator and flatten the normal map's shading),
                            // which read as wax. Only a little red wrap remains for the light the
                            // screen-space blur cannot carry around the silhouette.
                            const bool blur = sss > 0 && !clay;
                            const float wr = wrap_k * (blur ? 0.15f : 0.45f), wg = wrap_k * (blur ? 0.06f : 0.22f), wb = wrap_k * (blur ? 0.04f : 0.16f);
                            diff = Vec3{std::max(0.0f, (nl + wr) / (1 + wr)), std::max(0.0f, (nl + wg) / (1 + wg)), std::max(0.0f, (nl + wb) / (1 + wb))};
                        } else {
                            const float d = std::max(0.0f, nl);
                            diff = Vec3{d, d, d};
                        }
                        Vec3 r{alb.x * diff.x * rad.x, alb.y * diff.y * rad.y, alb.z * diff.z * rad.z};
                        r = r * (1 - metal);
                        if (nl > 0) {
                            const Vec3 Hh = math::normalize(L + V);
                            const float nh = std::max(0.0f, math::dot(n, Hh)), nv = std::max(1e-3f, math::dot(n, V));
                            const auto ggx = [&](float rr) {
                                const float aa = std::max(0.02f, rr * rr), aa2 = aa * aa;
                                const float d0 = nh * nh * (aa2 - 1) + 1;
                                return aa2 / (3.14159f * d0 * d0);
                            };
                            // Skin: two lobes (0.75x and 1.3x the map's roughness, mixed 0.85 : 0.15),
                            // as Unreal's dual specular for MetaHumans (ADR-0779).
                            const float D = skin ? 0.85f * ggx(rough * 0.75f) + 0.15f * ggx(std::min(1.0f, rough * 1.3f)) : ggx(rough);
                            const float a = std::max(0.02f, rough * rough);
                            const float k = a * 0.5f;
                            const float G = nl / (nl * (1 - k) + k) * nv / (nv * (1 - k) + k);
                            const float fw = std::pow(1 - std::max(0.0f, math::dot(Hh, V)), 5.0f);
                            const float F = 0.028f + (1 - 0.028f) * fw;
                            const float spec = D * G * F / (4 * nl * nv) * nl;
                            if (metal > 0) { // conductor: F0 is the albedo (ADR-0673)
                                const float sp = D * G / (4 * nl * nv) * nl;
                                const Vec3 F0 = Vec3{0.028f, 0.028f, 0.028f} * (1 - metal) + alb * metal;
                                const Vec3 Fc = F0 + (Vec3{1, 1, 1} - F0) * fw;
                                spec_sum = spec_sum + Vec3{rad.x * Fc.x, rad.y * Fc.y, rad.z * Fc.z} * (sp * 0.9f);
                            } else
                                spec_sum = spec_sum + rad * (spec * 0.9f);
                        }
                        return r;
                    };
                    // Micro-shadowing (ADR-1511; Brinck and Maximov 2016, The Technical Art of
                    // Uncharted 4): the baked occlusion as a cone of visible directions shadows
                    // direct light too, so the inside of a nostril or an ear canal, which a 1 cm
                    // shadow map cannot resolve, is not lit by a key above the face. Open skin
                    // (ao near 1) is unchanged. The occlusion is rescaled so only real cavities
                    // (ao below about 0.6: nostrils, ear canals, mouth corners) close the cone;
                    // with the raw value the shallow lid crease (ao about 0.5 in the 32-ray bake)
                    // lost its key and read as a red line of eyeliner.
                    const auto micro = [&](Vec3 L) {
                        const float a = std::min(ao / 0.6f, 1.0f);
                        const float m = std::clamp(std::abs(math::dot(n, L)) + 2 * a * a - 1, 0.0f, 1.0f);
                        return 1.0f + (m - 1.0f) * micro_k;
                    };
                    c = light(key, key_rad * (key_vis(p, n) * micro(key))) + light(fill, fill_rad * micro(fill)) +
                        light(rim, rim_rad * micro(rim));
                    c = c + alb * (ambient * (1 - metal)) * ao;
                    if (metal > 0) { // studio environment reflected by metal: soft sky, dark floor, a bright strip
                        const Vec3 R = n * (2 * math::dot(n, V)) - V;
                        const float env = 0.10f + 0.55f * std::clamp(R.y * 0.5f + 0.5f, 0.0f, 1.0f) + 2.2f * std::pow(std::max(0.0f, math::dot(R, math::normalize(Vec3{0.6f, 0.5f, 0.6f}))), 24.0f);
                        c = c + alb * (env * metal);
                    }
                    if (metal == 0 && envspec > 0) { // studio reflections for dielectrics (ADR-0778, ADR-0779)
                        // A softbox around the key, a cool strip light along the rim and a faint sky,
                        // each a lobe whose width follows the roughness; Schlick Fresnel at F0 0.028.
                        const Vec3 R = n * (2 * math::dot(n, V)) - V;
                        const float nv = std::max(0.0f, math::dot(n, V));
                        const float F = 0.028f + 0.972f * std::pow(1 - nv, 5.0f);
                        const float g = std::clamp(1.0f - rough, 0.0f, 1.0f), g2 = g * g;
                        const float ex = 2.0f + 30.0f * g2;
                        const float lk = std::pow(std::max(0.0f, math::dot(R, key)), ex) * key_vis(p, n);
                        const float lr = std::pow(std::max(0.0f, math::dot(R, rim)), ex * 0.6f);
                        const float sky = 0.04f * std::clamp(R.y * 0.5f + 0.5f, 0.0f, 1.0f);
                        // The softbox and strip lobes are occluded like direct light (ADR-1511), so a
                        // cavity wall does not mirror a light its opening cannot see.
                        spec_sum = spec_sum + (key_rad * (lk * 1.6f * micro(key)) + rim_rad * (lr * 0.9f * micro(rim)) + Vec3{sky, sky, sky}) * (F * g2 * envspec);
                    }
                    // ADR-1923: as in engine/render/shaders/pbr.frag, the baked occlusion scales the
                    // ambient term (above) and the reflections, not the direct light, which the
                    // micro-shadowing cone already closes in real cavities. Multiplying the key by it
                    // too dimmed every pore and the nostril's sill to a dark green-blue spot that the
                    // scattering blur then refilled with red: a rash of red dots and a red-brown rim.
                    c = c + spec_sum * ao;
                    const std::size_t pi = std::size_t(y * W + x);
                    if (pass == 1) {
                        Vec3& dst = col[pi];
                        if (cornea) { // transmitted light (Fresnel-weighted) plus the wet reflection
                            const float nv = std::max(0.0f, math::dot(n, V));
                            const float F = 0.025f + 0.975f * std::pow(1 - nv, 5.0f);
                            dst = refracted(p, n, V, dst) * (1 - F) + spec_sum * ao;
                        } else if (part.name.starts_with("eye_occlusion")) // ADR-1630: a shade, never a reflector
                            dst = dst * (1 - px_alpha) + (c - spec_sum * ao) * px_alpha;
                        else
                            dst = dst * (1 - px_alpha) + (c - spec_sum * ao) * px_alpha + spec_sum * ao;
                        if (!sss_mask.empty() && sss_mask[pi]) sss_irr[pi] = sss_irr[pi] * (1 - px_alpha);
                        continue;
                    }
                    zb = z;
                    mouth_px[pi] = mouth_part(part) ? 1 : 0;
                    eye_px[pi] = eye_part(part) ? 1 : 0;
                    if (!sss_mask.empty()) {
                        sss_mask[pi] = 0;
                        if (skin && !clay) { // keep the diffuse light apart for the scattering blur
                            const Vec3 dif = c - spec_sum * ao;
                            const Vec3 sa{std::sqrt(std::max(alb.x, 1e-4f)), std::sqrt(std::max(alb.y, 1e-4f)), std::sqrt(std::max(alb.z, 1e-4f))};
                            sss_irr[pi] = Vec3{dif.x / sa.x, dif.y / sa.y, dif.z / sa.z};
                            sss_alb[pi] = sa, sss_z[pi] = z, sss_mask[pi] = 1;
                            c = spec_sum * ao;
                        }
                    }
                    col[pi] = c;
                }
        }
    }
    if (!sss_mask.empty()) {
        // d'Eon & Luebke 2007 skin: variances (mm^2) and RGB weights of six Gaussians.
        static constexpr float var[6] = {0.0064f, 0.0484f, 0.187f, 0.567f, 1.99f, 7.41f};
        static constexpr float wt[6][3] = {{0.233f, 0.455f, 0.649f}, {0.100f, 0.336f, 0.344f}, {0.118f, 0.198f, 0.0f},
                                           {0.113f, 0.007f, 0.007f}, {0.358f, 0.004f, 0.0f}, {0.078f, 0.0f, 0.0f}};
        constexpr int kTaps = 17;
        constexpr float kReach = 8.0f; // mm, 3 sigma of the widest Gaussian
        float off[kTaps];
        Vec3 kw[kTaps];
        for (int t = 0; t < kTaps; ++t) {
            const float u = float(t - kTaps / 2) / float(kTaps / 2); // -1..1
            off[t] = kReach * u * std::abs(u);                         // denser near the centre
            // Each tap carries the exact integral of every Gaussian over its interval, halfway to
            // its neighbours (ADR-1552). Weighting by peak x spacing gave the centre tap a width of
            // 0.001 mm, so the narrow lobes, which carry most of the green and blue light and keep
            // the surface detail, almost vanished and the wide red lobe smeared the face.
            const auto at = [&](int k) { const float w = float(k - kTaps / 2) / float(kTaps / 2); return kReach * w * std::abs(w); };
            const float lo = t == 0 ? -1e9f : 0.5f * (at(t - 1) + off[t]);
            const float hi = t == kTaps - 1 ? 1e9f : 0.5f * (at(t + 1) + off[t]);
            float r[3] = {0, 0, 0};
            for (int g = 0; g < 6; ++g) {
                const float sd = std::sqrt(2 * var[g] * sss);
                const float e = 0.5f * (std::erf(hi / sd) - std::erf(lo / sd));
                for (int ch = 0; ch < 3; ++ch) r[ch] += wt[g][ch] * e;
            }
            kw[t] = Vec3{r[0], r[1], r[2]};
        }
        const float px_per_m = focal * float(H) * 0.5f; // pixels per metre at unit depth
        for (int dir = 0; dir < 2; ++dir) {
            std::vector<Vec3> outb = sss_irr;
            for (int y = 0; y < H; ++y)
                for (int x = 0; x < W; ++x) {
                    const std::size_t pi = std::size_t(y * W + x);
                    if (!sss_mask[pi]) continue;
                    const float z0 = sss_z[pi], ppmm = px_per_m / z0 * 1e-3f; // pixels per mm here
                    Vec3 acc{}, wsum{};
                    for (int t = 0; t < kTaps; ++t) {
                        const int d = int(std::lround(off[t] * ppmm));
                        const int xx = dir == 0 ? x + d : x, yy = dir == 0 ? y : y + d;
                        if (xx < 0 || yy < 0 || xx >= W || yy >= H) continue;
                        const std::size_t q = std::size_t(yy * W + xx);
                        if (!sss_mask[q]) continue;
                        const float dz = (sss_z[q] - z0) * 1e3f; // mm
                        const float fall = std::exp(-dz * dz / 8.0f);
                        const Vec3 w = kw[t] * fall;
                        acc = acc + Vec3{sss_irr[q].x * w.x, sss_irr[q].y * w.y, sss_irr[q].z * w.z};
                        wsum = wsum + w;
                    }
                    outb[pi] = Vec3{acc.x / std::max(wsum.x, 1e-6f), acc.y / std::max(wsum.y, 1e-6f), acc.z / std::max(wsum.z, 1e-6f)};
                }
            sss_irr.swap(outb);
        }
        for (std::size_t pi = 0; pi < sss_mask.size(); ++pi)
            if (sss_mask[pi]) col[pi] = col[pi] + Vec3{sss_irr[pi].x * sss_alb[pi].x, sss_irr[pi].y * sss_alb[pi].y, sss_irr[pi].z * sss_alb[pi].z};
    }
    if (!fib_pos.empty()) {
        const auto r0 = std::chrono::steady_clock::now();
        review_fibre::Camera cam{eye, fwd, right, up, focal, W, H};
        std::vector<review_fibre::Light> lts{{key, key_rad, true}, {fill, fill_rad, false}, {rim, rim_rad, false}};
        std::vector<const review_fibre::DeepMap*> mp{&fib_maps[0], &fib_maps[1], &fib_maps[2]};
        fibre_look.ambient = Vec3{ambient, ambient * 1.05f, ambient * 1.2f};
        (void)review_fibre::render(hair_fib, fib_segs, cam, lts, mp, fibre_opaque_vis, fibre_look, col, depth);
        std::fprintf(stderr, "fibres drawn %.0f ms\n", std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - r0).count());
    }
    std::vector<std::uint8_t> rgb(std::size_t(OW * OH * 3));
    for (std::size_t i = 0; i < std::size_t(OW * OH); ++i) {
        const int ox = int(i % std::size_t(OW)), oy = int(i / std::size_t(OW));
        Vec3 c{};
        for (int sy = 0; sy < ss; ++sy)
            for (int sx = 0; sx < ss; ++sx) c = c + col[std::size_t((oy * ss + sy) * W + ox * ss + sx)];
        c = c / float(ss * ss);
        const float ch[3] = {c.x, c.y, c.z};
        for (int k = 0; k < 3; ++k) {
            // Filmic (Narkowicz's ACES fit at exposure 0.6): the old x / (1 + 0.35 x) clipped
            // skin under the 2.6 key light, flattening the face.
            const float e = ch[k] * 0.6f * exposure;
            float x = std::clamp(e * (2.51f * e + 0.03f) / (e * (2.43f * e + 0.59f) + 0.14f), 0.0f, 1.0f);
            x = x <= 0.0031308f ? x * 12.92f : 1.055f * std::pow(x, 1 / 2.4f) - 0.055f;
            rgb[i * 3 + std::size_t(k)] = std::uint8_t(std::clamp(x, 0.0f, 1.0f) * 255.0f + 0.5f);
        }
    }
    write_ppm(out, OW, OH, rgb, 3);
    return 0;
}
