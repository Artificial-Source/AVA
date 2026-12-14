# CTest sorts by saved seconds, then records (runs * seconds + elapsed)/(runs + 1)
# on success. Keep the seconds but give the old sample zero weight, so the next
# successful run replaces the estimate. Do this once at configure for old trees,
# then only when CTest has published new results. Listings also run post hooks.
function(ava_use_latest_test_times history)
  if(IS_SYMLINK "${history}")
    return()
  endif()
  get_property(role GLOBAL PROPERTY CMAKE_ROLE)
  if(role STREQUAL "CTEST")
    if(EXISTS "${history}")
      file(SHA256 "${history}" before)
    endif()
    list(APPEND CTEST_CUSTOM_POST_TEST
      "\"@CMAKE_COMMAND@\" -Dava_previous_costs=${before} -P \"${CMAKE_CURRENT_LIST_FILE}\"")
    set(CTEST_CUSTOM_POST_TEST "${CTEST_CUSTOM_POST_TEST}" PARENT_SCOPE)
    return()
  endif()

  if(NOT EXISTS "${history}")
    return()
  endif()
  file(READ "${history}" saved)
  string(SHA256 digest "${saved}")
  string(FIND "${saved}" "---\n" boundary)
  if(digest STREQUAL ava_previous_costs OR boundary EQUAL -1)
    return()
  endif()

  # Only touch AVA's sample counts. Preserve filtered tests' estimates and
  # CTest's list of previous failures, which take precedence over cost.
  string(SUBSTRING "${saved}" 0 ${boundary} costs)
  string(REGEX REPLACE "(^|\n)(ava_[A-Za-z0-9_.-]+) [1-9][0-9]* " "\\1\\2 0 " latest "${costs}")
  if(latest STREQUAL costs)
    return()
  endif()
  string(SUBSTRING "${saved}" ${boundary} -1 failures)
  string(RANDOM LENGTH 16 suffix)
  file(WRITE "${history}.${suffix}" "${latest}${failures}")
  file(RENAME "${history}.${suffix}" "${history}" RESULT error)
  if(error)
    file(REMOVE "${history}.${suffix}")
    message(WARNING "Using CTest's averaged durations: ${error}")
  endif()
endfunction()

ava_use_latest_test_times("${CMAKE_CURRENT_LIST_DIR}/Testing/Temporary/CTestCostData.txt")
