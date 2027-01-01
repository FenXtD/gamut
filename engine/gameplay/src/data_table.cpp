// SPDX-License-Identifier: Apache-2.0
// Data tables (ADR-1153): CSV with typed columns, keyed by the first column.
#include "gamut/gameplay/data_table.hpp"
#include "gamut/core/charconv.hpp"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <format>
#include <system_error>

namespace gamut::gameplay {

namespace {

std::string lower(std::string_view s) {
    std::string out(s);
    for (char& c : out)
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    return out;
}

std::optional<std::int64_t> to_int(std::string_view s) {
    if (!s.empty() && s.front() == '+') {
        s.remove_prefix(1);
        if (!s.empty() && (s.front() == '-' || s.front() == '+')) return std::nullopt; // "+-5" (ADR-1402)
    }
    std::int64_t v = 0;
    const auto [end, ec] = gamut::from_chars_double(s.data(), s.data() + s.size(), v);
    if (ec != std::errc{} || end != s.data() + s.size() || s.empty()) return std::nullopt;
    return v;
}

std::optional<double> to_number(std::string_view s) {
    if (!s.empty() && s.front() == '+') {
        s.remove_prefix(1);
        if (!s.empty() && (s.front() == '-' || s.front() == '+')) return std::nullopt; // "+-5" (ADR-1402)
    }
    double v = 0;
    const auto [end, ec] = gamut::from_chars_double(s.data(), s.data() + s.size(), v);
    if (ec != std::errc{} || end != s.data() + s.size() || s.empty() || !std::isfinite(v)) return std::nullopt;
    return v;
}

std::optional<bool> to_bool(std::string_view s) {
    const std::string l = lower(s);
    if (l == "true" || l == "1" || l == "yes") return true;
    if (l == "false" || l == "0" || l == "no") return false;
    return std::nullopt;
}

std::string_view trim(std::string_view s) {
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t')) s.remove_prefix(1);
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t')) s.remove_suffix(1);
    return s;
}

// Numbers separated by ';', ',' or spaces (ADR-1358); nullopt unless there are exactly `n`.
std::optional<DataVector> to_vector(std::string_view s, std::size_t n) {
    DataVector v{0, 0, 0};
    std::size_t count = 0;
    std::size_t i = 0;
    while (i < s.size()) {
        while (i < s.size() && (s[i] == ' ' || s[i] == '\t')) ++i;
        std::size_t j = i;
        while (j < s.size() && s[j] != ';' && s[j] != ',' && s[j] != ' ' && s[j] != '\t') ++j;
        if (j == i) return std::nullopt; // an empty component ("1;;2")
        const auto x = to_number(s.substr(i, j - i));
        if (!x || count >= n) return std::nullopt;
        v[count++] = *x;
        while (j < s.size() && (s[j] == ' ' || s[j] == '\t')) ++j;
        if (j < s.size() && (s[j] == ';' || s[j] == ',')) {
            ++j;
            while (j < s.size() && (s[j] == ' ' || s[j] == '\t')) ++j;
            if (j >= s.size()) return std::nullopt; // a trailing separator, even before spaces (ADR-1402)
        }
        i = j;
    }
    if (count != n) return std::nullopt;
    return v;
}

// Any count of numbers separated by ';', ',' or spaces (ADR-1372); nullopt on a bad or empty
// component. A blank cell is an empty list.
std::optional<std::vector<double>> to_numbers(std::string_view s) {
    std::vector<double> out;
    std::size_t i = 0;
    while (i < s.size() && (s[i] == ' ' || s[i] == '\t')) ++i;
    while (i < s.size()) {
        std::size_t j = i;
        while (j < s.size() && s[j] != ';' && s[j] != ',' && s[j] != ' ' && s[j] != '\t') ++j;
        if (j == i) return std::nullopt; // an empty component ("1;;2")
        const auto x = to_number(s.substr(i, j - i));
        if (!x) return std::nullopt;
        out.push_back(*x);
        while (j < s.size() && (s[j] == ' ' || s[j] == '\t')) ++j;
        if (j < s.size() && (s[j] == ';' || s[j] == ',')) {
            ++j;
            while (j < s.size() && (s[j] == ' ' || s[j] == '\t')) ++j;
            if (j >= s.size()) return std::nullopt; // a trailing separator
        }
        i = j;
    }
    return out;
}

int hex_digit(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

float srgb_decode(float c) { return c <= 0.04045f ? c / 12.92f : std::pow((c + 0.055f) / 1.055f, 2.4f); }

// "#RRGGBB" (sRGB, decoded to linear) or three non-negative linear numbers.
std::optional<DataVector> to_color(std::string_view s) {
    s = trim(s);
    if (s.starts_with('#')) {
        if (s.size() != 7) return std::nullopt;
        DataVector v{};
        for (int k = 0; k < 3; ++k) {
            const int hi = hex_digit(s[static_cast<std::size_t>(1 + 2 * k)]), lo = hex_digit(s[static_cast<std::size_t>(2 + 2 * k)]);
            if (hi < 0 || lo < 0) return std::nullopt;
            v[static_cast<std::size_t>(k)] = static_cast<double>(srgb_decode(static_cast<float>(hi * 16 + lo) / 255.0f));
        }
        return v;
    }
    auto v = to_vector(s, 3);
    if (!v || (*v)[0] < 0 || (*v)[1] < 0 || (*v)[2] < 0) return std::nullopt;
    return v;
}

// "#RRGGBBAA" or "#RRGGBB" (sRGB colour decoded to linear, alpha straight and linear; 1 when left
// out) or four non-negative linear numbers with alpha from 0 to 1 (ADR-1441).
std::optional<DataRgba> to_rgba(std::string_view s) {
    s = trim(s);
    if (s.starts_with('#')) {
        if (s.size() != 7 && s.size() != 9) return std::nullopt;
        DataRgba v{0, 0, 0, 1};
        for (std::size_t k = 0; k < (s.size() - 1) / 2; ++k) {
            const int hi = hex_digit(s[1 + 2 * k]), lo = hex_digit(s[2 + 2 * k]);
            if (hi < 0 || lo < 0) return std::nullopt;
            const float byte = static_cast<float>(hi * 16 + lo) / 255.0f;
            v[k] = k < 3 ? static_cast<double>(srgb_decode(byte)) : static_cast<double>(byte);
        }
        return v;
    }
    const auto n = to_numbers(s);
    if (!n || n->size() != 4) return std::nullopt;
    const DataRgba v{(*n)[0], (*n)[1], (*n)[2], (*n)[3]};
    if (v[0] < 0 || v[1] < 0 || v[2] < 0 || !(v[3] >= 0 && v[3] <= 1)) return std::nullopt;
    return v;
}

// Vectors of `n` numbers separated by '|' (ADR-1445), each read by to_vector; nullopt on a bad or
// empty item ("1;2||3;4", a trailing '|'). A blank cell is an empty list.
std::optional<std::vector<DataVector>> to_vector_list(std::string_view s, std::size_t n) {
    std::vector<DataVector> out;
    if (trim(s).empty()) return out;
    std::size_t i = 0;
    while (true) {
        const std::size_t bar = s.find('|', i);
        const std::string_view item = trim(s.substr(i, bar == std::string_view::npos ? std::string_view::npos : bar - i));
        if (item.empty()) return std::nullopt;
        auto v = to_vector(item, n);
        if (!v) return std::nullopt;
        out.push_back(*v);
        if (bar == std::string_view::npos) return out;
        i = bar + 1;
    }
}

// Items separated by '|' (ADR-1445, ADR-1576), each read by `parse`; nullopt on a bad or empty
// item. A blank cell is an empty list.
template <class T, class Parse>
std::optional<std::vector<T>> to_bar_list(std::string_view s, Parse parse) {
    std::vector<T> out;
    if (trim(s).empty()) return out;
    std::size_t i = 0;
    while (true) {
        const std::size_t bar = s.find('|', i);
        const std::string_view item = trim(s.substr(i, bar == std::string_view::npos ? std::string_view::npos : bar - i));
        if (item.empty()) return std::nullopt;
        std::optional<T> v = parse(item);
        if (!v) return std::nullopt;
        out.push_back(*v);
        if (bar == std::string_view::npos) return out;
        i = bar + 1;
    }
}

std::optional<std::vector<DataVector>> to_color_list(std::string_view s) { return to_bar_list<DataVector>(s, to_color); }
std::optional<std::vector<DataRgba>> to_rgba_list(std::string_view s) { return to_bar_list<DataRgba>(s, to_rgba); }

std::vector<std::string> to_list(std::string_view s) {
    std::vector<std::string> out;
    if (trim(s).empty()) return out;
    std::size_t start = 0;
    while (true) {
        const std::size_t semi = s.find(';', start);
        out.emplace_back(trim(s.substr(start, semi == std::string_view::npos ? std::string_view::npos : semi - start)));
        if (semi == std::string_view::npos) break;
        start = semi + 1;
    }
    return out;
}

bool needs_quotes(std::string_view s) {
    if (s.empty()) return false;
    if (s.front() == ' ' || s.back() == ' ') return true;
    return s.find_first_of(",\"\r\n") != std::string_view::npos;
}

void append_cell(std::string& out, std::string_view s) {
    if (!needs_quotes(s)) {
        out += s;
        return;
    }
    out += '"';
    for (const char c : s) {
        if (c == '"') out += '"';
        out += c;
    }
    out += '"';
}

} // namespace

const char* to_string(DataType type) noexcept {
    switch (type) {
    case DataType::String: return "string";
    case DataType::Int: return "int";
    case DataType::Number: return "number";
    case DataType::Bool: return "bool";
    case DataType::Asset: return "asset";
    case DataType::Vec2: return "vec2";
    case DataType::Vec3: return "vec3";
    case DataType::Color: return "color";
    case DataType::List: return "list";
    case DataType::Numbers: return "numbers";
    case DataType::Rgba: return "rgba";
    case DataType::Vec2List: return "vec2_list";
    case DataType::Vec3List: return "vec3_list";
    case DataType::Base: return "base";
    case DataType::ColorList: return "color_list";
    case DataType::RgbaList: return "rgba_list";
    }
    return "string";
}

double data_color_to_srgb(double linear) noexcept {
    const double c = std::clamp(std::isfinite(linear) ? linear : 0.0, 0.0, 1.0);
    return c <= 0.0031308 ? c * 12.92 : 1.055 * std::pow(c, 1.0 / 2.4) - 0.055;
}

double data_color_from_srgb(double srgb) noexcept {
    const double c = std::clamp(std::isfinite(srgb) ? srgb : 0.0, 0.0, 1.0);
    return c <= 0.04045 ? c / 12.92 : std::pow((c + 0.055) / 1.055, 2.4);
}

std::string format_data_color(std::span<const double> linear, bool hex) {
    std::string out;
    const std::size_t n = std::min<std::size_t>(linear.size(), 4);
    for (std::size_t k = 0; k < n; ++k) {
        const double v = std::isfinite(linear[k]) ? std::max(linear[k], 0.0) : 0.0;
        if (hex) {
            const double display = k < 3 ? data_color_to_srgb(v) : std::min(v, 1.0);
            const auto byte = static_cast<int>(std::lround(display * 255.0));
            out += std::format("{}{:02X}", k == 0 ? "#" : "", byte);
        } else {
            std::string num = std::format("{:.4f}", k < 3 ? v : std::min(v, 1.0));
            while (num.back() == '0') num.pop_back();
            if (num.back() == '.') num.pop_back();
            out += (k ? ";" : "") + num;
        }
    }
    return out;
}

std::optional<DataType> parse_data_type(std::string_view name) noexcept {
    for (const DataType t : {DataType::String, DataType::Int, DataType::Number, DataType::Bool, DataType::Asset, DataType::Vec2,
                             DataType::Vec3, DataType::Color, DataType::List, DataType::Numbers, DataType::Rgba, DataType::Vec2List,
                             DataType::Vec3List, DataType::Base, DataType::ColorList, DataType::RgbaList})
        if (name == to_string(t)) return t;
    if (name == "float") return DataType::Number;
    if (name == "integer") return DataType::Int;
    if (name == "boolean") return DataType::Bool;
    return std::nullopt;
}

bool is_data_column_name(std::string_view name) noexcept {
    if (name.empty()) return false;
    for (std::size_t i = 0; i < name.size(); ++i) {
        const char c = name[i];
        const bool alpha = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c == '_';
        const bool digit = c >= '0' && c <= '9';
        if (!(alpha || (i > 0 && digit))) return false;
    }
    return true;
}

Status check_data_cell(DataType type, std::string_view text) {
    if (text.empty()) return {};
    switch (type) {
    case DataType::String: return {};
    case DataType::Int:
        if (!to_int(text)) return make_error(ErrorCode::InvalidArgument, std::format("expects a whole number, got '{}'", text));
        return {};
    case DataType::Number:
        if (!to_number(text)) return make_error(ErrorCode::InvalidArgument, std::format("expects a number, got '{}'", text));
        return {};
    case DataType::Bool:
        if (!to_bool(text)) return make_error(ErrorCode::InvalidArgument, std::format("expects true or false, got '{}'", text));
        return {};
    case DataType::Asset:
        if (text.front() == '/' || text.find('\\') != std::string_view::npos || text.find(':') != std::string_view::npos ||
            text.front() == ' ' || text.back() == ' ' || text == ".." || text.starts_with("../") || text.find("/../") != std::string_view::npos ||
            text.ends_with("/.."))
            return make_error(ErrorCode::InvalidArgument, std::format("expects an asset path under assets/ such as textures/icon.png, got '{}'", text));
        return {};
    case DataType::Vec2:
        if (!to_vector(text, 2)) return make_error(ErrorCode::InvalidArgument, std::format("expects two numbers such as 1;2.5, got '{}'", text));
        return {};
    case DataType::Vec3:
        if (!to_vector(text, 3)) return make_error(ErrorCode::InvalidArgument, std::format("expects three numbers such as 1;2.5;0, got '{}'", text));
        return {};
    case DataType::Color:
        if (!to_color(text))
            return make_error(ErrorCode::InvalidArgument, std::format("expects a colour such as #FF8800 or 1;0.5;0, got '{}'", text));
        return {};
    case DataType::List:
    case DataType::Base: return {}; // any key; problems() checks that the row exists
    case DataType::Numbers:
        if (!to_numbers(text))
            return make_error(ErrorCode::InvalidArgument, std::format("expects numbers separated by ; such as 10;25;60, got '{}'", text));
        return {};
    case DataType::Vec2List:
    case DataType::Vec3List:
        if (!to_vector_list(text, type == DataType::Vec2List ? 2 : 3))
            return make_error(ErrorCode::InvalidArgument, type == DataType::Vec2List
                                                              ? std::format("expects vec2s separated by | such as 0;0 | 4;2.5, got '{}'", text)
                                                              : std::format("expects vec3s separated by | such as 0;0;0 | 4;0;2.5, got '{}'", text));
        return {};
    case DataType::ColorList:
        if (!to_color_list(text))
            return make_error(ErrorCode::InvalidArgument,
                              std::format("expects colours separated by | such as #FF0000 | #00FF00 | 0;0;1, got '{}'", text));
        return {};
    case DataType::RgbaList:
        if (!to_rgba_list(text))
            return make_error(ErrorCode::InvalidArgument,
                              std::format("expects colours with alpha separated by | such as #FF000080 | 0;0;1;0.5 (alpha 0 to 1), got '{}'", text));
        return {};
    case DataType::Rgba:
        if (!trim(text).empty() && !to_rgba(text))
            return make_error(ErrorCode::InvalidArgument,
                              std::format("expects a colour with alpha such as #FF880080 or 1;0.5;0;0.5 (alpha 0 to 1), got '{}'", text));
        return {};
    }
    return {};
}

DataValue data_value(DataType type, std::string_view text) {
    switch (type) {
    case DataType::String:
    case DataType::Asset:
    case DataType::Base: return std::string(text);
    case DataType::Int: return to_int(text).value_or(0);
    case DataType::Number: return to_number(text).value_or(0.0);
    case DataType::Bool: return to_bool(text).value_or(false);
    case DataType::Vec2: return to_vector(text, 2).value_or(DataVector{0, 0, 0});
    case DataType::Vec3: return to_vector(text, 3).value_or(DataVector{0, 0, 0});
    case DataType::Color: return to_color(text).value_or(DataVector{0, 0, 0});
    case DataType::List: return to_list(text);
    case DataType::Numbers: return to_numbers(text).value_or(std::vector<double>{});
    case DataType::Rgba: return to_rgba(text).value_or(DataRgba{0, 0, 0, 0});
    case DataType::Vec2List: return to_vector_list(text, 2).value_or(std::vector<DataVector>{});
    case DataType::Vec3List: return to_vector_list(text, 3).value_or(std::vector<DataVector>{});
    case DataType::ColorList: return to_color_list(text).value_or(std::vector<DataVector>{});
    case DataType::RgbaList: return to_rgba_list(text).value_or(std::vector<DataRgba>{});
    }
    return std::string(text);
}

std::size_t DataTable::column(std::string_view name) const noexcept {
    for (std::size_t i = 0; i < columns.size(); ++i)
        if (columns[i].name == name) return i;
    return npos;
}

void DataTable::reindex() {
    index_.clear();
    index_.reserve(rows.size());
    for (std::size_t i = 0; i < rows.size(); ++i)
        if (!rows[i].cells.empty()) index_.emplace(rows[i].key(), i); // the first of duplicates wins
}

std::size_t DataTable::row(std::string_view key) const noexcept {
    if (index_.size() != rows.size() && !rows.empty()) {
        // Not indexed (rows edited without reindex, or duplicates): fall back to a scan.
        for (std::size_t i = 0; i < rows.size(); ++i)
            if (!rows[i].cells.empty() && rows[i].key() == key) return i;
        return npos;
    }
    const auto it = index_.find(std::string(key));
    if (it == index_.end() || it->second >= rows.size() || rows[it->second].cells.empty() || rows[it->second].key() != key) {
        for (std::size_t i = 0; i < rows.size(); ++i)
            if (!rows[i].cells.empty() && rows[i].key() == key) return i;
        return npos;
    }
    return it->second;
}

const DataRow* DataTable::find(std::string_view key) const noexcept {
    const std::size_t i = row(key);
    return i == npos ? nullptr : &rows[i];
}

DataValue DataTable::value(std::size_t row_index, std::size_t column_index) const {
    if (column_index >= columns.size()) return std::string{};
    const DataType t = columns[column_index].type;
    if (row_index >= rows.size() || column_index >= rows[row_index].cells.size()) return data_value(t, {});
    const std::size_t from = source_row(row_index, column_index);
    if (from == npos) return data_value(t, {});
    // `~` in a table with a base column: explicitly empty, the default (ADR-1590).
    if (rows[from].cells[column_index] == kDataNoInherit && base_column() != npos) return data_value(t, {});
    if (rows[from].cells[column_index] == kDataLiteralTilde && base_column() != npos) return data_value(t, kDataNoInherit); // ADR-1597
    return data_value(t, rows[from].cells[column_index]);
}

std::size_t DataTable::base_column() const noexcept {
    std::size_t found = npos;
    for (std::size_t c = 1; c < columns.size(); ++c)
        if (columns[c].type == DataType::Base) {
            if (found != npos) return npos; // two base columns: a problem, inherit nothing
            found = c;
        }
    return found;
}

std::size_t DataTable::source_row(std::size_t row_index, std::size_t column_index) const noexcept {
    if (row_index >= rows.size() || column_index >= columns.size()) return npos;
    const std::size_t base = base_column();
    std::size_t r = row_index;
    // At most one step per row, so a loop of bases (a problem) ends with the default.
    for (std::size_t steps = 0; steps <= rows.size(); ++steps) {
        const DataRow& here = rows[r];
        if (column_index >= here.cells.size()) return npos;
        if (!here.cells[column_index].empty()) return r;
        if (base == npos || column_index == 0 || column_index == base || base >= here.cells.size()) return npos;
        const std::string& parent = here.cells[base];
        if (parent.empty()) return npos;
        const std::size_t next = row(parent);
        if (next == npos || next == r) return npos;
        r = next;
    }
    return npos;
}

std::vector<std::string> DataTable::problems() const {
    std::vector<std::string> out;
    if (columns.empty()) {
        out.emplace_back("line 1: the table has no columns");
        return out;
    }
    if (columns[0].type != DataType::String) out.push_back(std::format("line 1: the key column '{}' must be a string column", columns[0].name));
    for (std::size_t c = 0; c < columns.size(); ++c) {
        if (!is_data_column_name(columns[c].name))
            out.push_back(std::format("line 1: column {} name '{}' must be letters, digits and _ (not starting with a digit)", c + 1, columns[c].name));
        for (std::size_t d = 0; d < c; ++d)
            if (columns[d].name == columns[c].name) out.push_back(std::format("line 1: column '{}' appears twice", columns[c].name));
    }
    std::unordered_map<std::string_view, std::size_t> seen;
    const bool has_base = base_column() != npos;
    for (std::size_t r = 0; r < rows.size(); ++r) {
        const DataRow& row = rows[r];
        const std::size_t line = r + 2;
        if (row.cells.size() != columns.size()) {
            out.push_back(std::format("line {}: {} cells, but the header has {} columns", line, row.cells.size(), columns.size()));
            continue;
        }
        if (row.key().empty()) out.push_back(std::format("line {}: the key ('{}') is empty", line, columns[0].name));
        else if (const auto [it, fresh] = seen.emplace(row.key(), line); !fresh)
            out.push_back(std::format("line {}: key '{}' is already used on line {}", line, row.key(), it->second));
        for (std::size_t c = 1; c < columns.size(); ++c)
            if (row.cells[c] == kDataNoInherit && has_base && columns[c].type != DataType::Base) continue; // ADR-1590
            else if (auto st = check_data_cell(columns[c].type, row.cells[c] == kDataLiteralTilde && has_base ? kDataNoInherit : std::string_view(row.cells[c])); !st)
                out.push_back(std::format("line {}: {} {}", line, columns[c].name, st.error().message));
    }
    // Base rows (ADR-1449): one base column, naming rows that exist, without loops.
    std::size_t bases = 0;
    std::size_t base = npos;
    for (std::size_t c = 0; c < columns.size(); ++c)
        if (columns[c].type == DataType::Base) {
            if (c == 0) continue; // reported above: the key column must be a string column
            if (++bases == 2) out.push_back(std::format("line 1: column '{}' is a second base column; a table has at most one", columns[c].name));
            if (base == npos) base = c;
        }
    if (bases == 1) {
        std::unordered_map<std::string_view, std::size_t> keys;
        for (std::size_t r = 0; r < rows.size(); ++r)
            if (rows[r].cells.size() == columns.size() && !rows[r].key().empty()) keys.emplace(rows[r].key(), r);
        for (std::size_t r = 0; r < rows.size(); ++r) {
            if (rows[r].cells.size() != columns.size()) continue;
            const std::string& parent = rows[r].cells[base];
            if (parent.empty()) continue;
            const std::size_t line = r + 2;
            if (parent == rows[r].key()) {
                out.push_back(std::format("line {}: {} '{}' is the row itself", line, columns[base].name, parent));
                continue;
            }
            if (!keys.contains(parent)) {
                out.push_back(std::format("line {}: {} '{}' is not a row of this table", line, columns[base].name, parent));
                continue;
            }
            // Walk the bases; coming back to this row is a loop.
            std::size_t at = keys.at(parent);
            for (std::size_t steps = 0; steps < rows.size(); ++steps) {
                if (at == r) {
                    out.push_back(std::format("line {}: {} '{}' leads back to '{}'", line, columns[base].name, parent, rows[r].key()));
                    break;
                }
                const std::string& next = rows[at].cells[base];
                const auto it = next.empty() ? keys.end() : keys.find(next);
                if (it == keys.end() || it->second == at) break;
                at = it->second;
            }
        }
    }
    return out;
}

Result<std::vector<std::vector<std::string>>> parse_csv(std::string_view text, std::vector<std::size_t>* lines) {
    if (text.starts_with("\xEF\xBB\xBF")) text.remove_prefix(3);
    std::vector<std::vector<std::string>> records;
    std::vector<std::string> record;
    std::string field;
    std::size_t line = 1, record_line = 1;
    bool quoted = false, after_quote = false, any = false;
    const auto end_record = [&] {
        record.push_back(std::move(field));
        field.clear();
        // A blank line is not a record.
        if (!(record.size() == 1 && record[0].empty() && !any)) {
            records.push_back(std::move(record));
            if (lines) lines->push_back(record_line);
        }
        record.clear();
        any = false;
        after_quote = false;
    };
    for (std::size_t i = 0; i < text.size(); ++i) {
        const char c = text[i];
        if (quoted) {
            if (c == '"') {
                if (i + 1 < text.size() && text[i + 1] == '"') {
                    field += '"';
                    ++i;
                } else {
                    quoted = false;
                    after_quote = true;
                }
            } else {
                if (c == '\n') ++line;
                field += c;
            }
            continue;
        }
        if (c == ',') {
            record.push_back(std::move(field));
            field.clear();
            after_quote = false;
            any = true;
        } else if (c == '\n' || c == '\r') {
            if (c == '\r' && i + 1 < text.size() && text[i + 1] == '\n') ++i;
            end_record();
            ++line;
            record_line = line;
        } else if (c == '"') {
            if (!field.empty() || after_quote)
                return make_error(ErrorCode::InvalidArgument, std::format("line {}: a quote inside an unquoted cell (quote the whole cell and double the quote)", line));
            quoted = true;
            any = true;
        } else {
            if (after_quote) return make_error(ErrorCode::InvalidArgument, std::format("line {}: text after a closing quote", line));
            field += c;
            any = true;
        }
    }
    if (quoted) return make_error(ErrorCode::InvalidArgument, std::format("line {}: a quoted cell is not closed", record_line));
    if (any || !field.empty() || !record.empty()) end_record();
    return records;
}

Result<DataTable> parse_data_table(std::string_view text, std::string_view name) {
    std::vector<std::size_t> lines;
    auto records = parse_csv(text, &lines);
    if (!records) return make_error(ErrorCode::InvalidArgument, std::format("{}:{}", name, records.error().message.substr(5)));
    if (records->empty()) return make_error(ErrorCode::InvalidArgument, std::format("{}:1: the table has no header line", name));
    DataTable t;
    for (const std::string& h : records->front()) {
        DataColumn col;
        const std::size_t colon = h.find(':');
        col.name = h.substr(0, colon);
        if (colon != std::string::npos) {
            const std::string type = lower(h.substr(colon + 1));
            const auto parsed = parse_data_type(type);
            if (!parsed)
                return make_error(ErrorCode::InvalidArgument,
                                  std::format("{}:{}: column '{}' has unknown type '{}' (string, int, number, bool, asset, vec2, vec3, color, list, numbers, rgba, vec2_list, vec3_list, color_list, rgba_list or base)", name, lines[0], col.name, type));
            col.type = *parsed;
        }
        t.columns.push_back(std::move(col));
    }
    for (std::size_t r = 1; r < records->size(); ++r) t.rows.push_back(DataRow{std::move((*records)[r])});
    // Report problems against the real file lines (quoted line breaks shift them).
    const std::vector<std::string> problems = t.problems();
    if (!problems.empty()) {
        std::string p = problems.front();
        std::size_t at = 1;
        if (p.starts_with("line ")) {
            std::size_t n = 0;
            const auto [end, ec] = std::from_chars(p.data() + 5, p.data() + p.size(), n);
            if (ec == std::errc{} && n >= 1) {
                const std::size_t rec = n - 1; // header is record 0 at line 1
                at = rec < lines.size() ? lines[rec] : n;
                p = std::string(end);
                if (p.starts_with(": ")) p.erase(0, 2);
            }
        }
        return make_error(ErrorCode::InvalidArgument, std::format("{}:{}: {}", name, at, p));
    }
    t.reindex();
    return t;
}

std::string write_data_table(const DataTable& table) {
    std::string out;
    for (std::size_t c = 0; c < table.columns.size(); ++c) {
        if (c) out += ',';
        std::string h = table.columns[c].name;
        if (table.columns[c].type != DataType::String) h += std::string(":") + to_string(table.columns[c].type);
        append_cell(out, h);
    }
    out += '\n';
    for (const DataRow& row : table.rows) {
        for (std::size_t c = 0; c < row.cells.size(); ++c) {
            if (c) out += ',';
            append_cell(out, row.cells[c]);
        }
        // A single empty cell would read back as a blank line; quote it.
        if (row.cells.size() == 1 && row.cells[0].empty()) out += "\"\"";
        out += '\n';
    }
    return out;
}

} // namespace gamut::gameplay
