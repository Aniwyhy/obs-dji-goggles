# Builds x264 (static, 8-bit, 4:2:0) from a pinned source snapshot and
# exposes it as the interface target `x264_lib`. On macOS it is built once
# per architecture in CMAKE_OSX_ARCHITECTURES and merged with lipo.
#
# x86_64 builds want nasm for x264's SIMD code (several times faster). Without
# it the build falls back to plain C unless X264_REQUIRE_ASM is ON.
include(ExternalProject)

set(X264_URL https://github.com/mirror/x264/archive/b35605ace3ddf7c1a5d67a2eb553f034aef41d55.tar.gz)
set(X264_SHA256 cd71a7515b0e9a012e1ac9b1f8415bebcaf6fc97d4db32286642ac4c0fbe24f9)
option(X264_REQUIRE_ASM "Fail instead of building x86_64 x264 without nasm" OFF)

find_program(X264_MAKE NAMES make gmake REQUIRED)
find_program(X264_SH NAMES sh bash REQUIRED)
find_program(NASM_EXE nasm)

function(_add_x264 name arch out_lib out_inc)
  set(args --enable-static --disable-cli --disable-opencl --disable-avs --disable-swscale --disable-lavf
           --disable-ffms --disable-gpac --disable-lsmash --bit-depth=8 --chroma-format=420)
  set(cflags "")
  if(APPLE)
    list(APPEND args --enable-pic)
    set(cflags "-arch ${arch} -mmacosx-version-min=${CMAKE_OSX_DEPLOYMENT_TARGET}")
    list(APPEND args "--extra-ldflags=-arch ${arch}")
    if(arch STREQUAL "arm64")
      list(APPEND args --host=aarch64-apple-darwin)
    else()
      list(APPEND args --host=x86_64-apple-darwin)
    endif()
  elseif(MINGW)
    list(APPEND args --host=x86_64-w64-mingw32)
  else()
    list(APPEND args --enable-pic)
  endif()
  if(cflags)
    list(APPEND args "--extra-cflags=${cflags}")
  endif()
  if(arch MATCHES "x86_64|AMD64|x64" AND NOT NASM_EXE)
    if(X264_REQUIRE_ASM)
      message(FATAL_ERROR "nasm not found but X264_REQUIRE_ASM is ON")
    endif()
    message(WARNING "nasm not found: building ${arch} x264 without SIMD (slower)")
    list(APPEND args --disable-asm)
  endif()

  # assembler files ignore --extra-cflags; the env var reaches every clang call
  set(env ${CMAKE_COMMAND} -E env CC=${CMAKE_C_COMPILER})
  if(APPLE)
    list(APPEND env MACOSX_DEPLOYMENT_TARGET=${CMAKE_OSX_DEPLOYMENT_TARGET})
  endif()

  set(prefix ${CMAKE_BINARY_DIR}/x264-${name})
  ExternalProject_Add(${name}
    URL ${X264_URL}
    URL_HASH SHA256=${X264_SHA256}
    DOWNLOAD_EXTRACT_TIMESTAMP TRUE
    PREFIX ${CMAKE_BINARY_DIR}/x264-${name}-work
    INSTALL_DIR ${prefix}
    BUILD_IN_SOURCE TRUE
    CONFIGURE_COMMAND ${env} ${X264_SH} <SOURCE_DIR>/configure --prefix=<INSTALL_DIR> ${args}
    BUILD_COMMAND ${env} ${X264_MAKE} -j8 lib-static
    INSTALL_COMMAND ${env} ${X264_MAKE} install-lib-static
    BUILD_BYPRODUCTS ${prefix}/lib/libx264.a
    LOG_CONFIGURE TRUE
    LOG_BUILD TRUE
    LOG_OUTPUT_ON_FAILURE TRUE)
  set(${out_lib} ${prefix}/lib/libx264.a PARENT_SCOPE)
  set(${out_inc} ${prefix}/include PARENT_SCOPE)
endfunction()

if(APPLE)
  set(_archs ${CMAKE_OSX_ARCHITECTURES})
  if(NOT _archs)
    set(_archs ${CMAKE_HOST_SYSTEM_PROCESSOR})
  endif()
else()
  set(_archs ${CMAKE_SYSTEM_PROCESSOR})
endif()

set(_libs "")
set(_deps "")
foreach(arch ${_archs})
  _add_x264(x264_${arch} ${arch} lib inc)
  list(APPEND _libs ${lib})
  list(APPEND _deps x264_${arch})
  if(NOT X264_INCLUDE_DIR)
    set(X264_INCLUDE_DIR ${inc})
  endif()
endforeach()
file(MAKE_DIRECTORY ${X264_INCLUDE_DIR})

list(LENGTH _libs _n)
if(_n GREATER 1)
  set(X264_LIBRARY ${CMAKE_BINARY_DIR}/x264-universal/libx264.a)
  add_custom_command(OUTPUT ${X264_LIBRARY}
    COMMAND ${CMAKE_COMMAND} -E make_directory ${CMAKE_BINARY_DIR}/x264-universal
    COMMAND lipo -create ${_libs} -output ${X264_LIBRARY}
    DEPENDS ${_deps} ${_libs})
  add_custom_target(x264_build DEPENDS ${X264_LIBRARY})
else()
  set(X264_LIBRARY ${_libs})
  add_custom_target(x264_build DEPENDS ${_deps})
endif()

add_library(x264_lib INTERFACE)
add_dependencies(x264_lib x264_build)
target_include_directories(x264_lib SYSTEM INTERFACE ${X264_INCLUDE_DIR})
target_link_libraries(x264_lib INTERFACE ${X264_LIBRARY} Threads::Threads)
if(UNIX AND NOT APPLE)
  target_link_libraries(x264_lib INTERFACE m dl)
endif()
