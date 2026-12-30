// SPDX-License-Identifier: Apache-2.0
// Data Table Editor (ADR-1154): `.vtable` data tables (ADR-1153) as an editable grid. Typed
// cells are checked as you type (invalid ones are shown in red and block saving), rows and
// columns are added, moved, duplicated, sorted and removed from context menus, asset cells take
// a drop from the Assets panel, and edits have their own undo. Saving writes the CSV back with
// gameplay::write_data_table, so a running game picks it up on its next data.* call.
#include "gamut/editor/editor.hpp"
#include "widgets.hpp"

#include "gamut/core/fs.hpp"
#include "gamut/ui/style.hpp"

#include <imgui.h>
#include <imgui_internal.h> // ClearActiveID: a Shift-click selects a range instead of editing
#include <imgui_stdlib.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <cstring>
#include <format>
#include <span>
#include <unordered_map>

namespace gamut::editor {

namespace tk = ui::tokens;
namespace sfs = std::filesystem;

namespace {

constexpr const char* kAssetPayload = "GAMUT_ASSET"; // matches the asset browser's drag source
constexpr std::size_t kUndoLimit = 200;
constexpr gameplay::DataType kTypes[] = {gameplay::DataType::String, gameplay::DataType::Int, gameplay::DataType::Number,
                                         gameplay::DataType::Bool, gameplay::DataType::Asset, gameplay::DataType::Vec2,
                                         gameplay::DataType::Vec3, gameplay::DataType::Color, gameplay::DataType::List,
                                         gameplay::DataType::Numbers, gameplay::DataType::Rgba,
                                         gameplay::DataType::Vec2List, gameplay::DataType::Vec3List,
                                         gameplay::DataType::ColorList, gameplay::DataType::RgbaList,
                                         gameplay::DataType::Base};
constexpr int kTypeCount = static_cast<int>(std::size(kTypes)); // index = DataType value

std::string fresh_key(const gameplay::DataTable& t, std::string_view base) {
    std::string key(base);
    for (int i = 2; t.row(key) != gameplay::DataTable::npos; ++i) key = std::format("{}_{}", base, i);
    return key;
}

std::string fresh_column(const gameplay::DataTable& t, std::string_view base) {
    std::string name(base);
    for (int i = 2; t.column(name) != gameplay::DataTable::npos; ++i) name = std::format("{}_{}", base, i);
    return name;
}

std::string lower(std::string_view s) {
    std::string out(s);
    std::transform(out.begin(), out.end(), out.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return out;
}

// Any cell contains the (lower-case) needle.
bool row_matches(const gameplay::DataRow& row, std::string_view needle) {
    if (needle.empty()) return true;
    return std::ranges::any_of(row.cells, [&](const std::string& cell) { return lower(cell).find(needle) != std::string::npos; });
}

// A cell as spreadsheets write it to the clipboard: quoted when it holds a tab, newline or quote.
std::string tsv_cell(const std::string& cell) {
    if (cell.find_first_of("\t\r\n\"") == std::string::npos) return cell;
    std::string out = "\"";
    for (char c : cell) out += c == '"' ? std::string("\"\"") : std::string(1, c);
    return out + "\"";
}

// Tab-separated rows, with spreadsheet quoting. A trailing newline does not add an empty row.
std::vector<std::vector<std::string>> parse_tsv(std::string_view text) {
    std::vector<std::vector<std::string>> rows(1, std::vector<std::string>(1));
    bool quoted = false;
    for (std::size_t i = 0; i < text.size(); ++i) {
        const char c = text[i];
        std::string& cell = rows.back().back();
        if (quoted) {
            if (c == '"' && i + 1 < text.size() && text[i + 1] == '"') cell += '"', ++i;
            else if (c == '"') quoted = false;
            else cell += c;
        } else if (c == '"' && cell.empty()) quoted = true;
        else if (c == '\t') rows.back().emplace_back();
        else if (c == '\r' || c == '\n') {
            if (c == '\r' && i + 1 < text.size() && text[i + 1] == '\n') ++i;
            rows.emplace_back(1);
        } else cell += c;
    }
    if (rows.size() > 1 && rows.back().size() == 1 && rows.back().front().empty()) rows.pop_back();
    if (rows.size() == 1 && rows.front().size() == 1 && rows.front().front().empty()) rows.clear();
    return rows;
}

Editor::DataRange ordered(Editor::DataRange r) {
    if (r.row1 < r.row0) std::swap(r.row0, r.row1);
    if (r.column1 < r.column0) std::swap(r.column0, r.column1);
    return r;
}

} // namespace

std::vector<std::size_t> Editor::dt_range_rows(std::size_t row0, std::size_t row1) const {
    std::vector<std::size_t> rows;
    if (!dt_table_) return rows;
    const std::string needle = lower(dt_filter_);
    for (std::size_t r = row0; r <= row1 && r < dt_table_->rows.size(); ++r)
        if (row_matches(dt_table_->rows[r], needle)) rows.push_back(r);
    return rows;
}

void Editor::set_data_table_range(std::optional<DataRange> range) {
    if (!range || !dt_table_ || dt_table_->rows.empty()) {
        dt_range_.reset();
        return;
    }
    DataRange r = ordered(*range);
    r.row1 = std::min(r.row1, dt_table_->rows.size() - 1);
    r.column1 = std::min(r.column1, dt_table_->columns.size() - 1);
    if (r.row0 > r.row1 || r.column0 > r.column1) dt_range_.reset();
    else dt_range_ = r;
}

std::string Editor::copy_data_table_range(const DataRange& range) const {
    if (!dt_table_) return {};
    const DataRange r = ordered(range);
    std::string out;
    for (std::size_t row : dt_range_rows(r.row0, r.row1)) {
        for (std::size_t c = r.column0; c <= r.column1 && c < dt_table_->columns.size(); ++c) {
            if (c != r.column0) out += '\t';
            out += tsv_cell(dt_table_->rows[row].cells[c]);
        }
        out += '\n';
    }
    return out;
}

Result<Editor::DataRange> Editor::paste_data_table(const DataRange& at, std::string_view text) {
    if (!dt_table_) return make_error(ErrorCode::InvalidArgument, "no data table is open");
    gameplay::DataTable& t = *dt_table_;
    const DataRange target = ordered(at);
    if (target.column0 >= t.columns.size() || (target.row0 >= t.rows.size() && !t.rows.empty()))
        return make_error(ErrorCode::InvalidArgument, "no such cell");
    const auto cells = parse_tsv(text);
    if (cells.empty()) return make_error(ErrorCode::InvalidArgument, "there is nothing to paste");
    std::size_t width = 0;
    for (const auto& row : cells) width = std::max(width, row.size());

    // One copied cell fills a selected range, as in a spreadsheet.
    if (cells.size() == 1 && width == 1 && (target.row1 > target.row0 || target.column1 > target.column0)) {
        const std::vector<std::size_t> rows = dt_range_rows(target.row0, target.row1);
        const std::size_t last = std::min(target.column1, t.columns.size() - 1);
        dt_checkpoint();
        for (std::size_t r : rows)
            for (std::size_t c = target.column0; c <= last; ++c) t.rows[r].cells[c] = cells[0][0];
        t.reindex();
        return DataRange{target.row0, target.column0, rows.empty() ? target.row0 : rows.back(), last};
    }
    if (target.column0 + width > t.columns.size())
        return make_error(ErrorCode::InvalidArgument, std::format("the text has {} columns, but only {} fit from column '{}'", width,
                                                                  t.columns.size() - target.column0, t.columns[target.column0].name));
    std::vector<std::size_t> rows = t.rows.empty() ? std::vector<std::size_t>{} : dt_range_rows(target.row0, t.rows.size() - 1);
    dt_checkpoint();
    while (rows.size() < cells.size()) { // past the last row: new rows at the end
        gameplay::DataRow r;
        r.cells.assign(t.columns.size(), std::string{});
        r.cells[0] = fresh_key(t, "row");
        t.rows.push_back(std::move(r));
        t.reindex();
        rows.push_back(t.rows.size() - 1);
    }
    for (std::size_t i = 0; i < cells.size(); ++i)
        for (std::size_t j = 0; j < cells[i].size(); ++j) t.rows[rows[i]].cells[target.column0 + j] = cells[i][j];
    t.reindex();
    return DataRange{rows.front(), target.column0, rows[cells.size() - 1], target.column0 + width - 1};
}

Status Editor::clear_data_table_range(const DataRange& range) {
    if (!dt_table_) return make_error(ErrorCode::InvalidArgument, "no data table is open");
    const DataRange r = ordered(range);
    const std::size_t first = std::max<std::size_t>(r.column0, 1), last = std::min(r.column1, dt_table_->columns.size() - 1);
    if (first > last) return make_error(ErrorCode::InvalidArgument, "keys are not cleared; delete the rows instead");
    const std::vector<std::size_t> rows = dt_range_rows(r.row0, r.row1);
    bool any = false;
    for (std::size_t row : rows)
        for (std::size_t c = first; c <= last; ++c) any |= !dt_table_->rows[row].cells[c].empty();
    if (!any) return {};
    dt_checkpoint();
    for (std::size_t row : rows)
        for (std::size_t c = first; c <= last; ++c) dt_table_->rows[row].cells[c].clear();
    return {};
}

const gameplay::DataTable* Editor::data_table() const noexcept { return dt_table_ ? &*dt_table_ : nullptr; }

Status Editor::open_data_table(std::string_view path) {
    if (!db_) return make_error(ErrorCode::InvalidArgument, "no project is open");
    const assets::AssetRecord* rec = db_->find_path(path);
    if (!rec || rec->kind != assets::AssetKind::DataTable) return make_error(ErrorCode::NotFound, std::format("{} is not a data table in the project", path));
    if (dt_table_ && dt_dirty_ && dt_path_ != rec->path)
        return make_error(ErrorCode::InvalidArgument, std::format("{} has unsaved changes; save or revert it first", dt_path_));
    dt_path_ = rec->path;
    dt_table_.reset();
    dt_error_.clear();
    dt_undo_.clear();
    dt_redo_.clear();
    dt_dirty_ = false;
    show_data_table_ = true;
    show_panel(Panel::DataTableEditor);
    auto text = fs::read_text(db_->source_path(*rec));
    if (!text) {
        dt_error_ = text.error().message;
        return make_error(text.error().code, std::format("{}: {}", rec->path, dt_error_));
    }
    auto t = gameplay::parse_data_table(*text, rec->path);
    if (!t) {
        dt_error_ = t.error().message;
        return make_error(ErrorCode::InvalidArgument, dt_error_);
    }
    dt_table_ = std::move(*t);
    return {};
}

Result<Uuid> Editor::create_data_table(std::string_view relative_path) {
    if (!db_) return make_error(ErrorCode::InvalidArgument, "no project is open");
    std::string rel(relative_path);
    if (rel.empty()) {
        rel = "data/Table.vtable";
        for (int i = 2; sfs::exists(db_->assets_dir() / rel); ++i) rel = std::format("data/Table_{}.vtable", i);
    } else if (!rel.ends_with(gameplay::kDataTableExtension)) {
        rel += gameplay::kDataTableExtension;
    }
    auto clean = fs::sanitize_relative(rel);
    if (!clean) return std::move(clean).error();
    const sfs::path file = db_->assets_dir() / *clean;
    if (sfs::exists(file)) return make_error(ErrorCode::AlreadyExists, *clean + " already exists");
    std::error_code ec;
    sfs::create_directories(file.parent_path(), ec);
    gameplay::DataTable t;
    t.columns = {{"id", gameplay::DataType::String}, {"name", gameplay::DataType::String}, {"value", gameplay::DataType::Number}};
    t.rows = {gameplay::DataRow{{"first", "First", "1"}}};
    GAMUT_TRY_STATUS(fs::write_text_atomic(file, gameplay::write_data_table(t)));
    (void)db_->refresh();
    const assets::AssetRecord* rec = db_->find_path(*clean);
    if (!rec) return make_error(ErrorCode::IoError, "data table was written but not registered: " + *clean);
    notify("Created data table " + *clean);
    if (!dt_dirty_) GAMUT_TRY_STATUS(open_data_table(rec->path));
    return rec->uuid;
}

Status Editor::save_data_table() {
    if (!db_ || !dt_table_) return make_error(ErrorCode::InvalidArgument, "no data table is open");
    if (const auto problems = dt_table_->problems(); !problems.empty())
        return make_error(ErrorCode::InvalidArgument,
                          std::format("{} not saved: {}{}", dt_path_, problems.front(),
                                      problems.size() > 1 ? std::format(" (and {} more)", problems.size() - 1) : std::string{}));
    const assets::AssetRecord* rec = db_->find_path(dt_path_);
    if (!rec) return make_error(ErrorCode::NotFound, dt_path_ + " is no longer in the project");
    GAMUT_TRY_STATUS(fs::write_text_atomic(db_->source_path(*rec), gameplay::write_data_table(*dt_table_)));
    dt_dirty_ = false;
    notify("Saved " + dt_path_);
    return {};
}

void Editor::revert_data_table() {
    if (dt_path_.empty()) return;
    dt_dirty_ = false;
    const std::string path = dt_path_;
    (void)open_data_table(path);
}

void Editor::dt_checkpoint() {
    if (!dt_table_) return;
    dt_undo_.push_back(*dt_table_);
    if (dt_undo_.size() > kUndoLimit) dt_undo_.erase(dt_undo_.begin());
    dt_redo_.clear();
    dt_dirty_ = true;
}

bool Editor::undo_data_table() {
    if (!dt_table_ || dt_undo_.empty()) return false;
    dt_redo_.push_back(std::move(*dt_table_));
    dt_table_ = std::move(dt_undo_.back());
    dt_undo_.pop_back();
    dt_table_->reindex();
    dt_dirty_ = true;
    return true;
}

bool Editor::redo_data_table() {
    if (!dt_table_ || dt_redo_.empty()) return false;
    dt_undo_.push_back(std::move(*dt_table_));
    dt_table_ = std::move(dt_redo_.back());
    dt_redo_.pop_back();
    dt_table_->reindex();
    dt_dirty_ = true;
    return true;
}

Status Editor::set_data_table_cell(std::size_t row, std::size_t column, std::string text) {
    if (!dt_table_) return make_error(ErrorCode::InvalidArgument, "no data table is open");
    if (row >= dt_table_->rows.size() || column >= dt_table_->columns.size()) return make_error(ErrorCode::InvalidArgument, "no such cell");
    if (dt_table_->rows[row].cells[column] == text) return {};
    dt_checkpoint();
    dt_table_->rows[row].cells[column] = std::move(text);
    if (column == 0) dt_table_->reindex();
    return gameplay::check_data_cell(dt_table_->columns[column].type, dt_table_->rows[row].cells[column]);
}

std::size_t Editor::add_data_table_row(std::size_t at) {
    if (!dt_table_) return gameplay::DataTable::npos;
    dt_checkpoint();
    gameplay::DataRow r;
    r.cells.assign(dt_table_->columns.size(), std::string{});
    r.cells[0] = fresh_key(*dt_table_, "row");
    at = std::min(at, dt_table_->rows.size());
    dt_table_->rows.insert(dt_table_->rows.begin() + static_cast<std::ptrdiff_t>(at), std::move(r));
    dt_table_->reindex();
    return at;
}

Status Editor::duplicate_data_table_row(std::size_t row) {
    if (!dt_table_ || row >= dt_table_->rows.size()) return make_error(ErrorCode::InvalidArgument, "no such row");
    dt_checkpoint();
    gameplay::DataRow copy = dt_table_->rows[row];
    copy.cells[0] = fresh_key(*dt_table_, copy.cells[0].empty() ? "row" : copy.cells[0]);
    dt_table_->rows.insert(dt_table_->rows.begin() + static_cast<std::ptrdiff_t>(row + 1), std::move(copy));
    dt_table_->reindex();
    return {};
}

Status Editor::remove_data_table_row(std::size_t row) {
    if (!dt_table_ || row >= dt_table_->rows.size()) return make_error(ErrorCode::InvalidArgument, "no such row");
    dt_checkpoint();
    dt_table_->rows.erase(dt_table_->rows.begin() + static_cast<std::ptrdiff_t>(row));
    dt_table_->reindex();
    return {};
}

Status Editor::move_data_table_row(std::size_t row, int delta) {
    if (!dt_table_ || row >= dt_table_->rows.size()) return make_error(ErrorCode::InvalidArgument, "no such row");
    const auto to = static_cast<std::ptrdiff_t>(row) + delta;
    if (to < 0 || to >= static_cast<std::ptrdiff_t>(dt_table_->rows.size())) return make_error(ErrorCode::InvalidArgument, "the row cannot move further");
    dt_checkpoint();
    auto& rows = dt_table_->rows;
    gameplay::DataRow moving = std::move(rows[row]);
    rows.erase(rows.begin() + static_cast<std::ptrdiff_t>(row));
    rows.insert(rows.begin() + to, std::move(moving));
    dt_table_->reindex();
    return {};
}

Status Editor::add_data_table_column(std::string name, gameplay::DataType type, std::size_t at) {
    if (!dt_table_) return make_error(ErrorCode::InvalidArgument, "no data table is open");
    if (name.empty()) name = fresh_column(*dt_table_, "column");
    if (!gameplay::is_data_column_name(name))
        return make_error(ErrorCode::InvalidArgument, std::format("'{}' is not a column name: use letters, digits and _, not starting with a digit", name));
    if (dt_table_->column(name) != gameplay::DataTable::npos) return make_error(ErrorCode::AlreadyExists, std::format("column '{}' already exists", name));
    at = std::clamp<std::size_t>(at, 1, dt_table_->columns.size());
    dt_checkpoint();
    dt_table_->columns.insert(dt_table_->columns.begin() + static_cast<std::ptrdiff_t>(at), gameplay::DataColumn{std::move(name), type});
    for (auto& r : dt_table_->rows) r.cells.insert(r.cells.begin() + static_cast<std::ptrdiff_t>(at), std::string{});
    return {};
}

Status Editor::remove_data_table_column(std::size_t column) {
    if (!dt_table_ || column >= dt_table_->columns.size()) return make_error(ErrorCode::InvalidArgument, "no such column");
    if (column == 0) return make_error(ErrorCode::InvalidArgument, "the key column cannot be removed");
    dt_checkpoint();
    dt_table_->columns.erase(dt_table_->columns.begin() + static_cast<std::ptrdiff_t>(column));
    for (auto& r : dt_table_->rows) r.cells.erase(r.cells.begin() + static_cast<std::ptrdiff_t>(column));
    return {};
}

Status Editor::set_data_table_column(std::size_t column, std::string name, gameplay::DataType type) {
    if (!dt_table_ || column >= dt_table_->columns.size()) return make_error(ErrorCode::InvalidArgument, "no such column");
    if (!gameplay::is_data_column_name(name))
        return make_error(ErrorCode::InvalidArgument, std::format("'{}' is not a column name: use letters, digits and _, not starting with a digit", name));
    if (const std::size_t other = dt_table_->column(name); other != gameplay::DataTable::npos && other != column)
        return make_error(ErrorCode::AlreadyExists, std::format("column '{}' already exists", name));
    if (column == 0 && type != gameplay::DataType::String) return make_error(ErrorCode::InvalidArgument, "the key column is always text");
    auto& c = dt_table_->columns[column];
    if (c.name == name && c.type == type) return {};
    dt_checkpoint();
    c.name = std::move(name);
    c.type = type;
    return {};
}

Status Editor::sort_data_table(std::size_t column, bool descending) {
    if (!dt_table_ || column >= dt_table_->columns.size()) return make_error(ErrorCode::InvalidArgument, "no such column");
    dt_checkpoint();
    const gameplay::DataType type = dt_table_->columns[column].type;
    std::stable_sort(dt_table_->rows.begin(), dt_table_->rows.end(), [&](const gameplay::DataRow& a, const gameplay::DataRow& b) {
        const gameplay::DataValue va = gameplay::data_value(type, a.cells[column]), vb = gameplay::data_value(type, b.cells[column]);
        return descending ? vb < va : va < vb;
    });
    dt_table_->reindex();
    return {};
}

void Editor::draw_data_table_editor() {
    data_table_focused_ = false;
    if (!show_data_table_) return;
    ImGui::SetNextWindowSize(ImVec2(820, 460), ImGuiCond_FirstUseEver);
    if (!ImGui::Begin(panel_title(Panel::DataTableEditor), &show_data_table_)) {
        ImGui::End();
        return;
    }
    data_table_focused_ = ImGui::IsWindowFocused(ImGuiFocusedFlags_RootAndChildWindows);
    if (!db_) {
        ImGui::TextColored(tk::kTextMuted, "Open a project to edit its data tables.");
        ImGui::End();
        return;
    }
    if (dt_path_.empty()) {
        ImGui::TextWrapped("Data tables hold rows of typed values that scripts read by key with data.get. "
                           "Double-click a .vtable in Assets, or create one.");
        if (ImGui::Button("New Data Table"))
            if (auto id = create_data_table(); !id) notify(id.error().message, true);
        ImGui::End();
        return;
    }

    // Toolbar.
    ImGui::TextUnformatted(dt_path_.c_str());
    if (dt_dirty_) {
        ImGui::SameLine();
        ImGui::TextColored(tk::kWarning, "(unsaved)");
    }
    ImGui::SameLine();
    ImGui::BeginDisabled(!dt_table_ || !dt_dirty_);
    if (ImGui::SmallButton("Save"))
        if (auto st = save_data_table(); !st) notify(st.error().message, true);
    ImGui::EndDisabled();
    kit::tooltip("Write the table (Ctrl+S while this window is focused); refused while a cell is invalid");
    ImGui::SameLine();
    ImGui::BeginDisabled(!dt_dirty_);
    if (ImGui::SmallButton("Revert")) revert_data_table();
    ImGui::EndDisabled();
    ImGui::SameLine();
    ImGui::BeginDisabled(dt_undo_.empty());
    if (ImGui::SmallButton("Undo")) (void)undo_data_table();
    ImGui::EndDisabled();
    ImGui::SameLine();
    ImGui::BeginDisabled(dt_redo_.empty());
    if (ImGui::SmallButton("Redo")) (void)redo_data_table();
    ImGui::EndDisabled();
    ImGui::SameLine();
    if (ImGui::SmallButton("Edit as Text"))
        if (auto st = edit_in_studio(dt_path_); !st) notify(st.error().message, true);
    kit::tooltip("Open the CSV in the Script Editor");

    if (!dt_table_) {
        ImGui::Separator();
        ImGui::TextColored(tk::kDanger, "This table does not load:");
        ImGui::TextWrapped("%s", dt_error_.c_str());
        if (ImGui::Button("Reload")) revert_data_table();
        ImGui::End();
        return;
    }
    gameplay::DataTable& t = *dt_table_;

    if (ImGui::IsWindowFocused(ImGuiFocusedFlags_RootAndChildWindows) && !ImGui::GetIO().WantTextInput) {
        const bool ctrl = ImGui::GetIO().KeyCtrl || ImGui::GetIO().KeySuper;
        if (ctrl && ImGui::IsKeyPressed(ImGuiKey_S) && dt_dirty_)
            if (auto st = save_data_table(); !st) notify(st.error().message, true);
        if (ctrl && ImGui::IsKeyPressed(ImGuiKey_Z)) (void)(ImGui::GetIO().KeyShift ? redo_data_table() : undo_data_table());
        if (ctrl && ImGui::IsKeyPressed(ImGuiKey_Y)) (void)redo_data_table();
        if (dt_range_) {
            const DataRange r = *dt_range_;
            if (ctrl && (ImGui::IsKeyPressed(ImGuiKey_C) || ImGui::IsKeyPressed(ImGuiKey_X))) {
                ImGui::SetClipboardText(copy_data_table_range(r).c_str());
                const std::size_t rows = dt_range_rows(r.row0, r.row1).size(), cols = r.column1 - r.column0 + 1;
                notify(std::format("Copied {} row{} by {} column{}", rows, rows == 1 ? "" : "s", cols, cols == 1 ? "" : "s"));
                if (ImGui::IsKeyPressed(ImGuiKey_X))
                    if (auto st = clear_data_table_range(r); !st) notify(st.error().message, true);
            }
            if (ImGui::IsKeyPressed(ImGuiKey_Delete) || ImGui::IsKeyPressed(ImGuiKey_Backspace))
                if (auto st = clear_data_table_range(r); !st) notify(st.error().message, true);
            if (ImGui::IsKeyPressed(ImGuiKey_Escape)) dt_range_.reset();
        }
        if (ctrl && ImGui::IsKeyPressed(ImGuiKey_V) && (dt_range_ || dt_anchor_)) {
            const DataRange at = dt_range_.value_or(DataRange{dt_anchor_->first, dt_anchor_->second, dt_anchor_->first, dt_anchor_->second});
            const char* clip = ImGui::GetClipboardText();
            if (auto r = paste_data_table(at, clip ? clip : ""); !r) notify(r.error().message, true);
            else set_data_table_range(*r);
        }
    } else if (ImGui::IsWindowFocused(ImGuiFocusedFlags_RootAndChildWindows) && dt_anchor_ && (ImGui::GetIO().KeyCtrl || ImGui::GetIO().KeySuper) &&
               ImGui::IsKeyPressed(ImGuiKey_V)) {
        // Typing in a cell: text with tabs or newlines (copied from a spreadsheet) is a range,
        // pasted from this cell instead of into it.
        const char* clip = ImGui::GetClipboardText();
        if (clip && std::string_view(clip).find_first_of("\t\n") != std::string_view::npos) {
            ImGui::ClearActiveID();
            dt_editing_ = false;
            const DataRange at{dt_anchor_->first, dt_anchor_->second, dt_anchor_->first, dt_anchor_->second};
            if (auto r = paste_data_table(at, clip); !r) notify(r.error().message, true);
            else set_data_table_range(*r);
        }
    }

    if (ImGui::SmallButton("+ Row")) dt_select_row_ = add_data_table_row();
    ImGui::SameLine();
    if (ImGui::SmallButton("+ Column")) ImGui::OpenPopup("##dt_new_column");
    if (ImGui::BeginPopup("##dt_new_column")) {
        ImGui::SetNextItemWidth(160);
        const bool enter = ImGui::InputTextWithHint("##name", "name", &dt_new_column_, ImGuiInputTextFlags_EnterReturnsTrue);
        ImGui::SameLine();
        ImGui::SetNextItemWidth(100);
        if (ImGui::BeginCombo("##type", gameplay::to_string(kTypes[dt_new_type_]))) {
            for (int i = 0; i < kTypeCount; ++i)
                if (ImGui::Selectable(gameplay::to_string(kTypes[i]), i == dt_new_type_)) dt_new_type_ = i;
            ImGui::EndCombo();
        }
        ImGui::SameLine();
        if (ImGui::Button("Add") || enter) {
            if (auto st = add_data_table_column(dt_new_column_, kTypes[dt_new_type_], t.columns.size()); !st) notify(st.error().message, true);
            else {
                dt_new_column_.clear();
                ImGui::CloseCurrentPopup();
            }
        }
        ImGui::EndPopup();
    }
    ImGui::SameLine();
    ImGui::SetNextItemWidth(200);
    ImGui::InputTextWithHint("##dt_filter", "Filter rows", &dt_filter_);
    const std::vector<std::string> problems = t.problems();
    ImGui::SameLine();
    if (problems.empty()) ImGui::TextColored(tk::kTextMuted, "%zu rows, %zu columns", t.rows.size(), t.columns.size());
    else {
        ImGui::TextColored(tk::kDanger, "%zu problem%s", problems.size(), problems.size() == 1 ? "" : "s");
        if (ImGui::IsItemHovered()) {
            ImGui::BeginTooltip();
            for (std::size_t i = 0; i < std::min<std::size_t>(problems.size(), 12); ++i) ImGui::TextUnformatted(problems[i].c_str());
            if (problems.size() > 12) ImGui::TextDisabled("and %zu more", problems.size() - 12);
            ImGui::EndTooltip();
        }
    }

    // Rows that pass the filter (any cell contains it, case-insensitive).
    const std::vector<std::size_t> visible = t.rows.empty() ? std::vector<std::size_t>{} : dt_range_rows(0, t.rows.size() - 1);
    if (dt_range_ && (dt_range_->row1 >= t.rows.size() || dt_range_->column1 >= t.columns.size())) set_data_table_range(dt_range_);
    const bool shift = ImGui::GetIO().KeyShift;
    auto in_range = [&](std::size_t r, std::size_t c) {
        return dt_range_ && r >= dt_range_->row0 && r <= dt_range_->row1 && c >= dt_range_->column0 && c <= dt_range_->column1;
    };
    std::unordered_map<std::string, int> key_counts;
    for (const auto& r : t.rows) ++key_counts[r.key()];

    // Deferred structural edits (they invalidate the loop's indices).
    enum class Op { None, InsertAbove, InsertBelow, Duplicate, Remove, Up, Down, SortAsc, SortDesc, RemoveColumn, InsertColumn };
    Op op = Op::None;
    std::size_t op_index = 0;

    const int ncols = static_cast<int>(t.columns.size()) + 1;
    const ImGuiTableFlags flags = ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg | ImGuiTableFlags_ScrollX | ImGuiTableFlags_ScrollY |
                                  ImGuiTableFlags_Resizable | ImGuiTableFlags_SizingFixedFit;
    if (ncols <= 64 && ImGui::BeginTable("##dt_grid", ncols, flags)) {
        ImGui::TableSetupScrollFreeze(2, 1);
        ImGui::TableSetupColumn("#", ImGuiTableColumnFlags_WidthFixed, 36);
        for (const auto& c : t.columns) ImGui::TableSetupColumn(c.name.c_str(), ImGuiTableColumnFlags_WidthFixed, c.type == gameplay::DataType::Bool ? 70.0f : 140.0f);
        // Header: name and type, context menu to rename, retype, sort, insert and remove.
        ImGui::TableNextRow(ImGuiTableRowFlags_Headers);
        ImGui::TableSetColumnIndex(0);
        ImGui::TextDisabled("#");
        for (std::size_t c = 0; c < t.columns.size(); ++c) {
            ImGui::TableSetColumnIndex(static_cast<int>(c) + 1);
            ImGui::PushID(static_cast<int>(c));
            const auto& col = t.columns[c];
            const std::string label = c == 0 ? col.name + " (key)" : std::format("{}: {}", col.name, gameplay::to_string(col.type));
            if (ImGui::Selectable(label.c_str(), false) && !t.rows.empty()) { // the column; Shift: columns from the last one
                const std::size_t from = shift && dt_anchor_ ? dt_anchor_->second : c;
                if (!shift || !dt_anchor_) dt_anchor_ = {0, c};
                set_data_table_range(DataRange{0, from, t.rows.size() - 1, c});
            }
            if (ImGui::BeginPopupContextItem("##col")) {
                if (ImGui::IsWindowAppearing()) {
                    dt_rename_ = col.name;
                    dt_retype_ = static_cast<int>(col.type);
                }
                ImGui::SetNextItemWidth(160);
                ImGui::InputText("Name", &dt_rename_);
                if (c != 0) {
                    ImGui::SetNextItemWidth(160);
                    if (ImGui::BeginCombo("Type", gameplay::to_string(kTypes[dt_retype_]))) {
                        for (int i = 0; i < kTypeCount; ++i)
                            if (ImGui::Selectable(gameplay::to_string(kTypes[i]), i == dt_retype_)) dt_retype_ = i;
                        ImGui::EndCombo();
                    }
                }
                if (ImGui::Button("Apply")) {
                    if (auto st = set_data_table_column(c, dt_rename_, kTypes[dt_retype_]); !st) notify(st.error().message, true);
                    else ImGui::CloseCurrentPopup();
                }
                ImGui::Separator();
                if (ImGui::MenuItem("Sort Ascending")) op = Op::SortAsc, op_index = c;
                if (ImGui::MenuItem("Sort Descending")) op = Op::SortDesc, op_index = c;
                if (ImGui::MenuItem("Insert Column After")) op = Op::InsertColumn, op_index = c + 1;
                if (ImGui::MenuItem("Remove Column", nullptr, false, c != 0)) op = Op::RemoveColumn, op_index = c;
                ImGui::EndPopup();
            }
            ImGui::PopID();
        }

        ImGuiListClipper clip;
        clip.Begin(static_cast<int>(visible.size()));
        while (clip.Step()) {
            for (int vi = clip.DisplayStart; vi < clip.DisplayEnd; ++vi) {
                const std::size_t r = visible[static_cast<std::size_t>(vi)];
                ImGui::TableNextRow();
                ImGui::PushID(static_cast<int>(r));
                ImGui::TableSetColumnIndex(0);
                const bool row_selected = dt_select_row_ == r;
                if (ImGui::Selectable(std::to_string(r + 1).c_str(), row_selected)) { // the row; Shift: rows from the last one
                    const std::size_t from = shift && dt_anchor_ ? dt_anchor_->first : r;
                    if (!shift || !dt_anchor_) dt_anchor_ = {r, 0};
                    dt_select_row_ = r;
                    set_data_table_range(DataRange{from, 0, r, t.columns.size() - 1});
                }
                if (ImGui::BeginPopupContextItem("##row")) {
                    if (ImGui::MenuItem("Insert Row Above")) op = Op::InsertAbove, op_index = r;
                    if (ImGui::MenuItem("Insert Row Below")) op = Op::InsertBelow, op_index = r;
                    if (ImGui::MenuItem("Duplicate Row")) op = Op::Duplicate, op_index = r;
                    if (ImGui::MenuItem("Move Up", nullptr, false, r > 0)) op = Op::Up, op_index = r;
                    if (ImGui::MenuItem("Move Down", nullptr, false, r + 1 < t.rows.size())) op = Op::Down, op_index = r;
                    ImGui::Separator();
                    if (ImGui::MenuItem("Delete Row")) op = Op::Remove, op_index = r;
                    ImGui::EndPopup();
                }
                for (std::size_t c = 0; c < t.columns.size(); ++c) {
                    ImGui::TableSetColumnIndex(static_cast<int>(c) + 1);
                    ImGui::PushID(static_cast<int>(c));
                    std::string& cell = t.rows[r].cells[c];
                    const gameplay::DataType type = t.columns[c].type;
                    bool bad = !gameplay::check_data_cell(type, cell);
                    if (c == 0) bad = cell.empty() || key_counts[cell] > 1;
                    else if (type == gameplay::DataType::Asset && !cell.empty() && !bad && !db_->find_path(cell)) bad = true;
                    else if (type == gameplay::DataType::Base && !cell.empty() && (cell == t.rows[r].key() || t.row(cell) == gameplay::DataTable::npos))
                        bad = true;
                    // An empty cell of a row with a base shows the value it inherits, greyed (ADR-1449).
                    std::string inherited;
                    if (cell.empty() && c > 0 && type != gameplay::DataType::Base) {
                        const std::size_t from = t.source_row(r, c);
                        if (from != gameplay::DataTable::npos && from != r) inherited = t.rows[from].cells[c];
                    }
                    if (bad) ImGui::TableSetBgColor(ImGuiTableBgTarget_CellBg, ImGui::GetColorU32(ui::with_alpha(tk::kDanger, 0.25f)));
                    else if (in_range(r, c)) ImGui::TableSetBgColor(ImGuiTableBgTarget_CellBg, ImGui::GetColorU32(ui::with_alpha(tk::kAccent, 0.22f)));
                    // A click puts the anchor here; Shift-click selects the range from the anchor.
                    auto clicked_cell = [&] {
                        if (shift && dt_anchor_ && ImGui::IsMouseClicked(ImGuiMouseButton_Left)) {
                            set_data_table_range(DataRange{dt_anchor_->first, dt_anchor_->second, r, c});
                            return true;
                        }
                        dt_anchor_ = {r, c};
                        dt_range_.reset();
                        return false;
                    };
                    ImGui::SetNextItemWidth(-FLT_MIN);
                    if (type == gameplay::DataType::Bool && !bad) {
                        bool v = std::get<bool>(gameplay::data_value(type, cell));
                        if (ImGui::Checkbox("##v", &v) && !clicked_cell()) (void)set_data_table_cell(r, c, v ? "true" : "false");
                    } else {
                        // Colour cells get a swatch that opens a picker (ADR-1585); one drag is one undo step.
                        if ((type == gameplay::DataType::Color || type == gameplay::DataType::Rgba) && !bad) {
                            const std::string& shown = cell.empty() ? inherited : cell;
                            const bool alpha = type == gameplay::DataType::Rgba;
                            const gameplay::DataValue v = gameplay::data_value(type, shown);
                            std::array<double, 4> lin{0, 0, 0, 1};
                            if (alpha) lin = std::get<gameplay::DataRgba>(v);
                            else {
                                const auto& rgb = std::get<gameplay::DataVector>(v);
                                lin = {rgb[0], rgb[1], rgb[2], 1};
                            }
                            float col[4];
                            for (int k = 0; k < 4; ++k)
                                col[k] = static_cast<float>(k < 3 ? gameplay::data_color_to_srgb(lin[static_cast<std::size_t>(k)])
                                                                  : lin[static_cast<std::size_t>(k)]);
                            const ImGuiColorEditFlags pick_flags = ImGuiColorEditFlags_NoInputs | ImGuiColorEditFlags_NoLabel |
                                                              (alpha ? ImGuiColorEditFlags_AlphaPreviewHalf | ImGuiColorEditFlags_AlphaBar
                                                                     : ImGuiColorEditFlags_NoAlpha);
                            if (ImGui::ColorEdit4("##swatch", col, pick_flags) && !clicked_cell()) {
                                if (!dt_editing_) {
                                    dt_checkpoint();
                                    dt_editing_ = true;
                                }
                                for (int k = 0; k < 4; ++k)
                                    lin[static_cast<std::size_t>(k)] =
                                        k < 3 ? gameplay::data_color_from_srgb(col[k]) : static_cast<double>(col[k]);
                                const bool hex = shown.empty() || shown.find('#') != std::string::npos;
                                cell = gameplay::format_data_color(std::span<const double>(lin.data(), alpha ? 4 : 3), hex);
                            }
                            if (dt_editing_ && !ImGui::IsAnyItemActive()) dt_editing_ = false;
                            ImGui::SameLine(0, 4);
                            ImGui::SetNextItemWidth(-FLT_MIN);
                        }
                        // Edit a copy so one typing session is one undo step.
                        std::string edit = cell;
                        bool typed = false;
                        {
                            const kit::MonoFont mono; // cells are data: keys, numbers and paths line up
                            typed = inherited.empty() ? ImGui::InputText("##v", &edit) : ImGui::InputTextWithHint("##v", inherited.c_str(), &edit);
                        }
                        if (ImGui::IsItemActivated() && clicked_cell()) {
                            ImGui::ClearActiveID();
                            typed = false;
                        }
                        if (typed) {
                            if (!dt_editing_) {
                                dt_checkpoint();
                                dt_editing_ = true;
                            }
                            cell = std::move(edit);
                            if (c == 0) t.reindex();
                        }
                        if (ImGui::IsItemDeactivated()) dt_editing_ = false;
                        if (type == gameplay::DataType::Asset && ImGui::BeginDragDropTarget()) {
                            if (const ImGuiPayload* p = ImGui::AcceptDragDropPayload(kAssetPayload)) {
                                Uuid id;
                                std::memcpy(&id, p->Data, sizeof(Uuid));
                                if (const auto* rec = db_->find(id)) (void)set_data_table_cell(r, c, rec->path);
                            }
                            ImGui::EndDragDropTarget();
                        }
                        if (bad && ImGui::IsItemHovered()) {
                            if (c == 0) ImGui::SetTooltip(cell.empty() ? "The key is empty" : "This key is used by another row");
                            else if (auto st = gameplay::check_data_cell(type, cell); !st) ImGui::SetTooltip("%s", st.error().message.c_str());
                            else if (type == gameplay::DataType::Base)
                                ImGui::SetTooltip(cell == t.rows[r].key() ? "A row cannot be its own base" : "No row has the key %s", cell.c_str());
                            else ImGui::SetTooltip("No asset at %s", cell.c_str());
                        }
                    }
                    ImGui::PopID();
                }
                ImGui::PopID();
            }
        }
        ImGui::EndTable();
    } else if (ncols > 64) {
        ImGui::TextColored(tk::kWarning, "This table has more than 63 columns; edit it as text.");
    }

    switch (op) {
    case Op::None: break;
    case Op::InsertAbove: dt_select_row_ = add_data_table_row(op_index); break;
    case Op::InsertBelow: dt_select_row_ = add_data_table_row(op_index + 1); break;
    case Op::Duplicate: (void)duplicate_data_table_row(op_index); break;
    case Op::Remove: (void)remove_data_table_row(op_index); break;
    case Op::Up: (void)move_data_table_row(op_index, -1); break;
    case Op::Down: (void)move_data_table_row(op_index, 1); break;
    case Op::SortAsc: (void)sort_data_table(op_index, false); break;
    case Op::SortDesc: (void)sort_data_table(op_index, true); break;
    case Op::RemoveColumn: (void)remove_data_table_column(op_index); break;
    case Op::InsertColumn:
        if (auto st = add_data_table_column({}, gameplay::DataType::String, op_index); !st) notify(st.error().message, true);
        break;
    }
    ImGui::End();
}

} // namespace gamut::editor
