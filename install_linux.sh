#!/usr/bin/env bash
set -euo pipefail
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"

sudo apt update
sudo apt install -y libwxgtk3.2-dev libcurl4-openssl-dev zlib1g-dev libpng-dev libjpeg-dev libwebp-dev libsqlite3-dev libexif-dev libgdal-dev pkg-config cmake g++ meson ninja-build gdal-bin tippecanoe

cd "$ROOT/third_party/thorvg"
rm -rf build
meson setup build --default-library=static -Dengines=cpu,gl -Dloaders=ttf,webp,png,jpg -Dsavers= -Dtests=false --prefix="$ROOT/third_party/tvg_install"
ninja -C build install

cd "$ROOT"
cmake -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j"$(nproc)"
cp -f build/PhotoMap "$ROOT/PhotoMap"
chmod +x "$ROOT/PhotoMap" "$ROOT/tools/pmtiles" 2>/dev/null || true

cat <<DESKTOP > "$ROOT/PhotoMap.desktop"
[Desktop Entry]
Type=Application
Name=Домашняя фотокарта (C++)
Comment=Офлайн фотокарта на C++, wxWidgets и ThorVG
Exec=$ROOT/PhotoMap
Icon=applications-graphics
Terminal=false
Categories=Graphics;Photography;
DESKTOP
chmod +x "$ROOT/PhotoMap.desktop"
mkdir -p "$HOME/.local/share/applications"
cp "$ROOT/PhotoMap.desktop" "$HOME/.local/share/applications/PhotoMap.desktop"
update-desktop-database "$HOME/.local/share/applications" 2>/dev/null || true
echo "Готово! Запускайте двойным кликом по PhotoMap или из меню приложений."
