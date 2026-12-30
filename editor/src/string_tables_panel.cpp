// SPDX-License-Identifier: Apache-2.0
// String Tables window (ADR-0562): every key of every assets/localization/*.vstrings
// side by side, with missing translations marked. Edits rewrite the files at once through
// gameui::set_table_string (layout kept), so hot reload carries them into Play, and each edit is
// one step of the window's own undo history.
#include "gamut/editor/editor.hpp"
#include "widgets.hpp"

#include "gamut/core/fs.hpp"
#include "gamut/core/json.hpp"
#include "gamut/editor/undo.hpp"
#include "gamut/gameplay/dialogue.hpp"
#include "gamut/gameplay/gameplay.hpp"
#include "gamut/gameui/gameui.hpp"
#include "gamut/scene/prefab.hpp"
#include "gamut/script/script.hpp"
#include "gamut/gameui/localization.hpp"
#include "gamut/ui/style.hpp"

#include <imgui.h>
#include <imgui_stdlib.h>

#include <algorithm>
#include <cctype>
#include <format>
#include <set>

namespace gamut::editor {

namespace tk = ui::tokens;

namespace {

constexpr std::uint64_t kMaxTableBytes = 16ull << 20;

bool valid_locale_code(std::string_view code) {
    return !code.empty() && code.size() <= 32 &&
           std::ranges::all_of(code, [](char c) { return std::isalnum(static_cast<unsigned char>(c)) || c == '-' || c == '_'; });
}

std::optional<std::string> read_file(const fs::Path& path) {
    std::error_code ec;
    if (!std::filesystem::exists(path, ec)) return std::nullopt;
    auto text = fs::read_text(path, kMaxTableBytes);
    if (!text) return std::nullopt;
    return std::move(*text);
}

} // namespace

void Editor::reload_string_tables() {
    string_tables_loaded_ = true;
    string_columns_.clear();
    string_keys_.clear();
    if (!db_ || !project_) return;
    const std::string& def = project_->settings().default_locale;
    const fs::Path dir = db_->assets_dir() / std::string(gameui::kLocalizationFolder);
    for (const std::string& code : project_locales()) {
        StringTableColumn col;
        col.locale = code;
        auto text = fs::read_text(dir / (code + std::string(gameui::kStringTableExtension)), kMaxTableBytes);
        if (!text) {
            col.error = text.error().message;
        } else if (auto t = gameui::StringTable::parse(*text)) {
            col.table = std::move(*t);
            col.name = col.table.display_name();
        } else {
            col.error = t.error().message;
        }
        string_columns_.push_back(std::move(col));
    }
    std::ranges::stable_sort(string_columns_, [&](const StringTableColumn& a, const StringTableColumn& b) {
        return (a.locale == def) > (b.locale == def);
    });
    std::set<std::string> keys;
    for (const auto& c : string_columns_)
        for (auto& k : c.table.keys()) keys.insert(std::move(k));
    string_keys_.assign(keys.begin(), keys.end());
    for (auto& c : string_columns_)
        if (c.error.empty())
            c.missing = static_cast<std::size_t>(std::ranges::count_if(string_keys_, [&](const std::string& k) { return !c.table.find(k); }));
}

Status Editor::write_string_tables(StringTableEdit edit) {
    for (const auto& f : edit.files) {
        if (!f.after) continue;
        std::error_code ec;
        std::filesystem::create_directories(f.path.parent_path(), ec);
        GAMUT_TRY_STATUS(fs::write_text_atomic(f.path, *f.after));
    }
    string_undo_.push_back(std::move(edit));
    string_redo_.clear();
    reload_string_tables();
    return {};
}

Status Editor::set_translation(std::string_view locale, std::string_view key, const std::optional<std::string>& text) {
    if (!db_ || !project_) return make_error(ErrorCode::InvalidArgument, "no project is open");
    if (!string_tables_loaded_) reload_string_tables();
    const auto col = std::ranges::find(string_columns_, locale, &StringTableColumn::locale);
    if (col == string_columns_.end()) return make_error(ErrorCode::NotFound, std::format("there is no '{}' string table", locale));
    if (!col->error.empty()) return make_error(ErrorCode::ParseError, std::format("localization/{}.vstrings: {}", locale, col->error));
    const fs::Path path = db_->assets_dir() / std::string(gameui::kLocalizationFolder) /
                          (std::string(locale) + std::string(gameui::kStringTableExtension));
    StringTableEdit::File f{path, read_file(path), {}};
    auto next = gameui::set_table_string(f.before.value_or(std::string()), key, text);
    if (!next) return std::move(next).error();
    if (f.before && *next == *f.before) return {}; // nothing changed: no undo step
    f.after = std::move(*next);
    return write_string_tables(StringTableEdit{{std::move(f)}});
}

Status Editor::set_string_note(std::string_view key, const std::optional<std::string>& note) {
    if (!db_ || !project_) return make_error(ErrorCode::InvalidArgument, "no project is open");
    if (!string_tables_loaded_) reload_string_tables();
    const std::string def = project_->settings().default_locale;
    const auto col = std::ranges::find(string_columns_, def, &StringTableColumn::locale);
    if (col == string_columns_.end()) return make_error(ErrorCode::NotFound, std::format("there is no '{}' string table", def));
    if (!col->error.empty()) return make_error(ErrorCode::ParseError, std::format("localization/{}.vstrings: {}", def, col->error));
    const fs::Path path = db_->assets_dir() / std::string(gameui::kLocalizationFolder) /
                          (def + std::string(gameui::kStringTableExtension));
    StringTableEdit::File f{path, read_file(path), {}};
    auto next = gameui::set_table_note(f.before.value_or(std::string()), key, note);
    if (!next) return std::move(next).error();
    if (f.before && *next == *f.before) return {};
    f.after = std::move(*next);
    return write_string_tables(StringTableEdit{{std::move(f)}});
}

std::vector<std::string> Editor::missing_plural_forms(std::string_view locale, std::string_view message) const {
    std::vector<std::string> out;
    const auto col = std::ranges::find(string_columns_, locale, &StringTableColumn::locale);
    if (col == string_columns_.end() || !col->error.empty() || !col->table.has_message(message)) return out;
    for (const gameui::PluralCategory c : gameui::plural_categories(locale)) {
        const std::string_view name = gameui::plural_category_name(c);
        if (!col->table.find(std::format("{}.{}", message, name))) out.emplace_back(name);
    }
    return out;
}

Status Editor::add_missing_plural_forms(std::string_view locale, std::string_view message) {
    if (!db_ || !project_) return make_error(ErrorCode::InvalidArgument, "no project is open");
    if (!string_tables_loaded_) reload_string_tables();
    const std::vector<std::string> forms = missing_plural_forms(locale, message);
    if (forms.empty()) return {};
    const auto col = std::ranges::find(string_columns_, locale, &StringTableColumn::locale);
    const std::string* other = col->table.find(std::format("{}.other", message));
    const std::string seed = other ? *other : std::string();
    std::vector<std::pair<std::string, std::optional<std::string>>> edits;
    for (const std::string& f : forms) edits.emplace_back(std::format("{}.{}", message, f), seed);
    const fs::Path path = db_->assets_dir() / std::string(gameui::kLocalizationFolder) /
                          (std::string(locale) + std::string(gameui::kStringTableExtension));
    StringTableEdit::File f{path, read_file(path), {}};
    auto next = gameui::set_table_strings(f.before.value_or(std::string()), edits);
    if (!next) return std::move(next).error();
    f.after = std::move(*next);
    return write_string_tables(StringTableEdit{{std::move(f)}});
}

Status Editor::add_string_key(std::string_view key, std::string_view text) {
    if (!project_) return make_error(ErrorCode::InvalidArgument, "no project is open");
    if (!string_tables_loaded_) reload_string_tables();
    if (std::ranges::binary_search(string_keys_, key))
        return make_error(ErrorCode::AlreadyExists, std::format("'{}' is already a key", key));
    const std::string def = project_->settings().default_locale;
    if (std::ranges::find(string_columns_, def, &StringTableColumn::locale) == string_columns_.end())
        GAMUT_TRY_STATUS(add_language(def, {}));
    return set_translation(def, key, std::string(text));
}

namespace {
// UiText and TextRender "key" fields equal to `from` in a scene or prefab document (ADR-1482).
// Entities are a flat list in these files, so the walk is shallow.
std::size_t rename_document_keys(json::Value& v, std::string_view from, std::string_view to) {
    std::size_t n = 0;
    if (v.is_object()) {
        for (auto& [name, child] : v.as_object()) {
            if ((name == "UiText" || name == "TextRender") && child.is_object()) {
                if (const json::Value& k = child["key"]; k.is_string() && k.as_string() == from) {
                    child.set("key", json::Value(to));
                    ++n;
                }
            }
            n += rename_document_keys(child, from, to);
        }
    } else if (v.is_array()) {
        for (json::Value& child : v.as_array()) n += rename_document_keys(child, from, to);
    }
    return n;
}

// The renamed text of one project file, or nullopt when it does not use `from`.
std::optional<std::string> renamed_references(const fs::Path& path, const std::string& text, std::string_view from, std::string_view to) {
    const std::string ext = path.extension().string();
    if (ext == ".luau") {
        std::size_t n = 0;
        std::string out = script::rename_localization_references(text, from, to, &n);
        return n ? std::optional<std::string>(std::move(out)) : std::nullopt;
    }
    if (text.find(from) == std::string::npos) return std::nullopt;
    if (ext == ".vdlg") { // screenplay #id= tags (ADR-1487)
        std::size_t n = 0;
        std::string out = gameplay::rename_dialogue_id(text, from, to, &n);
        return n ? std::optional<std::string>(std::move(out)) : std::nullopt;
    }
    auto doc = json::parse(text);
    if (!doc || rename_document_keys(*doc, from, to) == 0) return std::nullopt;
    std::string out = json::stringify(*doc, true);
    if (!text.empty() && text.back() == '\n') out += '\n';
    return out;
}

bool same_file(const fs::Path& a, const fs::Path& b) {
    std::error_code ec;
    return std::filesystem::equivalent(a, b, ec) && !ec;
}
} // namespace

std::size_t Editor::rename_string_key_in_open_scene(std::string_view from, std::string_view to) {
    using scene::Entity;
    scene::Scene& s = active_scene();
    std::vector<Entity> hits;
    s.world().each<gameui::UiTextComponent>([&](Entity e, const gameui::UiTextComponent& t) {
        if (t.key == from) hits.push_back(e);
    });
    s.world().each<gameplay::TextRenderComponent>([&](Entity e, const gameplay::TextRenderComponent& t) {
        if (t.key == from && std::ranges::find(hits, e) == hits.end()) hits.push_back(e);
    });
    if (hits.empty()) return 0;
    std::vector<Uuid> ids;
    for (const Entity e : hits) ids.push_back(s.uuid(e));
    auto before = capture(s, ids);
    for (const Entity e : hits) {
        if (auto* t = s.world().get<gameui::UiTextComponent>(e); t && t->key == from) t->key = std::string(to);
        if (auto* t = s.world().get<gameplay::TextRenderComponent>(e); t && t->key == from) t->key = std::string(to);
        mark_prefab_overrides(e, before);
    }
    record_edit(std::format("Rename string key {}", from), std::move(before));
    return hits.size();
}

Status Editor::rename_string_key(std::string_view from, std::string_view to) {
    if (!db_ || !project_) return make_error(ErrorCode::InvalidArgument, "no project is open");
    if (!string_tables_loaded_) reload_string_tables();
    StringTableEdit edit;
    for (const auto& c : string_columns_) {
        if (!c.error.empty()) {
            if (c.table.find(from)) continue;
            return make_error(ErrorCode::ParseError, std::format("localization/{}.vstrings: {}", c.locale, c.error));
        }
        const fs::Path path = db_->assets_dir() / std::string(gameui::kLocalizationFolder) /
                              (c.locale + std::string(gameui::kStringTableExtension));
        StringTableEdit::File f{path, read_file(path), {}};
        auto next = gameui::rename_table_key(f.before.value_or(std::string()), from, to);
        if (!next) return make_error(next.error().code, std::format("{}: {}", c.locale, next.error().message));
        if (f.before && *next == *f.before) continue;
        f.after = std::move(*next);
        edit.files.push_back(std::move(f));
    }
    if (edit.files.empty()) return make_error(ErrorCode::NotFound, std::format("no table has '{}'", from));
    // References (ADR-1482): scripts' literal loc.* keys and UiText / TextRender keys in scenes
    // and prefabs on disk are rewritten in the same undo step. The scene open in Studio is edited
    // in memory instead (its own undo step), so unsaved edits are neither lost nor overwritten.
    std::optional<fs::Path> open_file;
    if (!scene_path_.empty())
        if (auto p = project_->resolve(scene_path_)) open_file = *p;
    std::size_t files = 0;
    std::error_code ec;
    const fs::Path root = project_->root();
    for (auto it = std::filesystem::recursive_directory_iterator(root, ec); !ec && it != std::filesystem::recursive_directory_iterator();
         it.increment(ec)) {
        std::error_code fe;
        const std::string name = it->path().filename().string();
        if (it->is_directory(fe)) {
            if (name.starts_with('.') || (it.depth() == 0 && name == "build")) it.disable_recursion_pending();
            continue;
        }
        const std::string ext = it->path().extension().string();
        if (ext != ".luau" && ext != ".vscene" && ext != ".vdlg" && ext != scene::kPrefabExtension) continue;
        if (open_file && same_file(it->path(), *open_file)) continue;
        auto text = read_file(it->path());
        if (!text) continue;
        auto next = renamed_references(it->path(), *text, from, to);
        if (!next) continue;
        edit.files.push_back(StringTableEdit::File{it->path(), std::move(text), std::move(next)});
        ++files;
    }
    GAMUT_TRY_STATUS(write_string_tables(std::move(edit)));
    if (prefab_stage_ && prefab_stage_->scene) {
        // The scene behind prefab mode: its file was rewritten above, and its copy in memory
        // follows so that saving it later keeps the new key.
        auto& w = prefab_stage_->scene->world();
        w.each<gameui::UiTextComponent>([&](scene::Entity, gameui::UiTextComponent& t) {
            if (t.key == from) t.key = std::string(to);
        });
        w.each<gameplay::TextRenderComponent>([&](scene::Entity, gameplay::TextRenderComponent& t) {
            if (t.key == from) t.key = std::string(to);
        });
    }
    if (prefab_stage_)
        for (auto& l : prefab_stage_->parents) { // prefabs set aside behind the open one (ADR-1518)
            auto& w = l.scene->world();
            w.each<gameui::UiTextComponent>([&](scene::Entity, gameui::UiTextComponent& t) {
                if (t.key == from) t.key = std::string(to);
            });
            w.each<gameplay::TextRenderComponent>([&](scene::Entity, gameplay::TextRenderComponent& t) {
                if (t.key == from) t.key = std::string(to);
            });
        }
    const std::size_t in_scene = rename_string_key_in_open_scene(from, to);
    if (files || in_scene)
        notify(std::format("Renamed '{}' to '{}' in {} file{} and {} object{} of the open scene", from, to, files, files == 1 ? "" : "s", in_scene,
                           in_scene == 1 ? "" : "s"));
    return {};
}

Status Editor::remove_string_key(std::string_view key) {
    if (!db_ || !project_) return make_error(ErrorCode::InvalidArgument, "no project is open");
    if (!string_tables_loaded_) reload_string_tables();
    StringTableEdit edit;
    for (const auto& c : string_columns_) {
        if (!c.error.empty() || !c.table.find(key)) continue;
        const fs::Path path = db_->assets_dir() / std::string(gameui::kLocalizationFolder) /
                              (c.locale + std::string(gameui::kStringTableExtension));
        StringTableEdit::File f{path, read_file(path), {}};
        auto next = gameui::set_table_string(f.before.value_or(std::string()), key, std::nullopt);
        if (!next) return std::move(next).error();
        f.after = std::move(*next);
        edit.files.push_back(std::move(f));
    }
    if (edit.files.empty()) return make_error(ErrorCode::NotFound, std::format("no table has '{}'", key));
    return write_string_tables(std::move(edit));
}

Status Editor::add_language(std::string_view code, std::string_view name) {
    if (!db_ || !project_) return make_error(ErrorCode::InvalidArgument, "no project is open");
    if (!valid_locale_code(code) || code == gameui::kPseudoLocale)
        return make_error(ErrorCode::InvalidArgument, std::format("'{}' is not a locale code such as fr or pt-BR", code));
    const fs::Path path = db_->assets_dir() / std::string(gameui::kLocalizationFolder) /
                          (std::string(code) + std::string(gameui::kStringTableExtension));
    if (read_file(path)) return make_error(ErrorCode::AlreadyExists, std::format("localization/{}.vstrings already exists", code));
    return write_string_tables(StringTableEdit{{{path, std::nullopt, gameui::new_table_document(name)}}});
}

Result<fs::Path> Editor::export_string_sheet(const fs::Path& path) {
    if (!project_) return make_error(ErrorCode::InvalidArgument, "no project is open");
    reload_string_tables();
    std::vector<std::pair<std::string, const gameui::StringTable*>> cols;
    for (const auto& c : string_columns_) {
        if (!c.error.empty())
            return make_error(ErrorCode::ParseError, std::format("localization/{}.vstrings does not parse: {}", c.locale, c.error));
        cols.emplace_back(c.locale, &c.table);
    }
    const fs::Path out = path.empty() ? project_->root() / "localization.csv" : path;
    const gameui::StringsSheet sheet = gameui::sheet_from_tables(cols);
    GAMUT_TRY_STATUS(fs::write_text_atomic(out, gameui::write_strings_csv(sheet)));
    notify(std::format("String Tables: {} keys x {} languages exported to {}", sheet.keys.size(), sheet.locales.size(), out.string()));
    return out;
}

Result<fs::Path> Editor::export_string_translation(std::string_view locale, gameui::ExchangeFormat format, const fs::Path& path) {
    if (!project_) return make_error(ErrorCode::InvalidArgument, "no project is open");
    if (format == gameui::ExchangeFormat::Csv) return export_string_sheet(path);
    reload_string_tables();
    const std::string& def = project_->settings().default_locale;
    if (locale == def) return make_error(ErrorCode::InvalidArgument, std::format("'{}' is the source language", locale));
    std::vector<std::pair<std::string, const gameui::StringTable*>> cols;
    bool found = false;
    for (const auto& c : string_columns_) {
        if (c.locale != def && c.locale != locale) continue;
        if (!c.error.empty())
            return make_error(ErrorCode::ParseError, std::format("localization/{}.vstrings does not parse: {}", c.locale, c.error));
        found = found || c.locale == locale;
        cols.emplace_back(c.locale, &c.table);
    }
    if (!found) return make_error(ErrorCode::NotFound, std::format("the project has no '{}' table", locale));
    const bool po = format == gameui::ExchangeFormat::Po;
    const fs::Path out = path.empty() ? project_->root() / std::format("localization-{}.{}", locale, po ? "po" : "xlf") : path;
    const gameui::StringsSheet sheet = gameui::sheet_from_tables(cols);
    GAMUT_TRY_STATUS(fs::write_text_atomic(out, po ? gameui::write_strings_po(sheet, def, locale) : gameui::write_strings_xliff(sheet, def, locale)));
    notify(std::format("String Tables: {} keys ({} -> {}) exported to {}", sheet.keys.size(), def, locale, out.string()));
    return out;
}

Result<gameui::SheetImport> Editor::import_string_sheet(const fs::Path& path) {
    if (!db_ || !project_) return make_error(ErrorCode::InvalidArgument, "no project is open");
    auto text = fs::read_text(path, kMaxTableBytes);
    if (!text) return std::move(text).error();
    // .po / .xlf / .xliff hold one language (ADR-1002); anything else is read as a CSV sheet.
    auto sheet = gameui::parse_strings_exchange(gameui::exchange_format_for(path.filename().string()).value_or(gameui::ExchangeFormat::Csv),
                                                *text);
    if (!sheet) return make_error(sheet.error().code, path.filename().string() + ": " + sheet.error().message);
    gameui::SheetImport total;
    StringTableEdit edit;
    for (const std::string& code : sheet->locales) {
        if (code == gameui::kPseudoLocale) continue; // generated, never a file
        const fs::Path file = db_->assets_dir() / std::string(gameui::kLocalizationFolder) /
                              (code + std::string(gameui::kStringTableExtension));
        StringTableEdit::File f{file, read_file(file), {}};
        gameui::SheetImport rep;
        auto next = gameui::apply_strings_sheet(f.before.value_or(std::string()), *sheet, code, rep);
        if (!next) return make_error(next.error().code, std::format("localization/{}.vstrings: {}", code, next.error().message));
        total.added += rep.added;
        total.changed += rep.changed;
        total.unchanged += rep.unchanged;
        if (rep.added + rep.changed == 0) continue;
        f.after = std::move(*next);
        edit.files.push_back(std::move(f));
    }
    if (!edit.files.empty()) GAMUT_TRY_STATUS(write_string_tables(std::move(edit)));
    notify(std::format("String Tables: imported {} - {} added, {} changed, {} unchanged", path.filename().string(), total.added,
                       total.changed, total.unchanged));
    return total;
}

Result<Editor::DialogueStringsReport> Editor::update_dialogue_strings() {
    if (!db_ || !project_) return make_error(ErrorCode::InvalidArgument, "no project is open");
    const fs::Path assets = db_->assets_dir();
    std::vector<fs::Path> files;
    std::error_code ec;
    for (auto it = std::filesystem::recursive_directory_iterator(assets, ec); !ec && it != std::filesystem::recursive_directory_iterator();
         it.increment(ec))
        if (it->is_regular_file(ec) && it->path().extension() == ".vdlg") files.push_back(it->path());
    std::sort(files.begin(), files.end());
    DialogueStringsReport report;
    report.files = files.size();
    StringTableEdit edit;
    std::vector<gameplay::DialogueString> strings;
    for (const fs::Path& f : files) {
        const std::string rel = std::filesystem::relative(f, assets, ec).generic_string();
        auto text = fs::read_text(f, kMaxTableBytes);
        if (!text) return make_error(text.error().code, rel + ": " + text.error().message);
        auto assigned = gameplay::assign_dialogue_ids(*text, gameplay::dialogue_id_prefix(f.stem().string()));
        if (!assigned) return make_error(assigned.error().code, rel + ": " + assigned.error().message);
        if (!assigned->added.empty()) {
            report.ids_assigned += assigned->added.size();
            edit.files.push_back({f, *text, assigned->text});
            *text = std::move(assigned->text);
        }
        auto d = gameplay::parse_dialogue(*text);
        if (!d) return make_error(d.error().code, rel + ": " + d.error().message);
        for (gameplay::DialogueString& ds : gameplay::dialogue_strings(*d)) strings.push_back(std::move(ds));
    }
    const std::string def = project_->settings().default_locale.empty() ? std::string("en") : project_->settings().default_locale;
    const fs::Path table = assets / std::string(gameui::kLocalizationFolder) / (def + std::string(gameui::kStringTableExtension));
    StringTableEdit::File tf{table, read_file(table), {}};
    auto update = gameplay::add_dialogue_strings(tf.before.value_or(std::string()), strings);
    if (!update) return make_error(update.error().code, std::format("localization/{}.vstrings: {}", def, update.error().message));
    if (!update->conflicts.empty())
        return make_error(ErrorCode::AlreadyExists, std::format("'{}' would nest under or over a string already in localization/{}.vstrings",
                                                                update->conflicts.front(), def));
    report.strings_added = update->added.size();
    if (!update->added.empty()) {
        tf.after = std::move(update->text);
        edit.files.push_back(std::move(tf));
    }
    if (!edit.files.empty()) GAMUT_TRY_STATUS(write_string_tables(std::move(edit)));
    notify(std::format("String Tables: {} dialogue file(s), {} new id(s), {} string(s) added to {}", report.files, report.ids_assigned,
                       report.strings_added, def));
    return report;
}

bool Editor::apply_string_edit(const StringTableEdit& edit, bool undo) {
    // Refuse when a file no longer holds what this step left there (edited outside the window,
    // or a version-control pull): undoing would overwrite that change.
    for (const auto& f : edit.files)
        if (read_file(f.path) != (undo ? f.after : f.before)) {
            string_undo_.clear();
            string_redo_.clear();
            notify("String Tables: a table changed outside the window, so its undo history was cleared", true);
            reload_string_tables();
            return false;
        }
    for (const auto& f : edit.files) {
        const auto& target = undo ? f.before : f.after;
        if (target) {
            if (auto st = fs::write_text_atomic(f.path, *target); !st) {
                notify("String Tables: " + st.error().message, true);
                return false;
            }
        } else {
            std::error_code ec;
            std::filesystem::remove(f.path, ec);
            std::filesystem::remove(fs::Path(f.path.string() + ".meta"), ec);
        }
    }
    reload_string_tables();
    return true;
}

bool Editor::string_tables_undo() {
    if (string_undo_.empty()) return false;
    StringTableEdit e = std::move(string_undo_.back());
    string_undo_.pop_back();
    if (!apply_string_edit(e, true)) return false;
    string_redo_.push_back(std::move(e));
    return true;
}

bool Editor::string_tables_redo() {
    if (string_redo_.empty()) return false;
    StringTableEdit e = std::move(string_redo_.back());
    string_redo_.pop_back();
    if (!apply_string_edit(e, false)) return false;
    string_undo_.push_back(std::move(e));
    return true;
}

void Editor::draw_string_tables() {
    string_tables_focused_ = false;
    if (!show_string_tables_) {
        string_tables_loaded_ = false; // re-read when opened again
        return;
    }
    ImGui::SetNextWindowSize(ImVec2(760, 420), ImGuiCond_FirstUseEver);
    if (!ImGui::Begin(panel_title(Panel::StringTables), &show_string_tables_)) {
        ImGui::End();
        return;
    }
    if (!project_ || !db_) {
        ImGui::TextDisabled("Open a project to edit its texts.");
        ImGui::End();
        return;
    }
    if (!string_tables_loaded_) reload_string_tables();
    const auto report = [this](const Status& st) {
        if (!st.ok()) notify("String Tables: " + st.error().message, true);
    };

    // Window-local undo while it has focus (scene shortcuts skip Ctrl+Z / Ctrl+Y then).
    string_tables_focused_ = ImGui::IsWindowFocused(ImGuiFocusedFlags_RootAndChildWindows);
    if (string_tables_focused_ && !ImGui::GetIO().WantTextInput) {
        if (ImGui::IsKeyChordPressed(ImGuiMod_Ctrl | ImGuiKey_Z)) (void)string_tables_undo();
        if (ImGui::IsKeyChordPressed(ImGuiMod_Ctrl | ImGuiKey_Y)) (void)string_tables_redo();
    }

    // Toolbar.
    kit::search_input("##strfilter", "Filter keys and text", string_filter_, ImGui::GetFontSize() * 14.0f);
    ImGui::SameLine();
    ImGui::Checkbox("Missing only", &string_missing_only_);
    kit::tooltip("Show only keys that at least one language has not translated");
    ImGui::SameLine();
    if (kit::icon_button("##strundo", kit::Icon::Undo, "Undo the last text edit (Ctrl+Z)", false, string_tables_can_undo())) (void)string_tables_undo();
    ImGui::SameLine();
    if (kit::icon_button("##strredo", kit::Icon::Redo, "Redo (Ctrl+Y)", false, string_tables_can_redo())) (void)string_tables_redo();
    ImGui::SameLine();
    if (ImGui::Button("Add Key...")) ImGui::OpenPopup("##addkey");
    ImGui::SameLine();
    if (ImGui::Button("Add Language...")) ImGui::OpenPopup("##addlang");
    ImGui::SameLine();
    if (ImGui::Button("Refresh")) reload_string_tables();
    kit::tooltip("Read the tables from disk again");
    ImGui::SameLine();
    if (ImGui::Button("Export CSV")) {
        if (auto r = export_string_sheet(); !r) notify("String Tables: " + r.error().message, true);
    }
    kit::tooltip("Write every key and language to <project>/localization.csv for translators (Excel, LibreOffice, Google Sheets)");
    ImGui::SameLine();
    if (ImGui::Button("Export for Tool...")) ImGui::OpenPopup("##exportlang");
    kit::tooltip("Write one language as gettext PO (Poedit, Weblate) or XLIFF (Crowdin, memoQ, Trados) next to the project");
    if (ImGui::BeginPopup("##exportlang")) {
        bool any = false;
        for (const auto& c : string_columns_) {
            if (c.locale == project_->settings().default_locale || c.locale == gameui::kPseudoLocale) continue;
            any = true;
            for (const auto fmt : {gameui::ExchangeFormat::Po, gameui::ExchangeFormat::Xliff})
                if (ImGui::MenuItem(std::format("{} as {}", c.locale, fmt == gameui::ExchangeFormat::Po ? "PO" : "XLIFF").c_str()))
                    if (auto r = export_string_translation(c.locale, fmt); !r) notify("String Tables: " + r.error().message, true);
        }
        if (!any) ImGui::TextDisabled("Add a language first");
        ImGui::EndPopup();
    }
    ImGui::SameLine();
    if (ImGui::Button("Import...")) {
        pick_files([this](std::vector<std::string> files) {
            for (const std::string& f : files)
                if (auto r = import_string_sheet(f); !r) notify("String Tables: " + r.error().message, true);
        });
    }
    kit::tooltip("Read a translated CSV sheet, PO or XLIFF file back: fills and changes strings (empty cells and untranslated entries keep what is there) as one undo step");
    ImGui::SameLine();
    if (ImGui::Button("Dialogue Strings")) {
        if (auto r = update_dialogue_strings(); !r) notify("String Tables: " + r.error().message, true);
    }
    kit::tooltip("Give every dialogue line and choice without an #id one (named by file, section and count) and add the dialogue's "
                 "texts missing from the default language, as one undo step (gamut strings --assign-ids --write)");

    if (ImGui::BeginPopup("##addkey")) {
        ImGui::TextUnformatted("New key, e.g. menu.start or hud.score");
        if (ImGui::IsWindowAppearing()) ImGui::SetKeyboardFocusHere();
        ImGui::InputText("Key", &string_new_key_);
        ImGui::InputText(std::format("Text ({})", project_->settings().default_locale).c_str(), &string_new_text_);
        if (ImGui::Button("Add") && !string_new_key_.empty()) {
            if (auto st = add_string_key(string_new_key_, string_new_text_); st.ok()) {
                string_filter_ = string_new_key_;
                string_new_key_.clear();
                string_new_text_.clear();
                ImGui::CloseCurrentPopup();
            } else {
                report(st);
            }
        }
        ImGui::EndPopup();
    }
    if (ImGui::BeginPopup("##addlang")) {
        ImGui::TextUnformatted("Locale code (fr, de, pt-BR, bn, ar, ja ...)");
        if (ImGui::IsWindowAppearing()) ImGui::SetKeyboardFocusHere();
        ImGui::InputText("Code", &string_new_code_);
        ImGui::InputText("Name", &string_new_name_);
        kit::tooltip("Shown to players in a language menu, e.g. Français");
        if (ImGui::Button("Create") && !string_new_code_.empty()) {
            if (auto st = add_language(string_new_code_, string_new_name_); st.ok()) {
                string_new_code_.clear();
                string_new_name_.clear();
                ImGui::CloseCurrentPopup();
            } else {
                report(st);
            }
        }
        ImGui::EndPopup();
    }

    if (string_columns_.empty()) {
        if (kit::empty_state(kit::Icon::Font, "No string tables yet",
                             "Translations live in assets/localization/<language>.vstrings. Create the first language to start.",
                             "Create Default Language"))
            report(add_language(project_->settings().default_locale, {}));
        ImGui::End();
        return;
    }

    // Summary line.
    {
        std::string summary = std::format("{} keys", string_keys_.size());
        for (const auto& c : string_columns_) {
            if (!c.error.empty()) summary += std::format("  |  {}: does not parse", c.locale);
            else if (c.missing) summary += std::format("  |  {}: {} missing", c.locale, c.missing);
        }
        ImGui::TextDisabled("%s", summary.c_str());
    }

    // Rows that pass the filter.
    std::string needle = string_filter_;
    std::ranges::transform(needle, needle.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    const auto contains = [&](std::string_view hay) {
        if (needle.empty()) return true;
        std::string low(hay);
        std::ranges::transform(low, low.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        return low.find(needle) != std::string::npos;
    };
    std::vector<const std::string*> rows;
    rows.reserve(string_keys_.size());
    for (const auto& k : string_keys_) {
        bool missing = false, match = contains(k);
        for (const auto& c : string_columns_) {
            const std::string* v = c.error.empty() ? c.table.find(k) : nullptr;
            if (!v && c.error.empty()) missing = true;
            if (v && !match) match = contains(*v);
        }
        if (match && (!string_missing_only_ || missing)) rows.push_back(&k);
    }

    const int cols = static_cast<int>(string_columns_.size()) + 2;
    const ImGuiTableFlags flags = ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg | ImGuiTableFlags_Resizable |
                                  ImGuiTableFlags_ScrollX | ImGuiTableFlags_ScrollY | ImGuiTableFlags_SizingFixedFit;
    std::optional<std::string> delete_key;
    if (ImGui::BeginTable("##strings", cols, flags)) {
        ImGui::TableSetupScrollFreeze(1, 1);
        ImGui::TableSetupColumn("Key", ImGuiTableColumnFlags_WidthFixed, ImGui::GetFontSize() * 12.0f);
        for (const auto& c : string_columns_) {
            std::string head = c.locale;
            if (!c.name.empty()) head += " (" + c.name + ")";
            if (c.locale == project_->settings().default_locale) head += " - default";
            ImGui::TableSetupColumn(head.c_str(), ImGuiTableColumnFlags_WidthFixed, ImGui::GetFontSize() * 16.0f);
        }
        ImGui::TableSetupColumn("##actions", ImGuiTableColumnFlags_WidthFixed, ImGui::GetFrameHeight());
        ImGui::TableHeadersRow();

        ImGuiListClipper clip;
        clip.Begin(static_cast<int>(rows.size()));
        while (clip.Step()) {
            for (int r = clip.DisplayStart; r < clip.DisplayEnd; ++r) {
                const std::string& key = *rows[static_cast<std::size_t>(r)];
                ImGui::TableNextRow();
                ImGui::PushID(key.c_str());
                ImGui::TableNextColumn();
                std::optional<std::string> note;
                for (const auto& c : string_columns_)
                    if (c.error.empty())
                        if (auto n = c.table.note(key)) {
                            note = std::string(*n);
                            break;
                        }
                if (note) ImGui::PushStyleColor(ImGuiCol_Text, tk::kAccent);
                ImGui::Selectable(std::format("{}##key", key).c_str(), false);
                if (note) ImGui::PopStyleColor();
                if (ImGui::IsItemHovered())
                    ImGui::SetTooltip("%s", note ? std::format("{}\n\nNote for translators: {}", key, *note).c_str() : key.c_str());
                if (ImGui::BeginPopupContextItem("##keymenu")) {
                    if (ImGui::MenuItem(note ? "Edit Note..." : "Add Note...")) {
                        string_note_key_ = key;
                        string_note_buf_ = note.value_or(std::string());
                    }
                    if (note && ImGui::MenuItem("Remove Note")) report(set_string_note(key, std::nullopt));
                    ImGui::Separator();
                    if (ImGui::MenuItem("Rename Key...")) {
                        string_rename_key_ = key;
                        string_rename_from_ = string_rename_buf_ = key;
                    }
                    // A plural form row ("coins.one") can also rename its whole message.
                    if (const std::size_t dot = key.rfind('.');
                        dot != std::string::npos && dot > 0 && gameui::parse_plural_category(std::string_view(key).substr(dot + 1))) {
                        const std::string message = key.substr(0, dot);
                        if (ImGui::MenuItem(std::format("Rename Plural Message '{}'...", message).c_str())) {
                            string_rename_key_ = key;
                            string_rename_from_ = string_rename_buf_ = message;
                        }
                    }
                    ImGui::EndPopup();
                }
                if (string_note_key_ == key) {
                    ImGui::OpenPopup("##noteedit");
                    string_note_key_ += '\x01'; // opened; keep the popup's own state from here
                }
                if (string_rename_key_ == key) {
                    ImGui::OpenPopup("##rename");
                    string_rename_key_ += '\x01';
                }
                if (ImGui::BeginPopup("##rename")) {
                    ImGui::Text("Rename '%s' (plural forms and the note move with it)", string_rename_from_.c_str());
                    if (ImGui::IsWindowAppearing()) ImGui::SetKeyboardFocusHere();
                    const bool enter = ImGui::InputText("##newkey", &string_rename_buf_, ImGuiInputTextFlags_EnterReturnsTrue);
                    kit::tooltip("Scenes and scripts that use the old key are not changed; gamut check lists them");
                    if (ImGui::Button("Rename") || enter) {
                        if (string_rename_buf_ != string_rename_from_) report(rename_string_key(string_rename_from_, string_rename_buf_));
                        ImGui::CloseCurrentPopup();
                    }
                    ImGui::SameLine();
                    if (ImGui::Button("Cancel")) ImGui::CloseCurrentPopup();
                    ImGui::EndPopup();
                }
                if (ImGui::BeginPopup("##noteedit")) {
                    ImGui::TextUnformatted("Note for translators (exported to CSV, PO and XLIFF)");
                    ImGui::InputTextMultiline("##note", &string_note_buf_, ImVec2(ImGui::GetFontSize() * 24.0f, ImGui::GetFontSize() * 5.0f));
                    if (ImGui::Button("Save")) {
                        report(set_string_note(key, string_note_buf_));
                        ImGui::CloseCurrentPopup();
                    }
                    ImGui::SameLine();
                    if (ImGui::Button("Cancel")) ImGui::CloseCurrentPopup();
                    ImGui::EndPopup();
                }
                for (const auto& c : string_columns_) {
                    ImGui::TableNextColumn();
                    ImGui::PushID(c.locale.c_str());
                    if (!c.error.empty()) {
                        ImGui::TextDisabled("-");
                        ImGui::PopID();
                        continue;
                    }
                    const std::string* v = c.table.find(key);
                    const bool editing = string_edit_key_ == key && string_edit_locale_ == c.locale;
                    if (editing) {
                        ImGui::SetNextItemWidth(-1);
                        if (string_edit_focus_) {
                            ImGui::SetKeyboardFocusHere();
                            string_edit_focus_ = false;
                        }
                        const bool enter = ImGui::InputText("##cell", &string_edit_buf_, ImGuiInputTextFlags_EnterReturnsTrue);
                        if (enter || ImGui::IsItemDeactivatedAfterEdit()) {
                            if (!v || *v != string_edit_buf_) report(set_translation(c.locale, key, string_edit_buf_));
                            string_edit_key_.clear();
                        } else if (ImGui::IsKeyPressed(ImGuiKey_Escape) || (!ImGui::IsItemActive() && !string_edit_focus_ &&
                                                                             ImGui::IsMouseClicked(ImGuiMouseButton_Left) &&
                                                                             !ImGui::IsItemHovered())) {
                            string_edit_key_.clear();
                        }
                    } else {
                        if (!v) ImGui::PushStyleColor(ImGuiCol_Text, tk::kWarning);
                        const std::string shown = v ? (v->empty() ? std::string("(empty)") : *v) : std::string("missing - click to translate");
                        if (ImGui::Selectable(std::format("{}##cell", shown).c_str(), false)) {
                            string_edit_key_ = key;
                            string_edit_locale_ = c.locale;
                            string_edit_buf_ = v ? *v : std::string();
                            string_edit_focus_ = true;
                        }
                        if (!v) ImGui::PopStyleColor();
                        if (v && ImGui::IsItemHovered() && v->size() > 24) ImGui::SetTooltip("%s", v->c_str());
                        if (v && ImGui::BeginPopupContextItem("##cellmenu")) {
                            if (ImGui::MenuItem("Clear Translation")) report(set_translation(c.locale, key, std::nullopt));
                            ImGui::EndPopup();
                        }
                        // ADR-1550: the "other" row of a plural message lists the forms this
                        // language needs but the table lacks; clicking adds them, seeded with "other".
                        if (v && key.ends_with(".other") && key.size() > 6) {
                            const std::string message = key.substr(0, key.size() - 6);
                            if (const auto forms = missing_plural_forms(c.locale, message); !forms.empty()) {
                                std::string label = "+ ";
                                for (const auto& form : forms) label += (label.size() > 2 ? ", " : "") + form;
                                ImGui::PushStyleColor(ImGuiCol_Text, tk::kWarning);
                                if (ImGui::SmallButton(std::format("{}##plural", label).c_str()))
                                    report(add_missing_plural_forms(c.locale, message));
                                ImGui::PopStyleColor();
                                kit::tooltip(std::format("{} uses these plural forms too; add them as copies of 'other' to translate", c.locale).c_str());
                            }
                        }
                    }
                    ImGui::PopID();
                }
                ImGui::TableNextColumn();
                if (kit::icon_button("##del", kit::Icon::Close, "Delete this key from every language")) delete_key = key;
                ImGui::PopID();
            }
        }
        ImGui::EndTable();
    }
    if (delete_key) report(remove_string_key(*delete_key));
    ImGui::End();
}

} // namespace gamut::editor
