// SPDX-License-Identifier: Apache-2.0
// Reference Viewer (ADR-1152): the files that use one file of the project, to its left, and the
// assets it uses, to its right, a few steps out, drawn as a graph from assets::reference_graph.
// Click a node to select it, double-click to centre the graph on it.
#include "gamut/editor/editor.hpp"
#include "widgets.hpp"

#include "gamut/ui/style.hpp"

#include <imgui.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <format>
#include <map>
#include <vector>

namespace gamut::editor {

namespace tk = ui::tokens;

namespace {

std::string_view file_name(std::string_view path) {
    const std::size_t slash = path.rfind('/');
    return slash == std::string_view::npos ? path : path.substr(slash + 1);
}

std::string_view folder_of(std::string_view path) {
    const std::size_t slash = path.rfind('/');
    return slash == std::string_view::npos ? std::string_view{} : path.substr(0, slash);
}

ImU32 u32(const ImVec4& c) { return ImGui::GetColorU32(c); }

} // namespace

Status Editor::open_reference_viewer(std::string_view project_file) {
    if (!db_) return make_error(ErrorCode::InvalidArgument, "no project is open");
    if (project_file.empty()) return make_error(ErrorCode::InvalidArgument, "no file to show");
    ref_view_centre_ = std::string(project_file);
    ref_view_selected_ = ref_view_centre_;
    show_reference_viewer_ = true;
    if (ref_view_index_) {
        ref_view_graph_ = assets::reference_graph(*ref_view_index_, *db_, ref_view_centre_, ref_view_user_depth_, ref_view_dependency_depth_);
    } else {
        ref_view_graph_.reset();
        if (!ref_view_job_.valid()) start_reference_scan();
    }
    show_panel(Panel::ReferenceViewer);
    return {};
}

// Reads the project's files on a worker thread (ADR-1536). The worker gets the project root and a
// copy of the records only, never the database, which the UI thread keeps refreshing.
void Editor::start_reference_scan() {
    if (!db_) return;
    if (ref_view_job_.valid()) { // a Refresh while reading: read again once this one ends
        ref_view_rescan_ = true;
        return;
    }
    ref_view_job_root_ = db_->project_root();
    ref_view_job_ = std::async(std::launch::async, [root = ref_view_job_root_, records = db_->records()]() mutable {
        return assets::ReferenceIndex::build(root, std::move(records));
    });
}

void Editor::apply_reference_scan(bool wait) {
    if (!ref_view_job_.valid()) return;
    if (!wait && ref_view_job_.wait_for(std::chrono::seconds(0)) != std::future_status::ready) return;
    assets::ReferenceIndex idx = ref_view_job_.get();
    if (ref_view_rescan_) {
        ref_view_rescan_ = false;
        start_reference_scan();
        if (wait) apply_reference_scan(true);
        return;
    }
    if (!db_ || db_->project_root() != ref_view_job_root_ || !show_reference_viewer_ || ref_view_centre_.empty()) return;
    ref_view_index_ = std::move(idx);
    ref_view_graph_ = assets::reference_graph(*ref_view_index_, *db_, ref_view_centre_, ref_view_user_depth_, ref_view_dependency_depth_);
}

void Editor::wait_reference_viewer() { apply_reference_scan(true); }

void Editor::refresh_reference_viewer() {
    if (!db_ || ref_view_centre_.empty()) {
        ref_view_index_.reset();
        ref_view_graph_.reset();
        return;
    }
    // The current graph stays on screen until the new index arrives.
    start_reference_scan();
}

void Editor::set_reference_viewer_depths(int users, int dependencies) {
    ref_view_user_depth_ = std::clamp(users, 0, 6);
    ref_view_dependency_depth_ = std::clamp(dependencies, 0, 6);
    if (db_ && ref_view_index_ && !ref_view_centre_.empty())
        ref_view_graph_ = assets::reference_graph(*ref_view_index_, *db_, ref_view_centre_, ref_view_user_depth_, ref_view_dependency_depth_);
}

void Editor::draw_reference_viewer() {
    if (!show_reference_viewer_) {
        ref_view_index_.reset(); // rebuilt when the panel opens again; files change meanwhile
        ref_view_graph_.reset();
        apply_reference_scan(false); // collects (and drops) a finished read
        return;
    }
    apply_reference_scan(false);
    ImGui::SetNextWindowSize(ImVec2(820, 460), ImGuiCond_FirstUseEver);
    if (!ImGui::Begin(panel_title(Panel::ReferenceViewer), &show_reference_viewer_)) {
        ImGui::End();
        return;
    }
    if (!db_) {
        ImGui::TextColored(tk::kTextMuted, "Open a project to see how its files refer to each other.");
        ImGui::End();
        return;
    }
    if (ref_view_centre_.empty()) {
        ImGui::PushTextWrapPos(0);
        ImGui::TextColored(tk::kTextMuted, "Right-click an asset in the Assets panel and choose Reference Viewer to see what uses it "
                                           "and what it uses.");
        ImGui::PopTextWrapPos();
        ImGui::End();
        return;
    }
    if (!ref_view_graph_ && !ref_view_index_ && !ref_view_job_.valid()) start_reference_scan();

    // Toolbar.
    int users = ref_view_user_depth_, deps = ref_view_dependency_depth_;
    ImGui::SetNextItemWidth(90);
    const bool u_changed = ImGui::SliderInt("Users", &users, 0, 6);
    kit::tooltip("How many steps of files that use the centre to show (left)");
    ImGui::SameLine();
    ImGui::SetNextItemWidth(90);
    const bool d_changed = ImGui::SliderInt("Uses", &deps, 0, 6);
    kit::tooltip("How many steps of assets the centre uses to show (right)");
    if (u_changed || d_changed) set_reference_viewer_depths(users, deps);
    ImGui::SameLine();
    // ADR-1642: zoom.
    if (ImGui::SmallButton("-##refzoom")) set_reference_viewer_zoom(ref_view_zoom_ / 1.25f);
    kit::tooltip("Zoom out (Ctrl+wheel over the graph)");
    ImGui::SameLine();
    if (ImGui::SmallButton(std::format("{:.0f}%##refzoom100", double(ref_view_zoom_) * 100.0).c_str())) set_reference_viewer_zoom(1.0f);
    kit::tooltip("Back to full size");
    ImGui::SameLine();
    if (ImGui::SmallButton("+##refzoom")) set_reference_viewer_zoom(ref_view_zoom_ * 1.25f);
    kit::tooltip("Zoom in (Ctrl+wheel over the graph)");
    ImGui::SameLine();
    if (ImGui::SmallButton("Fit")) fit_reference_viewer();
    kit::tooltip("Zoom so the whole graph fits the panel. Drag empty space, or with the middle button, to pan");
    ImGui::SameLine();
    if (ImGui::SmallButton("Refresh")) refresh_reference_viewer();
    kit::tooltip("Reads the project's files again");
    ImGui::SameLine();
    ImGui::TextColored(tk::kTextMuted, "%s", ref_view_centre_.c_str());
    if (ref_view_job_.valid()) {
        ImGui::SameLine();
        ImGui::TextColored(tk::kTextMuted, "  Reading the project's files...");
    }
    if (!ref_view_graph_) {
        ImGui::End();
        return;
    }
    const assets::ReferenceGraph& g = *ref_view_graph_;
    if (g.truncated) {
        ImGui::SameLine();
        ImGui::TextColored(tk::kWarning, "  (first %zu files only; lower the steps)", g.nodes.size());
    }

    // Layout: one column per depth, users left of the centre, dependencies right.
    const float s0 = ImGui::GetFontSize() / 13.0f;
    const float footer_h = ImGui::GetFrameHeightWithSpacing();
    if (ref_view_fit_) { // ADR-1642: size the full-size layout to the canvas
        ref_view_fit_ = false;
        int most = 1;
        std::map<int, int> per;
        for (const auto& n : g.nodes) most = std::max(most, ++per[n.depth]);
        const float cols = static_cast<float>(g.max_depth() - g.min_depth() + 1);
        const math::Vec2 full{24.0f * s0 + cols * 260.0f * s0 - 70.0f * s0, 24.0f * s0 + static_cast<float>(most) * 50.0f * s0};
        const ImVec2 avail = ImGui::GetContentRegionAvail();
        set_reference_viewer_zoom(reference_viewer_fit_zoom(full, {avail.x - 4.0f, avail.y - footer_h - 4.0f}));
    }
    const float zoom = ref_view_zoom_;
    const float s = s0 * zoom;
    const float node_w = 190.0f * s, node_h = 40.0f * s, col_gap = 70.0f * s, row_gap = 10.0f * s, pad = 12.0f * s;
    const int min_d = g.min_depth(), max_d = g.max_depth();
    std::map<int, int> rows_in;
    std::vector<ImVec2> pos(g.nodes.size());
    for (std::size_t i = 0; i < g.nodes.size(); ++i) {
        const int col = g.nodes[i].depth - min_d;
        const int row = rows_in[g.nodes[i].depth]++;
        pos[i] = ImVec2(pad + static_cast<float>(col) * (node_w + col_gap), pad + static_cast<float>(row) * (node_h + row_gap));
    }
    int max_rows = 1;
    for (const auto& [d, n] : rows_in) max_rows = std::max(max_rows, n);
    // Centre each column vertically against the tallest one.
    const float total_h = static_cast<float>(max_rows) * (node_h + row_gap);
    for (std::size_t i = 0; i < g.nodes.size(); ++i) {
        const float col_h = static_cast<float>(rows_in[g.nodes[i].depth]) * (node_h + row_gap);
        pos[i].y += (total_h - col_h) * 0.5f;
    }
    const ImVec2 content(pad * 2 + static_cast<float>(max_d - min_d + 1) * (node_w + col_gap) - col_gap, pad * 2 + total_h);

    std::string recentre;
    const bool ctrl = ImGui::GetIO().KeyCtrl;
    if (ImGui::BeginChild("##refcanvas", ImVec2(0, -footer_h), ImGuiChildFlags_Borders,
                          ImGuiWindowFlags_HorizontalScrollbar | (ctrl ? ImGuiWindowFlags_NoScrollWithMouse : 0))) {
        const ImVec2 origin = ImGui::GetCursorScreenPos();
        // ADR-1642: Ctrl+wheel zooms about the pointer; dragging empty canvas or middle-dragging pans.
        const bool canvas_hovered = ImGui::IsWindowHovered();
        if (canvas_hovered && ctrl && ImGui::GetIO().MouseWheel != 0.0f) {
            const float before = ref_view_zoom_;
            set_reference_viewer_zoom(before * std::pow(1.15f, ImGui::GetIO().MouseWheel));
            const float k = ref_view_zoom_ / before;
            const ImVec2 wp = ImGui::GetWindowPos(), m = ImGui::GetMousePos();
            const float lx = m.x - wp.x, ly = m.y - wp.y;
            ImGui::SetScrollX(std::max(0.0f, (ImGui::GetScrollX() + lx) * k - lx));
            ImGui::SetScrollY(std::max(0.0f, (ImGui::GetScrollY() + ly) * k - ly));
        }
        const bool pan_left = canvas_hovered && !ImGui::IsAnyItemHovered() && ImGui::IsMouseDragging(ImGuiMouseButton_Left, 2.0f) &&
                              !ImGui::IsAnyItemActive();
        if ((canvas_hovered && ImGui::IsMouseDragging(ImGuiMouseButton_Middle, 0.0f)) || pan_left) {
            const ImVec2 d = ImGui::GetIO().MouseDelta;
            ImGui::SetScrollX(ImGui::GetScrollX() - d.x);
            ImGui::SetScrollY(ImGui::GetScrollY() - d.y);
        }
        ImFont* font = ImGui::GetFont();
        const float font_px = ImGui::GetFontSize() * zoom, line_px = ImGui::GetTextLineHeight() * zoom;
        ImDrawList* dl = ImGui::GetWindowDrawList();
        // Edges under the nodes: from the user's right edge to the target's left edge.
        for (const assets::ReferenceGraphEdge& e : g.edges) {
            const ImVec2 a(origin.x + pos[e.user].x + node_w, origin.y + pos[e.user].y + node_h * 0.5f);
            const ImVec2 b(origin.x + pos[e.target].x, origin.y + pos[e.target].y + node_h * 0.5f);
            const float bend = std::max(40.0f * s, std::abs(b.x - a.x) * 0.5f);
            const bool touches_sel = g.nodes[e.user].file == ref_view_selected_ || g.nodes[e.target].file == ref_view_selected_;
            const ImU32 col = u32(touches_sel ? tk::kInfo : ui::with_alpha(tk::kTextMuted, 0.55f));
            dl->AddBezierCubic(a, ImVec2(a.x + bend, a.y), ImVec2(b.x - bend, b.y), b, col, touches_sel ? 2.0f * s : 1.2f * s);
            // Path references break when the asset moves: dashed look via a small marker.
            if (e.by_path) dl->AddCircleFilled(ImVec2(b.x - 4.0f * s, b.y), 3.0f * s, u32(tk::kWarning));
        }
        for (std::size_t i = 0; i < g.nodes.size(); ++i) {
            const assets::ReferenceGraphNode& n = g.nodes[i];
            const ImVec2 p0(origin.x + pos[i].x, origin.y + pos[i].y);
            const ImVec2 p1(p0.x + node_w, p0.y + node_h);
            ImGui::SetCursorScreenPos(p0);
            ImGui::PushID(static_cast<int>(i));
            ImGui::InvisibleButton("##node", ImVec2(node_w, node_h));
            const bool hovered = ImGui::IsItemHovered();
            if (ImGui::IsItemClicked()) ref_view_selected_ = n.file;
            if (hovered && ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left) && i != 0) recentre = n.file;
            if (hovered) {
                std::string tip = n.file;
                if (!n.asset.is_nil()) tip += std::format("\n{}", assets::to_string(n.kind));
                std::size_t uses = 0, used = 0;
                for (const auto& e : g.edges) {
                    uses += e.user == i;
                    used += e.target == i;
                }
                tip += std::format("\nuses {} shown, used by {} shown\nDouble-click to centre on it", uses, used);
                kit::tooltip(tip.c_str());
            }
            ImGui::PopID();
            const bool selected = n.file == ref_view_selected_;
            dl->AddRectFilled(p0, p1, u32(hovered ? tk::kSurfaceHover : tk::kSurfaceRaised), 4.0f * s);
            const ImVec4 border = i == 0 ? tk::kAccent : selected ? tk::kInfo : tk::kBorderField;
            dl->AddRect(p0, p1, u32(border), 4.0f * s, i == 0 || selected ? 2.0f * s : 1.0f * s);
            const std::string name(file_name(n.file));
            const std::string sub = n.asset.is_nil() ? std::string(folder_of(n.file))
                                                     : std::format("{} - {}", assets::to_string(n.kind), folder_of(n.file));
            dl->PushClipRect(p0, p1, true);
            dl->AddText(font, font_px, ImVec2(p0.x + 8.0f * s, p0.y + 5.0f * s), u32(tk::kText), name.c_str());
            if (zoom >= 0.6f) // below that the second line no longer fits the shrunken node
                dl->AddText(font, font_px, ImVec2(p0.x + 8.0f * s, p0.y + 5.0f * s + line_px), u32(tk::kTextMuted), sub.c_str());
            dl->PopClipRect();
        }
        ImGui::SetCursorScreenPos(origin);
        ImGui::Dummy(content);
    }
    ImGui::EndChild();

    // Footer: what the selected node is, and what to do with it.
    const std::size_t sel = g.find(ref_view_selected_);
    if (sel != static_cast<std::size_t>(-1)) {
        const assets::ReferenceGraphNode& n = g.nodes[sel];
        if (sel != 0 && ImGui::SmallButton("Centre")) recentre = n.file;
        if (sel != 0) ImGui::SameLine();
        if (!n.asset.is_nil()) {
            if (ImGui::SmallButton("Show in Assets")) focus_asset(n.asset);
            ImGui::SameLine();
        } else if (n.file.ends_with(".vscene")) {
            if (ImGui::SmallButton("Open Scene"))
                if (auto st = open_scene(n.file); !st) notify(st.error().message, true);
            ImGui::SameLine();
        }
        ImGui::TextColored(tk::kTextMuted, "%s   (%zu files, %zu references; a yellow dot marks a reference by path)", n.file.c_str(),
                           g.nodes.size(), g.edges.size());
    }
    ImGui::End();
    if (!recentre.empty()) (void)open_reference_viewer(recentre);
}

void Editor::set_reference_viewer_zoom(float zoom) {
    ref_view_zoom_ = std::isfinite(zoom) ? std::clamp(zoom, 0.25f, 2.0f) : 1.0f;
}

float Editor::reference_viewer_fit_zoom(math::Vec2 content, math::Vec2 canvas) noexcept {
    if (!(content.x > 0) || !(content.y > 0) || !(canvas.x > 0) || !(canvas.y > 0)) return 1.0f;
    return std::clamp(std::min({canvas.x / content.x, canvas.y / content.y, 1.0f}), 0.25f, 2.0f); // never blows up a small graph
}

} // namespace gamut::editor
