// SPDX-License-Identifier: Apache-2.0
// Pins the layout of every published plugin interface struct (ADR-1271). Plugins built against an
// older gamut_plugin.h read these structs by offset, so a field moved, removed or resized breaks
// them without a compile error anywhere else. A new field may only be appended (and the host must
// check struct_size before using it); when one is, add its offset here.
#include "doctest.h"

#include "gamut/plugin/gamut_plugin.h"

#include <cstddef>
#include <cstring>
#include <ostream>

namespace {
constexpr std::size_t P = sizeof(void*);
// Function tables: a uint32_t struct_size, then function pointers, so field k (1-based) sits at
// k pointer widths on both 32- and 64-bit targets.
constexpr std::size_t fn(std::size_t k) { return k * P; }
constexpr std::size_t table(std::size_t functions) { return (functions + 1) * P; }
} // namespace

static_assert(GAMUT_PLUGIN_API_MAJOR == 1, "a major bump is a breaking change: see docs/PLUGINS.md");
static_assert(sizeof(GamutEntity) == 8);

// Handshake structs: three uint32_t, then pointers.
static_assert(offsetof(GamutHostApi, struct_size) == 0);
static_assert(offsetof(GamutHostApi, api_major) == 4);
static_assert(offsetof(GamutHostApi, api_minor) == 8);
static_assert(offsetof(GamutHostApi, host) == (P == 8 ? 16 : 12));
static_assert(offsetof(GamutHostApi, get_interface) == offsetof(GamutHostApi, host) + P);
static_assert(offsetof(GamutHostApi, set_error) == offsetof(GamutHostApi, host) + 2 * P);
static_assert(sizeof(GamutHostApi) == offsetof(GamutHostApi, host) + 3 * P);

static_assert(offsetof(GamutPluginDesc, struct_size) == 0);
static_assert(offsetof(GamutPluginDesc, api_major) == 4);
static_assert(offsetof(GamutPluginDesc, api_minor) == 8);
static_assert(offsetof(GamutPluginDesc, user) == (P == 8 ? 16 : 12));
static_assert(offsetof(GamutPluginDesc, init) == offsetof(GamutPluginDesc, user) + P);
static_assert(offsetof(GamutPluginDesc, shutdown) == offsetof(GamutPluginDesc, user) + 2 * P);
static_assert(sizeof(GamutPluginDesc) == offsetof(GamutPluginDesc, user) + 3 * P);

static_assert(offsetof(GamutSystemOptions, struct_size) == 0);
static_assert(offsetof(GamutSystemOptions, parallel) == 4);
static_assert(offsetof(GamutSystemOptions, reads) == 8);
static_assert(offsetof(GamutSystemOptions, writes) == 8 + P);
static_assert(offsetof(GamutSystemOptions, after) == 8 + 2 * P);
static_assert(offsetof(GamutSystemOptions, before) == 8 + 3 * P);
static_assert(offsetof(GamutSystemOptions, interval) == 8 + 4 * P);
static_assert(offsetof(GamutSystemOptions, offset) == 12 + 4 * P);
static_assert(sizeof(GamutSystemOptions) == 16 + 4 * P);

static_assert(offsetof(GamutLogV1, struct_size) == 0);
static_assert(offsetof(GamutLogV1, write) == fn(1));
static_assert(sizeof(GamutLogV1) == table(1));

static_assert(offsetof(GamutSystemsV1, add_system) == fn(1));
static_assert(sizeof(GamutSystemsV1) == table(1));
static_assert(offsetof(GamutSystemsV2, add_system) == fn(1));
static_assert(sizeof(GamutSystemsV2) == table(1));

static_assert(offsetof(GamutSceneV1, find_by_name) == fn(1));
static_assert(offsetof(GamutSceneV1, create) == fn(2));
static_assert(offsetof(GamutSceneV1, destroy) == fn(3));
static_assert(offsetof(GamutSceneV1, alive) == fn(4));
static_assert(offsetof(GamutSceneV1, entity_count) == fn(5));
static_assert(offsetof(GamutSceneV1, get_name) == fn(6));
static_assert(offsetof(GamutSceneV1, get_position) == fn(7));
static_assert(offsetof(GamutSceneV1, set_position) == fn(8));
static_assert(offsetof(GamutSceneV1, get_rotation) == fn(9));
static_assert(offsetof(GamutSceneV1, set_rotation) == fn(10));
static_assert(offsetof(GamutSceneV1, get_scale) == fn(11));
static_assert(offsetof(GamutSceneV1, set_scale) == fn(12));
static_assert(offsetof(GamutSceneV1, parent) == fn(13));
static_assert(sizeof(GamutSceneV1) == table(13));

static_assert(offsetof(GamutFunctionsV1, register_function) == fn(1));
static_assert(offsetof(GamutFunctionsV1, set_result) == fn(2));
static_assert(offsetof(GamutFunctionsV1, set_error) == fn(3));
static_assert(offsetof(GamutFunctionsV1, call) == fn(4));
static_assert(sizeof(GamutFunctionsV1) == table(4));

static_assert(offsetof(GamutEditorV1, add_command) == fn(1));
static_assert(offsetof(GamutEditorV1, notify) == fn(2));
static_assert(sizeof(GamutEditorV1) == table(2));

static_assert(offsetof(GamutComponentsV1, has) == fn(1));
static_assert(offsetof(GamutComponentsV1, get_json) == fn(2));
static_assert(offsetof(GamutComponentsV1, set_json) == fn(3));
static_assert(offsetof(GamutComponentsV1, remove) == fn(4));
static_assert(offsetof(GamutComponentsV1, each) == fn(5));
static_assert(sizeof(GamutComponentsV1) == table(5));

static_assert(offsetof(GamutEditorV2, add_command) == fn(1));
static_assert(offsetof(GamutEditorV2, notify) == fn(2));
static_assert(offsetof(GamutEditorV2, add_panel) == fn(3));
static_assert(offsetof(GamutEditorV2, add_inspector) == fn(4));
static_assert(offsetof(GamutEditorV2, add_component_type) == fn(5));
static_assert(offsetof(GamutEditorV2, add_gizmo) == fn(6));
static_assert(offsetof(GamutEditorV2, request_command) == fn(7));
static_assert(offsetof(GamutEditorV2, draw_line) == fn(8));
static_assert(offsetof(GamutEditorV2, draw_circle) == fn(9));
static_assert(offsetof(GamutEditorV2, handle_point) == fn(10)); // appended by ADR-1071
static_assert(sizeof(GamutEditorV2) == table(10));

static_assert(offsetof(GamutUiV1, text) == fn(1));
static_assert(offsetof(GamutUiV1, text_muted) == fn(2));
static_assert(offsetof(GamutUiV1, heading) == fn(3));
static_assert(offsetof(GamutUiV1, separator) == fn(4));
static_assert(offsetof(GamutUiV1, same_line) == fn(5));
static_assert(offsetof(GamutUiV1, button) == fn(6));
static_assert(offsetof(GamutUiV1, checkbox) == fn(7));
static_assert(offsetof(GamutUiV1, slider_float) == fn(8));
static_assert(offsetof(GamutUiV1, drag_float3) == fn(9));
static_assert(offsetof(GamutUiV1, input_text) == fn(10));
static_assert(offsetof(GamutUiV1, color_edit) == fn(11));
static_assert(offsetof(GamutUiV1, combo) == fn(12));
static_assert(offsetof(GamutUiV1, field_float) == fn(13));
static_assert(offsetof(GamutUiV1, field_int) == fn(14));
static_assert(offsetof(GamutUiV1, field_bool) == fn(15));
static_assert(offsetof(GamutUiV1, field_text) == fn(16));
static_assert(offsetof(GamutUiV1, field_vec3) == fn(17));
static_assert(offsetof(GamutUiV1, field_color) == fn(18));
static_assert(sizeof(GamutUiV1) == table(18));

TEST_CASE("plugin ABI: published interface names and constants stay fixed") {
    // Plugins ask for interfaces by these exact strings; renaming one unserves every plugin using it.
    CHECK(std::strcmp(GAMUT_LOG_INTERFACE_1, "gamut.log.1") == 0);
    CHECK(std::strcmp(GAMUT_SYSTEMS_INTERFACE_1, "gamut.systems.1") == 0);
    CHECK(std::strcmp(GAMUT_SYSTEMS_INTERFACE_2, "gamut.systems.2") == 0);
    CHECK(std::strcmp(GAMUT_SCENE_INTERFACE_1, "gamut.scene.1") == 0);
    CHECK(std::strcmp(GAMUT_FUNCTIONS_INTERFACE_1, "gamut.functions.1") == 0);
    CHECK(std::strcmp(GAMUT_EDITOR_INTERFACE_1, "gamut.editor.1") == 0);
    CHECK(std::strcmp(GAMUT_COMPONENTS_INTERFACE_1, "gamut.components.1") == 0);
    CHECK(std::strcmp(GAMUT_EDITOR_INTERFACE_2, "gamut.editor.2") == 0);
    CHECK(std::strcmp(GAMUT_UI_INTERFACE_1, "gamut.ui.1") == 0);
    CHECK(GAMUT_PLUGIN_OK == 0);
    CHECK(GAMUT_PLUGIN_ERROR == 1);
    CHECK(GAMUT_NULL_ENTITY == 0);
    CHECK(GAMUT_NO_COMPONENT == static_cast<std::size_t>(-1));
    CHECK(GAMUT_PHASE_PRE_UPDATE == 0);
    CHECK(GAMUT_PHASE_FIXED_UPDATE == 1);
    CHECK(GAMUT_PHASE_UPDATE == 2);
    CHECK(GAMUT_PHASE_POST_UPDATE == 3);
    CHECK(GAMUT_LOG_DEBUG == 1);
    CHECK(GAMUT_LOG_INFO == 2);
    CHECK(GAMUT_LOG_WARN == 3);
    CHECK(GAMUT_LOG_ERROR == 4);
}
