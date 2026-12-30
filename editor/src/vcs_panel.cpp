// SPDX-License-Identifier: Apache-2.0
// Version Control panel (ADR-0580): the project's git status in Studio. Changed files
// with their status, a structural summary of what changed in a scene or asset since the last
// commit (entities added, removed and edited, by name; scene::diff_documents), commit of the
// checked files, a fast-forward-only pull in the background, discard with confirmation, and
// one-click set-up of git and of the Gamut scene merge driver (ADR-0578). It runs the `git`
// program; credentials stay with git. File Locks (ADR-0608) lists, takes and releases
// Git LFS locks so two people do not edit the same texture or model; the server calls run in the
// background and changed files locked by someone else are marked.
#include "gamut/editor/editor.hpp"
#include "widgets.hpp"

#include "gamut/core/fs.hpp"
#include "gamut/core/json.hpp"
#include "gamut/project/ci.hpp"

#include <imgui.h>
#include <imgui_stdlib.h>

#include <algorithm>
#include <cstdlib>
#include <format>
#include <functional>
#include <future>
#include <string>
#include <vector>

namespace gamut::editor {

namespace tk = ui::tokens;
namespace sfs = std::filesystem;

namespace {

constexpr auto kRefreshEvery = std::chrono::seconds(5);

std::string cli_executable() {
    if (const char* v = std::getenv("GAMUT_CLI"); v && *v) return v;
#if defined(_WIN32)
    const char* name = "gamut.exe";
#else
    const char* name = "gamut";
#endif
    const fs::Path next = fs::executable_dir() / name;
    std::error_code ec;
    return sfs::exists(next, ec) ? next.string() : std::string(name);
}

// Files whose contents diff_documents understands (engine JSON documents).
bool structured(std::string_view path) {
    static constexpr std::string_view kExt[] = {".vscene", ".vprefab", ".vmat", ".vmatgraph", ".vanim", ".vbt", ".vdlg",
                                                ".vgraph", ".vseq",    ".vsheet", ".vtileset", ".vstrings", ".meta", ".project"};
    return std::any_of(std::begin(kExt), std::end(kExt), [&](std::string_view e) { return path.ends_with(e); });
}

ImVec4 change_color(project::VcsChange c) {
    switch (c) {
    case project::VcsChange::Untracked:
    case project::VcsChange::Added: return tk::kSuccess;
    case project::VcsChange::Deleted: return tk::kDanger;
    case project::VcsChange::Conflicted: return tk::kDanger;
    case project::VcsChange::Renamed:
    case project::VcsChange::Copied: return tk::kWarning;
    default: return tk::kTextMuted;
    }
}

// Git LFS lock state for the panel (one Studio window). Server calls run on a worker thread.
struct LockState {
    fs::Path root;
    bool loaded{false}, lfs{true};
    std::vector<project::VcsLock> locks;
    std::string message;
    bool message_error{false};
    std::string path_input;
    std::future<std::pair<Result<std::vector<project::VcsLock>>, std::string>> job; // list after an action
};

LockState& lock_state(const fs::Path& root) {
    static LockState st;
    if (st.root != root) {
        if (st.job.valid()) st.job.wait();
        st = LockState{};
        st.root = root;
    }
    return st;
}

// Runs `action` (lock / unlock, may be empty) then re-lists the locks, in the background.
void start_lock_job(LockState& ls, std::function<Status()> action) {
    if (ls.job.valid()) return;
    ls.job = std::async(std::launch::async, [root = ls.root, action = std::move(action)] {
        std::string note;
        if (action)
            if (Status s = action(); !s) note = s.error().message;
        return std::make_pair(project::vcs_locks(root), note);
    });
}

void poll_lock_job(LockState& ls) {
    if (!ls.job.valid() || ls.job.wait_for(std::chrono::seconds(0)) != std::future_status::ready) return;
    auto [list, note] = ls.job.get();
    ls.loaded = true;
    if (list) {
        ls.locks = std::move(*list);
        ls.lfs = true;
    } else {
        ls.lfs = list.error().code != ErrorCode::NotFound;
        if (note.empty()) note = list.error().message;
    }
    if (!note.empty()) {
        ls.message = note;
        ls.message_error = true;
    } else if (ls.message_error) ls.message.clear();
}

} // namespace

std::string Editor::vcs_scene_path() const {
    if (!project_ || scene_path_.empty() || !vcs_ || !vcs_->repository) return {};
    auto abs = project_->resolve(scene_path_);
    if (!abs) return {};
    std::error_code ec;
    const fs::Path rel = sfs::relative(*abs, project_->root(), ec);
    if (ec || rel.empty()) return {};
    return vcs_->prefix + rel.generic_string();
}

namespace {
// Every ref and HEAD, so a refresh can tell whether history, branches and stashes changed
// (ADR-1189). Empty when git fails, which the comparison treats as "changed".
std::string vcs_refs_fingerprint(const fs::Path& root) {
    std::string out;
    if (auto head = project::run_git(root, {"rev-parse", "-q", "--verify", "HEAD"}, 10000); head && head->ok()) out = head->output;
    auto refs = project::run_git(root, {"for-each-ref", "--format=%(objectname) %(refname)"}, 10000);
    if (!refs || !refs->ok()) return {};
    return out + refs->output;
}
} // namespace

Status Editor::vcs_refresh() {
    if (!project_) {
        vcs_.reset();
        vcs_refresh_caches(true);
        return make_error(ErrorCode::InvalidArgument, "no project open");
    }
    VcsRefreshResult r;
    r.root = project_->root();
    r.status = project::vcs_status(r.root);
    if (r.status && r.status->repository) {
        r.merging = project::vcs_merge_in_progress(r.root);
        r.refs = vcs_refs_fingerprint(r.root);
    }
    return vcs_apply_refresh(std::move(r), true);
}

void Editor::vcs_refresh_caches(bool everything) {
    vcs_diffs_.clear();
    vcs_line_diffs_.clear();
    vcs_blames_.clear();
    vcs_conflict_cache_.clear();
    if (!everything) return;
    vcs_history_.clear();
    vcs_branches_loaded_ = false;
    vcs_stashes_loaded_ = false;
    vcs_commit_files_.clear();
    vcs_commit_diffs_.clear();
    vcs_stash_new_files_.clear();
}

Status Editor::vcs_apply_refresh(VcsRefreshResult r, bool everything) {
    vcs_refreshed_ = std::chrono::steady_clock::now();
    if (!project_ || project_->root() != r.root) return {}; // the project changed meanwhile
    // A background status read before a newer synchronous refresh (a commit, a pull, the
    // Refresh button) would put back files that are already committed: drop it (ADR-1333).
    if (!everything && r.started < vcs_status_read_) return {};
    vcs_status_read_ = r.started;
    if (!r.status) {
        vcs_refresh_caches(true);
        vcs_message_ = r.status.error().message;
        vcs_message_is_error_ = true;
        return std::move(r.status).error();
    }
    // Work-tree caches (diffs, blame, conflicts) always go; ref-based ones (history, branches,
    // stashes, commit diffs) only when a ref moved, so a background refresh does not make the
    // panel re-run git log and friends on the UI thread every few seconds.
    const bool refs_changed = everything || r.refs.empty() || r.refs != vcs_refs_ || !vcs_ || vcs_->branch != r.status->branch;
    vcs_refresh_caches(refs_changed);
    vcs_refs_ = std::move(r.refs);
    vcs_ = std::move(*r.status);
    vcs_merging_ = vcs_->repository && r.merging;
    vcs_merge_conflicts_.clear();
    if (vcs_merging_)
        for (const project::VcsFile& f : vcs_->files)
            if (f.change == project::VcsChange::Conflicted) vcs_merge_conflicts_.push_back(f.path);
    return {};
}

void Editor::begin_vcs_background_refresh() {
    if (!project_ || vcs_refresh_job_.valid()) return;
    vcs_refresh_job_ = std::async(std::launch::async, [root = project_->root()] {
        VcsRefreshResult r;
        r.root = root;
        r.status = project::vcs_status(root);
        if (r.status && r.status->repository) {
            r.merging = project::vcs_merge_in_progress(root);
            r.refs = vcs_refs_fingerprint(root);
        }
        return r;
    });
}

bool Editor::vcs_background_refresh_finished(int wait_ms) {
    if (!vcs_refresh_job_.valid()) return true;
    if (vcs_refresh_job_.wait_for(std::chrono::milliseconds(wait_ms)) != std::future_status::ready) return false;
    (void)vcs_apply_refresh(vcs_refresh_job_.get(), false);
    return true;
}

Result<scene::DocumentDiff> Editor::vcs_file_diff(std::string_view repo_path) {
    if (!project_ || !vcs_ || !vcs_->repository) return make_error(ErrorCode::InvalidArgument, "no repository");
    if (auto it = vcs_diffs_.find(std::string(repo_path)); it != vcs_diffs_.end()) return it->second;
    if (!structured(repo_path)) return make_error(ErrorCode::Unsupported, "not a Gamut document");
    auto top = project::run_git(project_->root(), {"rev-parse", "--show-toplevel"}, 10000);
    if (!top || !top->ok()) return make_error(ErrorCode::IoError, "git rev-parse failed");
    std::string root = top->output;
    while (!root.empty() && (root.back() == '\n' || root.back() == '\r')) root.pop_back();
    json::Value before, after;
    if (auto head = project::vcs_head_text(project_->root(), repo_path)) {
        auto v = json::parse(*head);
        if (!v) return make_error(ErrorCode::ParseError, "the committed file is not JSON");
        before = std::move(*v);
    } else {
        before = json::Value(json::Object{});
    }
    const fs::Path file = fs::Path(root) / fs::Path(std::string(repo_path));
    std::error_code ec;
    if (sfs::exists(file, ec)) {
        auto text = fs::read_text(file, 64u << 20);
        if (!text) return std::move(text).error();
        auto v = json::parse(*text);
        if (!v) return make_error(ErrorCode::ParseError, "the file is not valid JSON (an unresolved merge?)");
        after = std::move(*v);
    } else {
        after = json::Value(json::Object{});
    }
    scene::DocumentDiff d = scene::diff_documents(before, after);
    vcs_diffs_[std::string(repo_path)] = d;
    return d;
}

Result<std::string> Editor::vcs_commit(std::string_view message, const std::vector<std::string>& repo_paths) {
    if (!project_) return make_error(ErrorCode::InvalidArgument, "no project open");
    if (dirty() && !scene_path_.empty()) GAMUT_TRY_STATUS(save_scene());
    auto r = project::vcs_commit(project_->root(), message, repo_paths);
    if (!r) {
        vcs_message_ = r.error().message;
        vcs_message_is_error_ = true;
        return r;
    }
    vcs_message_ = "Committed " + *r;
    vcs_message_is_error_ = false;
    (void)vcs_refresh();
    return r;
}

Status Editor::begin_vcs_pull() {
    if (!project_) return make_error(ErrorCode::InvalidArgument, "no project open");
    if (vcs_pull_job_.valid()) return make_error(ErrorCode::InvalidArgument, "a pull is already running");
    if (dirty()) return make_error(ErrorCode::InvalidArgument, "save or undo the scene's changes before pulling");
    if (play_state_ != PlayState::Editing) return make_error(ErrorCode::InvalidArgument, "stop Play before pulling");
    vcs_pull_scene_before_.clear();
    if (!scene_path_.empty())
        if (auto p = project_->resolve(scene_path_))
            if (auto t = fs::read_text(*p, 64u << 20)) vcs_pull_scene_before_ = std::move(*t);
    const fs::Path root = project_->root();
    vcs_pull_job_ = std::async(std::launch::async, [root] { return project::vcs_pull(root); });
    vcs_message_ = "Pulling...";
    vcs_message_is_error_ = false;
    return {};
}

bool Editor::vcs_pull_finished(int wait_ms) {
    if (!vcs_pull_job_.valid()) return true;
    if (vcs_pull_job_.wait_for(std::chrono::milliseconds(std::max(0, wait_ms))) != std::future_status::ready) return false;
    Result<std::string> r = vcs_pull_job_.get();
    if (!r) {
        vcs_message_ = r.error().message;
        vcs_message_is_error_ = true;
    } else {
        vcs_message_ = r->empty() ? std::string("Up to date") : r->substr(0, r->find('\n') == std::string::npos ? r->size() : r->find('\n'));
        vcs_message_is_error_ = false;
        // The pull may have changed the open scene's file: reopen it (there were no unsaved edits).
        if (project_ && !scene_path_.empty())
            if (auto p = project_->resolve(scene_path_))
                if (auto t = fs::read_text(*p, 64u << 20); t && *t != vcs_pull_scene_before_) {
                    const std::string rel = scene_path_;
                    if (Status st = open_scene(rel); !st) notify("Could not reopen the scene after the pull: " + st.error().message, true);
                    else notify("Reopened " + rel + " with the pulled changes");
                }
    }
    set_task_outcome(BackgroundTaskKind::VcsPull, vcs_message_is_error_ ? BackgroundTaskOutcome::Failed : BackgroundTaskOutcome::Done,
                     vcs_message_);
    (void)vcs_refresh();
    return true;
}

Status Editor::vcs_discard(const std::vector<std::string>& repo_paths) {
    if (!project_) return make_error(ErrorCode::InvalidArgument, "no project open");
    const std::string scene_file = vcs_scene_path();
    GAMUT_TRY_STATUS(project::vcs_discard(project_->root(), repo_paths));
    if (!scene_file.empty() && std::find(repo_paths.begin(), repo_paths.end(), scene_file) != repo_paths.end()) {
        const std::string rel = scene_path_;
        if (auto p = project_->resolve(rel); p && sfs::exists(*p)) GAMUT_TRY_STATUS(open_scene(rel));
    }
    vcs_message_ = std::format("Discarded {} file{}", repo_paths.size(), repo_paths.size() == 1 ? "" : "s");
    vcs_message_is_error_ = false;
    for (const std::string& p : repo_paths) vcs_unchecked_.erase(p);
    (void)vcs_refresh();
    return {};
}

Status Editor::vcs_start() {
    if (!project_) return make_error(ErrorCode::InvalidArgument, "no project open");
    GAMUT_TRY_STATUS(project::vcs_init(project_->root(), cli_executable()));
    vcs_message_ = "Version control started. Commit to save the first version.";
    vcs_message_is_error_ = false;
    return vcs_refresh();
}

Status Editor::vcs_install_merge_driver() {
    if (!project_) return make_error(ErrorCode::InvalidArgument, "no project open");
    auto r = project::install_merge_driver(project_->root(), cli_executable());
    if (!r) return std::move(r).error();
    vcs_message_ = r->message;
    vcs_message_is_error_ = !r->git_configured;
    return vcs_refresh();
}

Status Editor::begin_vcs_push() {
    if (!project_) return make_error(ErrorCode::InvalidArgument, "no project open");
    if (vcs_push_job_.valid()) return make_error(ErrorCode::InvalidArgument, "a push is already running");
    if (vcs_pull_job_.valid()) return make_error(ErrorCode::InvalidArgument, "wait for the pull to finish");
    const fs::Path root = project_->root();
    vcs_push_job_ = std::async(std::launch::async, [root] { return project::vcs_push(root); });
    vcs_message_ = "Pushing...";
    vcs_message_is_error_ = false;
    return {};
}

bool Editor::vcs_push_finished(int wait_ms) {
    if (!vcs_push_job_.valid()) return true;
    if (vcs_push_job_.wait_for(std::chrono::milliseconds(std::max(0, wait_ms))) != std::future_status::ready) return false;
    Result<project::VcsPushResult> r = vcs_push_job_.get();
    if (!r) {
        vcs_message_ = r.error().message;
        vcs_message_is_error_ = true;
    } else {
        vcs_message_ = r->set_upstream ? std::format("Pushed {} to {} (now tracking {}/{})", r->branch, r->remote, r->remote, r->branch)
                                       : std::format("Pushed {} to {}", r->branch, r->remote);
        vcs_message_is_error_ = false;
    }
    set_task_outcome(BackgroundTaskKind::VcsPush, vcs_message_is_error_ ? BackgroundTaskOutcome::Failed : BackgroundTaskOutcome::Done,
                     vcs_message_);
    (void)vcs_refresh();
    return true;
}

const std::vector<project::VcsBranch>& Editor::vcs_branches() {
    if (!vcs_branches_loaded_ && project_) {
        vcs_branches_loaded_ = true;
        if (auto b = project::vcs_branches(project_->root())) vcs_branches_ = std::move(*b);
        else vcs_branches_.clear();
        if (auto r = project::vcs_remote_only_branches(project_->root())) vcs_remote_branches_ = std::move(*r);
        else vcs_remote_branches_.clear();
    }
    return vcs_branches_;
}

const std::vector<std::string>& Editor::vcs_remote_only_branches() {
    (void)vcs_branches(); // loads both lists
    return vcs_remote_branches_;
}

Status Editor::vcs_checkout_remote_branch(std::string_view remote_branch) {
    if (!project_) return make_error(ErrorCode::InvalidArgument, "no project open");
    if (play_state_ != PlayState::Editing) return make_error(ErrorCode::InvalidArgument, "stop Play before changing branch");
    if (dirty()) return make_error(ErrorCode::InvalidArgument, "save or undo the scene's changes before switching branch");
    if (vcs_pull_job_.valid() || vcs_push_job_.valid()) return make_error(ErrorCode::InvalidArgument, "wait for the pull or push to finish");
    auto local = project::vcs_checkout_remote_branch(project_->root(), remote_branch);
    if (!local) return std::move(local).error();
    vcs_reopen_scene(std::format("on {}", *local));
    vcs_message_ = std::format("Switched to {} (tracking {})", *local, remote_branch);
    vcs_message_is_error_ = false;
    return vcs_refresh();
}

Status Editor::vcs_create_branch(std::string_view name) {
    if (!project_) return make_error(ErrorCode::InvalidArgument, "no project open");
    if (play_state_ != PlayState::Editing) return make_error(ErrorCode::InvalidArgument, "stop Play before changing branch");
    GAMUT_TRY_STATUS(project::vcs_create_branch(project_->root(), name));
    vcs_message_ = std::format("Created branch {} and switched to it. Your changes come with you.", name);
    vcs_message_is_error_ = false;
    return vcs_refresh();
}

// The open scene now shows the file's new version, or a new scene when the file is gone (so the
// old content is not saved over it by accident).
void Editor::vcs_reopen_scene(std::string_view where) {
    if (!project_) return;
    if (const std::string rel = scene_path_; !rel.empty()) {
        auto p = project_->resolve(rel);
        std::error_code ec;
        if (p && sfs::exists(*p, ec)) {
            if (Status st = open_scene(rel); !st) notify(std::format("Could not reopen {} {}: {}", rel, where, st.error().message), true);
        } else {
            new_scene();
            notify(std::format("{} does not exist {}; a new scene is open", rel, where));
        }
    }
}

Status Editor::vcs_switch_branch(std::string_view name) {
    if (!project_) return make_error(ErrorCode::InvalidArgument, "no project open");
    if (play_state_ != PlayState::Editing) return make_error(ErrorCode::InvalidArgument, "stop Play before changing branch");
    if (dirty()) return make_error(ErrorCode::InvalidArgument, "save or undo the scene's changes before switching branch");
    if (vcs_pull_job_.valid() || vcs_push_job_.valid()) return make_error(ErrorCode::InvalidArgument, "wait for the pull or push to finish");
    GAMUT_TRY_STATUS(project::vcs_switch_branch(project_->root(), name));
    vcs_reopen_scene(std::format("on {}", name));
    vcs_message_ = std::format("Switched to {}", name);
    vcs_message_is_error_ = false;
    return vcs_refresh();
}

Result<project::VcsMergeResult> Editor::vcs_merge_branch(std::string_view name) {
    if (!project_) return make_error(ErrorCode::InvalidArgument, "no project open");
    if (play_state_ != PlayState::Editing) return make_error(ErrorCode::InvalidArgument, "stop Play before merging");
    if (dirty()) return make_error(ErrorCode::InvalidArgument, "save or undo the scene's changes before merging");
    if (vcs_pull_job_.valid() || vcs_push_job_.valid()) return make_error(ErrorCode::InvalidArgument, "wait for the pull or push to finish");
    auto r = project::vcs_merge(project_->root(), name);
    if (!r) return std::move(r).error();
    const std::string current = vcs_ ? vcs_->branch : std::string();
    if (!r->conflicts.empty()) {
        vcs_message_ = std::format("Merging {} left {} conflict{}: fix {} and commit, or Abort Merge", name, r->conflicts.size(),
                                   r->conflicts.size() == 1 ? "" : "s", r->conflicts.size() == 1 ? "it" : "them");
        vcs_message_is_error_ = true;
    } else if (r->up_to_date) {
        vcs_message_ = std::format("{} has nothing new for {}", name, current.empty() ? std::string("this branch") : current);
        vcs_message_is_error_ = false;
    } else {
        vcs_message_ = std::format("Merged {} into {} ({})", name, current.empty() ? std::string("this branch") : current, r->commit);
        vcs_message_is_error_ = false;
    }
    // The merge may have changed the open scene's file, or written conflict markers into it.
    if (!r->up_to_date) {
        if (const std::string rel = scene_path_; !rel.empty()) {
            auto p = project_->resolve(rel);
            std::error_code ec;
            if (p && sfs::exists(*p, ec)) {
                if (Status st = open_scene(rel); !st) notify(std::format("Could not reopen {} after the merge: {}", rel, st.error().message), true);
            }
        }
    }
    (void)vcs_refresh();
    return r;
}

Status Editor::vcs_abort_merge() {
    if (!project_) return make_error(ErrorCode::InvalidArgument, "no project open");
    if (play_state_ != PlayState::Editing) return make_error(ErrorCode::InvalidArgument, "stop Play before aborting the merge");
    GAMUT_TRY_STATUS(project::vcs_merge_abort(project_->root()));
    if (const std::string rel = scene_path_; !rel.empty()) {
        auto p = project_->resolve(rel);
        std::error_code ec;
        if (p && sfs::exists(*p, ec)) (void)open_scene(rel);
    }
    vcs_message_ = "Merge aborted; everything is as it was before it";
    vcs_message_is_error_ = false;
    return vcs_refresh();
}

Status Editor::vcs_resolve_conflict(std::string_view repo_path, project::VcsResolve how) {
    if (!project_) return make_error(ErrorCode::InvalidArgument, "no project open");
    if (play_state_ != PlayState::Editing) return make_error(ErrorCode::InvalidArgument, "stop Play before resolving conflicts");
    // The open scene would otherwise keep (and later save over) the version shown before.
    const bool open_scene_file = !scene_path_.empty() && vcs_ && (vcs_->prefix + scene_path_) == repo_path;
    if (open_scene_file && dirty())
        return make_error(ErrorCode::InvalidArgument, "the open scene has unsaved edits; save or undo them first");
    GAMUT_TRY_STATUS(project::vcs_resolve_conflict(project_->root(), repo_path, how));
    if (open_scene_file && how != project::VcsResolve::AsIs) {
        std::error_code ec;
        if (auto p = project_->resolve(scene_path_); p && sfs::exists(*p, ec)) (void)open_scene(scene_path_);
    }
    vcs_message_ = std::format("{}: {}", repo_path,
                               how == project::VcsResolve::Mine     ? "kept your version"
                               : how == project::VcsResolve::Theirs ? "took the merged branch's version"
                                                                    : "marked resolved");
    vcs_message_is_error_ = false;
    vcs_diffs_.clear();
    return vcs_refresh();
}

Status Editor::vcs_delete_branch(std::string_view name, bool force) {
    if (!project_) return make_error(ErrorCode::InvalidArgument, "no project open");
    GAMUT_TRY_STATUS(project::vcs_delete_branch(project_->root(), name, force));
    vcs_message_ = std::format("Deleted branch {}{}", name, force ? " and its unmerged commits" : "");
    vcs_message_is_error_ = false;
    return vcs_refresh();
}

Result<std::vector<project::VcsCommitFile>> Editor::vcs_commit_files(std::string_view commit, std::string_view base) {
    if (!project_) return make_error(ErrorCode::InvalidArgument, "no project open");
    const std::string key = std::format("{}..{}", base, commit);
    if (auto it = vcs_commit_files_.find(key); it != vcs_commit_files_.end()) return it->second;
    auto r = project::vcs_commit_files(project_->root(), commit, base);
    if (!r) return std::move(r).error();
    vcs_commit_files_[key] = *r;
    return r;
}

Result<project::LineDiff> Editor::vcs_commit_diff(std::string_view commit, std::string_view repo_path, std::string_view base) {
    if (!project_) return make_error(ErrorCode::InvalidArgument, "no project open");
    const std::string key = std::format("{}..{}:{}", base, commit, repo_path);
    if (auto it = vcs_commit_diffs_.find(key); it != vcs_commit_diffs_.end()) return it->second;
    auto r = project::vcs_commit_diff(project_->root(), commit, repo_path, base);
    if (!r) return std::move(r).error();
    vcs_commit_diffs_[key] = *r;
    return r;
}

Status Editor::vcs_rename_branch(std::string_view from, std::string_view to) {
    if (!project_) return make_error(ErrorCode::InvalidArgument, "no project open");
    GAMUT_TRY_STATUS(project::vcs_rename_branch(project_->root(), from, to));
    vcs_message_ = std::format("Renamed {} to {}", from, to);
    vcs_message_is_error_ = false;
    return vcs_refresh();
}

const std::vector<project::VcsStash>& Editor::vcs_stashes() {
    if (!vcs_stashes_loaded_ && project_) {
        vcs_stashes_loaded_ = true;
        if (auto l = project::vcs_stashes(project_->root())) vcs_stashes_ = std::move(*l);
        else vcs_stashes_.clear();
    }
    return vcs_stashes_;
}

Status Editor::vcs_stash(std::string_view message, bool include_untracked) {
    if (!project_) return make_error(ErrorCode::InvalidArgument, "no project open");
    if (play_state_ != PlayState::Editing) return make_error(ErrorCode::InvalidArgument, "stop Play before stashing");
    if (dirty()) return make_error(ErrorCode::InvalidArgument, "save or undo the scene's changes before stashing");
    if (vcs_pull_job_.valid() || vcs_push_job_.valid()) return make_error(ErrorCode::InvalidArgument, "wait for the pull or push to finish");
    GAMUT_TRY_STATUS(project::vcs_stash(project_->root(), message, include_untracked));
    vcs_reopen_scene("after stashing");
    vcs_message_ = "Changes stashed; the project is back at the last commit";
    vcs_message_is_error_ = false;
    return vcs_refresh();
}

Result<project::VcsStashApply> Editor::vcs_stash_apply(std::size_t index, bool pop) {
    if (!project_) return make_error(ErrorCode::InvalidArgument, "no project open");
    if (play_state_ != PlayState::Editing) return make_error(ErrorCode::InvalidArgument, "stop Play before applying a stash");
    if (dirty()) return make_error(ErrorCode::InvalidArgument, "save or undo the scene's changes before applying a stash");
    if (vcs_pull_job_.valid() || vcs_push_job_.valid()) return make_error(ErrorCode::InvalidArgument, "wait for the pull or push to finish");
    auto r = project::vcs_stash_apply(project_->root(), index, pop);
    if (!r) return std::move(r).error();
    vcs_reopen_scene("after applying the stash");
    if (r->conflicts.empty()) {
        vcs_message_ = pop ? "Stash applied and dropped" : "Stash applied (kept in the list)";
        vcs_message_is_error_ = false;
    } else {
        vcs_message_ = std::format("The stash conflicts with {} file{}; it is kept. Fix the conflict markers, or discard the changes.",
                                   r->conflicts.size(), r->conflicts.size() == 1 ? "" : "s");
        vcs_message_is_error_ = true;
    }
    if (Status st = vcs_refresh(); !st) return std::move(st).error();
    return r;
}

Status Editor::vcs_stash_drop(std::size_t index) {
    if (!project_) return make_error(ErrorCode::InvalidArgument, "no project open");
    GAMUT_TRY_STATUS(project::vcs_stash_drop(project_->root(), index));
    vcs_message_ = "Stash dropped";
    vcs_message_is_error_ = false;
    return vcs_refresh();
}

Result<std::vector<project::VcsCommit>> Editor::vcs_history(std::string_view repo_path) {
    if (!project_) return make_error(ErrorCode::InvalidArgument, "no project open");
    if (auto it = vcs_history_.find(std::string(repo_path)); it != vcs_history_.end()) return it->second;
    auto log = project::vcs_log(project_->root(), 100, repo_path);
    if (!log) return std::move(log).error();
    vcs_history_[std::string(repo_path)] = *log;
    return log;
}

Status Editor::vcs_restore_version(std::string_view commit, std::string_view repo_path) {
    if (!project_) return make_error(ErrorCode::InvalidArgument, "no project open");
    if (play_state_ != PlayState::Editing) return make_error(ErrorCode::InvalidArgument, "stop Play first");
    const bool is_scene = !repo_path.empty() && repo_path == vcs_scene_path();
    if (is_scene && dirty()) return make_error(ErrorCode::InvalidArgument, "save or undo the scene's changes first");
    GAMUT_TRY_STATUS(project::vcs_restore_file(project_->root(), commit, repo_path));
    if (is_scene) {
        const std::string rel = scene_path_;
        GAMUT_TRY_STATUS(open_scene(rel));
    }
    vcs_message_ = std::format("Restored {} from {}. Review it, then commit to keep it or Discard to undo.", repo_path, commit.substr(0, 7));
    vcs_message_is_error_ = false;
    return vcs_refresh();
}

Result<project::LineDiff> Editor::vcs_line_diff(std::string_view repo_path) {
    if (!project_ || !vcs_ || !vcs_->repository) return make_error(ErrorCode::InvalidArgument, "no repository");
    if (auto it = vcs_line_diffs_.find(std::string(repo_path)); it != vcs_line_diffs_.end()) return it->second;
    auto d = project::vcs_line_diff(project_->root(), repo_path);
    if (!d) return std::move(d).error();
    vcs_line_diffs_[std::string(repo_path)] = *d;
    return d;
}

// ---- conflict blocks and blame (ADR-1151) ------------------------------------------------------

Result<std::vector<project::ConflictBlock>> Editor::vcs_conflict_blocks(std::string_view repo_path) {
    if (!project_) return make_error(ErrorCode::InvalidArgument, "no project open");
    return project::vcs_conflict_blocks(project_->root(), repo_path);
}

Result<std::size_t> Editor::vcs_pick_conflict(std::string_view repo_path, std::size_t index, project::ConflictPick pick) {
    if (!project_) return make_error(ErrorCode::InvalidArgument, "no project open");
    if (play_state_ != PlayState::Editing) return make_error(ErrorCode::InvalidArgument, "stop Play before resolving conflicts");
    const bool open_scene_file = !scene_path_.empty() && vcs_ && (vcs_->prefix + scene_path_) == repo_path;
    if (open_scene_file && dirty())
        return make_error(ErrorCode::InvalidArgument, "the open scene has unsaved edits; save or undo them first");
    auto left = project::vcs_pick_conflict(project_->root(), repo_path, index, pick);
    if (!left) return left;
    if (open_scene_file && *left == 0) {
        std::error_code ec;
        if (auto p = project_->resolve(scene_path_); p && sfs::exists(*p, ec)) (void)open_scene(scene_path_);
    }
    vcs_message_ = *left == 0 ? std::format("{}: no conflicts left; Mark Resolved to stage it", repo_path)
                              : std::format("{}: took {} ({} conflict{} left)", repo_path, project::to_string(pick), *left, *left == 1 ? "" : "s");
    vcs_message_is_error_ = false;
    vcs_line_diffs_.erase(std::string(repo_path));
    vcs_conflict_cache_.erase(std::string(repo_path));
    return left;
}

Result<std::vector<project::BlameLine>> Editor::vcs_blame(std::string_view repo_path) {
    if (!project_) return make_error(ErrorCode::InvalidArgument, "no project open");
    if (auto it = vcs_blames_.find(std::string(repo_path)); it != vcs_blames_.end()) return it->second;
    auto b = project::vcs_blame(project_->root(), repo_path);
    if (!b) return std::move(b).error();
    vcs_blames_[std::string(repo_path)] = *b;
    return b;
}

namespace {
// Added, removed and hunk lines of a diff in a scrolling box (ADR-1050, ADR-1183).
void draw_line_diff(const project::LineDiff& ld, const char* id = "##vcslines") {
    if (ld.binary) {
        ImGui::TextColored(tk::kTextMuted, "Binary file; compare it with an image or model viewer.");
        return;
    }
    ImGui::TextColored(tk::kTextMuted, "%s", std::format("+{} -{} lines", ld.added, ld.removed).c_str());
    if (ImGui::BeginChild(id, ImVec2(0, std::min(240.0f, 18.0f * static_cast<float>(ld.lines.size()) + 8.0f)), ImGuiChildFlags_Borders,
                          ImGuiWindowFlags_HorizontalScrollbar)) {
        ImGui::PushTextWrapPos(-1.0f);
        for (const project::DiffLine& l : ld.lines) {
            switch (l.kind) {
            case project::DiffLineKind::Added: ImGui::TextColored(tk::kSuccess, "+ %s", l.text.c_str()); break;
            case project::DiffLineKind::Removed: ImGui::TextColored(tk::kDanger, "- %s", l.text.c_str()); break;
            case project::DiffLineKind::Hunk: ImGui::TextColored(tk::kTextMuted, "%s", l.text.c_str()); break;
            default: ImGui::Text("  %s", l.text.c_str()); break;
            }
        }
        if (ld.truncated) ImGui::TextColored(tk::kTextMuted, "... more lines not shown");
        ImGui::PopTextWrapPos();
    }
    ImGui::EndChild();
}
} // namespace

void Editor::draw_conflict_blocks(const std::string& repo_path) {
    auto it = vcs_conflict_cache_.find(repo_path);
    if (it == vcs_conflict_cache_.end()) {
        auto blocks = vcs_conflict_blocks(repo_path);
        if (!blocks) {
            ImGui::Indent();
            ImGui::TextColored(tk::kWarning, "%s", blocks.error().message.c_str());
            ImGui::Unindent();
            return;
        }
        it = vcs_conflict_cache_.emplace(repo_path, std::move(*blocks)).first;
    }
    const std::vector<project::ConflictBlock>& blocks = it->second;
    ImGui::Indent();
    if (blocks.empty()) {
        ImGui::TextColored(tk::kSuccess, "No conflict markers left; Mark Resolved stages the file.");
        ImGui::Unindent();
        return;
    }
    std::optional<std::pair<std::size_t, project::ConflictPick>> pick;
    const float h = std::min(8.0f, 1.0f + static_cast<float>(std::ranges::count(blocks.front().mine, '\n'))) * ImGui::GetTextLineHeightWithSpacing();
    for (std::size_t i = 0; i < blocks.size(); ++i) {
        const project::ConflictBlock& b = blocks[i];
        ImGui::PushID(static_cast<int>(i));
        ImGui::TextColored(tk::kTextMuted, "Conflict %zu of %zu, lines %zu-%zu", i + 1, blocks.size(), b.first_line, b.last_line);
        if (ImGui::BeginTable("##sides", 2, ImGuiTableFlags_BordersOuter | ImGuiTableFlags_BordersInnerV | ImGuiTableFlags_SizingStretchSame)) {
            ImGui::TableSetupColumn(std::format("Mine ({})", b.mine_label.empty() ? "this branch" : b.mine_label).c_str());
            ImGui::TableSetupColumn(std::format("Theirs ({})", b.theirs_label.empty() ? "merged branch" : b.theirs_label).c_str());
            ImGui::TableHeadersRow();
            ImGui::TableNextRow();
            const auto side = [&](const char* id, const std::string& text) {
                if (ImGui::BeginChild(id, ImVec2(0, std::max(h, ImGui::GetTextLineHeightWithSpacing() * 2.0f)), ImGuiChildFlags_None,
                                      ImGuiWindowFlags_HorizontalScrollbar)) {
                    if (text.empty()) ImGui::TextColored(tk::kTextMuted, "(nothing: removed on this side)");
                    else ImGui::TextUnformatted(text.data(), text.data() + text.size());
                }
                ImGui::EndChild();
            };
            ImGui::TableSetColumnIndex(0);
            side("##mine", b.mine);
            ImGui::TableSetColumnIndex(1);
            side("##theirs", b.theirs);
            ImGui::EndTable();
        }
        if (b.has_base && ImGui::TreeNode("Before both changes")) {
            ImGui::TextUnformatted(b.base.data(), b.base.data() + b.base.size());
            ImGui::TreePop();
        }
        if (ImGui::SmallButton("Keep Mine")) pick.emplace(i, project::ConflictPick::Mine);
        ImGui::SameLine();
        if (ImGui::SmallButton("Take Theirs")) pick.emplace(i, project::ConflictPick::Theirs);
        ImGui::SameLine();
        if (ImGui::SmallButton("Both, Mine First")) pick.emplace(i, project::ConflictPick::MineThenTheirs);
        ImGui::SameLine();
        if (ImGui::SmallButton("Both, Theirs First")) pick.emplace(i, project::ConflictPick::TheirsThenMine);
        ImGui::PopID();
    }
    ImGui::Unindent();
    if (pick)
        if (auto r = vcs_pick_conflict(repo_path, pick->first, pick->second); !r) {
            vcs_message_ = r.error().message;
            vcs_message_is_error_ = true;
        }
}

void Editor::draw_blame(const std::string& repo_path) {
    auto blame = vcs_blame(repo_path);
    if (!blame) {
        ImGui::TextColored(tk::kWarning, "%s", blame.error().message.c_str());
        return;
    }
    const std::vector<project::BlameLine>& lines = *blame;
    const float h = std::min(16.0f, static_cast<float>(lines.size()) + 1.5f) * ImGui::GetTextLineHeightWithSpacing();
    constexpr ImGuiTableFlags kFlags = ImGuiTableFlags_ScrollY | ImGuiTableFlags_ScrollX | ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerV |
                                       ImGuiTableFlags_SizingFixedFit;
    if (!ImGui::BeginTable("##blame", 5, kFlags, ImVec2(0, h))) return;
    ImGui::TableSetupScrollFreeze(0, 1);
    ImGui::TableSetupColumn("Line");
    ImGui::TableSetupColumn("Commit");
    ImGui::TableSetupColumn("Author");
    ImGui::TableSetupColumn("Date");
    ImGui::TableSetupColumn("Text", ImGuiTableColumnFlags_WidthStretch);
    ImGui::TableHeadersRow();
    ImGuiListClipper clip;
    clip.Begin(static_cast<int>(lines.size()));
    while (clip.Step()) {
        for (int r = clip.DisplayStart; r < clip.DisplayEnd; ++r) {
            const project::BlameLine& l = lines[static_cast<std::size_t>(r)];
            // A commit's first line names it; the rest of its run stays quiet, like other blame views.
            const bool first = r == 0 || lines[static_cast<std::size_t>(r - 1)].hash != l.hash;
            ImGui::TableNextRow();
            ImGui::TableSetColumnIndex(0);
            ImGui::TextColored(tk::kTextMuted, "%zu", l.line);
            ImGui::TableSetColumnIndex(1);
            if (l.uncommitted) ImGui::TextColored(tk::kWarning, "%s", first ? "not committed" : "");
            else ImGui::TextColored(first ? tk::kInfo : tk::kTextMuted, "%s", first ? l.short_hash.c_str() : "");
            if (!l.uncommitted && ImGui::IsItemHovered()) kit::tooltip(std::format("{}\n{} on {}", l.summary, l.author, l.date).c_str());
            ImGui::TableSetColumnIndex(2);
            ImGui::TextUnformatted(first && !l.uncommitted ? l.author.c_str() : "");
            ImGui::TableSetColumnIndex(3);
            ImGui::TextColored(tk::kTextMuted, "%s", first && !l.uncommitted ? l.date.c_str() : "");
            ImGui::TableSetColumnIndex(4);
            ImGui::TextUnformatted(l.text.c_str());
        }
    }
    ImGui::EndTable();
}

void Editor::draw_version_control_panel() {
    if (!show_version_control_) {
        vcs_.reset(); // re-read when the panel opens again
        return;
    }
    ImGui::SetNextWindowSize(ImVec2(460, 620), ImGuiCond_FirstUseEver);
    if (!ImGui::Begin(panel_title(Panel::VersionControl), &show_version_control_)) {
        ImGui::End();
        return;
    }
    if (vcs_pull_job_.valid()) (void)vcs_pull_finished(0);
    if (vcs_push_job_.valid()) (void)vcs_push_finished(0);
    if (!project_) {
        ImGui::TextColored(tk::kTextMuted, "Open a project to see its version control.");
        ImGui::End();
        return;
    }
    // The first status is read at once; the periodic one runs in the background (ADR-1189).
    if (vcs_refresh_job_.valid()) (void)vcs_background_refresh_finished(0);
    if (!vcs_) {
        (void)vcs_refresh();
    } else if (!vcs_pull_job_.valid() && !vcs_push_job_.valid() && !vcs_refresh_job_.valid() &&
               std::chrono::steady_clock::now() - vcs_refreshed_ > kRefreshEvery) {
        begin_vcs_background_refresh();
    }
    ImGui::PushTextWrapPos(0);
    const auto message = [&] {
        if (vcs_message_.empty()) return;
        ImGui::TextColored(vcs_message_is_error_ ? tk::kDanger : tk::kSuccess, "%s", vcs_message_.c_str());
    };
    if (!vcs_ || !vcs_->git_found) {
        ImGui::TextColored(tk::kTextMuted, "git was not found. Install git (git-scm.com) to keep versions of your project, share it "
                                           "and merge scenes with others, then reopen this panel.");
        message();
        ImGui::PopTextWrapPos();
        ImGui::End();
        return;
    }
    if (!vcs_->repository) {
        ImGui::TextColored(tk::kTextMuted, "This project is not under version control yet. Starting it keeps every committed version "
                                           "of your scenes and assets, lets you undo past a crash and share the project. Scenes merge "
                                           "object by object when two people edit them.");
        if (kit::icon_text_button("Start Version Control", kit::Icon::Plus, true, true, ImVec2(-1, 0))) {
            if (Status st = vcs_start(); !st) {
                vcs_message_ = st.error().message;
                vcs_message_is_error_ = true;
            }
        }
        message();
        ImGui::PopTextWrapPos();
        ImGui::End();
        return;
    }
    const project::VcsStatus& st = *vcs_;

    // --- A merge waiting for its conflicts (ADR-1100) -------------------------------------------
    if (vcs_merging_) {
        kit::icon(kit::Icon::Warning, tk::kWarning);
        ImGui::SameLine();
        ImGui::PushTextWrapPos(0);
        if (vcs_merge_conflicts_.empty())
            ImGui::TextColored(tk::kWarning, "Merge in progress: every conflict is resolved; commit to finish it.");
        else
            ImGui::TextColored(tk::kWarning, "Merge in progress: %zu file%s with conflicts. Fix them, then commit.", vcs_merge_conflicts_.size(),
                               vcs_merge_conflicts_.size() == 1 ? "" : "s");
        ImGui::PopTextWrapPos();
        // ADR-1064: resolve each file here instead of in a terminal.
        std::optional<std::pair<std::string, project::VcsResolve>> resolve;
        for (const std::string& f : vcs_merge_conflicts_) {
            ImGui::PushID(f.c_str());
            ImGui::BulletText("%s", f.c_str());
            ImGui::SameLine();
            if (ImGui::SmallButton("Keep Mine")) resolve.emplace(f, project::VcsResolve::Mine);
            kit::tooltip("Uses this branch's version of the file and throws away the other branch's changes to it");
            ImGui::SameLine();
            if (ImGui::SmallButton("Take Theirs")) resolve.emplace(f, project::VcsResolve::Theirs);
            kit::tooltip("Uses the merged branch's version of the file and throws away this branch's changes to it");
            ImGui::SameLine();
            if (ImGui::SmallButton("Mark Resolved")) resolve.emplace(f, project::VcsResolve::AsIs);
            kit::tooltip("Keeps the file as it is now, after you fixed it by hand (scenes and prefabs: as the Gamut "
                         "merge wrote them, with your values where both changed)");
            ImGui::SameLine();
            const bool shown = vcs_conflicts_shown_.contains(f);
            if (ImGui::SmallButton(shown ? "Hide Conflicts" : "Show Conflicts")) {
                if (shown) vcs_conflicts_shown_.erase(f);
                else vcs_conflicts_shown_.insert(f);
            }
            kit::tooltip("Lists each conflicting part of the file with both versions side by side, to pick one part at a time");
            if (shown) draw_conflict_blocks(f);
            ImGui::PopID();
        }
        if (resolve)
            if (Status s = vcs_resolve_conflict(resolve->first, resolve->second); !s) {
                vcs_message_ = s.error().message;
                vcs_message_is_error_ = true;
            }
        if (ImGui::SmallButton("Abort Merge")) {
            if (Status s = vcs_abort_merge(); !s) {
                vcs_message_ = s.error().message;
                vcs_message_is_error_ = true;
            }
        }
        kit::tooltip("Throws the merge away and puts every file back as it was before it");
        ImGui::Separator();
    }

    // --- Branch, sync and set-up ---------------------------------------------------------------
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted("Branch");
    ImGui::SameLine();
    ImGui::SetNextItemWidth(170);
    const std::string branch_label = st.branch.empty() ? std::string("(detached)") : st.branch;
    if (ImGui::BeginCombo("##vcsbranch", branch_label.c_str())) {
        for (const project::VcsBranch& b : vcs_branches()) {
            std::string item = b.upstream.empty() ? b.name : std::format("{}  ({})", b.name, b.upstream);
            if (ImGui::Selectable(item.c_str(), b.current) && !b.current) {
                if (Status s = vcs_switch_branch(b.name); !s) {
                    vcs_message_ = s.error().message;
                    vcs_message_is_error_ = true;
                }
            }
            if (ImGui::BeginPopupContextItem()) { // ADR-1100, ADR-1182
                if (ImGui::IsWindowAppearing()) vcs_rename_buf_ = b.name;
                ImGui::SetNextItemWidth(160);
                const bool go = ImGui::InputText("##rename", &vcs_rename_buf_, ImGuiInputTextFlags_EnterReturnsTrue);
                ImGui::SameLine();
                if ((ImGui::SmallButton("Rename") || go) && !vcs_rename_buf_.empty() && vcs_rename_buf_ != b.name) {
                    if (Status s = vcs_rename_branch(b.name, vcs_rename_buf_); !s) {
                        vcs_message_ = s.error().message;
                        vcs_message_is_error_ = true;
                    }
                    ImGui::CloseCurrentPopup();
                }
                kit::tooltip("Renames the local branch; the remote branch keeps its name");
                if (b.current) {
                    ImGui::EndPopup();
                    continue;
                }
                ImGui::Separator();
                const std::string merge = std::format("Merge {} into {}", b.name, branch_label);
                if (ImGui::MenuItem(merge.c_str(), nullptr, false, !vcs_merging_)) {
                    if (auto m = vcs_merge_branch(b.name); !m) {
                        vcs_message_ = m.error().message;
                        vcs_message_is_error_ = true;
                    }
                }
                ImGui::Separator();
                if (ImGui::MenuItem("Delete Branch")) {
                    if (Status s = vcs_delete_branch(b.name); !s) {
                        vcs_message_ = s.error().message;
                        vcs_message_is_error_ = true;
                    }
                }
                if (ImGui::MenuItem("Force Delete (loses its unmerged commits)")) {
                    if (Status s = vcs_delete_branch(b.name, true); !s) {
                        vcs_message_ = s.error().message;
                        vcs_message_is_error_ = true;
                    }
                }
                ImGui::EndPopup();
            }
        }
        // ADR-1184: branches only the remote has; choosing one makes a local tracking branch.
        if (const auto& remote_only = vcs_remote_only_branches(); !remote_only.empty()) {
            ImGui::Separator();
            ImGui::TextColored(tk::kTextMuted, "On the remote only");
            std::string pick;
            for (const std::string& rb : remote_only)
                if (ImGui::Selectable(rb.c_str())) pick = rb;
            if (!pick.empty()) {
                if (Status s = vcs_checkout_remote_branch(pick); !s) {
                    vcs_message_ = s.error().message;
                    vcs_message_is_error_ = true;
                }
            }
        }
        ImGui::Separator();
        ImGui::SetNextItemWidth(160);
        const bool enter = ImGui::InputTextWithHint("##newbranch", "new branch name", &vcs_new_branch_, ImGuiInputTextFlags_EnterReturnsTrue);
        ImGui::SameLine();
        if ((ImGui::SmallButton("Create") || enter) && !vcs_new_branch_.empty()) {
            if (Status s = vcs_create_branch(vcs_new_branch_); !s) {
                vcs_message_ = s.error().message;
                vcs_message_is_error_ = true;
            } else {
                vcs_new_branch_.clear();
            }
            ImGui::CloseCurrentPopup();
        }
        ImGui::EndCombo();
    }
    kit::tooltip("Switch branch (save the scene and commit or discard tracked changes first), or type a name to start a new branch "
                 "from here; your uncommitted changes come with you. Right-click another branch to merge or delete it.");
    ImGui::SameLine();
    if (!st.upstream.empty()) {
        ImGui::SameLine();
        ImGui::TextColored(tk::kTextMuted, "%s", std::format("tracks {}  {} ahead, {} behind", st.upstream, st.ahead, st.behind).c_str());
    } else if (!st.no_commits) {
        ImGui::SameLine();
        ImGui::TextColored(tk::kTextMuted, "(no remote branch)");
    }
    const bool pulling = vcs_pull_job_.valid();
    const bool can_pull = !st.upstream.empty() && !pulling && !dirty() && play_state_ == PlayState::Editing;
    if (kit::icon_text_button(pulling ? "Pulling..." : "Pull", kit::Icon::Network, false, can_pull)) {
        if (Status s = begin_vcs_pull(); !s) {
            vcs_message_ = s.error().message;
            vcs_message_is_error_ = true;
        }
    }
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
        ImGui::SetTooltip("%s", st.upstream.empty() ? "No remote branch to pull from"
                                : dirty()          ? "Save the scene first"
                                                   : "Fast-forward to the remote branch (never rewrites your commits)");
    ImGui::SameLine();
    const bool pushing = vcs_push_job_.valid();
    const bool can_push = !st.no_commits && !st.branch.empty() && !pushing && !pulling && (st.upstream.empty() || st.ahead > 0);
    if (kit::icon_text_button(pushing ? "Pushing..." : (st.ahead > 0 ? std::format("Push {}", st.ahead).c_str() : "Push"), kit::Icon::Network,
                              false, can_push)) {
        if (Status s = begin_vcs_push(); !s) {
            vcs_message_ = s.error().message;
            vcs_message_is_error_ = true;
        }
    }
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
        ImGui::SetTooltip("%s", st.no_commits         ? "Commit something first"
                                : st.upstream.empty() ? "Publish this branch to the remote and track it"
                                : st.ahead == 0       ? "Nothing to push"
                                                      : "Send your commits to the remote (never forced; Pull first if it has new commits)");
    ImGui::SameLine();
    if (ImGui::Button("Refresh")) (void)vcs_refresh();
    ImGui::SameLine();
    if (ImGui::Button("Set Up Scene Merging")) {
        if (Status s = vcs_install_merge_driver(); !s) {
            vcs_message_ = s.error().message;
            vcs_message_is_error_ = true;
        }
    }
    kit::tooltip("Registers `gamut merge` for this clone so two people's edits to one scene merge object by object. "
                 "Each clone runs this once.");
    ImGui::SameLine();
    if (ImGui::Button("Add CI Workflow")) {
        // ADR-0604: the same file as `gamut ci`; an existing workflow is kept.
        project::CiOptions o;
        o.artifact = project::ci_artifact_name(project_->settings().name);
        auto w = project::write_ci_recipe(project_->root(), o);
        vcs_message_is_error_ = !w;
        vcs_message_ = !w           ? w.error().message
                       : w->written ? std::format("Wrote {}: every push checks, simulates, replays tests/*.vcapture and exports the game. "
                                                  "Commit it to turn it on.",
                                                  w->file.string())
                                    : std::format("{} already exists; `gamut ci --force` replaces it.", w->file.string());
        (void)vcs_refresh();
    }
    kit::tooltip("Writes .github/workflows/gamut.yml: GitHub Actions builds Gamut, then imports, checks, simulates, replays recorded "
                 "sessions and exports the game on every push. For GitLab, run `gamut ci <project> --provider gitlab`.");
    message();
    ImGui::Separator();

    // --- Changed files -------------------------------------------------------------------------
    std::size_t conflicts = 0;
    for (const auto& f : st.files) conflicts += f.change == project::VcsChange::Conflicted;
    if (st.files.empty()) {
        ImGui::TextColored(tk::kTextMuted, st.no_commits ? "Nothing to commit yet." : "No changes since the last commit.");
    } else {
        ImGui::Text("%zu changed file%s", st.files.size(), st.files.size() == 1 ? "" : "s");
        if (conflicts)
            ImGui::TextColored(tk::kDanger, "%zu file%s with merge conflicts: fix them (scenes: `gamut merge`), then commit.", conflicts,
                               conflicts == 1 ? "" : "s");
        ImGui::SameLine();
        if (ImGui::SmallButton("All")) vcs_unchecked_.clear();
        ImGui::SameLine();
        if (ImGui::SmallButton("None"))
            for (const auto& f : st.files) vcs_unchecked_.insert(f.path);
        const std::string scene_file = vcs_scene_path();
        if (ImGui::BeginChild("##vcsfiles", ImVec2(0, std::min(260.0f, 26.0f * static_cast<float>(st.files.size()) + 8.0f)), ImGuiChildFlags_Borders)) {
            for (const auto& f : st.files) {
                ImGui::PushID(f.path.c_str());
                bool on = !vcs_unchecked_.count(f.path);
                if (ImGui::Checkbox("##on", &on)) {
                    if (on) vcs_unchecked_.erase(f.path);
                    else vcs_unchecked_.insert(f.path);
                }
                ImGui::SameLine();
                ImGui::TextColored(change_color(f.change), "%-9s", project::to_string(f.change));
                ImGui::SameLine();
                std::string label = f.from.empty() ? f.path : f.from + " -> " + f.path;
                if (f.path == scene_file) label += dirty() ? "  (open, unsaved)" : "  (open)";
                const project::VcsLock* held = project::find_lock(lock_state(project_->root()).locks, f.path);
                if (held) label += held->ours ? "  (locked by you)" : std::format("  (locked by {})", held->owner.empty() ? "someone" : held->owner);
                if (held && !held->ours) ImGui::PushStyleColor(ImGuiCol_Text, tk::kWarning);
                if (ImGui::Selectable(label.c_str(), vcs_selected_ == f.path)) vcs_selected_ = f.path;
                if (held && !held->ours) ImGui::PopStyleColor();
                ImGui::PopID();
            }
        }
        ImGui::EndChild();
    }

    // --- What changed in the selected file -----------------------------------------------------
    const auto sel = std::find_if(st.files.begin(), st.files.end(), [&](const project::VcsFile& f) { return f.path == vcs_selected_; });
    if (sel != st.files.end() && ImGui::CollapsingHeader(("Changes: " + sel->path + "###vcsdiff").c_str(), ImGuiTreeNodeFlags_DefaultOpen)) {
        if (sel->change == project::VcsChange::Deleted) {
            ImGui::TextColored(tk::kDanger, "Deleted since the last commit.");
        } else if (!structured(sel->path)) {
            if (auto ld = vcs_line_diff(sel->path)) draw_line_diff(*ld);
            else ImGui::TextColored(tk::kWarning, "%s", ld.error().message.c_str());
        } else if (auto d = vcs_file_diff(sel->path); !d) {
            ImGui::TextColored(tk::kWarning, "%s", d.error().message.c_str());
        } else {
            ImGui::Text("%s since the last commit", d->summary().c_str());
            for (const auto& c : d->changes) {
                const ImVec4 col = c.kind == scene::DocumentChangeKind::Added     ? tk::kSuccess
                                   : c.kind == scene::DocumentChangeKind::Removed ? tk::kDanger
                                                                                  : tk::kTextMuted;
                ImGui::TextColored(col, "%s", std::format("{:<8} {}", scene::to_string(c.kind), c.path).c_str());
                if (!c.fields.empty()) {
                    std::string fields;
                    for (const auto& f : c.fields) fields += (fields.empty() ? "" : ", ") + f;
                    ImGui::Indent();
                    ImGui::TextColored(tk::kTextMuted, "%s", fields.c_str());
                    ImGui::Unindent();
                }
            }
            if (d->truncated) ImGui::TextColored(tk::kTextMuted, "... and more");
            if (ImGui::TreeNode("Text changes")) {
                if (auto ld = vcs_line_diff(sel->path)) draw_line_diff(*ld);
                else ImGui::TextColored(tk::kWarning, "%s", ld.error().message.c_str());
                ImGui::TreePop();
            }
        }
    }

    // --- Commit and discard --------------------------------------------------------------------
    std::vector<std::string> chosen;
    for (const auto& f : st.files)
        if (!vcs_unchecked_.count(f.path)) {
            chosen.push_back(f.path);
            if (!f.from.empty()) chosen.push_back(f.from);
        }
    if (!st.files.empty()) {
        ImGui::Separator();
        ImGui::InputTextMultiline("##commitmsg", &vcs_commit_message_, ImVec2(-1, 60));
        if (vcs_commit_message_.empty() && !ImGui::IsItemActive()) {
            const ImVec2 r = ImGui::GetItemRectMin();
            ImGui::GetWindowDrawList()->AddText({r.x + 6, r.y + 4}, ImGui::GetColorU32(tk::kTextMuted), "Describe what you changed");
        }
        const bool can_commit = !chosen.empty() && !vcs_commit_message_.empty() && !pulling && conflicts == 0;
        const std::string commit_label = std::format("Commit {} file{}", chosen.size(), chosen.size() == 1 ? "" : "s");
        if (kit::icon_text_button(commit_label.c_str(), kit::Icon::Save, true, can_commit)) {
            const bool all = vcs_unchecked_.empty();
            if (vcs_commit(vcs_commit_message_, all ? std::vector<std::string>{} : chosen)) vcs_commit_message_.clear();
        }
        if (dirty()) kit::tooltip("The open scene is saved first");
        ImGui::SameLine();
        if (ImGui::Button("Discard...") && !chosen.empty()) ImGui::OpenPopup("Discard changes?");
        if (ImGui::BeginPopupModal("Discard changes?", nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
            ImGui::Text("Put %zu file%s back to the last commit? New files are deleted. This cannot be undone.", chosen.size(),
                        chosen.size() == 1 ? "" : "s");
            if (ImGui::Button("Discard")) {
                if (Status s = vcs_discard(chosen); !s) {
                    vcs_message_ = s.error().message;
                    vcs_message_is_error_ = true;
                }
                ImGui::CloseCurrentPopup();
            }
            ImGui::SameLine();
            if (ImGui::Button("Cancel")) ImGui::CloseCurrentPopup();
            ImGui::EndPopup();
        }
    }

    // --- Stashes (ADR-1182) ----------------------------------------------------------------------
    if (!st.no_commits) {
        const auto& stashes = vcs_stashes();
        const std::string header = stashes.empty() ? std::string("Stashes###vcsstash") : std::format("Stashes ({})###vcsstash", stashes.size());
        if (ImGui::CollapsingHeader(header.c_str())) {
            ImGui::SetNextItemWidth(-ImGui::GetFontSize() * 14.0f);
            ImGui::InputTextWithHint("##stashmsg", "what these changes are (optional)", &vcs_stash_message_);
            ImGui::SameLine();
            ImGui::Checkbox("New files too", &vcs_stash_untracked_);
            kit::tooltip("Also put aside files git does not track yet");
            ImGui::SameLine();
            const bool can_stash = !st.files.empty() && !vcs_merging_ && !dirty() && play_state_ == PlayState::Editing;
            ImGui::BeginDisabled(!can_stash);
            if (ImGui::SmallButton("Stash Changes")) {
                if (Status s = vcs_stash(vcs_stash_message_, vcs_stash_untracked_); !s) {
                    vcs_message_ = s.error().message;
                    vcs_message_is_error_ = true;
                } else {
                    vcs_stash_message_.clear();
                }
            }
            ImGui::EndDisabled();
            kit::tooltip(dirty() ? "Save the scene first" : "Puts your uncommitted changes aside and returns to the last commit");
            if (stashes.empty()) ImGui::TextColored(tk::kTextMuted, "No stashes. Stash changes to switch branch or pull without committing.");
            std::optional<std::pair<std::size_t, int>> act; // index, 0 apply / 1 pop / 2 drop
            for (const project::VcsStash& z : stashes) {
                ImGui::PushID(static_cast<int>(z.index));
                ImGui::AlignTextToFramePadding();
                ImGui::TextUnformatted(z.message.c_str());
                ImGui::SameLine();
                ImGui::TextColored(tk::kTextMuted, "%s", z.when.c_str());
                ImGui::SameLine();
                if (ImGui::SmallButton("Pop")) act = std::pair{z.index, 1};
                kit::tooltip("Applies the changes and removes the stash (kept if they conflict)");
                ImGui::SameLine();
                if (ImGui::SmallButton("Apply")) act = std::pair{z.index, 0};
                kit::tooltip("Applies the changes and keeps the stash");
                ImGui::SameLine();
                if (ImGui::SmallButton("Drop")) act = std::pair{z.index, 2};
                kit::tooltip("Throws the stashed changes away");
                ImGui::SameLine();
                const bool open_now = vcs_stash_open_ == z.index;
                if (ImGui::SmallButton(open_now ? "Hide" : "Show")) {
                    vcs_stash_open_ = open_now ? std::nullopt : std::optional<std::size_t>(z.index);
                    vcs_stash_file_.clear();
                }
                kit::tooltip("Preview the stashed changes before applying them");
                if (open_now) {
                    ImGui::Indent();
                    const std::string ref = std::format("stash@{{{}}}", z.index);
                    if (auto files = vcs_commit_files(ref); !files) {
                        ImGui::TextColored(tk::kWarning, "%s", files.error().message.c_str());
                    } else {
                        for (const project::VcsCommitFile& f : *files) {
                            const std::string label = std::format("{}  {}", f.status, f.path);
                            if (ImGui::Selectable(label.c_str(), vcs_stash_file_ == f.path))
                                vcs_stash_file_ = vcs_stash_file_ == f.path ? std::string() : f.path;
                        }
                        auto nf = vcs_stash_new_files_.find(z.index);
                        if (nf == vcs_stash_new_files_.end()) {
                            auto r = project::vcs_stash_untracked_files(project_->root(), z.index);
                            nf = vcs_stash_new_files_.emplace(z.index, r ? std::move(*r) : std::vector<std::string>{}).first;
                        }
                        for (const std::string& n : nf->second) ImGui::TextColored(tk::kSuccess, "new  %s", n.c_str());
                        if (files->empty() && nf->second.empty()) ImGui::TextColored(tk::kTextMuted, "No file changes.");
                        if (!vcs_stash_file_.empty()) {
                            if (auto ld = vcs_commit_diff(ref, vcs_stash_file_)) draw_line_diff(*ld, "##vcsstashlines");
                            else ImGui::TextColored(tk::kWarning, "%s", ld.error().message.c_str());
                        }
                    }
                    ImGui::Unindent();
                }
                ImGui::PopID();
            }
            if (act) {
                vcs_stash_open_.reset();
                if (act->second == 2) {
                    if (Status s = vcs_stash_drop(act->first); !s) {
                        vcs_message_ = s.error().message;
                        vcs_message_is_error_ = true;
                    }
                } else if (auto r = vcs_stash_apply(act->first, act->second == 1); !r) {
                    vcs_message_ = r.error().message;
                    vcs_message_is_error_ = true;
                }
            }
        }
    }

    // --- History (ADR-1050) ---------------------------------------------------------------------
    if (!st.no_commits && ImGui::CollapsingHeader("History")) {
        ImGui::Checkbox("Only the selected file", &vcs_history_file_only_);
        if (vcs_history_file_only_ && !vcs_selected_.empty()) {
            ImGui::SameLine();
            ImGui::TextColored(tk::kTextMuted, "%s", vcs_selected_.c_str());
        }
        const std::string hist_path = vcs_history_file_only_ ? vcs_selected_ : std::string();
        if (vcs_history_file_only_ && hist_path.empty()) {
            ImGui::TextColored(tk::kTextMuted, "Select a changed file above, or type a path:");
            ImGui::SetNextItemWidth(-1);
            ImGui::InputTextWithHint("##histpath", "e.g. scenes/main.vscene", &vcs_history_path_);
        }
        const std::string path = !hist_path.empty() ? hist_path : (vcs_history_file_only_ ? vcs_history_path_ : std::string());
        if (!vcs_history_file_only_ || !path.empty()) {
            if (auto log = vcs_history(path); !log) {
                ImGui::TextColored(tk::kWarning, "%s", log.error().message.c_str());
            } else if (log->empty()) {
                ImGui::TextColored(tk::kTextMuted, "No commits%s.", path.empty() ? "" : " touch this file");
            } else {
                const bool open = ImGui::BeginChild("##vcshistory", ImVec2(0, std::min(260.0f, 22.0f * static_cast<float>(log->size()) + 8.0f)),
                                                    ImGuiChildFlags_Borders);
                for (const project::VcsCommit& c : *log) {
                    if (!open) break;
                    ImGui::PushID(c.hash.c_str());
                    ImGui::TextColored(tk::kWarning, "%s", c.short_hash.c_str());
                    ImGui::SameLine();
                    ImGui::TextUnformatted(c.subject.c_str());
                    ImGui::SameLine();
                    ImGui::TextColored(tk::kTextMuted, "%s", std::format("{}  {}", c.author, c.date.substr(0, 10)).c_str());
                    // ADR-1183: what this commit changed, or what differs since the marked base.
                    ImGui::SameLine();
                    const bool shown = vcs_commit_open_ == c.hash;
                    if (ImGui::SmallButton(shown ? "Hide" : "Changes")) {
                        vcs_commit_open_ = shown ? std::string() : c.hash;
                        vcs_commit_file_.clear();
                    }
                    kit::tooltip(vcs_compare_base_.empty() ? "The files this commit changed" : "What differs between the base commit and this one");
                    ImGui::SameLine();
                    const bool is_base = vcs_compare_base_ == c.hash;
                    if (ImGui::SmallButton(is_base ? "Base" : "Set Base")) {
                        vcs_compare_base_ = is_base ? std::string() : c.hash;
                        vcs_commit_file_.clear();
                    }
                    kit::tooltip(is_base ? "Click to stop comparing with this commit"
                                         : "Compare other commits with this one (Changes then shows everything between them)");
                    if (!path.empty()) {
                        ImGui::SameLine();
                        if (ImGui::SmallButton("Restore")) ImGui::OpenPopup("Restore version?");
                        if (ImGui::BeginPopupModal("Restore version?", nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
                            ImGui::Text("Put %s back to how it was in %s (\"%s\")?", path.c_str(), c.short_hash.c_str(), c.subject.c_str());
                            ImGui::TextColored(tk::kTextMuted, "It shows as a change you can review, commit, or discard.");
                            if (ImGui::Button("Restore")) {
                                if (Status s = vcs_restore_version(c.hash, path); !s) {
                                    vcs_message_ = s.error().message;
                                    vcs_message_is_error_ = true;
                                }
                                ImGui::CloseCurrentPopup();
                            }
                            ImGui::SameLine();
                            if (ImGui::Button("Cancel")) ImGui::CloseCurrentPopup();
                            ImGui::EndPopup();
                        }
                    }
                    ImGui::PopID();
                }
                ImGui::EndChild();
                if (!vcs_commit_open_.empty()) {
                    const std::string base = vcs_compare_base_ == vcs_commit_open_ ? std::string() : vcs_compare_base_;
                    const std::string title = base.empty() ? std::format("Changes in {}", vcs_commit_open_.substr(0, 7))
                                                           : std::format("Changes from {} to {}", base.substr(0, 7), vcs_commit_open_.substr(0, 7));
                    kit::heading(title.c_str());
                    if (auto files = vcs_commit_files(vcs_commit_open_, base); !files) {
                        ImGui::TextColored(tk::kWarning, "%s", files.error().message.c_str());
                    } else if (files->empty()) {
                        ImGui::TextColored(tk::kTextMuted, "No file changes.");
                    } else {
                        for (const project::VcsCommitFile& f : *files) {
                            const ImVec4 col = f.status == 'A' ? tk::kSuccess : f.status == 'D' ? tk::kDanger : tk::kText;
                            const std::string label = f.old_path.empty() ? std::format("{}  {}", f.status, f.path)
                                                                         : std::format("{}  {} -> {}", f.status, f.old_path, f.path);
                            ImGui::PushStyleColor(ImGuiCol_Text, col);
                            if (ImGui::Selectable(label.c_str(), vcs_commit_file_ == f.path))
                                vcs_commit_file_ = vcs_commit_file_ == f.path ? std::string() : f.path;
                            ImGui::PopStyleColor();
                        }
                        if (!vcs_commit_file_.empty()) {
                            if (auto ld = vcs_commit_diff(vcs_commit_open_, vcs_commit_file_, base)) draw_line_diff(*ld, "##vcscommitlines");
                            else ImGui::TextColored(tk::kWarning, "%s", ld.error().message.c_str());
                        }
                    }
                }
                // ADR-1151: who last changed each line.
                if (!path.empty() && ImGui::TreeNode("Blame")) {
                    draw_blame(path);
                    ImGui::TreePop();
                }
            }
        }
    }

    // --- File locks (Git LFS) ------------------------------------------------------------------
    LockState& ls = lock_state(project_->root());
    poll_lock_job(ls);
    if (ImGui::CollapsingHeader("File Locks (Git LFS)")) {
        if (!ls.loaded && !ls.job.valid()) start_lock_job(ls, {});
        ImGui::TextColored(tk::kTextMuted, "Lock a texture, model or sound before editing it so nobody else changes it at the same "
                                           "time; binary files cannot be merged. Locks are kept by your remote's LFS server.");
        if (!ls.lfs) {
            ImGui::TextColored(tk::kWarning, "Git LFS is not installed. Get it from git-lfs.com, then run `git lfs install`.");
        } else {
            const bool busy = ls.job.valid();
            ImGui::BeginDisabled(busy);
            if (ImGui::Button(busy ? "Working..." : "Refresh Locks")) start_lock_job(ls, {});
            if (!vcs_selected_.empty()) {
                const project::VcsLock* held = project::find_lock(ls.locks, vcs_selected_);
                ImGui::SameLine();
                if (!held) {
                    if (ImGui::Button("Lock Selected File"))
                        start_lock_job(ls, [root = ls.root, p = vcs_selected_]() -> Status {
                            auto r = project::vcs_lock(root, p);
                            return r ? Status{} : Status(std::move(r).error());
                        });
                } else if (held->ours && ImGui::Button("Unlock Selected File")) {
                    start_lock_job(ls, [root = ls.root, p = vcs_selected_] { return project::vcs_unlock(root, p); });
                }
            }
            ImGui::SetNextItemWidth(-90);
            ImGui::InputTextWithHint("##lockpath", "path in the repository, e.g. assets/hero.png", &ls.path_input);
            ImGui::SameLine();
            if (ImGui::Button("Lock") && !ls.path_input.empty())
                start_lock_job(ls, [root = ls.root, p = ls.path_input]() -> Status {
                    auto r = project::vcs_lock(root, p);
                    return r ? Status{} : Status(std::move(r).error());
                });
            ImGui::EndDisabled();
            if (!ls.message.empty()) ImGui::TextColored(ls.message_error ? tk::kDanger : tk::kSuccess, "%s", ls.message.c_str());
            if (ls.loaded && ls.locks.empty()) ImGui::TextColored(tk::kTextMuted, "No files are locked.");
            for (const project::VcsLock& l : ls.locks) {
                ImGui::PushID(l.path.c_str());
                ImGui::TextColored(l.ours ? tk::kSuccess : tk::kWarning, "%s", l.ours ? "yours" : "theirs");
                ImGui::SameLine();
                ImGui::TextUnformatted(l.path.c_str());
                ImGui::SameLine();
                ImGui::TextColored(tk::kTextMuted, "%s", std::format("{} {}", l.owner, l.locked_at.substr(0, 10)).c_str());
                ImGui::SameLine();
                ImGui::BeginDisabled(busy);
                if (l.ours) {
                    if (ImGui::SmallButton("Unlock")) start_lock_job(ls, [root = ls.root, p = l.path] { return project::vcs_unlock(root, p); });
                } else if (ImGui::SmallButton("Force Unlock")) {
                    ImGui::OpenPopup("Force unlock?");
                }
                ImGui::EndDisabled();
                if (ImGui::BeginPopupModal("Force unlock?", nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
                    ImGui::Text("Take %s's lock on %s away? Their unpushed edits may then conflict.", l.owner.c_str(), l.path.c_str());
                    if (ImGui::Button("Force Unlock")) {
                        start_lock_job(ls, [root = ls.root, p = l.path] { return project::vcs_unlock(root, p, true); });
                        ImGui::CloseCurrentPopup();
                    }
                    ImGui::SameLine();
                    if (ImGui::Button("Cancel")) ImGui::CloseCurrentPopup();
                    ImGui::EndPopup();
                }
                ImGui::PopID();
            }
        }
    }
    ImGui::PopTextWrapPos();
    ImGui::End();
}

} // namespace gamut::editor
