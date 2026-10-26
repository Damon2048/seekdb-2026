# Match the module metadata read from unittest/<module>/BUILD.bazel.
configure_file(run_tests.sh run_tests.sh COPYONLY)
set(pretest_targets)
foreach(module IN LISTS SEEKDB_PRETEST_MODULES)
  string(TOUPPER "${module}" module_upper)
  set(prefix "SEEKDB_PRETEST_${module_upper}")
  set(target "${${prefix}_TARGET}")
  file(GLOB_RECURSE sources CONFIGURE_DEPENDS "${module}/*.cpp")
  add_executable(${target} all_tests_main.cpp ${sources})
  target_link_libraries(${target} PRIVATE oceanbase gtest gmock)
  target_include_directories(${target} PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}" "${CMAKE_CURRENT_SOURCE_DIR}/${module}")
  set_target_properties(${target} PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/${module}")
  math(EXPR last_shard "${${prefix}_SHARD_COUNT} - 1")
  foreach(shard RANGE ${last_shard})
    add_test(NAME "${target}_shard_${shard}" COMMAND ${target})
    set_tests_properties("${target}_shard_${shard}" PROPERTIES
      ENVIRONMENT "GTEST_TOTAL_SHARDS=${${prefix}_SHARD_COUNT};GTEST_SHARD_INDEX=${shard}"
      TIMEOUT 300)
  endforeach()
  list(APPEND pretest_targets ${target})
endforeach()
add_custom_target(pretest DEPENDS ${pretest_targets})
