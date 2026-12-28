// SPDX-License-Identifier: Apache-2.0
// Gamut Library (ADR-0279): first-party CC0 content built by the asset pipelines in
// tools/library and committed under library/ in the engine repository. The catalogue
// (library/catalogue.json, format "gamut-library") lists each asset with its files, byte
// sizes, md5/sha256 checksums, preview image and type-specific metadata (animation clips).
// Files are fetched from the repository's raw HTTPS endpoint, so the store works for every
// Studio build without a separate server; the installer verifies the md5 of each file.
#include "provider_util.hpp"

#include <format>

namespace gamut::library {
namespace {

using namespace detail;

class Gamut final : public Provider {
public:
    explicit Gamut(std::string base) : base_(std::move(base)) {
        if (!base_.empty() && base_.back() != '/') base_.push_back('/');
        info_.id = "gamut";
        info_.name = "Gamut Library";
        info_.homepage = "https://github.com/FenXtD/gamut/tree/main/library";
        info_.credit = "Gamut first-party assets, CC0";
        info_.description =
            "First-party CC0 content made for GAMUT: humanoid animation packs (interaction, doors, reactions, combat, "
            "locomotion, emotes) that retarget onto any Gamut humanoid, plus props, materials and 2D art.";
        info_.types = {AssetType::Animation, AssetType::Model, AssetType::Material, AssetType::Texture, AssetType::Audio,
                       AssetType::Pack};
    }
    const ProviderInfo& info() const override { return info_; }

    Result<SearchPage> search(HttpClient& http, const SearchQuery& q) override {
        auto cat = get_json(http, base_ + "catalogue.json");
        if (!cat) return cat.error();
        auto all = parse(cat.value());
        if (!all) return all.error();
        std::vector<LibraryAsset> hits;
        for (auto& a : all.value()) {
            if (!wants(q, a.type)) continue;
            std::vector<std::string_view> fields{a.name, a.category, a.description};
            for (const auto& t : a.tags) fields.push_back(t);
            const json::Value& clips = a.extra["clips"];
            std::vector<std::string> clip_names;
            for (std::size_t i = 0; i < clips.size(); ++i) clip_names.push_back(clips[i].as_string_or(""));
            for (const auto& c : clip_names) fields.push_back(c);
            if (matches_words(q.text, fields)) hits.push_back(std::move(a));
        }
        return paginate(std::move(hits), q);
    }

    Result<InstallPlan> plan(HttpClient& /*http*/, const LibraryAsset& a, std::string_view /*variant*/) override {
        if (Status st = require_installable(a); !st) return st.error();
        InstallPlan p;
        const json::Value& files = a.extra["files"];
        for (std::size_t i = 0; i < files.size(); ++i) {
            const std::string path = files[i]["path"].as_string_or("");
            if (path.empty() || path.find("..") != std::string::npos || path.front() == '/') continue;
            FileRequest f;
            f.url = base_ + path;
            const std::size_t slash = path.rfind('/');
            f.relative = slash == std::string::npos ? path : path.substr(slash + 1);
            f.bytes = static_cast<std::uint64_t>(std::max<std::int64_t>(files[i]["bytes"].as_int(0), 0)); // saturating (ADR-1405)
            f.md5 = files[i]["md5"].as_string_or("");
            if (p.primary.empty()) p.primary = f.relative;
            p.files.push_back(std::move(f));
        }
        if (p.files.empty()) return make_error(ErrorCode::NotFound, "'" + a.name + "' lists no files");
        return p;
    }

    Result<std::vector<LibraryAsset>> parse(const json::Value& cat) const {
        if (cat["format"].as_string_or("") != "gamut-library")
            return make_error(ErrorCode::ParseError, "not a Gamut library catalogue: " + base_ + "catalogue.json");
        std::vector<LibraryAsset> out;
        const json::Value& assets = cat["assets"];
        for (std::size_t i = 0; i < assets.size(); ++i) {
            const json::Value& e = assets[i];
            LibraryAsset a;
            a.provider = "gamut";
            a.id = e["id"].as_string_or("");
            if (a.id.empty()) continue;
            a.name = e["name"].as_string_or(a.id);
            a.type = asset_type_from_string(e["type"].as_string_or("model"));
            a.category = e["category"].as_string_or("");
            const json::Value& tags = e["tags"];
            for (std::size_t t = 0; t < tags.size(); ++t) a.tags.push_back(tags[t].as_string_or(""));
            a.author = e["author"].as_string_or("Gamut");
            a.description = e["description"].as_string_or("");
            if (const std::int64_t n = e["clipCount"].as_int(0); n > 0) // saturating (ADR-1405)
                a.description += std::format(" {} clips, {:.0f} s of animation.", n, e["seconds"].as_number(0));
            a.page_url = info_.homepage;
            const std::string preview = e["preview"].as_string_or("");
            if (!preview.empty() && preview.find("..") == std::string::npos) a.thumbnail_url = base_ + preview;
            // The catalogue states a licence id; only CC0 is published by this provider.
            const std::string lic = e["licence"].as_string_or("");
            if (lic == "CC0-1.0") a.licence = licence_cc0();
            else {
                a.licence.id = lic;
                a.licence.name = lic.empty() ? "Unknown licence" : lic;
                a.licence.commercial_use = a.licence.modification = a.licence.redistribute_in_game = false;
            }
            std::uint64_t total = 0;
            const json::Value& files = e["files"];
            for (std::size_t f = 0; f < files.size(); ++f) total += static_cast<std::uint64_t>(std::max<std::int64_t>(files[f]["bytes"].as_int(0), 0));
            const std::string first_path = files.size() ? files[0]["path"].as_string_or("") : "";
            const std::string variant = first_path.ends_with(".obj") ? "obj" : first_path.ends_with(".fbx") ? "fbx" : "glb";
            const std::string format = variant == "obj" ? "OBJ" : variant == "fbx" ? "FBX" : "GLB";
            a.variants.push_back({variant, format + " (" + format_bytes(total) + ")", total});
            a.extra = json::Value::object();
            a.extra.set("files", e["files"]);
            a.extra.set("clips", e["clips"]);
            out.push_back(std::move(a));
        }
        return out;
    }

private:
    std::string base_;
    ProviderInfo info_;
};

} // namespace

std::unique_ptr<Provider> make_gamut(std::string base_url) { return std::make_unique<Gamut>(std::move(base_url)); }

} // namespace gamut::library
