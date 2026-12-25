#!/bin/bash
# Build the game (area51_game.vpk) on Linux or WSL and keep the link errors.
# Usage: wsl_build_game.sh          release build (retail configuration) in build/vita
#        wsl_build_game.sh dev      development build (asserts, logging, test switches) in build/vita-dev
# Output: game_build.log and undefined.txt (one symbol per line, with a count) in that folder
set -uo pipefail
if [ -z "${VITASDK:-}" ]; then source /etc/profile.d/vitasdk.sh; fi
export PATH="$VITASDK/bin:$PATH"
here="$(cd "$(dirname "$0")/.." && pwd)"
B="$here/../build/vita"; release=ON
if [ "${1:-}" = dev ]; then B="$here/../build/vita-dev"; release=OFF; fi
cmake -S "$here" -B "$B" -G Ninja -DCMAKE_BUILD_TYPE=Release -DVITA_RELEASE=$release >/dev/null
cmake --build "$B" --target area51_game.vpk -- -k 0 > "$B/game_build.log" 2>&1
status=$?
grep -E "error:|Error " "$B/game_build.log" | grep -v "undefined reference" | head -20
grep -o "undefined reference to \`[^']*'" "$B/game_build.log" | sed -E "s/undefined reference to \`//; s/'$//" \
  | sort | uniq -c | sort -rn > "$B/undefined.txt"
# Guard: the CRT's .init holds only the crti/crtn halves of _init (12 bytes).
# Anything bigger means game code was placed in .init and runs before main().
init_size=$(arm-vita-eabi-readelf -SW "$B/area51_game" 2>/dev/null | awk '$2==".init"{print strtonum("0x"$6)}')
if [ -n "$init_size" ] && [ "$init_size" -gt 16 ]; then
  echo "BAD: .init is $init_size bytes (expected 12): code in section .init runs before main()"
  status=1
fi
ls -l "$B/area51_game.vpk" 2>/dev/null
echo "exit $status, compile errors $(grep -c ' error: ' "$B/game_build.log"), undefined symbols $(wc -l < "$B/undefined.txt")"
