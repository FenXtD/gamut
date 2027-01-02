// SPDX-License-Identifier: Apache-2.0
// Character Creator Save off the UI thread (ADR-2664): the build and file writes of a save, and the
// editor's job that runs them on a worker and imports the result on the UI thread.

#include "gamut/editor/character_save.hpp"
#include "gamut/editor/editor.hpp"

#include "gamut/assets/database.hpp"
#include "gamut/core/json.hpp"
#include "gamut/groom/mimic.hpp"
#include "gamut/project/characters.hpp"

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <format>
#include <span>
#include <vector>

namespace gamut::editor {

namespace mimic = anatomy::mimic;

const char* character_save_stage_label(CharacterSaveStage stage) noexcept {
    switch (stage) {
    case CharacterSaveStage::Queued: return "waiting";
    case CharacterSaveStage::Hair: return "growing strand hair";
    case CharacterSaveStage::Body: return "building the body and maps";
    case CharacterSaveStage::Lods: return "building LODs";
    case CharacterSaveStage::Glb: return "writing the model";
    case CharacterSaveStage::Writing: return "saving files";
    case CharacterSaveStage::Done: return "done";
    }
    return "";
}

CharacterSaveResult save_character_files(const CharacterSaveRequest& req, std::atomic<int>* stage) {
    const auto t0 = std::chrono::steady_clock::now();
    const auto at = [stage](CharacterSaveStage st) {
        if (stage) stage->store(int(st));
    };
    CharacterSaveResult out;
    out.base = "characters/" + req.name;
    const auto finish = [&](std::string error) {
        out.error = std::move(error);
        out.seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
        at(CharacterSaveStage::Done);
        return out;
    };
    std::error_code ec;
    std::filesystem::create_directories(req.assets_dir / "characters", ec);
    // ADR-2629: strand hair saves a bald model and the hairstyle as a groom file grown on it.
    // ADR-2671: a haircut is strand hair only, so it is saved as strands whatever the toggle says.
    const bool strands = req.mimic && ((req.strand_hair && req.look.hair_style != mimic::HairStyle::None) || !req.look.haircut.empty());
    std::optional<anatomy::Body> strand_body; // the bald model, baked with the hair's scalp tone
    if (strands) {
        at(CharacterSaveStage::Hair);
        auto grown = groom::mimic_look_groom(req.design, req.look, req.name, {}, true);
        if (!grown) return finish("Strand hair: " + grown.error().message);
        out.groom_path = "hair/" + req.name + ".vgroom";
        std::filesystem::create_directories(req.assets_dir / "hair", ec);
        if (auto st = fs::write_text_atomic(req.assets_dir / out.groom_path, json::stringify(groom::to_json(grown.value().groom)));
            !st.ok())
            return finish("Strand hair: " + st.error().message);
        strand_body = std::move(grown.value().body);
    }
    at(CharacterSaveStage::Body);
    anatomy::Body body = strand_body ? std::move(*strand_body)
                         : req.mimic ? mimic::generate(req.design, req.look, true)
                                     : anatomy::generate(req.params);
    if (req.mimic && req.lods) {
        // Keep the near levels within their error in every expression, as `gamut body --lods` does
        // (ADR-0745, ADR-1369).
        at(CharacterSaveStage::Lods);
        const std::vector<anatomy::Expression> shapes = anatomy::expressions(body);
        mimic::LodOptions lod_options;
        lod_options.shapes = shapes;
        mimic::build_lods(body, lod_options);
    }
    at(CharacterSaveStage::Glb);
    std::span<const std::uint8_t> clips;
    if (const project::StarterCharacter* c = project::find_starter_character("mannequin_m")) clips = project::starter_character_glb(*c);
    // MIMIC bodies carry their pose-corrective network, so every animation in the engine gets
    // MHR's correctives, not only the presets (ADR-1378).
    const auto poses = anatomy::poses();
    const auto glb = anatomy::write_glb(body, req.name, clips, req.tint, true,
                                        poses[std::size_t(std::clamp(req.pose, 0, int(poses.size()) - 1))].id, true, {}, {},
                                        req.mimic);
    at(CharacterSaveStage::Writing);
    const std::string text = req.mimic ? mimic::write_text(req.design) + mimic::write_look(req.look) : anatomy::write_params(req.params);
    if (auto st = fs::write_text_atomic(req.assets_dir / (out.base + ".gbody"), text); !st.ok())
        return finish("Save body: " + st.error().message);
    if (auto st = fs::write_atomic(req.assets_dir / (out.base + ".glb"), glb); !st.ok())
        return finish("Save body: " + st.error().message);
    out.height_m = body.height_m;
    out.vertices = body.positions.size();
    return finish({});
}

// ---- Editor ---------------------------------------------------------------------------------

Status Editor::start_character_save(CharacterSaveRequest request) {
    if (!db_) return make_error(ErrorCode::NotFound, "no project is open");
    if (request.assets_dir.empty()) request.assets_dir = db_->assets_dir();
    if (!character_save_) character_save_ = std::make_unique<CharacterSaveJob>();
    CharacterSaveJob& job = *character_save_;
    if (job.future.valid()) {
        // One at a time; the newest waits (a Place asked for while an earlier save runs is kept).
        const bool place = request.place || (job.next && job.next->place);
        const bool quiet = request.quiet && !(job.next && !job.next->quiet);
        job.next = std::move(request);
        job.next->place = place;
        job.next->quiet = quiet;
        return {};
    }
    job.running = std::move(request);
    job.stage.store(int(CharacterSaveStage::Queued));
    job.future = std::async(std::launch::async, [req = job.running, stage = &job.stage]() { return save_character_files(req, stage); });
    return {};
}

bool Editor::saving_character() const noexcept {
    return character_save_ && (character_save_->future.valid() || character_save_->next.has_value());
}

std::string Editor::character_save_detail() const {
    if (!saving_character()) return {};
    const CharacterSaveJob& job = *character_save_;
    std::string d = std::format("{}: {}", job.running.name, character_save_stage_label(CharacterSaveStage(job.stage.load())));
    if (job.next) d += ", one more waiting";
    return d;
}

std::uint64_t Editor::character_saves_completed() const noexcept { return character_save_ ? character_save_->completed : 0; }

const std::string& Editor::last_character_saved() const noexcept {
    static const std::string none;
    return character_save_ ? character_save_->last_saved : none;
}

void Editor::poll_character_save() {
    if (!character_save_ || !character_save_->future.valid()) return;
    CharacterSaveJob& job = *character_save_;
    if (job.future.wait_for(std::chrono::seconds(0)) != std::future_status::ready) return;
    CharacterSaveResult r = job.future.get();
    const CharacterSaveRequest req = std::move(job.running);
    ++job.completed;
    const auto fail = [&](std::string message) {
        notify(message, true);
        set_task_outcome(BackgroundTaskKind::CharacterSave, BackgroundTaskOutcome::Failed, std::move(message));
    };
    if (!r.ok()) {
        fail(r.error);
    } else if (!db_ || db_->assets_dir() != req.assets_dir) {
        // The project closed or changed while it was saving: the files are written, nothing to import.
        notify(std::format("Saved {}.glb in {}; that project is no longer open", r.base, req.assets_dir.string()));
        set_task_outcome(BackgroundTaskKind::CharacterSave, BackgroundTaskOutcome::Done, "saved " + r.base + ".glb");
    } else {
        (void)db_->refresh();
        job.last_saved = r.base;
        const assets::AssetRecord* rec = db_->find_path(r.base + ".glb");
        if (!rec) {
            fail("Saved " + r.base + ".glb, but the asset database did not pick it up");
        } else if (auto imp = db_->import(rec->uuid); !imp) {
            fail("Build character: " + imp.error().message);
        } else {
            if (req.place && play_state_ == PlayState::Editing) {
                const scene::Entity e = instantiate_asset(rec->uuid);
                if (!e.is_null() && !r.groom_path.empty() && attach_groom_file(e, r.groom_path).is_null())
                    notify("Placed the character, but it has no skinned mesh for the strand hair", true);
                if (!e.is_null()) select(e);
            }
            const std::string message =
                std::format("Saved {}.glb ({:.1f} cm, {:.1f} s){}{}", r.base, r.height_m * 100.0f, r.seconds,
                            r.groom_path.empty() ? std::string{} : std::format(" with strand hair {}", r.groom_path),
                            req.place ? " and placed it in the scene" : "");
            if (!req.quiet) notify(message);
            set_task_outcome(BackgroundTaskKind::CharacterSave, BackgroundTaskOutcome::Done, message);
        }
    }
    job.last = std::move(r);
    if (job.next) {
        CharacterSaveRequest next = std::move(*job.next);
        job.next.reset();
        (void)start_character_save(std::move(next));
    }
}

void Editor::wait_for_character_save() {
    while (character_save_ && character_save_->future.valid()) {
        character_save_->future.wait();
        poll_character_save();
    }
}

} // namespace gamut::editor
