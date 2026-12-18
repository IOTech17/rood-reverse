#!/usr/bin/env bash
# Compile every game C file with the host compiler (syntax only) and summarise failures.
# Usage: port/tools/probe_native.sh [32|64]   (run from repo root)
set -u
export LC_ALL=C
BITS=${1:-64}
OUT=build/port-probe/$BITS
rm -rf "$OUT"; mkdir -p "$OUT"
CFLAGS=(-std=gnu89 -fsyntax-only -m$BITS -w -fno-builtin
        -D PLATFORM_PC -D OBJDIFF -D_LANGUAGE_C
        -include port/include/psxsys/port_compat.h -I port/include/psxsys -I src/include -I . -idirafter include/psx --embed-dir=./)
ok=0; fail=0
: > "$OUT/failed.txt"
while IFS= read -r f; do
  log="$OUT/$(echo "$f" | tr / _).log"
  if gcc "${CFLAGS[@]}" "$f" > "$log" 2>&1; then ok=$((ok+1)); rm -f "$log"
  else fail=$((fail+1)); echo "$f" >> "$OUT/failed.txt"; fi
done < <(find src -name '*.c' -not -path '*/lib*/*' | sort)
echo "bits=$BITS ok=$ok fail=$fail"
cat "$OUT"/*.log 2>/dev/null | grep -oE 'error: .*' | sed -E "s/'[^']*'/'X'/g" | sort | uniq -c | sort -rn | head -25
