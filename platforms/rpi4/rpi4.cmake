# Nookery-Pi4: build hooks for Raspberry Pi 4 (Broadcom V3D 4.2, Mesa V3DV).
#
# Only active when passed explicitly at configure time:
#   cmake ... -DCMAKE_PROJECT_acgc_INCLUDE=<repo>/platforms/rpi4/rpi4.cmake
# Upstream builds (desktop, Switch, Android, iOS) never include this file.
#
# What it does: builds Dawn from source (AURORA_DAWN_PROVIDER=vendor) at Aurora's pinned
# commit, with dawn-v3dv-quirk.patch applied. Without the patch the prebuilt Dawn rejects
# V3DV and Aurora falls back to the Null backend (black screen).
# Runtime opt-out (restores stock Dawn behaviour): ACNATIVE_NO_V3DV_QUIRK=1

include_guard(GLOBAL)

set(_rpi4_dir "${CMAKE_CURRENT_LIST_DIR}")
set(_rpi4_dawn_ref_patched "1155e0ed531126f33a1279afa029349651ca1c93")

include("${_rpi4_dir}/../../extern/aurora/cmake/AuroraDependencyVersions.cmake")
if (NOT AURORA_DAWN_REF STREQUAL _rpi4_dawn_ref_patched)
  message(FATAL_ERROR
    "rpi4: Aurora now pins Dawn ${AURORA_DAWN_REF}, but dawn-v3dv-quirk.patch targets "
    "${_rpi4_dawn_ref_patched}. Rebase the patch before building.")
endif ()

set(AURORA_DAWN_PROVIDER "vendor" CACHE STRING "rpi4: Dawn from source (V3DV quirk)" FORCE)
set(DAWN_USE_X11 ON CACHE BOOL "" FORCE)
set(DAWN_ENABLE_DESKTOP_GL OFF CACHE BOOL "" FORCE)
set(DAWN_ENABLE_OPENGLES ON CACHE BOOL "" FORCE)
# protobuf is only for Tint's IR binary format (tests/fuzzers) and needs a host protoc.
set(DAWN_BUILD_PROTOBUF OFF CACHE BOOL "" FORCE)
set(TINT_BUILD_IR_BINARY OFF CACHE BOOL "" FORCE)
set(DAWN_USE_GLFW OFF CACHE BOOL "" FORCE)

# First FetchContent_Declare of a name wins: Aurora's own declaration of `dawn` is ignored.
include(FetchContent)
FetchContent_Declare(dawn
  URL "https://github.com/encounter/dawn/archive/${_rpi4_dawn_ref_patched}.tar.gz"
  DOWNLOAD_EXTRACT_TIMESTAMP FALSE
  EXCLUDE_FROM_ALL
  PATCH_COMMAND "${CMAKE_COMMAND}" -DPATCH_FILE=${_rpi4_dir}/dawn-v3dv-quirk.patch
                -P "${_rpi4_dir}/apply_patch.cmake"
)
message(STATUS "rpi4: Dawn from source with V3DV quirk patch (opt-out: ACNATIVE_NO_V3DV_QUIRK=1)")

# Benchmark harness (runtime opt-in: ACNATIVE_BENCH=<prefix>; see rpi4_bench.cpp). Attached with ld --wrap
# once the acgc target exists, so no upstream source changes.
function(_rpi4_attach_bench)
  if (NOT TARGET acgc)
    message(FATAL_ERROR "rpi4: target acgc not found, cannot attach the benchmark harness")
  endif ()
  target_sources(acgc PRIVATE "${_rpi4_dir}/rpi4_bench.cpp")
  target_link_options(acgc PRIVATE
    "LINKER:--wrap=ac_aurora_begin_frame"
    "LINKER:--wrap=ac_aurora_end_frame"
    "LINKER:--wrap=aurora_end_frame"
    "LINKER:--wrap=SDL_OpenAudioDeviceStream"
    "LINKER:--wrap=PADRead")
  message(STATUS "rpi4: benchmark harness attached (ACNATIVE_BENCH=<prefix> to enable)")
endfunction()
cmake_language(DEFER DIRECTORY "${CMAKE_SOURCE_DIR}" CALL _rpi4_attach_bench)
