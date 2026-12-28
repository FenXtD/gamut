# Parser fuzz seeds

Real project files that `tests/robustness/parser_fuzz_tests.cpp` mutates as fuzz seeds: two scenes,
prefabs, materials, a tileset, a texture and two WAV clips. They were taken from the former
`samples/arena` and `samples/dungeon_crawler` projects (now in the
[gamut-demo-projects](https://github.com/FenXtD/gamut-demo-projects) repository) so the fuzzers
keep their coverage without shipping whole games in the engine repository. All of them are
Gamut's own content under the repository's Apache-2.0 licence.
