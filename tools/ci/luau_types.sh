#!/usr/bin/env bash
# Type-checks Luau scripts against engine/script/api/gamut.d.luau with luau-lsp (ADR-2522).
#
#   tools/ci/luau_types.sh <folder>...
#
# Every *.luau file under the folders (definition files excluded) is checked in non-strict mode
# with the type checker the luau-lsp VS Code extension uses by default (--no-flags-enabled: the
# new solver that every flag turns on does not report misspelt engine names in non-strict
# scripts). Type and syntax errors fail; lint warnings are printed only. luau-lsp is a pinned
# release, checked against its SHA-256 and kept in $LUAU_LSP_DIR (default: a temp folder).
set -euo pipefail

version=1.71.0
sha256=8da6ed202c577bca5907ba40d43eb8f50c8807f427a866622c8831fdc11418c2
root="$(cd "$(dirname "$0")/../.." && pwd)"
defs="$root/engine/script/api/gamut.d.luau"
[ "$#" -gt 0 ] || { echo "usage: $0 <folder>..." >&2; exit 2; }

dir="${LUAU_LSP_DIR:-${RUNNER_TEMP:-/tmp}/luau-lsp-$version}"
exe="$dir/luau-lsp"
if [ ! -x "$exe" ]; then
  mkdir -p "$dir"
  zip="$dir/luau-lsp.zip"
  curl -fsSL --retry 3 -o "$zip" \
    "https://github.com/JohnnyMorganz/luau-lsp/releases/download/$version/luau-lsp-linux-x86_64.zip"
  echo "$sha256  $zip" | sha256sum -c --quiet -
  unzip -oq "$zip" -d "$dir"
  chmod +x "$exe"
fi

files=()
for folder in "$@"; do
  while IFS= read -r -d '' f; do files+=("$f"); done \
    < <(find "$folder" -name '*.luau' ! -name '*.d.luau' -print0 | sort -z)
done
[ "${#files[@]}" -gt 0 ] || { echo "no .luau files under $*" >&2; exit 1; }
echo "luau-lsp $version: checking ${#files[@]} scripts against $defs"
# luau-lsp exits non-zero when any file has a type or syntax error.
set +e
"$exe" analyze --no-flags-enabled --platform=standard --definitions=@gamut="$defs" "${files[@]}" 2>&1 \
  | grep -v '^\[INFO\]'
status=${PIPESTATUS[0]}
set -e
[ "$status" -eq 0 ] && echo "no type errors" || echo "luau-lsp found type errors (exit $status)"
exit "$status"
