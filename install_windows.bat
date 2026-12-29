@echo off
setlocal
set "ROOT=%~dp0"
if "%ROOT:~-1%"=="\" set "ROOT=%ROOT:~0,-1%"

where pacman >nul 2>nul
if errorlevel 1 (
    echo Запустите этот скрипт из терминала MSYS2 UCRT64!
    pause
    exit /b 1
)

pacman -S --needed --noconfirm ^
  mingw-w64-ucrt-x86_64-toolchain ^
  mingw-w64-ucrt-x86_64-cmake ^
  mingw-w64-ucrt-x86_64-ninja ^
  mingw-w64-ucrt-x86_64-meson ^
  mingw-w64-ucrt-x86_64-pkgconf ^
  mingw-w64-ucrt-x86_64-wxwidgets3.2-msw ^
  mingw-w64-ucrt-x86_64-curl ^
  mingw-w64-ucrt-x86_64-zlib ^
  mingw-w64-ucrt-x86_64-libwebp ^
  mingw-w64-ucrt-x86_64-sqlite3 ^
  mingw-w64-ucrt-x86_64-libexif ^
  mingw-w64-ucrt-x86_64-gdal ^
  mingw-w64-ucrt-x86_64-libheif

cd /d "%ROOT%\third_party\thorvg"
if exist build rmdir /s /q build
meson setup build --default-library=static -Dengines=cpu -Dloaders=ttf,webp,png,jpg -Dsavers= -Dtests=false --prefix="%ROOT%\third_party\tvg_install"
ninja -C build install

cd /d "%ROOT%"
cmake -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build
copy /Y build\PhotoMap.exe PhotoMap.exe

echo Готово! Запускайте двойным кликом по PhotoMap.exe
pause
