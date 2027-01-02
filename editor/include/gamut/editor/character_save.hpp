// SPDX-License-Identifier: Apache-2.0
#pragma once
// Character Creator Save off the UI thread (ADR-2664). Saving a MIMIC character builds the dressed
// body, bakes its skin and fabric maps, optionally grows strand hair and builds LODs, then writes a
// GLB: seconds of work that used to stall the Studio. save_character_files() does all of it and
// touches only the files it writes, so it runs on a worker; the editor imports and places the
// result on the UI thread when it is done (Editor::start_character_save / poll_character_save).

#include "gamut/anatomy/anatomy.hpp"
#include "gamut/anatomy/mimic.hpp"
#include "gamut/core/fs.hpp"
#include "gamut/core/math.hpp"

#include <atomic>
#include <future>
#include <optional>
#include <string>

namespace gamut::editor {

// Everything a save needs, copied from the Creator so later edits do not reach a running save.
struct CharacterSaveRequest {
    fs::Path assets_dir;            // the project's assets folder
    std::string name{"Hero"};       // file stem, already safe ("characters/<name>.gbody")
    bool mimic{false};              // MIMIC Human (design + look) or the mannequin (params)
    anatomy::mimic::Design design;
    anatomy::mimic::Look look;
    anatomy::BodyParams params;
    bool strand_hair{false};        // ADR-2629: a bald model and assets/hair/<name>.vgroom
    bool lods{false};               // baked LODs (MSFT_lod), MIMIC only
    int pose{0};                    // index into anatomy::poses(): the shown pose
    math::Vec3 tint{0.8f, 0.8f, 0.8f}; // flat colour of materials without maps
    // What to do once it is saved (UI thread): place it in the scene and select it; quiet saves
    // (Live update) do not notify on success.
    bool place{false};
    bool quiet{false};
};

enum class CharacterSaveStage : int { Queued, Hair, Body, Lods, Glb, Writing, Done };
[[nodiscard]] const char* character_save_stage_label(CharacterSaveStage stage) noexcept;

struct CharacterSaveResult {
    std::string base;       // "characters/<name>", relative to assets/
    std::string groom_path; // "hair/<name>.vgroom" when strand hair was saved
    float height_m{0.0f};
    std::size_t vertices{0};
    double seconds{0.0};    // build and write time
    std::string error;      // empty on success: "Strand hair: ...", "Save body: ..."
    [[nodiscard]] bool ok() const noexcept { return error.empty(); }
};

// Builds the character and writes <assets>/characters/<name>.gbody and .glb (and the groom file),
// each atomically. Safe to call on any thread; `stage` (optional) follows the progress.
[[nodiscard]] CharacterSaveResult save_character_files(const CharacterSaveRequest& request,
                                                       std::atomic<int>* stage = nullptr);

// The editor's running save: one at a time, with the newest request waiting behind it (Live update
// saves on every release; older waiting requests are dropped, as the preview builds are).
struct CharacterSaveJob {
    std::future<CharacterSaveResult> future;
    CharacterSaveRequest running;               // the request being built
    std::optional<CharacterSaveRequest> next;   // the newest request waiting
    std::atomic<int> stage{int(CharacterSaveStage::Done)};
    std::uint64_t completed{0};                 // saves finished (ok or not), for the Creator
    std::string last_saved;                     // base of the last successful save
    std::optional<CharacterSaveResult> last;    // the last result
};

} // namespace gamut::editor
