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

// The table at argument 1; raises a Luau error naming the file when it is missing or invalid.
const gameplay::DataTable& table_arg(lua_State* L) {
    auto& h = host_of(L);
    const std::string path = table_path(luaL_checkstring(L, 1));
    std::string error;
    // Already looked at this frame (ADR-1203): no path resolution or file time check.
    if (auto it = h.data_tables.find(path); it != h.data_tables.end() && it->second.table && it->second.checked == h.asset_epoch)
        return *it->second.table;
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
                return *kept.table;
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

} // namespace

// data.get(path, key) -> row | nil: the row as a table of column = value.
int data_get(lua_State* L) {
    const gameplay::DataTable& t = table_arg(L);
    const std::size_t r = t.row(luaL_checkstring(L, 2));
    if (r == gameplay::DataTable::npos) {
        lua_pushnil(L);
        return 1;
    }
    push_row(L, t, r);
    return 1;
}

// data.rows(path) -> {row}: every row, in file order.
int data_rows(lua_State* L) {
    const gameplay::DataTable& t = table_arg(L);
    lua_createtable(L, static_cast<int>(t.rows.size()), 0);
    for (std::size_t r = 0; r < t.rows.size(); ++r) {
        push_row(L, t, r);
        lua_rawseti(L, -2, static_cast<int>(r + 1));
    }
    return 1;
}

// data.keys(path) -> {string}: the row keys, in file order.
int data_keys(lua_State* L) {
    const gameplay::DataTable& t = table_arg(L);
    lua_createtable(L, static_cast<int>(t.rows.size()), 0);
    for (std::size_t r = 0; r < t.rows.size(); ++r) {
        lua_pushlstring(L, t.rows[r].key().data(), t.rows[r].key().size());
        lua_rawseti(L, -2, static_cast<int>(r + 1));
    }
    return 1;
}

// data.columns(path) -> {{name, type}}: the columns, key column first.
int data_columns(lua_State* L) {
    const gameplay::DataTable& t = table_arg(L);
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
