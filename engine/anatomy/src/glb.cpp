// SPDX-License-Identifier: Apache-2.0
// Gamut Anatomy: glTF 2.0 binary export, with the starter clips retargeted by joint name.
#include "gamut/anatomy/anatomy.hpp"
#include "gamut/anatomy/mimic.hpp"
#include "gamut/core/json.hpp"
#include "stb_static.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstring>
#include <map>
#include <utility>

namespace gamut::anatomy {
namespace {

using json::Value;

std::vector<std::uint8_t> encode_png(const Texture& t) {
    std::vector<std::uint8_t> out;
    if (!t.width || !t.height || t.rgba.size() != std::size_t(t.width) * t.height * 4) return out;
    stbi_write_png_to_func(
        [](void* ctx, void* data, int size) {
            auto* o = static_cast<std::vector<std::uint8_t>*>(ctx);
            o->insert(o->end(), static_cast<std::uint8_t*>(data), static_cast<std::uint8_t*>(data) + size);
        },
        &out, int(t.width), int(t.height), 4, t.rgba.data(), int(t.width * 4));
    return out;
}

struct Writer {
    std::vector<std::uint8_t> bin;
    Value views = Value::array();
    Value accessors = Value::array();

    int view(const void* data, std::size_t bytes, int target = 0, int stride = 0) {
        while (bin.size() % 4) bin.push_back(0);
        const std::size_t off = bin.size();
        bin.resize(off + bytes);
        if (bytes) std::memcpy(bin.data() + off, data, bytes);
        Value v = Value::object();
        v.set("buffer", 0);
        v.set("byteOffset", std::uint64_t(off));
        v.set("byteLength", std::uint64_t(bytes));
        if (target) v.set("target", target);
        if (stride) v.set("byteStride", stride);
        views.push(std::move(v));
        return int(views.size() - 1);
    }
    int accessor(int view_index, int component, std::size_t count, const char* type, bool normalized = false,
                 std::size_t offset = 0) {
        Value a = Value::object();
        a.set("bufferView", view_index);
        if (offset) a.set("byteOffset", std::uint64_t(offset));
        a.set("componentType", component);
        a.set("count", std::uint64_t(count));
        a.set("type", type);
        if (normalized) a.set("normalized", true);
        accessors.push(std::move(a));
        return int(accessors.size() - 1);
    }
};

Value vec(std::initializer_list<double> v) {
    Value a = Value::array();
    for (const double x : v) a.push(x);
    return a;
}

struct SourceGlb {
    Value doc;
    std::span<const std::uint8_t> bin;
};

bool read_glb(std::span<const std::uint8_t> data, SourceGlb& out) {
    if (data.size() < 28 || std::memcmp(data.data(), "glTF", 4) != 0) return false;
    std::uint32_t jlen = 0, blen = 0;
    std::memcpy(&jlen, data.data() + 12, 4);
    if (20ull + jlen + 8 > data.size()) return false;
    auto doc = json::parse(std::string_view(reinterpret_cast<const char*>(data.data() + 20), jlen));
    if (!doc.ok()) return false;
    out.doc = std::move(*doc);
    std::memcpy(&blen, data.data() + 20 + jlen, 4);
    if (20ull + jlen + 8 + blen > data.size()) return false;
    out.bin = data.subspan(28 + jlen, blen);
    return true;
}

std::size_t component_size(int c) { return c == 5126 || c == 5125 ? 4 : c == 5123 || c == 5122 ? 2 : 1; }
std::size_t type_width(std::string_view t) {
    return t == "SCALAR" ? 1 : t == "VEC2" ? 2 : t == "VEC3" ? 3 : t == "VEC4" ? 4 : t == "MAT4" ? 16 : 0;
}

// Copies one float accessor of the source file into the writer, optionally rewriting VEC3 data.
template <class Fn>
int copy_accessor(const SourceGlb& src, std::int64_t index, Writer& w, Fn&& rewrite) {
    const Value& a = src.doc["accessors"][std::size_t(index)];
    const Value& v = src.doc["bufferViews"][std::size_t(a["bufferView"].as_int())];
    const int comp = int(a["componentType"].as_int());
    const std::string type = a["type"].as_string_or("SCALAR");
    const std::size_t elem = component_size(comp) * type_width(type);
    // Bounds in checked arithmetic (ADR-1415): a negative offset or a huge count used to wrap
    // `off + stride * (count - 1) + elem` past the check, then overrun `bytes` or the source.
    const std::int64_t count_i = a["count"].as_int(), stride_i = v.find("byteStride") ? v["byteStride"].as_int() : std::int64_t(elem),
                       view_off = v["byteOffset"].as_int(), acc_off = a["byteOffset"].as_int();
    // glTF requires byteStride >= the element size, which also bounds count by the buffer size.
    if (elem == 0 || count_i < 0 || stride_i < std::int64_t(elem) || view_off < 0 || acc_off < 0) return -1;
    const std::uint64_t size = src.bin.size(), count = std::uint64_t(count_i), stride = std::uint64_t(stride_i);
    if (std::uint64_t(view_off) > size || std::uint64_t(acc_off) > size - std::uint64_t(view_off)) return -1;
    const std::uint64_t off = std::uint64_t(view_off) + std::uint64_t(acc_off);
    if (count && (elem > size - off || count - 1 > (size - off - elem) / stride)) return -1;
    std::vector<std::uint8_t> bytes(elem * count);
    for (std::size_t i = 0; i < count; ++i) std::memcpy(bytes.data() + i * elem, src.bin.data() + off + i * stride, elem);
    if (comp == 5126 && type == "VEC3") {
        auto* f = reinterpret_cast<float*>(bytes.data());
        for (std::size_t i = 0; i < count; ++i) rewrite(f + i * 3);
    }
    const int vi = w.view(bytes.data(), bytes.size());
    const int ai = w.accessor(vi, comp, count, type.c_str(), a["normalized"].as_bool());
    Value& out = w.accessors.as_array().back();
    if (comp == 5126 && type == "SCALAR" && count) {
        const auto* f = reinterpret_cast<const float*>(bytes.data());
        out.set("min", vec({f[0]}));
        out.set("max", vec({f[count - 1]}));
    }
    return ai;
}

} // namespace

std::string pose_clip_name(std::string_view id) {
    std::string out = "Pose_";
    bool up = true;
    for (const char c : id) {
        if (c == '_') {
            up = true;
            continue;
        }
        out.push_back(up ? char(std::toupper(static_cast<unsigned char>(c))) : c);
        up = false;
    }
    return out;
}

std::vector<std::uint8_t> write_glb(const Body& body, std::string_view name, std::span<const std::uint8_t> clips_from,
                                    math::Vec3 base_color, bool pose_clips, std::string_view display_pose,
                                    bool face_shapes, std::span<const float> face_weights,
                                    std::span<const MotionClip> motion, bool pose_network, const Pose* display) {
    Writer w;
    std::optional<Pose> shown;
    if (display && display->rotation.size() == body.joints.size() && display->translation.size() == body.joints.size())
        shown = *display;
    else if (!display_pose.empty())
        shown = pose(body, display_pose);
    const std::size_t nv = body.positions.size();
    const std::string base(name.empty() ? std::string_view("Human") : name);

    // Vertex streams.
    const int pv = w.view(body.positions.data(), nv * 12, 34962);
    const int pa = w.accessor(pv, 5126, nv, "VEC3");
    math::Vec3 lo{1e9f, 1e9f, 1e9f}, hi{-1e9f, -1e9f, -1e9f};
    for (const auto& p : body.positions) {
        lo = math::min(lo, p);
        hi = math::max(hi, p);
    }
    w.accessors.as_array().back().set("min", vec({lo.x, lo.y, lo.z}));
    w.accessors.as_array().back().set("max", vec({hi.x, hi.y, hi.z}));
    const int nview = w.view(body.normals.data(), nv * 12, 34962);
    const int na = w.accessor(nview, 5126, nv, "VEC3");
    int ta = -1;
    if (body.uvs.size() == nv) {
        const int tview = w.view(body.uvs.data(), nv * 8, 34962);
        ta = w.accessor(tview, 5126, nv, "VEC2");
    }
    // JOINTS_0 is unsigned bytes up to 256 joints, unsigned shorts beyond (ADR-1121).
    const bool wide_joints = body.joints.size() > 256;
    // Up to eight influences (ADR-1132): slots 4..7 become JOINTS_1/WEIGHTS_1 when any vertex uses them.
    bool eight = false;
    for (std::size_t v = 0; v < nv && !eight; ++v)
        for (std::size_t i = 4; i < std::size_t(kSkinInfluences); ++i) eight |= body.skin_weights[v][i] > 0.5f / 255.0f;
    const std::size_t K = eight ? 8 : 4;
    std::vector<std::uint8_t> wq(nv * K);
    std::vector<std::uint16_t> jq(nv * K);
    for (std::size_t v = 0; v < nv; ++v) {
        // Quantise to bytes that sum to exactly 255 over every slot written: floor, then hand the
        // remaining units to the largest remainders (error under 1/255 per slot).
        std::uint8_t* q8 = wq.data() + v * K;
        std::array<float, std::size_t(kSkinInfluences)> rem{};
        int sum = 0;
        for (std::size_t i = 0; i < K; ++i) {
            const float x = std::clamp(body.skin_weights[v][i], 0.0f, 1.0f) * 255.0f;
            q8[i] = std::uint8_t(std::floor(x));
            rem[i] = x - float(q8[i]);
            sum += q8[i];
        }
        for (; sum < 255; ++sum) {
            std::size_t best = 0;
            for (std::size_t i = 1; i < K; ++i)
                if (rem[i] > rem[best]) best = i;
            if (rem[best] < 0) { // more units than remainders (weights summing below 1): the heaviest
                for (std::size_t i = 1; i < K; ++i)
                    if (q8[i] > q8[best]) best = i;
            }
            q8[best] = std::uint8_t(std::min(int(q8[best]) + 1, 255));
            rem[best] = -1.0f;
        }
        for (; sum > 255; --sum) { // weights summing above 1
            std::size_t best = 0;
            for (std::size_t i = 1; i < K; ++i)
                if (q8[i] > q8[best]) best = i;
            --q8[best];
        }
        // A slot that quantises to zero names joint 0 (glTF ACCESSOR_JOINTS_USED_ZERO_WEIGHT).
        for (std::size_t i = 0; i < K; ++i) jq[v * K + i] = q8[i] ? body.skin_joints[v][i] : std::uint16_t(0);
    }
    // One accessor per four slots: interleaved views (stride K) keep a single buffer per stream.
    std::vector<std::uint8_t> jq8;
    if (!wide_joints) { // every index is below 256 here
        jq8.resize(jq.size());
        std::transform(jq.begin(), jq.end(), jq8.begin(), [](std::uint16_t j) { return static_cast<std::uint8_t>(j); });
    }
    const int jstride = eight ? int((wide_joints ? 2 : 1) * K) : 0; // tightly packed with four
    const int jview = wide_joints ? w.view(jq.data(), jq.size() * 2, 34962, jstride) : w.view(jq8.data(), jq8.size(), 34962, jstride);
    const int ja = w.accessor(jview, wide_joints ? 5123 : 5121, nv, "VEC4");
    const int wview = w.view(wq.data(), wq.size(), 34962, eight ? int(K) : 0);
    const int wa = w.accessor(wview, 5121, nv, "VEC4", true);
    int ja1 = -1, wa1 = -1;
    if (eight) {
        ja1 = w.accessor(jview, wide_joints ? 5123 : 5121, nv, "VEC4", false, std::size_t(4 * (wide_joints ? 2 : 1)));
        wa1 = w.accessor(wview, 5121, nv, "VEC4", true, 4);
    }
    const bool wide = nv > 65535;
    // Material ranges: the skin first, then any parts (MIMIC eyes); one primitive each.
    std::vector<BodyPart> parts = body.parts;
    if (parts.empty()) parts.push_back({"skin", 0, std::uint32_t(body.indices.size())});
    // Skin under clothing (ADR-0770) stays in the Body but is not exported.
    for (BodyPart& part : parts)
        if (part.hidden) part.index_count = 0;
    std::vector<int> part_ia;
    for (const BodyPart& part : parts) {
        if (part.index_count == 0) {
            part_ia.push_back(-1);
            continue;
        }
        const std::size_t first = std::min<std::size_t>(part.first_index, body.indices.size());
        const std::size_t count = std::min<std::size_t>(part.index_count, body.indices.size() - first);
        if (wide) {
            const int iv = w.view(body.indices.data() + first, count * 4, 34963);
            part_ia.push_back(w.accessor(iv, 5125, count, "SCALAR"));
        } else {
            std::vector<std::uint16_t> i16(count);
            std::transform(body.indices.begin() + std::ptrdiff_t(first), body.indices.begin() + std::ptrdiff_t(first + count),
                           i16.begin(), [](std::uint32_t i) { return static_cast<std::uint16_t>(i); }); // < 65536: `wide` is false
            const int iv = w.view(i16.data(), i16.size() * 2, 34963);
            part_ia.push_back(w.accessor(iv, 5123, i16.size(), "SCALAR"));
        }
    }

    // Inverse bind matrices (column-major) from the rigid rest transforms.
    std::vector<float> ibm(body.joints.size() * 16);
    for (std::size_t j = 0; j < body.joints.size(); ++j) {
        const math::Quat qi = body.joints[j].world_rotation.conjugate();
        const math::Vec3 t = qi.rotate(body.joints[j].world_position) * -1.0f;
        const math::Vec3 cx = qi.rotate({1, 0, 0}), cy = qi.rotate({0, 1, 0}), cz = qi.rotate({0, 0, 1});
        const float m[16] = {cx.x, cx.y, cx.z, 0, cy.x, cy.y, cy.z, 0, cz.x, cz.y, cz.z, 0, t.x, t.y, t.z, 1};
        std::memcpy(ibm.data() + j * 16, m, sizeof m);
    }
    const int bv = w.view(ibm.data(), ibm.size() * 4);
    const int ba = w.accessor(bv, 5126, body.joints.size(), "MAT4");

    // Nodes: 0 = character root, 1 = mesh, 2.. = joints.
    Value nodes = Value::array();
    Value root = Value::object();
    root.set("name", base);
    Value kids = Value::array();
    // The skinned mesh node sits at the scene root beside the character root: glTF ignores parent
    // transforms on skinned meshes (validator NODE_SKINNED_MESH_NON_ROOT).
    for (std::size_t j = 0; j < body.joints.size(); ++j)
        if (body.joints[j].parent < 0) kids.push(std::uint64_t(2 + j));
    const std::size_t socket0 = 2 + body.joints.size(); // sockets follow the joints
    for (std::size_t k = 0; k < body.sockets.size(); ++k)
        if (body.sockets[k].parent < 0) kids.push(std::uint64_t(socket0 + k));
    root.set("children", std::move(kids));
    nodes.push(std::move(root));
    Value meshnode = Value::object();
    meshnode.set("name", base + "_Body");
    meshnode.set("mesh", 0);
    meshnode.set("skin", 0);
    // Baked LODs (ADR-0620) as MSFT_lod: one extra node per level after the sockets, outside the
    // scene, each instancing its own mesh with the same skin. Viewers without it show LOD0.
    const std::size_t lod_node0 = socket0 + body.sockets.size();
    if (!body.lods.empty()) {
        Value ids = Value::array(), coverage = Value::array();
        for (std::size_t l = 0; l < body.lods.size(); ++l) {
            ids.push(std::uint64_t(lod_node0 + l));
            coverage.push(double(body.lods[l].screen_coverage));
        }
        coverage.push(0.0); // the last level stays down to nothing
        Value ext = Value::object(), msft = Value::object(), extras = Value::object();
        msft.set("ids", std::move(ids));
        ext.set("MSFT_lod", std::move(msft));
        meshnode.set("extensions", std::move(ext));
        extras.set("MSFT_screencoverage", std::move(coverage)); // minimum coverage of LOD0, LOD1, ...
        meshnode.set("extras", std::move(extras));
    }
    nodes.push(std::move(meshnode));
    std::map<std::string, int, std::less<>> by_name;
    for (std::size_t j = 0; j < body.joints.size(); ++j) {
        const Joint& J = body.joints[j];
        Value n = Value::object();
        n.set("name", J.name);
        const math::Vec3 t = shown ? shown->translation[j] : J.translation;
        const math::Quat q = shown ? shown->rotation[j] : J.rotation;
        n.set("translation", vec({t.x, t.y, t.z}));
        n.set("rotation", vec({q.x, q.y, q.z, q.w}));
        Value ch = Value::array();
        for (std::size_t c = 0; c < body.joints.size(); ++c)
            if (body.joints[c].parent == int(j)) ch.push(std::uint64_t(2 + c));
        for (std::size_t k = 0; k < body.sockets.size(); ++k)
            if (body.sockets[k].parent == int(j)) ch.push(std::uint64_t(socket0 + k));
        if (ch.size()) n.set("children", std::move(ch));
        nodes.push(std::move(n));
        by_name[J.name] = int(2 + j);
    }
    for (const Socket& sock : body.sockets) {
        Value n = Value::object();
        n.set("name", sock.name);
        n.set("translation", vec({sock.translation.x, sock.translation.y, sock.translation.z}));
        n.set("rotation", vec({sock.rotation.x, sock.rotation.y, sock.rotation.z, sock.rotation.w}));
        nodes.push(std::move(n));
    }
    for (std::size_t l = 0; l < body.lods.size(); ++l) {
        Value n = Value::object();
        n.set("name", base + "_Body_LOD" + std::to_string(l + 1));
        n.set("mesh", std::uint64_t(1 + l));
        n.set("skin", 0);
        // The level's measured error in metres (ADR-1369): Gamut's importer uses it to pick the level.
        Value extras = Value::object();
        extras.set("gamut_lod_error", double(body.lods[l].max_error));
        n.set("extras", std::move(extras));
        nodes.push(std::move(n));
    }

    // Clips from a starter character, matched by joint name. Translation keys keep their motion
    // relative to the source's rest pose, scaled by the hip-height ratio.
    Value animations = Value::array();
    SourceGlb src;
    if (!clips_from.empty() && read_glb(clips_from, src) && src.doc.find("animations")) {
        const Value& snodes = src.doc["nodes"];
        float src_hips = 0, dst_hips = 0;
        for (std::size_t i = 0; i < snodes.size(); ++i)
            if (snodes[i]["name"].as_string_or("") == "Hips") src_hips = snodes[i]["translation"][1].as_float();
        for (const Joint& J : body.joints)
            if (J.name == "Hips") dst_hips = J.translation.y;
        const float ratio = src_hips > 1e-4f ? dst_hips / src_hips : 1.0f;
        const Value& anims = src.doc["animations"];
        for (std::size_t a = 0; a < anims.size(); ++a) {
            const Value& A = anims[a];
            Value out = Value::object();
            out.set("name", A["name"].as_string_or("Clip"));
            Value samplers = Value::array(), channels = Value::array();
            const Value& ss = A["samplers"];
            const Value& cs = A["channels"];
            for (std::size_t c = 0; c < cs.size(); ++c) {
                const Value& C = cs[c];
                const std::int64_t node = C["target"]["node"].as_int(-1);
                if (node < 0 || std::size_t(node) >= snodes.size()) continue;
                const auto hit = by_name.find(snodes[std::size_t(node)]["name"].as_string_or(""));
                if (hit == by_name.end()) continue;
                const std::string path = C["target"]["path"].as_string_or("");
                if (path != "rotation" && path != "translation") continue;
                const Value& S = ss[std::size_t(C["sampler"].as_int())];
                const int in = copy_accessor(src, S["input"].as_int(), w, [](float*) {});
                math::Vec3 src_rest{}, dst_rest{};
                if (path == "translation") {
                    const Value& t = snodes[std::size_t(node)]["translation"];
                    src_rest = {t[0].as_float(), t[1].as_float(), t[2].as_float()};
                    dst_rest = body.joints[std::size_t(hit->second - 2)].translation;
                }
                const int outp = copy_accessor(src, S["output"].as_int(), w, [&](float* f) {
                    f[0] = dst_rest.x + (f[0] - src_rest.x) * ratio;
                    f[1] = dst_rest.y + (f[1] - src_rest.y) * ratio;
                    f[2] = dst_rest.z + (f[2] - src_rest.z) * ratio;
                });
                if (in < 0 || outp < 0) continue;
                Value s = Value::object();
                s.set("input", in);
                s.set("output", outp);
                s.set("interpolation", S["interpolation"].as_string_or("LINEAR"));
                samplers.push(std::move(s));
                Value ch = Value::object();
                ch.set("sampler", std::uint64_t(samplers.size() - 1));
                Value tg = Value::object();
                tg.set("node", hit->second);
                tg.set("path", path);
                ch.set("target", std::move(tg));
                channels.push(std::move(ch));
            }
            if (!channels.size()) continue;
            out.set("samplers", std::move(samplers));
            out.set("channels", std::move(channels));
            animations.push(std::move(out));
        }
    }

    Value doc = Value::object();
    Value asset = Value::object();
    asset.set("version", "2.0");
    asset.set("generator", "Gamut Anatomy (ADR-0600)");
    doc.set("asset", std::move(asset));
    doc.set("scene", 0);
    Value scene = Value::object();
    Value sn = Value::array();
    sn.push(0);
    sn.push(1);
    scene.set("nodes", std::move(sn));
    Value scenes = Value::array();
    scenes.push(std::move(scene));
    doc.set("scenes", std::move(scenes));
    doc.set("nodes", std::move(nodes));
    Value attrs = Value::object();
    attrs.set("POSITION", pa);
    attrs.set("NORMAL", na);
    if (ta >= 0) attrs.set("TEXCOORD_0", ta);
    attrs.set("JOINTS_0", ja);
    attrs.set("WEIGHTS_0", wa);
    if (ja1 >= 0) {
        attrs.set("JOINTS_1", ja1);
        attrs.set("WEIGHTS_1", wa1);
    }
    // Face expressions as sparse morph targets (only the moved vertices are stored).
    Value target_names = Value::array(), target_weights = Value::array(), shared_targets = Value::array();
    const auto sparse = [&](const std::vector<std::uint32_t>& idx, const std::vector<math::Vec3>& d, bool bounds) {
        const int iv = w.view(idx.data(), idx.size() * 4);
        const int dv = w.view(d.data(), d.size() * 12);
        Value a = Value::object();
        a.set("componentType", 5126);
        a.set("count", std::uint64_t(nv));
        a.set("type", "VEC3");
        Value sp = Value::object(), si = Value::object(), sv = Value::object();
        sp.set("count", std::uint64_t(idx.size()));
        si.set("bufferView", iv);
        si.set("componentType", 5125);
        sv.set("bufferView", dv);
        sp.set("indices", std::move(si));
        sp.set("values", std::move(sv));
        a.set("sparse", std::move(sp));
        if (bounds) { // glTF requires min/max on POSITION; untouched vertices count as 0
            math::Vec3 l{0, 0, 0}, h{0, 0, 0};
            for (const auto& x : d) {
                l = math::min(l, x);
                h = math::max(h, x);
            }
            a.set("min", vec({l.x, l.y, l.z}));
            a.set("max", vec({h.x, h.y, h.z}));
        }
        w.accessors.push(std::move(a));
        return int(w.accessors.size() - 1);
    };
    std::vector<int> target_of_expression(expression_names().size(), -1); // MotionClip face channels
    if (face_shapes) {
        const std::vector<Expression> shapes = expressions(body);
        Value targets = Value::array();
        for (std::size_t k = 0; k < shapes.size(); ++k) {
            const Expression& e = shapes[k];
            if (e.indices.empty()) continue;
            if (k < target_of_expression.size()) target_of_expression[k] = int(targets.size());
            Value t = Value::object();
            t.set("POSITION", sparse(e.indices, e.position_deltas, true));
            if (e.normal_deltas.size() == e.indices.size()) t.set("NORMAL", sparse(e.indices, e.normal_deltas, false));
            targets.push(std::move(t));
            target_names.push(std::string(e.name));
            target_weights.push(double(k < face_weights.size() ? std::clamp(face_weights[k], 0.0f, 1.0f) : 0.0f));
        }
        if (targets.size()) shared_targets = std::move(targets);
    }
    // MIMIC pose correctives (ADR-0621) as one sparse morph target per pose preset
    // ("corrective_squat", ...), in the rest frame; the matching Pose_* clip drives it to 1 and
    // display_pose sets it in the default weights. Positions only (normals come from skinning).
    std::map<std::string, int, std::less<>> corrective_of;
    // ADR-1378: the exported network covers every pose, presets included.
    const std::vector<std::uint8_t> network = pose_network ? mimic::pose_network_blob(body) : std::vector<std::uint8_t>{};
    if (pose_clips && body.model == Model::Mimic && network.empty()) {
        for (const PoseInfo& info : poses()) {
            const std::optional<Pose> P = pose(body, info.id);
            std::vector<math::Vec3> off;
            if (!P || !mimic::pose_correctives(body, *P, off)) continue;
            std::vector<std::uint32_t> idx;
            std::vector<math::Vec3> d;
            for (std::size_t v = 0; v < off.size(); ++v)
                if (math::length(off[v]) > 1e-6f) {
                    idx.push_back(std::uint32_t(v));
                    d.push_back(off[v]);
                }
            if (idx.empty()) continue;
            Value t = Value::object();
            t.set("POSITION", sparse(idx, d, true));
            corrective_of[std::string(info.id)] = int(shared_targets.size());
            shared_targets.push(std::move(t));
            target_names.push("corrective_" + std::string(info.id));
            target_weights.push(info.id == display_pose ? 1.0 : 0.0);
        }
    }
    const int target_count = int(shared_targets.size());
    std::vector<float> default_weight(static_cast<std::size_t>(target_count), 0.0f);
    for (int t = 0; t < target_count; ++t) default_weight[std::size_t(t)] = float(std::as_const(target_weights)[std::size_t(t)].as_number());
    for (const auto& [id, t] : corrective_of) default_weight[std::size_t(t)] = 0.0f;

    // Pose presets as two-key constant clips (every joint's rotation, the root's translation).
    if (pose_clips) {
        const float times[2] = {0.0f, 1.0f};
        const int tv = w.view(times, sizeof times);
        const int ti = w.accessor(tv, 5126, 2, "SCALAR");
        w.accessors.as_array().back().set("min", vec({0.0}));
        w.accessors.as_array().back().set("max", vec({1.0}));
        for (const PoseInfo& info : poses()) {
            const std::optional<Pose> P = pose(body, info.id);
            if (!P) continue;
            Value samplers = Value::array(), channels = Value::array();
            const auto channel = [&](const void* data, std::size_t bytes, const char* type, std::size_t node, const char* path) {
                const int ov = w.view(data, bytes);
                const int oa = w.accessor(ov, 5126, 2, type);
                Value smp = Value::object();
                smp.set("input", ti);
                smp.set("output", oa);
                smp.set("interpolation", "LINEAR");
                samplers.push(std::move(smp));
                Value ch = Value::object();
                ch.set("sampler", std::uint64_t(samplers.size() - 1));
                Value tg = Value::object();
                tg.set("node", std::uint64_t(node));
                tg.set("path", path);
                ch.set("target", std::move(tg));
                channels.push(std::move(ch));
            };
            for (std::size_t j = 0; j < body.joints.size(); ++j) {
                const math::Quat q = P->rotation[j];
                const float r[8] = {q.x, q.y, q.z, q.w, q.x, q.y, q.z, q.w};
                channel(r, sizeof r, "VEC4", 2 + j, "rotation");
                if (body.joints[j].parent < 0) {
                    const math::Vec3 t = P->translation[j];
                    const float tr[6] = {t.x, t.y, t.z, t.x, t.y, t.z};
                    channel(tr, sizeof tr, "VEC3", 2 + j, "translation");
                }
            }
            if (const auto c = corrective_of.find(std::string(info.id)); c != corrective_of.end()) {
                // ADR-0621: the clip also sets the morph weights (default mix, this pose's
                // corrective at 1) on the body node and every LOD node.
                std::vector<float> wts(std::size_t(target_count) * 2);
                for (int t = 0; t < target_count; ++t) wts[std::size_t(t)] = wts[std::size_t(target_count + t)] = default_weight[std::size_t(t)];
                wts[std::size_t(c->second)] = wts[std::size_t(target_count + c->second)] = 1.0f;
                const int ov = w.view(wts.data(), wts.size() * 4);
                const int oa = w.accessor(ov, 5126, wts.size(), "SCALAR");
                Value smp = Value::object();
                smp.set("input", ti);
                smp.set("output", oa);
                smp.set("interpolation", "LINEAR");
                samplers.push(std::move(smp));
                const std::uint64_t si = samplers.size() - 1;
                for (std::size_t l = 0; l <= body.lods.size(); ++l) {
                    Value ch = Value::object(), tg = Value::object();
                    ch.set("sampler", si);
                    tg.set("node", std::uint64_t(l == 0 ? 1 : lod_node0 + l - 1));
                    tg.set("path", "weights");
                    ch.set("target", std::move(tg));
                    channels.push(std::move(ch));
                }
            }
            Value out = Value::object();
            out.set("name", pose_clip_name(info.id));
            out.set("samplers", std::move(samplers));
            out.set("channels", std::move(channels));
            animations.push(std::move(out));
        }
    }

    // Sampled clips (MIMIC Capture, ADR-0623): one LINEAR channel per joint rotation, the root's
    // translation and, with face channels, the morph weights on the body and every LOD node.
    for (std::size_t m = 0; m < motion.size(); ++m) {
        const MotionClip& clip = motion[m];
        const std::size_t F = clip.times.size();
        const std::size_t J = body.joints.size();
        const std::size_t E = expression_names().size();
        if (F == 0) continue;
        const bool joints = clip.rotations.size() == F * J;
        const bool moves_root = clip.root_translation.size() == F;
        const bool moves_joints = clip.translations.size() == F * J;
        const bool face = clip.face_weights.size() == F * E && target_count > 0;
        const bool trajectory = clip.has_trajectory();
        if (!joints && !moves_root && !moves_joints && !face && !trajectory) continue;
        const int tv = w.view(clip.times.data(), F * 4);
        const int ti = w.accessor(tv, 5126, F, "SCALAR");
        w.accessors.as_array().back().set("min", vec({double(clip.times.front())}));
        w.accessors.as_array().back().set("max", vec({double(clip.times.back())}));
        Value samplers = Value::array(), channels = Value::array();
        const auto sampler = [&](const void* data, std::size_t bytes, std::size_t count, const char* type) {
            const int ov = w.view(data, bytes);
            const int oa = w.accessor(ov, 5126, count, type);
            Value smp = Value::object();
            smp.set("input", ti);
            smp.set("output", oa);
            smp.set("interpolation", "LINEAR");
            samplers.push(std::move(smp));
            return std::uint64_t(samplers.size() - 1);
        };
        const auto channel = [&](std::uint64_t si, std::size_t node, const char* path) {
            Value ch = Value::object(), tg = Value::object();
            ch.set("sampler", si);
            tg.set("node", std::uint64_t(node));
            tg.set("path", path);
            ch.set("target", std::move(tg));
            channels.push(std::move(ch));
        };
        std::vector<float> buf;
        const bool keyed_only = clip.keyed.size() == J;
        for (std::size_t j = 0; joints && j < J; ++j) {
            if (keyed_only && !clip.keyed[j]) continue;
            buf.resize(F * 4);
            math::Quat prev{};
            for (std::size_t f = 0; f < F; ++f) {
                math::Quat q = clip.rotations[f * J + j];
                // Keep consecutive keys in one hemisphere so LINEAR interpolation takes the short way.
                if (f > 0 && q.x * prev.x + q.y * prev.y + q.z * prev.z + q.w * prev.w < 0) q = {-q.x, -q.y, -q.z, -q.w};
                prev = q;
                buf[f * 4 + 0] = q.x;
                buf[f * 4 + 1] = q.y;
                buf[f * 4 + 2] = q.z;
                buf[f * 4 + 3] = q.w;
            }
            channel(sampler(buf.data(), buf.size() * 4, F, "VEC4"), 2 + j, "rotation");
        }
        if (moves_root) {
            for (std::size_t j = 0; j < J; ++j) {
                if (body.joints[j].parent >= 0) continue;
                buf.resize(F * 3);
                for (std::size_t f = 0; f < F; ++f) {
                    buf[f * 3 + 0] = clip.root_translation[f].x;
                    buf[f * 3 + 1] = clip.root_translation[f].y;
                    buf[f * 3 + 2] = clip.root_translation[f].z;
                }
                channel(sampler(buf.data(), buf.size() * 4, F, "VEC3"), 2 + j, "translation");
            }
        }
        // Moving joints other than the root (ADR-1752: soft-tissue jiggle joints).
        if (clip.translations.size() == F * J) {
            for (std::size_t j = 0; j < J; ++j) {
                if (body.joints[j].parent < 0) continue;
                bool moves = false;
                for (std::size_t f = 0; f < F && !moves; ++f)
                    moves = math::length(clip.translations[f * J + j] - body.joints[j].translation) > 1e-6f;
                if (!moves) continue;
                buf.resize(F * 3);
                for (std::size_t f = 0; f < F; ++f) {
                    buf[f * 3 + 0] = clip.translations[f * J + j].x;
                    buf[f * 3 + 1] = clip.translations[f * J + j].y;
                    buf[f * 3 + 2] = clip.translations[f * J + j].z;
                }
                channel(sampler(buf.data(), buf.size() * 4, F, "VEC3"), 2 + j, "translation");
            }
        }
        if (trajectory) {
            // ADR-1161: the floor trajectory moves and turns the character root (node 0), the
            // parent of the root joint, so `root_motion` takes clean travel from it.
            buf.resize(F * 3);
            for (std::size_t f = 0; f < F; ++f) {
                buf[f * 3 + 0] = clip.trajectory[f].x;
                buf[f * 3 + 1] = clip.trajectory[f].y;
                buf[f * 3 + 2] = clip.trajectory[f].z;
            }
            channel(sampler(buf.data(), buf.size() * 4, F, "VEC3"), 0, "translation");
            buf.resize(F * 4);
            for (std::size_t f = 0; f < F; ++f) {
                // A continuous heading gives continuous keys (no hemisphere flips between frames).
                const float half = 0.5f * clip.trajectory_yaw[f];
                buf[f * 4 + 0] = 0;
                buf[f * 4 + 1] = std::sin(half);
                buf[f * 4 + 2] = 0;
                buf[f * 4 + 3] = std::cos(half);
            }
            channel(sampler(buf.data(), buf.size() * 4, F, "VEC4"), 0, "rotation");
        }
        if (face) {
            const std::size_t T = std::size_t(target_count);
            buf.assign(F * T, 0.0f);
            for (std::size_t f = 0; f < F; ++f) {
                for (std::size_t t = 0; t < T; ++t) buf[f * T + t] = default_weight[t];
                for (std::size_t e = 0; e < E; ++e)
                    if (target_of_expression[e] >= 0) buf[f * T + std::size_t(target_of_expression[e])] = clip.face_weights[f * E + e];
            }
            const std::uint64_t si = sampler(buf.data(), buf.size() * 4, F * T, "SCALAR");
            for (std::size_t l = 0; l <= body.lods.size(); ++l) channel(si, l == 0 ? 1 : lod_node0 + l - 1, "weights");
        }
        Value out = Value::object();
        out.set("name", clip.name.empty() ? "Capture_" + std::to_string(m + 1) : clip.name);
        out.set("samplers", std::move(samplers));
        out.set("channels", std::move(channels));
        animations.push(std::move(out));
    }

    // glTF: every primitive of a mesh has the same morph targets, so each part repeats them.
    Value prims = Value::array();
    for (std::size_t k = 0; k < parts.size(); ++k) {
        if (parts[k].index_count == 0) continue;
        Value prim = Value::object();
        prim.set("attributes", attrs);
        prim.set("indices", part_ia[k]);
        prim.set("material", std::uint64_t(k));
        if (shared_targets.size()) prim.set("targets", shared_targets);
        prims.push(std::move(prim));
    }
    Value mesh = Value::object();
    mesh.set("name", base + "_Body");
    mesh.set("primitives", std::move(prims));
    if (target_names.size()) {
        mesh.set("weights", std::move(target_weights));
        Value extras = Value::object();
        extras.set("targetNames", std::move(target_names)); // read by cgltf, Blender and Gamut's importer
        mesh.set("extras", std::move(extras));
    }
    if (!network.empty()) {
        Value ext = Value::object(), pc = Value::object();
        pc.set("bufferView", w.view(network.data(), network.size()));
        ext.set("GAMUT_pose_correctives", std::move(pc));
        mesh.set("extensions", std::move(ext));
    }
    Value meshes = Value::array();
    meshes.push(std::move(mesh));
    // LOD meshes share every vertex attribute and morph target with LOD0; only the indices differ.
    for (std::size_t l = 0; l < body.lods.size(); ++l) {
        const BodyLod& lod = body.lods[l];
        Value lprims = Value::array();
        for (std::size_t k = 0; k < parts.size() && k < lod.parts.size(); ++k) {
            const std::size_t first = std::min<std::size_t>(lod.parts[k][0], lod.indices.size());
            const std::size_t count = std::min<std::size_t>(lod.parts[k][1], lod.indices.size() - first);
            if (count == 0 || parts[k].index_count == 0) continue;
            int ia;
            if (wide) {
                ia = w.accessor(w.view(lod.indices.data() + first, count * 4, 34963), 5125, count, "SCALAR");
            } else {
                std::vector<std::uint16_t> i16(count);
                for (std::size_t i = 0; i < count; ++i) i16[i] = static_cast<std::uint16_t>(lod.indices[first + i]);
                ia = w.accessor(w.view(i16.data(), i16.size() * 2, 34963), 5123, count, "SCALAR");
            }
            Value prim = Value::object();
            prim.set("attributes", attrs);
            prim.set("indices", ia);
            prim.set("material", std::uint64_t(k));
            if (shared_targets.size()) prim.set("targets", shared_targets);
            lprims.push(std::move(prim));
        }
        Value lm = Value::object();
        lm.set("name", base + "_Body_LOD" + std::to_string(l + 1));
        lm.set("primitives", std::move(lprims));
        if (meshes[0].find("weights")) lm.set("weights", meshes[0]["weights"]);
        if (meshes[0].find("extras")) lm.set("extras", meshes[0]["extras"]);
        meshes.push(std::move(lm));
    }
    doc.set("meshes", std::move(meshes));
    Value mats = Value::array();
    // MIMIC material profiles (ADR-0619) as the glTF extensions Gamut's importer reads: diffuse
    // transmission (light through skin, teeth and mouth tissue, imported as subsurface) and
    // clearcoat (the wet film on the cornea, tear line, caruncle, teeth and tongue). Factors only.
    bool used_coat = false, used_transmission = false, used_aniso = false, used_sheen = false, used_refraction = false;
    const auto profile = [&](std::string_view part_name, Value& mat) {
        if (body.model != Model::Mimic) return;
        // Scalp hair cards (ADR-0622): strands run along the card's v, a quarter turn from the
        // UV tangent, so the highlight stretches across them as on real hair.
        // Garments (ADR-0770): cloth sheen (KHR_materials_sheen), the soft rim light of fibres
        // standing off the surface; leather and rubber parts have none.
        if (part_name.starts_with("cloth_")) {
            if (part_name.ends_with("_sole") || part_name.find("leather") != std::string_view::npos) return;
            Value sh = Value::object();
            sh.set("sheenColorFactor", vec({0.35f, 0.35f, 0.35f}));
            sh.set("sheenRoughnessFactor", 0.55);
            Value ext = Value::object();
            ext.set("KHR_materials_sheen", std::move(sh));
            mat.set("extensions", std::move(ext));
            used_sheen = true;
            return;
        }
        if (part_name == "hair_scalp") {
            Value an = Value::object();
            an.set("anisotropyStrength", 0.8);
            an.set("anisotropyRotation", 1.5707963);
            Value ext = Value::object();
            ext.set("KHR_materials_anisotropy", std::move(an));
            mat.set("extensions", std::move(ext));
            used_aniso = true;
            return;
        }
        struct Profile {
            std::string_view part;
            float coat, coat_rough, transmit, tr, tg, tb;
        };
        static constexpr Profile kProfiles[] = {
            {"skin", 0, 0, 0.32f, 1.0f, 0.36f, 0.24f},          // as the starter characters (ADR-0587)
            {"eye_sclera", 0.6f, 0.05f, 0.20f, 1.0f, 0.62f, 0.56f},
            {"eye_cornea", 1.0f, 0.02f, 0, 0, 0, 0},
            {"eye_tearline", 1.0f, 0.02f, 0, 0, 0, 0},
            {"eye_caruncle", 0.5f, 0.08f, 0.30f, 1.0f, 0.42f, 0.38f},
            {"mouth_bag", 0.4f, 0.20f, 0.25f, 1.0f, 0.30f, 0.26f},
            {"teeth_upper", 0.3f, 0.10f, 0.15f, 1.0f, 0.90f, 0.72f},
            {"teeth_lower", 0.3f, 0.10f, 0.15f, 1.0f, 0.90f, 0.72f},
            {"gum_upper", 0.5f, 0.12f, 0.30f, 1.0f, 0.35f, 0.30f},
            {"gum_lower", 0.5f, 0.12f, 0.30f, 1.0f, 0.35f, 0.30f},
            {"tongue", 0.5f, 0.15f, 0.30f, 1.0f, 0.38f, 0.34f},
        };
        for (const Profile& q : kProfiles) {
            if (q.part != part_name) continue;
            Value ext = Value::object();
            if (q.coat > 0) {
                Value cc = Value::object();
                cc.set("clearcoatFactor", double(q.coat));
                cc.set("clearcoatRoughnessFactor", double(q.coat_rough));
                ext.set("KHR_materials_clearcoat", std::move(cc));
                used_coat = true;
            }
            if (q.transmit > 0) {
                Value dt = Value::object();
                dt.set("diffuseTransmissionFactor", double(q.transmit));
                dt.set("diffuseTransmissionColorFactor", vec({q.tr, q.tg, q.tb}));
                ext.set("KHR_materials_diffuse_transmission", std::move(dt));
                used_transmission = true;
            }
            if (part_name == "skin") {
                // ADR-1510: vellus hair (peach fuzz) as a faint, soft sheen; the baked ORM map's
                // alpha holds its density (255 = bare) for renderers that modulate it.
                Value sh = Value::object();
                sh.set("sheenColorFactor", vec({0.08f, 0.07f, 0.065f}));
                sh.set("sheenRoughnessFactor", 0.35);
                ext.set("KHR_materials_sheen", std::move(sh));
                used_sheen = true;
            }
            if (part_name == "eye_cornea") {
                // ADR-1509: a clear refracting lens (n = 1.376), so viewers that read transmission
                // bend the iris as a real cornea does; the 8 % alpha stays as the fallback.
                Value tr = Value::object();
                tr.set("transmissionFactor", 1.0);
                ext.set("KHR_materials_transmission", std::move(tr));
                Value ior = Value::object();
                ior.set("ior", 1.376);
                ext.set("KHR_materials_ior", std::move(ior));
                used_refraction = true;
            }
            mat.set("extensions", std::move(ext));
        }
    };
    for (std::size_t k = 0; k < parts.size(); ++k) {
        const BodyPart& part = parts[k];
        const bool skin = k == 0;
        const bool textured = part.base_color_texture >= 0 && std::size_t(part.base_color_texture) < body.textures.size();
        // A baked skin map carries the colour, so the flat `base_color` tint only applies untextured.
        const std::array<float, 4> c = skin && !textured
                                           ? std::array<float, 4>{base_color.x, base_color.y, base_color.z, 1.0f}
                                           : part.base_color;
        Value pbr = Value::object();
        pbr.set("baseColorFactor", vec({c[0], c[1], c[2], c[3]}));
        pbr.set("metallicFactor", double(part.metallic));
        pbr.set("roughnessFactor", skin ? 0.55 : double(part.roughness));
        Value mat = Value::object();
        if (skin) {
            mat.set("name", base + "_Skin");
        } else {
            std::string label = part.name; // "eye_sclera" -> "_EyeSclera"
            std::string pascal;
            bool up = true;
            for (const char ch : label) {
                if (ch == '_') {
                    up = true;
                    continue;
                }
                pascal += up ? char(std::toupper(static_cast<unsigned char>(ch))) : ch;
                up = false;
            }
            mat.set("name", base + "_" + pascal);
        }
        const auto tex = [&](int t) {
            Value v = Value::object();
            v.set("index", std::uint64_t(t));
            return v;
        };
        const auto valid = [&](int t) { return t >= 0 && std::size_t(t) < body.textures.size(); };
        if (valid(part.base_color_texture)) pbr.set("baseColorTexture", tex(part.base_color_texture));
        if (valid(part.orm_texture)) {
            pbr.set("metallicRoughnessTexture", tex(part.orm_texture));
            mat.set("occlusionTexture", tex(part.orm_texture));
            // Garments scale their shared fabric map by their own roughness (gloss, ADR-0771).
            pbr.set("roughnessFactor", part.name.starts_with("cloth_") ? double(part.roughness) : 1.0);
            pbr.set("metallicFactor", 1.0); // the map's B channel is 0: dielectric
        }
        if (valid(part.normal_texture)) mat.set("normalTexture", tex(part.normal_texture));
        if (part.double_sided) mat.set("doubleSided", true);
        mat.set("pbrMetallicRoughness", std::move(pbr));
        if (part.alpha_cutoff > 0.0f) {
            mat.set("alphaMode", "MASK");
            mat.set("alphaCutoff", double(part.alpha_cutoff));
        } else if (c[3] < 1.0f) mat.set("alphaMode", "BLEND");
        profile(skin ? std::string_view("skin") : std::string_view(part.name), mat);
        if (skin && body.wrinkles.ok()) { // animated wrinkle maps (ADR-0696), for a renderer to blend
            const WrinkleTextures& W = body.wrinkles;
            Value wr = Value::object(), normal = Value::array(), color = Value::array(), masks = Value::array(), regions = Value::array();
            for (std::size_t m = 0; m < 3; ++m) {
                if (valid(W.normal[m])) normal.push(std::uint64_t(W.normal[m]));
                if (valid(W.color[m])) color.push(std::uint64_t(W.color[m]));
            }
            for (const int t : W.mask)
                if (valid(t)) masks.push(std::uint64_t(t));
            for (const mimic::WrinkleRegionInfo& r : mimic::wrinkle_regions()) {
                Value reg = Value::object(), drivers = Value::object();
                reg.set("name", std::string(r.name));
                reg.set("map", std::int64_t(r.map));
                reg.set("mask", std::int64_t(r.mask_texture));
                reg.set("channel", std::int64_t(r.mask_channel));
                for (const mimic::WrinkleDriver& d : r.drivers)
                    if (!d.expression.empty()) drivers.set(std::string(d.expression), double(d.weight));
                reg.set("drivers", std::move(drivers));
                regions.push(std::move(reg));
            }
            wr.set("normal", std::move(normal)); // texture indices: WM1..WM3
            wr.set("color", std::move(color));   // CM1..CM3
            wr.set("masks", std::move(masks));   // RGBA, four regions each
            wr.set("regions", std::move(regions));
            Value extras = Value::object();
            extras.set("gamut_wrinkles", std::move(wr));
            mat.set("extras", std::move(extras));
        }
        mats.push(std::move(mat));
    }
    doc.set("materials", std::move(mats));
    if (used_coat || used_transmission || used_aniso || used_sheen || used_refraction || !body.lods.empty() ||
        !network.empty()) { // optional: viewers without them fall back
        Value used = Value::array();
        if (!body.lods.empty()) used.push("MSFT_lod");
        if (!network.empty()) used.push("GAMUT_pose_correctives");
        if (used_coat) used.push("KHR_materials_clearcoat");
        if (used_transmission) used.push("KHR_materials_diffuse_transmission");
        if (used_aniso) used.push("KHR_materials_anisotropy");
        if (used_sheen) used.push("KHR_materials_sheen");
        if (used_refraction) {
            used.push("KHR_materials_transmission");
            used.push("KHR_materials_ior");
        }
        doc.set("extensionsUsed", std::move(used));
    }
    if (!body.textures.empty()) {
        Value images = Value::array(), textures = Value::array(), samplers = Value::array();
        Value sampler = Value::object();
        sampler.set("magFilter", 9729);
        sampler.set("minFilter", 9987);
        samplers.push(std::move(sampler));
        for (std::size_t t = 0; t < body.textures.size(); ++t) {
            const Texture& x = body.textures[t];
            Value img = Value::object();
            img.set("name", base + "_" + x.name);
            img.set("mimeType", "image/png");
            const std::vector<std::uint8_t> png = encode_png(x);
            img.set("bufferView", w.view(png.data(), png.size()));
            images.push(std::move(img));
            Value tx = Value::object();
            tx.set("source", std::uint64_t(t));
            tx.set("sampler", 0);
            textures.push(std::move(tx));
        }
        doc.set("samplers", std::move(samplers));
        doc.set("images", std::move(images));
        doc.set("textures", std::move(textures));
    }
    Value skin = Value::object();
    skin.set("inverseBindMatrices", ba);
    Value joints = Value::array();
    for (std::size_t j = 0; j < body.joints.size(); ++j) joints.push(std::uint64_t(2 + j));
    skin.set("joints", std::move(joints));
    for (std::size_t j = 0; j < body.joints.size(); ++j)
        if (body.joints[j].parent < 0) {
            skin.set("skeleton", std::uint64_t(2 + j));
            break;
        }
    Value skins = Value::array();
    skins.push(std::move(skin));
    doc.set("skins", std::move(skins));
    if (animations.size()) doc.set("animations", std::move(animations));
    doc.set("accessors", std::move(w.accessors));
    doc.set("bufferViews", std::move(w.views));
    while (w.bin.size() % 4) w.bin.push_back(0);
    Value buffer = Value::object();
    buffer.set("byteLength", std::uint64_t(w.bin.size()));
    Value buffers = Value::array();
    buffers.push(std::move(buffer));
    doc.set("buffers", std::move(buffers));

    std::string text = json::stringify(doc, false);
    while (text.size() % 4) text.push_back(' ');
    std::vector<std::uint8_t> out;
    out.reserve(28 + text.size() + w.bin.size());
    auto u32 = [&](std::uint32_t v) {
        for (int i = 0; i < 4; ++i) out.push_back(std::uint8_t(v >> (8 * i)));
    };
    out.insert(out.end(), {'g', 'l', 'T', 'F'});
    u32(2);
    u32(std::uint32_t(28 + text.size() + w.bin.size()));
    u32(std::uint32_t(text.size()));
    u32(0x4E4F534Au);
    out.insert(out.end(), text.begin(), text.end());
    u32(std::uint32_t(w.bin.size()));
    u32(0x004E4942u);
    out.insert(out.end(), w.bin.begin(), w.bin.end());
    return out;
}

// ---- Clips read back from a GLB (ADR-1750) ----------------------------------------------------

namespace {

// One float accessor as tightly packed floats (empty when it is not float data or is out of range).
std::vector<float> read_floats(const SourceGlb& src, std::int64_t index, std::size_t& width) {
    width = 0;
    const Value& accs = src.doc["accessors"];
    if (index < 0 || std::size_t(index) >= accs.size()) return {};
    const Value& a = accs[std::size_t(index)];
    const Value& views = src.doc["bufferViews"];
    const std::int64_t vi = a["bufferView"].as_int(-1);
    if (vi < 0 || std::size_t(vi) >= views.size() || a["componentType"].as_int() != 5126) return {};
    const Value& v = views[std::size_t(vi)];
    const std::size_t wdt = type_width(a["type"].as_string_or("SCALAR"));
    const std::size_t elem = 4 * wdt;
    const std::int64_t count_i = a["count"].as_int(), stride_i = v.find("byteStride") ? v["byteStride"].as_int() : std::int64_t(elem),
                       view_off = v["byteOffset"].as_int(), acc_off = a["byteOffset"].as_int();
    if (elem == 0 || count_i <= 0 || count_i > (1 << 24) || stride_i < std::int64_t(elem) || view_off < 0 || acc_off < 0) return {};
    const std::uint64_t size = src.bin.size(), count = std::uint64_t(count_i), stride = std::uint64_t(stride_i);
    if (std::uint64_t(view_off) > size || std::uint64_t(acc_off) > size - std::uint64_t(view_off)) return {};
    const std::uint64_t off = std::uint64_t(view_off) + std::uint64_t(acc_off);
    if (elem > size - off || count - 1 > (size - off - elem) / stride) return {};
    std::vector<float> out(wdt * count);
    for (std::size_t i = 0; i < count; ++i) std::memcpy(out.data() + i * wdt, src.bin.data() + off + i * stride, elem);
    for (const float f : out)
        if (!std::isfinite(f)) return {};
    width = wdt;
    return out;
}

// The keyframe pair around `t` in ascending `times` and the blend between them.
void bracket(const std::vector<float>& times, float t, std::size_t& a, std::size_t& b, float& u) {
    const auto it = std::upper_bound(times.begin(), times.end(), t);
    if (it == times.begin()) {
        a = b = 0, u = 0;
    } else if (it == times.end()) {
        a = b = times.size() - 1, u = 0;
    } else {
        b = std::size_t(it - times.begin());
        a = b - 1;
        const float span = times[b] - times[a];
        u = span > 0 ? (t - times[a]) / span : 0.0f;
    }
}

} // namespace

std::vector<MotionClip> read_clips(const Body& body, std::span<const std::uint8_t> glb, float fps,
                                   std::span<const std::string_view> names) {
    std::vector<MotionClip> out;
    SourceGlb src;
    if (!read_glb(glb, src) || !src.doc.find("animations") || body.joints.empty()) return out;
    fps = std::isfinite(fps) ? std::clamp(fps, 1.0f, 240.0f) : 30.0f;
    const std::size_t J = body.joints.size();
    std::map<std::string, std::size_t, std::less<>> by_name;
    for (std::size_t j = 0; j < J; ++j) by_name.emplace(body.joints[j].name, j);
    const Value& snodes = src.doc["nodes"];
    // Translation keys keep their motion relative to the source's rest, scaled by the hip-height
    // ratio, as write_glb does when it copies the clips.
    float src_hips = 0, dst_hips = 0;
    for (std::size_t i = 0; i < snodes.size(); ++i)
        if (snodes[i]["name"].as_string_or("") == "Hips") src_hips = snodes[i]["translation"][1].as_float();
    for (const Joint& jt : body.joints)
        if (jt.name == "Hips") dst_hips = jt.translation.y;
    const float ratio = src_hips > 1e-4f && dst_hips > 0 ? dst_hips / src_hips : 1.0f;
    const Value& anims = src.doc["animations"];
    for (std::size_t a = 0; a < anims.size(); ++a) {
        const Value& A = anims[a];
        const std::string name = A["name"].as_string_or("Clip");
        if (!names.empty() && std::find(names.begin(), names.end(), std::string_view(name)) == names.end()) continue;
        struct Track {
            std::size_t joint;
            bool rotation;
            bool step;
            std::vector<float> times, values;
            math::Vec3 src_rest, dst_rest;
        };
        std::vector<Track> tracks;
        float length = 0;
        const Value& ss = A["samplers"];
        const Value& cs = A["channels"];
        for (std::size_t c = 0; c < cs.size(); ++c) {
            const Value& C = cs[c];
            const std::int64_t node = C["target"]["node"].as_int(-1);
            if (node < 0 || std::size_t(node) >= snodes.size()) continue;
            const auto hit = by_name.find(snodes[std::size_t(node)]["name"].as_string_or(""));
            if (hit == by_name.end()) continue;
            const std::string path = C["target"]["path"].as_string_or("");
            const bool rot = path == "rotation";
            if (!rot && path != "translation") continue;
            // Only the root joint carries translation in a MotionClip.
            if (!rot && body.joints[hit->second].parent >= 0) continue;
            const std::int64_t si = C["sampler"].as_int(-1);
            if (si < 0 || std::size_t(si) >= ss.size()) continue;
            const Value& S = ss[std::size_t(si)];
            const std::string interp = S["interpolation"].as_string_or("LINEAR");
            std::size_t wi = 0, wo = 0;
            Track t{hit->second, rot, interp == "STEP", read_floats(src, S["input"].as_int(-1), wi),
                    read_floats(src, S["output"].as_int(-1), wo), {}, {}};
            const std::size_t want = rot ? 4 : 3;
            if (wi != 1 || wo != want || t.times.empty()) continue;
            if (interp == "CUBICSPLINE") { // in-tangent, value, out-tangent: keep the values
                if (t.values.size() != t.times.size() * 3 * want) continue;
                std::vector<float> v(t.times.size() * want);
                for (std::size_t k = 0; k < t.times.size(); ++k)
                    std::copy_n(t.values.begin() + std::ptrdiff_t((3 * k + 1) * want), want, v.begin() + std::ptrdiff_t(k * want));
                t.values = std::move(v);
            }
            if (t.values.size() != t.times.size() * want || !std::is_sorted(t.times.begin(), t.times.end())) continue;
            if (!rot) {
                const Value& tr = snodes[std::size_t(node)]["translation"];
                t.src_rest = {tr[0].as_float(), tr[1].as_float(), tr[2].as_float()};
                t.dst_rest = body.joints[hit->second].translation;
            }
            length = std::max(length, t.times.back());
            tracks.push_back(std::move(t));
        }
        if (tracks.empty()) continue;
        MotionClip clip;
        clip.name = name;
        const std::size_t frames = std::size_t(std::lround(length * fps)) + 1;
        clip.times.resize(frames);
        clip.rotations.resize(frames * J);
        clip.keyed.assign(J, 0);
        for (const Track& t : tracks) clip.keyed[t.joint] = 1;
        bool moves_root = false;
        for (const Track& t : tracks) moves_root |= !t.rotation;
        if (moves_root) clip.root_translation.resize(frames);
        std::size_t root = 0;
        while (root < J && body.joints[root].parent >= 0) ++root;
        for (std::size_t f = 0; f < frames; ++f) {
            const float time = std::min(length, float(f) / fps);
            clip.times[f] = time;
            for (std::size_t j = 0; j < J; ++j) clip.rotations[f * J + j] = body.joints[j].rotation;
            if (moves_root && root < J) clip.root_translation[f] = body.joints[root].translation;
            for (const Track& t : tracks) {
                std::size_t i0 = 0, i1 = 0;
                float u = 0;
                bracket(t.times, time, i0, i1, u);
                if (t.step) u = 0;
                if (t.rotation) {
                    const float* p = t.values.data() + i0 * 4;
                    const float* q = t.values.data() + i1 * 4;
                    const math::Quat qa = math::normalize(math::Quat{p[0], p[1], p[2], p[3]});
                    const math::Quat qb = math::normalize(math::Quat{q[0], q[1], q[2], q[3]});
                    clip.rotations[f * J + t.joint] = math::normalize(math::slerp(qa, qb, u));
                } else {
                    const float* p = t.values.data() + i0 * 3;
                    const float* q = t.values.data() + i1 * 3;
                    const math::Vec3 v{p[0] + (q[0] - p[0]) * u, p[1] + (q[1] - p[1]) * u, p[2] + (q[2] - p[2]) * u};
                    clip.root_translation[f] = t.dst_rest + (v - t.src_rest) * ratio;
                }
            }
        }
        out.push_back(std::move(clip));
    }
    return out;
}

} // namespace gamut::anatomy
