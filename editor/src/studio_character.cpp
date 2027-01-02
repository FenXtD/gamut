// SPDX-License-Identifier: Apache-2.0
// Character Creator panel: shapes Gamut Anatomy bodies (ADR-0600) inside the Studio. The layout
// follows Humanoit's body panel: grouped sliders (Body, Torso, Legs, Arms, Head) with a filter,
// a reset arrow on every edited slider, presets and a random button. Saving writes the
// parameters as `characters/<name>.gbody` (plain "id value" text) next to the generated, rigged
// `characters/<name>.glb`, which carries the starter clips, so the result animates at once.
// MakeHuman `.mhm` files still import through the asset database (ADR-0431) and `gamut human`.
// The model switch at the top picks the mannequin or MIMIC Human (ADR-0610): MIMIC designs use
// its presets, measurement sliders, identity components, skin look and scalp hair, and save as a
// "model mimic" .gbody with look / hair lines (ADR-0626).
#include "gamut/editor/editor.hpp"
#include "gamut/editor/character_save.hpp"
#include "widgets.hpp"

#include "gamut/anatomy/anatomy.hpp"
#include "gamut/anatomy/gnm_head.hpp"
#include "gamut/anatomy/mimic.hpp"
#include "gamut/anatomy/mimic_fit.hpp"
#include "gamut/animation/expression.hpp"
#include "gamut/animation/eyes.hpp"
#include "gamut/assets/model_file.hpp"
#include "gamut/assets/database.hpp"
#include "gamut/core/fs.hpp"
#include "gamut/gameplay/gameplay.hpp"
#include "gamut/groom/hairstyle.hpp"
#include "gamut/groom/mimic.hpp"
#include "gamut/core/json.hpp"
#include "gamut/project/characters.hpp"
#include "gamut/runtime/scene_view.hpp"
#include "gamut/ui/ui.hpp"

#include <imgui.h>
#include <imgui_stdlib.h>

#include <algorithm>
#include <chrono>
#include <array>
#include <cstdlib>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <format>
#include <future>
#include <memory>
#include <optional>
#include <ranges>
#include <span>
#include <random>
#include <string>
#include <string_view>
#include <vector>

namespace gamut::editor {

using namespace scene;

namespace {

struct Swatch {
    const char* name;
    math::Vec3 color; // linear
};

// Skin tones from light to deep, plus the neutral mannequin grey.
const Swatch kSwatches[] = {
    {"Mannequin", {0.62f, 0.60f, 0.58f}}, {"Porcelain", {0.80f, 0.62f, 0.52f}}, {"Light", {0.72f, 0.50f, 0.38f}},
    {"Medium", {0.56f, 0.36f, 0.24f}},    {"Tan", {0.42f, 0.25f, 0.15f}},       {"Brown", {0.26f, 0.14f, 0.08f}},
    {"Deep", {0.13f, 0.07f, 0.045f}},
};

constexpr const char* kGroups[] = {"Body", "Torso", "Legs", "Arms", "Head", "Face"};

enum class CreatorModel : int { Mannequin, Mimic };

struct CreatorState {
    CreatorModel model{CreatorModel::Mannequin};
    anatomy::mimic::Design design;
    anatomy::mimic::Look look;
    bool randomize_look{true};    // Randomize also draws a look (ADR-0632)
    anatomy::mimic::HeritageMix heritage; // the Heritage card's mix, sex and person seed (ADR-0792)
    bool preview_textures{false}; // bake small maps for the preview (about 0.2 s per change)
    bool lods{false};             // save with baked LODs (MSFT_lod)
    // ADR-2629: save the scalp hair as a simulated strand groom (assets/hair/<name>.vgroom) on a bald
    // model instead of as cards in the model; Save & Place puts a Groom drawing it on the character.
    bool strand_hair{false};
    // What the MIMIC preview body was built from; hair and maps only follow on release.
    std::optional<anatomy::mimic::Design> mimic_for;
    std::optional<anatomy::mimic::Look> mimic_look_for;
    bool mimic_dressed{false};               // the preview body wears the look's hair and (preview) maps
    // The last dressed preview body (ADR-1385): while a body slider is held its scalp hair is
    // carried onto the reshaped body (mimic::carry_hair, about 30 ms) instead of being dropped.
    std::shared_ptr<const anatomy::Body> mimic_hair_from;
    std::optional<CreatorModel> built_model; // which model the cached preview body is
    // MIMIC preview bodies are built on a worker (ADR-2634): a quick body takes about 80 ms and a
    // dressed one 0.3-0.6 s on a 2-core machine, which must not stall the Studio. One build runs at
    // a time; the newest request waits behind it and older waiting ones are dropped.
    struct MimicBuild {
        anatomy::mimic::Design design;
        anatomy::mimic::Look look;
        bool dressed{false}, textures{false};
        std::shared_ptr<const anatomy::Body> hair_from; // quick builds: carry this body's hair
        // Results.
        anatomy::Body body;
        std::vector<std::uint32_t> indices, colors;
        std::shared_ptr<const anatomy::Body> dressed_hair; // dressed builds that wear hair
        std::size_t issues{0};
        anatomy::Measurements measurements;
        double ms{0};
    };
    std::future<MimicBuild> mimic_job;
    std::optional<MimicBuild> mimic_pending;
    anatomy::BodyParams params;
    std::string name{"Hero"};
    std::string filter;
    // GNM head card (ADR-1361, ADR-2630): the semantic sampler's population and seed.
    int gnm_gender{0};        // 0 either, 1 female, 2 male
    int gnm_ethnicity{0};     // 0 any, then gnm::Ethnicity + 1
    std::uint64_t gnm_seed{1}; // the next Sample GNM head draw
    bool face_sides{false};      // Face card shows the per-side rows (ADR-1363)
    bool brow_sides{false};      // Brows card shows the per-side rows (ADR-1365)
    // Blend wheel (ADR-1568): the base the handles blend away from, up to three corner designs
    // (a preset or a snapshot of the character) and one handle per feature region.
    std::optional<anatomy::mimic::Design> blend_base;
    std::optional<anatomy::mimic::Design> blend_out; // the wheel's last result
    std::array<std::optional<anatomy::mimic::Design>, 3> blend_corner;
    std::array<std::string, 3> blend_corner_name;
    anatomy::mimic::BlendWheel wheel;
    int blend_region{-1}; // -1: all regions move together
    // Design tools (ADR-1568): the caricature slider's start, the re-roll selection and seeds.
    std::optional<anatomy::mimic::Design> caricature_base;
    float caricature{1.0f};
    anatomy::mimic::FeatureMask reroll{0};
    float reroll_amount{1.0f};
    std::uint64_t tool_seed{1};
    math::Vec3 color{kSwatches[0].color};
    std::vector<std::string> files; // existing characters/*.gbody in the project
    bool files_scanned{false};
    bool auto_update{false};
    int pose{0}; // index into anatomy::poses(); shown in the saved file's joint nodes
    std::string last_saved; // asset path of the last save (for auto-update)
    // Cached preview statistics, refreshed when the parameters change.
    std::optional<anatomy::BodyParams> measured_for;
    float height_m{0};
    double generate_ms{0};
    anatomy::Measurements measurements;
    std::size_t issues{0};
    // Conform card (ADR-2406): fit the character to a mesh file in the background.
    std::string conform_path;
    int conform_region{0}; // 0 body, 1 head
    bool conform_pose{false}, conform_residual{false};
    float conform_prior{1.0f}, conform_smoothing{0.3f};
    std::future<anatomy::mimic::ConformResult> conform_job;
    std::string conform_status; // the last fit's summary or error
    bool conform_failed{false};
    // Undo and redo of character edits (ADR-2662): whole (design, look) states, committed when an
    // edit finishes. history_label names the next commit when the edit itself knows best (Open,
    // a preset, Randomize); otherwise mimic::describe_change() names it.
    anatomy::mimic::EditHistory history;
    std::string history_label;
    std::uint64_t saves_seen{0}; // Editor::character_saves_completed() when last looked (ADR-2664)
    std::uint64_t random_seed{0}; // the last Randomize draw, shown so a character can be drawn again
};

CreatorState& state() {
    static CreatorState s;
    return s;
}

std::string safe_name(std::string n) {
    for (char& c : n)
        if (!(std::isalnum(static_cast<unsigned char>(c)) || c == '-' || c == '_')) c = '_';
    return n.empty() ? std::string("Character") : n;
}

ImVec4 display(math::Vec3 c) {
    return ImVec4(std::pow(c.x, 1 / 2.2f), std::pow(c.y, 1 / 2.2f), std::pow(c.z, 1 / 2.2f), 1);
}

// One slider row; returns true when an edit finished (mouse released or reset).
bool param_row(anatomy::BodyParams& p, const anatomy::ParamInfo& info) {
    float& v = p.*info.field;
    bool done = false;
    const bool edited = std::abs(v - info.neutral) > 1e-4f;
    ImGui::PushID(info.id.data(), info.id.data() + info.id.size());
    const std::string label(info.label);
    const char* fmt = "%.2f";
    std::string sex_fmt;
    if (info.id == "height") fmt = "%.0f cm";
    else if (info.id == "sex") {
        sex_fmt = v < 0.35f ? "Female %.2f" : v > 0.65f ? "Male %.2f" : "%.2f";
        fmt = sex_fmt.c_str();
    }
    ImGui::SliderFloat(kit::prop(label.c_str()), &v, info.min, info.max, fmt);
    done |= ImGui::IsItemDeactivatedAfterEdit();
    if (ImGui::IsItemHovered() && ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left)) v = info.neutral, done = true;
    if (edited) {
        ImGui::SameLine(0, 2);
        if (ImGui::SmallButton("<")) v = info.neutral, done = true;
        kit::tooltip("Reset to average");
    }
    ImGui::PopID();
    return done;
}

namespace mimic = anatomy::mimic;
namespace gnm = anatomy::gnm;

// Every face feature region (the Caricature tool's scope, ADR-1568).
const mimic::FeatureMask kAllFace = [] {
    mimic::FeatureMask m = 0;
    for (const mimic::Feature f : {mimic::Feature::Head, mimic::Feature::Nose, mimic::Feature::Eyes, mimic::Feature::Mouth,
                                   mimic::Feature::Jaw, mimic::Feature::Cheeks, mimic::Feature::Forehead, mimic::Feature::Ears})
        m |= mimic::feature_bit(f);
    return m;
}();

// Packed RGBA8 vertex colour (sRGB RGB, red in the lowest byte) from linear RGB.
std::uint32_t pack_srgb(const std::array<float, 3>& c) {
    std::uint32_t out = 0xff000000u;
    for (int k = 0; k < 3; ++k) {
        const float v = std::clamp(c[std::size_t(k)], 0.0f, 1.0f);
        const float e = v <= 0.0031308f ? v * 12.92f : 1.055f * std::pow(v, 1.0f / 2.4f) - 0.055f;
        out |= std::uint32_t(std::lround(e * 255.0f)) << (8 * k);
    }
    return out;
}

bool reset_button(bool edited) {
    if (!edited) return false;
    ImGui::SameLine(0, 2);
    const bool r = ImGui::SmallButton("<");
    kit::tooltip("Reset");
    return r;
}

// A float slider row with double-click / arrow reset; true when an edit finished.
bool float_row(const char* label, float& v, float lo, float hi, float neutral, const char* fmt = "%.2f",
               const char* tip = nullptr) {
    ImGui::PushID(label);
    bool done = false;
    ImGui::SliderFloat(kit::prop(label), &v, lo, hi, fmt);
    done |= ImGui::IsItemDeactivatedAfterEdit();
    if (tip) kit::tooltip(tip);
    if (ImGui::IsItemHovered() && ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left)) v = neutral, done = true;
    if (reset_button(std::abs(v - neutral) > 1e-4f)) v = neutral, done = true;
    ImGui::PopID();
    return done;
}

bool color_row(const char* label, std::array<float, 3>& c) {
    ImGui::ColorEdit3(kit::prop(label), c.data(), ImGuiColorEditFlags_Float);
    return ImGui::IsItemDeactivatedAfterEdit();
}

// ADR-1570, ADR-1573: a MetaHuman-style 2D colour square. Each cell is drawn in color(u, v);
// (u, v) is the current position, which dragging moves. Returns true when a drag ends.
template <class ColorFn>
bool color_square(const char* id, const char* caption, float& u, float& v, ColorFn color) {
    const auto srgb = [](float x) {
        x = std::clamp(x, 0.0f, 1.0f);
        return x <= 0.0031308f ? 12.92f * x : 1.055f * std::pow(x, 1.0f / 2.4f) - 0.055f;
    };
    const auto to_col = [&](const std::array<float, 3>& rgb) {
        return ImGui::ColorConvertFloat4ToU32(ImVec4{srgb(rgb[0]), srgb(rgb[1]), srgb(rgb[2]), 1.0f});
    };
    ImGui::PushID(id);
    ImGui::TextDisabled("%s", caption);
    const float w = std::max(ImGui::GetContentRegionAvail().x, 120.0f), h = std::min(w * 0.4f, 110.0f);
    const ImVec2 p0 = ImGui::GetCursorScreenPos();
    ImGui::InvisibleButton("##square", ImVec2{w, h});
    ImDrawList* dl = ImGui::GetWindowDrawList();
    constexpr int kU = 32, kV = 12;
    for (int j = 0; j < kV; ++j)
        for (int i = 0; i < kU; ++i) {
            const float cu = (float(i) + 0.5f) / kU, cv = 1.0f - (float(j) + 0.5f) / kV;
            const ImVec2 a{p0.x + w * float(i) / kU, p0.y + h * float(j) / kV};
            const ImVec2 b{p0.x + w * float(i + 1) / kU, p0.y + h * float(j + 1) / kV};
            dl->AddRectFilled(a, b, to_col(color(cu, cv)));
        }
    if (ImGui::IsItemActive()) {
        const ImVec2 m = ImGui::GetIO().MousePos;
        u = std::clamp((m.x - p0.x) / w, 0.0f, 1.0f), v = std::clamp(1.0f - (m.y - p0.y) / h, 0.0f, 1.0f);
    }
    const bool done = ImGui::IsItemDeactivated();
    const ImVec2 at{p0.x + w * u, p0.y + h * (1.0f - v)};
    dl->AddCircle(at, 6.0f, IM_COL32(255, 255, 255, 230), 16, 2.0f);
    dl->AddCircle(at, 7.5f, IM_COL32(0, 0, 0, 200), 16, 1.0f);
    ImGui::PopID();
    return done;
}

// ADR-1570: hair pigment. Melanin runs left (platinum) to right (jet black), redness bottom (ash)
// to top (ginger); dragging writes the natural colour of that pigment into `c`.
bool hair_pigment_picker(const char* id, std::array<float, 3>& c) {
    const mimic::HairPigment now = mimic::hair_pigment_from_color(c);
    float u = now.melanin, v = now.redness;
    const bool done = color_square(id, "Hair pigment: melanin (left to right), redness (bottom to top)", u, v,
                                   [](float a, float b) { return mimic::hair_color_from_pigment(a, b); });
    if (u != now.melanin || v != now.redness) c = mimic::hair_color_from_pigment(u, v);
    if (ImGui::IsItemHovered()) kit::tooltip(std::format("Melanin {:.2f}, redness {:.2f}", u, v).c_str());
    return done;
}

// ADR-1573: skin tone as MetaHuman Creator's tone square: tone runs left (very light) to right
// (very deep), warmth bottom (rose) to top (gold).
bool skin_tone_picker(const char* id, mimic::SkinLook& skin) {
    mimic::SkinLook probe = skin;
    return color_square(id, "Skin tone: depth (left to right), undertone rose to gold (bottom to top)", skin.tone, skin.warmth,
                        [&probe](float a, float b) {
                            probe.tone = a, probe.warmth = b;
                            return mimic::skin_base_color(probe);
                        });
}

// Conform (ADR-2406): MetaHuman's Mesh to MetaHuman inside the Creator. Pick a scan, sculpt or
// stylised model (.obj, .glb, .gltf, .fbx or .blend), choose body or head, and the fit runs on a
// worker thread (seconds to about half a minute); the result replaces the design's shape and
// keeps the look. The same loader and conform as `gamut body --conform`.
anatomy::mimic::ConformResult run_conform(std::string path, anatomy::mimic::ConformOptions o, anatomy::mimic::Params start) {
    anatomy::mimic::ConformResult bad;
    anatomy::mimic::ConformMesh mesh;
    std::string ext = std::filesystem::path(path).extension().string();
    std::ranges::transform(ext, ext.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    if (ext == ".obj") {
        auto text = fs::read_text(fs::Path(path));
        if (!text) return bad.error = text.error().message, bad;
        if (!anatomy::mimic::read_obj(text.value(), mesh, bad.error)) return bad;
    } else {
        auto tris = assets::load_model_triangles(fs::Path(path));
        if (!tris) return bad.error = tris.error().message, bad;
        mesh.positions = std::move(tris->positions);
        mesh.indices = std::move(tris->indices);
    }
    o.units_per_metre = anatomy::mimic::guess_units_per_metre(mesh, o.region);
    return anatomy::mimic::conform(mesh, start, o);
}

// "high_ponytail" -> "High ponytail" (ADR-2671).
std::string haircut_label(std::string_view name) {
    std::string out(name);
    for (char& c : out) c = c == '_' ? ' ' : c;
    if (!out.empty()) out[0] = char(std::toupper(static_cast<unsigned char>(out[0])));
    return out;
}

bool conform_card(CreatorState& s, Editor& editor) {
    namespace tk = ui::tokens;
    bool committed = false;
    const bool running = s.conform_job.valid();
    if (running && s.conform_job.wait_for(std::chrono::seconds(0)) == std::future_status::ready) {
        const mimic::ConformResult r = s.conform_job.get();
        s.conform_failed = !r.ok;
        if (r.ok) {
            s.design = mimic::Design{r.params, {}};
            committed = true;
            s.conform_status = std::format("Fitted: {:.2f} mm -> {:.2f} mm RMS in {:.1f} s", r.rms_start_mm, r.rms_mm, r.milliseconds / 1000.0);
            if (s.conform_region == 0) s.conform_status += std::format(", height {:.1f} cm", r.params.height_cm);
            editor.notify("Conform: " + s.conform_status);
        } else {
            s.conform_status = r.error;
            editor.notify("Conform failed: " + r.error, true);
        }
    }
    const bool busy = s.conform_job.valid();
    if (!kit::component_card("Conform to mesh", kit::Icon::Entity, tk::kAccent, nullptr, busy ? std::string("fitting") : std::string{}, false))
        return committed;
    ImGui::TextWrapped("Fit the character to a scan, sculpt or stylised model. The shape is replaced; the look stays.");
    ImGui::SetNextItemWidth(-90.0f);
    ImGui::InputTextWithHint("##conform_path", ".obj .glb .gltf .fbx .blend", &s.conform_path);
    ImGui::SameLine();
    if (ImGui::Button("Browse...##conform"))
        editor.pick_files([](std::vector<std::string> files) {
            if (!files.empty()) state().conform_path = files.front();
        });
    if (ImGui::RadioButton("Whole body", s.conform_region == 0)) s.conform_region = 0;
    kit::tooltip("A standing body; Any pose also fits the joints");
    ImGui::SameLine();
    if (ImGui::RadioButton("Head", s.conform_region == 1)) s.conform_region = 1;
    kit::tooltip("A head, with or without neck and shoulders");
    if (s.conform_region == 0) {
        ImGui::Checkbox("Any pose", &s.conform_pose);
        kit::tooltip("The mesh may stand in any pose (slower): the fit turns the joints too and keeps the rest shape");
        ImGui::SameLine();
    }
    ImGui::Checkbox("Exact shape", &s.conform_residual);
    kit::tooltip("Per-vertex offsets for what the shape spaces cannot reach: stylised and non-human shapes");
    kit::begin_props();
    float_row("Typical", s.conform_prior, 0.01f, 10.0f, 1.0f, "%.2f", "Pull toward typical shapes (lower fits closer, less plausibly)");
    if (s.conform_residual) float_row("Smoothing", s.conform_smoothing, 0.05f, 20.0f, 0.3f, "%.2f", "Exact shape: higher is smoother");
    kit::end_props();
    const std::string ext = std::filesystem::path(s.conform_path).extension().string();
    const bool can = !busy && assets::model_triangles_supported(ext);
    ImGui::BeginDisabled(!can);
    if (ImGui::Button(busy ? "Fitting..." : "Conform")) {
        mimic::ConformOptions o;
        o.region = s.conform_region == 0 ? mimic::ConformRegion::Body : mimic::ConformRegion::Head;
        o.pose = s.conform_region == 0 && s.conform_pose;
        o.residual = s.conform_residual;
        o.prior = std::clamp(s.conform_prior, 0.01f, 10.0f);
        o.residual_smoothing = std::clamp(s.conform_smoothing, 0.05f, 20.0f);
        s.conform_status = "Fitting...";
        s.conform_failed = false;
        s.conform_job = std::async(std::launch::async, run_conform, s.conform_path, o, s.design.resolve());
    }
    ImGui::EndDisabled();
    if (!busy && !s.conform_path.empty() && !assets::model_triangles_supported(ext)) kit::tooltip("Pick a .obj, .glb, .gltf, .fbx or .blend file");
    if (!s.conform_status.empty()) {
        if (s.conform_failed) ImGui::TextColored(ImVec4(0.9f, 0.4f, 0.35f, 1.0f), "%s", s.conform_status.c_str());
        else ImGui::TextDisabled("%s", s.conform_status.c_str());
    }
    return committed;
}

// MIMIC Human controls: presets, measurement sliders, height, identity components, look, hair.
// Returns true when an edit finished this frame.
// Wardrobe (ADR-2662): the look's outfit as a list from the skin outwards, each garment with its
// colour, fabric, fit and length and the cut controls mimic::garment_controls() lists for it. The
// preview dresses the body on release (with hair, on the worker), so edits never stall the Studio.
bool wardrobe_card(CreatorState& s) {
    namespace tk = ui::tokens;
    bool committed = false;
    mimic::Outfit& o = s.look.outfit;
    if (!(s.filter.empty() || kit::contains_icase("wardrobe clothing clothes garment outfit shoes footwear skirt dress", s.filter)))
        return false;
    const std::string badge = o.items.empty() ? std::string{} : std::format("{} worn", o.items.size());
    if (!kit::component_card("Wardrobe", kit::Icon::Material, tk::kSuccess, nullptr, badge, !s.filter.empty())) return false;
    const auto infos = mimic::garments();
    // Outfits: a preset replaces what is worn; Undress takes everything off.
    kit::begin_props();
    if (ImGui::BeginCombo(kit::prop("Outfit"), "Preset...")) {
        for (const mimic::OutfitPreset& pr : mimic::outfit_presets())
            if (ImGui::Selectable(std::string(pr.label).c_str())) {
                mimic::Outfit next = mimic::outfit_preset(pr.id);
                next.hide_skin = o.hide_skin, next.texture_size = o.texture_size;
                o = std::move(next);
                committed = true;
            }
        ImGui::EndCombo();
    }
    kit::tooltip("Replaces the whole outfit with a preset; every garment stays editable");
    // Add a garment, grouped by the slot it fills; a garment replaces the one in its slot.
    if (ImGui::BeginCombo(kit::prop("Add"), "Garment...")) {
        static constexpr std::string_view kSlots[] = {"under", "top", "outer", "bottom", "legs", "feet", "shoes", "belt", "hands"};
        static constexpr const char* kSlotLabels[] = {"Underwear", "Tops and dresses", "Outerwear", "Bottoms", "Legwear",
                                                      "Socks", "Footwear", "Belts and straps", "Hands"};
        for (std::size_t k = 0; k < std::size(kSlots); ++k) {
            kit::section_label(kSlotLabels[k]);
            for (std::size_t i = 0; i < infos.size(); ++i) {
                if (infos[i].slot != kSlots[k]) continue;
                const bool worn = std::any_of(o.items.begin(), o.items.end(), [&](const mimic::GarmentOptions& g) { return std::size_t(g.type) == i; });
                if (ImGui::Selectable(std::string(infos[i].label).c_str(), worn)) {
                    mimic::GarmentOptions g;
                    g.type = mimic::Garment(i);
                    (void)mimic::wear(o, g);
                    committed = true;
                }
            }
        }
        ImGui::EndCombo();
    }
    kit::tooltip("A new garment replaces the one worn in the same place (new shoes replace the old ones)");
    kit::end_props();
    if (o.items.empty()) {
        ImGui::TextDisabled("Nothing worn. Start from an outfit or put on a garment.");
    } else {
        // From the skin outwards, as dress() layers them.
        const auto order = mimic::worn_order(o);
        std::optional<std::size_t> remove;
        const auto fabrics = mimic::fabric_names();
        for (const std::size_t idx : order) {
            mimic::GarmentOptions& g = o.items[idx];
            const mimic::GarmentInfo& info = infos[std::size_t(g.type)];
            ImGui::PushID(int(idx));
            const std::string header = std::format("{}##garment", info.label);
            const float right = ImGui::GetCursorPosX() + ImGui::GetContentRegionAvail().x;
            // A search naming a garment ("skirt") opens it.
            if (!s.filter.empty() && kit::contains_icase(info.label, s.filter)) ImGui::SetNextItemOpen(true, ImGuiCond_Once);
            const bool open = ImGui::TreeNodeEx(header.c_str(), ImGuiTreeNodeFlags_SpanAvailWidth | ImGuiTreeNodeFlags_AllowOverlap |
                                                              ImGuiTreeNodeFlags_NoTreePushOnOpen); // full-width rows, room for resets
            ImGui::SameLine(std::max(right - ImGui::CalcTextSize("Remove").x - 2.0f * ImGui::GetStyle().FramePadding.x, 140.0f));
            if (ImGui::SmallButton("Remove")) remove = idx;
            kit::tooltip("Take this garment off");
            if (open) {
                kit::begin_props();
                std::array<float, 3> c = g.color[0] >= 0 ? g.color : info.color;
                if (color_row("Colour", c)) g.color = c, committed = true;
                else if (!(c == (g.color[0] >= 0 ? g.color : info.color))) g.color = c; // live while dragging
                if (g.color[0] >= 0 && reset_button(true)) g.color = {-1, -1, -1}, committed = true;
                const int fab = g.fabric >= 0 ? g.fabric : int(info.fabric);
                if (ImGui::BeginCombo(kit::prop("Fabric"), std::string(fabrics[std::size_t(fab)]).c_str())) {
                    for (std::size_t f = 0; f < fabrics.size(); ++f)
                        if (ImGui::Selectable(std::string(fabrics[f]).c_str(), int(f) == fab)) {
                            g.fabric = int(f) == int(info.fabric) ? -1 : int(f);
                            committed = true;
                        }
                    ImGui::EndCombo();
                }
                committed |= float_row("Fit", g.fit, 0.5f, 2.0f, 1.0f, "%.2f", "Snug (0.5) .. loose (2): ease and drape");
                committed |= float_row("Length", g.length, 0.5f, 1.5f, 1.0f, "%.2f", "Sleeve, leg and hem length");
                for (const mimic::GarmentControl& gc : mimic::garment_controls(g.type)) {
                    const std::string label(gc.label), tip(gc.tooltip);
                    float v = mimic::control_value(g, gc);
                    bool done = false;
                    ImGui::PushID(std::string(gc.key).c_str());
                    if (gc.integer && gc.max <= 1.0f) {
                        bool on = v > 0.5f;
                        if (ImGui::Checkbox(kit::prop(label.c_str()), &on)) v = on ? 1.0f : 0.0f, done = true;
                        kit::tooltip(tip.c_str());
                    } else if (gc.integer) {
                        int n = int(std::lround(v));
                        ImGui::SliderInt(kit::prop(label.c_str()), &n, int(gc.min), int(gc.max));
                        v = float(n);
                        done = ImGui::IsItemDeactivatedAfterEdit();
                        kit::tooltip(tip.c_str());
                    } else {
                        done = float_row(label.c_str(), v, gc.min, gc.max, gc.neutral, gc.max - gc.min < 0.2f ? "%.3f" : "%.2f", tip.c_str());
                    }
                    ImGui::PopID();
                    mimic::set_control(g, gc, v);
                    committed |= done;
                }
                kit::end_props();
            }
            ImGui::PopID();
        }
        if (remove) {
            (void)mimic::take_off(o, *remove);
            committed = true;
        }
        kit::begin_props();
        if (ImGui::Checkbox(kit::prop("Hide covered skin"), &o.hide_skin)) committed = true;
        kit::tooltip("Skin well inside the garments is not drawn, so it cannot poke through in motion");
        static constexpr std::uint32_t kSizes[] = {0, 256, 512, 1024};
        static constexpr const char* kSizeLabels[] = {"Flat colours", "256", "512", "1024"};
        int si = 2;
        for (int i = 0; i < 4; ++i)
            if (kSizes[i] == o.texture_size) si = i;
        if (ImGui::Combo(kit::prop("Fabric maps"), &si, kSizeLabels, 4)) o.texture_size = kSizes[si], committed = true;
        kit::tooltip("Procedural knit, weave, denim and leather maps per garment (texture size)");
        if (ImGui::Button("Undress")) o.items.clear(), committed = true;
        kit::end_props();
    }
    ImGui::PushTextWrapPos(0);
    ImGui::TextDisabled("Garments are cut from this body, so they fit every shape; the preview dresses on release.");
    ImGui::PopTextWrapPos();
    return committed;
}

// Accessories (ADR-2662 over ADR-0673): glasses, an earring, a choker and a necklace, each fitted to
// this head and neck.
bool accessories_card(CreatorState& s) {
    namespace tk = ui::tokens;
    if (!(s.filter.empty() || kit::contains_icase("accessories glasses earring jewellery jewelry choker necklace", s.filter)))
        return false;
    mimic::Accessories& a = s.look.accessories;
    const int n = int(a.glasses) + int(a.earring) + int(a.choker) + int(a.necklace);
    const std::string badge = n ? std::format("{} on", n) : std::string{};
    if (!kit::component_card("Accessories", kit::Icon::Material, tk::kSuccess, nullptr, badge, !s.filter.empty())) return false;
    bool committed = false;
    kit::begin_props();
    const auto toggle = [&](const char* label, bool& on, const char* tip) {
        if (ImGui::Checkbox(kit::prop(label), &on)) committed = true;
        kit::tooltip(tip);
        return on;
    };
    if (toggle("Glasses", a.glasses, "Wire frames fitted to the eyes, nose bridge and ears")) {
        mimic::GlassesOptions& g = a.glasses_options;
        const mimic::GlassesOptions d;
        committed |= float_row("Lens width", g.lens_width_mm, 35.0f, 70.0f, d.lens_width_mm, "%.0f mm");
        committed |= float_row("Lens height", g.lens_height_mm, 20.0f, 55.0f, d.lens_height_mm, "%.0f mm");
        committed |= float_row("Roundness", g.roundness, 0.0f, 1.0f, d.roundness, "%.2f", "Square (0) .. oval (1)");
        committed |= float_row("Bridge", g.bridge_mm, 10.0f, 26.0f, d.bridge_mm, "%.0f mm");
        committed |= float_row("Rim wire", g.wire_mm, 0.6f, 4.0f, d.wire_mm, "%.1f mm", "Thin wire (1) .. thick acetate (4)");
        committed |= color_row("Frame colour", g.frame_color);
        committed |= float_row("Lens tint", g.lens_color[3], 0.0f, 0.9f, d.lens_color[3], "%.2f", "Clear (0) .. sunglasses");
    }
    if (toggle("Earring", a.earring, "A hoop or drop through the left earlobe")) {
        mimic::EarringOptions& e = a.earring_options;
        const mimic::EarringOptions d;
        committed |= float_row("Hoop radius", e.hoop_mm, 2.0f, 20.0f, d.hoop_mm, "%.1f mm");
        committed |= float_row("Drop", e.drop_mm, 0.0f, 40.0f, d.drop_mm, "%.0f mm");
        bool right = e.side < 0;
        if (ImGui::Checkbox(kit::prop("Right ear"), &right)) e.side = right ? -1 : 1, committed = true;
        committed |= color_row("Metal", e.color);
    }
    if (toggle("Choker", a.choker, "A band round the neck, with an optional buckle")) {
        mimic::ChokerOptions& c = a.choker_options;
        const mimic::ChokerOptions d;
        committed |= float_row("Height", c.height, 0.2f, 0.9f, d.height, "%.2f", "Neck joint (0) .. under the jaw (1)");
        committed |= float_row("Width", c.width_mm, 5.0f, 40.0f, d.width_mm, "%.0f mm");
        if (ImGui::Checkbox(kit::prop("Buckle"), &c.buckle)) committed = true;
        committed |= color_row("Colour", c.color);
    }
    if (toggle("Necklace", a.necklace, "A chain draped over the collarbones, with an optional pendant")) {
        mimic::NecklaceOptions& c = a.necklace_options;
        const mimic::NecklaceOptions d;
        committed |= float_row("Drop", c.drop_mm, 40.0f, 260.0f, d.drop_mm, "%.0f mm", "How far the front hangs below the back");
        if (ImGui::Checkbox(kit::prop("Pendant"), &c.pendant)) committed = true;
        committed |= color_row("Metal", c.color);
    }
    kit::end_props();
    return committed;
}

bool mimic_controls(CreatorState& s) {
    namespace tk = ui::tokens;
    bool committed = false;
    mimic::Design& d = s.design;
    kit::section_label("Start from");
    const float right_edge = ImGui::GetCursorScreenPos().x + ImGui::GetContentRegionAvail().x;
    const ImGuiStyle& style = ImGui::GetStyle();
    bool first = true;
    const auto wrap = [&](const char* text) {
        const float bw = ImGui::CalcTextSize(text).x + style.FramePadding.x * 2;
        if (!first && ImGui::GetItemRectMax().x + style.ItemSpacing.x + bw <= right_edge) ImGui::SameLine();
        first = false;
    };
    for (const mimic::Preset& pr : mimic::presets()) {
        const std::string label(pr.label);
        wrap(label.c_str());
        if (ImGui::Button(label.c_str())) d = pr.design, committed = true, s.history_label = "Preset " + label;
    }
    static float spread = 1.0f;
    wrap("Randomize");
    if (ImGui::Button("Randomize")) {
        static std::mt19937_64 rng{std::random_device{}()};
        const std::uint64_t seed = rng() % 1000000000ull; // short enough to note down and type back
        s.random_seed = seed;
        d = mimic::random(seed, spread);
        if (s.randomize_look) s.look = mimic::random_look(seed, s.look);
        committed = true;
        s.history_label = std::format("Randomize {}", seed);
    }
    kit::tooltip("A plausible random person (the same seed gives the same body on every platform)");
    wrap("Look too");
    ImGui::Checkbox("Look too", &s.randomize_look);
    kit::tooltip("Randomize also picks skin tone, eye and hair colour and a hairstyle");
    wrap("Reset");
    if (ImGui::Button("Reset")) d = {}, committed = true;
    kit::begin_props();
    committed |= float_row("Variety", spread, 0.0f, 2.0f, 1.0f, "%.2f", "How far Randomize strays from the average");
    // ADR-2662: the seed of the last draw. The same seed and variety give the same person on every
    // platform, so a character can be noted down and drawn again.
    ImGui::InputScalar(kit::prop("Seed"), ImGuiDataType_U64, &s.random_seed);
    kit::tooltip("The last Randomize seed; type one and press Enter to draw that person again");
    if (ImGui::IsItemDeactivatedAfterEdit()) {
        d = mimic::random(s.random_seed, spread);
        if (s.randomize_look) s.look = mimic::random_look(s.random_seed, s.look);
        committed = true;
        s.history_label = std::format("Randomize {}", s.random_seed);
    }
    kit::end_props();

    // Heritage (ADR-0792): a whole person from a mix of ancestral regions, for users who do not
    // sculpt. Every change regenerates the same person (seed) with the new mix, as MetaHuman's
    // blend does; New person draws another seed. The result is an ordinary design: edit freely.
    {
        mimic::HeritageMix& h = s.heritage;
        int mixed = 0;
        for (const float w : h.weight) mixed += w > 0.0f;
        const std::string badge = mixed ? std::format("{} mixed", mixed) : std::string{};
        if (kit::component_card("Heritage", kit::Icon::Entity, tk::kAccent, nullptr, badge, false)) {
            bool regen = false;
            ImGui::TextWrapped("Population averages to start from; every person keeps their own individual variation.");
            kit::begin_props();
            regen |= float_row("Sex", h.sex, -1.0f, 1.0f, 0.0f, "%.2f", "-1 female .. +1 male body frame, face and hair");
            regen |= float_row("Features", h.strength, 0.0f, 1.5f, 1.0f, "%.2f", "How strongly the heritage's average features show");
            regen |= float_row("Individuality", h.variation, 0.0f, 2.0f, 1.0f, "%.2f", "0 gives the blended average face");
            std::string_view region;
            const auto list = mimic::heritages();
            for (std::size_t i = 0; i < list.size(); ++i) {
                if (list[i].region != region) {
                    region = list[i].region;
                    kit::end_props();
                    kit::section_label(region);
                    kit::begin_props();
                }
                const std::string label(list[i].label);
                regen |= float_row(label.c_str(), h.weight[i], 0.0f, 1.0f, 0.0f, "%.2f");
            }
            kit::end_props();
            if (ImGui::Button("New person")) {
                static std::mt19937_64 rng{std::random_device{}()};
                h.seed = rng() >> 11;
                regen = true;
            }
            kit::tooltip("Another person with the same heritage mix");
            ImGui::SameLine();
            if (ImGui::Button("Clear mix")) h.weight = {};
            if (regen) {
                d = mimic::heritage_design(h);
                if (s.randomize_look) s.look = mimic::heritage_look(h, s.look);
                committed = true;
            }
        }
    }

    // Blend wheel (ADR-1568), as MetaHuman Creator's Blend tool: put up to three presets (or
    // snapshots of this character) on the corners, then drag each feature region's handle toward
    // the corners. The centre is the character as it was when blending began; moving a handle
    // never touches the other regions. Use it for a rough likeness, then refine with the sliders.
    {
        const auto fnames = mimic::feature_names();
        int moved = 0;
        for (const auto& h : s.wheel.handle) moved += h[0] != 0.0f || h[1] != 0.0f;
        const std::string badge = moved ? std::format("{} blended", moved) : std::string{};
        if ((s.filter.empty() || kit::contains_icase("blend wheel presets mix", s.filter)) &&
            kit::component_card("Blend", kit::Icon::Entity, tk::kAccent, nullptr, badge, true)) {
            bool reblend = false, dragging = false;
            // Any other edit since the last blend makes the edited character the new centre, so
            // the next drag starts from it instead of undoing the edit.
            if (s.blend_base && (!s.blend_out || d != *s.blend_out)) s.blend_base.reset(), s.wheel = {};
            const auto presets = mimic::presets();
            for (std::size_t c = 0; c < 3; ++c) {
                ImGui::PushID(int(c));
                const std::string current = s.blend_corner[c] ? s.blend_corner_name[c] : std::string("(empty)");
                ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x * 0.62f);
                if (ImGui::BeginCombo(kit::prop(std::format("Corner {}", c + 1).c_str()), current.c_str())) {
                    for (const mimic::Preset& pr : presets) {
                        const std::string label(pr.label);
                        if (ImGui::Selectable(label.c_str())) {
                            s.blend_corner[c] = pr.design, s.blend_corner_name[c] = label;
                            reblend = true;
                        }
                    }
                    if (ImGui::Selectable("This character (snapshot)")) {
                        s.blend_corner[c] = s.blend_base.value_or(d);
                        s.blend_corner_name[c] = "Snapshot";
                        reblend = true;
                    }
                    if (ImGui::Selectable("Random person")) {
                        static std::mt19937_64 rng{std::random_device{}()};
                        s.blend_corner[c] = mimic::random(rng(), 1.0f);
                        s.blend_corner_name[c] = "Random";
                        reblend = true;
                    }
                    if (s.blend_corner[c] && ImGui::Selectable("Clear")) s.blend_corner[c].reset(), reblend = true;
                    ImGui::EndCombo();
                }
                ImGui::PopID();
            }
            // Region picker: "All" moves every handle together (MetaHuman's shift-drag).
            ImGui::TextDisabled("Region");
            if (ImGui::RadioButton("All", s.blend_region < 0)) s.blend_region = -1;
            for (std::size_t f = 0; f < mimic::kFeatureCount; ++f) {
                if (f == std::size_t(mimic::Feature::Height) || f == std::size_t(mimic::Feature::Detail)) continue;
                ImGui::SameLine();
                if (ImGui::GetContentRegionAvail().x < 70) ImGui::NewLine();
                const std::string label(fnames[f]);
                if (ImGui::RadioButton(label.c_str(), s.blend_region == int(f))) s.blend_region = int(f);
            }
            // The triangle: corners are the sources, the centre the base.
            const float side = std::min(ImGui::GetContentRegionAvail().x, 260.0f);
            const ImVec2 o = ImGui::GetCursorScreenPos();
            const ImVec2 centre{o.x + side * 0.5f, o.y + side * 0.55f};
            const float rad = side * 0.42f;
            const auto to_px = [&](std::array<float, 2> q) { return ImVec2{centre.x + q[0] * rad, centre.y + q[1] * rad}; };
            ImGui::InvisibleButton("##wheel", ImVec2{side, side * 0.85f});
            ImDrawList* dl = ImGui::GetWindowDrawList();
            const ImU32 line = ImGui::GetColorU32(ImGuiCol_Border), text = ImGui::GetColorU32(ImGuiCol_Text);
            const ImU32 dim = ImGui::GetColorU32(ImGuiCol_TextDisabled), hot = ImGui::GetColorU32(ImGuiCol_SliderGrabActive);
            ImVec2 pc[3];
            for (std::size_t c = 0; c < 3; ++c) pc[c] = to_px(mimic::kBlendCorners[c]);
            dl->AddTriangleFilled(pc[0], pc[1], pc[2], ImGui::GetColorU32(ImGuiCol_FrameBg));
            dl->AddTriangle(pc[0], pc[1], pc[2], line, 1.5f);
            for (std::size_t c = 0; c < 3; ++c) {
                const std::string label = s.blend_corner[c] ? s.blend_corner_name[c] : std::format("{}", c + 1);
                const ImVec2 ts = ImGui::CalcTextSize(label.c_str());
                const ImVec2 at{pc[c].x - ts.x * 0.5f, c == 0 ? pc[c].y - ts.y - 2 : pc[c].y + 3};
                dl->AddText(at, s.blend_corner[c] ? text : dim, label.c_str());
            }
            dl->AddCircle(centre, 3.0f, dim);
            for (std::size_t f = 0; f < mimic::kFeatureCount; ++f) {
                if (f == std::size_t(mimic::Feature::Height) || f == std::size_t(mimic::Feature::Detail)) continue;
                const bool sel = s.blend_region < 0 || s.blend_region == int(f);
                dl->AddCircleFilled(to_px(s.wheel.handle[f]), sel ? 5.0f : 3.0f, sel ? hot : dim);
            }
            if (ImGui::IsItemActive() && ImGui::IsMouseDragging(ImGuiMouseButton_Left, 0.0f)) {
                if (!s.blend_base) s.blend_base = d;
                const ImVec2 m = ImGui::GetIO().MousePos;
                const auto q = mimic::clamp_to_blend_wheel((m.x - centre.x) / rad, (m.y - centre.y) / rad);
                for (std::size_t f = 0; f < mimic::kFeatureCount; ++f)
                    if (s.blend_region < 0 || s.blend_region == int(f)) s.wheel.handle[f] = q;
                reblend = dragging = true;
            }
            if (ImGui::IsItemDeactivated()) committed = true;
            kit::tooltip("Drag toward a corner to take on its shape in the chosen region; the centre keeps the character");
            if (ImGui::Button("Centre handles")) {
                for (std::size_t f = 0; f < mimic::kFeatureCount; ++f)
                    if (s.blend_region < 0 || s.blend_region == int(f)) s.wheel.handle[f] = {0.0f, 0.0f};
                reblend = committed = true;
            }
            ImGui::SameLine();
            if (ImGui::Button("Keep as base")) {
                s.blend_base.reset(), s.blend_out.reset(), s.wheel = {};
                committed = true;
            }
            kit::tooltip("Make the blended character the new centre and reset the handles");
            if (reblend && s.blend_base) {
                std::vector<mimic::Design> corners;
                for (std::size_t c = 0; c < 3; ++c) corners.push_back(s.blend_corner[c].value_or(*s.blend_base));
                d = mimic::blend_wheel(*s.blend_base, corners, s.wheel);
                s.blend_out = d;
                if (!dragging) committed = true;
            }
        }
    }

    // Design tools (ADR-1568; the operations of ADR-0794, until now only on the command line).
    if ((s.filter.empty() || kit::contains_icase("tools mirror symmetric caricature reroll child", s.filter)) &&
        kit::component_card("Design tools", kit::Icon::Entity, tk::kAccent, nullptr, {}, false)) {
        if (ImGui::Button("Symmetrise")) d = mimic::mirror(d, mimic::MirrorMode::Symmetric), committed = true;
        kit::tooltip("Remove every left-right difference");
        ImGui::SameLine();
        if (ImGui::Button("Flip sides")) d = mimic::mirror(d, mimic::MirrorMode::Flip), committed = true;
        kit::begin_props();
        ImGui::SliderFloat(kit::prop("Caricature"), &s.caricature, 0.0f, 2.0f, "%.2f");
        if (ImGui::IsItemActivated()) s.caricature_base = d;
        if (ImGui::IsItemActive() && s.caricature_base) d = mimic::exaggerate(*s.caricature_base, s.caricature, kAllFace);
        if (ImGui::IsItemDeactivated()) s.caricature = 1.0f, s.caricature_base.reset(), committed = true;
        kit::tooltip("Below 1 softens the face toward the average, above 1 exaggerates what makes it distinctive");
        committed |= float_row("Re-roll amount", s.reroll_amount, 0.0f, 1.0f, 1.0f, "%.2f", "1 replaces, 0.3 nudges");
        kit::end_props();
        const auto fnames = mimic::feature_names();
        for (std::size_t f = 0; f < mimic::kFeatureCount; ++f) {
            if (f == std::size_t(mimic::Feature::Height)) continue;
            bool on = (s.reroll & mimic::feature_bit(mimic::Feature(f))) != 0;
            if (f > 0) ImGui::SameLine();
            if (ImGui::GetContentRegionAvail().x < 80) ImGui::NewLine();
            const std::string label = std::format("{}##rr", fnames[f]);
            if (ImGui::Checkbox(label.c_str(), &on)) s.reroll ^= mimic::feature_bit(mimic::Feature(f));
        }
        ImGui::BeginDisabled(s.reroll == 0);
        if (ImGui::Button("Re-roll selected")) {
            static std::mt19937_64 rng{std::random_device{}()};
            d = mimic::randomize(d, rng(), s.reroll, s.reroll_amount), committed = true;
        }
        ImGui::EndDisabled();
        ImGui::BeginDisabled(!s.blend_corner[0] || !s.blend_corner[1]);
        if (ImGui::Button("Child of corners 1 and 2")) {
            static std::mt19937_64 rng{std::random_device{}()};
            d = mimic::inherit(*s.blend_corner[0], *s.blend_corner[1], rng());
            s.blend_base.reset(), s.wheel = {};
            committed = true;
        }
        ImGui::EndDisabled();
        kit::tooltip("A new person who takes some features from each (set the corners in Blend)");
        if (s.blend_corner[0]) {
            const auto dist = mimic::feature_distance(d, *s.blend_corner[0]);
            float face = 0;
            for (const mimic::Feature f : {mimic::Feature::Head, mimic::Feature::Nose, mimic::Feature::Eyes,
                                           mimic::Feature::Mouth, mimic::Feature::Jaw, mimic::Feature::Cheeks})
                face += dist[std::size_t(f)] / 6.0f;
            ImGui::TextDisabled("Face difference from corner 1: %.2f (two random people: about 1.4)", face);
        }
    }

    // Measurement sliders, grouped as mimic::sliders() names them.
    (void)kit::search_input("##mimicfilter", "Filter controls", s.filter, -1);
    const auto sl = mimic::sliders();
    for (const char* group : {"Body", "Measurements", "Lengths", "Detail", "Asymmetry"}) {
        int edited = 0, shown = 0;
        for (std::size_t i = 0; i < sl.size(); ++i) {
            if (sl[i].group != group) continue;
            if (!s.filter.empty() && !kit::contains_icase(sl[i].label, s.filter) &&
                !kit::contains_icase(sl[i].name, s.filter))
                continue;
            ++shown;
            edited += d.sliders.value[i] != 0.0f;
        }
        if (shown == 0) continue;
        const std::string badge = edited ? std::format("{} edited", edited) : std::string{};
        // ADR-1363: the slider group "Asymmetry" (limb sides) shows as "Limb sides", apart from the
        // natural-asymmetry card below.
        const char* title = std::string_view(group) == "Asymmetry" ? "Limb sides" : group;
        if (!kit::component_card(title, kit::Icon::Entity, tk::kAccent, nullptr, badge,
                                 !s.filter.empty() || std::string_view(group) == "Body"))
            continue;
        kit::begin_props();
        if (std::string_view(group) == "Body") {
            bool natural = d.raw.height_cm == 0.0f;
            if (ImGui::Checkbox(kit::prop("Natural height"), &natural)) {
                d.raw.height_cm = natural ? 0.0f : 170.0f;
                committed = true;
            }
            kit::tooltip("Keep the height the identity implies, or set it");
            if (!natural) committed |= float_row("Height", d.raw.height_cm, 140.0f, 210.0f, 170.0f, "%.0f cm");
            // ADR-2670: child proportions (ADR-2490) from the Creator. Adult keeps age_years 0; a
            // child is 4 .. 17, and Height above stays the adult the child grows into.
            bool adult = !mimic::is_child_age(d.raw.age_years);
            if (ImGui::Checkbox(kit::prop("Adult"), &adult)) {
                d.raw.age_years = adult ? 0.0f : 9.0f;
                s.history_label = adult ? "Adult" : "Child";
                committed = true;
            }
            kit::tooltip("Untick for a child of 4 to 17 with paediatric head, leg and torso proportions; children are "
                         "always clothed and have no anatomical detail or soft tissue");
            if (!adult) {
                committed |= float_row("Age", d.raw.age_years, mimic::kChildAgeMin, mimic::kChildAgeMax, 9.0f, "%.1f years",
                                       "Stature, head and leg ratios follow CDC and Dutch growth references; Height "
                                       "is the adult this child grows into");
                d.raw.age_years = mimic::clamp_child_age(d.raw.age_years);
            }
        }
        for (std::size_t i = 0; i < sl.size(); ++i) {
            if (sl[i].group != group) continue;
            if (!s.filter.empty() && !kit::contains_icase(sl[i].label, s.filter) &&
                !kit::contains_icase(sl[i].name, s.filter))
                continue;
            const std::string label(sl[i].label);
            const std::string fmt = sl[i].unit.empty() ? std::string("%.2f")
                                                       : std::format("%.1f {}", sl[i].unit == "%" ? "%%" : sl[i].unit);
            committed |= float_row(label.c_str(), d.sliders.value[i], sl[i].min, sl[i].max, 0.0f, fmt.c_str());
        }
        if (std::string_view(group) == "Detail") {
            // ADR-1363: the SkinDetail fields no slider drives (cleavage, bust height, buttock form).
            for (const mimic::DetailControlInfo& c : mimic::detail_controls()) {
                if (c.slider) continue;
                if (!s.filter.empty() && !kit::contains_icase(c.label, s.filter) && !kit::contains_icase(c.name, s.filter))
                    continue;
                const std::string label(c.label);
                committed |= float_row(label.c_str(), d.raw.detail.*c.field, -1.0f, 1.0f, 0.0f, "%.2f");
            }
        }
        kit::end_props();
    }
    // Face shapes (ADR-0629): local sculpts on this face's own landmarks, grouped by feature.
    {
        const auto fs = mimic::face_shapes();
        int edited = 0, shown = 0;
        for (std::size_t i = 0; i < fs.size(); ++i) {
            if (!s.filter.empty() && !kit::contains_icase(fs[i].label, s.filter) &&
                !kit::contains_icase(fs[i].name, s.filter))
                continue;
            ++shown;
            edited += d.raw.face[i] != 0.0f || d.raw.face_side[i] != 0.0f;
        }
        const std::string badge = edited ? std::format("{} edited", edited) : std::string{};
        if (shown > 0 &&
            kit::component_card("Face", kit::Icon::Entity, tk::kAccent, nullptr, badge, !s.filter.empty())) {
            ImGui::Checkbox("Per side", &s.face_sides);
            kit::tooltip("Show a left-minus-right row under each shape (the face's left half takes the shape plus "
                         "the side value, the right half minus it)");
            kit::begin_props();
            std::string_view group;
            for (std::size_t i = 0; i < fs.size(); ++i) {
                if (!s.filter.empty() && !kit::contains_icase(fs[i].label, s.filter) &&
                    !kit::contains_icase(fs[i].name, s.filter))
                    continue;
                if (fs[i].group != group) {
                    group = fs[i].group;
                    kit::section_label(group);
                }
                const std::string label(fs[i].label);
                const std::string tip = std::format("Up to {:.1f} mm at full strength", fs[i].mm);
                committed |= float_row(label.c_str(), d.raw.face[i], -1.0f, 1.0f, 0.0f, "%.2f", tip.c_str());
                if (s.face_sides || d.raw.face_side[i] != 0.0f) {
                    const std::string side = std::format("  left - right##side_{}", fs[i].name);
                    committed |= float_row(side.c_str(), d.raw.face_side[i], -0.5f, 0.5f, 0.0f, "%.2f",
                                           "Positive is more on the character's left");
                }
            }
            kit::end_props();
        }
    }
    // GNM head (ADR-1361): Google's scan-learned head components carried onto the MIMIC head; the
    // eyes, lids, lashes, brows, mouth and hair are fitted to the result like any other head.
    {
        const auto names = mimic::gnm_identity_names();
        int edited = 0;
        for (std::size_t i = 0; i < d.raw.gnm.size(); ++i) edited += d.raw.gnm[i] != 0.0f;
        edited += d.raw.facs_source == mimic::FacsSource::Gnm;
        const std::string badge = edited ? std::format("{} edited", edited) : std::string{};
        if ((s.filter.empty() || kit::contains_icase("gnm google head skull expressions facs", s.filter)) &&
            kit::component_card("GNM head", kit::Icon::Entity, tk::kAccent, nullptr, badge, !s.filter.empty())) {
            ImGui::TextDisabled("Google GNM's head space (170 head components, standard deviations; ADR-2630).");
            // ADR-1362: GNM's FACS shapes instead of MHR's, for the preview's expressions and the export.
            bool gnm_faces = d.raw.facs_source == mimic::FacsSource::Gnm;
            if (ImGui::Checkbox("GNM expressions", &gnm_faces)) {
                d.raw.facs_source = gnm_faces ? mimic::FacsSource::Gnm : mimic::FacsSource::Mhr;
                committed = true;
            }
            kit::tooltip("Drive the face with Google GNM's 68 expression shapes carried onto this head (tongue stays MIMIC's)");
            // ADR-2630: GNM's semantic sampler (its conditional decoder, run in C++) draws all 253
            // components for a population; the seed makes each head reproducible.
            kit::begin_props();
            static constexpr const char* kGender[] = {"Either", "Female", "Male"};
            static constexpr const char* kEthnicity[] = {"Any", "Middle Eastern", "Asian", "White", "Black"};
            ImGui::Combo(kit::prop("Sex"), &s.gnm_gender, kGender, 3);
            kit::tooltip("GNM's sampler condition; Either weighs both equally");
            ImGui::Combo(kit::prop("Population"), &s.gnm_ethnicity, kEthnicity, 5);
            kit::tooltip("GNM's four training groups; Any weighs them equally. GNM's scans are mostly adult North "
                         "American and European cohorts, so other populations are less well covered");
            ImGui::InputScalar(kit::prop("Seed"), ImGuiDataType_U64, &s.gnm_seed);
            kit::tooltip("The same seed and population give the same head on every machine");
            kit::end_props();
            if (ImGui::Button("Sample GNM head")) {
                gnm::IdentityCondition cond;
                if (s.gnm_gender > 0) cond.gender = {s.gnm_gender == 1 ? 1.0f : 0.0f, s.gnm_gender == 2 ? 1.0f : 0.0f};
                if (s.gnm_ethnicity > 0) {
                    cond.ethnicity = {};
                    cond.ethnicity[std::size_t(s.gnm_ethnicity - 1)] = 1.0f;
                }
                const std::vector<float> id = gnm::sample_identity(cond, s.gnm_seed++);
                for (std::size_t i = 0; i < d.raw.gnm.size() && i < id.size(); ++i)
                    d.raw.gnm[i] = std::clamp(id[i], -mimic::kGnmLimit, mimic::kGnmLimit);
                committed = true;
            }
            kit::tooltip("Draws a head from GNM's semantic sampler for this population, then moves to the next seed");
            ImGui::SameLine();
            if (ImGui::Button("Mirror##gnm")) {
                const std::vector<float> m = gnm::mirror_identity(std::span<const float>(d.raw.gnm));
                for (std::size_t i = 0; i < d.raw.gnm.size() && i < m.size(); ++i) d.raw.gnm[i] = m[i];
                committed = true;
            }
            kit::tooltip("Swaps the head's left and right (GNM's components are not mirror pairs, so this is the best "
                         "least-squares fit to the mirrored shape)");
            ImGui::SameLine();
            if (ImGui::Button("Symmetrize##gnm")) {
                const std::vector<float> m = gnm::symmetrize_identity(std::span<const float>(d.raw.gnm));
                for (std::size_t i = 0; i < d.raw.gnm.size() && i < m.size(); ++i) d.raw.gnm[i] = m[i];
                committed = true;
            }
            kit::tooltip("Averages the head with its mirror");
            ImGui::SameLine();
            if (ImGui::Button("Reset GNM")) {
                d.raw.gnm.fill(0.0f);
                committed = true;
            }
            // The head components grouped by the face region each moves most (GNM's vertex groups),
            // largest reach first, so the 170 rows read as Nose, Jaw, Forehead ... rather than a list.
            struct GnmRegionRows {
                std::string label;
                std::vector<std::size_t> rows;
            };
            static const std::vector<GnmRegionRows> regions = [&names] {
                std::vector<GnmRegionRows> out;
                std::vector<std::pair<float, std::size_t>> order;
                for (std::size_t i = 0; i < names.size() && i < mimic::kGnmIdentityCount; ++i)
                    if (names[i].starts_with("head")) order.push_back({gnm::identity_reach(i), i});
                std::stable_sort(order.begin(), order.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
                for (const auto& [reach, i] : order) {
                    const auto share = gnm::identity_regions(i);
                    std::string label = share.empty() ? std::string("Other") : share.front().region;
                    if (label.ends_with("_region")) label.resize(label.size() - 7);
                    for (char& c : label) c = c == '_' ? ' ' : c;
                    if (!label.empty()) label[0] = char(std::toupper(static_cast<unsigned char>(label[0])));
                    auto it = std::find_if(out.begin(), out.end(), [&](const GnmRegionRows& r) { return r.label == label; });
                    if (it == out.end()) out.push_back({label, {}}), it = out.end() - 1;
                    it->rows.push_back(i);
                }
                return out;
            }();
            for (const GnmRegionRows& r : regions) {
                int set = 0;
                for (const std::size_t i : r.rows) set += d.raw.gnm[i] != 0.0f;
                const std::string head = std::format("{} ({}{})###gnm_region_{}", r.label, r.rows.size(),
                                                     set ? std::format(", {} set", set) : std::string{}, r.label);
                if (!ImGui::TreeNode(head.c_str())) continue;
                kit::begin_props();
                for (const std::size_t i : r.rows) {
                    const std::string tip = std::format("{}: up to {:.1f} mm per standard deviation", names[i],
                                                        gnm::identity_reach(i) * 1e3f);
                    committed |= float_row(names[i].c_str(), d.raw.gnm[i], -5.0f, 5.0f, 0.0f, "%.2f", tip.c_str());
                }
                kit::end_props();
                ImGui::TreePop();
            }
        }
    }
    // Eyebrow groom (ADR-0630): strand density, thickness, arch, hair length, head and tail (ADR-1365).
    {
        const auto bc = mimic::brow_controls();
        int edited = 0;
        for (const auto& c : bc)
            edited += d.raw.brows.*c.field != c.neutral;
        for (const auto& c : mimic::brow_side_controls()) edited += d.raw.brow_side.*c.field != 0.0f;
        const std::string badge = edited ? std::format("{} edited", edited) : std::string{};
        if ((s.filter.empty() || kit::contains_icase("brows eyebrows", s.filter)) &&
            kit::component_card("Brows", kit::Icon::Entity, tk::kAccent, nullptr, badge, !s.filter.empty())) {
            ImGui::Checkbox("Per side##brows", &s.brow_sides);
            kit::tooltip("Show left-minus-right rows (ADR-1365): the left brow grows from the value plus the side "
                         "value, the right from it minus");
            kit::begin_props();
            for (const auto& c : bc) {
                const std::string label(c.label);
                committed |= float_row(label.c_str(), d.raw.brows.*c.field, c.min, c.max, c.neutral);
                const int si = mimic::brow_side_control_index(c.name);
                if (si < 0) continue;
                const auto& sc = mimic::brow_side_controls()[std::size_t(si)];
                float& v = d.raw.brow_side.*sc.field;
                if (!s.brow_sides && v == 0.0f) continue;
                const std::string side = std::format("  left - right##brow_side_{}", sc.name);
                committed |= float_row(side.c_str(), v, -sc.limit, sc.limit, 0.0f, "%.2f",
                                       "Positive is more on the character's left");
            }
            kit::end_props();
        }
    }
    // Natural asymmetry (ADR-0648): strength and pattern.
    if ((s.filter.empty() || kit::contains_icase("asymmetry symmetry", s.filter)) &&
        kit::component_card("Asymmetry", kit::Icon::Entity, tk::kAccent, nullptr,
                            d.raw.asymmetry != 0.0f ? std::format("pattern {}", d.raw.asymmetry_seed) : std::string{},
                            !s.filter.empty())) {
        kit::begin_props();
        committed |= float_row("Strength", d.raw.asymmetry, 0.0f, 2.0f, 0.0f, "%.2f",
                               "0 is mirror-symmetric; 1 is a typical adult (about 0.8 mm across the face, a stronger "
                               "dominant arm)");
        kit::end_props();
        if (ImGui::Button("New pattern")) {
            d.raw.asymmetry_seed = d.raw.asymmetry_seed * 1664525u + 1013904223u;
            if (d.raw.asymmetry == 0.0f) d.raw.asymmetry = 1.0f;
            committed = true;
        }
        kit::tooltip("Draws a different left-right pattern at the same strength");
    }
    // Anatomical detail (ADR-0790, ADR-1363): off by default; adult bodies only.
    // ADR-2670: never offered for a child; generate() forces it off below 18 in any case (ADR-2490).
    if (!mimic::is_child_age(d.raw.age_years) &&
        (s.filter.empty() || kit::contains_icase("anatomical detail genitals", s.filter))) {
        const mimic::Genitals& g = d.raw.genitals;
        if (kit::component_card("Anatomical detail", kit::Icon::Entity, tk::kAccent, nullptr,
                                g.enabled() ? std::string("on") : std::string{}, false)) {
            kit::begin_props();
            for (const mimic::GenitalControlInfo& c : mimic::genital_controls()) {
                if (c.name != "vulva" && !d.raw.genitals.enabled()) continue;
                const std::string label(c.label);
                committed |= float_row(label.c_str(), d.raw.genitals.*c.field, c.min, c.max, 0.0f, "%.2f");
            }
            kit::end_props();
            ImGui::TextDisabled("Adults only; changes the body's topology (more vertices at the groin).");
        }
    }
    // Raw identity components (the scan model's shape space), for fine control.
    if (kit::component_card("Identity", kit::Icon::Entity, tk::kAccent, nullptr, {}, false)) {
        ImGui::TextDisabled("The scan model's own shape components (body 0-19, head 20-39, hands 40-44).");
        kit::begin_props();
        const auto names = mimic::identity_names();
        for (std::size_t i = 0; i < names.size(); ++i) {
            const std::string label(names[i]);
            committed |= float_row(label.c_str(), d.raw.identity[i], -3.0f, 3.0f, 0.0f);
        }
        kit::end_props();
    }

    // Look: skin, eyes, hair colour, maps.
    mimic::Look& l = s.look;
    if (kit::component_card("Skin & eyes", kit::Icon::Material, tk::kSuccess, nullptr, {}, false)) {
        kit::begin_props();
        const mimic::Look def;
        committed |= float_row("Tone", l.skin.tone, 0.0f, 1.0f, def.skin.tone, "%.2f", "Very light .. very deep");
        committed |= float_row("Warmth", l.skin.warmth, 0.0f, 1.0f, def.skin.warmth, "%.2f", "Rose .. gold undertone");
        kit::end_props();
        committed |= skin_tone_picker("skin_tone", l.skin);
        kit::begin_props();
        committed |= float_row("Flush", l.skin.flush, 0.0f, 1.0f, def.skin.flush, "%.2f",
                               "Colour in cheeks, nose, ears and lips");
        committed |= float_row("Freckles", l.skin.freckles, 0.0f, 1.0f, def.skin.freckles);
        committed |= float_row("Stubble", l.skin.stubble, 0.0f, 1.0f, def.skin.stubble);
        committed |= float_row("Brow density", l.skin.brows, 0.0f, 1.0f, def.skin.brows);
        committed |= float_row("Pores", l.skin.pores, 0.0f, 2.0f, def.skin.pores, "%.2f", "Relief in the normal map");
        committed |= color_row("Iris", l.skin.iris_color);
        committed |= color_row("Hair & brows", l.skin.hair_color);
        kit::end_props();
        committed |= hair_pigment_picker("hair_pigment", l.skin.hair_color);
        kit::begin_props();
        committed |= color_row("Flat skin", l.flat_color);
        kit::tooltip("Skin colour when saved without textures");
        static constexpr const char* kSizes[] = {"No textures", "1024", "2048", "4096"};
        static constexpr std::uint32_t kSize[] = {0, 1024, 2048, 4096};
        int at = 0;
        for (int i = 0; i < 4; ++i)
            if (kSize[i] == l.texture_size) at = i;
        if (ImGui::Combo(kit::prop("Saved maps"), &at, kSizes, 4)) l.texture_size = kSize[at], committed = true;
        kit::tooltip("Procedural skin, eye and mouth maps baked when saving (2048: about 3 s)");
        if (l.texture_size != 0 && ImGui::Checkbox(kit::prop("Expression wrinkles"), &l.wrinkles)) committed = true;
        if (l.texture_size != 0) kit::tooltip("Bake animated wrinkle maps that the renderer blends as the face moves");
        if (ImGui::Checkbox(kit::prop("Preview maps"), &s.preview_textures)) committed = true;
        kit::tooltip("Bake small maps for the preview (about 0.2 s after each change)");
        kit::end_props();
    }
    // Scalp groom (ADR-0638, ADR-0640): style, then the HairShape controls grouped as
    // mimic::hair_controls() names them. The badge counts controls moved off neutral.
    {
        const auto hc = mimic::hair_controls();
        int edited = 0;
        for (const auto& c : hc)
            edited += l.hair.*c.field != c.neutral;
        edited += !l.haircut.empty(); // ADR-2671
        const std::string badge = edited ? std::format("{} edited", edited) : std::string{};
        if ((s.filter.empty() || kit::contains_icase("hair groom hairstyle haircut fringe bangs ponytail bun", s.filter)) &&
            kit::component_card("Hair", kit::Icon::Material, tk::kSuccess, nullptr, badge, !s.filter.empty())) {
            kit::begin_props();
            const auto labels = mimic::hair_style_labels();
            int st = int(l.hair_style);
            if (ImGui::BeginCombo(kit::prop("Style"), std::string(labels[std::size_t(st)]).c_str())) {
                for (std::size_t i = 0; i < labels.size(); ++i)
                    if (ImGui::Selectable(std::string(labels[i]).c_str(), int(i) == st))
                        l.hair_style = mimic::HairStyle(i), committed = true;
                ImGui::EndCombo();
            }
            // ADR-2671: a barber's haircut (ADR-2663), grown as strands when the character is saved.
            {
                const std::string current = l.haircut.empty() ? std::string("None (card style)") : haircut_label(l.haircut);
                if (ImGui::BeginCombo(kit::prop("Haircut"), current.c_str())) {
                    if (ImGui::Selectable("None (card style)", l.haircut.empty())) l.haircut.clear(), committed = true;
                    for (const std::string_view name : groom::hairstyle_names()) {
                        const std::string label = haircut_label(name);
                        if (ImGui::Selectable(label.c_str(), l.haircut == name)) l.haircut = std::string(name), committed = true;
                    }
                    ImGui::EndCombo();
                }
                kit::tooltip("A procedural haircut (cut, parting, fringe, gather and curl) grown strand by strand over this "
                             "head; saving writes it as assets/hair/<name>.vgroom for the Hair panel");
            }
            if (l.hair_style != mimic::HairStyle::None) {
                committed |= float_row("Overall length", l.hair_length, 0.3f, 2.0f, 1.0f);
                committed |= float_row("Density", l.hair_density, 0.25f, 2.0f, 1.0f);
                int seed = int(l.hair_seed);
                if (ImGui::InputInt(kit::prop("Seed"), &seed)) l.hair_seed = std::uint32_t(std::max(seed, 0));
                committed |= ImGui::IsItemDeactivatedAfterEdit();
                std::string_view group;
                for (const auto& c : hc) {
                    if (c.group != group) {
                        group = c.group;
                        kit::section_label(std::string(group).c_str());
                    }
                    const std::string label(c.label);
                    committed |= float_row(label.c_str(), l.hair.*c.field, c.min, c.max, c.neutral);
                }
                if (edited && ImGui::Button("Reset groom")) l.hair = {}, committed = true;
                // ADR-2629: the same hairstyle as cards in the model, or as strands the Hair panel edits.
                static constexpr const char* kAs[] = {"Cards", "Strands"};
                int as = s.strand_hair ? 1 : 0;
                if (kit::segmented("##hair_as", &as, kAs, 2)) s.strand_hair = as == 1;
                kit::tooltip("Cards: hair cards in the saved model, cheapest. Strands: simulated strand hair saved as "
                             "assets/hair/<name>.vgroom; Save & Place gives the character a Groom that draws it, edited in the Hair panel");
            }
            kit::end_props();
            ImGui::TextDisabled(!l.haircut.empty() ? "The preview shows the card style; saving grows the haircut as strands "
                                                     "on a bald model, in the hair colour and hairline set here."
                                : s.strand_hair && l.hair_style != mimic::HairStyle::None
                                    ? "The preview shows cards; saving grows the hairstyle as strands on a bald model."
                                    : "Hair cards grow on this body's scalp; they follow on release.");
        }
    }
    // Facial hair (ADR-0638): style and the BeardShape controls.
    if ((s.filter.empty() || kit::contains_icase("beard moustache mustache facial hair goatee", s.filter)) &&
        kit::component_card("Facial hair", kit::Icon::Material, tk::kSuccess, nullptr, {}, !s.filter.empty())) {
        kit::begin_props();
        const auto labels = mimic::beard_style_labels();
        int st = int(l.beard_style);
        if (ImGui::BeginCombo(kit::prop("Style"), std::string(labels[std::size_t(st)]).c_str())) {
            for (std::size_t i = 0; i < labels.size(); ++i)
                if (ImGui::Selectable(std::string(labels[i]).c_str(), int(i) == st))
                    l.beard_style = mimic::BeardStyle(i), committed = true;
            ImGui::EndCombo();
        }
        if (l.beard_style != mimic::BeardStyle::None)
            for (const auto& c : mimic::beard_controls()) {
                const std::string label(c.label);
                committed |= float_row(label.c_str(), l.beard.*c.field, c.min, c.max, c.neutral);
            }
        kit::end_props();
        ImGui::TextDisabled("Facial hair moves with the jaw and mouth shapes.");
    }
    committed |= wardrobe_card(s);     // ADR-2662
    committed |= accessories_card(s);  // ADR-2662
    if (kit::component_card("Export", kit::Icon::Save, tk::kAccent, nullptr, {}, false)) {
        kit::begin_props();
        ImGui::Checkbox(kit::prop("Baked LODs"), &s.lods);
        kit::tooltip("Four levels of detail in the saved file (MSFT_lod, about 2 s)");
        kit::end_props();
    }
    return committed;
}

constexpr std::uint32_t kPreviewW = 384, kPreviewH = 512;

} // namespace

// Live preview: the current body, CPU-skinned into the chosen pose, drawn into a private scene
// with a studio light and a floor. It re-renders only when the body, pose, colour, shading or
// camera change, so an idle Creator costs nothing.
struct Editor::CharacterPreview {
    render::GpuContext* gpu{nullptr};
    std::unique_ptr<runtime::SceneView> view;
    rhi::TextureHandle target;
    Scene scene;
    Entity body;
    bool dirty{true}, rendered{false}, failed{false};
    // What is shown.
    std::optional<anatomy::BodyParams> params;
    int pose{-1};
    math::Vec3 color{};
    bool clay{false};
    float yaw{20.0f}, pitch{-8.0f}, zoom{1.0f};
    float height{1.75f};
    int expression{0}; // index into anatomy::expression_presets()
    anatomy::Body cached;
    std::uint64_t generation{0};            // bumped whenever `cached` is replaced
    anatomy::Body faced;                    // `cached` wearing the expression (when one is shown)
    // Expression shapes (about 160 ms for MIMIC) are made on a worker for `cached`; shapes made for an
    // earlier body of the same vertex count stand in meanwhile (a drag keeps the topology).
    std::vector<anatomy::Expression> shapes;
    std::uint64_t shapes_generation{~0ull};
    std::size_t shapes_vertices{0};
    std::future<std::pair<std::uint64_t, std::pair<std::size_t, std::vector<anatomy::Expression>>>> shapes_job;
    // Alive (ADR-2634): the Expression and Eyes layers' performers run on the preview, so the
    // character blinks, glances about, breathes, follows the pointer and reacts to edits while it is
    // being shaped. The pose is fitted once per body and pose; each step only turns the chest, neck
    // and head (anatomy::add_turns) and re-applies the face weights.
    bool alive{true};
    animation::ExpressionPerformer performer{7};
    animation::GazePerformer gaze{11};
    animation::ExpressionPerformerFrame face;
    animation::GazePerformerFrame look;
    bool life_started{false};
    float life_time{0}, life_accum{0}, mood_time{0}, idle_wait{6.0f};
    std::uint32_t life_rng{0x9e3779b9u};
    bool was_editing{false};
    void step_life(std::optional<ImVec2> pointer, bool editing);
    std::optional<anatomy::Pose> fitted;    // pose(cached, pose id)
    std::uint64_t fitted_generation{~0ull};
    int fitted_pose{-1};
    std::vector<math::Vec3> positions, normals;
    // MIMIC: opaque parts only, coloured per vertex from the parts' colours and maps.
    bool vertex_colored{false};
    std::vector<std::uint32_t> preview_indices, colors;
};

// One step of the preview's life (ADR-2634), at most 30 a second so an idle Creator stays cheap.
// Where it looks: at the pointer over the preview, at the camera while an edit is being made, and
// otherwise about the room (the Eyes layer's own glances). Finished edits get a reaction.
void Editor::CharacterPreview::step_life(std::optional<ImVec2> pointer, bool editing) {
    CharacterPreview& pv = *this;
    const float dt = std::clamp(ImGui::GetIO().DeltaTime, 0.0f, 0.1f);
    pv.life_accum += dt;
    if (pv.life_started && pv.life_accum < 1.0f / 30.0f) return;
    const float step = pv.life_started ? std::min(pv.life_accum, 0.1f) : 0.0f;
    pv.life_accum = 0.0f;
    pv.life_time += step;
    const auto rnd = [&pv] {
        pv.life_rng ^= pv.life_rng << 13, pv.life_rng ^= pv.life_rng >> 17, pv.life_rng ^= pv.life_rng << 5;
        return float(pv.life_rng >> 8) * (1.0f / 16777216.0f);
    };
    // The camera's direction from the character: yaw + to its left, pitch + above.
    const float cam_yaw = std::remainder(pv.yaw, 360.0f);
    const bool camera_in_front = std::abs(cam_yaw) < 110.0f;
    if (pointer && camera_in_front)
        pv.gaze.look_at(std::clamp(cam_yaw - pointer->x * 30.0f, -70.0f, 70.0f), std::clamp(pointer->y * 22.0f - pv.pitch * 0.5f, -25.0f, 25.0f));
    else if (editing && camera_in_front)
        pv.gaze.look_at(std::clamp(cam_yaw, -70.0f, 70.0f), std::clamp(-pv.pitch * 0.5f, -20.0f, 20.0f));
    else
        pv.gaze.clear_target();
    if (editing && !pv.was_editing) {
        pv.performer.emotion = "listening";
        pv.performer.intensity = 1.0f;
        pv.mood_time = 0.0f;
    } else if (!editing && pv.was_editing) {
        // A finished edit: a brief, varied acknowledgement and a smile that fades.
        static constexpr std::string_view kAck[] = {"brow_flash", "nod", "listen", "brow_flash"};
        (void)pv.performer.react(kAck[std::min<std::size_t>(std::size_t(rnd() * 4.0f), 3)], 0.8f);
        pv.performer.emotion = "happy";
        pv.performer.intensity = 0.35f + 0.3f * rnd();
        pv.mood_time = 2.5f;
        pv.idle_wait = 6.0f + 8.0f * rnd();
    }
    pv.was_editing = editing;
    if (!editing && pv.mood_time > 0.0f && (pv.mood_time -= step) <= 0.0f) pv.performer.emotion = "neutral";
    if (!editing && !pointer && (pv.idle_wait -= step) <= 0.0f) {
        static constexpr std::string_view kIdle[] = {"think", "listen", "brow_flash", "hesitate"};
        (void)pv.performer.react(kIdle[std::min<std::size_t>(std::size_t(rnd() * 4.0f), 3)], 0.6f);
        pv.idle_wait = 7.0f + 9.0f * rnd();
    }
    pv.face = pv.performer.step(step, anatomy::expression_names());
    animation::EyeBias bias;
    bias.pitch = pv.face.eye_pitch;
    bias.yaw = pv.face.eye_yaw;
    bias.lid = pv.face.lid;
    bias.blink_rate = pv.face.blink_rate;
    bias.wander = pv.face.wander;
    pv.look = pv.gaze.step(step, bias);
    pv.life_started = true;
    pv.dirty = true;
}

void Editor::CharacterPreviewDeleter::operator()(CharacterPreview* p) const noexcept {
    if (!p) return;
    if (p->target && p->gpu) p->gpu->device().destroy(p->target);
    delete p;
}

Status Editor::render_character_preview(rhi::CommandBuffer& cmd) {
    CharacterPreview* pv = character_preview_.get();
    if (!pv || !show_character_creator_ || !cache_ || !pv->dirty || pv->failed || !pv->params) return {};
    GAMUT_PROFILE_SCOPE("editor.character_preview");
    pv->dirty = false;
    if (!pv->view) {
        auto v = runtime::SceneView::create(gpu_, rhi::Format::RGBA8_UNORM);
        if (!v) {
            pv->failed = true;
            return {};
        }
        pv->view = std::move(v).value();
        render::RenderSettings rs = render::RenderSettings::preset(render::QualityTier::Medium);
        rs.taa = false;
        rs.auto_exposure = false;
        rs.bloom = false;
        rs.fxaa = true;
        rs.shadow_cascades = 1;
        rs.shadow_resolution = 1024;
        pv->view->renderer().set_settings(rs);
        // Studio: key light with shadows, soft sky, a floor disc.
        Scene& s = pv->scene;
        const Entity sun = s.create("Key Light");
        s.world().get<Transform>(sun)->rotation = math::Quat::euler(math::radians(-50.0f), math::radians(35.0f), 0.0f);
        auto& l = s.world().add<LightComponent>(sun);
        l.type = LightComponent::Type::Directional;
        l.color = {1.0f, 0.97f, 0.92f, 1};
        l.intensity = 2.4f;
        l.shadows = true;
        auto& env = s.world().add<gameplay::EnvironmentComponent>(s.create("Environment"));
        env.sky_zenith = {0.30f, 0.32f, 0.36f, 1};
        env.sky_horizon = {0.46f, 0.48f, 0.52f, 1};
        env.ground = {0.16f, 0.16f, 0.17f, 1};
        env.ambient_intensity = 0.4f;
        env.bloom_intensity = 0.0f;
        env.vignette = 0.0f;
        env.auto_exposure = false;
        const Entity floor = s.create("Floor");
        s.world().get<Transform>(floor)->scale = {3.0f, 0.02f, 3.0f};
        s.world().get<Transform>(floor)->position = {0, -0.01f, 0};
        auto& fm = s.world().add<MeshRendererComponent>(floor);
        fm.primitive = "cylinder";
        fm.base_color = {0.22f, 0.22f, 0.24f, 1};
        fm.roughness = 0.9f;
        pv->body = s.create("Body");
        s.world().add<MeshRendererComponent>(pv->body);
    }
    if (!pv->target) {
        rhi::TextureDesc d;
        d.name = "character_preview";
        d.format = rhi::Format::RGBA8_UNORM;
        d.width = kPreviewW;
        d.height = kPreviewH;
        d.usage = rhi::TextureUsageSampled | rhi::TextureUsageColorTarget;
        auto t = gpu_.device().create_texture(d);
        if (!t) {
            pv->failed = true;
            return {};
        }
        pv->target = *t;
    }
    // Mesh (the body itself is regenerated by the panel when the sliders change).
    if (pv->cached.positions.empty()) return {};
    const auto list = anatomy::poses();
    if (!pv->fitted || pv->fitted_generation != pv->generation || pv->fitted_pose != pv->pose) {
        // Fitting the pose to the skin takes several milliseconds: once per body and pose.
        pv->fitted = anatomy::pose(pv->cached, list[std::size_t(std::clamp(pv->pose, 0, int(list.size()) - 1))].id);
        pv->fitted_generation = pv->generation;
        pv->fitted_pose = pv->pose;
    }
    if (!pv->fitted) return {};
    anatomy::Pose P = *pv->fitted;
    const anatomy::Body* shown = &pv->cached;
    const bool life = pv->alive && pv->life_started;
    if (life) {
        // Head and neck share the turn 40/60 as the runtime Eyes layer does; the chest breathes.
        const auto joint = [&](std::string_view n) {
            for (std::size_t j = 0; j < pv->cached.joints.size(); ++j)
                if (pv->cached.joints[j].name == n) return int(j);
            return -1;
        };
        const float yaw = pv->look.head_yaw + pv->face.head_yaw, pitch = pv->look.head_pitch + pv->face.head_pitch;
        const float roll = pv->face.head_roll;
        const auto turn = [](float y, float p, float r) {
            // + yaw to the character's left (about +Y), + pitch up (about -X), + roll to the left shoulder (about -Z).
            return math::Quat::axis_angle({0, 1, 0}, math::radians(y)) * math::Quat::axis_angle({1, 0, 0}, math::radians(-p)) *
                   math::Quat::axis_angle({0, 0, 1}, math::radians(-r));
        };
        const float breath = std::sin(pv->life_time * 2.0f * math::kPi / 4.2f);
        const anatomy::JointTurn turns[] = {
            {joint("Chest"), math::Quat::axis_angle({1, 0, 0}, math::radians(-0.8f * breath))},
            {joint("Neck"), turn(yaw * 0.4f, pitch * 0.4f, roll * 0.4f)},
            {joint("Head"), turn(yaw * 0.6f, pitch * 0.6f, roll * 0.6f)},
        };
        anatomy::add_turns(pv->cached, P, turns);
    }
    const bool have_shapes = !pv->shapes.empty() && pv->shapes_vertices == pv->cached.positions.size();
    if (have_shapes && (pv->expression > 0 || life)) {
        const auto presets = anatomy::expression_presets();
        auto w = anatomy::expression_weights(presets[std::size_t(std::clamp(pv->expression, 0, int(presets.size()) - 1))].id);
        if (life) {
            // The performer's emotion adds to the chosen preset; the gaze owns blinks and eyeLook.
            const auto names = anatomy::expression_names();
            w.resize(names.size(), 0.0f);
            const float lid = std::max(pv->look.blink, std::clamp(pv->look.lid + pv->face.lid, 0.0f, 1.0f));
            static constexpr std::string_view kLook[8] = {"eyeLookDownLeft",  "eyeLookInLeft",  "eyeLookOutLeft",  "eyeLookUpLeft",
                                                          "eyeLookDownRight", "eyeLookInRight", "eyeLookOutRight", "eyeLookUpRight"};
            for (std::size_t i = 0; i < names.size(); ++i) {
                float v = w[i] + (i < pv->face.weights.size() ? pv->face.weights[i] : 0.0f);
                if (names[i].starts_with("eyeBlink")) v = std::max(v, lid);
                if (names[i].starts_with("eyeWide")) v += pv->look.wide * (1.0f - lid);
                for (std::size_t k = 0; k < 8; ++k)
                    if (names[i] == kLook[k]) v = pv->look.look[k];
                w[i] = std::clamp(v, 0.0f, 1.0f);
            }
        }
        pv->faced.joints = pv->cached.joints;
        pv->faced.skin_joints = pv->cached.skin_joints;
        pv->faced.skin_weights = pv->cached.skin_weights;
        anatomy::apply_expressions(pv->cached, pv->shapes, w, pv->faced.positions, pv->faced.normals);
        shown = &pv->faced;
    }
    anatomy::skin(*shown, P, pv->positions, pv->normals);
    ProceduralMesh mesh;
    mesh.positions = pv->positions;
    mesh.normals = pv->normals;
    mesh.uvs.reserve(pv->cached.uvs.size());
    for (const auto& uv : pv->cached.uvs) mesh.uvs.push_back({uv[0], uv[1]});
    mesh.indices = pv->vertex_colored ? pv->preview_indices : pv->cached.indices;
    if (pv->vertex_colored && !pv->clay) mesh.colors = pv->colors;
    auto published = publish_mesh(std::move(mesh));
    if (!published) return std::move(published).error();
    Scene& s = pv->scene;
    s.world().add<ProceduralMeshComponent>(pv->body).mesh = *published;
    auto* mr = s.world().get<MeshRendererComponent>(pv->body);
    mr->base_color = pv->clay             ? math::Color{0.72f, 0.70f, 0.67f, 1}
                     : pv->vertex_colored ? math::Color{1, 1, 1, 1}
                                          : math::Color{pv->color.x, pv->color.y, pv->color.z, 1};
    mr->roughness = pv->clay ? 0.95f : 0.55f;
    s.update_transforms();
    // Orbit camera round the body's middle.
    const float h = std::max(pv->height, 0.5f);
    // Zooming in moves the aim from the body's middle up to the face.
    const float zoom = std::clamp(pv->zoom, 0.4f, 6.0f);
    const float to_face = std::clamp((zoom - 1.5f) / 2.5f, 0.0f, 1.0f);
    const math::Vec3 target{0, h * (0.49f + (0.925f - 0.49f) * to_face * to_face * (3.0f - 2.0f * to_face)), 0};
    const float yaw = math::radians(pv->yaw), pitch = math::radians(pv->pitch);
    const float fov = math::radians(30.0f);
    const float dist = h * 0.68f / std::tan(fov * 0.5f) / zoom;
    const math::Vec3 back{std::sin(yaw) * std::cos(pitch), -std::sin(pitch), std::cos(yaw) * std::cos(pitch)};
    render::Camera3D cam = render::Camera3D::look_at(target + back * dist, target);
    cam.fov_y = fov;
    cam.z_near = 0.05f;
    cam.z_far = dist + 10.0f;
    runtime::SceneViewOptions opt;
    opt.draw_ui = false;
    opt.mode = runtime::ViewMode::ThreeD;
    opt.camera_3d = &cam;
    opt.settings.fallback_camera = cam;
    pv->view->renderer().reset_adaptation();
    pv->view->renderer().reset_history();
    const bool was_capturing = cache_->capturing_probes();
    cache_->set_capturing_probes(true);
    auto stats = pv->view->render(cmd, s, *cache_, pv->target, kPreviewW, kPreviewH, opt);
    cache_->set_capturing_probes(was_capturing);
    if (!stats) return std::move(stats).error();
    pv->rendered = true;
    return {};
}

void Editor::draw_character_creator() {
    if (!show_character_creator_) return;
    ImGui::SetNextWindowSize(ImVec2(420, 720), ImGuiCond_FirstUseEver);
    if (!ImGui::Begin(panel_title(Panel::CharacterCreator), &show_character_creator_)) {
        character_creator_focused_ = false;
        ImGui::End();
        return;
    }
    namespace tk = ui::tokens;
    CreatorState& s = state();
    anatomy::BodyParams& p = s.params;
    if (static bool once = false; !once) {
        // GAMUT_CREATOR_PREVIEW=mimic,... opens on MIMIC Human (screenshots, QA).
        once = true;
        if (const char* env = std::getenv("GAMUT_CREATOR_PREVIEW"); env && std::string_view(env).find("mimic") != std::string_view::npos) {
            s.model = CreatorModel::Mimic;
            // ...,outfit:casual dresses the character and ...,filter:wardrobe filters the cards (ADR-2662).
            for (const auto part : std::views::split(std::string_view(env), ',')) {
                const std::string_view tok(part.begin(), part.end());
                if (tok.starts_with("outfit:")) s.look.outfit = mimic::outfit_preset(tok.substr(7));
                else if (tok.starts_with("filter:")) s.filter = std::string(tok.substr(7));
                else if (tok.starts_with("age:")) // ADR-2670: ...,age:9 opens on a child
                    s.design.raw.age_years = mimic::clamp_child_age(std::strtof(std::string(tok.substr(4)).c_str(), nullptr));
            }
        }
    }

    ImGui::PushTextWrapPos(0);
    ImGui::TextColored(tk::kTextMuted,
                       "Shape a body with Gamut Anatomy, then save it as a rigged character that plays every starter clip.");
    ImGui::PopTextWrapPos();

    // Model: the stylised mannequin or the scan-derived MIMIC Human.
    {
        static constexpr const char* kModels[] = {"Mannequin", "MIMIC Human"};
        int m = int(s.model);
        if (kit::segmented("##model", &m, kModels, 2)) s.model = CreatorModel(m);
        kit::tooltip("MIMIC Human: scan-derived body with eyes, teeth, 52 face shapes, skin maps and hair");
    }
    const bool is_mimic = s.model == CreatorModel::Mimic;

    // Undo and redo (ADR-2662): the Creator keeps its own history of the character, so Ctrl+Z here
    // steps back through character edits rather than scene edits.
    character_creator_focused_ = is_mimic && ImGui::IsWindowFocused(ImGuiFocusedFlags_RootAndChildWindows);
    if (is_mimic) {
        const auto apply = [&s](const mimic::CharacterState* st) {
            if (!st) return;
            s.design = st->design;
            s.look = st->look;
        };
        ImGui::BeginDisabled(!s.history.can_undo());
        if (ImGui::Button("Undo")) apply(s.history.undo());
        ImGui::EndDisabled();
        if (s.history.can_undo()) kit::tooltip(std::format("Undo {} ({})", s.history.undo_label(), shortcuts_.label(ShortcutAction::Undo)).c_str());
        ImGui::SameLine(0, 4);
        ImGui::BeginDisabled(!s.history.can_redo());
        if (ImGui::Button("Redo")) apply(s.history.redo());
        ImGui::EndDisabled();
        if (s.history.can_redo()) kit::tooltip(std::format("Redo {} ({})", s.history.redo_label(), shortcuts_.label(ShortcutAction::Redo)).c_str());
        if (s.history.size() > 1) {
            ImGui::SameLine();
            ImGui::TextDisabled("%zu of %zu", s.history.position() + 1, s.history.size());
        }
        if (character_creator_focused_ && !ImGui::GetIO().WantTextInput && !ImGui::IsAnyItemActive()) {
            if (shortcut_pressed(ShortcutAction::Undo)) apply(s.history.undo());
            else if (shortcut_pressed(ShortcutAction::Redo)) apply(s.history.redo());
        }
    }

    // Name and existing bodies.
    kit::begin_props();
    ImGui::InputText(kit::prop("Name"), &s.name);
    if (db_) {
        if (!s.files_scanned) {
            s.files_scanned = true;
            s.files.clear();
            for (const auto& r : db_->records())
                if (r.path.ends_with(".gbody")) s.files.push_back(r.path);
            // .gbody is not a cooked asset type; also look on disk.
            std::error_code ec;
            const fs::Path dir = db_->assets_dir() / "characters";
            for (const auto& e : std::filesystem::directory_iterator(dir, ec))
                if (e.path().extension() == ".gbody") {
                    const std::string rel = "characters/" + e.path().filename().string();
                    if (std::find(s.files.begin(), s.files.end(), rel) == s.files.end()) s.files.push_back(rel);
                }
            std::sort(s.files.begin(), s.files.end());
        }
        if (ImGui::BeginCombo(kit::prop("Open"), "Saved bodies...")) {
            if (s.files.empty()) ImGui::TextDisabled("No .gbody files in this project yet");
            for (const std::string& f : s.files)
                if (ImGui::Selectable(f.c_str())) {
                    auto text = fs::read_text(db_->assets_dir() / f);
                    if (text && mimic::is_mimic_text(*text)) {
                        auto parsed = mimic::parse_text(*text);
                        auto look = mimic::parse_look(*text);
                        s.model = CreatorModel::Mimic;
                        s.design = parsed.design;
                        s.look = look.look;
                        s.name = std::filesystem::path(f).stem().string();
                        s.history_label = "Open " + s.name;
                        for (const auto& w : parsed.warnings)
                            notify("Open body: " + w, true);
                        for (const auto& w : look.warnings)
                            notify("Open body: " + w, true);
                    } else if (text) {
                        auto parsed = anatomy::parse_params(*text);
                        p = parsed.params;
                        s.model = CreatorModel::Mannequin;
                        s.name = std::filesystem::path(f).stem().string();
                        for (const auto& w : parsed.warnings) notify("Open body: " + w, true);
                    } else {
                        notify("Open body: " + text.error().message, true);
                    }
                }
            if (ImGui::Selectable("Rescan")) s.files_scanned = false;
            ImGui::EndCombo();
        }
    }
    kit::end_props();

    // Live preview: drag to turn, wheel to zoom; Clay shows the form without skin colour.
    std::optional<ImVec2> pointer; // over the preview, -1..1 across and up
    bool preview_open = false;
    if (CharacterPreview* pv = character_preview_.get();
        pv && kit::component_card("Preview", kit::Icon::Model, tk::kAccent, nullptr, {}, true)) {
        preview_open = true;
        const float avail = ImGui::GetContentRegionAvail().x;
        const float w = std::min(avail, 300.0f), hgt = w * float(kPreviewH) / float(kPreviewW);
        ImGui::SetCursorPosX(ImGui::GetCursorPosX() + (avail - w) * 0.5f);
        if (pv->rendered && pv->target) {
            ImGui::Image(ImTextureRef(ui::UiContext::texture_id(pv->target)), ImVec2(w, hgt));
        } else {
            ImGui::Dummy(ImVec2(w, hgt));
            ImGui::GetWindowDrawList()->AddText(ImGui::GetItemRectMin(), ImGui::GetColorU32(ImGuiCol_TextDisabled),
                                                pv->failed ? "Preview unavailable" : "Rendering...");
        }
        if (ImGui::IsItemHovered()) {
            const ImGuiIO& io = ImGui::GetIO();
            const ImVec2 lo = ImGui::GetItemRectMin(), hi = ImGui::GetItemRectMax();
            pointer = ImVec2(2.0f * (io.MousePos.x - lo.x) / std::max(hi.x - lo.x, 1.0f) - 1.0f,
                             1.0f - 2.0f * (io.MousePos.y - lo.y) / std::max(hi.y - lo.y, 1.0f));
            if (ImGui::IsMouseDragging(ImGuiMouseButton_Left, 0.0f) && (io.MouseDelta.x != 0 || io.MouseDelta.y != 0)) {
                pv->yaw -= io.MouseDelta.x * 0.5f;
                pv->pitch = std::clamp(pv->pitch - io.MouseDelta.y * 0.3f, -60.0f, 30.0f);
                pv->dirty = true;
            }
            if (io.MouseWheel != 0) {
                pv->zoom = std::clamp(pv->zoom * (io.MouseWheel > 0 ? 1.15f : 1.0f / 1.15f), 0.4f, 6.0f);
                pv->dirty = true;
            }
            kit::tooltip("Drag to turn, scroll to zoom");
        }
        constexpr const char* kViews[] = {"Front", "Side", "Back", "3/4", "Face"};
        constexpr float kYaw[] = {0.0f, 90.0f, 180.0f, 35.0f, 15.0f};
        for (int i = 0; i < 5; ++i) {
            if (i) ImGui::SameLine(0, 4);
            if (ImGui::SmallButton(kViews[i]))
                pv->yaw = kYaw[i], pv->pitch = i == 4 ? -2.0f : -6.0f, pv->zoom = i == 4 ? 5.5f : 1.0f, pv->dirty = true;
        }
        const auto presets = anatomy::expression_presets();
        ImGui::SetNextItemWidth(std::min(avail * 0.5f, 160.0f));
        if (ImGui::BeginCombo("Expression", std::string(presets[std::size_t(pv->expression)].label).c_str())) {
            for (int i = 0; i < int(presets.size()); ++i)
                if (ImGui::Selectable(std::string(presets[std::size_t(i)].label).c_str(), i == pv->expression)) {
                    pv->expression = i;
                    pv->dirty = true;
                }
            ImGui::EndCombo();
        }
        kit::tooltip("Previews the face shapes saved with the body (ARKit names, so the Face, Eyes and lip-sync layers can drive them)");
        if (ImGui::Checkbox("Clay", &pv->clay)) pv->dirty = true;
        kit::tooltip("Matte grey shading that shows the form without skin colour");
        ImGui::SameLine();
        if (ImGui::Checkbox("Alive", &pv->alive)) pv->dirty = true;
        kit::tooltip("The character blinks, looks about, breathes, follows the pointer and reacts to your edits, "
                     "driven by the same Expression and Eyes layers as the game (about 3 ms a step at 30 steps a second)");
    }

    bool committed = false; // an edit finished this frame (drives auto-update)

    if (is_mimic) committed |= mimic_controls(s);
    if (is_mimic) committed |= conform_card(s, *this);
    if (is_mimic) {
        // ADR-2662: record finished edits. While a slider is held the state is not committed, so one
        // drag is one undo step.
        const mimic::CharacterState now{s.design, s.look};
        if (!s.history.current()) s.history.reset(now, "Start");
        else if (!ImGui::IsAnyItemActive() && !(*s.history.current() == now))
            (void)s.history.commit(now, s.history_label.empty() ? mimic::describe_change(*s.history.current(), now) : s.history_label);
        if (!ImGui::IsAnyItemActive()) s.history_label.clear();
    }
    if (!is_mimic) {
        // Presets.
        kit::section_label("Start from");
        const float right_edge = ImGui::GetCursorScreenPos().x + ImGui::GetContentRegionAvail().x;
        const ImGuiStyle& style = ImGui::GetStyle();
        const auto wrap = [&](const char* text, bool first) {
            const float bw = ImGui::CalcTextSize(text).x + style.FramePadding.x * 2;
            if (!first && ImGui::GetItemRectMax().x + style.ItemSpacing.x + bw <= right_edge) ImGui::SameLine();
        };
        bool first = true;
        for (const anatomy::Preset& pr : anatomy::presets()) {
            const std::string label(pr.label);
            wrap(label.c_str(), first);
            first = false;
            if (ImGui::Button(label.c_str())) p = pr.params, committed = true;
        }
        wrap("Randomize", false);
        if (ImGui::Button("Randomize")) {
            static std::mt19937 rng{std::random_device{}()};
            std::normal_distribution<float> n(0.0f, 0.35f);
            std::uniform_real_distribution<float> u(0.0f, 1.0f);
            const float sex = u(rng) < 0.5f ? 0.0f : 1.0f;
            anatomy::BodyParams r;
            for (const anatomy::ParamInfo& info : anatomy::parameters()) {
                float& v = r.*info.field;
                if (info.id == "height")
                    v = (sex > 0.5f ? 176.0f : 163.0f) + n(rng) * 20.0f;
                else if (info.id == "sex")
                    v = sex;
                else
                    v = n(rng);
                v = std::clamp(v, info.min, info.max);
            }
            p = r;
            committed = true;
        }
        wrap("Reset", false);
        if (ImGui::Button("Reset")) p = {}, committed = true;

        // Sliders, grouped like Humanoit's body panel.
        (void)kit::search_input("##bodyfilter", "Filter controls", s.filter, -1);
        for (const char* group : kGroups) {
            int edited = 0, shown = 0;
            for (const anatomy::ParamInfo& info : anatomy::parameters()) {
                if (info.group != group) continue;
                if (!s.filter.empty() && !kit::contains_icase(info.label, s.filter) &&
                    !kit::contains_icase(info.id, s.filter))
                    continue;
                ++shown;
                edited += std::abs(p.*info.field - info.neutral) > 1e-4f && info.id != "height" && info.id != "sex";
            }
            if (shown == 0) continue;
            const std::string badge = edited ? std::format("{} edited", edited) : std::string{};
            if (!kit::component_card(group, kit::Icon::Entity, tk::kAccent, nullptr, badge,
                                     !s.filter.empty() || group == kGroups[0]))
                continue;
            kit::begin_props();
            for (const anatomy::ParamInfo& info : anatomy::parameters()) {
                if (info.group != group) continue;
                if (!s.filter.empty() && !kit::contains_icase(info.label, s.filter) &&
                    !kit::contains_icase(info.id, s.filter))
                    continue;
                committed |= param_row(p, info);
            }
            kit::end_props();
        }
        p = anatomy::clamp(p);

        // Skin.
        if (kit::component_card("Skin", kit::Icon::Material, tk::kSuccess, nullptr, {}, false)) {
            for (std::size_t i = 0; i < std::size(kSwatches); ++i) {
                if (i > 0) ImGui::SameLine(0, 4);
                ImGui::PushID(static_cast<int>(i));
                if (ImGui::ColorButton(kSwatches[i].name, display(kSwatches[i].color), ImGuiColorEditFlags_NoAlpha,
                                       ImVec2(26, 26)))
                    s.color = kSwatches[i].color, committed = true;
                ImGui::PopID();
            }
            kit::begin_props();
            float rgb[3] = {s.color.x, s.color.y, s.color.z};
            if (ImGui::ColorEdit3(kit::prop("Colour"), rgb, ImGuiColorEditFlags_Float))
                s.color = {rgb[0], rgb[1], rgb[2]};
            committed |= ImGui::IsItemDeactivatedAfterEdit();
            kit::end_props();
        }

        // Pose: every saved character carries all presets as Pose_* clips; this one is also written
        // into the joint nodes so the file shows it in any viewer.
        if (kit::component_card("Pose", kit::Icon::Entity, tk::kAccent, nullptr, {}, false)) {
            const auto list = anatomy::poses();
            s.pose = std::clamp(s.pose, 0, int(list.size()) - 1);
            kit::begin_props();
            const std::string current(list[std::size_t(s.pose)].label);
            if (ImGui::BeginCombo(kit::prop("Shown pose"), current.c_str())) {
                for (std::size_t i = 0; i < list.size(); ++i) {
                    const std::string label(list[i].label);
                    if (ImGui::Selectable(label.c_str(), int(i) == s.pose)) s.pose = int(i), committed = true;
                    if (ImGui::IsItemHovered()) kit::tooltip(std::string(list[i].description).c_str());
                }
                ImGui::EndCombo();
            }
            kit::end_props();
            ImGui::TextDisabled("Clips Pose_APose ... Pose_Reach are added to every saved character.");
        }
    } // mannequin controls
    if (is_mimic && kit::component_card("Pose", kit::Icon::Entity, tk::kAccent, nullptr, {}, false)) {
        const auto list = anatomy::poses();
        s.pose = std::clamp(s.pose, 0, int(list.size()) - 1);
        kit::begin_props();
        const std::string current(list[std::size_t(s.pose)].label);
        if (ImGui::BeginCombo(kit::prop("Shown pose"), current.c_str())) {
            for (std::size_t i = 0; i < list.size(); ++i) {
                const std::string label(list[i].label);
                if (ImGui::Selectable(label.c_str(), int(i) == s.pose)) s.pose = int(i), committed = true;
            }
            ImGui::EndCombo();
        }
        kit::end_props();
    }

    // Measurements: regenerate when the parameters change (a mannequin takes a few milliseconds; a
    // MIMIC body is built on a worker, see CreatorState::MimicBuild).
    bool body_changed = false;
    std::optional<anatomy::Body> built;
    std::optional<CreatorState::MimicBuild> mimic_built;
    if (is_mimic) {
        // While a slider is held the body follows without maps or facial hair, carrying the last
        // dressed body's scalp hair along when only the shape changes (ADR-1385); on release it is
        // dressed (hair 0.2-0.3 s, preview maps about 0.2 s more). Both run on a worker; the preview
        // keeps showing (and animating) the last body until the new one is ready.
        const bool shape_changed = s.built_model != s.model || !s.mimic_for || !(*s.mimic_for == s.design);
        const bool look_changed = !s.mimic_look_for || !(*s.mimic_look_for == s.look);
        const bool holding = ImGui::IsAnyItemActive();
        std::optional<CreatorState::MimicBuild> request;
        if (shape_changed || look_changed || !s.mimic_dressed) {
            if (holding && (shape_changed || look_changed)) {
                CreatorState::MimicBuild r;
                r.design = s.design;
                r.look = s.look;
                r.look.hair_style = mimic::HairStyle::None;
                r.look.beard_style = mimic::BeardStyle::None;
                if (!look_changed) r.hair_from = s.mimic_hair_from;
                request = std::move(r);
                s.mimic_dressed = false;
            } else if (!holding) {
                CreatorState::MimicBuild r;
                r.design = s.design;
                r.look = s.look;
                r.look.texture_size = s.preview_textures ? 256u : 0u;
                r.look.wrinkles = false; // baked on Save only
                r.dressed = true;
                r.textures = s.preview_textures;
                request = std::move(r);
                s.mimic_dressed = true;
            }
            if (request) {
                s.built_model = s.model;
                s.mimic_for = s.design;
                s.mimic_look_for = s.look;
                s.mimic_pending = std::move(request); // the newest request replaces a waiting one
            }
        }
        if (s.mimic_job.valid() && s.mimic_job.wait_for(std::chrono::seconds(0)) == std::future_status::ready)
            mimic_built = s.mimic_job.get();
        if (!s.mimic_job.valid() && s.mimic_pending) {
            s.mimic_job = std::async(std::launch::async, [r = std::move(*s.mimic_pending)]() mutable {
                const auto t0 = std::chrono::steady_clock::now();
                r.body = mimic::generate(r.design, r.look, r.textures);
                if (!r.dressed && r.hair_from) (void)mimic::carry_hair(*r.hair_from, r.body);
                if (r.dressed && r.look.hair_style != mimic::HairStyle::None)
                    r.dressed_hair = std::make_shared<const anatomy::Body>(r.body);
                r.hair_from.reset();
                r.indices = mimic::preview_indices(r.body);
                const auto lin = mimic::preview_colors(r.body);
                r.colors.reserve(lin.size());
                for (const auto& c : lin) r.colors.push_back(pack_srgb(c));
                r.issues = anatomy::validate(r.body).size();
                r.measurements = anatomy::measure(r.body);
                r.ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
                return r;
            });
            s.mimic_pending.reset();
        }
    } else if (s.built_model != s.model || !s.measured_for || !(*s.measured_for == p)) {
        built = anatomy::generate(p);
    }
    if (built || mimic_built) {
        body_changed = true;
        s.built_model = s.model;
        anatomy::Body body = mimic_built ? std::move(mimic_built->body) : std::move(*built);
        s.height_m = body.height_m;
        if (mimic_built) {
            s.generate_ms = float(mimic_built->ms);
            s.issues = mimic_built->issues;
            s.measurements = mimic_built->measurements;
            if (mimic_built->dressed) s.mimic_hair_from = std::move(mimic_built->dressed_hair);
        } else {
            s.generate_ms = body.stats.milliseconds;
            s.issues = anatomy::validate(body).size();
            s.measurements = anatomy::measure(body);
        }
        s.measured_for = p;
        if (!character_preview_) {
            character_preview_.reset(new CharacterPreview());
            character_preview_->gpu = &gpu_;
            // GAMUT_CREATOR_PREVIEW=face,smile opens on a view and an expression (screenshots, QA);
            // "still" turns Alive off.
            if (const char* env = std::getenv("GAMUT_CREATOR_PREVIEW")) {
                CharacterPreview& pv0 = *character_preview_;
                const std::string_view spec(env);
                if (spec.find("face") != std::string_view::npos) pv0.yaw = 15.0f, pv0.pitch = -2.0f, pv0.zoom = 5.5f;
                if (spec.find("still") != std::string_view::npos) pv0.alive = false;
                const auto presets = anatomy::expression_presets();
                for (int i = 1; i < int(presets.size()); ++i)
                    if (spec.find(presets[std::size_t(i)].id) != std::string_view::npos) pv0.expression = i;
            }
        }
        CharacterPreview& pvb = *character_preview_;
        pvb.vertex_colored = mimic_built.has_value();
        pvb.preview_indices.clear();
        pvb.colors.clear();
        if (mimic_built) {
            pvb.preview_indices = std::move(mimic_built->indices);
            pvb.colors = std::move(mimic_built->colors);
        }
        pvb.cached = std::move(body);
        ++pvb.generation;
    }
    if (CharacterPreview* pv = character_preview_.get()) {
        // Expression shapes for the shown body, on a worker, once no body build is waiting.
        const bool want_shapes = pv->alive || pv->expression > 0;
        if (pv->shapes_job.valid() && pv->shapes_job.wait_for(std::chrono::seconds(0)) == std::future_status::ready) {
            auto [gen, shapes] = pv->shapes_job.get();
            pv->shapes = std::move(shapes.second);
            pv->shapes_generation = gen;
            pv->shapes_vertices = shapes.first; // used while the shown body has this vertex count
            pv->dirty = true;
        }
        const bool building = s.mimic_job.valid() || s.mimic_pending.has_value();
        if (want_shapes && !pv->shapes_job.valid() && !building && pv->shapes_generation != pv->generation &&
            !pv->cached.positions.empty()) {
            pv->shapes_job = std::async(std::launch::async, [gen = pv->generation, body = pv->cached]() {
                return std::pair{gen, std::pair{body.positions.size(), anatomy::expressions(body)}};
            });
        }
    }
    if (CharacterPreview* pv = character_preview_.get()) {
        // The card at the top shows it from the next frame on.
        if (body_changed || pv->pose != s.pose || !(pv->color == s.color)) pv->dirty = true;
        pv->params = p;
        pv->pose = s.pose;
        pv->color = s.color;
        pv->height = s.height_m;
        if (pv->alive && preview_open && !pv->cached.positions.empty()) pv->step_life(pointer, ImGui::IsAnyItemActive());
    }

    if (kit::component_card("Measure", kit::Icon::Model, tk::kWarning, nullptr, {}, false)) {
        ImGui::TextDisabled("Tape measurements; circumferences are taken like a tape pulled round the body.");
        if (ImGui::BeginTable("##measure", 2, ImGuiTableFlags_RowBg | ImGuiTableFlags_SizingStretchProp)) {
            for (const auto& [id, cm] : s.measurements.rows()) {
                ImGui::TableNextRow();
                ImGui::TableNextColumn();
                std::string label(id);
                std::replace(label.begin(), label.end(), '_', ' ');
                label[0] = static_cast<char>(std::toupper(static_cast<unsigned char>(label[0])));
                ImGui::TextUnformatted(label.c_str());
                ImGui::TableNextColumn();
                ImGui::Text("%.1f cm", cm);
            }
            ImGui::EndTable();
        }
        ImGui::BeginDisabled(!db_);
        if (ImGui::SmallButton("Export CSV")) {
            const std::string rel = "characters/" + safe_name(s.name) + "_measurements.csv";
            std::error_code ec;
            std::filesystem::create_directories(db_->assets_dir() / "characters", ec);
            if (auto st = fs::write_text_atomic(db_->assets_dir() / rel, anatomy::measurements_csv(s.measurements)); !st.ok())
                notify("Export measurements: " + st.error().message, true);
            else
                notify("Wrote assets/" + rel);
        }
        ImGui::EndDisabled();
    }
    const std::uint32_t shown_vertices = character_preview_ ? std::uint32_t(character_preview_->cached.positions.size())
                                                            : anatomy::template_vertex_count();
    ImGui::TextDisabled("Height %.1f cm  |  %u vertices  |  built in %.1f ms%s", s.height_m * 100.0f, shown_vertices,
                        s.generate_ms, s.issues ? "  |  check failed" : "");

    // Save.
    ImGui::Separator();
    const bool can_save = db_ && play_state_ == PlayState::Editing;
    const std::string base = "characters/" + safe_name(s.name);
    // ADR-2664: the build, bakes, LODs and file writes run on a worker; the editor imports and
    // places the result on the UI thread when it is done, so saving never stalls the Studio.
    const auto save = [&](bool place, bool quiet) {
        CharacterSaveRequest req;
        req.assets_dir = db_->assets_dir();
        req.name = safe_name(s.name);
        req.mimic = is_mimic;
        req.design = s.design;
        req.look = s.look;
        req.params = p;
        req.strand_hair = s.strand_hair;
        req.lods = s.lods;
        req.pose = s.pose;
        req.tint = is_mimic ? math::Vec3{s.look.flat_color[0], s.look.flat_color[1], s.look.flat_color[2]} : s.color;
        req.place = place;
        req.quiet = quiet;
        if (auto st = start_character_save(std::move(req)); !st.ok()) notify("Save body: " + st.error().message, true);
        s.last_saved = base; // Live update follows this character from now on
    };
    if (s.saves_seen != character_saves_completed()) {
        s.saves_seen = character_saves_completed();
        s.files_scanned = false; // Open lists the new file
    }
    ImGui::BeginDisabled(!can_save);
    if (kit::icon_text_button("Save & Place", kit::Icon::Plus, true)) save(true, false);
    ImGui::SameLine();
    if (kit::icon_text_button("Save", kit::Icon::Save)) save(false, false);
    ImGui::SameLine();
    ImGui::Checkbox("Live update", &s.auto_update);
    kit::tooltip("Rebuild the saved character whenever a slider is released, so placed copies follow the edit.");
    ImGui::EndDisabled();
    if (can_save && s.auto_update && committed && s.last_saved == base) save(false, true);
    if (saving_character())
        ImGui::TextColored(tk::kWarning, "Saving %s...", character_save_detail().c_str());
    else
        ImGui::TextDisabled("Saves assets/%s.gbody and .glb%s", base.c_str(),
                            is_mimic && s.look.texture_size ? " (maps bake in the background)" : "");
    ImGui::End();
}

} // namespace gamut::editor
