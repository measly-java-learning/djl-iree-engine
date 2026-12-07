cmake_minimum_required(VERSION 3.22)
project(iree_djl LANGUAGES C CXX)

# IREE's headers require C++17+; state the standard ourselves because no
# package config supplies INTERFACE_COMPILE_FEATURES. Do not delete.
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)

list(APPEND CMAKE_MODULE_PATH "${CMAKE_CURRENT_LIST_DIR}/cmake")

# IreeRuntimePin.cmake (published by iree-runtime-dist) only sets the
# hash-pinned URL/SHA256 variables for each variant/platform -- it does not
# itself fetch anything or call find_package(). We do that here: fetch the
# tarball via FetchContent (which re-verifies the SHA-256 on every build),
# then point find_package() at the extracted prefix.
include(IreeRuntimePin)

# Platform identity, derived from the build host (WIN32 before the processor,
# because MSVC's CMAKE_SYSTEM_PROCESSOR is AMD64, which would otherwise win).
# A CACHE variable rather than a plain set(): on a Linux box,
#   cmake -DIREE_DJL_PLATFORM=windows-x86_64
# resolves the Windows pin row and fetches/verifies the tarball with no Windows
# machine involved — the host-test seam.
if(WIN32)
  set(_IREE_DJL_PLATFORM_DEFAULT "windows-x86_64")
elseif(CMAKE_SYSTEM_PROCESSOR MATCHES "^(aarch64|arm64|ARM64)$")
  set(_IREE_DJL_PLATFORM_DEFAULT "linux-aarch64")
elseif(CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|amd64|AMD64)$")
  set(_IREE_DJL_PLATFORM_DEFAULT "linux-x86_64")
else()
  message(FATAL_ERROR "djl-iree-engine: unsupported processor '${CMAKE_SYSTEM_PROCESSOR}'")
endif()
set(IREE_DJL_PLATFORM "${_IREE_DJL_PLATFORM_DEFAULT}" CACHE STRING
    "Platform identity: linux-x86_64 | linux-aarch64 | windows-x86_64")

# The pinned Windows runtime is /MT (its BUILDINFO records crt=MT). Match it:
# a /MD consumer linking a /MT prefix is NOT reliably caught at link time
# (measured upstream: no LNK2005, not even an LNK4098) and corrupts at runtime
# — two CRTs, two heaps. Static linkage also means end users need no VC++
# redistributable.
if(WIN32)
  set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded" CACHE STRING
      "Static CRT: ship without a VC++ redist")
endif()

# The sanitizer switches are declared here, above the runtime fetch, rather than
# beside the flag blocks they drive: the runtime-variant guard below has to read
# them, and by the time the pin is resolved the choice of tarball is already made.
option(IREE_DJL_SANITIZE "Build with ASan/LSan" OFF)
option(IREE_DJL_TSAN "Build with ThreadSanitizer" OFF)
option(IREE_DJL_UBSAN "Build with UndefinedBehaviorSanitizer" OFF)
# gcov line coverage for our own code. Not a sanitizer, and not shipped: native/coverage.sh
# builds this into native/coverage and reaches the shim through IREE_LIBRARY_PATH, the
# same way ubsan_gate.sh does. Declared beside the sanitizer switches so the rejections
# below sit with the others.
option(IREE_DJL_COVERAGE "Instrument iree_djl_core and the JNI shim for gcov coverage" OFF)

# ASan and TSan are mutually exclusive -- never enable both at once. Checked
# immediately after both options are declared and before either flag block
# below, so generation fails before any conflicting flags are ever applied.
if(IREE_DJL_SANITIZE AND IREE_DJL_TSAN)
  message(FATAL_ERROR "IREE_DJL_SANITIZE (ASan) and IREE_DJL_TSAN are mutually exclusive; enable at most one.")
endif()

# Rejected here rather than at the flag block below, so the Windows answer is
# "there is no ThreadSanitizer" and not the pin's "no tsan row for
# windows-x86_64" -- the same fact, but only one of them is actionable. Keyed on
# the platform rather than WIN32 so it also catches the host-test seam
# (-DIREE_DJL_PLATFORM=windows-x86_64 configured from Linux).
if(IREE_DJL_TSAN AND IREE_DJL_PLATFORM MATCHES "^windows")
  message(FATAL_ERROR "IREE_DJL_TSAN is unsupported on Windows: MSVC has no ThreadSanitizer")
endif()

# Which flavour of the pinned runtime to link. `default` is the shipping
# artifact and the only one build.sh ever wants; `tsan` is the same release
# built with -fsanitize=thread, which TSan needs in order to see IREE's own
# synchronization instead of reporting the worker handoffs as races.
#
# Mixing them is always a mistake in one direction or the other, so reject the
# unsatisfiable pairings here with a message naming the fix, rather than letting
# it surface as a pin lookup failure (no `tsan` row exists for windows-x86_64)
# or, worse, as a silently useless gate run.
set(IREE_RUNTIME_VARIANT "default" CACHE STRING
    "iree-runtime-dist variant to link: default | tsan")

if(IREE_RUNTIME_VARIANT STREQUAL "tsan" AND NOT IREE_DJL_TSAN)
  message(FATAL_ERROR
    "IREE_RUNTIME_VARIANT=tsan links a -fsanitize=thread runtime, which only loads into a "
    "TSan-instrumented process. Set -DIREE_DJL_TSAN=ON, or leave the variant at 'default'.")
endif()
if(IREE_DJL_TSAN AND NOT IREE_RUNTIME_VARIANT STREQUAL "tsan")
  message(FATAL_ERROR
    "IREE_DJL_TSAN=ON with IREE_RUNTIME_VARIANT=${IREE_RUNTIME_VARIANT} instruments only our own "
    "code; TSan then reports IREE's internal synchronization as races. "
    "Set -DIREE_RUNTIME_VARIANT=tsan (see native/tsan_gate.sh).")
endif()

iree_runtime_dist_url("${IREE_RUNTIME_VARIANT}" "${IREE_DJL_PLATFORM}" _iree_runtime_url _iree_runtime_sha)

include(FetchContent)
FetchContent_Declare(iree_runtime_dist
    URL      "${_iree_runtime_url}"
    URL_HASH SHA256=${_iree_runtime_sha}
)
FetchContent_MakeAvailable(iree_runtime_dist)

list(APPEND CMAKE_PREFIX_PATH "${iree_runtime_dist_SOURCE_DIR}")
find_package(IreeRuntimeDist REQUIRED)

# --- IREE_STATISTICS_ENABLE agreement with the dist ---
#
# RuntimeStats::statisticsAvailable and the device byte gauges compile against
# iree_hal_allocator_statistics_t, whose fields are #if IREE_STATISTICS_ENABLE.
# The header defaults it to 1; if the dist's archives were built with 0, our
# struct layout and theirs disagree — a silent ABI mismatch, not a missing
# feature. Read the dist's recorded flags and match them explicitly.
set(_iree_buildinfo "${iree_runtime_dist_SOURCE_DIR}/BUILDINFO")
if(EXISTS "${_iree_buildinfo}")
  file(READ "${_iree_buildinfo}" _iree_buildinfo_text)
  if(_iree_buildinfo_text MATCHES "-DIREE_STATISTICS_ENABLE=([01])")
    set(IREE_DJL_STATISTICS_ENABLE "${CMAKE_MATCH_1}")
    message(STATUS
      "iree-runtime-dist BUILDINFO sets IREE_STATISTICS_ENABLE=${IREE_DJL_STATISTICS_ENABLE}; matching it.")
  else()
    set(IREE_DJL_STATISTICS_ENABLE "1")
    message(STATUS
      "iree-runtime-dist BUILDINFO does not override IREE_STATISTICS_ENABLE; using the header default (1).")
  endif()
else()
  set(IREE_DJL_STATISTICS_ENABLE "1")
  message(WARNING
    "iree-runtime-dist BUILDINFO not found at ${_iree_buildinfo}; "
    "assuming IREE_STATISTICS_ENABLE=1. If the dist was built with statistics "
    "disabled, the device byte gauges will be wrong rather than absent.")
endif()

# Fixtures are per-arch: .vmfb embeds an arch-specific ELF executable (the dist's own
# sample add.vmfb is x86_64-only, so aarch64 builds must NOT use it). The .irpa files are
# pure data and ride along in the same dir for a complete per-arch fixture set. Stopgap:
# override IREE_RUNTIME_DIST_ADD_VMFB until the dist ships per-platform samples
# (measly-java-learning/iree-runtime-dist#15); drop the override when the pin's config does it.
# windows-x86_64 deliberately falls through to the default x86_64 fixture directory below:
# fixtures are arch-keyed, not OS-keyed (embedded-ELF loads on any OS); a windows-x86_64
# fixture dir is never created.
if(IREE_DJL_PLATFORM STREQUAL "linux-aarch64")
  set(IREE_DJL_FIXTURE_DIR "${CMAKE_CURRENT_LIST_DIR}/../src/test/resources/models/aarch64")
  set(IREE_RUNTIME_DIST_ADD_VMFB "${IREE_DJL_FIXTURE_DIR}/add.vmfb")
else()
  set(IREE_DJL_FIXTURE_DIR "${CMAKE_CURRENT_LIST_DIR}/../src/test/resources/models")
endif()

# The check set, as a cache variable so a one-off run can narrow it without
# editing this file. Two additions over GCC's `undefined` umbrella, which
# deliberately excludes both: float-cast-overflow and float-divide-by-zero, each
# reachable in element-count and scale arithmetic. vptr comes off below: it needs
# every TU holding a polymorphic object instrumented, and the RAII handles in
# core/iree_handles.h are non-polymorphic, so it buys nothing here and is the
# check most likely to misfire against the uninstrumented dist.
set(IREE_DJL_UBSAN_CHECKS "undefined,float-cast-overflow,float-divide-by-zero"
    CACHE STRING "UBSan check set passed to -fsanitize=")

if(IREE_DJL_SANITIZE)
  if(WIN32)
    add_compile_options(/fsanitize=address)
    add_link_options(/fsanitize=address /INCREMENTAL:NO)
  else()
    add_compile_options(-fsanitize=address -fno-omit-frame-pointer -g)
    add_link_options(-fsanitize=address)
  endif()
endif()

# Windows is already rejected above, next to the variant guard.
if(IREE_DJL_TSAN)
  add_compile_options(-fsanitize=thread -fno-omit-frame-pointer -g)
  add_link_options(-fsanitize=thread)
endif()

# UBSan composes with ASan -- unlike the ASan/TSan pair above, which is mutually
# exclusive. It is also per-TU and local: each check is an inline test emitted at
# the operation, with no cross-module state, so linking the uninstrumented dist
# produces no false positives and hides nothing in our own code.
#
# -fno-sanitize-recover is what makes this a gate rather than a log: UBSan's
# default is print-and-continue, under which CI stays green while diagnostics
# scroll past.
#
# NOTE: GCC has no ignorelist -- -fsanitize-ignorelist and -fsanitize-blacklist
# are both unrecognized, and UBSAN_OPTIONS=suppressions= does not suppress these
# checks (measured, gcc 13.3). To silence a diagnostic, use
# __attribute__((no_sanitize("undefined"))) on the function, a per-TU
# set_source_files_properties COMPILE_OPTIONS override, or -fno-sanitize=<check>
# here -- each with a comment naming what was given up and why.
if(IREE_DJL_UBSAN)
  if(WIN32)
    message(FATAL_ERROR "IREE_DJL_UBSAN is unsupported on Windows: MSVC has no UndefinedBehaviorSanitizer")
  endif()
  add_compile_options(
      -fsanitize=${IREE_DJL_UBSAN_CHECKS}
      -fno-sanitize=vptr
      -fno-sanitize-recover=undefined
      -fno-omit-frame-pointer -g)
  add_link_options(-fsanitize=${IREE_DJL_UBSAN_CHECKS})
endif()

# Coverage instruments only the two targets we measure -- iree_djl_core and the JNI
# shim -- via the per-target options further down. Global add_compile_options would
# also instrument FetchContent'd Catch2 and the test TUs, which the report filters out
# anyway, so it would buy compile time and nothing else. The link flag IS global:
# every executable that links iree_djl_core needs libgcov.
#
# GCC only. The report side (native/coverage.sh) drives gcov and refuses a gcov whose
# major version differs from the compiler's, because .gcda files do not cross GCC
# majors. MSVC has no gcov at all.
#
# -fprofile-update=atomic because the local-task driver runs code on IREE worker
# threads; without it concurrent counter updates race and the counts are wrong (TSan
# would flag the counters, too).
#
# Rejected with the sanitizers: their instrumentation and gcov's compose poorly, and
# a coverage number taken under ASan measures a Debug+ASan build that nothing ships.
if(IREE_DJL_COVERAGE)
  if(WIN32 OR NOT CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
    message(FATAL_ERROR "IREE_DJL_COVERAGE needs GCC (gcov); got ${CMAKE_CXX_COMPILER_ID}")
  endif()
  if(IREE_DJL_SANITIZE OR IREE_DJL_TSAN OR IREE_DJL_UBSAN)
    message(FATAL_ERROR "IREE_DJL_COVERAGE does not combine with a sanitizer build")
  endif()
  set(IREE_DJL_COVERAGE_FLAGS --coverage -fprofile-update=atomic)
  add_link_options(--coverage)
endif()

# Link smoke test (Task 1)
add_executable(link_smoke_test test/link_smoke_test.cpp)
target_link_libraries(link_smoke_test PRIVATE iree-runtime-dist::runtime)

# RAII facade over the IREE C API (Task 3)
add_library(iree_djl_core STATIC core/iree_runtime.cpp)
set_target_properties(iree_djl_core PROPERTIES
    C_VISIBILITY_PRESET hidden
    CXX_VISIBILITY_PRESET hidden
    VISIBILITY_INLINES_HIDDEN ON)
target_include_directories(iree_djl_core PUBLIC "${CMAKE_CURRENT_LIST_DIR}" "${CMAKE_CURRENT_LIST_DIR}/jni")
target_link_libraries(iree_djl_core PUBLIC iree-runtime-dist::runtime)
target_compile_definitions(iree_djl_core
  PUBLIC IREE_STATISTICS_ENABLE=${IREE_DJL_STATISTICS_ENABLE})
if(IREE_DJL_COVERAGE)
  target_compile_options(iree_djl_core PRIVATE ${IREE_DJL_COVERAGE_FLAGS})
endif()
# The curated iree-runtime-dist::runtime umbrella (libiree_runtime_unified.a)
# does NOT include the io_parameters stack -- confirmed by nm: only
# iree_io_file_handle_open lives in the unified archive. Everything else
# needed to bind an IRPA archive to a scope and expose it as a VM module
# lives in separate archives from the same IREETargets-Runtime export set,
# so link them explicitly:
#   - iree_io_formats_parser_registry: iree_io_parse_file_index (dispatches
#     by extension) -- and it has HARD (non-weak) undefined refs to all three
#     format parsers, so all three format archives must be present even
#     though we only use IRPA.
#   - iree_io_formats_irpa_irpa / _gguf_gguf / _safetensors_safetensors
#   - iree_io_parameter_index: the index container
#   - iree_io_parameter_provider: base provider interface
#     (iree_io_parameter_provider_release/retain etc.)
#   - iree_io_parameter_index_provider: iree_io_parameter_index_provider_create
#   - iree_modules_io_parameters_parameters: iree_io_parameters_module_create
target_link_libraries(iree_djl_core PUBLIC
    iree_io_formats_parser_registry
    iree_io_formats_irpa_irpa
    iree_io_formats_gguf_gguf
    iree_io_formats_safetensors_safetensors
    iree_io_parameter_index
    iree_io_parameter_provider
    iree_io_parameter_index_provider
    iree_modules_io_parameters_parameters)

# Catch2 unit suites. Gated because the SHIPPING build (native/build.sh) was paying for them and
# throwing the result away: FetchContent runs at CONFIGURE time regardless of what you later
# build, and `cmake --build` with no --target builds `all`. Measured on the pre-gate tree, a build
# that stages only libiree_djl.so compiled 107 Catch2 objects and two ~24 MB test binaries — 123
# ninja edges where the .so itself needs 4 — on every arch, on every CI run.
#
# Default ON, so an unqualified `cmake -S native -B ...` and native/build_qa.sh are unchanged.
# native/build.sh passes -DIREE_DJL_BUILD_TESTS=OFF before its "$@", so a caller can still turn it
# back on (the last -D on a cmake command line wins).
option(IREE_DJL_BUILD_TESTS "Build the Catch2 unit test suites" ON)

if(IREE_DJL_BUILD_TESTS)
  include(FetchContent)
  # A hash-pinned tarball, not a git clone. Two reasons, and the first is the important one:
  #   1. `GIT_TAG v3.15.3` is a MOVABLE ref with no integrity check, while the iree_runtime_dist
  #      fetch ~120 lines above uses URL_HASH SHA256. Same file, two different trust levels.
  #   2. 1.2 MB instead of a 46 MB clone — 35 MB of which is .git history nothing here reads.
  # Bump both lines together; sha256sum the tarball rather than trusting a published checksum.
  FetchContent_Declare(Catch2
      URL      https://github.com/catchorg/Catch2/archive/refs/tags/v3.15.3.tar.gz
      URL_HASH SHA256=b0299ae552918220a7a6e21e7de5b714777f4e8c883fb70c4bb23fe01df8c6e3)
  FetchContent_MakeAvailable(Catch2)

  add_executable(iree_runtime_test test/iree_runtime_test.cpp)
  target_link_libraries(iree_runtime_test PRIVATE iree_djl_core Catch2::Catch2WithMain)
  target_compile_definitions(iree_runtime_test PRIVATE
      IREE_DJL_ADD_VMFB="${IREE_DJL_FIXTURE_DIR}/add.vmfb"
      IREE_DIST_ADD_VMFB="${IREE_RUNTIME_DIST_ADD_VMFB}")

  add_executable(iree_params_test test/iree_params_test.cpp)
  target_link_libraries(iree_params_test PRIVATE iree_djl_core Catch2::Catch2WithMain)
  target_compile_definitions(iree_params_test PRIVATE
      IREE_DJL_SCALE_VMFB="${IREE_DJL_FIXTURE_DIR}/scale.vmfb"
      IREE_DJL_SCALE_IRPA="${IREE_DJL_FIXTURE_DIR}/scale_weights.irpa"
      IREE_DJL_SCALE_IRPA_ZERO="${IREE_DJL_FIXTURE_DIR}/scale_weights_zero.irpa"
      IREE_DJL_SCALE2_VMFB="${IREE_DJL_FIXTURE_DIR}/scale2.vmfb"
      IREE_DJL_SCALE2_BIAS_IRPA="${IREE_DJL_FIXTURE_DIR}/scale2_bias.irpa"
      IREE_DJL_TEST_TMP_DIR="${CMAKE_CURRENT_BINARY_DIR}")
endif()

# ASan/LSan leak harness — the go/no-go gate (Task 6)
add_executable(iree_leak_harness harness/iree_leak_harness.cpp)
target_link_libraries(iree_leak_harness PRIVATE iree_djl_core)
target_compile_definitions(iree_leak_harness PRIVATE
    IREE_DJL_ADD_VMFB="${IREE_DJL_FIXTURE_DIR}/add.vmfb")

# W2 copy-cost measurement (spike 2026-08-04): memcpy cost vs kernel time per
# tensor size. Same pattern as iree_leak_harness — plain main over iree_djl_core,
# JVM-free, no fixture compile definitions (paths come from argv; fixtures are
# generated at bench time by tools/export_bigscale.sh, never committed).
add_executable(iree_copy_bench bench/iree_copy_bench.cpp)
target_link_libraries(iree_copy_bench PRIVATE iree_djl_core)

# JNI shim (Task 7): thin marshalling layer over iree_djl_core. Skipped under ASan and
# TSan: those builds are QA-only, never shipped, and JVM-free -- so they must not require
# a JDK. The Catch2 units and the leak harness link iree_djl_core directly.
#
# UBSan is the exception, and deliberately so. It needs no runtime preload, and
# -static-libubsan folds its runtime into the .so, so a stock JVM can dlopen the result
# with no LD_PRELOAD and no "ASan runtime does not come first". That makes the shim --
# where issues 15, 16 and 17 all lived -- reachable by a sanitizer for the first time.
# native/ubsan_gate.sh builds exactly this configuration and drives it with the JVM suite.
if(NOT IREE_DJL_SANITIZE AND NOT IREE_DJL_TSAN)
  find_package(JNI REQUIRED)
  add_library(iree_djl SHARED jni/iree_djl_jni.cpp)
  set_target_properties(iree_djl PROPERTIES
      C_VISIBILITY_PRESET hidden
      CXX_VISIBILITY_PRESET hidden
      VISIBILITY_INLINES_HIDDEN ON)
  target_include_directories(iree_djl PRIVATE ${JNI_INCLUDE_DIRS})
  target_link_libraries(iree_djl PRIVATE iree_djl_core)
  # Hide IREE's and our own non-JNI symbols so they cannot collide with
  # anything else in the JVM (e.g. another native DJL engine) and avoid PLT
  # interposition overhead. JNIEXPORT preserves default visibility for JNI
  # entry points; the version script enforces the exact export allowlist and
  # the post-link guard fails the build if anything leaks.
  if(NOT WIN32 AND NOT APPLE)
    set(_iree_version_script "${CMAKE_CURRENT_LIST_DIR}/cmake/iree_djl.map")
    target_link_options(iree_djl PRIVATE
        -Wl,--exclude-libs,ALL
        "-Wl,--version-script=${_iree_version_script}")
    set_target_properties(iree_djl PROPERTIES LINK_DEPENDS "${_iree_version_script}")
  endif()
  if(NOT WIN32 AND NOT IREE_DJL_COVERAGE)
    add_custom_command(TARGET iree_djl POST_BUILD
        COMMAND "${CMAKE_COMMAND}"
                "-DLIB=$<TARGET_FILE:iree_djl>"
                -P "${CMAKE_CURRENT_LIST_DIR}/cmake/assert_exports_clean.cmake"
        COMMENT "Verifying libiree_djl dynamic symbol exports are JNI-only")
  endif()
  # Statically link the UBSan runtime so the JVM needs no preload. Without this the .so
  # carries an undefined dependency on libubsan.so and System.load fails.
  if(IREE_DJL_UBSAN)
    target_link_options(iree_djl PRIVATE -static-libubsan)
  endif()
  if(IREE_DJL_COVERAGE)
    target_compile_options(iree_djl PRIVATE ${IREE_DJL_COVERAGE_FLAGS})
  endif()
endif()
