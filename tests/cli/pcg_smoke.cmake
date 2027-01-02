# SPDX-License-Identifier: Apache-2.0
# ProceduralGraph components in the CLI's headless game (ADR-2697): `gamut check` accepts a
# procedural graph, and a `gamut test` case gives an entity the component and finds the graph's
# objects under it with their point data. No GPU needed.
#   cmake -DGAMUT_CLI=<gamut> -DWORK=<dir> -P pcg_smoke.cmake
file(REMOVE_RECURSE "${WORK}")
file(MAKE_DIRECTORY "${WORK}")
set(game "${WORK}/game")
execute_process(COMMAND "${GAMUT_CLI}" new "${game}" --template empty --no-bake RESULT_VARIABLE r OUTPUT_QUIET ERROR_QUIET)
if(NOT r EQUAL 0)
    message(FATAL_ERROR "gamut new failed: ${r}")
endif()
# A 3 x 2 grid, 2 m apart, each point tagged with age = 4.
file(WRITE "${game}/assets/world/rows.vpcg" [=[
{
  "format": "gamut.graph",
  "version": 1,
  "domain": "procedural",
  "nodes": [
    {"id": 1, "type": "pcg.grid", "position": [0, 0], "inputs": {"count_x": 3, "count_z": 2, "spacing": 2}},
    {"id": 2, "type": "pcg.set_attribute", "position": [200, 0], "inputs": {"name": "age", "source": "constant", "value": 4}},
    {"id": 3, "type": "pcg.output", "position": [400, 0]}
  ],
  "links": [
    {"from": [1, "points"], "to": [2, "points"]},
    {"from": [2, "points"], "to": [3, "points"]}
  ]
}
]=])
execute_process(COMMAND "${GAMUT_CLI}" check "${game}" RESULT_VARIABLE r OUTPUT_VARIABLE out ERROR_VARIABLE err)
if(NOT r EQUAL 0 OR NOT out MATCHES " 0 problems")
    message(FATAL_ERROR "gamut check: ${r}\n${out}\n${err}")
endif()
file(WRITE "${game}/tests/pcg.test.luau" [=[
local T = {}
function T:test_graph_spawns_points(t)
    local rows = scene.spawn("Rows")
    rows:set("ProceduralGraph", {graph = "world/rows.vpcg", default_primitive = "cube"})
    t:wait_until(function() return #rows:children() == 6 end, 10, "the graph places 6 objects")
    local seen = 0
    for _, child in rows:children() do
        local p = procgen.point(child)
        t:expect(p ~= nil, "each object carries its point")
        t:equal(p.attributes.age, 4)
        seen += 1
    end
    t:equal(seen, 6)
    t:expect(procgen.point(rows) == nil, "the owner is not a point")
end
return T
]=])
execute_process(COMMAND "${GAMUT_CLI}" test "${game}" RESULT_VARIABLE r OUTPUT_VARIABLE out ERROR_VARIABLE err)
if(NOT r EQUAL 0)
    message(FATAL_ERROR "gamut test failed: ${r}\n${out}\n${err}")
endif()
message(STATUS "procedural graph CLI smoke test passed")
