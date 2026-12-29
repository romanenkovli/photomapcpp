#!/usr/bin/env bash
set -euo pipefail
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"

sudo apt update
sudo apt install -y \
  libwxgtk3.2-dev libcurl4-openssl-dev zlib1g-dev libpng-dev libjpeg-dev \
  libwebp-dev libsqlite3-dev libexif-dev libgdal-dev pkg-config \
  cmake g++ meson ninja-build gdal-bin tippecanoe curl

mkdir -p "$ROOT/data/maps/regions" "$ROOT/data/maps/contours" "$ROOT/data/previews" "$ROOT/data/dem_cache" "$ROOT/tools"

if [ ! -x "$ROOT/tools/pmtiles" ]; then
  ARCH="$(uname -m)"
  [ "$ARCH" = "aarch64" ] && PARCH="arm64" || PARCH="x86_64"
  PM_URL="https://github.com{PARCH}.tar.gz"
  curl -fsSL "$PM_URL" | tar -xz -C "$ROOT/tools" pmtiles
  chmod +x "$ROOT/tools/pmtiles"
fi

cd "$ROOT/third_party/thorvg"
rm -rf build
meson setup build --default-library=static -Dengines=cpu,gl -Dsimd=true -Dloaders=ttf,webp,png,jpg -Dsavers= -Dtests=false --prefix="$ROOT/third_party/tvg_install"
ninja -C build install

cd "$ROOT"
cmake -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j"$(nproc)"
cp -f build/PhotoMap "$ROOT/PhotoMap"
chmod +x "$ROOT/PhotoMap"

cat <<DESKTOP > "$ROOT/PhotoMap.desktop"
[Desktop Entry]
Type=Application
Name=Домашняя фотокарта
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

for D in "$HOME/Desktop" "$HOME/Рабочий стол"; do
  if [ -d "$D" ]; then
    cp "$ROOT/PhotoMap.desktop" "$D/PhotoMap.desktop"
    chmod +x "$D/PhotoMap.desktop"
    gio set "$D/PhotoMap.desktop" metadata::trusted true 2>/dev/null || true
  fi
done

echo "Установка завершена! Запускайте двойным кликом по PhotoMap в папке или из меню приложений."
