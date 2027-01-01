// SPDX-License-Identifier: Apache-2.0
// Undo/redo for scene edits. Every command is a set of per-entity state transitions
// (snapshot → snapshot, absent → snapshot, snapshot → absent), so one mechanism covers
// property edits, creation, deletion, duplication and reparenting, and stays valid when entity
// handles change (entities are addressed by UUID).
#pragma once
#include "gamut/scene/scene.hpp"

#include <functional>
#include <optional>
#include <string>
#include <vector>

namespace gamut::editor {

struct EntityState {
    Uuid uuid;
    std::optional<json::Value> snapshot; // nullopt: entity absent
};

struct SceneCommand {
    std::string label;
    std::vector<EntityState> before; // parents before children
    std::vector<EntityState> after;
    // Optional state outside the scene (e.g. terrain samples), applied after the entity states;
    // called with false on undo and true on redo.
    std::function<Status(bool redo)> external;
};

// Applies states: removes entities that must be absent, then restores present ones in order.
[[nodiscard]] Status apply_states(scene::Scene& scene, const std::vector<EntityState>& states);

// Helpers to build states.
[[nodiscard]] std::vector<EntityState> capture(const scene::Scene& scene, const std::vector<Uuid>& entities);
[[nodiscard]] std::vector<EntityState> capture_subtrees(const scene::Scene& scene, const std::vector<Uuid>& roots);
[[nodiscard]] std::vector<EntityState> absent(const std::vector<EntityState>& like);

class UndoStack {
public:
    // Told about every change of the scene the stack makes or records: push (before -> after),
    // amend_last_after (the previous after -> the new one), undo (after -> before) and redo
    // (before -> after). Collaboration sessions send these to the other participants (ADR-2607).
    using Observer = std::function<void(const std::string& label, const std::vector<EntityState>& from,
                                        const std::vector<EntityState>& to)>;

    explicit UndoStack(std::size_t limit = 256) : limit_(limit) {}
    void set_observer(Observer observer) { observer_ = std::move(observer); }
    // Records an already-applied command.
    void push(SceneCommand command);
    // Replaces the newest applied command's after-states (an edit adjusted right after it was
    // recorded, ADR-1517). False when there is nothing to amend.
    bool amend_last_after(std::vector<EntityState> after);
    [[nodiscard]] bool can_undo() const noexcept { return position_ > 0; }
    [[nodiscard]] bool can_redo() const noexcept { return position_ < commands_.size(); }
    [[nodiscard]] Status undo(scene::Scene& scene);
    [[nodiscard]] Status redo(scene::Scene& scene);
    [[nodiscard]] const SceneCommand* next_undo() const noexcept { return can_undo() ? &commands_[position_ - 1] : nullptr; }
    [[nodiscard]] const SceneCommand* next_redo() const noexcept { return can_redo() ? &commands_[position_] : nullptr; }
    void clear() noexcept;
    // Saved-state tracking for the "unsaved changes" indicator.
    void mark_saved() noexcept { saved_ = static_cast<std::int64_t>(revision()); }
    [[nodiscard]] bool dirty() const noexcept { return saved_ != static_cast<std::int64_t>(revision()); }
    // Forces the unsaved state (e.g. after recovering an autosave) until the next mark_saved().
    void mark_unsaved() noexcept { saved_ = -1; }
    // A monotonically increasing id per command position so undo-then-new-edit is dirty.
    [[nodiscard]] std::uint64_t revision() const noexcept { return position_ ? ids_[position_ - 1] : 0; }
    [[nodiscard]] std::size_t size() const noexcept { return commands_.size(); }
    // Commands oldest first; the first position() of them are applied (the rest can be redone).
    [[nodiscard]] const std::vector<SceneCommand>& commands() const noexcept { return commands_; }
    [[nodiscard]] std::size_t position() const noexcept { return position_; }

private:
    std::vector<SceneCommand> commands_;
    std::vector<std::uint64_t> ids_;
    std::size_t position_{0};
    std::size_t limit_;
    std::uint64_t next_id_{1};
    std::int64_t saved_{0};
    Observer observer_;
};

} // namespace gamut::editor
