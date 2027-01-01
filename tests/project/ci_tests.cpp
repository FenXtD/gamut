// SPDX-License-Identifier: Apache-2.0
// CI recipes for game projects (ADR-0604).
#include "doctest.h"
#include "gamut/core/fs.hpp"
#include "gamut/core/hash.hpp"
#include "gamut/project/ci.hpp"
#include "gamut/project/vcs.hpp"

#include <filesystem>
#include <ostream>

using namespace gamut;
using namespace gamut::project;
namespace sfs = std::filesystem;

namespace {
sfs::path fresh_dir(const char* tag) {
    const sfs::path p = sfs::temp_directory_path() / (std::string("gamut_ci_") + tag + "_" + Uuid::generate().to_string().substr(0, 8));
    sfs::create_directories(p);
    return p;
}
bool has(const std::string& s, std::string_view part) { return s.find(part) != std::string::npos; }
} // namespace

TEST_CASE("ci: GitHub workflow runs import, check, simulate, tests and export") {
    CiOptions o;
    o.engine_ref = "a4cc3b19";
    o.project_dir = "games/arena";
    o.artifact = "arena";
    o.simulate_frames = 300;
    auto t = ci_recipe_text(o);
    REQUIRE(t);
    CHECK(has(*t, "GAMUT_REF: a4cc3b19"));
    CHECK(has(*t, "GAME: game/games/arena"));
    CHECK(has(*t, "--target gamut_cli"));
    CHECK(has(*t, "gamut import \"$GAME\""));
    CHECK(has(*t, "gamut check \"$GAME\""));
    CHECK(has(*t, "simulate \"$GAME\" --frames 300"));
    CHECK(has(*t, "gamut test \"$GAME\" --junit test-results/junit.xml"));
    CHECK(has(*t, "name: arena-test-results"));
    CHECK(has(*t, "if: always()"));
    CHECK(has(*t, "export \"$GAME\" --out export/arena"));
    CHECK(has(*t, "name: arena-linux"));
    CHECK(has(*t, "actions/cache@v4"));
    CHECK_FALSE(has(*t, "\t"));

    o.simulate_frames = 0;
    o.export_game = false;
    t = ci_recipe_text(o);
    REQUIRE(t);
    CHECK_FALSE(has(*t, "--frames"));
    CHECK_FALSE(has(*t, "name: arena-linux")); // no export artifact, test results only
    CHECK(has(*t, "gamut check"));
}

TEST_CASE("ci: GitLab recipe and option checks") {
    CiOptions o;
    o.provider = CiProvider::GitLab;
    auto t = ci_recipe_text(o);
    REQUIRE(t);
    CHECK(has(*t, "image: ubuntu:24.04"));
    CHECK(has(*t, "/opt/gamut/build/bin/gamut check \"$GAME\""));
    CHECK(has(*t, "paths: [export/game]"));
    CHECK(has(*t, "junit: test-results/junit.xml"));
    CHECK(ci_recipe_path(CiProvider::GitLab) == ".gitlab-ci.yml");
    CHECK(ci_recipe_path(CiProvider::GitHub) == ".github/workflows/gamut.yml");
    CHECK(parse_ci_provider("gitlab").value() == CiProvider::GitLab);
    CHECK_FALSE(parse_ci_provider("jenkins"));

    for (const char* bad : {"main; rm -rf /", "$(whoami)", "-x", "a b", "x\ny"}) {
        CiOptions b;
        b.engine_ref = bad;
        CHECK_FALSE(ci_recipe_text(b));
    }
    CiOptions up;
    up.project_dir = "../outside";
    CHECK_FALSE(ci_recipe_text(up));
    CiOptions quote;
    quote.engine_repo = "https://example.com/\"x";
    CHECK_FALSE(ci_recipe_text(quote));

    CHECK(ci_artifact_name("My Great Game!") == "my-great-game");
    CHECK(ci_artifact_name("***") == "game");
}

TEST_CASE("ci: write_ci_recipe keeps existing files unless forced") {
    const sfs::path dir = fresh_dir("write");
    CiOptions o;
    auto w = write_ci_recipe(dir, o);
    REQUIRE(w);
    CHECK(w->written);
    CHECK(sfs::exists(dir / ".github/workflows/gamut.yml"));
    const auto text = fs::read_text(dir / ".github/workflows/gamut.yml");
    REQUIRE(text);
    if (!w->in_git) CHECK(has(*text, "GAME: game/."));

    REQUIRE(fs::write_text_atomic(dir / ".github/workflows/gamut.yml", "mine"));
    w = write_ci_recipe(dir, o);
    REQUIRE(w);
    CHECK_FALSE(w->written);
    CHECK(fs::read_text(dir / ".github/workflows/gamut.yml").value() == "mine");
    w = write_ci_recipe(dir, o, true);
    REQUIRE(w);
    CHECK(w->written);
    CHECK(fs::read_text(dir / ".github/workflows/gamut.yml").value() != "mine");
    CHECK_FALSE(write_ci_recipe(dir / "missing", o));
    sfs::remove_all(dir);
}

TEST_CASE("ci: a project inside a git repository gets its folder from git") {
    const sfs::path repo = fresh_dir("repo");
    auto init = run_git(repo, {"init", "-q"});
    if (!init || !init->ok()) {
        sfs::remove_all(repo);
        return; // no git on PATH
    }
    sfs::create_directories(repo / "games" / "arena");
    auto w = write_ci_recipe(repo / "games" / "arena", CiOptions{});
    REQUIRE(w);
    CHECK(w->in_git);
    CHECK(w->project_dir == "games/arena");
    CHECK(sfs::exists(repo / ".github/workflows/gamut.yml"));
    CHECK(has(fs::read_text(repo / ".github/workflows/gamut.yml").value(), "GAME: game/games/arena"));
    sfs::remove_all(repo);
}
