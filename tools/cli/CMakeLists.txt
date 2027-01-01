# SPDX-License-Identifier: Apache-2.0
add_executable(gamut_cli main.cpp)
set_target_properties(gamut_cli PROPERTIES OUTPUT_NAME gamut)
target_link_libraries(gamut_cli PRIVATE GAMUT::Anatomy GAMUT::Library GAMUT::Player GAMUT::Assets GAMUT::Project GAMUT::Script GAMUT::Gameplay GAMUT::Net GAMUT::World GAMUT::Runtime GAMUT::Compute GAMUT::Groom GAMUT::Traffic)
gamut_configure_target(gamut_cli)
target_compile_definitions(gamut_cli PRIVATE GAMUT_MAKEHUMAN_DIR="${PROJECT_SOURCE_DIR}/third_party/makehuman")
# `gamut export` ships gamut_player from the same folder by default.
add_dependencies(gamut_cli gamut_player_app)
