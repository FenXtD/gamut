# SPDX-License-Identifier: Apache-2.0
# Node-graph documents shared by visual scripts (.vgraph -> Luau source) and material graphs
# (.vmatgraph -> GLSL surface function) and procedural graphs (.vpcg -> placed points, ADR-2501).
# Pure data, code generation and CPU evaluation: no Luau, no GPU.
gamut_add_module(graph
    SOURCES src/graph.cpp src/material_graph.cpp src/procedural_graph.cpp src/particle_graph.cpp src/sound_graph.cpp
    DEPS GAMUT::Core)
