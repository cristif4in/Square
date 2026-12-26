@rem Square Browser Engine - Windows build (MSVC or MinGW-w64)
@rem MinGW-w64 (recommended): build.bat mingw
@rem MSVC (run from a Developer Command Prompt): build.bat msvc
@rem Output: Build\square.dll, Build\square_engine.exe, Build\square_tab_process.exe, Build\square.exe
@echo off
setlocal enabledelayedexpansion
cd /d "%~dp0"
set OUT=Build
if not exist "%OUT%" mkdir "%OUT%"
set QJS=thirdparty\quickjs
set ZLIB=thirdparty\zlib
set WEBP=thirdparty\libwebp
set SVG=thirdparty\svg
set PLUTO=%SVG%\plutovg
set BROTLI=thirdparty\brotli
set BRAPI=%BROTLI%\c\include
set HARFBUZZ=thirdparty\harfbuzz
set CUI=thirdparty\CUI
for /f "usebackq delims=" %%v in ("thirdparty\quickjs\VERSION") do set QVER=%%v

if "%1"=="msvc" goto msvc

:minGW
echo [1/6] QuickJS + fonts + zlib (C)
for %%f in (quickjs libregexp libunicode cutils dtoa) do (
  gcc -c -O2 -g -I%QJS% -D_GNU_SOURCE -DCONFIG_VERSION=\"!QVER!\" %QJS%\%%f.c -o %OUT%\qjs_%%f.o
)
gcc -c -O2 thirdparty\fonts_embed.c -o %OUT%\fonts_embed.o
for %%f in (adler32 crc32 inflate inffast inftrees zutil deflate trees) do (
  gcc -c -O2 -I%ZLIB% %ZLIB%\%%f.c -o %OUT%\z_%%f.o
)
echo [2/6] libwebp (vendored decoder)
for %%f in (%WEBP%\src\dec\*.c %WEBP%\src\utils\*.c %WEBP%\src\dsp\*.c) do (
  echo %%~nf| findstr /r "^cost ^enc" >nul
  if errorlevel 1 gcc -c -O2 -I%WEBP% -I%WEBP%\src -Wno-unused-function -Wno-unused-variable -Wno-attributes -Wno-sign-compare %%f -o %OUT%\webp_%%~nf.o
)
echo [3/6] CUI library (core + software renderer)
set CUIFLAGS=-std=c99 -O2 -fPIC -Wall -Wno-unused-variable -Wno-unused-function -Wno-missing-field-initializers -Wno-format -Wno-aggressive-loop-optimizations -Iinclude -Isrc -Ithirdparty -I%CUI%\include
for %%f in (%CUI%\src\cui_*.c) do (
  set b=%%~nf
  gcc -c %CUIFLAGS% %%f -o !OUT!\cui_!b!.o
)
for %%f in (%CUI%\src\render\cui_render_sw.c) do (
  set b=%%~nf
  gcc -c %CUIFLAGS% %%f -o !OUT!\cui_!b!.o
)
echo [4/6] LunaSVG + PlutoVG + Brotli + HarfBuzz
for %%f in (plutovg-blend plutovg-canvas plutovg-font plutovg-matrix plutovg-paint plutovg-path plutovg-rasterize plutovg-surface plutovg-ft-math plutovg-ft-raster plutovg-ft-stroker) do (
  gcc -c -O2 -DPLUTOVG_BUILD -DPLUTOVG_BUILD_STATIC -I%PLUTO%\include -I%PLUTO%\source -Wno-sign-compare -Wno-unused-function %PLUTO%\source\%%f.c -o %OUT%\pluto_%%f.o
)
for %%f in (lunasvg graphics svgelement svggeometryelement svgpaintelement svgparser svgproperty svglayoutstate svgrenderstate svgtextelement) do (
  g++ -c -std=c++17 -O2 -DLUNASVG_BUILD -DLUNASVG_BUILD_STATIC -DPLUTOVG_BUILD_STATIC -I%SVG%\include -I%SVG%\source -I%PLUTO%\include -Wno-sign-compare -Wno-unused-function %SVG%\source\%%f.cpp -o %OUT%\luna_%%f.o
)
for %%f in (%BROTLI%\c\dec\bit_reader.c %BROTLI%\c\dec\decode.c %BROTLI%\c\dec\dec_static_init.c %BROTLI%\c\dec\huffman.c %BROTLI%\c\dec\prefix.c %BROTLI%\c\dec\state.c %BROTLI%\c\common\constants.c %BROTLI%\c\common\context.c %BROTLI%\c\common\dictionary.c %BROTLI%\c\common\platform.c %BROTLI%\c\common\shared_dictionary.c %BROTLI%\c\common\transform.c) do (
  gcc -c -O2 -I%BRAPI% -I%BROTLI%\c -Wno-sign-compare -Wno-unused-function %%f -o %OUT%\brotli_%%~nf.o
)
g++ -c -std=c++17 -O2 -w -I%HARFBUZZ%\src %HARFBUZZ%\src\harfbuzz.cc -o %OUT%\harfbuzz.o
echo [5/6] Engine modules (C++)
set CXXFLAGS=-std=c++17 -O2 -Wall -DSQUARE_BUILD_DLL -Iinclude -Isrc -Ithirdparty -I%WEBP%\src -I%ZLIB% -I%BRAPI% -I%CUI%\include
for %%f in (square_content square_css square_style square_layout_common square_layout_inline square_layout_block square_layout_flex square_layout_grid square_layout_table square_layout_paint square_css_selectors square_css_values square_font square_image square_svg square_gfx square_net square_platform square_platform_dom square_platform_js square_platform_js_events square_platform_api viewport zoom_viewport EventStateManager renderer_gl renderer_dx11) do (
  g++ -c %CXXFLAGS% src\%%f.cpp -o %OUT%\%%f.o
)
g++ -c %CXXFLAGS% app\cui_browser_ui.cpp -o %OUT%\cui_browser_ui.o
echo [6/6] square.dll + executables
g++ -shared -o %OUT%\square.dll %OUT%\qjs_*.o %OUT%\fonts_embed.o %OUT%\z_*.o %OUT%\webp_*.o %OUT%\pluto_*.o %OUT%\luna_*.o %OUT%\brotli_*.o %OUT%\harfbuzz.o %OUT%\square_content.o %OUT%\square_css.o %OUT%\square_style.o %OUT%\square_layout_common.o %OUT%\square_layout_inline.o %OUT%\square_layout_block.o %OUT%\square_layout_flex.o %OUT%\square_layout_grid.o %OUT%\square_layout_table.o %OUT%\square_layout_paint.o %OUT%\square_css_selectors.o %OUT%\square_css_values.o %OUT%\square_font.o %OUT%\square_image.o %OUT%\square_svg.o %OUT%\square_gfx.o %OUT%\square_net.o %OUT%\square_platform.o %OUT%\square_platform_api.o %OUT%\EventStateManager.o %OUT%\square_platform_dom.o %OUT%\square_platform_js.o %OUT%\square_platform_js_events.o %OUT%\viewport.o %OUT%\zoom_viewport.o %OUT%\renderer_gl.o %OUT%\renderer_dx11.o ^
  -static -Wl,--output-def,%OUT%\square.def ^
  -Wl,--out-implib,%OUT%\libsquare.a -Linclude -lpthread -lm -lws2_32 -lsecur32 -lcrypt32 -ladvapi32 -lgdi32 -lopengl32 -ld3d11 -ldxgi
g++ -std=c++17 -O2 -Iinclude tools\headless_main.cpp -o %OUT%\square_engine.exe -L%OUT% -lsquare -static -lpthread
g++ -std=c++17 -O2 -Iinclude app\tab_main.cpp -o %OUT%\square_tab_process.exe -L%OUT% -lsquare -static -lpthread
g++ -std=c++17 -O2 -Iinclude -I%CUI%\include app\browser_main.cpp app\browser_win32.cpp app\remote_instance.cpp %OUT%\cui_*.o -o %OUT%\square.exe -static -lgdi32 -luser32 -lshell32 -ladvapi32 -lpthread -lm
g++ -std=c++17 -O2 -static tools\benchmarkTool.cpp -o %OUT%\benchmarkTool.exe
echo Done: %OUT%\square.dll %OUT%\square_engine.exe %OUT%\square_tab_process.exe %OUT%\square.exe
goto :eof

:msvc
echo [1/6] QuickJS + fonts (C)
for %%f in (quickjs libregexp libunicode cutils dtoa) do (
  cl /c /O2 /I%QJS% /D_GNU_SOURCE /DCONFIG_VERSION=\"!QVER!\" /Fo%OUT%\qjs_%%f.obj %QJS%\%%f.c
)
cl /c /O2 /Fo%OUT%\fonts_embed.obj thirdparty\fonts_embed.c
echo [2/6] libwebp (vendored decoder)
for %%f in (%WEBP%\src\dec\*.c %WEBP%\src\utils\*.c %WEBP%\src\dsp\*.c) do (
  cl /c /O2 /I%WEBP% /I%WEBP%\src /Fo%OUT%\webp_%%~nf.obj %%f
)
echo [3/6] CUI library (core + software renderer)
set CUIFLAGS=/O2 /W3 /wd4100 /wd4201 /wd4204 /wd4221 /wd4244 /wd4267 /wd4305 /wd4996 /utf-8 /D_CRT_SECURE_NO_WARNINGS /Iinclude /Isrc /Ithirdparty /I%CUI%\include
for %%f in (%CUI%\src\cui_*.c) do (
  set b=%%~nf
  cl /c %CUIFLAGS% %%f /Fo!OUT!\cui_!b!.obj
)
for %%f in (%CUI%\src\render\cui_render_sw.c) do (
  set b=%%~nf
  cl /c %CUIFLAGS% %%f /Fo!OUT!\cui_!b!.obj
)
echo [4/6] LunaSVG + PlutoVG + Brotli + HarfBuzz
for %%f in (plutovg-blend plutovg-canvas plutovg-font plutovg-matrix plutovg-paint plutovg-path plutovg-rasterize plutovg-surface plutovg-ft-math plutovg-ft-raster plutovg-ft-stroker) do (
  cl /c /O2 /w /DPLUTOVG_BUILD /DPLUTOVG_BUILD_STATIC /I%PLUTO%\include /I%PLUTO%\source /Fo%OUT%\pluto_%%f.obj %PLUTO%\source\%%f.c
)
for %%f in (lunasvg graphics svgelement svggeometryelement svgpaintelement svgparser svgproperty svglayoutstate svgrenderstate svgtextelement) do (
  cl /c /std:c++17 /O2 /w /DLUNASVG_BUILD /DLUNASVG_BUILD_STATIC /DPLUTOVG_BUILD_STATIC /I%SVG%\include /I%SVG%\source /I%PLUTO%\include /Fo%OUT%\luna_%%f.obj %SVG%\source\%%f.cpp
)
for %%f in (%BROTLI%\c\dec\bit_reader.c %BROTLI%\c\dec\decode.c %BROTLI%\c\dec\dec_static_init.c %BROTLI%\c\dec\huffman.c %BROTLI%\c\dec\prefix.c %BROTLI%\c\dec\state.c %BROTLI%\c\common\constants.c %BROTLI%\c\common\context.c %BROTLI%\c\common\dictionary.c %BROTLI%\c\common\platform.c %BROTLI%\c\common\shared_dictionary.c %BROTLI%\c\common\transform.c) do (
  cl /c /O2 /w /I%BRAPI% /I%BROTLI%\c /Fo%OUT%\brotli_%%~nf.obj %%f
)
cl /c /std:c++17 /O2 /w /utf-8 /I%HARFBUZZ%\src /Fo%OUT%\harfbuzz.obj %HARFBUZZ%\src\harfbuzz.cc
echo [5/6] Engine modules (C++)
set CXXFLAGS=/std:c++17 /O2 /W3 /DSQUARE_BUILD_DLL /Iinclude /Isrc /Ithirdparty /I%WEBP%\src /I%BRAPI% -I%CUI%\include
for %%f in (square_content square_css square_style square_layout_common square_layout_inline square_layout_block square_layout_flex square_layout_grid square_layout_table square_layout_paint square_css_selectors square_css_values square_font square_image square_svg square_gfx square_net square_platform square_platform_dom square_platform_js square_platform_js_events square_platform_api viewport zoom_viewport EventStateManager renderer_gl renderer_dx11) do (
  cl /c %CXXFLAGS% src\%%f.cpp /Fo%OUT%\%%f.obj
)
cl /c %CXXFLAGS% app\cui_browser_ui.cpp /Fo%OUT%\cui_browser_ui.obj
echo [6/6] square.dll + executables
link /DLL /OUT:%OUT%\square.dll /IMPLIB:%OUT%\square.lib %OUT%\qjs_*.obj %OUT%\fonts_embed.obj %OUT%\webp_*.obj %OUT%\pluto_*.obj %OUT%\luna_*.obj %OUT%\brotli_*.obj %OUT%\harfbuzz.obj %OUT%\square_*.obj %OUT%\viewport.obj %OUT%\zoom_viewport.obj %OUT%\renderer_gl.obj %OUT%\renderer_dx11.obj ws2_32.lib secur32.lib crypt32.lib advapi32.lib opengl32.lib d3d11.lib dxgi.lib
cl /std:c++17 /O2 /Iinclude test\engine_main.cpp /Fe%OUT%\square_engine.exe /link /LIBPATH:%OUT% square.lib
cl /std:c++17 /O2 /Iinclude app\tab_main.cpp /Fe%OUT%\square_tab_process.exe /link /LIBPATH:%OUT% square.lib
cl /std:c++17 /O2 /Iinclude -I%CUI%\include app\browser_main.cpp app\browser_win32.cpp app\remote_instance.cpp %OUT%\cui_*.obj /Fe%OUT%\square.exe /link user32.lib gdi32.lib shell32.lib advapi32.lib
cl /std:c++17 /O2 /EHsc tools\benchmarkTool.cpp /Fe%OUT%\benchmarkTool.exe
echo Done: %OUT%\square.dll %OUT%\square_engine.exe %OUT%\square_tab_process.exe %OUT%\square.exe
