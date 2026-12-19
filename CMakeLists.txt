# SPDX-License-Identifier: AGPL-3.0-or-later
# SPDX-FileCopyrightText: 2020 Danny Angelo Carminati Grein

cmake_minimum_required(VERSION 3.13)
# Vendored deps declare cmake_minimum_required older than 3.5, which CMake >= 4
# rejects; allow configuring them anyway.
set(CMAKE_POLICY_VERSION_MINIMUM 3.5)
find_program(CMAKE_C_COMPILER NAMES $ENV{CC} clang PATHS ENV PATH NO_DEFAULT_PATH)
find_program(CMAKE_CXX_COMPILER NAMES $ENV{CXX} clang++ PATHS ENV PATH NO_DEFAULT_PATH)
include(${CMAKE_ROOT}/Modules/ExternalProject.cmake)

project(crossuo)

if (XUO_WINDOWS AND NOT MSVC)
  # mingw cross builds: .rc resources need the RC (windres) language enabled;
  # MSVC generators enable it automatically
  enable_language(RC)
  # windres resolves ICON/BITMAP files against its include paths, not the .rc
  # file's directory like MSVC's rc.exe does
  set(CMAKE_RC_FLAGS "${CMAKE_RC_FLAGS} -I${PROJECT_SOURCE_DIR}/resources")
endif()

if (NOT XUO_VERSION)
  set(XUO_VERSION "2.0.10")
endif()

string(REPLACE "." "," XUO_VERSION_NUM ${XUO_VERSION})
set(XUO_VERSION_NUM "0,${XUO_VERSION_NUM}")
message(STATUS "Version: ${XUO_VERSION} (${XUO_VERSION_NUM})")

#
# Custom Build Options
#
option(ENABLE_LTO "Enables Link Time Optimization for Release/MinSizeRel (default: On)" ON)
option(ENABLE_FORMAT "Enables clang-format (default: On)" ON)
option(RENDER_AUTO "One binary: pick OpenGL 3.2 core or OpenGL ES 3 at startup (default On)" ON)
option(RENDER_GLES2 "Force OpenGL ES only (web, and the aarch64 release binaries)" OFF)
option(RENDER_GL3 "Force OpenGL 3.x (default Off)" OFF)
option(RENDER_GL1 "Force OpenGL 1.1 (automatic)" OFF)
option(XUO_ASSISTANT "Build in-client assistant (default: On)" ON)
option(XUO_STATIC_BINARY "Fully static link the client executable (musl) (default: Off)" OFF)
option(XUO_STATIC_CXX_RUNTIME "Statically link libgcc/libstdc++ (portable glibc builds) (default: Off)" OFF)

list(APPEND CMAKE_MODULE_PATH ${CMAKE_CURRENT_SOURCE_DIR}/CMake)

# Enable folders for IDE
set_property(GLOBAL PROPERTY USE_FOLDERS ON)

# CMake Customizations
if (ENABLE_FORMAT)
  include(ClangFormat)
endif()
include(CompileDefinitions)

# Link Time Optimization gating: this MUST run before include(Compiler)
# (below) - that file bakes -flto//GL into the per-configuration flag
# variables, and a gate that runs afterwards cannot undo them. Without this
# order, toolchains whose linker lacks LTO support (musl cross gcc without
# binutils plugin, ...) still get the flags and fail to compile or link.
include(CheckIPOSupported)
if (ENABLE_LTO)
  # LTO is only proven on the glibc Linux targets. The MinGW (MXE) and
  # osxcross (Apple) links lose symbols at the final LTO link (undefined
  # references from the ltrans partitions), and musl cross gcc has no linker
  # plugin at all; keep those on the non-LTO path until fixed.
  if (CMAKE_SYSTEM_NAME MATCHES "Windows|Darwin")
    message(STATUS "LTO: disabled (${CMAKE_SYSTEM_NAME} cross toolchains are not LTO-safe)")
    set(ENABLE_LTO OFF)
  else()
    check_ipo_supported(RESULT XUO_IPO_SUPPORTED OUTPUT XUO_IPO_ERROR)
    if (NOT XUO_IPO_SUPPORTED)
      message(STATUS "LTO requested but unsupported by the toolchain: ${XUO_IPO_ERROR}")
      set(ENABLE_LTO OFF)
    endif()
  endif()
endif()

include(Compiler)

if (XUO_WINDOWS AND NOT MSVC)
  # winsock must appear after every target archive on the link line (vendored
  # libressl/curl reference it); CMake emits standard libraries last
  set(CMAKE_CXX_STANDARD_LIBRARIES "-lws2_32 ${CMAKE_CXX_STANDARD_LIBRARIES}")
endif()
include(CCache)
include(Revision)
include(Dependencies)
include(Embedding)

if (NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE "Release" CACHE STRING
      "Build type (Release/Debug/RelWithDebInfo/MinSizeRel)" FORCE)
endif()

 # Link Time Optimization: the source trees are built into static archives that
# then link into the single client executable, so -flto only pays off when the
# bitcode reaches the final link. The flags are added in CMake/Compiler.cmake
# for every target of the tree, on the optimized build types only (Debug is
# meant to stay quick); the support/platform gate above already ran and may
# have turned ENABLE_LTO off before this point.

# ImGui debug tools (the id-conflict error checker, the "developer mode"
# assert/error window, the demo window) are a developer aid: end users must
# never see them. Global (not per-target): the macros change inline code in
# imgui's headers, so every TU including imgui.h must agree (ODR).
if (CMAKE_BUILD_TYPE MATCHES "Release|RelWithDebInfo|MinSizeRel")
  add_compile_definitions(IMGUI_DISABLE_DEBUG_TOOLS IMGUI_DISABLE_DEMO_WINDOWS)
endif()

# Renderer selection. Any explicitly forced backend wins, so -DRENDER_GL3,
# -DRENDER_GLES2 and -DRENDER_GL1 keep their old meaning; with none of them
# set the default is the single automatic binary, which asks for OpenGL 3.2
# core and falls back to OpenGL ES 3 when the driver cannot provide it.
if (NOT RENDER_GL3 AND NOT RENDER_GL1 AND NOT RENDER_GLES2 AND NOT RENDER_AUTO)
  set(RENDER_AUTO On)
endif()
if (RENDER_GL3 OR RENDER_GL1 OR RENDER_GLES2)
  # a forced backend cannot also be automatic
  set(RENDER_AUTO Off)
endif()
if (XUO_EMSC)
  # the browser only offers WebGL2: there is nothing to choose
  set(RENDER_AUTO Off)
  set(RENDER_GLES2 On)
  set(RENDER_GL3 Off)
  set(RENDER_GL1 Off)
endif()
if (RENDER_AUTO)
  message(STATUS "Renderer: automatic (OpenGL 3.2 core, falling back to OpenGL ES 3)")
endif()

#
# Build Dependencies
#
# RENDER_AUTO links both stacks: it may end up on either context
if ((RENDER_GLES2 OR RENDER_AUTO) AND NOT XUO_EMSC)
  # GLES3 needs a context from EGL: an ES-only stack (e.g. panfrost) ships
  # libEGL/libGLESv2 and no libGL.so.1 at all, so both are required here and
  # the client runs with SDL_VIDEO_FORCE_EGL. libGLESv2 alone is not enough.
  find_package(GLESv2 QUIET)
  if (GLESv2_FOUND)
    if (NOT EGL_FOUND)
      message(FATAL_ERROR
          "An OpenGL ES context needs EGL (it comes from eglCreateContext; GLX "
          "cannot hand out an ES profile). Install the EGL development files.")
    endif()
    # the vendored GL headers (GL/glcorearb.h) provide the GLES3 core entry
    # points desktop libGLESv2 headers omit; SDL resolves them at runtime
    set(XUO_GLES_DESKTOP 1)
  elseif (WIN32 OR APPLE)
    # Windows (WGL) and macOS (CGL) ship no EGL/GLES dev stack, and a forced
    # RENDER_GLES2 makes no sense there either. AUTO still works: every entry
    # point resolves through SDL_GL_GetProcAddress at run time and the probe
    # asks for a GL3 core context first, which WGL/CGL both serve - so the
    # link line simply carries no GL library at all.
    if (RENDER_GLES2)
      message(FATAL_ERROR "RENDER_GLES2 is not available on Windows/macOS: no GLES/EGL dev stack. Use RENDER_AUTO or RENDER_GL3.")
    endif()
    if (RENDER_AUTO)
      message(STATUS "Renderer: no GLES/EGL dev stack on this platform; AUTO resolves entry points at run time")
    endif()
  else()
    # musl cross containers and other minimal Linux environments ship no
    # libGLESv2/EGL either; the client still runs there (SDL dlopens the GL
    # stack at run time and the probe picks whichever context the driver
    # serves), so only warn instead of failing the build
    if (RENDER_GLES2)
      message(FATAL_ERROR "RENDER_GLES2 needs an OpenGL ES stack: install libGLESv2 + EGL development files.")
    endif()
    message(WARNING "No GLES/EGL dev stack found; AUTO resolves entry points at run time (no GL library on the link line).")
  endif()
endif()
if ((RENDER_GL1 OR RENDER_GL3 OR RENDER_AUTO) AND NOT XUO_EMSC)
  if (NOT APPLE)
    if (XUO_STATIC_CXX_RUNTIME)
      # portable glibc builds: prefer legacy libGL (mesa-style, universal) over
      # GLVND, whose libOpenGL.so.0 is missing on older target systems
      set(OpenGL_GL_PREFERENCE LEGACY)
    else()
      # Set the preferred opengl library to GLVND if there is GLVND and Legacy.
      # Only if there is no GLVND Legacy will be used.
      # The that is the default with cmake-3.11. Legacy is deprecated.
      # See cmake --help-policy CMP0072
      set(OpenGL_GL_PREFERENCE GLVND)
    endif()
  endif()
  # loader-only AUTO (no GLES stack anywhere, e.g. musl containers) must not
  # demand desktop GL either: the client resolves entry points at run time
  if (NOT (RENDER_AUTO AND NOT XUO_GLES_DESKTOP))
    find_package(OpenGL REQUIRED)
  endif()
endif()

if (XUO_EMSC)
  # emscripten: GLES2/WebGL1 comes from the browser, the window/input layer is
  # the vendored SDL3 (emscripten video driver); nothing GL-related needs
  # finding or linking
  compile_definitions(USE_GLES2=1)
  compile_definitions(USE_GLES)
  set(USE_GLES2 1)
  set(GL_LIBRARIES "")
  message(STATUS "Building with GLES2 renderer (WebGL via emscripten)")
elseif (RENDER_AUTO)
  # One binary for both: the renderer's compile-time family is the GLES3 one
  # (it is the stricter set of entry points), the headers and shader dialect
  # come from the GL3 set, and glctx picks the actual context at startup.
  compile_definitions(XUO_GL_RUNTIME=1)
  compile_definitions(USE_GLES)
  compile_definitions(USE_GLES2=1)
  compile_definitions(SDL_DISABLE_IMMINTRIN_H=1)
  set(USE_GLES2 1)
  # No desktop GL on the link line. Every entry point is resolved through
  # SDL_GL_GetProcAddress at run time, so nothing needs to link libGL /
  # libOpenGL / libGLX - and an ES-only device (Panfrost and friends) has no
  # libOpenGL.so.0 at all, which would make the binary fail to load before it
  # ever got the chance to choose a context. Platforms without a GLES stack
  # (Windows/macOS) end up with an empty list for the same reason.
  set(GL_LIBRARIES "")
  if (XUO_GLES_DESKTOP)
    set(GL_LIBRARIES ${GLESv2_LIBRARY_FILE} ${GLdispatch_LIBRARY} ${EGL_LIBRARIES})
  endif()
  if (XUO_STATIC_BINARY AND NOT MSVC)
    set(GL_LIBRARIES "-Wl,-Bdynamic" ${GL_LIBRARIES})
  endif()
  if (NOT XUO_EMSC)
    set(XUO_LAUNCHER_EMBEDDED 1)
    message(STATUS "X:UO Launcher: embedded in crossuo")
  endif()
  message(STATUS "Building the automatic renderer (OpenGL 3.2 core / OpenGL ES 3)")
elseif (OPENGL_FOUND)
  if (RENDERER_GL1 OR RENDER_GL1) # RENDERER_GL1 for compatibility, RENDER_GL1 is original
    # RENDER_GL1 selects the GL1 legacy backend (the old GL2 mode is no
    # longer reachable)
    compile_definitions(USE_GL1=1)
    set(USE_GL1 1)
    message(STATUS "Building with GL1 legacy backend")
  else()
    # Modern mode: GL3
    compile_definitions(USE_GL3=1)
    set(USE_GL3 1)
    if (NOT XUO_EMSC)
      # GL3 desktop builds embed the X:UO Launcher inside the client; other
      # renderer builds run without a launcher (configuration via crossuo.cfg
      # / --config).
      # (the -D define itself is attached to the crossuo target only, so the
      # dependency tree is not polluted and rebuilt)
      set(XUO_LAUNCHER_EMBEDDED 1)
      message(STATUS "X:UO Launcher: embedded in crossuo")
    endif()
    message(STATUS "Building with GL3 renderer")
  endif()
  set(GL_LIBRARIES ${OPENGL_LIBRARIES})
  if (CMAKE_SYSROOT AND UNIX AND NOT APPLE)
    # the cross sysroot's libGL.so references libXext.so.6, which some
    # sysroots only ship a few levels deep: add the sysroot lib dirs to the
    # link search path so the static linker resolves the dependency without
    # warnings (rpath-link is not consulted for sysrooted shared libs by
    # some binutils versions, but -L is)
    foreach(_gl_dir "${CMAKE_SYSROOT}/usr/lib" "${CMAKE_SYSROOT}/usr/lib64")
      if (IS_DIRECTORY "${_gl_dir}")
        # as -L flags: bare directories in a link list make CMake warn
        # ("requests linking to directory ... is dropping the item")
        list(APPEND GL_LIBRARIES "-L${_gl_dir}")
      endif()
    endforeach()
  endif()
  if (XUO_STATIC_BINARY AND NOT MSVC)
    # fully static client: Mesa has no static archive, so restore dynamic
    # resolution from the GL stack onward (flipped back to static at the end of
    # the crossuo link line, see src/CMakeLists.txt)
    set(GL_LIBRARIES "-Wl,-Bdynamic" ${GL_LIBRARIES})
  endif()
elseif (GLESv2_FOUND)
  compile_definitions(USE_GLES2=1)
  # desktop GLES (as opposed to the emscripten WebGL2 build above): headers
  # come from glcorearb, entry points come from SDL at runtime
  compile_definitions(XUO_GLES_DESKTOP=1)
  # the src renderer gates key off the generic family flag (USE_GLES - the
  # same name gfx.h derives from USE_GLES2 for the gfx lib), and they sit on
  # the first lines of the TUs (RenderDraw.cpp:4, RenderState.cpp:4,
  # RenderDebug.cpp:4, RenderInternal.cpp:5, ...) BEFORE gfx.h gets included,
  # so the gfx.h mapping never reaches them: define it for the whole tree.
  # Passed without a value to match gfx.h's empty '#define USE_GLES' (a -1
  # value would trigger a macro redefinition warning in every gfx.h user).
  compile_definitions(USE_GLES)
  # the checked-in SDL_config.h enables immintrin.h unconditionally; on GLES2
  # (ARM) builds the x86 intrinsics header is not available - SDL_cpuinfo.h
  # handles its absence via this disable flag
  compile_definitions(SDL_DISABLE_IMMINTRIN_H=1)
  set(USE_GLES2 1)
  # libglvnd's libGLESv2 is a stub over libGLdispatch: both must be linked.
  # musl-built GLES2 (the alpine sysroot) is standalone: it needs the alpine
  # mesa-glapi instead, and no GLdispatch - only search GLdispatch when the
  # GLESv2 came from the (glibc) container prefixes
  if(GLESv2_LIBRARY_DIR MATCHES "^/opt/alpine-gles")
    set(GLdispatch_LIBRARY "")
    find_library(glapi_LIBRARY
        NAMES glapi
        HINTS /opt/alpine-gles/usr/lib
        NO_CMAKE_FIND_ROOT_PATH)
    set(GL_LIBRARIES ${GLESv2_LIBRARY_DIR} ${glapi_LIBRARY})
    if(XUO_STATIC_BINARY)
        list(APPEND GL_LIBRARIES
            "-Wl,-rpath-link,/opt/alpine-gles/usr/lib"
            "-Wl,-rpath-link,/opt/alpine-gles/lib")
    endif()
  else()
    find_library(GLdispatch_LIBRARY
        NAMES GLdispatch
        HINTS
            /usr/lib/${CMAKE_LIBRARY_ARCHITECTURE}
            /usr/lib/arm-linux-gnueabihf
            /usr/lib/aarch64-linux-gnu
            /usr/lib/i386-linux-gnu
            /usr/lib
        NO_CMAKE_FIND_ROOT_PATH)
    # the FILE, not the directory: GLESv2_LIBRARY_DIR is a -L search path
    set(GL_LIBRARIES ${GLESv2_LIBRARY_FILE} ${GLdispatch_LIBRARY})
  endif()
  if (EGL_FOUND)
    # SDL's EGL driver dlopens libEGL itself; linking it keeps the binary
    # honest about the dependency for packagers
    list(APPEND GL_LIBRARIES ${EGL_LIBRARIES})
  endif()
  if (XUO_STATIC_BINARY AND NOT MSVC)
    # fully static client: GLES2 has no static archive, so restore dynamic
    # resolution from the GL stack onward (same as the GL3 path above)
    set(GL_LIBRARIES "-Wl,-Bdynamic" ${GL_LIBRARIES})
  endif()
  message(STATUS "Building with GLES2 renderer")
endif()

#
# In-client assistant (X:UO Assist)
#
# the assistant renders through the vendored ImGui GL3/GLES2 stack, so it is
# only available on those renderers (same policy as XUO_LAUNCHER_EMBEDDED
# above); GL1/GL2 legacy builds must not get it
set(XUO_ASSISTANT_ENABLED Off)
if (XUO_ASSISTANT AND (USE_GL3 OR USE_GLES2))
  set(XUO_ASSISTANT_ENABLED On)
  message(STATUS "X:UO Assist: embedded in crossuo")
endif()

set(XUO_LOCAL_HEADERS 1)
# Disable Wayland as it causes multiple definitions errors during linking
set(WAYLAND_SHARED OFF CACHE BOOL "Force disable Wayland")

# SDL3 (vendored): static-only, hermetic - no tests/apps/install, system
# libraries linked statically, Wayland disabled (same policy as the old
# vendored SDL2 build)
set(SDL_SHARED OFF CACHE BOOL "" FORCE)
set(SDL_STATIC ON CACHE BOOL "" FORCE)
set(SDL_TEST_LIBRARY OFF CACHE BOOL "" FORCE)
set(SDL_INSTALL OFF CACHE BOOL "" FORCE)
set(SDL_UNINSTALL OFF CACHE BOOL "" FORCE)
set(SDL_PRESEED OFF CACHE BOOL "" FORCE)
set(SDL_DEPS_SHARED ON CACHE BOOL "" FORCE)  # dlopen system libs at runtime (static-link safe)
set(SDL_WAYLAND OFF CACHE BOOL "" FORCE)
set(SDL_WERROR OFF CACHE BOOL "" FORCE)
set(SDL_CURL OFF CACHE BOOL "" FORCE)
# the build images do not ship every optional X11 extension library; the
# client does not use any of them (XTEST/XSCRNSAVER/XF86VM)
set(SDL_X11_XTEST OFF CACHE BOOL "" FORCE)
set(SDL_X11_XFIXES OFF CACHE BOOL "" FORCE)
# the arm64 image's sysroot has libXcursor/libXrandr but no libXrender dev
# symlink: FindX11 would build targets whose link interface references the
# missing X11::Xrender and fail generation
set(SDL_X11_XCURSOR OFF CACHE BOOL "" FORCE)
set(SDL_X11_XRANDR OFF CACHE BOOL "" FORCE)
# the arm64 sysroot's XInput2.h pulls in X11/extensions/Xfixes.h which the
# image does not ship (no dev headers) - desktop linux needs no XInput2
set(SDL_X11_XINPUT2 OFF CACHE BOOL "" FORCE)
set(SDL_X11_XINPUT OFF CACHE BOOL "" FORCE)
# images without any X11/Wayland dev packages (linux-armv7): skip SDL3's
# hard fatal and build with the available (dummy/evdev) backends, matching
# what the old vendored SDL2 build did there
set(SDL_UNIX_CONSOLE_BUILD ON CACHE BOOL "" FORCE)
# emscripten: pthread support must be explicitly enabled in SDL3 (the wasm
# client builds with -pthread/-shared-memory for PROXY_TO_PTHREAD)
set(SDL_PTHREADS ON CACHE BOOL "" FORCE)
set(SDL_X11_XSCRNSAVER OFF CACHE BOOL "" FORCE)
set(SDL_X11_XF86VM OFF CACHE BOOL "" FORCE)

xuo_dependency(glm glm GLM)
if (NOT XUO_EMSC)
  xuo_dependency(cmcurl cmcurl CURL)
  if (XUO_LAUNCHER_EMBEDDED)
    # the embedded launcher drags the http/updater stack into the crossuo
    # client executable, which requires position independent code in the
    # vendored static curl (libressl already builds with PIC)
    set_property(TARGET cmcurl PROPERTY POSITION_INDEPENDENT_CODE ON)
  endif()
  xuo_dependency(SDL3-static sdl3-3.4.21 SDL3)
  set(3RDPARTY_STATIC SDL3-static cmcurl)
else()
  # the wasm build links the vendored SDL3 too (emscripten video driver); the
  # emsdk -sUSE_SDL=2 system port is no longer used
  xuo_dependency(SDL3-static sdl3-3.4.21 SDL3)
  set(3RDPARTY_STATIC SDL3-static)
  # -pthread: the vfs fetch engine/mft use std::thread and 64-bit atomics,
  # which require the atomics feature (SharedArrayBuffer at runtime - serve
  # with COOP/COEP headers). pthread builds cannot grow memory, so size it
  # upfront.
  # PROXY_TO_PTHREAD: main() runs on a worker so the browser main thread
  # stays free - required for blocking pthread ops (joins/futex/fetch
  # proxying) during the streaming bootstrap; GL renders through an
  # OffscreenCanvas transferred to that worker
  # compile-side settings only: MAX_WEBGL_VERSION/PROXY_TO_PTHREAD/
  # OFFSCREEN_FRAMEBUFFER are linker settings (em++ warns they are ignored
  # during compilation, so they live only on the link line below)
  add_compile_options(-pthread)
  add_link_options(-sMAX_WEBGL_VERSION=2 -pthread -sPROXY_TO_PTHREAD -sOFFSCREENCANVAS_SUPPORT=1 "-sOFFSCREENCANVASES_TO_PTHREAD=#canvas" -lidbfs.js -lwebsocket.js)
  # memoize the canvas WebGL context (runs on the page and on the pthread
  # worker): Firefox 159/ESR 153.6 throw InvalidStateError on the SECOND
  # getContext of a worker-owned OffscreenCanvas (Bug 2079676, relaxed in 160
  # but not uplifted) and the client legitimately creates/adopts the canvas
  # context more than once during startup
  add_link_options(--pre-js "${CMAKE_CURRENT_SOURCE_DIR}/resources/webgl_context_cache.js")
  # OFFSCREEN_FRAMEBUFFER (GL calls proxied to the main browser thread)
  # replaced by worker-local WebGL over a transferred OffscreenCanvas: the
  # shell transfers canvas control before the runtime boots (shell.html), and
  # emscripten creates the WebGL context on the worker directly. The old
  # main-thread proxying deadlocks/crashes at the maximize resize (GL calls
  # forwarded into the worker without a WebGL context).
  # the client comes from desktop-sized stacks: give every thread room
  # (default 64KB overflows before main); pthread builds cannot grow memory,
  # so size the fixed heap for the client + streaming buffers upfront
  add_link_options(-sSTACK_SIZE=8388608 -sINITIAL_MEMORY=1073741824)
  add_link_options(-sPTHREAD_POOL_SIZE=8 -sEXIT_RUNTIME=0)
  add_link_options(-sERROR_ON_UNDEFINED_SYMBOLS=0)
  add_link_options(--profiling-funcs)
  # honor the shell-provided Module fields (arguments/canvas/print/...)
  add_link_options(-sINCOMING_MODULE_JS_API=arguments,canvas,print,printErr,setStatus,onRuntimeInitialized,locateFile)
  # the page shell polls the live download accounting (shell.html ->
  # http.h). The zero-arg i64 getters are NOT exported: in PROXY_TO_PTHREAD
  # builds the exports bind on the worker where the module instantiates, so
  # page-side calls into them resolve to nothing. Instead the shell reads
  # the counters straight out of the shared wasm heap - one tiny u32 export
  # hands over the static pair's address (contiguous, 8-aligned) and HEAPU64
  # does the rest; no cross-thread calls, no shared-heap mallocs. HEAPU64
  # must be exported onto Module: without it the views live only in the glue
  # closure (updateMemoryViews runs on the worker; the page-side module copy
  # never assigns them, so the page has no TypedArray to read through)
  add_link_options(-sEXPORTED_RUNTIME_METHODS=HEAPU64)
  # _xuo_script_pick_addrs: the assistant's file picker bridge (the page
  # reads the status/paths pair out of the shared heap, resources/shell.html)
  add_link_options(-sEXPORTED_FUNCTIONS=_main,_vfs_web_progress_addrs,_xuo_script_pick_addrs)
  # web builds stream from their own origin by default (the browser blocks
  # cross-origin fetches without CORS headers); override per build with
  # -DXUO_WEB_PRODUCT_URL=<url>
  if(NOT XUO_WEB_PRODUCT_URL)
    # relative: resolved against the page origin, so the product must be
    # served next to the wasm (scripts/serve-wasm.py proxies the streaming
    # hosts and serves the local tree at /patch/)
    set(XUO_WEB_PRODUCT_URL "patch/manifest/uo-legacyrelease.prod")
  endif()
  add_compile_definitions(XUO_WEB_PRODUCT_URL="${XUO_WEB_PRODUCT_URL}")
endif()

if (XUO_WINDOWS AND MSVC)
  add_link_options(/ignore:4217 /ignore:4286 /ignore:4049)
  set(CMAKE_CXX_FLAGS_RELEASE "${CMAKE_CXX_FLAGS_RELEASE} /MD")
  set(CMAKE_CXX_FLAGS_DEBUG "${CMAKE_CXX_FLAGS_DEBUG} /MDd")
endif()

#if (NOT XUO_EMSC AND NOT CMAKE_BUILD_TYPE MATCHES "Debug|RelWithDebInfo")
#  if (MSVC)
#    add_link_options($<$<NOT:$<CONFIG:Debug>>:/DEBUG:NONE>)
#  else()
#    add_link_options($<$<NOT:$<CONFIG:Debug>>:-s>)
#  endif()
#endif()

# DEBUG internal cmake state
#get_cmake_property(_variableNames VARIABLES)
#foreach (_variableName ${_variableNames})
#    message(STATUS "${_variableName}=${${_variableName}}")
#endforeach()

compile_definitions(XUO_DEBUG DEBUG_ONLY)
compile_definitions(XUO_RELEASE RELEASE_ONLY)
if (XUO_DEPLOY)
  compile_definitions(XUO_DEPLOY RELEASE_ONLY)
endif()

#
# Project Files
#

create_resource(${PROJECT_SOURCE_DIR}/resources/cover.png ${PROJECT_BINARY_DIR}/cover.h)
# hermetic TLS: the client links curl against a static libressl that has no
# access to a system CA store (musl containers, Windows, wasm), so the
# Mozilla trust bundle travels with the binary (see http.cpp)
create_resource(${PROJECT_SOURCE_DIR}/resources/cacert.pem ${PROJECT_BINARY_DIR}/cacert.h)

# optional built-in login screen theme (docs/LOGIN_THEME.md): a shard can bake
# its theme into the binary and select it with --login-theme embedded
set(XUO_LOGIN_THEME_FILE "" CACHE FILEPATH "Login theme to embed (empty = none)")
if (XUO_LOGIN_THEME_FILE)
  # create_resource names the symbols after the input file, which the caller
  # picks: copy the theme to a fixed name first so the C++ side can always
  # include login_theme_embedded.h and read login_theme_embedded[]
  set(XUO_LOGIN_THEME_STAGE ${PROJECT_BINARY_DIR}/login_theme_embedded.theme)
  configure_file(${XUO_LOGIN_THEME_FILE} ${XUO_LOGIN_THEME_STAGE} COPYONLY)
  create_resource(${XUO_LOGIN_THEME_STAGE} ${PROJECT_BINARY_DIR}/login_theme_embedded.h)
  compile_definitions(XUO_LOGIN_THEME_EMBEDDED)
  include_directories(${PROJECT_BINARY_DIR})
endif()

configure_file(
  "${PROJECT_SOURCE_DIR}/resources/revision.h.in"
  "${PROJECT_BINARY_DIR}/revision.h"
)
configure_file(
  "${PROJECT_SOURCE_DIR}/resources/icon_launcher.h"
  "${PROJECT_BINARY_DIR}/icon_launcher.h"
  COPYONLY
)
configure_file(
  "${PROJECT_SOURCE_DIR}/resources/icon_client.h"
  "${PROJECT_BINARY_DIR}/icon_client.h"
  COPYONLY
)
include_directories("${PROJECT_BINARY_DIR}/")

if (GLESv2_FOUND)
  # the cross containers may not ship GLES2/EGL headers in their sysroot;
  # the container's own ones (found by CMake/FindGLESv2.cmake) then apply.
  # include_directories(/usr/include) is dropped as an implicit sysroot
  # include, so force it with -idirafter instead
  add_compile_options(-idirafter "${GLES2_INCLUDE_ROOT}")
endif()

if(CMAKE_SYSTEM_PROCESSOR MATCHES "^(armv[0-9]|arm)$")
  # 32-bit ARM has no native 64-bit atomics (quickjs, vfs_trap): route the
  # compiler runtime through libatomic for every target defined below
  link_libraries(atomic)
endif()

add_subdirectory(external)
add_subdirectory(common)
add_subdirectory(xuocore)
add_subdirectory(external/gfx)
if (NOT XUO_EMSC)
  add_subdirectory(tools)
  add_subdirectory(tests)
endif()
add_subdirectory(src)
