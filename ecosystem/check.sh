#!/usr/bin/env bash
set -euo pipefail

project="${1:?project required}"
compiler="$(realpath "${2:?compiler source required}")"
jar="$compiler/target/OwIDE.jar"
manifest="$(dirname "$(realpath "$0")")/compatibility.json"
read -r ref mode < <(python3 - "$manifest" "$project" <<'PY'
import json, sys
data = json.load(open(sys.argv[1]))
entry, = [p for p in data["projects"] if p["repo"] == sys.argv[2]]
print(entry["ref"], entry["mode"])
PY
)
work="$(mktemp -d)"
trap 'rm -rf "$work"' EXIT
git clone --quiet --no-checkout "https://github.com/OW-Programing-Language/$project.git" "$work/project"
git -C "$work/project" checkout --quiet --detach "$ref"
test "$(git -C "$work/project" rev-parse HEAD)" = "$ref"
echo "Testing $project@$ref ($mode) against $(git -C "$compiler" rev-parse HEAD)"
cd "$work/project"

ow() { java -jar "$jar" "$@"; }
deps() { if [[ -f dependencies.yml ]]; then ow deps install; fi; }
pure_native() {
  local entry="$1" out
  out="$(mktemp -d "$work/native.XXXXXX")"
  ow llvm "$entry" "$out/main.ll"
  clang -g -fsanitize=address,undefined "$out/main.ll" -o "$out/main"
  ASAN_OPTIONS=detect_leaks=1:halt_on_error=1 UBSAN_OPTIONS=halt_on_error=1 "$out/main"
}
system_native() {
  local entry="$1" out="$2"
  local -a flags
  read -r -a flags <<< "$(pkg-config --cflags --libs yaml-0.1 libcurl openssl sqlite3 json-c)"
  ow llvm "$entry" "$out.ll"
  clang -g -fsanitize=address,undefined "$out.ll" \
    "$compiler/native-system/ow_system.c" "$compiler/native-system/ow_system_extra.c" \
    "${flags[@]}" -o "$out"
  ldd "$out" > "$out.dependencies"
  if grep -Ei 'libjvm|libjava' "$out.dependencies"; then return 1; fi
}
export ASAN_OPTIONS=detect_leaks=1:halt_on_error=1
export UBSAN_OPTIONS=halt_on_error=1
case "$project" in
  OWUnit)
    deps
    ow test tests/OWAssertTest.ow
    ow run examples/example.ow
    ;;
  flOW---OW-Modular-Framework)
    pure_native tests/native_lifecycle.ow
    pure_native tests/native_injection.ow
    ;;
  OWCord)
    ow deps install native
    system_native native/smoke.ow "$work/cord"
    "$work/cord"
    system_native native/phase2_smoke.ow "$work/cord-phase2"
    "$work/cord-phase2"
    ;;
  OWChristmas)
    ow deps install native
    system_native native/smoke.ow "$work/christmas-smoke"
    "$work/christmas-smoke"
    system_native native/main.ow "$work/christmas"
    mkdir "$work/init"
    (cd "$work/init"; OWCHRISTMAS_INIT_ONLY=1 "$work/christmas"
      printf '\n# compatibility-preserve\n' >> config.yml
      printf '\n# compatibility-preserve\n' >> rewards.yml
      OWCHRISTMAS_INIT_ONLY=1 "$work/christmas"
      grep -F compatibility-preserve config.yml
      grep -F compatibility-preserve rewards.yml)
    ;;
  night)
    deps
    ow check examples/bookstore/main.ow
    for test in lifecycle rollback cycle missing_dependency restart discovery; do
      ow check "tests/$test.ow"
      ow run "tests/$test.ow"
    done
    ;;
  OW-Graphics)
    deps
    bash native-aot/build.sh "$jar" tests/native_gl_smoke.ow "$work/gl"
    xvfb-run -a env LIBGL_ALWAYS_SOFTWARE=1 "$work/gl"
    ;;
  OW-Engine)
    # Locate the unique native ECS test directory, not the legacy class API.
    mapfile -t entries < <(git ls-files | grep -E '(^|/)tests/core\.ow$')
    [[ ${#entries[@]} -eq 1 ]]
    cd "$(dirname "$(dirname "${entries[0]}")")"
    deps
    pure_native tests/core.ow
    pure_native tests/physics.ow
    ;;
  OW-UI)
    deps
    pure_native tests/native_core.ow
    ;;
  OWler-IDE)
    npm ci --no-audit --no-fund
    OW_SOURCE_DIR="$compiler" npm run bundle:ow
    node -e 'const fs=require("fs"); const m=JSON.parse(fs.readFileSync("vendor/ow/toolchain.json")); if(m.ow_ref!==process.argv[1])process.exit(1)' "$(git -C "$compiler" rev-parse HEAD)"
    npm run test:integration
    ;;
  *) echo "Unsupported project: $project" >&2; exit 2 ;;
esac
echo "PASS $project ($mode)"
