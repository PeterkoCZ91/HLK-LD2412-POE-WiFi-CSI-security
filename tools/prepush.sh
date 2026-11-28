#!/usr/bin/env bash
# Lokální reprodukce CI (.github/workflows/build.yml) před pushem.
#
#   tools/prepush.sh           plná sada: build matice + size budget + native testy
#                              + tooling testy + cppcheck + web JS + web_interface.h
#                              + API/docs parity + anonymizace + shoda verzí
#   tools/prepush.sh --fast    jen native testy + shoda verzí (rychlá smyčka)
#
# Env matice se čte přímo z build.yml (jedna pravda). Na konci tabulka PASS/FAIL,
# exit 1 když cokoli selže. Proměnné: BASE_REF (default origin/main, fallback main),
# ROOT_DIR (default kořen repa; pro test na kopii).
set -uo pipefail

ROOT_DIR="${ROOT_DIR:-$(cd "$(dirname "$0")/.." && pwd -P)}"
cd "$ROOT_DIR" || exit 2

FAST=0
[ "${1:-}" = "--fast" ] && FAST=1

NAMES=()
RESULTS=()
DETAILS=()
FAILED=0

record() { # name status detail
  NAMES+=("$1"); RESULTS+=("$2"); DETAILS+=("${3:-}")
  [ "$2" = "FAIL" ] && FAILED=1
  printf '>>> %-34s %s %s\n' "$1" "$2" "${3:-}"
}

run_step() { # name cmd...   (výstup do .pio/prepush-<name>.log, tail při chybě)
  local name="$1"; shift
  local log=".pio/prepush-${name//[^A-Za-z0-9_.-]/_}.log"
  mkdir -p .pio
  echo "--- $name: $*"
  if "$@" >"$log" 2>&1; then
    record "$name" PASS
  else
    tail -25 "$log" >&2
    record "$name" FAIL "(log: $log)"
  fi
}

# --- placeholder secrets jako v CI (nepřepisuje existující) ---
[ -f include/secrets.h ] || cp include/secrets.h.example include/secrets.h
[ -f include/known_devices.h ] || cp include/known_devices.h.example include/known_devices.h

# --- shoda verzí: platformio FW_VERSION == README badge == CHANGELOG top ---
check_versions() {
  local pio readme chg
  pio=$(grep -oE 'FW_VERSION=\\?"v[0-9]+\.[0-9]+\.[0-9]+[A-Za-z0-9.-]*' platformio.ini | sed -E 's/.*"v//' | sort -u)
  readme=$(grep -m1 -oE 'badge/Version-[0-9]+\.[0-9]+\.[0-9]+[A-Za-z0-9.]*' README.md | sed 's/badge\/Version-//')
  chg=$(grep -m1 -oE '^## \[[0-9]+\.[0-9]+\.[0-9]+[A-Za-z0-9.-]*\]' CHANGELOG.md | tr -d '#[] ')
  echo "platformio FW_VERSION: $(echo "$pio" | tr '\n' ' ')| README badge: $readme | CHANGELOG top: $chg"
  if [ -z "$pio" ] || [ -z "$readme" ] || [ -z "$chg" ]; then echo "chybí verze v některém zdroji"; return 1; fi
  if [ "$(echo "$pio" | wc -l)" -ne 1 ]; then echo "platformio.ini obsahuje víc různých FW_VERSION"; return 1; fi
  [ "$pio" = "$readme" ] && [ "$pio" = "$chg" ]
}
echo "--- version consistency"
if VOUT=$(check_versions 2>&1); then record "version consistency" PASS "$VOUT"
else echo "$VOUT" >&2; record "version consistency" FAIL "$VOUT"; fi

# --- native testy ---
run_step "native tests (pio test)" pio test -e native

if [ "$FAST" -eq 0 ]; then
  # env matice z build.yml
  ENVS=$(awk '/^ *env:$/{f=1;next} f&&/^ *- /{print $2;next} f{exit}' .github/workflows/build.yml)
  if [ -z "$ENVS" ]; then record "parse CI env matrix" FAIL "build.yml: žádné env"; fi
  for e in $ENVS; do
    run_step "build $e" python3 tools/build_firmware.py -e "$e"
    if [ -f ".pio/build-$e.log" ]; then
      run_step "size budget $e" bash tools/check_size_budget.sh "$e" ".pio/build-$e.log"
    else
      record "size budget $e" FAIL "chybí .pio/build-$e.log (build selhal?)"
    fi
  done

  if python3 -c 'import numpy, sklearn' 2>/dev/null; then
    run_step "tooling unittests" python3 -m unittest discover -s tools/tests
  else
    record "tooling unittests" SKIP "numpy/scikit-learn nenainstalováno"
  fi
  if command -v cppcheck >/dev/null; then run_step "cppcheck" bash tools/run_cppcheck.sh
  else record "cppcheck" SKIP "cppcheck není na PATH"; fi
  run_step "web JS syntax" bash tools/check_web_js.sh
  run_step "web_interface.h up to date" python3 tools/build_web.py --check
  run_step "API/docs parity" python3 tools/check_api_docs.py

  # --- anonymizace: přidané řádky vs BASE_REF (commity + working tree) ---
  BASE="${BASE_REF:-origin/main}"
  git rev-parse --verify -q "$BASE" >/dev/null || BASE=main
  echo "--- anonymization grep (diff vs $BASE)"
  PAT='/home/[a-z0-9_]+|/Users/[a-z0-9_]+|no[n]ame|api[_-]?key[[:space:]]*[:=][[:space:]]*"[^"]{8,}|passwd[[:space:]]*[:=][[:space:]]*"[^"]+|ssh[p]ass|://[^/@" ]+:[^/@" ]+@|BEGIN (RSA|EC|OPENSSH) PRIVATE|ghp_[A-Za-z0-9]|gsk_[A-Za-z0-9]|sk-[A-Za-z0-9]{16}'
  HITS=$(git diff -U0 "$BASE" -- . ':!*.bin' ':!tools/prepush.sh' 2>/dev/null | grep -E '^\+[^+]' | grep -nEi "$PAT" || true)
  if [ -n "$HITS" ]; then echo "$HITS" | head -20 >&2; record "anonymization grep" FAIL "$(echo "$HITS" | wc -l) nálezů vs $BASE"
  else record "anonymization grep" PASS "vs $BASE"; fi
fi

echo
echo "================ prepush summary ================"
for i in "${!NAMES[@]}"; do
  printf '%-34s %-5s %s\n' "${NAMES[$i]}" "${RESULTS[$i]}" "${DETAILS[$i]:0:70}"
done
echo "================================================="
if [ "$FAILED" -ne 0 ]; then echo "PREPUSH: FAIL — nepushovat"; exit 1; fi
echo "PREPUSH: OK$([ "$FAST" -eq 1 ] && echo ' (--fast: build/size/cppcheck/web/anon NEPROVEDENO)')"
