#!/usr/bin/env bash
# Package the PS4 eboot (ps4/build.sh) into a fake PKG for GoldHEN: $SW_PS4_BUILD/out/IV0000-SVWD00001_00-....pkg.
# The package holds the eboot, the menu fonts and the icon: no game files and, unless the eboot was built with
# SW_GENERATED, no game code. A package built with the game code is made from the player's own game files and is
# theirs alone: never share it.
#   [PGO=generate|use] package.sh [version XX.YY]
set -euo pipefail
HERE="$(cd "$(dirname "$0")" && pwd)"
source "$HERE/env.sh"
VERSION="${1:-00.01}"
build="$SW_PS4_BUILD/build/savagewind${PGO:+-pgo-$PGO}"  # (PGO=generate|use: build.sh's PGO trees)
[ "${PGO:-}" = use ] && : "${THINLTO:=1}"
[ "${THINLTO:-0}" = 1 ] && build="$build-lto"  # (THINLTO=1, the default with PGO=use: build.sh's ThinLTO tree)
eboot="$build/savagewind_eboot/eboot.bin"
[ -f "$eboot" ] || { echo "no eboot: ps4/build.sh first" >&2; exit 1; }

stage="$build/stage"
rm -rf "$stage"
mkdir -p "$stage/sce_sys"
cp "$eboot" "$stage/"
cp "$SW_ROOT/third_party/fonts/FiraSans/FiraSans-SemiBold.ttf" "$SW_ROOT/third_party/fonts/FiraSans/FiraSans-Medium.ttf" \
   "$SW_ROOT/third_party/fonts/FiraSans/OFL.txt" "$stage/"
cp "$SW_ROOT/docs/icon/icon_1024.png" "$stage/icon.png"
# SW_PS4_CACHE=<cache folder of a PC precompile> (default $SW_PS4_BUILD/pcache, when there): its translated shaders and
# SPIR-V go in as /app0/cache/shaders.pack (one file: ps4/pack_cache.py), read when the console's own cache lacks one
# (runtime/nvn/vulkan/shaders.c vk_cache_read): no shader is translated or compiled to SPIR-V on the console. Made with
#   SAVAGEWIND_CACHE_DIR=$SW_PS4_BUILD/pcache SAVAGEWIND_PRECOMPILE_NO_PIPELINES=1 build/savagewind extracted --precompile-shaders
cache="${SW_PS4_CACHE:-$SW_PS4_BUILD/pcache}"
if [ -d "$cache/xlate" ] && [ -d "$cache/spirv" ]; then
    # (the cache must be of this build's shader ids, the Makefile's TRANSLATOR_ID / SPIRV_ID: else the console
    # translates and compiles everything again, and the package's pipeline list is no use either)
    ids="$(cat "$SW_ROOT/runtime/nvn/maxwell/translate.c" "$SW_ROOT/runtime/nvn/maxwell/shader.h" | sha256sum | cut -c1-16)/$(sha256sum < "$SW_ROOT/runtime/nvn/vulkan/spirv.c" | cut -c1-16)"
    if [ "$(head -1 "$cache/precompiled.txt" 2>/dev/null)" != "$ids" ]; then
        echo "shader cache $cache is not of this build ($ids): precompile it again (see above)" >&2
        exit 1
    fi
    mkdir -p "$stage/cache"
    python3 "$HERE/pack_cache.py" "$cache" "$stage/cache/shaders.pack"
    # SW_PS4_PSO_LIST=<a console's cache/vk_pipelines.list for this build>: pre-warmed on a first boot (exec.c pso_load)
    if [ -n "${SW_PS4_PSO_LIST:-}" ]; then cp "$SW_PS4_PSO_LIST" "$stage/cache/vk_pipelines.list"; fi
fi
cc -O2 -I"$SW_ROOT/third_party/stb" "$HERE/make_icon.c" -o "$build/make_icon" -lm
"$build/make_icon" "$SW_ROOT/docs/icon/icon_1024.png" "$stage/sce_sys/icon0.png"

# Plain identity (CATEGORY gd): the process gets its own VideoOut and 4.5 GiB of direct memory (RADV on GNM).
pkg="$(SFO_STYLE=plain NO_PIGLET_MODULES=1 "$PS4_VK_ROOT/tools/make-pkg.sh" "$stage" "${TITLE_ID:-SVWD00001}" \
    "BetterSavage" "$VERSION" SAVAGEWIND "$SW_PS4_BUILD/out" | tail -1)"
echo "$pkg"
sha256sum "$pkg"
