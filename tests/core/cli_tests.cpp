// SPDX-License-Identifier: Apache-2.0
#include "doctest.h"
#include "gamut/core/cli.hpp"

#include <ostream> // doctest prints std::string_view through it (MSVC 14.52)

using namespace gamut;

TEST_CASE("cli: options, flags and positionals") {
    cli::Parser p("gamut", "test");
    p.flag("headless", "no window").option("frames", "frame count", "10").positional("project", "path", true);
    REQUIRE(p.parse(std::vector<std::string>{"--headless", "game/project.gamut", "--frames=42", "rest"}).ok());
    CHECK(p.has("headless"));
    CHECK(p.get("project") == "game/project.gamut");
    CHECK(p.get_number("frames", 0) == 42);
    CHECK(p.extra().size() == 1);
    CHECK(p.help().find("--frames") != std::string::npos);
}

TEST_CASE("cli: defaults and errors") {
    cli::Parser p("gamut");
    p.option("frames", "count", "10").positional("project", "path", true);
    CHECK_FALSE(p.parse(std::vector<std::string>{}).ok());
    cli::Parser q("gamut");
    q.option("frames", "count", "10");
    REQUIRE(q.parse(std::vector<std::string>{}).ok());
    CHECK(q.get("frames") == "10");
    cli::Parser r("gamut");
    r.option("frames", "count");
    CHECK_FALSE(r.parse(std::vector<std::string>{"--unknown"}).ok());
    CHECK_FALSE(r.parse(std::vector<std::string>{"--frames"}).ok());
}

TEST_CASE("cli: --help and -h are built in") {
    cli::Parser p("gamut_editor");
    p.option("frames", "count").positional("project", "path", true);
    REQUIRE(p.parse(std::vector<std::string>{"--help"}).ok()); // missing <project> is fine when asking for help
    CHECK(p.help_requested());
    CHECK(p.help().find("--help") != std::string::npos);
    cli::Parser q("gamut_editor");
    REQUIRE(q.parse(std::vector<std::string>{"-h"}).ok());
    CHECK(q.help_requested());
    cli::Parser r("gamut_editor");
    REQUIRE(r.parse(std::vector<std::string>{}).ok());
    CHECK_FALSE(r.help_requested());
    cli::Parser own("tool"); // a program that declares --help keeps it
    own.flag("help", "custom");
    REQUIRE(own.parse(std::vector<std::string>{"--help"}).ok());
    CHECK(own.has("help"));
    CHECK_FALSE(own.help_requested());
}

TEST_CASE("cli: get_number takes only a whole, finite number") {
    for (const char* bad : {"30x", "0x10", "nan", "inf", "-inf", "1e999", " 5", "abc"}) {
        cli::Parser p("gamut");
        p.option("n", "number");
        REQUIRE(p.parse(std::vector<std::string>{"--n", bad}).ok());
        CHECK_MESSAGE(p.get_number("n", -7) == -7, bad);
    }
    cli::Parser p("gamut");
    p.option("n", "number");
    REQUIRE(p.parse(std::vector<std::string>{"--n=-2.5e1"}).ok());
    CHECK(p.get_number("n", 0) == -25);
}
