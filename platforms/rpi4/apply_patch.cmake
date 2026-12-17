# Idempotent `patch -p1` for FetchContent PATCH_COMMAND (runs in the extracted source dir).
find_program(PATCH_EXE patch REQUIRED)
execute_process(COMMAND "${PATCH_EXE}" -p1 -R --dry-run -s -f -i "${PATCH_FILE}"
                RESULT_VARIABLE _already OUTPUT_QUIET ERROR_QUIET)
if (_already EQUAL 0)
  message(STATUS "rpi4: ${PATCH_FILE} already applied")
  return()
endif ()
execute_process(COMMAND "${PATCH_EXE}" -p1 -N -i "${PATCH_FILE}" RESULT_VARIABLE _res)
if (NOT _res EQUAL 0)
  message(FATAL_ERROR "rpi4: failed to apply ${PATCH_FILE}")
endif ()
