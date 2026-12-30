#!/usr/bin/env bash
# Copies the Python of THIS Linux (the one you build on) into a folder that gets merged into the
# rybikOS initramfs: the interpreter, a trimmed standard library and the shared libraries it needs.
#   tools/bundle-python.sh OUTDIR          (PYTHON=/path/to/python3 to pick a specific one)
set -euo pipefail

OUT="${1:?usage: bundle-python.sh OUTDIR}"
PY="${PYTHON:-$(command -v python3 || true)}"
[[ -n "$PY" && -x "$PY" ]] || { echo "python3 not found (try: ./build.sh deps)"; exit 1; }
PYREAL="$(readlink -f "$PY")"
VER="$("$PY" -c 'import sys; print("%d.%d" % sys.version_info[:2])')"
STDLIB="$("$PY" -c 'import sysconfig; print(sysconfig.get_paths()["stdlib"])')"
[[ -d "$STDLIB" && -f "$STDLIB/os.py" ]] || { echo "cannot find the Python standard library ($STDLIB)"; exit 1; }
echo "    bundling Python $VER from $PYREAL"

rm -rf "$OUT"
mkdir -p "$OUT/usr/bin" "$OUT/usr/lib" "$OUT/lib/x86_64-linux-gnu" "$OUT/lib64"
cp -L "$PYREAL" "$OUT/usr/bin/python$VER"
ln -s "python$VER" "$OUT/usr/bin/python3"

# Standard library, minus things that are big and useless here (tests, GUI toolkit, docs, installers)
tar -C "$STDLIB" -cf - \
  --exclude='test' --exclude='tests' --exclude='idlelib' --exclude='tkinter' --exclude='turtledemo' \
  --exclude='lib2to3' --exclude='ensurepip' --exclude='distutils' --exclude='pydoc_data' --exclude='venv' \
  --exclude='site-packages' --exclude='dist-packages' --exclude='__pycache__' --exclude='config-*' \
  --exclude='turtle.py' --exclude='__phello__' --exclude='sitecustomize.py' --exclude='usercustomize.py' \
  --exclude='_tkinter*' --exclude='_curses*' --exclude='_gdbm*' --exclude='_dbm*' --exclude='_test*' \
  --exclude='_ctypes_test*' --exclude='xxlimited*' --exclude='_xxtestfuzz*' --exclude='_xxsubinterpreters*' . \
  | tar -C "$OUT/usr/lib" --one-top-level="python$VER" -xf -

# Shared libraries: everything ldd reports for the interpreter and every extension module we kept.
LIBS="$(mktemp)"
trap 'rm -f "$LIBS"' EXIT
for f in "$PYREAL" $(find "$OUT/usr/lib/python$VER" -name '*.so*' -type f); do
  ldd "$f" 2>/dev/null || true
done | awk '/=> \//{print $3} /^[[:space:]]*\/.* \(0x/{print $1}' | sort -u > "$LIBS"

while read -r lib; do
  [[ -f "$lib" ]] || continue
  base="$(basename "$lib")"
  if [[ "$base" == ld-linux* ]]; then
    cp -L "$lib" "$OUT/lib64/$base"
  else
    cp -L "$lib" "$OUT/lib/x86_64-linux-gnu/$base"
  fi
done < "$LIBS"
# the loader's name is fixed inside the python binary
if [[ ! -e "$OUT/lib64/ld-linux-x86-64.so.2" ]]; then
  echo "dynamic loader missing from the bundle"; exit 1
fi

# Precompile to .pyc so programs start fast (same Python, same format)
"$PY" -m compileall -q -j 0 "$OUT/usr/lib/python$VER" >/dev/null 2>&1 || true

strip --strip-unneeded "$OUT/usr/bin/python$VER" 2>/dev/null || true
echo "    -> $OUT  ($(du -sh "$OUT" | cut -f1) unpacked)"
