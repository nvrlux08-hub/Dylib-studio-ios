#!/bin/bash
# Build DBTBench.ipa: sync bench+core sources into the SwiftPM C target,
# xtool release build, bundle-sign + verify, deliver to your_files.
#
# Core selection: if ../src/*.c contains a real translator core
# (any .c besides dbt_interp.c), link it + interpreter. If only the
# interpreter exists, link interpreter + stub translator (DBT mode
# traps UNIMPLEMENTED, app says so). If neither, full stub. The build
# prints which, loudly, and writes it to BUILD-CORE-STATUS.txt.
set -euo pipefail
cd "$(dirname "$0")"
ROOT=..
APP=DBTBench
CBENCH=$APP/Sources/CBench
export PATH="$HOME/workspace/ipa-builder/xtool/swift-6.4.0-RELEASE-ubuntu24.04/usr/bin:$PATH"

echo "== guest blobs + host harness =="
$ROOT/bench/build_guest.sh

echo "== sync C sources into $CBENCH =="
# remove previously synced files (keep cbench.c + include/cbench.h)
find $CBENCH -maxdepth 1 \( -name '*.c' -o -name '*.S' \) ! -name 'cbench.c' -delete
find $CBENCH -maxdepth 1 -name '*.h' -delete
cp $ROOT/bench/src/bench_*.c $CBENCH/
cp $ROOT/bench/realistic/src/bench_*.c $CBENCH/
cp $ROOT/bench/include/bench_common.h $ROOT/bench/include/bench_runner.h $CBENCH/
cp $ROOT/bench/realistic/include/realistic_common.h $CBENCH/
cp $ROOT/bench/build/guest_blobs.h $CBENCH/
cp $ROOT/src/*.h $CBENCH/

CORE_C=$(ls $ROOT/src/*.c $ROOT/src/*.S 2>/dev/null | grep -vE 'interp|test|smoke' || true)
INTERP_C=$(ls $ROOT/src/dbt_interp.c 2>/dev/null || true)
if [ "${DBT_FORCE_STUB:-0}" = "1" ]; then
  echo "DBT_FORCE_STUB=1: pipeline validation build, NOT a proof build"
  CORE_C=""; INTERP_C=""
fi
if [ -n "$CORE_C" ]; then
  echo "CORE: real translator sources: $CORE_C $INTERP_C"
  cp $CORE_C $INTERP_C $CBENCH/
  # Mach-O adaption of ELF assembly (trampoline): strip ELF-only
  # directives, underscore-prefix exported symbols.
  for f in $CBENCH/*.S; do
    [ -f "$f" ] || continue
    python3 - "$f" <<'PYEOF'
import re, sys
p = sys.argv[1]
s = open(p).read()
s = re.sub(r'^\s*\.(type|size|section)\b.*$', '', s, flags=re.M)
s = re.sub(r'\b(dbt_enter|dbt_exit_trampoline|dbt_icache_empty_miss)\b', r'_\1', s)
open(p, 'w').write(s)
print(f"Mach-O adapted {p}")
PYEOF
  done
  echo "/* real DBT core linked */" > $CBENCH/core_flag.h
  echo "real core: $CORE_C + $INTERP_C" > BUILD-CORE-STATUS.txt
elif [ -n "$INTERP_C" ]; then
  echo "WARNING: interpreter present but NO translator core yet."
  echo "WARNING: linking interpreter + STUB translator (DBT mode will trap)."
  cp $INTERP_C $CBENCH/
  cp stub/dbt_stub.c $CBENCH/dbt_stub.c
  # stub also defines interp_* — strip those when real interp is linked
  python3 - <<'PY'
p = "DBTBench/Sources/CBench/dbt_stub.c"
s = open(p).read()
s = s.split("/* === STUB ADAPTER")[0]
open(p, "w").write(s)
PY
  echo "#define DBT_STUB_CORE 1" > $CBENCH/core_flag.h
  echo "STUB translator + real interpreter ($INTERP_C)" > BUILD-CORE-STATUS.txt
else
  echo "WARNING: no core/interpreter sources — linking FULL STUB."
  cp stub/dbt_stub.c $CBENCH/
  echo "#define DBT_STUB_CORE 1" > $CBENCH/core_flag.h
  echo "FULL STUB (no core, no interpreter)" > BUILD-CORE-STATUS.txt
fi
cat BUILD-CORE-STATUS.txt

echo "== icon =="
[ -f $APP/icon.png ] || python3 tools/make_icon.py $APP/icon.png

echo "== xtool build (app) =="
cd $APP
$HOME/workspace/ipa-builder/xtool/xtool.AppImage --appimage-extract-and-run \
  dev build --ipa -c release
cd ..
ls -la $APP/xtool/*.ipa

echo "== xtool build (JIT helper appex) =="
cd DBTJITHelper
$HOME/workspace/ipa-builder/xtool/xtool.AppImage --appimage-extract-and-run \
  dev build --ipa -c release
cd ..
mkdir -p DBTJITHelper/xtool/extracted
python3 -c "import zipfile; zipfile.ZipFile('DBTJITHelper/xtool/DBTJITHelper.ipa').extract('Payload/DBTJITHelper.app/DBTJITHelper','DBTJITHelper/xtool/extracted')"
HELPER_BIN=DBTJITHelper/xtool/extracted/Payload/DBTJITHelper.app/DBTJITHelper
ls -la $HELPER_BIN

echo "== package: sign + verify =="
mkdir -p $HOME/workspace/your_files/arm64-dbt
python3 tools/package_ipa.py $APP/xtool/$APP.ipa \
  $HOME/workspace/your_files/arm64-dbt/DBTBench.ipa \
  entitlements.plist com.lazy.arm64dbt.bench $HELPER_BIN
echo "core status: $(cat BUILD-CORE-STATUS.txt)"
