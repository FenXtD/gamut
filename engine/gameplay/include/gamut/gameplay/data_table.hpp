// SPDX-License-Identifier: Apache-2.0
// Data tables (ADR-1153): rows of typed values a designer edits as a spreadsheet and scripts
// read by key, like Unreal's DataTables.
//
// A `.vtable` file is CSV (RFC 4180: comma separated, `"quoted, fields"` with `""` for a quote
// and line breaks allowed inside quotes, LF or CRLF, an optional UTF-8 BOM), so it opens in any
// spreadsheet. The first line names the columns, each optionally typed with `name:type`:
//
//     id,name,damage:int,speed:number,two_handed:bool,icon:asset
//     sword,Short Sword,12,1.5,false,textures/icons/sword.png
//     axe,Battle Axe,20,0.8,true,textures/icons/axe.png
//
// Types: string (the default), int, number, bool (`true`/`false`, also `1`/`0`, `yes`/`no`,
// any case) and asset (a path under assets/, checked when the game is exported). Since
// ADR-1358 also vec2 and vec3 (numbers separated by `;`, `,` or spaces: `1;2.5;0`), color
// (`#RRGGBB` as picked in art tools, decoded from sRGB to linear, or three linear numbers
// `1;0.5;0`) and list (strings separated by `;`, each trimmed: `fire; ice`). Since ADR-1372
// also numbers (any count of numbers separated by `;`, `,` or spaces: `10;25;60`).
// Since ADR-1441 also rgba (`#RRGGBBAA` or `#RRGGBB`, sRGB decoded to linear with straight
// alpha, or four linear numbers `1;0.5;0;0.8`; alpha from 0 to 1, 1 when `#RRGGBB` leaves it out).
// Since ADR-1445 also vec2_list and vec3_list (vectors separated by `|`, each written like a
// vec2 or vec3 cell: `0;0;0 | 4;0;2.5`). Since ADR-1576 also color_list and rgba_list (colours
// separated by `|`, each written like a color or rgba cell: `#FF0000 | #00FF00 | 0;0;1`). Since ADR-1449 a table may have one base column
// (`parent:base`) naming another row: an empty cell of the row reads the base row's value,
// and that row's base in turn, so variants list only what differs. The first
// column is the row key: a string, unique and not empty. An empty cell is the column's default
// (empty, 0, false, no asset). Column names are identifiers (`[A-Za-z_][A-Za-z0-9_]*`) so a
// script reads `row.damage`.
#pragma once
#include "gamut/core/result.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <variant>
#include <vector>

namespace gamut::gameplay {

inline constexpr std::string_view kDataTableExtension = ".vtable";

enum class DataType : std::uint8_t { String, Int, Number, Bool, Asset, Vec2, Vec3, Color, List, Numbers, Rgba, Vec2List, Vec3List, Base, ColorList, RgbaList };
[[nodiscard]] const char* to_string(DataType type) noexcept;
[[nodiscard]] std::optional<DataType> parse_data_type(std::string_view name) noexcept;

struct DataColumn {
    std::string name;
    DataType type{DataType::String};
    bool operator==(const DataColumn&) const = default;
};

// A typed cell: asset paths are strings; an empty asset cell is an empty string. vec2, vec3 and
// color are three numbers (vec2 has z = 0; an empty cell is all zero), list is its items and
// numbers is its numbers (an empty cell is an empty list). rgba is linear r, g, b and alpha (an
// empty cell is transparent black, all zero). vec2_list and vec3_list are their vectors (vec2s
// with z = 0; an empty cell is an empty list), ADR-1445. color_list is its linear colours and
// rgba_list its colours with alpha (an empty cell is an empty list), ADR-1576.
using DataVector = std::array<double, 3>;
using DataRgba = std::array<double, 4>;
using DataValue = std::variant<std::string, std::int64_t, double, bool, DataVector, std::vector<std::string>, std::vector<double>, DataRgba,
                               std::vector<DataVector>, std::vector<DataRgba>>;

struct DataRow {
    std::vector<std::string> cells; // one per column, as written; cells[0] is the key
    [[nodiscard]] const std::string& key() const noexcept { return cells.front(); }
    bool operator==(const DataRow&) const = default;
};

// Checks one cell against a type; the message says what was expected.
[[nodiscard]] Status check_data_cell(DataType type, std::string_view text);
// The value of a cell already checked (an invalid cell reads as the default).
[[nodiscard]] DataValue data_value(DataType type, std::string_view text);
// Writes a linear colour (3 values) or colour with alpha (4) as cell text (ADR-1585): `hex`
// gives #RRGGBB / #RRGGBBAA (sRGB encoded, 8 bits per channel, values above 1 clamp), else
// semicolon-separated linear numbers with up to four decimals. Reads back with data_value.
[[nodiscard]] std::string format_data_color(std::span<const double> linear, bool hex);
// Display (sRGB) values of a linear colour channel and back, for colour pickers.
[[nodiscard]] double data_color_to_srgb(double linear) noexcept;
[[nodiscard]] double data_color_from_srgb(double srgb) noexcept;
// Column names: identifiers.
[[nodiscard]] bool is_data_column_name(std::string_view name) noexcept;

// In a table with a base column, a cell holding only `~` is explicitly empty (ADR-1590): it
// reads as the column's default instead of inheriting the base row's value, and so do rows
// based on it that leave the cell empty. Elsewhere `~` is ordinary text. There, `\~` writes a
// literal `~` (ADR-1597); it too is ordinary text in tables without a base column.
inline constexpr std::string_view kDataNoInherit = "~";
inline constexpr std::string_view kDataLiteralTilde = "\\~";

class DataTable {
public:
    static constexpr std::size_t npos = static_cast<std::size_t>(-1);

    std::vector<DataColumn> columns; // columns[0] is the key column
    std::vector<DataRow> rows;       // in file order

    [[nodiscard]] std::size_t column(std::string_view name) const noexcept; // npos when absent
    [[nodiscard]] std::size_t row(std::string_view key) const noexcept;     // npos when absent
    [[nodiscard]] const DataRow* find(std::string_view key) const noexcept;
    // The cell's value; an empty cell in a table with a base column reads the base row's
    // value (ADR-1449), following bases until a row has the cell or has no base.
    [[nodiscard]] DataValue value(std::size_t row, std::size_t column) const;
    // The base column, npos when the table has none (or more than one, which is a problem).
    [[nodiscard]] std::size_t base_column() const noexcept;
    // The row whose text `value(row, column)` reads: `row` itself when its cell is not empty,
    // otherwise its nearest base with the cell set; npos when none has it (the default). The
    // key and base columns are never inherited.
    [[nodiscard]] std::size_t source_row(std::size_t row, std::size_t column) const noexcept;

    // Every problem in the table (header, keys, cells), each "line N: ..." with N the 1-based
    // line of the row in the written file (header = line 1). Empty when the table is valid.
    [[nodiscard]] std::vector<std::string> problems() const;
    // Rebuilds the key lookup after rows were edited directly.
    void reindex();

    bool operator==(const DataTable& o) const { return columns == o.columns && rows == o.rows; }

private:
    std::unordered_map<std::string, std::size_t> index_;
};

// Parses a `.vtable`. `name` prefixes error messages ("data/items.vtable:4: ..."). Fails on the
// first problem: a CSV syntax error, a bad header, a row with the wrong number of cells, an
// invalid cell, or an empty or duplicate key.
[[nodiscard]] Result<DataTable> parse_data_table(std::string_view text, std::string_view name = "table");
// Writes CSV that parse_data_table reads back to the same table (LF line ends, cells quoted only
// when they need it, types written for every non-string column).
[[nodiscard]] std::string write_data_table(const DataTable& table);
// Splits CSV into records of fields (no header handling); used by parse_data_table and by
// importers of spreadsheets. `lines`, when given, receives the 1-based line each record starts on.
[[nodiscard]] Result<std::vector<std::vector<std::string>>> parse_csv(std::string_view text, std::vector<std::size_t>* lines = nullptr);

} // namespace gamut::gameplay
