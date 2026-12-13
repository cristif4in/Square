#!/usr/bin/env bash
# Square Browser Engine — CI build (Linux g++ + OpenSSL, or Windows MinGW-w64
# with Schannel and vendored zlib/libwebp). Produces build/libsquare(.so|dll),
# build/square_engine(.exe) and build/square_browser(.exe).
set -e
cd "$(dirname "$0")"
OUT=build
QJS=thirdparty/quickjs
ZLIB=thirdparty/zlib
WEBP=thirdparty/libwebp
HARFBUZZ=thirdparty/harfbuzz
QVER=$(cat $QJS/VERSION)
CXX=${CXX:-g++}
CC=${CC:-gcc}
mkdir -p $OUT/webp $OUT/z

case "$(uname -s)" in
  MINGW*|MSYS*|CYGWIN*) WINDOWS=1 ;;
  *) WINDOWS=0 ;;
esac
PIC=""; [ "$WINDOWS" = "0" ] && PIC="-fPIC"

echo "[1/9] QuickJS (C)"
pids=""
for f in quickjs libregexp libunicode cutils dtoa; do
  $CC -c -O2 $PIC -I$QJS -D_GNU_SOURCE -DCONFIG_VERSION="\"$QVER\"" $QJS/$f.c -o $OUT/qjs_$f.o &
  pids="$pids $!"
done
for p in $pids; do wait $p || exit $?; done

echo "[2/9] Embedded fonts"
$CC -c -O2 $PIC thirdparty/fonts_embed.c -o $OUT/fonts_embed.o

if [ "$WINDOWS" = "1" ]; then
  echo "[3/9] zlib (vendored)"
  pids=""
  for f in adler32 crc32 inflate inffast inftrees zutil deflate trees; do
    $CC -c -O2 $PIC -I$ZLIB $ZLIB/$f.c -o $OUT/z/$f.o &
    pids="$pids $!"
  done
  for p in $pids; do wait $p || exit $?; done
else
  echo "[3/9] zlib (system)"
fi

echo "[4/9] libwebp (vendored decoder)"
WP_SRCS=""
for f in $WEBP/src/dec/*.c $WEBP/src/utils/*.c $WEBP/src/dsp/*.c; do
  b=$(basename $f .c)
  case $b in cost|cost_*|enc|enc_*|cost_mips32|cost_mips_dsp_r2|cost_neon|cost_sse2|enc_mips32|enc_mips_dsp_r2|enc_msa|enc_neon|enc_sse2|enc_sse41) continue;; esac
  WP_SRCS="$WP_SRCS $f"
done
N=0
pids=""
for f in $WP_SRCS; do
  $CC -c -O2 $PIC -I$WEBP -I$WEBP/src -Wno-unused-function -Wno-unused-variable -Wno-attributes -Wno-sign-compare $f -o $OUT/webp/$(basename $f .c).o &
  pids="$pids $!"
  N=$((N+1)); if [ $((N % 16)) -eq 0 ]; then for p in $pids; do wait $p || exit $?; done; pids=""; fi
done
for p in $pids; do wait $p || exit $?; done

echo "[5/9] LunaSVG + PlutoVG + Brotli (vendored, compiled from source)"
SVG=thirdparty/svg
PLUTO=$SVG/plutovg
BROTLI=thirdparty/brotli
pids=""
for f in plutovg-blend plutovg-canvas plutovg-font plutovg-matrix plutovg-paint plutovg-path plutovg-rasterize plutovg-surface plutovg-ft-math plutovg-ft-raster plutovg-ft-stroker; do
  $CC -c -O2 $PIC -DPLUTOVG_BUILD -DPLUTOVG_BUILD_STATIC -I$PLUTO/include -I$PLUTO/source -Wno-sign-compare -Wno-unused-function $PLUTO/source/$f.c -o $OUT/pluto_$f.o &
  pids="$pids $!"
done
for p in $pids; do wait $p || exit $?; done
pids=""
for f in lunasvg graphics svgelement svggeometryelement svgpaintelement svgparser svgproperty svglayoutstate svgrenderstate svgtextelement; do
  $CXX -c -std=c++17 -O2 $PIC -DLUNASVG_BUILD -DLUNASVG_BUILD_STATIC -DPLUTOVG_BUILD_STATIC -I$SVG/include -I$SVG/source -I$PLUTO/include -Wno-sign-compare -Wno-unused-function $SVG/source/$f.cpp -o $OUT/luna_$f.o &
  pids="$pids $!"
done
for p in $pids; do wait $p || exit $?; done
pids=""
for f in $BROTLI/c/dec/bit_reader.c $BROTLI/c/dec/decode.c $BROTLI/c/dec/dec_static_init.c $BROTLI/c/dec/huffman.c $BROTLI/c/dec/prefix.c $BROTLI/c/dec/state.c $BROTLI/c/common/constants.c $BROTLI/c/common/context.c $BROTLI/c/common/dictionary.c $BROTLI/c/common/platform.c $BROTLI/c/common/shared_dictionary.c $BROTLI/c/common/transform.c; do
  $CC -c -O2 $PIC -I$BROTLI/c/include -I$BROTLI/c -Wno-sign-compare -Wno-unused-function $f -o $OUT/brotli_$(basename $f .c).o &
  pids="$pids $!"
done
for p in $pids; do wait $p || exit $?; done

echo "[6/9] HarfBuzz (vendored shaping core)"
$CXX -c -std=c++17 -O2 $PIC -I$HARFBUZZ/src -Wno-unused-function -Wno-unused-variable -Wno-sign-compare $HARFBUZZ/src/harfbuzz.cc -o $OUT/harfbuzz.o

echo "[7/9] CUI library (core + software renderer)"
CUI=thirdparty/CUI
CUIFLAGS="-std=c99 -O2 $PIC -Wall -Wno-unused-variable -Wno-unused-function -Wno-missing-field-initializers -Iinclude -Isrc -Ithirdparty -I$CUI/include"

# Explicit CUI source file list (find/glob not available in all CI shells)
CUI_CORE_FILES="
  $CUI/src/cui_actions.c
  $CUI/src/cui_ai.c
  $CUI/src/cui_bidi.c
  $CUI/src/cui_canvas.c
  $CUI/src/cui_charts.c
  $CUI/src/cui_chrome.c
  $CUI/src/cui_code.c
  $CUI/src/cui_controls.c
  $CUI/src/cui_core.c
  $CUI/src/cui_creative.c
  $CUI/src/cui_curves.c
  $CUI/src/cui_data.c
  $CUI/src/cui_devpanels.c
  $CUI/src/cui_devtools.c
  $CUI/src/cui_devviews.c
  $CUI/src/cui_dials.c
  $CUI/src/cui_diff.c
  $CUI/src/cui_disclosure.c
  $CUI/src/cui_dock.c
  $CUI/src/cui_draw.c
  $CUI/src/cui_editor.c
  $CUI/src/cui_emoji.c
  $CUI/src/cui_extras.c
  $CUI/src/cui_files.c
  $CUI/src/cui_flame.c
  $CUI/src/cui_graph.c
  $CUI/src/cui_grid.c
  $CUI/src/cui_hex.c
  $CUI/src/cui_image.c
  $CUI/src/cui_instrument.c
  $CUI/src/cui_layout.c
  $CUI/src/cui_loading.c
  $CUI/src/cui_markdown.c
  $CUI/src/cui_media.c
  $CUI/src/cui_month.c
  $CUI/src/cui_motion.c
  $CUI/src/cui_nodes.c
  $CUI/src/cui_overlay.c
  $CUI/src/cui_photo.c
  $CUI/src/cui_pickers.c
  $CUI/src/cui_planning.c
  $CUI/src/cui_regex.c
  $CUI/src/cui_shape.c
  $CUI/src/cui_social.c
  $CUI/src/cui_strings.c
  $CUI/src/cui_terminal.c
  $CUI/src/cui_text.c
  $CUI/src/cui_textedit.c
  $CUI/src/cui_theme.c
  $CUI/src/cui_timeline.c
  $CUI/src/cui_tools.c
  $CUI/src/cui_tour.c
  $CUI/src/cui_treetable.c
  $CUI/src/cui_viz.c
  $CUI/src/cui_voice.c
  $CUI/src/cui_widgets.c
"
pids=""
for f in $CUI_CORE_FILES; do
  [ -z "$f" ] && continue
  b=$(basename "$f" .c)
  $CC -c $CUIFLAGS "$f" -o "$OUT/cui_$b.o" &
  pids="$pids $!"
done
for p in $pids; do wait $p || exit $?; done
$CC -c $CUIFLAGS $CUI/src/cui_font_data.c -o $OUT/cui_cui_font_data.o
$CC -c $CUIFLAGS $CUI/src/cui_inflate.c -o $OUT/cui_cui_inflate.o
$CC -c $CUIFLAGS $CUI/src/render/cui_render_sw.c -o $OUT/cui_cui_render_sw.o

echo "[8/9] Engine modules (C++)"
CXXFLAGS="-std=c++17 -O2 -fPIC -Wall -Wno-unused-variable -Wno-unused-function -Wno-unused-but-set-variable -DSQUARE_BUILD_DLL -Iinclude -Isrc -Ithirdparty -I$WEBP/src -I$BROTLI/c/include -I$CUI/include"
if [ "$WINDOWS" = "1" ]; then
  # engine includes <zlib.h> → use the vendored zlib headers
  CXXFLAGS="$CXXFLAGS -I$ZLIB"
fi
pids=""
for f in square_content square_css square_style square_layout_common square_layout_inline square_layout_block square_layout_flex square_layout_grid square_layout_table square_layout_paint square_css_selectors square_css_values square_font square_image square_svg square_gfx square_net square_platform square_platform_dom square_platform_js square_platform_api; do
  $CXX -c $CXXFLAGS src/$f.cpp -o $OUT/$f.o &
  pids="$pids $!"
done
for p in $pids; do wait $p || exit $?; done

echo "[9/9] Link"
if [ "$WINDOWS" = "1" ]; then
  $CXX -shared -o $OUT/square.dll \
    $OUT/qjs_*.o $OUT/fonts_embed.o $OUT/z/*.o $OUT/webp/*.o $OUT/pluto_*.o $OUT/luna_*.o $OUT/brotli_*.o $OUT/harfbuzz.o $OUT/cui_*.o \
    $OUT/square_css.o $OUT/square_style.o $OUT/square_content.o $OUT/square_layout_common.o $OUT/square_layout_inline.o $OUT/square_layout_block.o $OUT/square_layout_flex.o $OUT/square_layout_grid.o $OUT/square_layout_table.o $OUT/square_layout_paint.o $OUT/square_css_selectors.o $OUT/square_css_values.o $OUT/square_font.o $OUT/square_image.o $OUT/square_svg.o $OUT/square_gfx.o \
    $OUT/square_net.o $OUT/square_platform.o $OUT/square_platform_dom.o $OUT/square_platform_js.o $OUT/square_platform_api.o \
    -static -Wl,--out-implib,$OUT/libsquare.a \
    -lpthread -lm -lws2_32 -lsecur32 -lcrypt32 -ladvapi32
  if [ -f test/engine_main.cpp ]; then
    $CXX -std=c++17 -O2 -Iinclude test/engine_main.cpp -o $OUT/square_engine.exe \
      -L$OUT -lsquare -static -lpthread
  fi
  $CXX -std=c++17 -O2 -Iinclude -I$CUI/include app/browser_main.cpp app/browser_win32.cpp app/cui_browser_ui.cpp \
    -o $OUT/square_browser.exe -L$OUT -lsquare -static -lgdi32 -luser32 -lshell32 -lpthread $OUT/cui_*.o
  echo "Done: $OUT/square.dll $OUT/square_browser.exe"
else
  $CXX -shared -o $OUT/libsquare.so \
    $OUT/qjs_*.o $OUT/fonts_embed.o $OUT/webp/*.o $OUT/pluto_*.o $OUT/luna_*.o $OUT/brotli_*.o $OUT/harfbuzz.o $OUT/cui_*.o \
    $OUT/square_css.o $OUT/square_style.o $OUT/square_content.o $OUT/square_layout_common.o $OUT/square_layout_inline.o $OUT/square_layout_block.o $OUT/square_layout_flex.o $OUT/square_layout_grid.o $OUT/square_layout_table.o $OUT/square_layout_paint.o $OUT/square_css_selectors.o $OUT/square_css_values.o $OUT/square_font.o $OUT/square_image.o $OUT/square_svg.o $OUT/square_gfx.o \
    $OUT/square_net.o $OUT/square_platform.o $OUT/square_platform_dom.o $OUT/square_platform_js.o $OUT/square_platform_api.o \
    -lz -lssl -lcrypto -lpthread -ldl -lm
  if [ -f test/engine_main.cpp ]; then
    $CXX -std=c++17 -O2 -Iinclude test/engine_main.cpp -o $OUT/square_engine \
      -L$OUT -lsquare -Wl,-rpath,'$ORIGIN' -lpthread
  fi
  $CXX -std=c++17 -O2 -Iinclude -I$CUI/include app/browser_main.cpp app/browser_x11.cpp app/cui_browser_ui.cpp \
    -o $OUT/square_browser -L$OUT -lsquare -Wl,-rpath,'$ORIGIN' -lpthread -lX11 $OUT/cui_*.o -lm
  echo "Done: $OUT/libsquare.so $OUT/square_browser"
fi
