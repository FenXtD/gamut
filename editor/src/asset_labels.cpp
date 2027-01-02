// SPDX-License-Identifier: Apache-2.0
// Asset labels and saved searches in the Assets panel (ADR-0591). Labels live in each asset's
// .meta (so they travel with the project in git); the search box takes `l:label` terms; saved
// searches (search text, type and folder) are kept per project in .gamut/asset_searches.json
// (this computer only, like camera bookmarks).
#include "gamut/editor/editor.hpp"
#include "gamut/core/fs.hpp"
#include "gamut/core/json.hpp"
#include "gamut/ui/style.hpp"
#include "widgets.hpp"

#include <imgui.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <format>
#include <map>
#include <set>

namespace gamut::editor {

namespace tok = ui::tokens;

namespace {
constexpr const char* kLabelsPopup = "Asset Labels";
constexpr std::size_t kMaxSavedSearches = 32;

fs::Path searches_file(const project::Project& p) { return p.root() / ".gamut" / "asset_searches.json"; }

bool has_label(const assets::AssetRecord& r, std::string_view l) {
    return std::find(r.labels.begin(), r.labels.end(), l) != r.labels.end();
}
} // namespace

AssetQuery parse_asset_query(std::string_view text) {
    AssetQuery q;
    std::size_t i = 0;
    while (i < text.size()) {
        while (i < text.size() && (text[i] == ' ' || text[i] == '\t')) ++i;
        std::size_t j = i;
        while (j < text.size() && text[j] != ' ' && text[j] != '\t') ++j;
        const std::string_view word = text.substr(i, j - i);
        i = j;
        if (word.empty()) continue;
        std::string_view value;
        if (word.starts_with("l:")) value = word.substr(2);
        else if (word.starts_with("label:")) value = word.substr(6);
        else {
            if (!q.text.empty()) q.text += ' ';
            q.text += word;
            continue;
        }
        if (auto n = assets::normalize_asset_label(value)) q.labels.push_back(std::move(*n));
        else q.bad_labels.emplace_back(value);
    }
    return q;
}

bool asset_matches_query(const assets::AssetRecord& r, const AssetQuery& q, std::string_view kind_label) {
    if (!q.bad_labels.empty()) return false; // `l:` with nothing usable matches nothing
    for (const auto& l : q.labels)
        if (!has_label(r, l)) return false;
    if (q.text.empty()) return true;
    if (kit::contains_icase(r.path, q.text) || kit::contains_icase(kind_label, q.text)) return true;
    for (const auto& l : r.labels)
        if (kit::contains_icase(l, q.text)) return true;
    return false;
}

std::vector<std::pair<std::string, std::size_t>> Editor::asset_labels() const {
    return db_ ? db_->labels() : std::vector<std::pair<std::string, std::size_t>>{};
}

Status Editor::set_asset_labels(const Uuid& asset, const std::vector<std::string>& labels) {
    if (!db_) return make_error(ErrorCode::InvalidArgument, "no project open");
    return db_->set_labels(asset, labels);
}

std::size_t Editor::add_asset_label(std::span<const Uuid> list, std::string_view label, std::string* error) {
    const auto n = assets::normalize_asset_label(label);
    if (!n) {
        if (error)
            *error = std::format("\"{}\" is not a label: use up to {} letters, digits, '-', '_' or '.'", label,
                                 assets::kMaxAssetLabelLength);
        return 0;
    }
    std::size_t changed = 0;
    for (const Uuid& u : list) {
        const auto* r = db_ ? db_->find(u) : nullptr;
        if (!r || has_label(*r, *n)) continue;
        if (r->labels.size() >= assets::kMaxAssetLabels) {
            if (error) *error = std::format("{} already has {} labels", r->path, assets::kMaxAssetLabels);
            continue;
        }
        std::vector<std::string> next = r->labels;
        next.push_back(*n);
        if (auto st = db_->set_labels(u, next); st.ok()) ++changed;
        else if (error) *error = st.error().message;
    }
    return changed;
}

std::size_t Editor::remove_asset_label(std::span<const Uuid> list, std::string_view label) {
    std::size_t changed = 0;
    for (const Uuid& u : list) {
        const auto* r = db_ ? db_->find(u) : nullptr;
        if (!r || !has_label(*r, label)) continue;
        std::vector<std::string> next = r->labels;
        std::erase(next, std::string(label));
        if (db_->set_labels(u, next).ok()) ++changed;
    }
    return changed;
}

namespace {
Status write_searches(const project::Project& p, const std::vector<SavedAssetSearch>& list);

// The search with label `from` renamed to `to` (both kept once), or nothing when it has no `from`.
std::optional<std::string> rename_label_in_search(std::string_view search, std::string_view from, const std::string& to) {
    const AssetQuery q = parse_asset_query(search);
    if (std::find(q.labels.begin(), q.labels.end(), std::string(from)) == q.labels.end()) return std::nullopt;
    std::string rebuilt;
    bool added = false;
    for (const auto& l : q.labels) {
        const bool renamed = l == from || l == to;
        if (renamed && added) continue;
        rebuilt += (rebuilt.empty() ? "" : " ") + ("l:" + (renamed ? to : l));
        added = added || renamed;
    }
    if (!q.text.empty()) rebuilt += (rebuilt.empty() ? "" : " ") + q.text;
    return rebuilt;
}
} // namespace

std::size_t Editor::rename_asset_label(std::string_view from, std::string_view to, std::string* error) {
    const auto n = assets::normalize_asset_label(to);
    if (!n) {
        if (error)
            *error = std::format("\"{}\" is not a label: use up to {} letters, digits, '-', '_' or '.'", to,
                                 assets::kMaxAssetLabelLength);
        return 0;
    }
    if (!db_ || *n == from) return 0;
    std::size_t changed = 0;
    for (const assets::AssetRecord& r : db_->records()) {
        if (!has_label(r, from)) continue;
        std::vector<std::string> next;
        for (const std::string& l : r.labels)
            if (l != from && l != *n) next.push_back(l);
        next.push_back(*n);
        if (auto st = db_->set_labels(r.uuid, next); st.ok()) ++changed;
        else if (error) *error = st.error().message;
    }
    // Keep the current search and the saved searches pointing at the renamed label (ADR-1216).
    if (auto r = rename_label_in_search(asset_search_, from, *n)) asset_search_ = std::move(*r);
    if (project_) {
        auto list = saved_asset_searches();
        bool any = false;
        for (SavedAssetSearch& s : list)
            if (auto r = rename_label_in_search(s.search, from, *n)) {
                s.search = std::move(*r);
                any = true;
            }
        if (any)
            if (auto st = write_searches(*project_, list); !st.ok() && error) *error = st.error().message;
    }
    return changed;
}

void Editor::begin_edit_asset_labels(std::span<const Uuid> list) {
    labels_targets_.clear();
    for (const Uuid& u : list)
        if (db_ && db_->find(u)) labels_targets_.push_back(u);
    labels_input_.clear();
    labels_error_.clear();
}

// ---- saved searches ----

std::vector<SavedAssetSearch> Editor::saved_asset_searches() const {
    std::vector<SavedAssetSearch> out;
    if (!project_) return out;
    auto text = fs::read_text(searches_file(*project_), 1u << 20);
    if (!text) return out;
    auto doc = json::parse(*text);
    if (!doc || !(*doc)["searches"].is_array()) return out;
    for (const json::Value& v : (*doc)["searches"].as_array()) {
        SavedAssetSearch s;
        s.name = v["name"].as_string_or("");
        s.search = v["search"].as_string_or("");
        s.folder = v["folder"].as_string_or("");
        s.kind = static_cast<int>(v["kind"].as_int(-1));
        if (!s.name.empty()) out.push_back(std::move(s));
    }
    return out;
}

namespace {
Status write_searches(const project::Project& p, const std::vector<SavedAssetSearch>& list) {
    json::Value arr = json::Value::array();
    for (const auto& s : list) {
        json::Value v = json::Value::object();
        v.set("name", s.name);
        v.set("search", s.search);
        v.set("folder", s.folder);
        v.set("kind", s.kind);
        arr.push(std::move(v));
    }
    json::Value root = json::Value::object();
    root.set("format", "gamut.asset_searches");
    root.set("version", 1);
    root.set("searches", std::move(arr));
    std::error_code ec;
    std::filesystem::create_directories(searches_file(p).parent_path(), ec);
    return fs::write_text_atomic(searches_file(p), json::stringify(root, true) + "\n");
}
} // namespace

Status Editor::save_asset_search(std::string_view name) {
    if (!project_) return make_error(ErrorCode::InvalidArgument, "no project open");
    std::string n(name);
    while (!n.empty() && (n.back() == ' ' || n.back() == '\t')) n.pop_back();
    while (!n.empty() && (n.front() == ' ' || n.front() == '\t')) n.erase(n.begin());
    if (n.empty() || n.size() > 64) return make_error(ErrorCode::InvalidArgument, "give the search a name (up to 64 characters)");
    if (asset_search_.empty() && asset_folder_.empty() && !asset_kind_filter_)
        return make_error(ErrorCode::InvalidArgument, "nothing to save: type a search, pick a type or a folder first");
    auto list = saved_asset_searches();
    SavedAssetSearch s{n, asset_search_, asset_folder_, asset_kind_filter_ ? static_cast<int>(*asset_kind_filter_) : -1};
    if (auto it = std::find_if(list.begin(), list.end(), [&](const auto& e) { return e.name == n; }); it != list.end()) *it = s;
    else {
        if (list.size() >= kMaxSavedSearches) return make_error(ErrorCode::InvalidArgument, "at most 32 saved searches; delete one first");
        list.push_back(s);
    }
    return write_searches(*project_, list);
}

bool Editor::apply_saved_asset_search(std::string_view name) {
    for (const auto& s : saved_asset_searches()) {
        if (s.name != name) continue;
        asset_search_ = s.search;
        asset_folder_ = s.folder;
        if (s.kind >= 0 && s.kind <= static_cast<int>(assets::AssetKind::ProceduralGraph))
            asset_kind_filter_ = static_cast<assets::AssetKind>(s.kind);
        else asset_kind_filter_.reset();
        return true;
    }
    return false;
}

Status Editor::delete_saved_asset_search(std::string_view name) {
    if (!project_) return make_error(ErrorCode::InvalidArgument, "no project open");
    auto list = saved_asset_searches();
    const auto n = std::erase_if(list, [&](const auto& s) { return s.name == name; });
    if (n == 0) return make_error(ErrorCode::NotFound, std::format("no saved search \"{}\"", name));
    return write_searches(*project_, list);
}

// ---- UI ----

void Editor::draw_asset_labels_button() {
    if (kit::icon_button("##asset_labels", kit::Icon::Search, "Labels and saved searches", false)) ImGui::OpenPopup("##asset_labels_menu");
    if (!ImGui::BeginPopup("##asset_labels_menu")) return;
    const auto labels = asset_labels();
    ImGui::TextColored(tok::kTextMuted, "Labels");
    if (labels.empty()) ImGui::TextDisabled("None yet: right-click an asset > Labels...");
    const AssetQuery q = parse_asset_query(asset_search_);
    for (const auto& [l, n] : labels) {
        const bool on = std::find(q.labels.begin(), q.labels.end(), l) != q.labels.end();
        const std::string item = std::format("{}  ({})##lbl_{}", l, n, l);
        if (ImGui::MenuItem(item.c_str(), nullptr, on)) {
            if (on) {
                // Drop every term naming this label.
                std::string rebuilt;
                for (const auto& other : q.labels)
                    if (other != l) rebuilt += (rebuilt.empty() ? "" : " ") + ("l:" + other);
                if (!q.text.empty()) rebuilt += (rebuilt.empty() ? "" : " ") + q.text;
                asset_search_ = rebuilt;
            } else {
                asset_search_ = asset_search_.empty() ? "l:" + l : asset_search_ + " l:" + l;
            }
        }
        // Right-click: rename the label on every asset (ADR-1207).
        if (ImGui::BeginPopupContextItem(("##lblctx_" + l).c_str())) {
            if (label_rename_from_ != l) {
                label_rename_from_ = l;
                std::snprintf(label_rename_buf_.data(), label_rename_buf_.size(), "%s", l.c_str());
            }
            ImGui::TextColored(tok::kTextMuted, "Rename \"%s\" on %zu asset(s)", l.c_str(), n);
            ImGui::SetNextItemWidth(180);
            const bool go = ImGui::InputText("##lbl_rename", label_rename_buf_.data(), label_rename_buf_.size(),
                                             ImGuiInputTextFlags_EnterReturnsTrue);
            ImGui::SameLine();
            if (ImGui::Button("Rename") || go) {
                std::string error;
                const std::size_t changed = rename_asset_label(l, label_rename_buf_.data(), &error);
                if (!error.empty()) notify(error, true);
                else if (changed) notify(std::format("Renamed label \"{}\" to \"{}\" on {} asset(s)", l, label_rename_buf_.data(), changed));
                label_rename_from_.clear();
                ImGui::CloseCurrentPopup();
            }
            ImGui::EndPopup();
        }
    }
    ImGui::Separator();
    ImGui::TextColored(tok::kTextMuted, "Saved searches");
    const auto saved = saved_asset_searches();
    if (saved.empty()) ImGui::TextDisabled("None yet");
    std::string remove;
    for (const auto& s : saved) {
        ImGui::PushID(s.name.c_str());
        if (ImGui::Selectable(s.name.c_str(), false, ImGuiSelectableFlags_None, ImVec2(220, 0))) (void)apply_saved_asset_search(s.name);
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip("Search: %s\nFolder: %s\nType: %s", s.search.empty() ? "(none)" : s.search.c_str(),
                              s.folder.empty() ? "All assets" : s.folder.c_str(),
                              s.kind < 0 ? "All types" : asset_kind_label(static_cast<assets::AssetKind>(s.kind)));
        ImGui::SameLine();
        if (ImGui::SmallButton("x")) remove = s.name;
        if (ImGui::IsItemHovered()) ImGui::SetTooltip("Delete this saved search");
        ImGui::PopID();
    }
    if (!remove.empty()) (void)delete_saved_asset_search(remove);
    ImGui::Separator();
    static char name[65] = {};
    ImGui::SetNextItemWidth(160);
    const bool enter = ImGui::InputTextWithHint("##save_name", "Name this search", name, sizeof(name), ImGuiInputTextFlags_EnterReturnsTrue);
    ImGui::SameLine();
    if (ImGui::Button("Save") || enter) {
        if (auto st = save_asset_search(name); !st.ok()) notify(st.error().message, true);
        else {
            notify(std::format("Saved search \"{}\"", name));
            name[0] = '\0';
        }
    }
    kit::tooltip("Saves the search text, type and folder shown now (kept on this computer)");
    ImGui::EndPopup();
}

void Editor::draw_asset_labels_dialog() {
    if (labels_targets_.empty()) return;
    if (!ImGui::IsPopupOpen(kLabelsPopup)) ImGui::OpenPopup(kLabelsPopup);
    if (!ImGui::BeginPopupModal(kLabelsPopup, nullptr, ImGuiWindowFlags_AlwaysAutoResize)) return;
    std::erase_if(labels_targets_, [&](const Uuid& u) { return !db_ || !db_->find(u); });
    if (labels_targets_.empty()) {
        ImGui::CloseCurrentPopup();
        ImGui::EndPopup();
        return;
    }
    const std::size_t n = labels_targets_.size();
    if (n == 1) ImGui::Text("Labels of %s", db_->find(labels_targets_[0])->path.c_str());
    else ImGui::Text("Labels of %zu assets", n);
    // Every label on any target, with how many targets carry it.
    std::map<std::string, std::size_t> on;
    for (const Uuid& u : labels_targets_)
        for (const auto& l : db_->find(u)->labels) ++on[l];
    if (on.empty()) ImGui::TextColored(tok::kTextMuted, "No labels yet.");
    std::string drop;
    for (const auto& [l, count] : on) {
        const std::string chip = count == n ? std::format("{}  x##rm_{}", l, l) : std::format("{} ({}/{})  x##rm_{}", l, count, n, l);
        if (ImGui::SmallButton(chip.c_str())) drop = l;
        if (ImGui::IsItemHovered()) ImGui::SetTooltip(n == 1 ? "Remove this label" : "Remove this label from every selected asset");
        ImGui::SameLine();
    }
    ImGui::NewLine();
    if (!drop.empty()) (void)remove_asset_label(labels_targets_, drop);
    char buf[64] = {};
    std::strncpy(buf, labels_input_.c_str(), sizeof(buf) - 1);
    ImGui::SetNextItemWidth(220);
    if (ImGui::IsWindowAppearing()) ImGui::SetKeyboardFocusHere();
    const bool enter = ImGui::InputTextWithHint("##new_label", "New label, e.g. enemy", buf, sizeof(buf), ImGuiInputTextFlags_EnterReturnsTrue);
    labels_input_ = buf;
    ImGui::SameLine();
    if ((ImGui::Button("Add") || enter) && !labels_input_.empty()) {
        labels_error_.clear();
        (void)add_asset_label(labels_targets_, labels_input_, &labels_error_);
        if (labels_error_.empty()) labels_input_.clear();
    }
    if (!labels_error_.empty()) ImGui::TextColored(tok::kWarning, "%s", labels_error_.c_str());
    // Labels used elsewhere in the project, one click to add.
    bool any = false;
    for (const auto& [l, count] : asset_labels()) {
        if (on.contains(l) && on[l] == n) continue;
        if (!any) ImGui::TextColored(tok::kTextMuted, "In this project:");
        any = true;
        ImGui::SameLine();
        const std::string b = std::format("+ {}##add_{}", l, l);
        if (ImGui::SmallButton(b.c_str())) (void)add_asset_label(labels_targets_, l, &labels_error_);
    }
    ImGui::TextColored(tok::kTextMuted, "Search with l:%s. Labels are saved in each asset's .meta file.", on.empty() ? "enemy" : on.begin()->first.c_str());
    if (ImGui::Button("Done", ImVec2(120, 0)) || (ImGui::IsKeyPressed(ImGuiKey_Escape) && labels_input_.empty())) {
        labels_targets_.clear();
        ImGui::CloseCurrentPopup();
    }
    ImGui::EndPopup();
}

} // namespace gamut::editor
