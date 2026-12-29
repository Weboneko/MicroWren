cmake_minimum_required(VERSION 3.16)

project(MicroWren
  VERSION 0.1.0
  DESCRIPTION "Diabolically optimized pure-C99 gradually-typed Wren 0.4 Register VM for 32-bit MCUs"
  LANGUAGES C
)

# ---------------------------------------------------------------------------
# Build & feature options
# ---------------------------------------------------------------------------
set(MW_VALUE_BITS 32 CACHE STRING "Value width in bits: 32 (arena-tagged) or 64 (NaN-boxed double)")
set_property(CACHE MW_VALUE_BITS PROPERTY STRINGS 32 64)

set(MW_DISPATCH_MODE "" CACHE STRING "Override VM dispatch mode: 0=SWITCH, 1=GOTO, 2=TAILCALL (empty=auto)")

option(MW_OPT_FLOAT64 "Use 64-bit double for boxed numbers in 32-bit mode" OFF)
option(MW_OPT_GRADUAL_TYPES "Include gradual static types (#!strict, Int/U32/Float/T?)" ON)
option(MW_OPT_STRUCTS "Include unboxed value structs" ON)
option(MW_OPT_TYPED_LISTS "Include typed homogeneous collections (List<T>)" ON)
option(MW_OPT_COMPILER "Include on-target single-pass register compiler" ON)
option(MW_OPT_COMPILER_PEEP "Include on-target compiler peephole optimizations" ON)
option(MW_OPT_MWB_VERIFY "Include linear-time .mwb bytecode verifier" ON)
option(MW_OPT_FIBERS "Include Wren Fiber coroutine support" ON)
option(MW_OPT_BYTEBUFFER "Include MCU ByteBuffer core class" ON)
option(MW_OPT_META "Include Wren Meta module (requires MW_OPT_COMPILER)" ON)
option(MW_OPT_RANDOM "Include Wren Random module" ON)
option(MW_OPT_NUM_MATH "Include transcendental libm math methods" ON)
option(MW_OPT_DEBUG_NAMES "Include debug line info and stack trace names" ON)
option(MW_STRESS_GC "Trigger full compacting GC with forced relocation on every allocation" OFF)
option(MW_OPT_OOM_INJECT "Enable deterministic allocation-countdown OOM injector" OFF)

option(MW_ENABLE_TESTS "Build unit and conformance tests" ON)
option(MW_ENABLE_SANITIZERS "Enable ASan and UBSan (Clang/GCC host builds)" OFF)
option(MW_WARNINGS_AS_ERRORS "Treat compiler warnings as errors" ON)

if(MW_VALUE_BITS EQUAL 64)
  set(MW_OPT_FLOAT64 ON CACHE BOOL "Forced ON for 64-bit value mode" FORCE)
endif()

if(NOT MW_OPT_COMPILER)
  set(MW_OPT_META OFF CACHE BOOL "Requires MW_OPT_COMPILER" FORCE)
endif()

if(NOT MW_OPT_GRADUAL_TYPES)
  set(MW_OPT_STRUCTS OFF CACHE BOOL "Requires MW_OPT_GRADUAL_TYPES" FORCE)
  set(MW_OPT_TYPED_LISTS OFF CACHE BOOL "Requires MW_OPT_GRADUAL_TYPES" FORCE)
endif()

# ---------------------------------------------------------------------------
# Library target
# ---------------------------------------------------------------------------
set(MWREN_SOURCES
  src/vm/mw_version.c
  src/core/mw_rom0.c
  src/mem/mw_arena.c
  src/mem/mw_gc.c
  src/vm/mw_obj.c
  src/vm/mw_vm.c
  src/vm/mw_mwb_load.c
  src/core/mw_fiber.c
  src/core/mw_core_ext.c
  src/core/mw_core.c
  src/vm/mw_api.c
)

if(MW_OPT_COMPILER)
  list(APPEND MWREN_SOURCES
    src/compiler/mw_lexer.c
    src/compiler/mw_compiler.c
    src/compiler/mw_mwb_emit.c
  )
endif()

add_library(mwren STATIC ${MWREN_SOURCES})

target_include_directories(mwren
  PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    $<INSTALL_INTERFACE:include>
  PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src
)

set_target_properties(mwren PROPERTIES
  C_STANDARD 99
  C_STANDARD_REQUIRED ON
  C_EXTENSIONS OFF
)

target_compile_definitions(mwren
  PUBLIC
    MW_VALUE_BITS=${MW_VALUE_BITS}
    MW_OPT_FLOAT64=$<BOOL:${MW_OPT_FLOAT64}>
    MW_OPT_GRADUAL_TYPES=$<BOOL:${MW_OPT_GRADUAL_TYPES}>
    MW_OPT_STRUCTS=$<BOOL:${MW_OPT_STRUCTS}>
    MW_OPT_TYPED_LISTS=$<BOOL:${MW_OPT_TYPED_LISTS}>
    MW_OPT_COMPILER=$<BOOL:${MW_OPT_COMPILER}>
    MW_OPT_COMPILER_PEEP=$<BOOL:${MW_OPT_COMPILER_PEEP}>
    MW_OPT_MWB_VERIFY=$<BOOL:${MW_OPT_MWB_VERIFY}>
    MW_OPT_FIBERS=$<BOOL:${MW_OPT_FIBERS}>
    MW_OPT_BYTEBUFFER=$<BOOL:${MW_OPT_BYTEBUFFER}>
    MW_OPT_META=$<BOOL:${MW_OPT_META}>
    MW_OPT_RANDOM=$<BOOL:${MW_OPT_RANDOM}>
    MW_OPT_NUM_MATH=$<BOOL:${MW_OPT_NUM_MATH}>
    MW_OPT_DEBUG_NAMES=$<BOOL:${MW_OPT_DEBUG_NAMES}>
    MW_STRESS_GC=$<BOOL:${MW_STRESS_GC}>
    MW_OPT_OOM_INJECT=$<BOOL:${MW_OPT_OOM_INJECT}>
)

if(NOT "${MW_DISPATCH_MODE}" STREQUAL "")
  target_compile_definitions(mwren PUBLIC MW_DISPATCH_MODE=${MW_DISPATCH_MODE})
endif()

# Link libm on Unix-like systems when needed
if(UNIX AND NOT APPLE)
  target_link_libraries(mwren PUBLIC m)
endif()

# ---------------------------------------------------------------------------
# Strict compiler flags & sanitizers
# ---------------------------------------------------------------------------
function(mw_apply_compile_options target_name)
  if(MSVC)
    target_compile_options(${target_name} PRIVATE /W4)
    if(MW_WARNINGS_AS_ERRORS)
      target_compile_options(${target_name} PRIVATE /WX)
    endif()
  else()
    target_compile_options(${target_name} PRIVATE
      -Wall
      -Wextra
      -Wpedantic
      -Wconversion
      -Wsign-conversion
      -Wshadow
      -Wstrict-prototypes
      -Wmissing-prototypes
      -Wundef
    )
    if(NOT MW_OPT_FLOAT64)
      target_compile_options(${target_name} PRIVATE -Wdouble-promotion)
    endif()
    if(MW_WARNINGS_AS_ERRORS)
      target_compile_options(${target_name} PRIVATE -Werror)
    endif()
    if(MW_ENABLE_SANITIZERS)
      target_compile_options(${target_name} PRIVATE -fsanitize=address,undefined -fno-omit-frame-pointer)
      target_link_options(${target_name} PRIVATE -fsanitize=address,undefined)
    endif()
  endif()
endfunction()

mw_apply_compile_options(mwren)

# ---------------------------------------------------------------------------
# Helper to register unit tests
# ---------------------------------------------------------------------------
function(mw_add_unit_test test_name test_src)
  add_executable(${test_name} ${test_src})
  target_link_libraries(${test_name} PRIVATE mwren)
  target_include_directories(${test_name} PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src
    ${CMAKE_CURRENT_SOURCE_DIR}/tests/unit
  )
  set_target_properties(${test_name} PROPERTIES
    C_STANDARD 99
    C_STANDARD_REQUIRED ON
    C_EXTENSIONS OFF
  )
  mw_apply_compile_options(${test_name})
  add_test(NAME ${test_name} COMMAND ${test_name})
endfunction()

# ---------------------------------------------------------------------------
# Tests
# ---------------------------------------------------------------------------
if(MW_ENABLE_TESTS)
  enable_testing()
  mw_add_unit_test(test_smoke tests/unit/test_smoke.c)
  mw_add_unit_test(test_value tests/unit/test_value.c)
  mw_add_unit_test(test_arena_gc tests/unit/test_arena_gc.c)
  mw_add_unit_test(test_oom tests/unit/test_oom.c)
  mw_add_unit_test(test_vm tests/unit/test_vm.c)
  mw_add_unit_test(test_core_api tests/unit/test_core_api.c)
  mw_add_unit_test(test_compiler tests/unit/test_compiler.c)
  mw_add_unit_test(test_mwb_verifier tests/unit/test_mwb_verifier.c)
  mw_add_unit_test(test_embedding_api tests/unit/test_embedding_api.c)
endif()

# ---------------------------------------------------------------------------
# CLI runner & Host Optimizing AOT Compiler (mwren-cc)
# ---------------------------------------------------------------------------
add_executable(mwren-cli tools/mwren-cli/main.c)
target_link_libraries(mwren-cli PRIVATE mwren)
set_target_properties(mwren-cli PROPERTIES
  C_STANDARD 99
  C_STANDARD_REQUIRED ON
  C_EXTENSIONS OFF
)
mw_apply_compile_options(mwren-cli)

if(MW_OPT_COMPILER)
  add_executable(mwren-cc
    tools/mwren-cc/main.c
    tools/mwren-cc/mw_opt.c
  )
  target_link_libraries(mwren-cc PRIVATE mwren)
  target_include_directories(mwren-cc PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src
    ${CMAKE_CURRENT_SOURCE_DIR}/tools/mwren-cc
  )
  set_target_properties(mwren-cc PROPERTIES
    C_STANDARD 99
    C_STANDARD_REQUIRED ON
    C_EXTENSIONS OFF
  )
  mw_apply_compile_options(mwren-cc)

  if(MW_ENABLE_TESTS AND MW_OPT_GRADUAL_TYPES AND MW_OPT_STRUCTS AND MW_OPT_TYPED_LISTS)
    find_package(Python3 COMPONENTS Interpreter QUIET)
    if(Python3_Interpreter_FOUND)
      add_test(
        NAME test_typed_and_mwb
        COMMAND ${Python3_EXECUTABLE}
          ${CMAKE_CURRENT_SOURCE_DIR}/tests/typed/run_typed_tests.py
          $<TARGET_FILE:mwren-cli>
          $<TARGET_FILE:mwren-cc>
          ${CMAKE_CURRENT_SOURCE_DIR}
      )
    endif()
  endif()
endif()
