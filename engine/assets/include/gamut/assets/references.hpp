// SPDX-License-Identifier: Apache-2.0
// Asset references (ADR-0175): which project files use an asset and which assets a file uses,
// plus reference-safe rename/move and delete.
//
// Gamut files refer to assets in two ways: by stable UUID (models, materials, textures, sheets
// in scenes, prefabs and .vmat files) and by assets-relative path (scripts, sounds, Luau string
// literals). The index reads every text file of the project (scenes/, assets/ and gamut.project)
// and records both kinds, so "Used by" in Studio matches what actually breaks when the asset goes
// away. Binary files (images, models, audio, cooked data) are not scanned: they cannot name
// another project asset by UUID or project path.
#pragma once
#include "gamut/assets/database.hpp"

#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

namespace gamut::assets {

struct AssetReference {
    std::string file; // project-relative, '/' separated ("scenes/main.vscene", "assets/x.vmat")
    Uuid target;      // the referenced asset
    bool by_path{false}; // named by its assets-relative path (breaks on rename/move)
    std::uint32_t count{1}; // occurrences in the file
    // A .gltf or .obj naming a file beside it (buffer, texture, .mtl and its maps, ADR-1356): a
    // folder-relative name. Rename rewrites it (the glTF URI, the .mtl map line) while the file
    // stays under the model's folder.
    bool by_model{false};
};

class ReferenceIndex {
public:
    // Scans the project of `db` (scenes/, assets/, gamut.project). Files larger than 16 MiB and
    // files with NUL bytes are skipped. .gltf and .obj models also list the files they name beside
    // them (model_companions, ADR-1356).
    [[nodiscard]] static ReferenceIndex build(const AssetDatabase& db);
    // The same scan over a copy of the records (AssetDatabase::records()) of the project at
    // `project_root`: touches no database, so it may run on a worker thread (ADR-1536).
    [[nodiscard]] static ReferenceIndex build(const fs::Path& project_root, std::vector<AssetRecord> records);

    // Files that refer to `asset`, sorted by file. An asset never lists itself.
    [[nodiscard]] std::vector<AssetReference> users(const Uuid& asset) const;
    // Assets referred to by `file` (project-relative), sorted by target path.
    [[nodiscard]] std::vector<AssetReference> dependencies(std::string_view file) const;
    // Assets no scanned file refers to (by UUID or path); scenes are never listed.
    [[nodiscard]] std::vector<Uuid> unreferenced(const AssetDatabase& db) const;
    [[nodiscard]] std::size_t files_scanned() const noexcept { return files_scanned_; }
    [[nodiscard]] const std::vector<AssetReference>& all() const noexcept { return refs_; }

private:
    std::vector<AssetReference> refs_;
    std::size_t files_scanned_{0};
};

// Project-relative path of an asset source ("assets/" + record path).
[[nodiscard]] std::string project_relative(const AssetRecord& r);

struct RenameReport {
    std::string from, to;              // assets-relative
    std::vector<std::string> rewritten; // project files whose path references were updated
};

// Moves an asset (and its .meta) to `new_relative` under assets/, keeping its UUID, then
// rewrites every path reference to it in project text files (and the folder-relative name in a
// .gltf or .mtl beside it, ADR-1356) and refreshes the database.
// Fails without changing anything when the target exists, the name is unsafe, or the asset has
// companion files that must stay beside it (a .gltf moved to another folder).
[[nodiscard]] Result<RenameReport> rename_asset(AssetDatabase& db, const Uuid& asset, std::string_view new_relative);

// Moves a whole folder under assets/ (every file in it, including companions such as .gltf
// buffers), keeping every asset's UUID, then rewrites path references to the moved assets in
// project text files (files that moved with the folder included). `to` must not exist and must
// not be inside `from`. `moved` counts the assets that moved.
struct FolderRenameReport {
    std::string from, to;
    std::size_t moved{0};
    std::vector<std::string> rewritten; // project-relative, at their new location
};
[[nodiscard]] Result<FolderRenameReport> rename_folder(AssetDatabase& db, std::string_view from, std::string_view to);

// ---- reference graph (ADR-1152) --------------------------------------------------------------
// The files around one file of the project: who uses it (negative depths, up to `user_depth`
// steps away) and what it uses (positive depths, up to `dependency_depth`), for Studio's
// Reference Viewer. Breadth first, so a file sits at its nearest depth; a file reached both ways
// keeps the side found first (users). At most `max_nodes` nodes (`truncated` when cut).
struct ReferenceGraphNode {
    std::string file; // project-relative ("assets/x.vmat", "scenes/main.vscene")
    Uuid asset;       // nil for files that are not assets (scenes/, gamut.project)
    AssetKind kind{AssetKind::Unknown};
    int depth{0};     // 0 is the centre
};
struct ReferenceGraphEdge {
    std::size_t user{0}, target{0}; // node indices: `user` refers to `target`
    bool by_path{false};
    std::uint32_t count{1};
};
struct ReferenceGraph {
    std::vector<ReferenceGraphNode> nodes; // nodes[0] is the centre
    std::vector<ReferenceGraphEdge> edges;
    bool truncated{false};
    [[nodiscard]] int min_depth() const noexcept;
    [[nodiscard]] int max_depth() const noexcept;
    [[nodiscard]] std::size_t find(std::string_view file) const noexcept; // npos when absent
};
[[nodiscard]] ReferenceGraph reference_graph(const ReferenceIndex& index, const AssetDatabase& db, std::string_view centre_file,
                                             int user_depth = 2, int dependency_depth = 2, std::size_t max_nodes = 200);

// Files a .gltf or .obj finds by relative path (ADR-1280): a .gltf's buffer and image URIs, an
// .obj's `mtllib` libraries and the texture maps (`map_*`, `bump`, `disp`, `norm`, `refl`) those
// name. Paths are relative to the model's folder, '/' separated, sorted and unique; data: and
// remote URIs and paths leaving the folder are left out. The .obj list holds only files that
// exist (its map lines are read loosely); the .gltf list holds every URI, so a caller can report a
// missing buffer. Other files, and files over 64 MiB, give an empty list.
[[nodiscard]] std::vector<std::string> model_companions(const fs::Path& model);

// Deletes an asset's source, .meta and cooked data, then refreshes the database. References to
// it are left as they are (callers show ReferenceIndex::users first). A .gltf or .obj also takes
// its companions without an asset kind of their own (.bin buffers, .mtl libraries) and that no other
// model in the project uses (ADR-1280); textures, which are assets of their own, stay.
[[nodiscard]] Status delete_asset(AssetDatabase& db, const Uuid& asset);

// ---- trash (ADR-0177) ------------------------------------------------------------------------
// Recoverable delete: the source and its .meta move to <project>/.gamut/trash/<id>/ with an
// entry.json recording the original path, so Restore brings the asset back with the same UUID
// (every by-ID reference works again). Cooked data is dropped and rebuilt on restore. The trash
// is local to this machine (.gamut/ is not committed); deleting .gamut/ empties it.
struct TrashEntry {
    std::string id;            // folder name under .gamut/trash
    std::string original_path; // assets-relative path the asset had
    Uuid uuid;
    std::int64_t deleted_unix{0};
    std::uint64_t bytes{0};    // size of the trashed source (a folder: every file in it)
    // ADR-1051: a whole folder (assets, .meta files and companions such as .gltf buffers) is one
    // entry. `original_path` is the folder, `uuid` is nil and `assets` counts the assets inside.
    bool folder{false};
    std::size_t assets{0};
    std::vector<Uuid> uuids; // the folder's asset IDs (restore refuses while any is back in the project)
    // ADR-1280: a trashed .gltf or .obj takes the companions it alone uses that have no asset kind
    // (.bin buffers, .mtl libraries, with their .meta), relative to its folder; Restore puts them back beside it.
    std::vector<std::string> companions;
};
[[nodiscard]] fs::Path trash_dir(const AssetDatabase& db);
[[nodiscard]] Result<TrashEntry> trash_asset(AssetDatabase& db, const Uuid& asset);
// Moves the folder `relative` under assets/ (with everything in it, subfolders included) to the
// trash as one entry, drops its assets' cooked data and refreshes the database. Restore brings
// back every file with the same IDs. Refuses assets/ itself, unsafe names and missing folders.
[[nodiscard]] Result<TrashEntry> trash_folder(AssetDatabase& db, std::string_view relative);
// Newest first. Folders without a readable entry.json are skipped.
[[nodiscard]] std::vector<TrashEntry> list_trash(const AssetDatabase& db);
// Moves the asset (or folder) back to its original path. Fails when that path is taken or an
// asset with the same UUID exists again; `to` restores under a different assets-relative path
// instead.
[[nodiscard]] Status restore_from_trash(AssetDatabase& db, std::string_view id, std::string_view to = {});
// Removes one entry for good (all entries when `id` is empty).
[[nodiscard]] Status purge_trash(AssetDatabase& db, std::string_view id = {});

} // namespace gamut::assets
