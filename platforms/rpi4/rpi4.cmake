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
        COMMAND "${CMAKE_COMMAND}" -DPATCH_FILE=${_rpi4_dir}/dawn-khr-display.patch
                -P "${_rpi4_dir}/apply_patch.cmake"
        COMMAND "${CMAKE_COMMAND}" -DPATCH_FILE=${_rpi4_dir}/dawn-heap-spare.patch
                -P "${_rpi4_dir}/apply_patch.cmake"
)
message(STATUS "rpi4: Dawn from source with V3DV quirk patch (opt-out: ACNATIVE_NO_V3DV_QUIRK=1)")
# dawn-khr-display.patch: wgpu::SurfaceSourceVulkanDisplay (VK_KHR_display, no window system), used
# by aurora-kms.patch when SDL runs on KMSDRM. Under X11 nothing changes (opt-out: launch under X,
# ACNATIVE_NO_KMS=1 in the launcher).
# dawn-heap-spare.patch: on V3DV a background thread keeps one spare memory heap of the buddy block size
# (8 MiB), so HD texture streaming never pays the ~8 ms vkAllocateMemory in-frame
# (opt-out: ACNATIVE_NO_HEAP_SPARE=1).

# Benchmark harness (runtime opt-in: ACNATIVE_BENCH=<prefix>; see rpi4_bench.cpp). Attached with ld --wrap
# once the acgc target exists, so no upstream source changes. rpi4_pacing.cpp (same hooks): on KMS with
# vsync, skips the game's software frame limiter while the limit equals the display refresh, so the
# vblank is the only clock (opt-out: ACNATIVE_NO_VSYNC_PACE=1).
function(_rpi4_attach_bench)
  if (NOT TARGET acgc)
    message(FATAL_ERROR "rpi4: target acgc not found, cannot attach the benchmark harness")
  endif ()
  target_sources(acgc PRIVATE "${_rpi4_dir}/rpi4_bench.cpp" "${_rpi4_dir}/rpi4_pacing.cpp")
  target_link_options(acgc PRIVATE
    "LINKER:--wrap=ac_aurora_begin_frame"
    "LINKER:--wrap=ac_aurora_end_frame"
    "LINKER:--wrap=aurora_end_frame"
    "LINKER:--wrap=SDL_OpenAudioDeviceStream"
    "LINKER:--wrap=PADRead"
    "LINKER:--wrap=aurora_initialize"
    "LINKER:--wrap=aurora_enable_vsync")
  message(STATUS "rpi4: benchmark harness attached (ACNATIVE_BENCH=<prefix> to enable)")
  message(STATUS "rpi4: vblank pacing on KMS (opt-out: ACNATIVE_NO_VSYNC_PACE=1)")
endfunction()
cmake_language(DEFER DIRECTORY "${CMAKE_SOURCE_DIR}" CALL _rpi4_attach_bench)

# Aurora changes (aurora-present.patch): the patched copies live in the build tree and replace the
# originals only in this build's aurora targets, so extern/aurora stays untouched and upstream builds
# from the same checkout are unaffected. Runtime opt-outs: ACNATIVE_NO_IMGUI_SKIP=1,
# ACNATIVE_NO_RESAMPLE_SKIP=1.
# aurora-kms.patch: on SDL "kmsdrm" the window is created as a Vulkan window and the surface goes
# straight to the display (VK_KHR_display) instead of through Xorg.
# aurora-depth-discard.patch: the EFB depth store is dropped when nothing reads it after the pass
# (end of frame, or a copy that clears the whole depth). Opt-out: ACNATIVE_NO_DEPTH_DISCARD=1.
# aurora-direct-present.patch: on KMS, with a 1:1 present, the frame's last EFB pass renders into the
# swapchain image and the present blit is skipped. Opt-out: ACNATIVE_NO_DIRECT_PRESENT=1.
# aurora-tevreg-prewrap.patch: TEV registers still holding their uniform value are passed already wrapped to
# 8 bits (tev_overflow), computed once on the CPU instead of in every fragment. Opt-out: ACNATIVE_NO_TEVREG_PREWRAP=1.
# aurora-tev-clamp-elide.patch: TEV stage clamps whose result is provably in [0, 1] are left out, and the alpha
# compare skips the round to integer (same pass/fail). Exact. Opt-out: ACNATIVE_NO_TEV_CLAMP_ELIDE=1.
# aurora-tev-tex-unit.patch: texture samples (all unorm, or raw depth) count as [0, 1] for that elision
# (opt-out: ACNATIVE_NO_TEX_UNIT=1), and the alpha compare tests the raw alpha against a float threshold found on
# the CPU, without the clamp and the * 255 (same pass/fail; opt-out: ACNATIVE_NO_ACMP_THRESHOLD=1).
# aurora-fog-draw.patch: draws whose whole geometry is provably nearer than the linear fog start (checked on the CPU
# against the vertices) use a pipeline variant without the fog math. Opt-out: ACNATIVE_NO_FOG_DRAW=1.
set(_rpi4_aurora_patches "${_rpi4_dir}/aurora-present.patch" "${_rpi4_dir}/aurora-kms.patch"
    "${_rpi4_dir}/aurora-depth-discard.patch" "${_rpi4_dir}/aurora-direct-present.patch"
    "${_rpi4_dir}/aurora-tevreg-prewrap.patch" "${_rpi4_dir}/aurora-tev-clamp-elide.patch"
    "${_rpi4_dir}/aurora-tev-tex-unit.patch" "${_rpi4_dir}/aurora-fog-draw.patch")
set(_rpi4_aurora_files "aurora_core:lib/imgui.cpp" "aurora_gx:lib/gfx/recording.cpp"
    "aurora_core:lib/window.cpp" "aurora_core:lib/dawn/BackendBinding.cpp"
    "aurora_gx:lib/gfx/encoding.cpp" "aurora_gx:lib/gfx/present_target.cpp" "aurora_core:lib/rmlui.cpp"
    "aurora_gx:lib/gx/shader.cpp" "aurora_gx:lib/gx/shader_info.cpp"
    "aurora_gx:lib/gx/command_processor.cpp")
function(_rpi4_patch_aurora)
  set(_aurora "${CMAKE_SOURCE_DIR}/extern/aurora")
  set(_out "${CMAKE_BINARY_DIR}/rpi4_aurora")
  file(REMOVE_RECURSE "${_out}")
  set(_deps ${_rpi4_aurora_patches})
  foreach (_entry IN LISTS _rpi4_aurora_files)
    string(REPLACE ":" ";" _entry "${_entry}")
    list(GET _entry 1 _rel)
    get_filename_component(_reldir "${_rel}" DIRECTORY)
    file(COPY "${_aurora}/${_rel}" DESTINATION "${_out}/${_reldir}")
    list(APPEND _deps "${_aurora}/${_rel}")
  endforeach ()
  find_program(PATCH_EXE patch REQUIRED)
  foreach (_patch IN LISTS _rpi4_aurora_patches)
    execute_process(COMMAND "${PATCH_EXE}" -p1 -N -s -d "${_out}" -i "${_patch}" RESULT_VARIABLE _res)
    if (NOT _res EQUAL 0)
      message(FATAL_ERROR "rpi4: ${_patch} no longer applies to extern/aurora. Rebase it.")
    endif ()
  endforeach ()
  # Re-run configure when the patch or the upstream originals change.
  set_property(DIRECTORY "${CMAKE_SOURCE_DIR}" APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${_deps})
  foreach (_entry IN LISTS _rpi4_aurora_files)
    string(REPLACE ":" ";" _entry "${_entry}")
    list(GET _entry 0 _target)
    list(GET _entry 1 _rel)
    get_filename_component(_reldir "${_rel}" DIRECTORY)
    get_target_property(_srcs ${_target} SOURCES)
    list(FIND _srcs "${_rel}" _idx)
    if (_idx EQUAL -1)
      message(FATAL_ERROR "rpi4: ${_rel} not found in ${_target}")
    endif ()
    list(REMOVE_AT _srcs ${_idx})
    list(INSERT _srcs ${_idx} "${_out}/${_rel}")
    set_property(TARGET ${_target} PROPERTY SOURCES "${_srcs}")
    # Quoted includes of the copy resolve against the original file's directory.
    set_source_files_properties("${_out}/${_rel}" TARGET_DIRECTORY ${_target}
                                PROPERTIES COMPILE_OPTIONS "-iquote;${_aurora}/${_reldir}")
  endforeach ()
  message(STATUS "rpi4: Aurora present patch (opt-out: ACNATIVE_NO_IMGUI_SKIP=1, ACNATIVE_NO_RESAMPLE_SKIP=1)")
  message(STATUS "rpi4: EFB depth store discard (opt-out: ACNATIVE_NO_DEPTH_DISCARD=1)")
  message(STATUS "rpi4: direct present on KMS (opt-out: ACNATIVE_NO_DIRECT_PRESENT=1)")
  message(STATUS "rpi4: TEV register pre-wrap (opt-out: ACNATIVE_NO_TEVREG_PREWRAP=1)")
endfunction()
cmake_language(DEFER DIRECTORY "${CMAKE_SOURCE_DIR}" CALL _rpi4_patch_aurora)
