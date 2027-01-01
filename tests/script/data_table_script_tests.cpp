// SPDX-License-Identifier: Apache-2.0
// The `data` script API over data tables on disk (ADR-1153).
#include "gamut/script/script.hpp"

#include "doctest.h"

#include <chrono>
#include <filesystem>
#include <fstream>
#include <ostream>
#include <string>

using namespace gamut;

namespace {

struct DataDir {
    std::filesystem::path path;
    DataDir() {
        path = std::filesystem::temp_directory_path() / ("gamut_data_" + Uuid::generate().to_string().substr(0, 8));
        std::filesystem::create_directories(path / "data");
    }
    ~DataDir() {
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
    }
    void write(const std::string& rel, const std::string& text) const {
        const auto p = path / rel;
        std::filesystem::create_directories(p.parent_path());
        std::ofstream(p, std::ios::binary) << text;
    }
};

std::unique_ptr<script::ScriptHost> host_for(const DataDir& d) {
    script::HostOptions o;
    o.assets_root = d.path;
    auto h = script::ScriptHost::create(o);
    REQUIRE(h.ok());
    return std::move(h).value();
}

std::string eval_str(script::ScriptHost& h, const char* src) {
    auto r = h.eval(src);
    REQUIRE_MESSAGE(r.ok(), (r.ok() ? "" : r.error().message));
    return r->as_string_or("<not a string>");
}

std::string eval_error(script::ScriptHost& h, const char* src) {
    auto r = h.eval(src);
    REQUIRE_FALSE(r.ok());
    return r.error().message;
}

} // namespace

TEST_CASE("script: data API reads rows by key with typed values") {
    DataDir d;
    d.write("data/items.vtable", "id,name,damage:int,speed:number,two_handed:bool,icon:asset\n"
                                 "sword,Short Sword,12,1.5,false,textures/sword.png\n"
                                 "axe,\"Battle Axe\",20,0.75,true,\n");
    auto host = host_for(d);
    CHECK(eval_str(*host, "local r = data.get('data/items', 'sword') return r.name .. ':' .. r.damage .. ':' .. r.speed .. ':' .. tostring(r.two_handed) .. ':' .. r.icon") ==
          "Short Sword:12:1.5:false:textures/sword.png");
    CHECK(eval_str(*host, "local r = data.get('data/items.vtable', 'axe') return r.id .. tostring(r.two_handed) .. tostring(r.icon)") == "axetruenil");
    CHECK(eval_str(*host, "return tostring(data.get('data/items', 'bow'))") == "nil");
    CHECK(eval_str(*host, "return table.concat(data.keys('data/items'), ',')") == "sword,axe");
    CHECK(eval_str(*host, "local n = 0 for _, r in data.rows('data/items') do n += r.damage end return tostring(n)") == "32");
    CHECK(eval_str(*host, "local c = data.columns('data/items') return #c .. c[1].name .. c[3].type .. c[6].type") == "6idintasset");
    CHECK(eval_str(*host, "return type(data.get('data/items', 'sword').damage)") == "number");
}

TEST_CASE("script: data API errors name the file and reload edits") {
    DataDir d;
    d.write("data/bad.vtable", "id,hp:int\na,ten\n");
    d.write("data/live.vtable", "id,hp:int\na,1\n");
    auto host = host_for(d);
    CHECK(eval_error(*host, "return data.get('data/bad', 'a')").find("data/bad.vtable:2: hp expects a whole number") != std::string::npos);
    CHECK(eval_error(*host, "return data.rows('data/missing')").find("data/missing.vtable") != std::string::npos);
    CHECK(eval_error(*host, "return data.keys('../outside')").find("outside") != std::string::npos);
    CHECK(eval_str(*host, "return tostring(data.get('data/live', 'a').hp)") == "1");
    d.write("data/live.vtable", "id,hp:int\na,7\nb,2\n");
    std::filesystem::last_write_time(d.path / "data/live.vtable", std::filesystem::file_time_type::clock::now() + std::chrono::seconds(5));
    CHECK(eval_str(*host, "return data.get('data/live', 'a').hp .. #data.keys('data/live')") == "72");
}

TEST_CASE("script: data API gives vectors for vec2, vec3 and color cells and arrays for list cells (ADR-1358)") {
    DataDir d;
    d.write("data/spawns.vtable", "id,at:vec3,size:vec2,tint:color,tags:list\n"
                                  "gate,1;2;3,4;5,#FF0000,\"boss; night\"\n"
                                  "yard,,,0.5;0.25;0,\n");
    auto host = host_for(d);
    CHECK(eval_str(*host, "local r = data.get('data/spawns', 'gate') return typeof(r.at) .. ':' .. r.at.x .. ',' .. r.at.y .. ',' .. r.at.z") ==
          "vector:1,2,3");
    CHECK(eval_str(*host, "local r = data.get('data/spawns', 'gate') return r.size.x .. ',' .. r.size.y .. ',' .. r.size.z") == "4,5,0");
    CHECK(eval_str(*host, "local r = data.get('data/spawns', 'gate') return r.tint.x .. ',' .. r.tint.y") == "1,0");
    CHECK(eval_str(*host, "local r = data.get('data/spawns', 'gate') return #r.tags .. table.concat(r.tags, '|')") == "2boss|night");
    CHECK(eval_str(*host, "local r = data.get('data/spawns', 'yard') return r.at.x .. ',' .. #r.tags .. ',' .. r.tint.y") == "0,0,0.25");
    CHECK(eval_str(*host, "local c = data.columns('data/spawns') return c[2].type .. c[3].type .. c[4].type .. c[5].type") == "vec3vec2colorlist");
}

TEST_CASE("script: data API gives rgba cells as a colour vector and an alpha (ADR-1441)") {
    DataDir d;
    d.write("data/fx.vtable", "id,glow:rgba\n"
                              "lamp,1;0.5;0;0.25\n"
                              "dark,\n");
    auto host = host_for(d);
    CHECK(eval_str(*host, "local g = data.get('data/fx', 'lamp').glow return typeof(g.color) .. ':' .. g.color.x .. ',' .. g.color.y .. ':' .. g.alpha") ==
          "vector:1,0.5:0.25");
    CHECK(eval_str(*host, "local g = data.get('data/fx', 'dark').glow return g.color.x .. ',' .. g.alpha") == "0,0");
    CHECK(eval_str(*host, "return data.columns('data/fx')[2].type") == "rgba");
}

TEST_CASE("script: data API gives arrays of vectors for vec2_list and vec3_list cells (ADR-1445)") {
    DataDir d;
    d.write("data/routes.vtable", "id,path:vec3_list,area:vec2_list\n"
                                  "patrol,0;0;0 | 10;0;0 | 10;0;10,1;2\n"
                                  "idle,,\n");
    auto host = host_for(d);
    CHECK(eval_str(*host, "local r = data.get('data/routes', 'patrol') return #r.path .. ':' .. typeof(r.path[2]) .. ':' .. r.path[3].x .. ',' .. r.path[3].z") ==
          "3:vector:10,10");
    CHECK(eval_str(*host, "local r = data.get('data/routes', 'patrol') return #r.area .. ':' .. r.area[1].x .. ',' .. r.area[1].y .. ',' .. r.area[1].z") ==
          "1:1,2,0");
    CHECK(eval_str(*host, "local r = data.get('data/routes', 'idle') return #r.path .. ',' .. #r.area") == "0,0");
    CHECK(eval_str(*host, "local c = data.columns('data/routes') return c[2].type .. ' ' .. c[3].type") == "vec3_list vec2_list");
}

TEST_CASE("script: data API gives arrays for color_list and rgba_list cells (ADR-1576)") {
    DataDir d;
    d.write("data/fx.vtable", "id,flame:color_list,fade:rgba_list\n"
                              "fire,1;0;0 | 1;0.5;0 | 1;1;0,1;1;1;1 | 1;1;1;0.25\n"
                              "none,,\n");
    auto host = host_for(d);
    CHECK(eval_str(*host, "local r = data.get('data/fx', 'fire') return #r.flame .. ':' .. typeof(r.flame[2]) .. ':' .. r.flame[2].y") == "3:vector:0.5");
    CHECK(eval_str(*host, "local r = data.get('data/fx', 'fire') return #r.fade .. ':' .. typeof(r.fade[2].color) .. ':' .. r.fade[2].alpha") ==
          "2:vector:0.25");
    CHECK(eval_str(*host, "local r = data.get('data/fx', 'none') return #r.flame .. ',' .. #r.fade") == "0,0");
    CHECK(eval_str(*host, "local c = data.columns('data/fx') return c[2].type .. ' ' .. c[3].type") == "color_list rgba_list");
    // Each read is a fresh copy, down to the {color, alpha} entries.
    CHECK(eval_str(*host, "local a = data.get('data/fx', 'fire') a.fade[1].alpha = 0 return data.get('data/fx', 'fire').fade[1].alpha .. ''") == "1");
}

TEST_CASE("script: data API rows inherit from their base row (ADR-1449)") {
    DataDir d;
    d.write("data/weapons.vtable", "id,parent:base,name,damage:int,speed:number\n"
                                   "sword,,Sword,10,1.5\n"
                                   "fire_sword,sword,Fire Sword,14,\n");
    auto host = host_for(d);
    CHECK(eval_str(*host, "local r = data.get('data/weapons', 'fire_sword') return r.name .. ':' .. r.damage .. ':' .. r.speed .. ':' .. r.parent") ==
          "Fire Sword:14:1.5:sword");
    CHECK(eval_str(*host, "local r = data.get('data/weapons', 'sword') return tostring(r.parent) .. ':' .. r.speed") == "nil:1.5");
    CHECK(eval_str(*host, "local rows = data.rows('data/weapons') return rows[2].speed .. ''") == "1.5");
    CHECK(eval_str(*host, "local c = data.columns('data/weapons') return c[2].type") == "base");
}

TEST_CASE("script: data API reads ~ cells as empty instead of inherited (ADR-1590)") {
    DataDir d;
    d.write("data/weapons.vtable", "id,parent:base,name,damage:int,icon:asset\n"
                                   "sword,,Sword,10,icons/sword.png\n"
                                   "stick,sword,Stick,~,~\n");
    auto host = host_for(d);
    CHECK(eval_str(*host, "local r = data.get('data/weapons', 'stick') return r.damage .. ':' .. tostring(r.icon)") == "0:nil");
}

TEST_CASE("script: data API gives arrays of numbers for numbers cells (ADR-1372)") {
    DataDir d;
    d.write("data/levels.vtable", "id,xp:numbers\n"
                                  "warrior,0;100;250.5\n"
                                  "novice,\n");
    auto host = host_for(d);
    CHECK(eval_str(*host, "local r = data.get('data/levels', 'warrior') return #r.xp .. ':' .. type(r.xp[3]) .. ':' .. (r.xp[2] + r.xp[3])") ==
          "3:number:350.5");
    CHECK(eval_str(*host, "return tostring(#data.get('data/levels', 'novice').xp)") == "0");
    CHECK(eval_str(*host, "return data.columns('data/levels')[2].type") == "numbers");
}

TEST_CASE("script: data API rows are built once and handed out as independent copies (ADR-1460)") {
    DataDir d;
    d.write("data/units.vtable", "id,hp:int,name,tags:list,xp:numbers,tint:rgba,path:vec2_list,at:vec3\n"
                                 "orc,30,Orc,\"green; big\",1;2;3,#FF000080,0;0 | 4;2,1;2;3\n"
                                 "elf,12,Elf,tall,5,#00FF00FF,,0;0;1\n");
    auto host = host_for(d);
    // Changing every kind of value in one copy, nested tables included, leaves the next copy alone.
    CHECK(eval_str(*host, "local r = data.get('data/units', 'orc') r.hp = 0 r.name = 'x' r.tags[1] = 'red' table.insert(r.xp, 9) "
                          "r.tint.alpha = 1 r.path[1] = vector.create(9, 9, 0) r.extra = true "
                          "local s = data.get('data/units', 'orc') "
                          "return s.hp .. s.name .. s.tags[1] .. #s.xp .. string.format('%.2f', s.tint.alpha) .. s.path[1].x .. tostring(s.extra)") ==
          "30Orcgreen30.500nil");
    // Two copies are different tables with the same contents; rows() copies too.
    CHECK(eval_str(*host, "local a, b = data.get('data/units', 'elf'), data.get('data/units', 'elf') "
                          "return tostring(rawequal(a, b)) .. tostring(rawequal(a.tags, b.tags)) .. tostring(rawequal(a.tint, b.tint)) .. a.tags[1] .. b.at.z") ==
          "falsefalsefalsetall1");
    CHECK(eval_str(*host, "local rows = data.rows('data/units') rows[1].tags[1] = 'gone' return data.rows('data/units')[1].tags[1] .. #rows") ==
          "green2");
    // An edited file replaces the cached rows, including a new row count.
    d.write("data/units.vtable", "id,hp:int,name,tags:list\nimp,3,Imp,small\norc,40,Orc,\nelf,15,Elf,\n");
    std::filesystem::last_write_time(d.path / "data/units.vtable", std::filesystem::file_time_type::clock::now() + std::chrono::seconds(5));
    CHECK(eval_str(*host, "local r = data.get('data/units', 'orc') return r.hp .. #r.tags .. tostring(r.xp) .. #data.rows('data/units') .. data.rows('data/units')[1].name") ==
          "400nil3Imp");
    // Reading the same row many times stays cheap (timing reported, not asserted).
    const auto t0 = std::chrono::steady_clock::now();
    CHECK(eval_str(*host, "local n = 0 for i = 1, 20000 do n += data.get('data/units', 'orc').hp end return tostring(n)") == "800000");
    const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    MESSAGE("20000 data.get calls: " << ms << " ms");
}

TEST_CASE("script: data.peek hands out the shared read-only row and data.value one cell (ADR-1604)") {
    DataDir d;
    d.write("data/units.vtable", "id,hp:int,name,tags:list,tint:rgba,marks:rgba_list,icon:asset\n"
                                 "orc,30,Orc,\"green; big\",#FF000080,#FF0000FF | #00FF0080,\n"
                                 "elf,12,Elf,tall,#00FF00FF,,\n");
    auto host = host_for(d);
    // The same table every time, with the same contents as data.get.
    CHECK(eval_str(*host, "local a, b = data.peek('data/units', 'orc'), data.peek('data/units', 'orc') "
                          "return tostring(rawequal(a, b)) .. a.hp .. a.name .. a.tags[2] .. string.format('%.2f', a.tint.alpha) .. "
                          "string.format('%.2f', a.marks[2].alpha) .. tostring(a.icon) .. tostring(data.peek('data/units', 'none'))") ==
          "true30Orcbig0.500.50nilnil");
    // Frozen all the way down: writes raise errors and change nothing.
    for (const char* write : {"data.peek('data/units', 'orc').hp = 0", "data.peek('data/units', 'orc').tags[1] = 'x'",
                              "data.peek('data/units', 'orc').tint.alpha = 1", "data.peek('data/units', 'orc').marks[1].alpha = 0",
                              "data.value('data/units', 'orc', 'tags')[1] = 'x'"})
        CHECK_FALSE(host->eval(write).ok());
    CHECK(eval_str(*host, "local r = data.peek('data/units', 'orc') return r.hp .. r.tags[1] .. string.format('%.2f', r.marks[1].alpha)") ==
          "30green1.00");
    // data.get still hands out writable copies of the shared row.
    CHECK(eval_str(*host, "local r = data.get('data/units', 'orc') r.hp = 1 r.tags[1] = 'red' r.marks[1].alpha = 0 "
                          "return r.hp .. r.tags[1] .. tostring(rawequal(r, data.peek('data/units', 'orc'))) .. data.peek('data/units', 'orc').tags[1]") ==
          "1redfalsegreen");
    // data.value: one cell; nil for an unknown key or an empty asset; an unknown column is an error.
    CHECK(eval_str(*host, "return data.value('data/units', 'elf', 'hp') .. data.value('data/units', 'elf', 'tags')[1] .. "
                          "tostring(data.value('data/units', 'none', 'hp')) .. tostring(data.value('data/units', 'orc', 'icon'))") ==
          "12tallnilnil");
    CHECK(eval_error(*host, "return data.value('data/units', 'orc', 'mana')").find("no column 'mana'") != std::string::npos);
    // An edited file gives a new shared row.
    CHECK(eval_str(*host, "return tostring(data.peek('data/units', 'orc').hp)") == "30");
    d.write("data/units.vtable", "id,hp:int,name\norc,40,Orc\n");
    std::filesystem::last_write_time(d.path / "data/units.vtable", std::filesystem::file_time_type::clock::now() + std::chrono::seconds(5));
    CHECK(eval_str(*host, "local r = data.peek('data/units', 'orc') return r.hp .. tostring(r.tags)") == "40nil");
    const auto t0 = std::chrono::steady_clock::now();
    CHECK(eval_str(*host, "local n = 0 for i = 1, 20000 do n += data.peek('data/units', 'orc').hp + data.value('data/units', 'orc', 'hp') end return tostring(n)") ==
          "1600000");
    MESSAGE("20000 data.peek + data.value calls: " << std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count() << " ms");
}
