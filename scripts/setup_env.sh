#!/usr/bin/env bash
# One-time setup: Python venv, Magic Lantern at the cameras' commit, ARM toolchain, one ML
# platform build per camera in cameras.toml (symbol table + ML ZIP for QEMU), ML/ASTRO data.
# Everything lands in .venv/, .build/ and .astro-data/ (all gitignored). No sudo needed.
set -euo pipefail

REPO="$(cd "$(dirname "$0")/.." && pwd)"
BUILD="$REPO/.build"
ML_COMMIT=ed3e7c0dfacfdeaf3349dee73edf9e3621217462
TOOLCHAIN_NAME=arm-gnu-toolchain-12.3.rel1-x86_64-arm-none-eabi
TOOLCHAIN_URL="https://developer.arm.com/-/media/Files/downloads/gnu/12.3.rel1/binrel/$TOOLCHAIN_NAME.tar.xz"

mkdir -p "$BUILD/bin"

echo "== Python environment"
# uv when available (also looked for in ~/.local/bin, where its installer puts it); it
# fetches a Python too, so no python3-venv package is needed. Otherwise plain venv + pip.
UV="$(command -v uv || true)"
[[ -z "$UV" && -x "$HOME/.local/bin/uv" ]] && UV="$HOME/.local/bin/uv"
if [[ -n "$UV" ]]; then
    "$UV" venv --quiet --allow-existing "$REPO/.venv"
    "$UV" pip install --quiet --python "$REPO/.venv/bin/python" -e "$REPO[test,build]"
else
    python3 -m venv "$REPO/.venv"
    "$REPO/.venv/bin/pip" install -q -e "$REPO[test,build]"
fi

echo "== Magic Lantern $ML_COMMIT"
if [[ ! -d "$BUILD/magiclantern/.git" ]]; then
    git clone --quiet --no-checkout --filter=blob:none \
        https://github.com/reticulatedpines/magiclantern_simplified.git "$BUILD/magiclantern"
fi
git -C "$BUILD/magiclantern" fetch --quiet --depth 1 origin "$ML_COMMIT"
git -C "$BUILD/magiclantern" checkout --quiet --detach "$ML_COMMIT"

echo "== ARM toolchain"
if command -v arm-none-eabi-gcc >/dev/null; then
    TOOLCHAIN_BIN="$(dirname "$(command -v arm-none-eabi-gcc)")"
else
    if [[ ! -x "$BUILD/toolchain/$TOOLCHAIN_NAME/bin/arm-none-eabi-gcc" ]]; then
        mkdir -p "$BUILD/toolchain"
        curl --fail --location --retry 3 --silent --show-error "$TOOLCHAIN_URL" |
            tar -xJ -C "$BUILD/toolchain"
    fi
    TOOLCHAIN_BIN="$BUILD/toolchain/$TOOLCHAIN_NAME/bin"
fi
"$TOOLCHAIN_BIN/arm-none-eabi-gcc" --version | head -1

# ML's module build calls hostname(1), which Arch only ships in inetutils.
if ! command -v hostname >/dev/null; then
    printf '#!/bin/sh\ncat /etc/hostname 2>/dev/null || uname -n\n' > "$BUILD/bin/hostname"
    chmod +x "$BUILD/bin/hostname"
fi

# ML's readme2modulestrings.py runs on the system python3 and needs distutils.spawn, removed
# in Python 3.12, and rst2html. Provide both without sudo: a one-function distutils stand-in
# on PYTHONPATH, and rst2html from the venv's docutils (the `build` extra).
if ! /usr/bin/python3 -c "import distutils.spawn" 2>/dev/null; then
    mkdir -p "$BUILD/pyshim/distutils"
    : > "$BUILD/pyshim/distutils/__init__.py"
    printf 'import shutil\n\n\ndef find_executable(name):\n    return shutil.which(name)\n' \
        > "$BUILD/pyshim/distutils/spawn.py"
fi
if ! command -v rst2html >/dev/null && ! command -v rst2html.py >/dev/null; then
    ln -sf "$REPO/.venv/bin/rst2html" "$BUILD/bin/rst2html"
fi

# One ML build per camera in cameras.toml: its symbol table, and the card ZIP for QEMU.
for platform in $("$REPO/.venv/bin/astroml" cameras platforms); do
    echo "== Magic Lantern $platform build"
    PATH="$BUILD/bin:/usr/bin:$PATH" PYTHONPATH="$BUILD/pyshim" make -C "$BUILD/magiclantern/platform/$platform" \
        ARM_BINPATH="$TOOLCHAIN_BIN" -j"$(nproc)" >"$BUILD/ml-$platform-build.log" 2>&1 ||
        { tail -20 "$BUILD/ml-$platform-build.log"; exit 1; }
    ls -l "$BUILD/magiclantern/platform/$platform/build/magiclantern.zip"
done

echo "== ML/ASTRO data"
"$REPO/.venv/bin/astroml" data all

echo "Done. Next: scripts/build.sh, then astroml qemu setup / sd / run."
