# SPDX-License-Identifier: Apache-2.0
gamut_add_module(groom
    SOURCES src/groom.cpp src/simulation.cpp src/binding.cpp src/component.cpp src/field.cpp src/edit.cpp src/behaviour.cpp src/curves.cpp src/flyaways.cpp src/structure.cpp src/mimic.cpp src/cards.cpp
    src/mimic_face.cpp src/mimic_body.cpp src/rods.cpp src/rig.cpp src/alembic.cpp src/authored.cpp src/fit.cpp src/raster.cpp src/occlusion.cpp src/lookdev.cpp src/hairstyle.cpp src/hairstyle_ropes.cpp
    DEPS GAMUT::Core GAMUT::Scene GAMUT::Anatomy)
# The simulation and strand deform loops are written to vectorise across guides and strands; with
# errno-setting sqrt GCC and Clang keep a branch per square root and vectorise none of them.
# Nothing in the groom reads errno.
target_compile_options(gamut_groom PRIVATE $<$<NOT:$<CXX_COMPILER_ID:MSVC>>:-fno-math-errno>)
