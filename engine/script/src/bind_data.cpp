// SPDX-License-Identifier: Apache-2.0
// data.* (ADR-1153): rows of the project's data tables (`.vtable`, CSV with typed columns) by
// key. Tables are read on first use and again when their file changes.
#include "script_internal.hpp"

namespace gamut::script::detail {
namespace {

constexpr std::size_t kMaxTableBytes = 16u << 20;

// "data/items" and "data/items.vtable" name the same table.
std::string table_path(std::string_view path) {
    std::string p(path);
    if (!p.ends_with(gameplay::kDataTableExtension)) p += gameplay::kDataTableExtension;
    return p;
}

using DataTableEntry = ScriptHost::Impl::DataTableEntry;

// Drops the cached Luau rows of a table that is read again or forgotten.
void release_rows(lua_State* L, DataTableEntry& entry) {
    for (const int ref : entry.row_refs)
        if (ref != LUA_NOREF) lua_unref(L, ref);
    entry.row_refs.clear();
}

// The table at argument 1; raises a Luau error naming the file when it is missing or invalid.
DataTableEntry& table_arg(lua_State* L) {
    auto& h = host_of(L);
    const std::string path = table_path(luaL_checkstring(L, 1));
    std::string error;
    // Already looked at this frame (ADR-1203): no path resolution or file time check.
    if (auto it = h.data_tables.find(path); it != h.data_tables.end() && it->second.table && it->second.checked == h.asset_epoch)
        return it->second;
    {
        auto file = fs::resolve_under(h.options.assets_root, path);
        if (!file) {
            error = std::format("data: '{}': {}", path, file.error().message);
        } else {
            std::error_code ec;
            const auto mtime = sfs::last_write_time(*file, ec);
            auto& entry = h.data_tables[path];
            if (!entry.table || ec || mtime != entry.mtime) {
                auto text = fs::read_text(*file, kMaxTableBytes);
                auto parsed = text ? gameplay::parse_data_table(*text, path) : Result<gameplay::DataTable>(std::move(text).error());
                release_rows(L, entry);
                if (parsed) {
                    entry.table = std::make_shared<const gameplay::DataTable>(std::move(*parsed));
                    entry.mtime = mtime;
                } else {
                    error = parsed.error().message.starts_with(path) ? "data: " + parsed.error().message
                                                                     : std::format("data: '{}': {}", path, parsed.error().message);
                    h.data_tables.erase(path);
                }
            }
            if (error.empty()) {
                auto& kept = h.data_tables[path];
                kept.checked = h.asset_epoch;
                return kept;
            }
        }
    }
    // luaL_error is declared noreturn (l_noret) for every compiler, so nothing may follow it:
    // MSVC rejects a fallback return as unreachable code (C4702).
    luaL_error(L, "%s", error.c_str());
}

void push_row(lua_State* L, const gameplay::DataTable& t, std::size_t row) {
    lua_createtable(L, 0, static_cast<int>(t.columns.size()));
    for (std::size_t c = 0; c < t.columns.size(); ++c) {
        const gameplay::DataValue v = t.value(row, c);
        if (const auto* s = std::get_if<std::string>(&v)) {
            // No asset or no base row (ADR-1449): nil.
            if ((t.columns[c].type == gameplay::DataType::Asset || t.columns[c].type == gameplay::DataType::Base) && s->empty()) continue;
            lua_pushlstring(L, s->data(), s->size());
        } else if (const auto* i = std::get_if<std::int64_t>(&v)) {
            lua_pushnumber(L, static_cast<double>(*i));
        } else if (const auto* d = std::get_if<double>(&v)) {
            lua_pushnumber(L, *d);
        } else if (const auto* vec = std::get_if<gameplay::DataVector>(&v)) { // vec2, vec3, color (ADR-1358)
            lua_pushvector(L, static_cast<float>((*vec)[0]), static_cast<float>((*vec)[1]), static_cast<float>((*vec)[2]));
        } else if (const auto* rgba = std::get_if<gameplay::DataRgba>(&v)) { // rgba (ADR-1441): {color = vector, alpha = number}
            lua_createtable(L, 0, 2);
            lua_pushvector(L, static_cast<float>((*rgba)[0]), static_cast<float>((*rgba)[1]), static_cast<float>((*rgba)[2]));
            lua_setfield(L, -2, "color");
            lua_pushnumber(L, (*rgba)[3]);
            lua_setfield(L, -2, "alpha");
        } else if (const auto* vecs = std::get_if<std::vector<gameplay::DataVector>>(&v)) { // vec2_list, vec3_list (ADR-1445)
            lua_createtable(L, static_cast<int>(vecs->size()), 0);
            for (std::size_t k = 0; k < vecs->size(); ++k) {
                const auto& e = (*vecs)[k];
                lua_pushvector(L, static_cast<float>(e[0]), static_cast<float>(e[1]), static_cast<float>(e[2]));
                lua_rawseti(L, -2, static_cast<int>(k + 1));
            }
        } else if (const auto* rgbas = std::get_if<std::vector<gameplay::DataRgba>>(&v)) { // rgba_list (ADR-1576)
            lua_createtable(L, static_cast<int>(rgbas->size()), 0);
            for (std::size_t k = 0; k < rgbas->size(); ++k) {
                const auto& e = (*rgbas)[k];
                lua_createtable(L, 0, 2);
                lua_pushvector(L, static_cast<float>(e[0]), static_cast<float>(e[1]), static_cast<float>(e[2]));
                lua_setfield(L, -2, "color");
                lua_pushnumber(L, e[3]);
                lua_setfield(L, -2, "alpha");
                lua_rawseti(L, -2, static_cast<int>(k + 1));
            }
        } else if (const auto* list = std::get_if<std::vector<std::string>>(&v)) {
            lua_createtable(L, static_cast<int>(list->size()), 0);
            for (std::size_t k = 0; k < list->size(); ++k) {
                lua_pushlstring(L, (*list)[k].data(), (*list)[k].size());
                lua_rawseti(L, -2, static_cast<int>(k + 1));
            }
        } else if (const auto* nums = std::get_if<std::vector<double>>(&v)) { // numbers (ADR-1372)
            lua_createtable(L, static_cast<int>(nums->size()), 0);
            for (std::size_t k = 0; k < nums->size(); ++k) {
                lua_pushnumber(L, (*nums)[k]);
                lua_rawseti(L, -2, static_cast<int>(k + 1));
            }
        } else {
            lua_pushboolean(L, std::get<bool>(v));
        }
        lua_setfield(L, -2, t.columns[c].name.c_str());
    }
}

// Pushes the shared, read-only row (ADR-1604): built on first read and kept in the registry.
// The row and every list and rgba table inside it are frozen (table.freeze), so data.peek can
// hand out the same table every time and a write raises an error instead of changing it.
void push_shared_row(lua_State* L, DataTableEntry& entry, std::size_t row) {
    const gameplay::DataTable& t = *entry.table;
    if (entry.row_refs.size() != t.rows.size()) entry.row_refs.assign(t.rows.size(), LUA_NOREF);
    int& ref = entry.row_refs[row];
    if (ref == LUA_NOREF) {
        push_row(L, t, row);
        for (const auto& col : t.columns) {
            lua_rawgetfield(L, -1, col.name.c_str());
            if (lua_istable(L, -1)) {
                if (col.type == gameplay::DataType::RgbaList) {
                    const int n = lua_objlen(L, -1);
                    for (int k = 1; k <= n; ++k) {
                        lua_rawgeti(L, -1, k);
                        lua_setreadonly(L, -1, 1);
                        lua_pop(L, 1);
                    }
                }
                lua_setreadonly(L, -1, 1);
            }
            lua_pop(L, 1);
        }
        lua_setreadonly(L, -1, 1);
        ref = lua_ref(L, -1);
        lua_pop(L, 1);
    }
    lua_getref(L, ref);
}

// Pushes a fresh copy of a row (ADR-1460). Clones the shared row, and the list and rgba tables
// inside it too (clones are writable), so a script that changes the row it got changes nobody
// else's copy.
void push_cached_row(lua_State* L, DataTableEntry& entry, std::size_t row) {
    const gameplay::DataTable& t = *entry.table;
    push_shared_row(L, entry, row);
    lua_clonetable(L, -1);
    lua_remove(L, -2);
    for (const auto& col : t.columns) {
        lua_rawgetfield(L, -1, col.name.c_str());
        if (lua_istable(L, -1)) {
            lua_clonetable(L, -1);
            lua_remove(L, -2);
            if (col.type == gameplay::DataType::RgbaList) { // its {color, alpha} entries are tables too
                const int n = lua_objlen(L, -1);
                for (int k = 1; k <= n; ++k) {
                    lua_rawgeti(L, -1, k);
                    lua_clonetable(L, -1);
                    lua_remove(L, -2);
                    lua_rawseti(L, -2, k);
                }
            }
            lua_setfield(L, -2, col.name.c_str());
        } else {
            lua_pop(L, 1);
        }
    }
}

} // namespace

// data.get(path, key) -> row | nil: the row as a table of column = value.
int data_get(lua_State* L) {
    DataTableEntry& entry = table_arg(L);
    const std::size_t r = entry.table->row(luaL_checkstring(L, 2));
    if (r == gameplay::DataTable::npos) {
        lua_pushnil(L);
        return 1;
    }
    push_cached_row(L, entry, r);
    return 1;
}

// data.peek(path, key) -> row | nil (ADR-1604): the shared, read-only row; no copy, so
// rawequal(data.peek(p, k), data.peek(p, k)) holds until the file changes. Writes raise errors.
int data_peek(lua_State* L) {
    DataTableEntry& entry = table_arg(L);
    const std::size_t r = entry.table->row(luaL_checkstring(L, 2));
    if (r == gameplay::DataTable::npos) {
        lua_pushnil(L);
        return 1;
    }
    push_shared_row(L, entry, r);
    return 1;
}

// data.value(path, key, column) -> value | nil (ADR-1604): one cell, as data.get would give it,
// without building a row copy; list and rgba cells are the shared read-only tables. nil for an
// unknown key or an empty asset/base cell; an unknown column is an error.
int data_value(lua_State* L) {
    DataTableEntry& entry = table_arg(L);
    const gameplay::DataTable& t = *entry.table;
    const char* column = luaL_checkstring(L, 3);
    bool known = false;
    for (const auto& col : t.columns) known = known || col.name == column;
    if (!known) luaL_error(L, "data: '%s' has no column '%s'", luaL_checkstring(L, 1), column);
    const std::size_t r = t.row(luaL_checkstring(L, 2));
    if (r == gameplay::DataTable::npos) {
        lua_pushnil(L);
        return 1;
    }
    push_shared_row(L, entry, r);
    lua_rawgetfield(L, -1, column);
    lua_remove(L, -2);
    return 1;
}

// data.rows(path) -> {row}: every row, in file order.
int data_rows(lua_State* L) {
    DataTableEntry& entry = table_arg(L);
    const gameplay::DataTable& t = *entry.table;
    lua_createtable(L, static_cast<int>(t.rows.size()), 0);
    for (std::size_t r = 0; r < t.rows.size(); ++r) {
        push_cached_row(L, entry, r);
        lua_rawseti(L, -2, static_cast<int>(r + 1));
    }
    return 1;
}

// data.keys(path) -> {string}: the row keys, in file order.
int data_keys(lua_State* L) {
    const gameplay::DataTable& t = *table_arg(L).table;
    lua_createtable(L, static_cast<int>(t.rows.size()), 0);
    for (std::size_t r = 0; r < t.rows.size(); ++r) {
        lua_pushlstring(L, t.rows[r].key().data(), t.rows[r].key().size());
        lua_rawseti(L, -2, static_cast<int>(r + 1));
    }
    return 1;
}

// data.columns(path) -> {{name, type}}: the columns, key column first.
int data_columns(lua_State* L) {
    const gameplay::DataTable& t = *table_arg(L).table;
    lua_createtable(L, static_cast<int>(t.columns.size()), 0);
    for (std::size_t c = 0; c < t.columns.size(); ++c) {
        lua_createtable(L, 0, 2);
        lua_pushstring(L, t.columns[c].name.c_str());
        lua_setfield(L, -2, "name");
        lua_pushstring(L, gameplay::to_string(t.columns[c].type));
        lua_setfield(L, -2, "type");
        lua_rawseti(L, -2, static_cast<int>(c + 1));
    }
    return 1;
}

} // namespace gamut::script::detail
