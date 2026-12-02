#!/usr/bin/env bash
# Cross-compile RSHELL.EXE for 16-bit DOS with Open Watcom 1.9 (Linux host).
set -euo pipefail

ROOT="$(cd "$(dirname "$0")" && pwd)"
export WATCOM="${WATCOM:-$HOME/opt/watcom}"
export PATH="$WATCOM/binl:$PATH"
export INCLUDE="$WATCOM/h"

MTCP="$ROOT/mTCP/src"
BUILD="$ROOT/build"
INC="$BUILD/inc"

rm -rf "$BUILD"
mkdir -p "$INC"

# mTCP's #includes use mixed case ("Utils.h", "Global.Cfg") against
# upper-case files. Give the compiler every spelling it asks for.
for f in "$MTCP"/TCPINC/* "$MTCP"/INCLUDE/*; do
  base="$(basename "$f")"
  lower="${base,,}"
  ln -sf "$f" "$INC/$base"
  ln -sf "$f" "$INC/$lower"
done
for name in Eth.h tcpSockM.h Timer.h Utils.h Global.Cfg; do
  ln -sf "$INC/${name,,}" "$INC/$name"
done
ln -sf "$ROOT/src/RSHELL.CFG" "$INC/rshell.cfg"

MODEL=-mc
CFLAGS=(-0 "$MODEL" '-DCFG_H="rshell.cfg"' -oh -os -s -zp2 -zpw -we -zq "-i=$INC")

cd "$BUILD"
for m in PACKET ARP ETH IP TCP TCPSOCKM UTILS TIMER TRACE; do
  wpp "$MTCP/TCPLIB/$m.CPP" "${CFLAGS[@]}" "-fo=${m,,}.obj"
done
wasm -0 "$MODEL" -zq "$MTCP/TCPLIB/IPASM.ASM" -fo=ipasm.obj
wasm -0 "$MODEL" -zq "$ROOT/src/HOOKS.ASM" -fo=hooks.obj
wpp "$ROOT/src/RSHELL.CPP" "${CFLAGS[@]}" -fo=rshell.obj

wlink system dos option quiet option map option eliminate option stack=4096 \
  name rshell.exe file "$(ls *.obj | paste -sd, -)"

ls -l rshell.exe
