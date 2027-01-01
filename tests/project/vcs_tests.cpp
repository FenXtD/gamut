// SPDX-License-Identifier: Apache-2.0
// Version-control helpers (ADR-0578 attributes, ADR-0580 status/commit/pull/discard).
#include "doctest.h"
#include "gamut/core/fs.hpp"
#include "gamut/core/process.hpp"
#include "gamut/core/hash.hpp"
#include "gamut/project/vcs.hpp"

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <ostream>

using namespace gamut;
using namespace gamut::project;
namespace sfs = std::filesystem;

namespace {
sfs::path fresh(const char* tag) {
    const sfs::path p = sfs::temp_directory_path() / (std::string("gamut_vcs_") + tag + "_" + Uuid::generate().to_string().substr(0, 8));
    sfs::create_directories(p);
    return p;
}
const VcsFile* find(const VcsStatus& st, std::string_view path) {
    const auto it = std::find_if(st.files.begin(), st.files.end(), [&](const VcsFile& f) { return f.path == path; });
    return it == st.files.end() ? nullptr : &*it;
}
void git_ok(const sfs::path& dir, const std::vector<std::string>& args) {
    auto r = run_git(dir, args);
    REQUIRE(r);
    INFO(r->output);
    REQUIRE(r->ok());
}
} // namespace

TEST_CASE("vcs: .gitattributes block is added once and keeps other lines") {
    const sfs::path dir = fresh("attr");
    REQUIRE(fs::write_text_atomic(dir / ".gitattributes", "*.png binary\n"));
    auto first = ensure_gitattributes(dir);
    REQUIRE(first);
    CHECK(*first);
    auto again = ensure_gitattributes(dir);
    REQUIRE(again);
    CHECK_FALSE(*again);
    auto text = fs::read_text(dir / ".gitattributes");
    REQUIRE(text);
    CHECK(text->starts_with("*.png binary\n"));
    CHECK(text->find("*.vscene merge=gamut") != std::string::npos);
    CHECK(merge_driver_command("/opt/gamut/gamut").find("merge %O %A %B") != std::string::npos);
    sfs::remove_all(dir);
}

TEST_CASE("vcs: porcelain status parsing (branch header, renames, quoting, conflicts)") {
    const VcsStatus st = parse_git_status("## main...origin/main [ahead 2, behind 1]\n"
                                          " M scenes/main.vscene\n"
                                          "A  scripts/new.luau\n"
                                          "R  old.vmat -> materials/new.vmat\n"
                                          "?? \"assets/caf\\303\\251 \\\"x\\\".png\"\n"
                                          "UU scenes/level.vscene\n"
                                          " D gone.txt\n");
    CHECK(st.repository);
    CHECK(st.branch == "main");
    CHECK(st.upstream == "origin/main");
    CHECK(st.ahead == 2);
    CHECK(st.behind == 1);
    REQUIRE(st.files.size() == 6);
    CHECK(st.files[0].change == VcsChange::Modified);
    CHECK_FALSE(st.files[0].staged());
    CHECK(st.files[1].change == VcsChange::Added);
    CHECK(st.files[1].staged());
    CHECK(st.files[2].change == VcsChange::Renamed);
    CHECK(st.files[2].from == "old.vmat");
    CHECK(st.files[2].path == "materials/new.vmat");
    CHECK(st.files[3].change == VcsChange::Untracked);
    CHECK(st.files[3].path == "assets/caf\xc3\xa9 \"x\".png");
    CHECK(st.files[4].change == VcsChange::Conflicted);
    CHECK(st.files[5].change == VcsChange::Deleted);
    CHECK(std::string(to_string(VcsChange::Untracked)) == "new");

    const VcsStatus fresh_repo = parse_git_status("## No commits yet on main\n?? a.txt\n");
    CHECK(fresh_repo.no_commits);
    CHECK(fresh_repo.branch == "main");
    CHECK(parse_git_status("## HEAD (no branch)\n").branch.empty());
}

TEST_CASE("vcs: init, status, commit, head text, discard and pull against a real git") {
    if (!process::find_executable("git")) {
        MESSAGE("git not on PATH; skipped");
        return;
    }
    const sfs::path remote = fresh("remote");
    const sfs::path dir = fresh("work");
    // Outside a repository: not an error.
    auto none = vcs_status(dir);
    REQUIRE(none);
    CHECK(none->git_found);
    CHECK_FALSE(none->repository);

    REQUIRE(vcs_init(dir, "/usr/bin/gamut"));
    git_ok(dir, {"config", "user.name", "Gamut Test"});
    git_ok(dir, {"config", "user.email", "test@example.invalid"});
    git_ok(dir, {"config", "commit.gpgsign", "false"});
    git_ok(dir, {"config", "core.autocrlf", "false"}); // Git for Windows defaults to CRLF checkouts
    auto driver = run_git(dir, {"config", "merge.gamut.driver"});
    REQUIRE(driver);
    CHECK(driver->output.find("merge %O %A %B") != std::string::npos);

    REQUIRE(fs::write_text_atomic(dir / "main.vscene", "{\"format\":\"gamut.scene\",\"entities\":[]}\n"));
    auto st = vcs_status(dir);
    REQUIRE(st);
    CHECK(st->repository);
    CHECK(st->no_commits);
    REQUIRE(find(*st, "main.vscene"));
    CHECK(find(*st, "main.vscene")->change == VcsChange::Untracked);
    CHECK(find(*st, ".gitattributes"));
    CHECK_FALSE(vcs_head_text(dir, "main.vscene"));

    CHECK_FALSE(vcs_commit(dir, "   "));
    CHECK_FALSE(vcs_commit(dir, "x", {"../escape"}));
    auto first = vcs_commit(dir, "First scene");
    REQUIRE(first);
    CHECK_FALSE(first->empty());
    st = vcs_status(dir);
    REQUIRE(st);
    CHECK(st->files.empty());
    CHECK_FALSE(st->no_commits);
    auto head = vcs_head_text(dir, "main.vscene");
    REQUIRE(head);
    CHECK(head->find("gamut.scene") != std::string::npos);

    // Commit only the chosen file; the other stays changed.
    REQUIRE(fs::write_text_atomic(dir / "main.vscene", "{\"format\":\"gamut.scene\",\"entities\":[{\"uuid\":\"a\",\"name\":\"Hero\"}]}\n"));
    REQUIRE(fs::write_text_atomic(dir / "notes.txt", "todo\n"));
    st = vcs_status(dir);
    REQUIRE(st);
    REQUIRE(find(*st, "main.vscene"));
    CHECK(find(*st, "main.vscene")->change == VcsChange::Modified);
    REQUIRE(vcs_commit(dir, "Add hero", {"main.vscene"}));
    st = vcs_status(dir);
    REQUIRE(st);
    CHECK_FALSE(find(*st, "main.vscene"));
    CHECK(find(*st, "notes.txt"));

    // Discard puts tracked files back and deletes new ones.
    REQUIRE(fs::write_text_atomic(dir / "main.vscene", "broken"));
    REQUIRE(vcs_discard(dir, {"main.vscene", "notes.txt"}));
    CHECK_FALSE(sfs::exists(dir / "notes.txt"));
    auto restored = fs::read_text(dir / "main.vscene");
    REQUIRE(restored);
    CHECK(restored->find("Hero") != std::string::npos);
    CHECK_FALSE(vcs_discard(dir, {"--force"}));

    // Pull: up to date, then fast-forward from a second clone.
    git_ok(remote, {"init", "--bare", "-q"});
    git_ok(dir, {"remote", "add", "origin", remote.string()});
    auto branch = run_git(dir, {"rev-parse", "--abbrev-ref", "HEAD"});
    REQUIRE(branch);
    std::string b = branch->output;
    while (!b.empty() && (b.back() == '\n' || b.back() == '\r')) b.pop_back();
    git_ok(dir, {"push", "-q", "-u", "origin", b});
    st = vcs_status(dir);
    REQUIRE(st);
    CHECK(st->upstream == "origin/" + b);
    CHECK(vcs_pull(dir));

    const sfs::path other = fresh("other");
    git_ok(other, {"clone", "-q", remote.string(), "c"});
    const sfs::path clone = other / "c";
    git_ok(clone, {"config", "user.name", "Other"});
    git_ok(clone, {"config", "user.email", "other@example.invalid"});
    git_ok(clone, {"config", "commit.gpgsign", "false"});
    git_ok(clone, {"config", "core.autocrlf", "false"}); // Git for Windows defaults to CRLF checkouts
    REQUIRE(fs::write_text_atomic(clone / "level2.vscene", "{}\n"));
    REQUIRE(vcs_commit(clone, "Level 2"));
    git_ok(clone, {"push", "-q"});
    git_ok(dir, {"fetch", "-q"});
    st = vcs_status(dir);
    REQUIRE(st);
    CHECK(st->behind == 1);
    auto pulled = vcs_pull(dir);
    REQUIRE(pulled);
    CHECK(sfs::exists(dir / "level2.vscene"));

    // Diverged: refused with advice, nothing changes.
    REQUIRE(fs::write_text_atomic(clone / "a.txt", "a\n"));
    REQUIRE(vcs_commit(clone, "A"));
    git_ok(clone, {"push", "-q"});
    REQUIRE(fs::write_text_atomic(dir / "b.txt", "b\n"));
    REQUIRE(vcs_commit(dir, "B"));
    auto diverged = vcs_pull(dir);
    REQUIRE_FALSE(diverged);
    CHECK(diverged.error().code == ErrorCode::Unsupported);
    CHECK_FALSE(sfs::exists(dir / "a.txt"));

    std::error_code ec;
    sfs::remove_all(dir, ec);
    sfs::remove_all(remote, ec);
    sfs::remove_all(other, ec);
}

TEST_CASE("vcs: Git LFS lock lists parse from both JSON shapes (ADR-0608)") {
    const auto plain = parse_lfs_locks(R"([
        {"id":"7","path":"assets/textures/hero.png","owner":{"name":"Rafi"},"locked_at":"2026-12-22T10:00:00Z"},
        {"id":3,"path":"assets/models/car.glb","owner":{"name":"Ali"},"locked_at":"2026-12-21T09:00:00Z"},
        {"id":"9","owner":{"name":"nobody"}}, 5])");
    REQUIRE(plain.size() == 2);
    CHECK(plain[0].path == "assets/models/car.glb"); // sorted by path
    CHECK(plain[0].id == "3");                      // numeric ids become text
    CHECK(plain[1].owner == "Rafi");
    CHECK(plain[1].locked_at == "2026-12-22T10:00:00Z");
    CHECK_FALSE(plain[1].ours);

    const auto verified = parse_lfs_locks(R"({"ours":[{"id":"1","path":"b.wav","owner":{"name":"me"}}],
                                             "theirs":[{"id":"2","path":"a.png","owner":{"name":"Rafi"}}]})");
    REQUIRE(verified.size() == 2);
    CHECK(verified[0].path == "a.png");
    CHECK_FALSE(verified[0].ours);
    CHECK(verified[1].ours);
    CHECK(find_lock(verified, "b.wav") == &verified[1]);
    CHECK(find_lock(verified, "c.png") == nullptr);

    CHECK(parse_lfs_locks("").empty());
    CHECK(parse_lfs_locks("not json").empty());
    CHECK(parse_lfs_locks(R"({"locks":3})").empty());
}

TEST_CASE("vcs: LFS lock and unlock refuse unsafe paths and folders outside git (ADR-0608)") {
    const sfs::path dir = fresh("locks");
    for (const char* bad : {"", "-f", "/etc/passwd", "../x.png", "a/../../b", "a\\b.png", "a\nb"}) {
        CHECK_FALSE(vcs_lock(dir, bad));
        CHECK_FALSE(vcs_unlock(dir, bad));
    }
    if (!run_git(dir, {"--version"})) return; // no git on this machine
    CHECK_FALSE(vcs_lock(dir, "assets/hero.png"));   // not a repository
    CHECK_FALSE(vcs_locks(dir));
}

TEST_CASE("vcs: git log and unified diff parsing (ADR-1050)") {
    const std::string US(1, '\x1f'), RS(1, '\x1e');
    const auto log = parse_git_log("0123456789abcdef0123456789abcdef01234567" + US + "0123456" + US + "Rafi" + US + "2026-12-24T10:00:00+06:00" + US +
                                   "Add hero" + RS + "\n" + "89abcdef0123456789abcdef0123456789abcdef" + US + "89abcde" + US + "Ali" + US +
                                   "2026-12-23T09:00:00+00:00" + US + "Fix: a|b " + RS + "\n" + "not-a-hash" + US + "x" + US + "y" + US + "z" + US +
                                   "w" + RS + "\n");
    REQUIRE(log.size() == 2);
    CHECK(log[0].short_hash == "0123456");
    CHECK(log[0].author == "Rafi");
    CHECK(log[0].subject == "Add hero");
    CHECK(log[1].date.starts_with("2026-12-23"));
    CHECK(log[1].subject == "Fix: a|b ");
    CHECK(parse_git_log("").empty());

    const LineDiff d = parse_unified_diff("diff --git a/x.luau b/x.luau\nindex 1..2 100644\n--- a/x.luau\n+++ b/x.luau\n"
                                          "@@ -1,3 +1,3 @@\n local a = 1\n-local b = 2\n+local b = 3\n+-- new\n\\ No newline at end of file\n");
    CHECK(d.added == 2);
    CHECK(d.removed == 1);
    REQUIRE(d.lines.size() == 5);
    CHECK(d.lines[0].kind == DiffLineKind::Hunk);
    CHECK(d.lines[1].kind == DiffLineKind::Context);
    CHECK(d.lines[1].text == "local a = 1");
    CHECK(d.lines[2].kind == DiffLineKind::Removed);
    CHECK(d.lines[3].text == "local b = 3");
    CHECK(d.lines[4].text == "-- new"); // a '+' line whose text starts with '-'
    CHECK_FALSE(d.binary);
    CHECK(parse_unified_diff("diff --git a/a.png b/a.png\nBinary files a/a.png and b/a.png differ\n").binary);
    const LineDiff cut = parse_unified_diff("@@ -1 +1 @@\n-a\n+b\n", 2);
    CHECK(cut.truncated);
    CHECK(cut.lines.size() == 2);
    CHECK(cut.added == 1); // counts stay exact when lines are cut
}

TEST_CASE("vcs: push, branches, history, restore and line diffs against a real git (ADR-1050)") {
    if (!process::find_executable("git")) {
        MESSAGE("git not on PATH; skipped");
        return;
    }
    const sfs::path remote = fresh("pushremote");
    const sfs::path dir = fresh("pushwork");
    REQUIRE(vcs_init(dir, "/usr/bin/gamut"));
    git_ok(dir, {"config", "user.name", "Gamut Test"});
    git_ok(dir, {"config", "user.email", "test@example.invalid"});
    git_ok(dir, {"config", "commit.gpgsign", "false"});
    git_ok(dir, {"config", "core.autocrlf", "false"}); // Git for Windows defaults to CRLF checkouts

    // Nothing to push yet; empty history; a new file diffs as all-added lines.
    CHECK_FALSE(vcs_push(dir));
    auto empty_log = vcs_log(dir);
    REQUIRE(empty_log);
    CHECK(empty_log->empty());
    REQUIRE(fs::write_text_atomic(dir / "game.luau", "local speed = 4\nreturn speed\n"));
    auto fresh_diff = vcs_line_diff(dir, "game.luau");
    REQUIRE(fresh_diff);
    CHECK(fresh_diff->added == 2);
    CHECK(fresh_diff->removed == 0);
    REQUIRE(vcs_commit(dir, "First script"));

    // Line diff of a tracked text file against HEAD; binary files are flagged.
    REQUIRE(fs::write_text_atomic(dir / "game.luau", "local speed = 6\nreturn speed\n"));
    auto diff = vcs_line_diff(dir, "game.luau");
    REQUIRE(diff);
    CHECK(diff->added == 1);
    CHECK(diff->removed == 1);
    const auto removed = std::find_if(diff->lines.begin(), diff->lines.end(), [](const DiffLine& l) { return l.kind == DiffLineKind::Removed; });
    REQUIRE(removed != diff->lines.end());
    CHECK(removed->text == "local speed = 4");
    CHECK_FALSE(vcs_line_diff(dir, "../outside.txt"));
    {
        std::string bin("PNG\0\x01\x02", 6);
        REQUIRE(fs::write_text_atomic(dir / "icon.png", bin));
        auto b = vcs_line_diff(dir, "icon.png");
        REQUIRE(b);
        CHECK(b->binary);
        sfs::remove(dir / "icon.png");
    }
    REQUIRE(vcs_commit(dir, "Faster"));

    // History: newest first, per file, and restore an old version as a reviewable change.
    auto log = vcs_log(dir);
    REQUIRE(log);
    REQUIRE(log->size() == 2);
    CHECK((*log)[0].subject == "Faster");
    CHECK((*log)[1].subject == "First script");
    // GIT_AUTHOR_NAME in the environment wins over the repository's user.name.
    const char* env_author = std::getenv("GIT_AUTHOR_NAME");
    std::string expected_author = env_author && *env_author ? env_author : "Gamut Test";
    while (!expected_author.empty() && expected_author.back() == ' ') expected_author.pop_back(); // git trims it
    CHECK((*log)[0].author == expected_author);
    auto file_log = vcs_log(dir, 50, "game.luau");
    REQUIRE(file_log);
    CHECK(file_log->size() == 2);
    auto attr_log = vcs_log(dir, 50, ".gitattributes");
    REQUIRE(attr_log);
    CHECK(attr_log->size() == 1);
    REQUIRE(vcs_restore_file(dir, (*log)[1].hash, "game.luau"));
    auto old = fs::read_text(dir / "game.luau");
    REQUIRE(old);
    CHECK(old->find("speed = 4") != std::string::npos);
    CHECK_FALSE(vcs_restore_file(dir, "HEAD; rm -rf /", "game.luau"));
    CHECK_FALSE(vcs_restore_file(dir, (*log)[1].hash, "--force"));

    // Branches: switching is refused with tracked changes, allowed once they are committed.
    CHECK_FALSE(vcs_valid_branch_name(dir, ""));
    CHECK_FALSE(vcs_valid_branch_name(dir, "-x"));
    CHECK_FALSE(vcs_valid_branch_name(dir, "a..b"));
    CHECK_FALSE(vcs_valid_branch_name(dir, "has space"));
    CHECK(vcs_valid_branch_name(dir, "feature/hud"));
    auto start = run_git(dir, {"rev-parse", "--abbrev-ref", "HEAD"});
    REQUIRE(start);
    std::string main_branch = start->output;
    while (!main_branch.empty() && (main_branch.back() == '\n' || main_branch.back() == '\r')) main_branch.pop_back();
    REQUIRE(vcs_create_branch(dir, "feature/hud"));
    CHECK_FALSE(vcs_create_branch(dir, "feature/hud"));
    auto branches = vcs_branches(dir);
    REQUIRE(branches);
    REQUIRE(branches->size() == 2);
    CHECK((*branches)[0].name == "feature/hud");
    CHECK((*branches)[0].current);
    CHECK_FALSE(vcs_switch_branch(dir, main_branch)); // game.luau is restored but not committed
    REQUIRE(vcs_commit(dir, "Back to speed 4 on the HUD branch"));
    REQUIRE(fs::write_text_atomic(dir / "scratch.txt", "untracked survives\n"));
    REQUIRE(vcs_switch_branch(dir, main_branch));
    CHECK(sfs::exists(dir / "scratch.txt"));
    auto main_text = fs::read_text(dir / "game.luau");
    REQUIRE(main_text);
    CHECK(main_text->find("speed = 6") != std::string::npos);
    CHECK_FALSE(vcs_switch_branch(dir, "no-such-branch"));
    sfs::remove(dir / "scratch.txt");

    // Push: no remote is an error; the first push sets the upstream; a rejected push asks to pull.
    auto no_remote = vcs_push(dir);
    REQUIRE_FALSE(no_remote);
    CHECK(no_remote.error().message.find("no remote") != std::string::npos);
    git_ok(remote, {"init", "--bare", "-q"});
    git_ok(dir, {"remote", "add", "origin", remote.string()});
    auto pushed = vcs_push(dir);
    REQUIRE(pushed);
    CHECK(pushed->set_upstream);
    CHECK(pushed->remote == "origin");
    CHECK(pushed->branch == main_branch);
    auto st = vcs_status(dir);
    REQUIRE(st);
    CHECK(st->upstream == "origin/" + main_branch);
    REQUIRE(fs::write_text_atomic(dir / "level.txt", "1\n"));
    REQUIRE(vcs_commit(dir, "Level"));
    st = vcs_status(dir);
    REQUIRE(st);
    CHECK(st->ahead == 1);
    auto again = vcs_push(dir);
    REQUIRE(again);
    CHECK_FALSE(again->set_upstream);
    st = vcs_status(dir);
    REQUIRE(st);
    CHECK(st->ahead == 0);

    const sfs::path other = fresh("pushother");
    git_ok(other, {"clone", "-q", remote.string(), "c"});
    const sfs::path clone = other / "c";
    git_ok(clone, {"config", "user.name", "Other"});
    git_ok(clone, {"config", "user.email", "other@example.invalid"});
    git_ok(clone, {"config", "commit.gpgsign", "false"});
    git_ok(clone, {"config", "core.autocrlf", "false"}); // Git for Windows defaults to CRLF checkouts
    REQUIRE(fs::write_text_atomic(clone / "theirs.txt", "t\n"));
    REQUIRE(vcs_commit(clone, "Theirs"));
    REQUIRE(vcs_push(clone));
    REQUIRE(fs::write_text_atomic(dir / "ours.txt", "o\n"));
    REQUIRE(vcs_commit(dir, "Ours"));
    auto rejected = vcs_push(dir);
    REQUIRE_FALSE(rejected);
    CHECK(rejected.error().code == ErrorCode::Unsupported);
    auto remote_log = run_git(remote, {"log", "--format=%s", main_branch});
    REQUIRE(remote_log);
    CHECK(remote_log->output.find("Ours") == std::string::npos); // never forced

    std::error_code ec;
    sfs::remove_all(dir, ec);
    sfs::remove_all(remote, ec);
    sfs::remove_all(other, ec);
}

TEST_CASE("vcs: merge branches, report and abort conflicts, delete branches against a real git (ADR-1100)") {
    if (!process::find_executable("git")) {
        MESSAGE("git not on PATH; skipped");
        return;
    }
    const sfs::path dir = fresh("merge");
    REQUIRE(vcs_init(dir, "/usr/bin/gamut"));
    git_ok(dir, {"config", "user.name", "Gamut Test"});
    git_ok(dir, {"config", "user.email", "test@example.invalid"});
    git_ok(dir, {"config", "commit.gpgsign", "false"});
    git_ok(dir, {"config", "core.autocrlf", "false"}); // Git for Windows defaults to CRLF checkouts
    REQUIRE(fs::write_text_atomic(dir / "game.luau", "local speed = 4\nreturn speed\n"));
    REQUIRE(vcs_commit(dir, "First"));
    auto st = vcs_status(dir);
    REQUIRE(st);
    const std::string main_branch = st->branch;
    REQUIRE_FALSE(main_branch.empty());

    // A feature branch with one more file: merging it into main fast-forwards.
    REQUIRE(vcs_create_branch(dir, "feature/hud"));
    REQUIRE(fs::write_text_atomic(dir / "hud.luau", "return {}\n"));
    REQUIRE(vcs_commit(dir, "HUD"));
    REQUIRE(vcs_switch_branch(dir, main_branch));
    CHECK_FALSE(vcs_merge(dir, main_branch)); // not into itself
    CHECK_FALSE(vcs_merge(dir, "no-such-branch"));
    auto ff = vcs_merge(dir, "feature/hud");
    REQUIRE(ff);
    CHECK(ff->fast_forward);
    CHECK(ff->conflicts.empty());
    CHECK_FALSE(ff->commit.empty());
    CHECK(sfs::exists(dir / "hud.luau"));
    auto again = vcs_merge(dir, "feature/hud");
    REQUIRE(again);
    CHECK(again->up_to_date);

    // Merged: a plain delete works; the current branch cannot be deleted.
    CHECK_FALSE(vcs_delete_branch(dir, main_branch));
    REQUIRE(vcs_delete_branch(dir, "feature/hud"));
    CHECK_FALSE(vcs_delete_branch(dir, "feature/hud")); // gone

    // Uncommitted tracked changes refuse a merge.
    REQUIRE(vcs_create_branch(dir, "tuning"));
    REQUIRE(fs::write_text_atomic(dir / "game.luau", "local speed = 9\nreturn speed\n"));
    REQUIRE(vcs_commit(dir, "Faster"));
    REQUIRE(vcs_switch_branch(dir, main_branch));
    REQUIRE(fs::write_text_atomic(dir / "game.luau", "local speed = 2\nreturn speed\n"));
    {
        auto dirty = vcs_merge(dir, "tuning");
        REQUIRE_FALSE(dirty);
        CHECK(dirty.error().message.find("commit or discard") != std::string::npos);
    }
    REQUIRE(vcs_commit(dir, "Slower"));

    // An unmerged branch needs a forced delete.
    {
        auto keep = vcs_delete_branch(dir, "tuning");
        REQUIRE_FALSE(keep);
        CHECK(keep.error().code == ErrorCode::Unsupported);
    }

    // Both changed the same line: the merge stops with the conflict listed; abort restores main.
    auto clash = vcs_merge(dir, "tuning");
    REQUIRE(clash);
    REQUIRE(clash->conflicts.size() == 1);
    CHECK(clash->conflicts[0] == "game.luau");
    CHECK(vcs_merge_in_progress(dir));
    CHECK_FALSE(vcs_merge(dir, "tuning")); // one at a time
    {
        auto during = vcs_status(dir);
        REQUIRE(during);
        const VcsFile* f = find(*during, "game.luau");
        REQUIRE(f);
        CHECK(f->change == VcsChange::Conflicted);
    }
    REQUIRE(vcs_merge_abort(dir));
    CHECK_FALSE(vcs_merge_in_progress(dir));
    CHECK_FALSE(vcs_merge_abort(dir));
    {
        auto text = fs::read_text(dir / "game.luau");
        REQUIRE(text);
        CHECK(*text == "local speed = 2\nreturn speed\n");
    }

    // Resolving and committing finishes a merge; then the branch deletes without force.
    REQUIRE(vcs_merge(dir, "tuning"));
    REQUIRE(fs::write_text_atomic(dir / "game.luau", "local speed = 5\nreturn speed\n"));
    REQUIRE(vcs_commit(dir, "Merge tuning"));
    CHECK_FALSE(vcs_merge_in_progress(dir));
    REQUIRE(vcs_delete_branch(dir, "tuning"));

    // A forced delete drops an unmerged branch.
    REQUIRE(vcs_create_branch(dir, "spike"));
    REQUIRE(fs::write_text_atomic(dir / "spike.luau", "return 1\n"));
    REQUIRE(vcs_commit(dir, "Spike"));
    REQUIRE(vcs_switch_branch(dir, main_branch));
    REQUIRE_FALSE(vcs_delete_branch(dir, "spike"));
    REQUIRE(vcs_delete_branch(dir, "spike", true));
    auto branches = vcs_branches(dir);
    REQUIRE(branches);
    CHECK(branches->size() == 1);
    std::error_code ec;
    sfs::remove_all(dir, ec);
}

TEST_CASE("vcs: conflict markers are found by line (ADR-1064)") {
    CHECK(vcs_conflict_marker_line("a\nb\n") == 0);
    CHECK(vcs_conflict_marker_line("a\n<<<<<<< HEAD\nx\n=======\ny\n>>>>>>> tuning\n") == 2);
    CHECK(vcs_conflict_marker_line("a\r\nb\r\n>>>>>>> other\r\n") == 3);
    CHECK(vcs_conflict_marker_line("title\n=======\nunderlined\n") == 0); // a Markdown rule, not a marker
    CHECK(vcs_conflict_marker_line("<<<<<<<<< not a marker\n") == 0);
}

TEST_CASE("vcs: resolve merge conflicts by keeping mine, taking theirs or marking resolved (ADR-1064)") {
    if (!process::find_executable("git")) {
        MESSAGE("git not on PATH; skipped");
        return;
    }
    const sfs::path dir = fresh("resolve");
    REQUIRE(vcs_init(dir, "/usr/bin/gamut"));
    git_ok(dir, {"config", "user.name", "Gamut Test"});
    git_ok(dir, {"config", "user.email", "test@example.invalid"});
    git_ok(dir, {"config", "commit.gpgsign", "false"});
    git_ok(dir, {"config", "core.autocrlf", "false"}); // Git for Windows defaults to CRLF checkouts
    for (const char* f : {"a.luau", "b.luau", "c.luau", "d.luau"})
        REQUIRE(fs::write_text_atomic(dir / f, std::string("return 1 -- ") + f + "\n"));
    REQUIRE(fs::write_text_atomic(dir / "calm.luau", "return 0\n"));
    REQUIRE(vcs_commit(dir, "First"));
    auto st = vcs_status(dir);
    REQUIRE(st);
    const std::string main_branch = st->branch;
    REQUIRE(vcs_create_branch(dir, "tuning"));
    for (const char* f : {"a.luau", "b.luau", "c.luau"}) REQUIRE(fs::write_text_atomic(dir / f, std::string("return 2 -- ") + f + "\n"));
    sfs::remove(dir / "d.luau");
    REQUIRE(vcs_commit(dir, "Theirs"));
    REQUIRE(vcs_switch_branch(dir, main_branch));
    for (const char* f : {"a.luau", "b.luau", "c.luau", "d.luau"}) REQUIRE(fs::write_text_atomic(dir / f, std::string("return 3 -- ") + f + "\n"));
    REQUIRE(vcs_commit(dir, "Mine"));

    CHECK_FALSE(vcs_resolve_conflict(dir, "a.luau", VcsResolve::Mine)); // no merge yet
    auto m = vcs_merge(dir, "tuning");
    REQUIRE(m);
    REQUIRE(m->conflicts.size() == 4);
    auto listed = vcs_conflicted_files(dir);
    REQUIRE(listed);
    CHECK(listed->size() == 4);

    CHECK_FALSE(vcs_resolve_conflict(dir, "calm.luau", VcsResolve::Mine)); // not conflicted
    CHECK_FALSE(vcs_resolve_conflict(dir, "../a.luau", VcsResolve::Mine));
    REQUIRE(vcs_resolve_conflict(dir, "a.luau", VcsResolve::Mine));
    CHECK(*fs::read_text(dir / "a.luau") == "return 3 -- a.luau\n");
    REQUIRE(vcs_resolve_conflict(dir, "b.luau", VcsResolve::Theirs));
    CHECK(*fs::read_text(dir / "b.luau") == "return 2 -- b.luau\n");
    {
        auto marked = vcs_resolve_conflict(dir, "c.luau", VcsResolve::AsIs); // still has markers
        REQUIRE_FALSE(marked);
        CHECK(marked.error().message.find("line 1") != std::string::npos);
    }
    REQUIRE(fs::write_text_atomic(dir / "c.luau", "return 5 -- c.luau\n"));
    REQUIRE(vcs_resolve_conflict(dir, "c.luau", VcsResolve::AsIs));
    REQUIRE(vcs_resolve_conflict(dir, "d.luau", VcsResolve::Theirs)); // deleted on their side
    CHECK_FALSE(sfs::exists(dir / "d.luau"));
    CHECK_FALSE(vcs_resolve_conflict(dir, "a.luau", VcsResolve::Theirs)); // already resolved
    listed = vcs_conflicted_files(dir);
    REQUIRE(listed);
    CHECK(listed->empty());
    CHECK(vcs_merge_in_progress(dir));
    REQUIRE(vcs_commit(dir, "Merge tuning"));
    CHECK_FALSE(vcs_merge_in_progress(dir));
    CHECK(*fs::read_text(dir / "c.luau") == "return 5 -- c.luau\n");
}

TEST_CASE("vcs: conflict blocks parse and resolve one at a time (ADR-1151)") {
    const std::string text = "local a = 1\n"
                             "<<<<<<< HEAD\n"
                             "local speed = 3\n"
                             "=======\n"
                             "local speed = 2\n"
                             "local boost = 1\n"
                             ">>>>>>> tuning\n"
                             "-- calm\n"
                             "<<<<<<< ours\n"
                             "x = 1\n"
                             "||||||| base\n"
                             "x = 0\n"
                             "=======\n"
                             ">>>>>>> theirs\n"
                             "return a\n";
    const auto blocks = parse_conflict_blocks(text);
    REQUIRE(blocks.size() == 2);
    CHECK(blocks[0].first_line == 2);
    CHECK(blocks[0].last_line == 7);
    CHECK(blocks[0].mine_label == "HEAD");
    CHECK(blocks[0].theirs_label == "tuning");
    CHECK(blocks[0].mine == "local speed = 3\n");
    CHECK(blocks[0].theirs == "local speed = 2\nlocal boost = 1\n");
    CHECK_FALSE(blocks[0].has_base);
    CHECK(blocks[1].has_base);
    CHECK(blocks[1].base == "x = 0\n");
    CHECK(blocks[1].theirs.empty());

    auto mine = resolve_conflict_block(text, 0, ConflictPick::Mine);
    REQUIRE(mine);
    CHECK(mine->starts_with("local a = 1\nlocal speed = 3\n-- calm\n<<<<<<< ours\n"));
    CHECK(parse_conflict_blocks(*mine).size() == 1);
    auto both = resolve_conflict_block(*mine, 0, ConflictPick::TheirsThenMine);
    REQUIRE(both);
    CHECK(*both == "local a = 1\nlocal speed = 3\n-- calm\nx = 1\nreturn a\n");
    CHECK(parse_conflict_blocks(*both).empty());
    auto first = resolve_conflict_block(text, 0, ConflictPick::MineThenTheirs);
    REQUIRE(first);
    CHECK(first->find("local speed = 3\nlocal speed = 2\nlocal boost = 1\n-- calm") != std::string::npos);
    CHECK_FALSE(resolve_conflict_block(text, 2, ConflictPick::Mine));

    // CRLF files keep their endings; a last line without newline still gets one between sides.
    const std::string crlf = "<<<<<<< a\r\none\r\n=======\r\ntwo\r\n>>>>>>> b\r\n";
    REQUIRE(parse_conflict_blocks(crlf).size() == 1);
    CHECK(*resolve_conflict_block(crlf, 0, ConflictPick::Theirs) == "two\r\n");
    const std::string tail = "<<<<<<< a\none\n=======\ntwo\n>>>>>>> b";
    REQUIRE(parse_conflict_blocks(tail).size() == 1);
    // Unterminated blocks and a lone "=======" (a Markdown underline) are not conflicts.
    CHECK(parse_conflict_blocks("<<<<<<< a\none\n=======\n").empty());
    CHECK(parse_conflict_blocks("Title\n=======\n").empty());
    CHECK(std::string(to_string(ConflictPick::MineThenTheirs)) == "both, mine first");
}

TEST_CASE("vcs: git blame porcelain parsing (ADR-1151)") {
    const std::string h1(40, 'a');
    const std::string zero(40, '0');
    const std::string porcelain = h1 + " 1 1 2\n"
                                       "author Ada\n"
                                       "author-mail <ada@example.invalid>\n"
                                       "author-time 1766620800\n" // 2025-12-25 00:00 UTC
                                       "author-tz +0600\n"
                                       "committer Ada\n"
                                       "summary First version\n"
                                       "filename a.luau\n"
                                       "\tlocal a = 1\n" +
                                  h1 + " 2 2\n"
                                       "\treturn a\n" +
                                  zero + " 3 3 1\n"
                                         "author Not Committed Yet\n"
                                         "author-time 1766700000\n"
                                         "author-tz -0500\n"
                                         "summary Version of a.luau from a.luau\n"
                                         "filename a.luau\n"
                                         "\t-- new\n";
    const auto lines = parse_git_blame_porcelain(porcelain);
    REQUIRE(lines.size() == 3);
    CHECK(lines[0].line == 1);
    CHECK(lines[0].author == "Ada");
    CHECK(lines[0].date == "2025-12-25");
    CHECK(lines[0].summary == "First version");
    CHECK(lines[0].short_hash == "aaaaaaaa");
    CHECK(lines[0].text == "local a = 1");
    CHECK(lines[1].line == 2);
    CHECK(lines[1].author == "Ada"); // repeated commits carry no header
    CHECK(lines[1].date == "2025-12-25");
    CHECK(lines[2].uncommitted);
    CHECK_FALSE(lines[0].uncommitted);
    CHECK(lines[2].date == "2025-12-25"); // 22:00 UTC is 17:00 at -05:00
    CHECK(parse_git_blame_porcelain("").empty());
    CHECK(parse_git_blame_porcelain("garbage\n\tline\n").empty());
}

TEST_CASE("vcs: pick conflict sides and blame against a real git (ADR-1151)") {
    if (!process::find_executable("git")) {
        MESSAGE("git not on PATH; skipped");
        return;
    }
    const sfs::path dir = fresh("blame");
    REQUIRE(vcs_init(dir, "/usr/bin/gamut"));
    git_ok(dir, {"config", "user.name", "Gamut Test"});
    git_ok(dir, {"config", "user.email", "test@example.invalid"});
    git_ok(dir, {"config", "commit.gpgsign", "false"});
    git_ok(dir, {"config", "core.autocrlf", "false"});
    REQUIRE(fs::write_text_atomic(dir / "a.luau", "local a = 1\nlocal b = 1\nreturn a\n"));
    REQUIRE(vcs_commit(dir, "First"));
    auto st = vcs_status(dir);
    REQUIRE(st);
    const std::string main_branch = st->branch;

    // Blame: committed lines carry the commit, edited ones are not committed yet.
    REQUIRE(fs::write_text_atomic(dir / "a.luau", "local a = 1\nlocal b = 5\nreturn a\n"));
    auto blame = vcs_blame(dir, "a.luau");
    REQUIRE(blame);
    REQUIRE(blame->size() == 3);
    CHECK_FALSE((*blame)[0].author.empty()); // git config or GIT_AUTHOR_NAME, whichever the machine sets
    CHECK((*blame)[0].summary == "First");
    CHECK_FALSE((*blame)[0].uncommitted);
    CHECK((*blame)[1].uncommitted);
    CHECK((*blame)[1].text == "local b = 5");
    CHECK_FALSE(vcs_blame(dir, "missing.luau"));
    CHECK_FALSE(vcs_blame(dir, "../a.luau"));
    REQUIRE(fs::write_text_atomic(dir / "a.luau", "local a = 1\nlocal b = 1\nreturn a\n"));

    // A merge with two conflicting hunks, resolved one block at a time.
    REQUIRE(vcs_create_branch(dir, "tuning"));
    REQUIRE(fs::write_text_atomic(dir / "a.luau", "local a = 2\nlocal b = 1\nreturn a -- t\n"));
    REQUIRE(vcs_commit(dir, "Theirs"));
    REQUIRE(vcs_switch_branch(dir, main_branch));
    REQUIRE(fs::write_text_atomic(dir / "a.luau", "local a = 3\nlocal b = 1\nreturn a -- m\n"));
    REQUIRE(vcs_commit(dir, "Mine"));
    auto m = vcs_merge(dir, "tuning");
    REQUIRE(m);
    REQUIRE(m->conflicts.size() == 1);
    auto blocks = vcs_conflict_blocks(dir, "a.luau");
    REQUIRE(blocks);
    REQUIRE_FALSE(blocks->empty());
    std::size_t left = blocks->size();
    CHECK((*blocks)[0].mine.find("local a = 3") != std::string::npos);
    CHECK((*blocks)[0].theirs.find("local a = 2") != std::string::npos);
    while (left > 0) {
        auto n = vcs_pick_conflict(dir, "a.luau", 0, ConflictPick::Mine);
        REQUIRE(n);
        CHECK(*n == left - 1);
        left = *n;
    }
    CHECK_FALSE(vcs_pick_conflict(dir, "a.luau", 0, ConflictPick::Mine));
    CHECK(vcs_conflict_marker_line(*fs::read_text(dir / "a.luau")) == 0);
    REQUIRE(vcs_resolve_conflict(dir, "a.luau", VcsResolve::AsIs));
    REQUIRE(vcs_commit(dir, "Merge tuning"));
    CHECK(*fs::read_text(dir / "a.luau") == "local a = 3\nlocal b = 1\nreturn a -- m\n");
}

TEST_CASE("vcs: rename branches and stash changes against a real git (ADR-1182)") {
    if (!process::find_executable("git")) {
        MESSAGE("git not on PATH; skipped");
        return;
    }
    const sfs::path dir = fresh("stash");
    REQUIRE(vcs_init(dir, "/usr/bin/gamut"));
    git_ok(dir, {"config", "user.name", "Gamut Test"});
    git_ok(dir, {"config", "user.email", "test@example.invalid"});
    git_ok(dir, {"config", "commit.gpgsign", "false"});
    git_ok(dir, {"config", "core.autocrlf", "false"});
    REQUIRE(fs::write_text_atomic(dir / "game.luau", "local speed = 4\nreturn speed\n"));
    REQUIRE(vcs_commit(dir, "First"));
    const std::string main_branch = vcs_status(dir)->branch;

    // Rename the current branch and another one.
    REQUIRE(vcs_create_branch(dir, "feature/hud"));
    REQUIRE(vcs_rename_branch(dir, "feature/hud", "feature/ui"));
    CHECK(vcs_status(dir)->branch == "feature/ui");
    CHECK(vcs_rename_branch(dir, "feature/ui", main_branch).error().code == ErrorCode::AlreadyExists);
    CHECK(vcs_rename_branch(dir, "nope", "x").error().code == ErrorCode::NotFound);
    CHECK_FALSE(vcs_rename_branch(dir, "feature/ui", "bad..name"));
    REQUIRE(vcs_switch_branch(dir, main_branch));
    REQUIRE(vcs_rename_branch(dir, "feature/ui", "feature/menu"));
    auto branches = vcs_branches(dir);
    REQUIRE(branches);
    CHECK(std::any_of(branches->begin(), branches->end(), [](const VcsBranch& b) { return b.name == "feature/menu"; }));

    // Nothing to stash yet.
    CHECK_FALSE(vcs_stash(dir, "empty"));
    CHECK(vcs_stashes(dir)->empty());

    // Stash a tracked edit and an untracked file: the work tree goes back to the commit.
    REQUIRE(fs::write_text_atomic(dir / "game.luau", "local speed = 9\nreturn speed\n"));
    REQUIRE(fs::write_text_atomic(dir / "notes.txt", "try 9\n"));
    REQUIRE(vcs_stash(dir, "faster"));
    CHECK(*fs::read_text(dir / "game.luau") == "local speed = 4\nreturn speed\n");
    CHECK_FALSE(sfs::exists(dir / "notes.txt"));
    auto list = vcs_stashes(dir);
    REQUIRE(list);
    REQUIRE(list->size() == 1);
    CHECK((*list)[0].index == 0);
    CHECK((*list)[0].message.find("faster") != std::string::npos);
    CHECK((*list)[0].branch == main_branch);
    CHECK_FALSE((*list)[0].when.empty());
    // ADR-1185: a stash previews like a commit (tracked changes; new files are listed separately).
    auto preview = vcs_commit_files(dir, "stash@{0}");
    REQUIRE(preview);
    REQUIRE(preview->size() == 1);
    CHECK((*preview)[0].path == "game.luau");
    auto preview_lines = vcs_commit_diff(dir, "stash@{0}", "game.luau");
    REQUIRE(preview_lines);
    CHECK(preview_lines->added == 1);
    auto new_files = vcs_stash_untracked_files(dir, 0);
    REQUIRE(new_files);
    CHECK(*new_files == std::vector<std::string>{"notes.txt"});

    // Apply keeps it, refuses over uncommitted changes, pop drops it.
    REQUIRE(vcs_stash_apply(dir, 0, false));
    CHECK(*fs::read_text(dir / "game.luau") == "local speed = 9\nreturn speed\n");
    CHECK(sfs::exists(dir / "notes.txt"));
    CHECK(vcs_stashes(dir)->size() == 1);
    CHECK_FALSE(vcs_stash_apply(dir, 0, true)); // game.luau is changed now
    git_ok(dir, {"checkout", "--", "game.luau"});
    sfs::remove(dir / "notes.txt");
    CHECK_FALSE(vcs_stash_apply(dir, 3, true)); // no such stash
    auto popped = vcs_stash_apply(dir, 0, true);
    REQUIRE(popped);
    CHECK(popped->conflicts.empty());
    CHECK(vcs_stashes(dir)->empty());

    // A stash that conflicts with a later commit reports the file and stays.
    REQUIRE(vcs_stash(dir, "speed 9", false));
    REQUIRE(fs::write_text_atomic(dir / "game.luau", "local speed = 6\nreturn speed\n"));
    REQUIRE(vcs_commit(dir, "Six"));
    auto clash = vcs_stash_apply(dir, 0, true);
    REQUIRE(clash);
    CHECK(clash->conflicts == std::vector<std::string>{"game.luau"});
    CHECK(vcs_stashes(dir)->size() == 1);
    git_ok(dir, {"checkout", "HEAD", "--", "game.luau"});
    REQUIRE(vcs_stash_drop(dir, 0));
    CHECK(vcs_stashes(dir)->empty());
    CHECK_FALSE(vcs_stash_drop(dir, 0));
    sfs::remove_all(dir);
}

TEST_CASE("vcs: files and line changes of a commit, and between two commits (ADR-1183)") {
    const std::string z("M\0a.txt\0R100\0old name.txt\0new name.txt\0A\0café.luau\0", 52);
    const auto parsed = parse_name_status_z(z);
    REQUIRE(parsed.size() == 3);
    CHECK(parsed[0].status == 'M');
    CHECK(parsed[1].status == 'R');
    CHECK(parsed[1].old_path == "old name.txt");
    CHECK(parsed[1].path == "new name.txt");
    CHECK(parsed[2].path == "café.luau");
    if (!process::find_executable("git")) {
        MESSAGE("git not on PATH; skipped");
        return;
    }
    const sfs::path dir = fresh("show");
    REQUIRE(vcs_init(dir, "/usr/bin/gamut"));
    git_ok(dir, {"config", "user.name", "Gamut Test"});
    git_ok(dir, {"config", "user.email", "test@example.invalid"});
    git_ok(dir, {"config", "commit.gpgsign", "false"});
    git_ok(dir, {"config", "core.autocrlf", "false"});
    REQUIRE(fs::write_text_atomic(dir / "game.luau", "local speed = 4\nreturn speed\n"));
    REQUIRE(fs::write_text_atomic(dir / "readme.txt", "hello\n"));
    REQUIRE(vcs_commit(dir, "First"));
    REQUIRE(fs::write_text_atomic(dir / "game.luau", "local speed = 6\nreturn speed\n"));
    REQUIRE(fs::write_text_atomic(dir / "hud.luau", "return {}\n"));
    REQUIRE(vcs_commit(dir, "Second"));
    REQUIRE(fs::write_text_atomic(dir / "game.luau", "local speed = 8\nreturn speed\n"));
    git_ok(dir, {"rm", "-q", "readme.txt"});
    REQUIRE(vcs_commit(dir, "Third"));
    auto log = vcs_log(dir, 10);
    REQUIRE(log);
    REQUIRE(log->size() == 3);
    const std::string third = (*log)[0].hash, second = (*log)[1].hash, first = (*log)[2].hash;

    auto root_files = vcs_commit_files(dir, first);
    REQUIRE(root_files);
    CHECK(root_files->size() >= 2); // the first commit adds everything (plus .gitattributes)
    CHECK(std::all_of(root_files->begin(), root_files->end(), [](const VcsCommitFile& f) { return f.status == 'A'; }));
    auto files = vcs_commit_files(dir, second);
    REQUIRE(files);
    REQUIRE(files->size() == 2);
    CHECK((*files)[0].path == "game.luau");
    CHECK((*files)[0].status == 'M');
    CHECK((*files)[1].path == "hud.luau");
    CHECK((*files)[1].status == 'A');
    auto d = vcs_commit_diff(dir, second, "game.luau");
    REQUIRE(d);
    CHECK(d->added == 1);
    CHECK(d->removed == 1);
    CHECK(std::any_of(d->lines.begin(), d->lines.end(), [](const DiffLine& l) { return l.kind == DiffLineKind::Removed && l.text == "local speed = 4"; }));

    // Between two commits: first..third skips the middle value.
    auto span = vcs_commit_files(dir, third, first);
    REQUIRE(span);
    CHECK(span->size() == 3); // game.luau M, hud.luau A, readme.txt D
    CHECK(std::any_of(span->begin(), span->end(), [](const VcsCommitFile& f) { return f.path == "readme.txt" && f.status == 'D'; }));
    auto two = vcs_commit_diff(dir, third, "game.luau", first);
    REQUIRE(two);
    CHECK(std::any_of(two->lines.begin(), two->lines.end(), [](const DiffLine& l) { return l.kind == DiffLineKind::Added && l.text == "local speed = 8"; }));
    CHECK(std::none_of(two->lines.begin(), two->lines.end(), [](const DiffLine& l) { return l.text.find("speed = 6") != std::string::npos; }));

    CHECK(vcs_commit_files(dir, "--all").error().code == ErrorCode::InvalidArgument);
    CHECK(vcs_commit_files(dir, "0123456789abcdef0123456789abcdef01234567").error().code == ErrorCode::NotFound);
    CHECK_FALSE(vcs_commit_diff(dir, second, "../outside.txt"));
    sfs::remove_all(dir);
}

TEST_CASE("vcs: check out a branch that only exists on the remote (ADR-1184)") {
    if (!process::find_executable("git")) {
        MESSAGE("git not on PATH; skipped");
        return;
    }
    const sfs::path remote = fresh("remote_bare");
    git_ok(remote, {"init", "-q", "--bare"});
    const sfs::path dir = fresh("remote_clone");
    REQUIRE(vcs_init(dir, "/usr/bin/gamut"));
    for (const auto& [k, v] : std::vector<std::pair<std::string, std::string>>{
             {"user.name", "Gamut Test"}, {"user.email", "test@example.invalid"}, {"commit.gpgsign", "false"}, {"core.autocrlf", "false"}})
        git_ok(dir, {"config", k, v});
    REQUIRE(fs::write_text_atomic(dir / "game.luau", "return 1\n"));
    REQUIRE(vcs_commit(dir, "First"));
    const std::string main_branch = vcs_status(dir)->branch;
    git_ok(dir, {"remote", "add", "origin", remote.string()});
    git_ok(dir, {"push", "-q", "-u", "origin", main_branch});
    REQUIRE(vcs_create_branch(dir, "feature/hud"));
    REQUIRE(fs::write_text_atomic(dir / "hud.luau", "return {}\n"));
    REQUIRE(vcs_commit(dir, "HUD"));
    git_ok(dir, {"push", "-q", "origin", "feature/hud"});
    REQUIRE(vcs_switch_branch(dir, main_branch));
    REQUIRE(vcs_delete_branch(dir, "feature/hud", true)); // now only origin has it
    git_ok(dir, {"remote", "set-head", "origin", main_branch});

    auto only = vcs_remote_only_branches(dir);
    REQUIRE(only);
    CHECK(*only == std::vector<std::string>{"origin/feature/hud"}); // origin/main has a local branch; origin/HEAD is an alias
    CHECK(vcs_checkout_remote_branch(dir, "origin/nope").error().code == ErrorCode::NotFound);
    REQUIRE(fs::write_text_atomic(dir / "game.luau", "return 2\n"));
    CHECK(vcs_checkout_remote_branch(dir, "origin/feature/hud").error().code == ErrorCode::InvalidArgument);
    git_ok(dir, {"checkout", "--", "game.luau"});
    auto local = vcs_checkout_remote_branch(dir, "origin/feature/hud");
    REQUIRE(local);
    CHECK(*local == "feature/hud");
    CHECK(sfs::exists(dir / "hud.luau"));
    auto st = vcs_status(dir);
    REQUIRE(st);
    CHECK(st->upstream == "origin/feature/hud");
    CHECK(vcs_remote_only_branches(dir)->empty());
    sfs::remove_all(dir);
    sfs::remove_all(remote);
}
