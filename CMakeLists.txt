# =============================================================================
# Interstate '76 - static recompilation host (64-bit Linux on win32hle)
# =============================================================================
cmake_minimum_required(VERSION 3.20)
project(i76_recomp C)
set(CMAKE_C_STANDARD 17)

if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE RelWithDebInfo)
endif()
if(NOT CMAKE_SIZEOF_VOID_P EQUAL 8)
  message(FATAL_ERROR "a 64-bit host: the guest's 4 GB is one block of its memory (based)")
endif()

set(PCRECOMP "${CMAKE_SOURCE_DIR}/pcrecomp" CACHE PATH "pcrecomp checkout")
set(GEN_DIR "${CMAKE_SOURCE_DIR}/src/recomp/gen" CACHE PATH "the lifted C (run_lift.py --out)")
file(GLOB GEN_SOURCES CONFIGURE_DEPENDS "${GEN_DIR}/*.c")
if(NOT GEN_SOURCES)
  message(FATAL_ERROR "${GEN_DIR} is empty -- run run_lift.py first")
endif()
if(NOT EXISTS "${PCRECOMP}/runtime/recomp32/recomp_types.h")
  message(FATAL_ERROR "no pcrecomp at ${PCRECOMP}: pass -DPCRECOMP=DIR")
endif()

set(I76_MEM_BASE "" CACHE STRING "host address of the guest's 4 GB (empty: anywhere)")

set(I76_RECOMP_DEFS RECOMP_RETADDR=0u RECOMP_LOCAL_REGS RECOMP_X87_RING RECOMP_X87_LOCAL
    RECOMP_RESOLVE_CACHE=16384 RECOMP_ICALL_SITE_CACHE)

add_library(i76_gen OBJECT ${GEN_SOURCES})
set_target_properties(i76_gen PROPERTIES POSITION_INDEPENDENT_CODE ON)
target_include_directories(i76_gen PRIVATE ${GEN_DIR} ${PCRECOMP}/runtime/win32hle ${PCRECOMP}/runtime/recomp32)
target_compile_definitions(i76_gen PRIVATE ${I76_RECOMP_DEFS})
if(I76_MEM_BASE)
  target_compile_definitions(i76_gen PRIVATE RECOMP_MEM_BASE=${I76_MEM_BASE})
endif()
set(GEN_OPT "-O1" CACHE STRING "optimisation for the generated C")
target_compile_options(i76_gen PRIVATE ${GEN_OPT} -w -fno-strict-aliasing -fwrapv -frounding-math)

if(WIN32)
  set(SDL2_MINGW_DIR "${CMAKE_SOURCE_DIR}/work/win-deps/SDL2-2.32.10/x86_64-w64-mingw32" CACHE PATH "SDL2 MinGW devel prefix")
  set(SDL2_TTF_MINGW_DIR "${CMAKE_SOURCE_DIR}/work/win-deps/SDL2_ttf-2.24.0/x86_64-w64-mingw32" CACHE PATH "SDL2_ttf MinGW devel prefix")
  if(NOT EXISTS "${SDL2_MINGW_DIR}/include/SDL2/SDL.h" OR NOT EXISTS "${SDL2_TTF_MINGW_DIR}/include/SDL2/SDL_ttf.h")
    message(FATAL_ERROR "Windows build needs SDL2_MINGW_DIR and SDL2_TTF_MINGW_DIR (SDL2 mingw devel packages)")
  endif()
else()
  find_package(PkgConfig REQUIRED)
  pkg_check_modules(SDL2 REQUIRED IMPORTED_TARGET sdl2)
  pkg_check_modules(SDL2_TTF REQUIRED IMPORTED_TARGET SDL2_ttf)
endif()
find_package(Python3 COMPONENTS Interpreter REQUIRED)

set(HLE ${PCRECOMP}/runtime/win32hle)
file(GLOB HLE_SOURCES CONFIGURE_DEPENDS "${HLE}/*.c")
list(FILTER HLE_SOURCES EXCLUDE REGEX "_selftest\\.c$")
# I76's Options Menu draws its text with TextOutA into an 8bpp paletted DIB;
# build a patched copy of win32hle's gdidc.c (8bpp text path) in the build dir.
set(HLE_GDI_SRC "${CMAKE_BINARY_DIR}/gdidc_i76.c")
execute_process(
  COMMAND ${Python3_EXECUTABLE} "${CMAKE_SOURCE_DIR}/tools/patch_gdidc.py" "${HLE}/gdidc.c" "${HLE_GDI_SRC}"
  RESULT_VARIABLE _gdidc_patch_rc)
if(NOT _gdidc_patch_rc EQUAL 0)
  message(FATAL_ERROR "tools/patch_gdidc.py failed (${_gdidc_patch_rc})")
endif()
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
  "${CMAKE_SOURCE_DIR}/tools/patch_gdidc.py" "${HLE}/gdidc.c")
list(FILTER HLE_SOURCES EXCLUDE REGEX "gdidc\\.c$")
list(APPEND HLE_SOURCES "${HLE_GDI_SRC}")
# I76: size the initial SDL window to the desktop's shape (widescreen modes).
set(HLE_SCREEN_SRC "${CMAKE_BINARY_DIR}/screen_i76.c")
execute_process(
  COMMAND ${Python3_EXECUTABLE} "${CMAKE_SOURCE_DIR}/tools/patch_screen.py" "${HLE}/screen.c" "${HLE_SCREEN_SRC}"
  RESULT_VARIABLE _screen_patch_rc)
if(NOT _screen_patch_rc EQUAL 0)
  message(FATAL_ERROR "tools/patch_screen.py failed (${_screen_patch_rc})")
endif()
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
  "${CMAKE_SOURCE_DIR}/tools/patch_screen.py" "${HLE}/screen.c")
list(FILTER HLE_SOURCES EXCLUDE REGEX "screen\\.c$")
list(APPEND HLE_SOURCES "${HLE_SCREEN_SRC}")
# I76: route Glide mouse points beyond the guest 640x480 HWND to the main window.
set(HLE_USER32_SRC "${CMAKE_BINARY_DIR}/user32_i76.c")
execute_process(
  COMMAND ${Python3_EXECUTABLE} "${CMAKE_SOURCE_DIR}/tools/patch_user32.py" "${HLE}/user32.c" "${HLE_USER32_SRC}"
  RESULT_VARIABLE _user32_patch_rc)
if(NOT _user32_patch_rc EQUAL 0)
  message(FATAL_ERROR "tools/patch_user32.py failed (${_user32_patch_rc})")
endif()
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
  "${CMAKE_SOURCE_DIR}/tools/patch_user32.py" "${HLE}/user32.c")
list(FILTER HLE_SOURCES EXCLUDE REGEX "user32\\.c$")
list(APPEND HLE_SOURCES "${HLE_USER32_SRC}")

file(GLOB SHINE_SOURCES CONFIGURE_DEPENDS "${CMAKE_SOURCE_DIR}/third_party/shine/*.c")
add_executable(i76
  src/host/main.c src/host/loader.c src/host/shims.c src/host/smack.c src/host/msvcrt.c src/host/mci.c src/host/minimp3_impl.c src/host/fpu.c src/host/keys.c src/host/display.c src/host/engine.c src/host/glide.c
  src/host/glide_soft.c src/host/glide_gl.c src/host/glide_vk.c src/host/glide_d3d.c
  src/host/importer.c third_party/lzma/LzmaDec.c third_party/lzma/Lzma2Dec.c ${SHINE_SOURCES}
  ${HLE_SOURCES} pcrecomp/runtime/cdda/cdda.c)
target_include_directories(i76 PRIVATE src/host ${GEN_DIR} ${HLE} ${PCRECOMP}/runtime/recomp32 ${PCRECOMP}/runtime/cdda ${CMAKE_SOURCE_DIR}/third_party/minimp3 ${CMAKE_SOURCE_DIR}/third_party/lzma ${CMAKE_SOURCE_DIR}/third_party/shine)
target_compile_definitions(i76 PRIVATE ${I76_RECOMP_DEFS})
if(I76_MEM_BASE)
  target_compile_definitions(i76 PRIVATE RECOMP_MEM_BASE=${I76_MEM_BASE})
endif()
if(WIN32)
  target_sources(i76 PRIVATE "${HLE}/win/posix.c")
  target_include_directories(i76 PRIVATE "${HLE}/win" "${SDL2_MINGW_DIR}/include" "${SDL2_MINGW_DIR}/include/SDL2" "${SDL2_TTF_MINGW_DIR}/include")
  target_compile_definitions(i76 PRIVATE SDL_MAIN_HANDLED)
  target_compile_options(i76 PRIVATE -include "${HLE}/win/posix.h" -fno-strict-aliasing -fwrapv -g)
  target_link_directories(i76 PRIVATE "${SDL2_MINGW_DIR}/lib" "${SDL2_TTF_MINGW_DIR}/lib")
  target_link_libraries(i76 PRIVATE i76_gen SDL2 SDL2_ttf pthread winmm ws2_32 iphlpapi user32 gdi32 advapi32 shell32 ole32 imm32 version setupapi d3d11 dxgi d3dcompiler)
else()
  target_compile_options(i76 PRIVATE -fno-strict-aliasing -fwrapv -g -rdynamic)
  target_link_options(i76 PRIVATE -no-pie)
  target_link_libraries(i76 PRIVATE i76_gen PkgConfig::SDL2 PkgConfig::SDL2_TTF dl m pthread)
endif()
