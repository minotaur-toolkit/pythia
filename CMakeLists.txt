cmake_minimum_required(VERSION 3.20)
project(pythia LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release)
endif()
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin)

# LLVM, built with the RISC-V target. Point LLVM_DIR at <build>/lib/cmake/llvm.
find_package(LLVM REQUIRED CONFIG)
message(STATUS "Using LLVM ${LLVM_PACKAGE_VERSION} from ${LLVM_DIR}")
if(NOT "RISCV" IN_LIST LLVM_TARGETS_TO_BUILD)
  message(FATAL_ERROR "This LLVM was built without the RISC-V target")
endif()
separate_arguments(LLVM_DEFINITIONS_LIST NATIVE_COMMAND ${LLVM_DEFINITIONS})
add_definitions(${LLVM_DEFINITIONS_LIST})
include_directories(SYSTEM ${LLVM_INCLUDE_DIRS})
if(NOT LLVM_ENABLE_RTTI)
  add_compile_options(-fno-rtti)
endif()
llvm_map_components_to_libnames(PYTHIA_LLVM_LIBS
  RISCV MIRParser CodeGen Target MC Core Support TargetParser)

# Z3. Point Z3_ROOT at a directory with include/z3++.h and lib/libz3.so.
find_path(Z3_INCLUDE_DIR z3++.h HINTS ${Z3_ROOT}/include REQUIRED)
find_library(Z3_LIBRARY NAMES z3 HINTS ${Z3_ROOT}/lib ${Z3_ROOT}/bin REQUIRED)
message(STATUS "Using Z3 ${Z3_LIBRARY}")

add_compile_options(-Wall -Wextra -Wno-unused-parameter)

add_library(pythia-core STATIC
  lib/Expr.cpp
  lib/Harvest.cpp
  lib/Pythia.cpp
  lib/Semantics.cpp
  lib/Synth.cpp
  lib/Target.cpp
  lib/Verifier.cpp)
target_include_directories(pythia-core PUBLIC include)
target_include_directories(pythia-core SYSTEM PRIVATE ${Z3_INCLUDE_DIR})
target_link_libraries(pythia-core PUBLIC ${PYTHIA_LLVM_LIBS} PRIVATE ${Z3_LIBRARY})

add_executable(pythia tools/pythia/pythia.cpp)
target_link_libraries(pythia PRIVATE pythia-core)

add_executable(pythia-selftest unittests/SelfTest.cpp)
target_link_libraries(pythia-selftest PRIVATE pythia-core)

# Tests: `ninja check` runs the self-test and the lit suite in test/.
set(PYTHIA_LIT ${LLVM_TOOLS_BINARY_DIR}/llvm-lit CACHE FILEPATH "lit executable")
configure_file(test/lit.site.cfg.py.in test/lit.site.cfg.py @ONLY)
add_custom_target(check
  COMMAND pythia-selftest
  COMMAND ${PYTHIA_LIT} -sv ${CMAKE_BINARY_DIR}/test
  DEPENDS pythia pythia-selftest
  USES_TERMINAL)
