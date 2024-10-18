cmake_minimum_required(VERSION 3.28)
project(fedsql LANGUAGES CXX)
set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS ON)  # __int128
find_package(Threads REQUIRED)

# Set DUCKDB_DIR, PG_INCLUDE and PG_LIB in the environment (see README).
find_path(DUCKDB_INC duckdb.h HINTS $ENV{DUCKDB_INCLUDE_DIR} $ENV{DUCKDB_DIR} REQUIRED)
find_library(DUCKDB_LIB duckdb HINTS $ENV{DUCKDB_LIB_DIR} $ENV{DUCKDB_DIR} REQUIRED)
find_path(PQ_INC libpq-fe.h HINTS $ENV{PG_INCLUDE} REQUIRED NO_CMAKE_SYSTEM_PATH)
find_library(PQ_LIB pq HINTS $ENV{PG_LIB} REQUIRED NO_CMAKE_SYSTEM_PATH)

add_compile_options(-Wall -Wextra -Wconversion)
add_library(core STATIC src/catalog/duck.cpp src/catalog/catalog.cpp src/planner/planner.cpp
  src/executor/pg_source.cpp src/executor/coordinator.cpp)
target_include_directories(core PUBLIC src)
target_include_directories(core SYSTEM PUBLIC ${DUCKDB_INC} ${PQ_INC})
target_link_libraries(core PUBLIC ${DUCKDB_LIB} ${PQ_LIB} Threads::Threads)

# Link net_meter.cpp into each libpq client so it can count bytes in send() and recv().
add_executable(fedsql src/main.cpp src/executor/net_meter.cpp)
target_link_libraries(fedsql PRIVATE core)
add_executable(fedsql_bench bench/bench.cpp src/executor/net_meter.cpp)
target_link_libraries(fedsql_bench PRIVATE core)
add_executable(generate fixtures/generate.cpp src/catalog/duck.cpp src/catalog/catalog.cpp)
target_include_directories(generate PRIVATE src)
target_include_directories(generate SYSTEM PRIVATE ${DUCKDB_INC})
target_link_libraries(generate PRIVATE ${DUCKDB_LIB})
add_executable(reference fixtures/reference.cpp)  # shares no code with the planner or executor

enable_testing()
add_executable(fedsql_tests tests/tests.cpp src/executor/net_meter.cpp)
target_link_libraries(fedsql_tests PRIVATE core)
set(PG_STATE ${CMAKE_BINARY_DIR}/pg)
add_test(NAME pg_start COMMAND ${CMAKE_SOURCE_DIR}/infra/pg.sh start ${PG_STATE})
add_test(NAME pg_stop COMMAND ${CMAKE_SOURCE_DIR}/infra/pg.sh stop ${PG_STATE})
set_tests_properties(pg_start PROPERTIES FIXTURES_SETUP pg)
set_tests_properties(pg_stop PROPERTIES FIXTURES_CLEANUP pg)
file(STRINGS tests/tests.cpp cases REGEX "^TEST\\(")
foreach(line IN LISTS cases)
  string(REGEX REPLACE "^TEST\\(([A-Za-z0-9_]+)\\).*" "\\1" name "${line}")
  add_test(NAME ${name} COMMAND fedsql_tests ${name})
  # A stale binary can exit 0 without running this test. Check its name in the output too.
  set_tests_properties(${name} PROPERTIES FIXTURES_REQUIRED pg
    PASS_REGULAR_EXPRESSION "ok ${name}\n" FAIL_REGULAR_EXPRESSION "FAIL;Sanitizer;runtime error" ENVIRONMENT
    "FEDSQL_PG=${PG_STATE};FEDSQL_BIN=${CMAKE_BINARY_DIR};FEDSQL_ROOT=${CMAKE_SOURCE_DIR}")
endforeach()
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS tests/tests.cpp)
set_tests_properties(P2_03_P2_05_bench_logs_decisions_first_and_report_regenerates PROPERTIES TIMEOUT 300 COST 1000)
