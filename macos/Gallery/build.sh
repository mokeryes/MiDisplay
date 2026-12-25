#!/bin/zsh
# UiUi and IPR are fetched by commit. All generated objects stay outside the source tree.
set -euo pipefail
cd "${0:A:h}"
export PATH="/opt/homebrew/bin:/usr/local/bin:$PATH"
archs=${ARCHS:-arm64 x86_64}
cache="${MIDISPLAY_UIUI_CACHE:-$HOME/Library/Caches/MiDisplay/UiUi}"
src="$cache/source"
# Allow read-only reuse of the Gallery preview's verified checkouts.
prior="$HOME/Library/Caches/MiDisplay-Preview/UiUi/source"
if [[ ! -e "$src" && -z "${MIDISPLAY_UIUI_CACHE:-}" && -d "$prior/External/IPR/.git" ]]; then
    src="$prior"
fi
out="$PWD/../../build/gallery-${archs// /-}"
for tool in git cmake ninja python3; do
    if ! command -v "$tool" >/dev/null; then
        echo "缺少 $tool，无法构建 UiUi 控件。" >&2
        exit 1
    fi
done
mkdir -p "$cache"
fetch_source() (
    local name="$1" rev="$2" dest="$3" tmp
    if [[ ! -e "$dest" ]]; then
        mkdir -p "${dest:h}"
        tmp="$(mktemp -d "$cache/fetch.XXXXXXXX")"
        trap 'rm -rf -- "$tmp"' EXIT
        git init -q "$tmp"
        git -C "$tmp" fetch --depth=1 "https://github.com/ktiays/$name.git" "$rev"
        git -C "$tmp" checkout --quiet --detach FETCH_HEAD
        mv "$tmp" "$dest"
    fi
    if [[ "$(git -C "$dest" rev-parse HEAD)" != "$rev" ]] ||
       [[ -n "$(git -C "$dest" status --porcelain --untracked-files=all)" ]]; then
        echo "UiUi 缓存版本与锁定版本不匹配或已有修改，已保留 $dest。请移走此目录后重试。" >&2
        exit 1
    fi
)
fetch_source UiUi cc7b613f82dde62bb85c1a22a30fcf6f7c1825db "$src"
fetch_source IPR 76ece46c9291313af4d88670a339e20ab226c6bd "$src/External/IPR"
cmake -S . -B "$out" -G Ninja -DUIUI="$src" \
    "-DCMAKE_OSX_ARCHITECTURES=${archs// /;}" \
    -DCMAKE_OSX_DEPLOYMENT_TARGET=14.0 -DCMAKE_BUILD_TYPE=Release >&2
cmake --build "$out" --target MiDisplayGallery -j "${MIDISPLAY_JOBS:-6}" >&2
lib="$out/libMiDisplayGallery.dylib"
for arch in ${=archs}; do lipo -verify_arch "$arch" "$lib"; done
print -r -- "$lib"
