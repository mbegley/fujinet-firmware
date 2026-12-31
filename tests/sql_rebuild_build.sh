#!/bin/bash
# Build an isolated test executable using the existing Debug ON link inputs.
set -eu
build=$(realpath "$1")
out=$(realpath "$2")
test "$build" != "$out"
grep -q '^FN_ENABLE_DATABASE:BOOL=ON' "$build/CMakeCache.txt"
mkdir -p "$out"
cp -r "$build/dist/data" "$out/"
objects=()
for src in tests/SqlRebuild{,Driver}.cpp lib/database/{DatabaseService,SqlAdministration,QueryProtocol,ConsoleSession}.cpp; do
    obj="$out/$(basename "$src").o"
    objects+=("$obj")
    g++ -std=gnu++20 -g -Werror -DFN_REBUILD_TEST -DBUILD_ATARI -D__PC_BUILD_DEBUG__ -Itests -Ilib/database -Iinclude -Ilib/sqlite -c "$src" -o "$obj"
done
cd "$build"
python3 - "$out" "${objects[@]}" <<'PY'
from pathlib import Path
import shlex, subprocess, sys
args = shlex.split(Path('CMakeFiles/fujinet.dir/link.txt').read_text())
args = [a for a in args if not a.startswith('-Wl,--dependency-file=')]
args[args.index('-o')+1] = sys.argv[1]+'/fujinet'
subprocess.run([args[0],'-Wl,--wrap=main,--wrap=sqlite3_exec',*sys.argv[2:],*args[1:]],check=True)
PY
