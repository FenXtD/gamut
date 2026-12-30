// SPDX-License-Identifier: Apache-2.0
// Data tables: CSV with typed columns (ADR-1153).
#include "gamut/gameplay/data_table.hpp"

#include <doctest.h>

#include <array>
#include <cmath>
#include <format>
#include <ostream> // doctest prints std::string_view through operator<< (MSVC needs the full stream)
#include <string>

using namespace gamut;
using namespace gamut::gameplay;

namespace {

DataTable parse_ok(std::string_view text) {
    auto r = parse_data_table(text, "items.vtable");
    if (!r) FAIL(r.error().message);
    return std::move(*r);
}

std::string error_of(std::string_view text) {
    auto r = parse_data_table(text, "items.vtable");
    REQUIRE_FALSE(r);
    return r.error().message;
}

} // namespace

TEST_CASE("data table: typed columns, keys and values") {
    const DataTable t = parse_ok("\xEF\xBB\xBFid,name,damage:int,speed:number,two_handed:bool,icon:asset\r\n"
                                 "sword,Short Sword,12,1.5,false,textures/icons/sword.png\r\n"
                                 "axe,\"Battle Axe, heavy\",+20,-0.8,YES,\r\n"
                                 "\r\n"
                                 "dagger,,,,,\r\n");
    REQUIRE(t.columns.size() == 6);
    CHECK(t.columns[0] == DataColumn{"id", DataType::String});
    CHECK(t.columns[2].type == DataType::Int);
    CHECK(t.columns[3].type == DataType::Number);
    CHECK(t.columns[4].type == DataType::Bool);
    CHECK(t.columns[5].type == DataType::Asset);
    REQUIRE(t.rows.size() == 3); // the blank line is skipped
    CHECK(t.column("speed") == 3);
    CHECK(t.column("nope") == DataTable::npos);
    CHECK(t.row("axe") == 1);
    CHECK(t.row("bow") == DataTable::npos);
    REQUIRE(t.find("axe"));
    CHECK(t.find("axe")->cells[1] == "Battle Axe, heavy");
    CHECK(std::get<std::int64_t>(t.value(1, 2)) == 20);
    CHECK(std::get<double>(t.value(1, 3)) == doctest::Approx(-0.8));
    CHECK(std::get<bool>(t.value(1, 4)));
    CHECK(std::get<std::string>(t.value(0, 5)) == "textures/icons/sword.png");
    // Empty cells are the column default.
    CHECK(std::get<std::int64_t>(t.value(2, 2)) == 0);
    CHECK(std::get<double>(t.value(2, 3)) == 0.0);
    CHECK_FALSE(std::get<bool>(t.value(2, 4)));
    CHECK(std::get<std::string>(t.value(2, 1)).empty());
    CHECK(t.problems().empty());
}

TEST_CASE("data table: write round-trips quotes, line breaks and types") {
    DataTable t;
    t.columns = {{"id", DataType::String}, {"text", DataType::String}, {"hp", DataType::Int}};
    t.rows = {DataRow{{"a", "plain", "1"}}, DataRow{{"b", "say \"hi\", then\nleave", "-3"}}, DataRow{{"c", " padded ", ""}}};
    t.reindex();
    const std::string csv = write_data_table(t);
    CHECK(csv.starts_with("id,text,hp:int\n"));
    CHECK(csv.find("\"say \"\"hi\"\", then\nleave\"") != std::string::npos);
    const DataTable back = parse_ok(csv);
    CHECK(back == t);
    CHECK(back.find("c")->cells[1] == " padded ");

    // A one-column table with an empty key would be a blank line; it is quoted (and invalid).
    DataTable one;
    one.columns = {{"id", DataType::String}};
    one.rows = {DataRow{{""}}};
    CHECK(write_data_table(one) == "id\n\"\"\n");
    CHECK_FALSE(parse_data_table(write_data_table(one)));
}

TEST_CASE("data table: errors name the file line") {
    CHECK(error_of("") == "items.vtable:1: the table has no header line");
    CHECK(parse_data_table("id,hp:float,n:integer,b:boolean\na,1.5,2,true\n"));
    CHECK(error_of("id,hp:colour\n").find("unknown type 'colour'") != std::string::npos);
    CHECK(error_of("id,hp:colour\n").find("vec2, vec3, color, list, numbers, rgba, vec2_list, vec3_list, color_list, rgba_list or base") != std::string::npos);
    // A sign after the optional '+' is not a number (ADR-1402).
    CHECK(error_of("id,hp:int\na,+-5\n").find("whole number") != std::string::npos);
    CHECK(error_of("id,f:number\na,+-2.5\n").find("expects a number") != std::string::npos);
    CHECK(error_of("id,f:number\na,++2\n").find("expects a number") != std::string::npos);
    CHECK(parse_data_table("id,hp:int,f:number\na,+5,+2.5\n"));
    CHECK(error_of("id,hp:int\na,ten\n") == "items.vtable:2: hp expects a whole number, got 'ten'");
    CHECK(error_of("id,hp:int\na,1.5\n").find("whole number") != std::string::npos);
    CHECK(error_of("id,f:number\na,nan\n").find("expects a number") != std::string::npos);
    CHECK(error_of("id,b:bool\na,maybe\n").find("true or false") != std::string::npos);
    CHECK(error_of("id,icon:asset\na,../secret.png\n").find("asset path") != std::string::npos);
    CHECK(error_of("id,icon:asset\na,C:/x.png\n").find("asset path") != std::string::npos);
    CHECK(error_of("id,hp\na,1,2\n") == "items.vtable:2: 3 cells, but the header has 2 columns");
    CHECK(error_of("id,hp\na,1\na,2\n") == "items.vtable:3: key 'a' is already used on line 2");
    CHECK(error_of("id,hp\n,1\n").find("key ('id') is empty") != std::string::npos);
    CHECK(error_of("id:int,hp\n1,2\n").find("must be a string column") != std::string::npos);
    CHECK(error_of("id,max hp\n").find("letters, digits and _") != std::string::npos);
    CHECK(error_of("id,hp,hp\n").find("appears twice") != std::string::npos);
    // A quoted line break moves the following rows down a line.
    CHECK(error_of("id,note,hp:int\na,\"two\nlines\",1\nb,x,bad\n") == "items.vtable:4: hp expects a whole number, got 'bad'");
    // CSV syntax.
    CHECK(error_of("id,note\na,\"open\n") == "items.vtable:2: a quoted cell is not closed");
    CHECK(error_of("id,note\na,x\"y\n").find("quote inside an unquoted cell") != std::string::npos);
    CHECK(error_of("id,note\na,\"x\"y\n").find("text after a closing quote") != std::string::npos);
}

TEST_CASE("data table: names and types") {
    CHECK(is_data_column_name("damage"));
    CHECK(is_data_column_name("_x2"));
    CHECK_FALSE(is_data_column_name("2x"));
    CHECK_FALSE(is_data_column_name(""));
    CHECK_FALSE(is_data_column_name("a-b"));
    for (const DataType t : {DataType::String, DataType::Int, DataType::Number, DataType::Bool, DataType::Asset, DataType::Vec2,
                             DataType::Vec3, DataType::Color, DataType::List, DataType::Numbers})
        CHECK(parse_data_type(to_string(t)) == t);
    CHECK_FALSE(parse_data_type("vector"));
    CHECK(check_data_cell(DataType::Int, ""));
    CHECK(check_data_cell(DataType::Asset, "audio/sfx/hit.wav"));
    CHECK(std::get<bool>(data_value(DataType::Bool, "No")) == false);
    CHECK(std::get<bool>(data_value(DataType::Bool, "1")) == true);
}

TEST_CASE("data table: vec2, vec3, color and list cells (ADR-1358)") {
    CHECK(check_data_cell(DataType::Vec2, "1;2.5"));
    CHECK(check_data_cell(DataType::Vec2, "1, -2"));
    CHECK(check_data_cell(DataType::Vec3, " 1 2 3 "));
    CHECK_FALSE(check_data_cell(DataType::Vec2, "1;2;3"));
    CHECK_FALSE(check_data_cell(DataType::Vec3, "1;2"));
    CHECK_FALSE(check_data_cell(DataType::Vec3, "1;;2;3"));
    CHECK_FALSE(check_data_cell(DataType::Vec3, "1;2;3;"));
    CHECK_FALSE(check_data_cell(DataType::Vec3, "1;2;3; "));  // trailing separator before a space (ADR-1402)
    CHECK_FALSE(check_data_cell(DataType::Color, "1;0.5;0, "));
    CHECK(check_data_cell(DataType::Vec2, "1; 2 "));
    CHECK_FALSE(check_data_cell(DataType::Vec3, "1;x;3"));
    CHECK_FALSE(check_data_cell(DataType::Vec3, "1;nan;3"));
    CHECK(check_data_cell(DataType::Vec3, ""));
    const auto v2 = std::get<DataVector>(data_value(DataType::Vec2, "1;2.5"));
    CHECK(v2 == DataVector{1.0, 2.5, 0.0});
    CHECK(std::get<DataVector>(data_value(DataType::Vec3, "1, -2 ,3")) == DataVector{1.0, -2.0, 3.0});
    CHECK(std::get<DataVector>(data_value(DataType::Vec3, "")) == DataVector{0, 0, 0});

    CHECK(check_data_cell(DataType::Color, "#FF8800"));
    CHECK(check_data_cell(DataType::Color, "1;0.5;0"));
    CHECK_FALSE(check_data_cell(DataType::Color, "#FF88"));
    CHECK_FALSE(check_data_cell(DataType::Color, "#GG8800"));
    CHECK_FALSE(check_data_cell(DataType::Color, "-1;0;0"));
    const auto c = std::get<DataVector>(data_value(DataType::Color, "#FF8000"));
    CHECK(c[0] == doctest::Approx(1.0));
    CHECK(c[1] == doctest::Approx(0.2158).epsilon(0.01)); // sRGB 128 -> linear 0.216
    CHECK(c[2] == 0.0);
    CHECK(std::get<DataVector>(data_value(DataType::Color, "0.2;0.4;2")) == DataVector{0.2, 0.4, 2.0}); // linear, HDR allowed

    CHECK(check_data_cell(DataType::List, "anything; at all"));
    CHECK(std::get<std::vector<std::string>>(data_value(DataType::List, " fire ;ice;; ")) == std::vector<std::string>{"fire", "ice", "", ""});
    CHECK(std::get<std::vector<std::string>>(data_value(DataType::List, "  ")).empty());
    CHECK(std::get<std::vector<std::string>>(data_value(DataType::List, "one")) == std::vector<std::string>{"one"});

    // Typed headers parse and round-trip; a bad vector cell names its line.
    const auto bad = parse_data_table("id,offset:vec3\nsword,0;1;0\naxe,1;2\n", "w.vtable");
    REQUIRE_FALSE(bad.ok());
    CHECK(bad.error().message == "w.vtable:3: offset expects three numbers such as 1;2.5;0, got '1;2'");
    auto t = parse_data_table("id,offset:vec3,tint:color,tags:list\nsword,0;1;0,#FFFFFF,\"sharp; steel\"\naxe,\"1, 2, 3\",#000000,\n", "w.vtable");
    REQUIRE(t.ok());
    CHECK(t->columns[1].type == DataType::Vec3);
    CHECK(t->columns[3].type == DataType::List);
    CHECK(t->problems().empty());
    CHECK(std::get<DataVector>(t->value(1, 1)) == DataVector{1.0, 2.0, 3.0});
    CHECK(std::get<std::vector<std::string>>(t->value(0, 3)) == std::vector<std::string>{"sharp", "steel"});
    auto again = parse_data_table(write_data_table(*t), "w.vtable");
    REQUIRE(again.ok());
    CHECK(*again == *t);
}

TEST_CASE("data table: numbers cells hold any count of numbers (ADR-1372)") {
    using Nums = std::vector<double>;
    CHECK(check_data_cell(DataType::Numbers, ""));
    CHECK(check_data_cell(DataType::Numbers, "10;25;60"));
    CHECK(check_data_cell(DataType::Numbers, "1, -2.5 ,3e2"));
    CHECK(check_data_cell(DataType::Numbers, " 4 5  6 "));
    CHECK(check_data_cell(DataType::Numbers, "7"));
    CHECK_FALSE(check_data_cell(DataType::Numbers, "1;;2"));
    CHECK_FALSE(check_data_cell(DataType::Numbers, "1;2;"));
    CHECK_FALSE(check_data_cell(DataType::Numbers, "1; x"));
    CHECK_FALSE(check_data_cell(DataType::Numbers, "inf"));
    CHECK(std::get<Nums>(data_value(DataType::Numbers, "10;25;60")) == Nums{10, 25, 60});
    CHECK(std::get<Nums>(data_value(DataType::Numbers, "1, -2.5 ,3e2")) == Nums{1, -2.5, 300});
    CHECK(std::get<Nums>(data_value(DataType::Numbers, " 4 5  6 ")) == Nums{4, 5, 6});
    CHECK(std::get<Nums>(data_value(DataType::Numbers, "")).empty());
    CHECK(std::get<Nums>(data_value(DataType::Numbers, "   ")).empty());
    CHECK(std::get<Nums>(data_value(DataType::Numbers, "1;;2")).empty()); // invalid reads as the default

    const auto bad = parse_data_table("id,xp:numbers\nl1,0;100\nl2,0;x\n", "lv.vtable");
    REQUIRE_FALSE(bad.ok());
    CHECK(bad.error().message == "lv.vtable:3: xp expects numbers separated by ; such as 10;25;60, got '0;x'");
    auto t = parse_data_table("id,xp:numbers\nl1,\"0, 100, 250\"\nl2,\n", "lv.vtable");
    REQUIRE(t.ok());
    CHECK(t->columns[1].type == DataType::Numbers);
    CHECK(std::get<Nums>(t->value(0, 1)) == Nums{0, 100, 250});
    CHECK(std::get<Nums>(t->value(1, 1)).empty());
    auto again = parse_data_table(write_data_table(*t), "lv.vtable");
    REQUIRE(again.ok());
    CHECK(*again == *t);
}

TEST_CASE("data table: rgba cells carry alpha (ADR-1441)") {
    CHECK(parse_data_type("rgba") == DataType::Rgba);
    CHECK(to_string(DataType::Rgba) == std::string_view("rgba"));
    CHECK(check_data_cell(DataType::Rgba, ""));
    CHECK(check_data_cell(DataType::Rgba, "#FF000080"));
    CHECK(check_data_cell(DataType::Rgba, "#ff0000"));
    CHECK(check_data_cell(DataType::Rgba, "1;0.5;0;0.25"));
    CHECK(check_data_cell(DataType::Rgba, " 2 0 0 1 ")); // HDR colour is fine, alpha is not
    CHECK_FALSE(check_data_cell(DataType::Rgba, "#FF00008"));
    CHECK_FALSE(check_data_cell(DataType::Rgba, "#GG000080"));
    CHECK_FALSE(check_data_cell(DataType::Rgba, "1;0;0"));
    CHECK_FALSE(check_data_cell(DataType::Rgba, "1;0;0;1.5"));
    CHECK_FALSE(check_data_cell(DataType::Rgba, "1;0;0;-0.1"));
    CHECK_FALSE(check_data_cell(DataType::Rgba, "-1;0;0;1"));
    CHECK_FALSE(check_data_cell(DataType::Rgba, "1;0;0;1;1"));
    CHECK_FALSE(check_data_cell(DataType::Color, "#FF000080")); // color stays three components
    const auto a = std::get<DataRgba>(data_value(DataType::Rgba, "#FF000080"));
    CHECK(a[0] == doctest::Approx(1.0));
    CHECK(a[1] == doctest::Approx(0.0));
    CHECK(a[3] == doctest::Approx(128.0 / 255.0)); // alpha is straight, not sRGB decoded
    CHECK(std::get<DataRgba>(data_value(DataType::Rgba, "#FFFFFF"))[3] == doctest::Approx(1.0));
    const auto mid = std::get<DataRgba>(data_value(DataType::Rgba, "#808080FF"));
    CHECK(mid[0] == doctest::Approx(0.2158605).epsilon(1e-4)); // the colour part is sRGB decoded like color
    CHECK(std::get<DataRgba>(data_value(DataType::Rgba, "1;0.5;0;0.25")) == DataRgba{1, 0.5, 0, 0.25});
    CHECK(std::get<DataRgba>(data_value(DataType::Rgba, "")) == DataRgba{0, 0, 0, 0});
    CHECK(std::get<DataRgba>(data_value(DataType::Rgba, "1;0;0;2")) == DataRgba{0, 0, 0, 0}); // invalid reads as the default
    auto t = parse_data_table("id,glow:rgba\nlamp,#FFCC0080\nnone,\n", "fx.vtable");
    REQUIRE(t.ok());
    CHECK(t->columns[1].type == DataType::Rgba);
    CHECK(std::get<DataRgba>(t->value(0, 1))[3] == doctest::Approx(128.0 / 255.0));
    auto again = parse_data_table(write_data_table(*t), "fx.vtable");
    REQUIRE(again.ok());
    CHECK(*again == *t);
}

TEST_CASE("data table: vec2_list and vec3_list cells (ADR-1445)") {
    using Vecs = std::vector<DataVector>;
    CHECK(parse_data_type("vec2_list") == DataType::Vec2List);
    CHECK(parse_data_type("vec3_list") == DataType::Vec3List);
    CHECK(to_string(DataType::Vec3List) == std::string_view("vec3_list"));
    CHECK(check_data_cell(DataType::Vec3List, ""));
    CHECK(check_data_cell(DataType::Vec3List, "   "));
    CHECK(check_data_cell(DataType::Vec3List, "0;0;0"));
    CHECK(check_data_cell(DataType::Vec3List, "0;0;0 | 4, 0, 2.5|-1 2 3"));
    CHECK(check_data_cell(DataType::Vec2List, "1;2|3;4"));
    CHECK_FALSE(check_data_cell(DataType::Vec3List, "0;0"));          // too few numbers
    CHECK_FALSE(check_data_cell(DataType::Vec2List, "1;2|3;4;5"));    // too many in one item
    CHECK_FALSE(check_data_cell(DataType::Vec3List, "1;2;3||4;5;6")); // an empty item
    CHECK_FALSE(check_data_cell(DataType::Vec3List, "1;2;3|"));       // a trailing bar
    CHECK_FALSE(check_data_cell(DataType::Vec3List, "| 1;2;3"));
    CHECK_FALSE(check_data_cell(DataType::Vec3List, "1;2;x"));
    CHECK(check_data_cell(DataType::Vec2List, "1;2;3").error().message.find("vec2s separated by |") != std::string::npos);
    CHECK(std::get<Vecs>(data_value(DataType::Vec3List, "0;0;0 | 4, 0, 2.5|-1 2 3")) == Vecs{{0, 0, 0}, {4, 0, 2.5}, {-1, 2, 3}});
    CHECK(std::get<Vecs>(data_value(DataType::Vec2List, "1;2|3;4")) == Vecs{{1, 2, 0}, {3, 4, 0}});
    CHECK(std::get<Vecs>(data_value(DataType::Vec3List, "")).empty());
    CHECK(std::get<Vecs>(data_value(DataType::Vec3List, "1;2;3|")).empty()); // invalid reads as the default
    auto t = parse_data_table("id,path:vec3_list,area:vec2_list\npatrol,\"0;0;0 | 10;0;0 | 10;0;10\",0;0|5;5\nidle,,\n", "ai.vtable");
    REQUIRE(t.ok());
    CHECK(t->columns[1].type == DataType::Vec3List);
    CHECK(std::get<Vecs>(t->value(0, 1)).size() == 3);
    CHECK(std::get<Vecs>(t->value(1, 2)).empty());
    auto again = parse_data_table(write_data_table(*t), "ai.vtable");
    REQUIRE(again.ok());
    CHECK(*again == *t);
}

TEST_CASE("data table: color_list and rgba_list cells (ADR-1576)") {
    using Vecs = std::vector<DataVector>;
    using Rgbas = std::vector<DataRgba>;
    CHECK(parse_data_type("color_list") == DataType::ColorList);
    CHECK(parse_data_type("rgba_list") == DataType::RgbaList);
    CHECK(to_string(DataType::RgbaList) == std::string_view("rgba_list"));
    CHECK(check_data_cell(DataType::ColorList, ""));
    CHECK(check_data_cell(DataType::ColorList, "#FF0000 | #00ff00|0;0;1"));
    CHECK(check_data_cell(DataType::RgbaList, "#FF000080 | #00FF00 | 0;0;1;0.5"));
    CHECK_FALSE(check_data_cell(DataType::ColorList, "#FF0000 || #00FF00"));
    CHECK_FALSE(check_data_cell(DataType::ColorList, "#FF0000 |"));
    CHECK_FALSE(check_data_cell(DataType::ColorList, "#GG0000"));
    CHECK_FALSE(check_data_cell(DataType::RgbaList, "1;0;0;2")); // alpha above 1
    CHECK(check_data_cell(DataType::ColorList, "red").error().message.find("colours separated by |") != std::string::npos);
    CHECK(check_data_cell(DataType::RgbaList, "x").error().message.find("colours with alpha separated by |") != std::string::npos);
    const auto colours = std::get<Vecs>(data_value(DataType::ColorList, "#FF0000 | 0;0.5;1"));
    REQUIRE(colours.size() == 2);
    CHECK(colours[0] == std::get<DataVector>(data_value(DataType::Color, "#FF0000")));
    CHECK(colours[1] == DataVector{0, 0.5, 1});
    const auto rgbas = std::get<Rgbas>(data_value(DataType::RgbaList, "#FF000080 | #FFFFFF | 0;0;1;0.25"));
    REQUIRE(rgbas.size() == 3);
    CHECK(rgbas[0] == std::get<DataRgba>(data_value(DataType::Rgba, "#FF000080")));
    CHECK(rgbas[1][3] == doctest::Approx(1.0));
    CHECK(rgbas[2] == DataRgba{0, 0, 1, 0.25});
    CHECK(std::get<Rgbas>(data_value(DataType::RgbaList, "")).empty());
    CHECK(std::get<Vecs>(data_value(DataType::ColorList, "#FF0000|")).empty()); // invalid reads as the default
    auto t = parse_data_table("id,flame:color_list,fade:rgba_list\nfire,#FF0000 | #FFAA00 | #FFFF00,\"1;1;1;1 | 1;1;1;0\"\nnone,,\n", "fx.vtable");
    REQUIRE(t.ok());
    CHECK(t->columns[1].type == DataType::ColorList);
    CHECK(t->columns[2].type == DataType::RgbaList);
    CHECK(std::get<Vecs>(t->value(0, 1)).size() == 3);
    CHECK(std::get<Rgbas>(t->value(0, 2)).size() == 2);
    CHECK(std::get<Rgbas>(t->value(1, 2)).empty());
    auto again = parse_data_table(write_data_table(*t), "fx.vtable");
    REQUIRE(again.ok());
    CHECK(*again == *t);
    CHECK_FALSE(parse_data_table("id,c:color_list\na,#FF0000 | nope\n", "bad.vtable").ok());
}

TEST_CASE("data table: rows inherit empty cells from a base row (ADR-1449)") {
    const DataTable t = parse_ok("id,parent:base,name,damage:int,speed:number,tags:list\n"
                                 "sword,,Sword,10,1.5,melee\n"
                                 "fire_sword,sword,Fire Sword,14,,\n"
                                 "big_fire_sword,fire_sword,,20,0.8,\n"
                                 "loner,,Loner,,,\n");
    CHECK(t.base_column() == 1);
    CHECK(t.columns[1].type == DataType::Base);
    const std::size_t name = t.column("name"), damage = t.column("damage"), speed = t.column("speed"), tags = t.column("tags");
    // fire_sword sets name and damage, inherits speed and tags.
    CHECK(std::get<std::string>(t.value(1, name)) == "Fire Sword");
    CHECK(std::get<std::int64_t>(t.value(1, damage)) == 14);
    CHECK(std::get<double>(t.value(1, speed)) == doctest::Approx(1.5));
    CHECK(std::get<std::vector<std::string>>(t.value(1, tags)) == std::vector<std::string>{"melee"});
    // Two steps: big_fire_sword inherits name from fire_sword and tags from sword.
    CHECK(std::get<std::string>(t.value(2, name)) == "Fire Sword");
    CHECK(std::get<double>(t.value(2, speed)) == doctest::Approx(0.8));
    CHECK(std::get<std::vector<std::string>>(t.value(2, tags)) == std::vector<std::string>{"melee"});
    CHECK(t.source_row(2, name) == 1);
    CHECK(t.source_row(2, tags) == 0);
    CHECK(t.source_row(2, damage) == 2);
    // The key and base cells are the row's own.
    CHECK(std::get<std::string>(t.value(2, 0)) == "big_fire_sword");
    CHECK(std::get<std::string>(t.value(2, 1)) == "fire_sword");
    CHECK(std::get<std::string>(t.value(0, 1)).empty());
    // A row without a base keeps the column default.
    CHECK(std::get<std::int64_t>(t.value(3, damage)) == 0);
    CHECK(t.source_row(3, damage) == DataTable::npos);
    CHECK(t.problems().empty());
    // The base type round-trips.
    CHECK(write_data_table(t).starts_with("id,parent:base,name,"));
    CHECK(parse_ok(write_data_table(t)) == t);
}

TEST_CASE("data table: base rows must exist, differ and not loop (ADR-1449)") {
    CHECK(error_of("id,parent:base\na,b\n") == "items.vtable:2: parent 'b' is not a row of this table");
    CHECK(error_of("id,parent:base\na,a\n") == "items.vtable:2: parent 'a' is the row itself");
    CHECK(error_of("id,parent:base\na,b\nb,c\nc,a\n") == "items.vtable:2: parent 'b' leads back to 'a'");
    CHECK(error_of("id,p:base,q:base\na,,\n").find("second base column") != std::string::npos);
    CHECK(error_of("id:base\na\n").find("must be a string column") != std::string::npos);
    // A loop built by editing rows directly reads defaults rather than hanging.
    DataTable t = parse_ok("id,parent:base,hp:int\na,,5\nb,a,\n");
    t.rows[0].cells[1] = "b";
    t.rows[0].cells[2].clear();
    t.reindex();
    CHECK_FALSE(t.problems().empty());
    CHECK(std::get<std::int64_t>(t.value(1, 2)) == 0);
    CHECK(t.source_row(1, 2) == DataTable::npos);
}

TEST_CASE("data tables: colour cells format back from picker values (ADR-1585)") {
    using namespace gamut::gameplay;
    // Hex round trip: every byte comes back exactly.
    for (int b = 0; b < 256; ++b) {
        const std::string hex = std::format("#{:02X}{:02X}{:02X}", b, 255 - b, b / 2);
        const auto v = std::get<DataVector>(data_value(DataType::Color, hex));
        CHECK(format_data_color(v, true) == hex);
    }
    const auto rgba = std::get<DataRgba>(data_value(DataType::Rgba, "#FF880080"));
    CHECK(format_data_color(rgba, true) == "#FF880080");
    // Numbers stay linear; HDR values above 1 are kept, alpha is clamped.
    const std::array<double, 3> hdr{2.5, 0.5, 0.0};
    CHECK(format_data_color(hdr, false) == "2.5;0.5;0");
    CHECK(check_data_cell(DataType::Color, format_data_color(hdr, false)).ok());
    const std::array<double, 4> a{0.123456, 1.0, 0.0, 1.7};
    CHECK(format_data_color(a, false) == "0.1235;1;0;1");
    CHECK(check_data_cell(DataType::Rgba, format_data_color(a, false)).ok());
    CHECK(format_data_color(hdr, true) == "#FFBC00"); // hex clamps to the display range
    // sRGB conversion helpers are inverses.
    for (double x : {0.0, 0.002, 0.2, 0.5, 1.0}) CHECK(data_color_from_srgb(data_color_to_srgb(x)) == doctest::Approx(x));
    CHECK(data_color_to_srgb(-1.0) == 0.0);
    CHECK(data_color_to_srgb(std::nan("")) == 0.0);
}

TEST_CASE("data table: ~ is an explicitly empty cell that does not inherit (ADR-1590)") {
    const DataTable t = parse_ok("id,parent:base,name,damage:int,speed:number,tags:list,icon:asset\n"
                                 "sword,,Sword,10,1.5,melee,icons/sword.png\n"
                                 "stick,sword,Stick,~,,~,~\n"
                                 "twig,stick,,,,,\n");
    CHECK(t.problems().empty()); // ~ passes the int, list and asset checks
    const std::size_t name = t.column("name"), damage = t.column("damage"), speed = t.column("speed"),
                      tags = t.column("tags"), icon = t.column("icon");
    CHECK(std::get<std::int64_t>(t.value(1, damage)) == 0);
    CHECK(std::get<double>(t.value(1, speed)) == doctest::Approx(1.5)); // empty still inherits
    CHECK(std::get<std::vector<std::string>>(t.value(1, tags)).empty());
    CHECK(std::get<std::string>(t.value(1, icon)).empty());
    CHECK(t.source_row(1, damage) == 1);
    // A row based on it inherits the explicit emptiness, not the grandparent's value.
    CHECK(std::get<std::int64_t>(t.value(2, damage)) == 0);
    CHECK(std::get<std::vector<std::string>>(t.value(2, tags)).empty());
    CHECK(std::get<std::string>(t.value(2, name)) == "Stick");
    CHECK(t.source_row(2, damage) == 1);
    CHECK(parse_ok(write_data_table(t)) == t);

    // Without a base column ~ is ordinary text, and still a bad int.
    const DataTable plain = parse_ok("id,label,count:int\nrow,~,1\n");
    CHECK(std::get<std::string>(plain.value(0, 1)) == "~");
    DataTable bad = plain;
    bad.rows[0].cells[2] = "~";
    CHECK(bad.problems().size() == 1u);
}

TEST_CASE("data table: \\~ writes a literal ~ in tables with a base column (ADR-1597)") {
    const DataTable t = parse_ok("id,parent:base,name,tags:list\n"
                                 "a,,\\~,x\n"
                                 "b,a,,\\~\n");
    CHECK(t.problems().empty());
    CHECK(std::get<std::string>(t.value(0, 2)) == "~");
    CHECK(std::get<std::string>(t.value(1, 2)) == "~"); // inherited like any value
    CHECK(std::get<std::vector<std::string>>(t.value(1, 3)) == std::vector<std::string>{"~"});
    CHECK(parse_ok(write_data_table(t)) == t);
    // A bad value is still bad once unescaped.
    DataTable bad = parse_ok("id,parent:base,count:int\nrow,,1\n");
    bad.rows[0].cells[2] = "\\~";
    CHECK(bad.problems().size() == 1u);
    // Without a base column \~ is ordinary text.
    const DataTable plain = parse_ok("id,label\nrow,\\~\n");
    CHECK(std::get<std::string>(plain.value(0, 1)) == "\\~");
}
