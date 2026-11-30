cmake_minimum_required(VERSION 3.20...3.31)
project(obs-dji-goggles VERSION 1.1.0 LANGUAGES C)

option(BUILD_OBS_PLUGIN "Build the OBS plugin" ON)
option(BUILD_CLI "Build the goggles-send command line tool" ON)
option(BUILD_TESTS "Build the protocol unit tests" ON)
option(BUILD_APP "Build the standalone Goggles Stream app (builds x264 from source)" ON)

# The plugin only needs libobs/frontend headers: symbols are resolved against
# the running OBS (macOS/Linux) or small generated import libraries (Windows),
# so no OBS SDK or OBS source build is needed.
set(OBS_VERSION "33.0.3" CACHE STRING "OBS Studio version whose headers are used")
set(OBS_SOURCE_DIR "" CACHE PATH "Existing obs-studio source tree (optional; downloaded if empty)")

if(WIN32 AND NOT MINGW)
  message(FATAL_ERROR "On Windows, build with MinGW-w64 (MSYS2 UCRT64), see README.")
endif()

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_VISIBILITY_PRESET hidden)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)
if(APPLE AND NOT CMAKE_OSX_DEPLOYMENT_TARGET)
  set(CMAKE_OSX_DEPLOYMENT_TARGET "12.3" CACHE STRING "" FORCE) # ScreenCaptureKit
endif()
if(CMAKE_C_COMPILER_ID MATCHES "Clang|GNU")
  add_compile_options(-Wall -Wextra)
endif()
if(MINGW)
  # Self-contained binaries: no libgcc / libwinpthread DLLs next to them.
  add_link_options(-static -static-libgcc)
  # C99-conformant printf (%zu etc.) instead of the legacy msvcrt flavour
  add_compile_definitions(_WIN32_WINNT=0x0601 __USE_MINGW_ANSI_STDIO=1)
endif()

find_package(Threads REQUIRED)
include(FetchContent)

# ---------------------------------------------------------------- protocol core
add_library(goggles_core STATIC src/duml.c src/session.c src/h264.c)
target_include_directories(goggles_core PUBLIC src)
target_link_libraries(goggles_core PUBLIC Threads::Threads)

# ---------------------------------------------------------------- libusb
if(APPLE OR WIN32)
  # Vendored and linked statically so the plugin is self-contained.
  FetchContent_Declare(libusb
    URL https://github.com/libusb/libusb/archive/refs/tags/v1.0.29.tar.gz
    URL_HASH SHA256=7c2dd39c0b2589236e48c93247c986ae272e27570942b4163cb00a060fcf1b74
    SOURCE_SUBDIR _no_cmake_)
  FetchContent_MakeAvailable(libusb)
  set(LU ${libusb_SOURCE_DIR}/libusb)
  set(LU_SOURCES ${LU}/core.c ${LU}/descriptor.c ${LU}/hotplug.c ${LU}/io.c ${LU}/strerror.c ${LU}/sync.c)
  if(APPLE)
    add_library(usb-1.0 STATIC ${LU_SOURCES}
      ${LU}/os/darwin_usb.c ${LU}/os/events_posix.c ${LU}/os/threads_posix.c)
    target_include_directories(usb-1.0 PRIVATE ${libusb_SOURCE_DIR}/Xcode)
    target_link_libraries(usb-1.0 PUBLIC
      "-framework IOKit" "-framework CoreFoundation" "-framework Security" Threads::Threads)
  else()
    add_library(usb-1.0 STATIC ${LU_SOURCES}
      ${LU}/os/events_windows.c ${LU}/os/threads_windows.c ${LU}/os/windows_common.c
      ${LU}/os/windows_usbdk.c ${LU}/os/windows_winusb.c)
    target_include_directories(usb-1.0 PRIVATE ${CMAKE_SOURCE_DIR}/cmake/libusb-mingw)
  endif()
  target_include_directories(usb-1.0 PRIVATE ${LU} ${LU}/os)
  target_include_directories(usb-1.0 SYSTEM PUBLIC ${LU})
  target_compile_options(usb-1.0 PRIVATE -w)
  set(LIBUSB_TARGET usb-1.0)
  set(LIBUSB_INC ${LU})
else()
  find_package(PkgConfig REQUIRED)
  pkg_check_modules(LIBUSB REQUIRED IMPORTED_TARGET libusb-1.0)
  set(LIBUSB_TARGET PkgConfig::LIBUSB)
  set(LIBUSB_INC ${LIBUSB_INCLUDE_DIRS})
endif()

set(USB_LINK_SOURCES src/goggles.c src/usb_link.c src/usb_libusb.c)
if(WIN32)
  list(APPEND USB_LINK_SOURCES src/usb_dji_win.c)
endif()

add_library(goggles_usb STATIC ${USB_LINK_SOURCES})
target_link_libraries(goggles_usb PUBLIC goggles_core ${LIBUSB_TARGET})

# ---------------------------------------------------------------- tests
if(BUILD_TESTS)
  enable_testing()
  add_executable(test_protocol tests/test_protocol.c)
  target_link_libraries(test_protocol PRIVATE goggles_core)
  add_test(NAME protocol COMMAND test_protocol)

  # transport against simulated goggles (libusb replaced by tests/test_transport.c)
  add_executable(test_transport tests/test_transport.c tests/fake_goggles_usb.c ${USB_LINK_SOURCES})
  target_link_libraries(test_transport PRIVATE goggles_core)
  target_include_directories(test_transport PRIVATE ${LIBUSB_INC})
  add_test(NAME transport COMMAND test_transport)
  set_tests_properties(transport PROPERTIES TIMEOUT 60)
endif()

# ---------------------------------------------------------------- CLI
if(BUILD_CLI)
  add_executable(goggles-send tools/goggles-send.c)
  target_link_libraries(goggles-send PRIVATE goggles_usb)
  install(TARGETS goggles-send RUNTIME DESTINATION bin COMPONENT cli EXCLUDE_FROM_ALL)
endif()

# ---------------------------------------------------------------- OBS plugin
if(BUILD_OBS_PLUGIN)
  if(OBS_SOURCE_DIR)
    set(obs_src ${OBS_SOURCE_DIR})
  else()
    if(OBS_VERSION STREQUAL "33.0.3")
      set(obs_hash URL_HASH SHA256=b0eff217a972e1dd9951ce24d66595c723dde847461b16de07eb33d75ec34659)
    endif()
    FetchContent_Declare(obs_headers
      URL https://github.com/obsproject/obs-studio/archive/refs/tags/${OBS_VERSION}.tar.gz
      ${obs_hash}
      SOURCE_SUBDIR _no_cmake_)
    FetchContent_MakeAvailable(obs_headers)
    set(obs_src ${obs_headers_SOURCE_DIR})
  endif()
  # libobs headers pull in SIMDe (header-only) for SSE emulation on ARM
  FetchContent_Declare(simde
    URL https://github.com/simd-everywhere/simde/archive/refs/tags/v0.8.2.tar.gz
    URL_HASH SHA256=ed2a3268658f2f2a9b5367628a85ccd4cf9516460ed8604eed369653d49b25fb
    SOURCE_SUBDIR _no_cmake_)
  FetchContent_MakeAvailable(simde)
  if(EXISTS ${obs_src}/frontend/api/obs-frontend-api.h)
    set(obs_frontend_inc ${obs_src}/frontend/api)
  else()
    set(obs_frontend_inc ${obs_src}/UI/obs-frontend-api) # OBS < 31
  endif()

  # libobs' obs-config.h includes the build-generated obsconfig.h
  file(WRITE ${CMAKE_BINARY_DIR}/obs-config-stub/obsconfig.h
    "#pragma once\n#define OBS_RELEASE_CANDIDATE 0\n#define OBS_BETA 0\n")

  add_library(dji-goggles MODULE src/plugin.c)
  target_include_directories(dji-goggles SYSTEM PRIVATE
    ${obs_src}/libobs ${obs_frontend_inc} ${CMAKE_BINARY_DIR}/obs-config-stub ${simde_SOURCE_DIR})
  target_link_libraries(dji-goggles PRIVATE goggles_usb)
  target_compile_definitions(dji-goggles PRIVATE PLUGIN_VERSION="${PROJECT_VERSION}")
  set_target_properties(dji-goggles PROPERTIES PREFIX "")

  if(APPLE)
    set_target_properties(dji-goggles PROPERTIES
      BUNDLE TRUE
      BUNDLE_EXTENSION plugin
      MACOSX_BUNDLE_INFO_PLIST ${CMAKE_SOURCE_DIR}/cmake/Info.plist.in
      MACOSX_BUNDLE_GUI_IDENTIFIER com.github.obs-dji-goggles
      MACOSX_BUNDLE_BUNDLE_VERSION ${PROJECT_VERSION}
      MACOSX_BUNDLE_SHORT_VERSION_STRING ${PROJECT_VERSION})
    # libobs / obs-frontend-api symbols come from the OBS process.
    # Only the obs_module_* entry points are exported (keeps the static libusb private).
    target_link_options(dji-goggles PRIVATE -undefined dynamic_lookup -Wl,-no_fixup_chains
      "-Wl,-exported_symbol,_obs_module_*")
    if(CMAKE_INSTALL_PREFIX_INITIALIZED_TO_DEFAULT)
      set(CMAKE_INSTALL_PREFIX "$ENV{HOME}/Library/Application Support/obs-studio/plugins"
        CACHE PATH "" FORCE)
    endif()
    install(TARGETS dji-goggles LIBRARY DESTINATION . COMPONENT plugin)
    # Ad-hoc sign the whole bundle (Apple Silicon refuses unsigned code).
    install(CODE "execute_process(COMMAND codesign --force --sign - --timestamp=none
      \"\${CMAKE_INSTALL_PREFIX}/dji-goggles.plugin\")" COMPONENT plugin)
  elseif(WIN32)
    # Import libraries for obs.dll / obs-frontend-api.dll, generated from the
    # list of functions the plugin uses (cmake/*.def).
    find_program(DLLTOOL NAMES dlltool ${CMAKE_C_COMPILER_TARGET}-dlltool REQUIRED)
    foreach(lib obs obs-frontend-api)
      add_custom_command(OUTPUT ${CMAKE_BINARY_DIR}/lib${lib}.dll.a
        COMMAND ${DLLTOOL} -d ${CMAKE_SOURCE_DIR}/cmake/${lib}.def -D ${lib}.dll
                -l ${CMAKE_BINARY_DIR}/lib${lib}.dll.a
        DEPENDS ${CMAKE_SOURCE_DIR}/cmake/${lib}.def)
      list(APPEND obs_import_libs ${CMAKE_BINARY_DIR}/lib${lib}.dll.a)
    endforeach()
    add_custom_target(obs_import_libs DEPENDS ${obs_import_libs})
    add_dependencies(dji-goggles obs_import_libs)
    # exports only the obs_module_* entry points
    target_sources(dji-goggles PRIVATE cmake/dji-goggles.def)
    target_link_libraries(dji-goggles PRIVATE ${obs_import_libs})
    if(CMAKE_INSTALL_PREFIX_INITIALIZED_TO_DEFAULT)
      set(CMAKE_INSTALL_PREFIX "$ENV{ProgramData}/obs-studio/plugins/dji-goggles" CACHE PATH "" FORCE)
    endif()
    # COMPONENT must follow each artifact kind; a MODULE DLL is a LIBRARY artifact
    install(TARGETS dji-goggles
      LIBRARY DESTINATION bin/64bit COMPONENT plugin
      RUNTIME DESTINATION bin/64bit COMPONENT plugin)
  else()
    if(CMAKE_INSTALL_PREFIX_INITIALIZED_TO_DEFAULT)
      set(CMAKE_INSTALL_PREFIX "$ENV{HOME}/.config/obs-studio/plugins/dji-goggles"
        CACHE PATH "" FORCE)
    endif()
    install(TARGETS dji-goggles LIBRARY DESTINATION bin/64bit COMPONENT plugin)
  endif()
endif()

# ---------------------------------------------------------------- standalone app
if(BUILD_APP)
  include(cmake/x264.cmake)

  add_library(app_core STATIC app/common/stream.c app/common/convert.c)
  target_include_directories(app_core PUBLIC app/common)
  target_link_libraries(app_core PUBLIC goggles_usb x264_lib)

  set(APP_VERSION ${PROJECT_VERSION})
  if(APPLE)
    enable_language(OBJC)
    add_executable(GogglesStream MACOSX_BUNDLE app/mac/main.m app/icon/AppIcon.icns)
    set_source_files_properties(app/icon/AppIcon.icns PROPERTIES MACOSX_PACKAGE_LOCATION Resources)
    target_compile_options(GogglesStream PRIVATE -fobjc-arc)
    target_link_libraries(GogglesStream PRIVATE app_core
      "-framework AppKit" "-framework ScreenCaptureKit" "-framework CoreMedia" "-framework CoreVideo"
      "-framework CoreGraphics")
    set_target_properties(GogglesStream PROPERTIES
      OUTPUT_NAME "Goggles Stream"
      MACOSX_BUNDLE_INFO_PLIST ${CMAKE_SOURCE_DIR}/app/mac/Info.plist.in
      MACOSX_BUNDLE_GUI_IDENTIFIER io.github.aniwyhy.goggles-stream
      MACOSX_BUNDLE_BUNDLE_VERSION ${APP_VERSION}
      MACOSX_BUNDLE_SHORT_VERSION_STRING ${APP_VERSION})
    # Ad-hoc sign the whole bundle (required on Apple Silicon).
    add_custom_command(TARGET GogglesStream POST_BUILD
      COMMAND codesign --force --deep --sign - --timestamp=none "$<TARGET_BUNDLE_DIR:GogglesStream>"
      VERBATIM)
  elseif(WIN32)
    string(REPLACE "." "," APP_VERSION_COMMA "${APP_VERSION},0")
    file(WRITE ${CMAKE_BINARY_DIR}/app-version/app_version.h
      "#define APP_VERSION_COMMA ${APP_VERSION_COMMA}\n#define APP_VERSION_STR \"${APP_VERSION}\"\n")
    add_executable(GogglesStream WIN32 app/win/main.c app/win/app.rc)
    set_source_files_properties(app/win/app.rc PROPERTIES
      OBJECT_DEPENDS "${CMAKE_SOURCE_DIR}/app/win/app.manifest;${CMAKE_SOURCE_DIR}/app/win/AppIcon.ico")
    target_include_directories(GogglesStream PRIVATE ${CMAKE_BINARY_DIR}/app-version)
    target_link_options(GogglesStream PRIVATE -municode)
    target_link_libraries(GogglesStream PRIVATE app_core d3d11 dxgi comctl32 winmm gdi32 user32 advapi32 ole32 shell32)
  endif()

  if(BUILD_TESTS)
    add_executable(test_convert tests/test_convert.c)
    target_link_libraries(test_convert PRIVATE app_core)
    add_test(NAME convert COMMAND test_convert)

    # app engine end to end against simulated goggles (libusb replaced)
    add_executable(test_stream tests/test_stream.c tests/fake_goggles_usb.c app/common/stream.c
      ${USB_LINK_SOURCES})
    target_include_directories(test_stream PRIVATE app/common ${LIBUSB_INC})
    target_link_libraries(test_stream PRIVATE goggles_core x264_lib)
    add_test(NAME stream COMMAND test_stream)
    set_tests_properties(stream PROPERTIES TIMEOUT 120)
  endif()
endif()
