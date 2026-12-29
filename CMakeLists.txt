cmake_minimum_required(VERSION 3.16)
project(photomapcpp CXX)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_FLAGS_RELEASE "${CMAKE_CXX_FLAGS_RELEASE} -O3 -march=native -flto -DNDEBUG")

find_package(wxWidgets REQUIRED COMPONENTS core base gl)
include(${wxWidgets_USE_FILE})
find_package(OpenGL REQUIRED)
find_package(CURL REQUIRED)
find_package(ZLIB REQUIRED)
find_package(SQLite3 REQUIRED)
find_package(GDAL REQUIRED)
find_package(PkgConfig REQUIRED)
pkg_check_modules(EXIF REQUIRED libexif)
pkg_check_modules(HEIF libheif)

set(TVG_DIR "${CMAKE_CURRENT_SOURCE_DIR}/third_party/tvg_install")
find_library(TVG_LIB NAMES thorvg thorvg-0 thorvg-1 PATHS "${TVG_DIR}/lib" "${TVG_DIR}/lib/x86_64-linux-gnu" REQUIRED)

add_executable(PhotoMap WIN32 src/main.cpp)
target_include_directories(PhotoMap PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/src"
    "${CMAKE_CURRENT_SOURCE_DIR}/third_party"
    "${TVG_DIR}/include"
    "${TVG_DIR}/include/thorvg-0"
    "${TVG_DIR}/include/thorvg-1"
    "${CMAKE_CURRENT_SOURCE_DIR}/third_party/vtzero/include"
    "${CMAKE_CURRENT_SOURCE_DIR}/third_party/protozero/include"
    ${GDAL_INCLUDE_DIRS}
    ${EXIF_INCLUDE_DIRS}
)
if(HEIF_FOUND)
    target_include_directories(PhotoMap PRIVATE ${HEIF_INCLUDE_DIRS})
    target_link_libraries(PhotoMap PRIVATE ${HEIF_LIBRARIES})
    target_compile_definitions(PhotoMap PRIVATE HAVE_LIBHEIF)
endif()
# ВАЖНО: системный OpenGL (OpenGL::GL/EGL/GLX) должен идти ПЕРЕД статической
# libthorvg.a, чтобы libGL.so разрешал базовые символы OpenGL (glGetError и т.п.)
# раньше неинициализированных копий из внутреннего GL-загрузчика ThorVG.
target_link_libraries(PhotoMap PRIVATE
    ${wxWidgets_LIBRARIES}
    OpenGL::GL
)
if(UNIX)
    target_link_libraries(PhotoMap PRIVATE OpenGL::EGL OpenGL::GLX)
endif()
target_link_libraries(PhotoMap PRIVATE
    ${TVG_LIB}
    SQLite::SQLite3
    ${GDAL_LIBRARIES}
    ${EXIF_LIBRARIES}
    CURL::libcurl
    ZLIB::ZLIB
)
if(UNIX)
    target_link_libraries(PhotoMap PRIVATE png jpeg webp EGL gomp pthread dl)
else()
    # Windows (MSYS2 MinGW64): opengl32 — системный GL 1.1, ws2_32 — сокеты для libcurl
    target_link_libraries(PhotoMap PRIVATE webp opengl32 ws2_32)
endif()
