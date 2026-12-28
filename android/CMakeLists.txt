cmake_minimum_required(VERSION 3.22.1)
project(square_android LANGUAGES C CXX)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)

set(CUI_PLATFORM android CACHE STRING "" FORCE)
set(CUI_WITH_APP ON CACHE BOOL "" FORCE)
set(CUI_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
set(CUI_BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(CUI_BUILD_SHARED OFF CACHE BOOL "" FORCE)
add_subdirectory(${CMAKE_CURRENT_LIST_DIR}/../thirdparty/CUI ${CMAKE_CURRENT_BINARY_DIR}/cui)

set(CUI_ANDROID_GLUE "${ANDROID_NDK}/sources/android/native_app_glue")
add_library(square_android_glue STATIC ${CUI_ANDROID_GLUE}/android_native_app_glue.c)
target_include_directories(square_android_glue PUBLIC ${CUI_ANDROID_GLUE})
target_link_libraries(square_android_glue PUBLIC android log)

set(QJS ${CMAKE_CURRENT_LIST_DIR}/../thirdparty/quickjs)
file(READ ${QJS}/VERSION QJS_VERSION)
string(STRIP "${QJS_VERSION}" QJS_VERSION)
add_library(square_quickjs STATIC
    ${QJS}/quickjs.c ${QJS}/libregexp.c ${QJS}/libunicode.c ${QJS}/cutils.c ${QJS}/dtoa.c)
target_include_directories(square_quickjs PUBLIC ${QJS})
target_compile_definitions(square_quickjs PRIVATE _GNU_SOURCE CONFIG_VERSION="${QJS_VERSION}")

set(ZLIB ${CMAKE_CURRENT_LIST_DIR}/../thirdparty/zlib)
add_library(square_z STATIC
    ${ZLIB}/adler32.c ${ZLIB}/crc32.c ${ZLIB}/inflate.c ${ZLIB}/inffast.c
    ${ZLIB}/inftrees.c ${ZLIB}/zutil.c ${ZLIB}/deflate.c ${ZLIB}/trees.c)
target_include_directories(square_z PUBLIC ${ZLIB})

set(WEBP ${CMAKE_CURRENT_LIST_DIR}/../thirdparty/libwebp)
file(GLOB WEBP_SOURCES CONFIGURE_DEPENDS
    ${WEBP}/src/dec/*.c ${WEBP}/src/utils/*.c ${WEBP}/src/dsp/*.c)
list(FILTER WEBP_SOURCES EXCLUDE REGEX "/(cost|cost_[^/]*|enc|enc_[^/]*)\\.c$")
add_library(square_webp STATIC ${WEBP_SOURCES})
target_include_directories(square_webp PUBLIC ${WEBP} ${WEBP}/src)

set(SVG ${CMAKE_CURRENT_LIST_DIR}/../thirdparty/svg)
set(PLUTO ${SVG}/plutovg)
set(BROTLI ${CMAKE_CURRENT_LIST_DIR}/../thirdparty/brotli)
set(PLUTO_NAMES plutovg-blend plutovg-canvas plutovg-font plutovg-matrix plutovg-paint
    plutovg-path plutovg-rasterize plutovg-surface plutovg-ft-math plutovg-ft-raster plutovg-ft-stroker)
set(PLUTO_SOURCES)
foreach(name IN LISTS PLUTO_NAMES)
    list(APPEND PLUTO_SOURCES ${PLUTO}/source/${name}.c)
endforeach()
add_library(square_pluto STATIC ${PLUTO_SOURCES})
target_include_directories(square_pluto PUBLIC ${PLUTO}/include PRIVATE ${PLUTO}/source)
target_compile_definitions(square_pluto PRIVATE PLUTOVG_BUILD PLUTOVG_BUILD_STATIC)

set(SVG_NAMES lunasvg graphics svgelement svggeometryelement svgpaintelement svgparser
    svgproperty svglayoutstate svgrenderstate svgtextelement)
set(SVG_SOURCES)
foreach(name IN LISTS SVG_NAMES)
    list(APPEND SVG_SOURCES ${SVG}/source/${name}.cpp)
endforeach()
add_library(square_svg_vendor STATIC ${SVG_SOURCES})
target_include_directories(square_svg_vendor PUBLIC ${SVG}/include PRIVATE ${SVG}/source ${PLUTO}/include)
target_compile_definitions(square_svg_vendor PRIVATE LUNASVG_BUILD LUNASVG_BUILD_STATIC PLUTOVG_BUILD_STATIC)
target_link_libraries(square_svg_vendor PUBLIC square_pluto)

set(BROTLI_NAMES
    c/dec/bit_reader c/dec/decode c/dec/dec_static_init c/dec/huffman c/dec/prefix c/dec/state
    c/common/constants c/common/context c/common/dictionary c/common/platform
    c/common/shared_dictionary c/common/transform)
set(BROTLI_SOURCES)
foreach(name IN LISTS BROTLI_NAMES)
    list(APPEND BROTLI_SOURCES ${BROTLI}/${name}.c)
endforeach()
add_library(square_brotli STATIC ${BROTLI_SOURCES})
target_include_directories(square_brotli PUBLIC ${BROTLI}/c/include ${BROTLI}/c)

add_library(square_harfbuzz STATIC ${CMAKE_CURRENT_LIST_DIR}/../thirdparty/harfbuzz/src/harfbuzz.cc)
target_include_directories(square_harfbuzz PUBLIC ${CMAKE_CURRENT_LIST_DIR}/../thirdparty/harfbuzz/src)

set(OPENSSL_ROOT "${CMAKE_CURRENT_LIST_DIR}/openssl/${ANDROID_ABI}" CACHE PATH "Android OpenSSL prefix")
if(NOT EXISTS "${OPENSSL_ROOT}/lib/libssl.a" OR NOT EXISTS "${OPENSSL_ROOT}/lib/libcrypto.a")
    message(FATAL_ERROR "Android OpenSSL archives missing under ${OPENSSL_ROOT}; run android/build-openssl.sh")
endif()
add_library(square_ssl STATIC IMPORTED)
set_target_properties(square_ssl PROPERTIES IMPORTED_LOCATION "${OPENSSL_ROOT}/lib/libssl.a")
add_library(square_crypto STATIC IMPORTED)
set_target_properties(square_crypto PROPERTIES IMPORTED_LOCATION "${OPENSSL_ROOT}/lib/libcrypto.a")

set(ENGINE_NAMES square_content square_css square_style square_layout_common square_layout_inline
    square_layout_block square_layout_flex square_layout_grid square_layout_table square_layout_paint
    square_css_selectors square_css_values square_font square_image square_svg square_gfx square_net
    square_platform square_platform_dom square_platform_js square_platform_js_events
    square_platform_api viewport zoom_viewport EventStateManager)
set(ENGINE_SOURCES)
foreach(name IN LISTS ENGINE_NAMES)
    list(APPEND ENGINE_SOURCES ${CMAKE_CURRENT_LIST_DIR}/../src/${name}.cpp)
endforeach()
add_library(square_engine STATIC ${ENGINE_SOURCES} ${CMAKE_CURRENT_LIST_DIR}/../thirdparty/fonts_embed.c)
target_include_directories(square_engine PUBLIC
    ${CMAKE_CURRENT_LIST_DIR}/../include ${CMAKE_CURRENT_LIST_DIR}/../src
    ${CMAKE_CURRENT_LIST_DIR}/../thirdparty ${WEBP}/src ${BROTLI}/c/include
    ${OPENSSL_ROOT}/include)
target_link_libraries(square_engine PUBLIC square_quickjs square_z square_webp square_svg_vendor
    square_brotli square_harfbuzz square_ssl square_crypto log android EGL GLESv3 m dl)

add_library(square_android SHARED
    ${CMAKE_CURRENT_LIST_DIR}/../app/browser_android.cpp
    ${CMAKE_CURRENT_LIST_DIR}/../app/cui_browser_ui.cpp
    ${CMAKE_CURRENT_LIST_DIR}/../app/square_android_jni.cpp)
target_include_directories(square_android PRIVATE
    ${CMAKE_CURRENT_LIST_DIR}/../include ${CMAKE_CURRENT_LIST_DIR}/../app ${CMAKE_CURRENT_LIST_DIR}/../thirdparty/CUI/include)
target_link_libraries(square_android PRIVATE square_engine cui
    -Wl,--whole-archive square_android_glue -Wl,--no-whole-archive)
target_link_options(square_android PRIVATE "-Wl,-z,max-page-size=16384" "-Wl,-z,common-page-size=16384")
