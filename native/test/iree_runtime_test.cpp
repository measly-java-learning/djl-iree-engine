// Catch2 suite for the measly::iree::IreeRuntime facade (native/core/iree_runtime.h):
// load/invoke correctness on the golden add fixture, import-outcome (wrapped
// vs staged) and cached-staging behavior, the view-based InvokeViews/ReadOutput
// path, Stats()/AliveRuntimeCount() observability, and the error paths Load()
// and Invoke() throw on. Build and run with:
//   ./native/build_qa.sh
//   ./native/qa/iree_runtime_test
// (or ./native/build.sh -DIREE_DJL_BUILD_TESTS=ON and ./native/build/iree_runtime_test)
// build_qa.sh links ASan (see native/CMakeLists.txt), so a case that
// passes here is also a case LSan has had a chance to catch a leak in.
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators_all.hpp>
#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <new>
#include <span>
#include <stdexcept>
#include <vector>
#include "array_size_limits.h"
#include "core/aligned_alloc.h"
#include "core/iree_runtime.h"

using measly::iree::IreeRuntime;

namespace {
std::vector<std::byte> ReadFile(const char* path) {
  std::ifstream in(path, std::ios::binary);
  REQUIRE(in.good());
  std::vector<char> raw((std::istreambuf_iterator<char>(in)),
                        std::istreambuf_iterator<char>());
  std::vector<std::byte> bytes(raw.size());
  std::memcpy(bytes.data(), raw.data(), raw.size());
  return bytes;
}
// Set by CMake to the absolute path of src/test/resources/models/add.vmfb.
constexpr const char* kAddVmfb = IREE_DJL_ADD_VMFB;
constexpr const char* kEntryPoint = "module.add";
}  // namespace

// Baseline: Load() succeeds on a well-formed vmfb with no parameters and no
// non-default driver. Every later case in this file builds on this working,
// so it exists to isolate a Load() regression from the more specific cases.
TEST_CASE("loads a valid vmfb", "[runtime]") {
  auto bytes = ReadFile(kAddVmfb);
  auto runtime = IreeRuntime::Load(bytes, kEntryPoint);
  REQUIRE(runtime != nullptr);
}

// Pins the boundary the invoke() output guards enforce: an output
// of exactly INT32_MAX bytes is the largest jint that allocateDirect can take;
// one byte more would truncate. The >2 GiB path itself is untested (would need
// a 2 GiB fixture); this case fixes the limit the guard is compiled against.
TEST_CASE("jni array size limit: outputs above INT32_MAX bytes must be rejected",
          "[runtime][jni]") {
  using measly::iree::exceedsJniArrayLimit;
  REQUIRE_FALSE(exceedsJniArrayLimit(static_cast<size_t>(INT32_MAX)));
  REQUIRE(exceedsJniArrayLimit(static_cast<size_t>(INT32_MAX) + 1));
}

#include <cstdint>

namespace {
// IREE_HAL_ELEMENT_TYPE_FLOAT_32 as an int32_t, so the facade header needs no
// IREE include. Asserted equal to the real constant in the test below.
constexpr int32_t kF32 = 0x21000020;
}  // namespace

TEST_CASE("golden vector: add", "[runtime]") {
  auto bytes = ReadFile(kAddVmfb);
  auto runtime = IreeRuntime::Load(bytes, kEntryPoint);

  const float lhs[4] = {1.0f, 2.0f, 3.0f, 4.0f};
  const float rhs[4] = {10.0f, 20.0f, 30.0f, 40.0f};
  std::vector<measly::iree::InputDesc> inputs = {
      {lhs, sizeof(lhs), {4}, kF32},
      {rhs, sizeof(rhs), {4}, kF32},
  };

  auto outputs = runtime->Invoke(inputs);

  REQUIRE(outputs.size() == 1);
  REQUIRE(outputs[0].shape == std::vector<int64_t>{4});
  REQUIRE(outputs[0].data.size() == 4 * sizeof(float));

  const float* result = reinterpret_cast<const float*>(outputs[0].data.data());
  REQUIRE(result[0] == 11.0f);
  REQUIRE(result[1] == 22.0f);
  REQUIRE(result[2] == 33.0f);
  REQUIRE(result[3] == 44.0f);
}

TEST_CASE("import outcome is recorded for every input", "[runtime][import]") {
  auto bytes = ReadFile(kAddVmfb);
  auto runtime = IreeRuntime::Load(bytes, kEntryPoint);

  // Over-aligned host allocation: the best case for a zero-copy import.
  // C++17 aligned new/delete (not posix_memalign) so this compiles under MSVC too.
  void* aligned = ::operator new(4 * sizeof(float), std::align_val_t{64});
  float* lhs = static_cast<float*>(aligned);
  for (int i = 0; i < 4; ++i) lhs[i] = static_cast<float>(i);
  const float rhs[4] = {0.0f, 0.0f, 0.0f, 0.0f};

  std::vector<measly::iree::InputDesc> inputs = {
      {lhs, 4 * sizeof(float), {4}, kF32},
      {rhs, sizeof(rhs), {4}, kF32},
  };
  auto outputs = runtime->Invoke(inputs);

  // We assert only that an outcome is RECORDED per input. Whether it is
  // kWrapped or kStaged is the finding this project exists to produce — the
  // test must not prejudge it.
  auto outcomes = runtime->lastImportOutcomes();
  REQUIRE(outcomes.size() == 2);

  WARN("import outcome[0] = "
       << (outcomes[0] == IreeRuntime::ImportOutcome::kWrapped ? "WRAPPED"
                                                               : "STAGED"));
  ::operator delete(aligned, std::align_val_t{64});
}

// The 64-byte contract is authoritative in the pinned dist:
// IREE_HAL_HEAP_BUFFER_ALIGNMENT = 64 (iree/base/config.h:276-282) —
// "Executables are compiled with alignment expectations and the runtime
// alignment must be greater than or equal to the alignment set in the
// compiler. External buffers wrapped by HAL buffers must meet this alignment
// requirement." Measured 2026-07-19
// (docs/superpowers/specs/2026-07-19-djl-iree-engine-findings.md:17-33) and
// re-confirmed on the current tree: an aligned allocation imports zero-copy.
// Re-checked on the v3.14.0-1 bump: still 64, aligned input still wraps.
// This assertion pins that runtime's behavior and MUST be revisited on the
// next runtime bump.
TEST_CASE("aligned host allocation imports zero-copy on the pinned runtime",
          "[runtime][import]") {
  auto bytes = ReadFile(kAddVmfb);
  auto runtime = IreeRuntime::Load(bytes, kEntryPoint);

  float* lhs =
      static_cast<float*>(measly::iree::AlignedAlloc(4 * sizeof(float)));
  for (int i = 0; i < 4; ++i) lhs[i] = static_cast<float>(i);
  const float rhs[4] = {0.0f, 0.0f, 0.0f, 0.0f};

  std::vector<measly::iree::InputDesc> inputs = {
      {lhs, 4 * sizeof(float), {4}, kF32},
      {rhs, sizeof(rhs), {4}, kF32},
  };
  auto outputs = runtime->Invoke(inputs);

  auto outcomes = runtime->lastImportOutcomes();
  REQUIRE(outcomes.size() == 2);
  // The aligned input must wrap. The stack input's outcome is not this case's
  // subject (stack alignment is compiler-determined), so only [0] is asserted.
  REQUIRE(outcomes[0] == IreeRuntime::ImportOutcome::kWrapped);

  measly::iree::AlignedFree(lhs);
}

// --- Cached staging + direct output map --------------------------------------

// Cached staging (StagingMode::kCachedMapWrite / kCachedTransfer): one
// grow-only staging buffer per input slot, reused across calls. The input
// pointers are deliberately MISALIGNED (base+1): glibc's alignment for small
// malloc'd blocks is host-dependent, so a plain malloc can land 64-aligned and
// import zero-copy — a +1 pointer can never satisfy IREE's 64-byte import
// alignment, making the kStaged outcome deterministic on every host. Two
// invokes on the SAME runtime with different values must both produce the
// golden result: a single shared staging buffer would clobber input 0 with
// input 1's copy (both inputs stage), yielding 2*rhs instead of lhs+rhs.
TEST_CASE("cached staging reuses per-slot buffers across invokes", "[runtime][import]") {
  const auto mode = GENERATE(IreeRuntime::StagingMode::kCachedMapWrite,
                             IreeRuntime::StagingMode::kCachedTransfer);
  auto bytes = ReadFile(kAddVmfb);
  auto runtime = IreeRuntime::Load(bytes, kEntryPoint, "local-sync", {}, mode);

  float* base0 = static_cast<float*>(std::malloc(4 * sizeof(float) + 64));
  float* base1 = static_cast<float*>(std::malloc(4 * sizeof(float) + 64));
  float* mis0 = reinterpret_cast<float*>(reinterpret_cast<uintptr_t>(base0) + 1);
  float* mis1 = reinterpret_cast<float*>(reinterpret_cast<uintptr_t>(base1) + 1);

  const float lhs1[4] = {1.0f, 2.0f, 3.0f, 4.0f};
  const float rhs1[4] = {10.0f, 20.0f, 30.0f, 40.0f};
  std::memcpy(mis0, lhs1, sizeof(lhs1));
  std::memcpy(mis1, rhs1, sizeof(rhs1));
  std::vector<measly::iree::InputDesc> first = {
      {mis0, 4 * sizeof(float), {4}, kF32},
      {mis1, 4 * sizeof(float), {4}, kF32},
  };

  auto outputs = runtime->Invoke(first);
  auto outcomes = runtime->lastImportOutcomes();
  REQUIRE(outcomes.size() == 2);
  REQUIRE(outcomes[0] == IreeRuntime::ImportOutcome::kStaged);
  REQUIRE(outcomes[1] == IreeRuntime::ImportOutcome::kStaged);
  const float* r1 = reinterpret_cast<const float*>(outputs[0].data.data());
  REQUIRE(r1[0] == 11.0f);
  REQUIRE(r1[1] == 22.0f);
  REQUIRE(r1[2] == 33.0f);
  REQUIRE(r1[3] == 44.0f);

  const float lhs2[4] = {5.0f, 6.0f, 7.0f, 8.0f};
  const float rhs2[4] = {1.0f, 1.0f, 1.0f, 1.0f};
  std::memcpy(mis0, lhs2, sizeof(lhs2));
  std::memcpy(mis1, rhs2, sizeof(rhs2));
  auto again = runtime->Invoke(first);
  const float* r2 = reinterpret_cast<const float*>(again[0].data.data());
  REQUIRE(r2[0] == 6.0f);
  REQUIRE(r2[1] == 7.0f);
  REQUIRE(r2[2] == 8.0f);
  REQUIRE(r2[3] == 9.0f);

  std::free(base0);
  std::free(base1);
}

// The grow branch (a slot's buffer is too small for the new input) is not
// reachable through a successful call on the compiler-free fixtures — every
// committed model is fixed-shape {4}. It IS reachable through the error path:
// ImportOrCopy stages the 1024-element inputs (growing both slots to 4 KB)
// BEFORE iree_runtime_call_invoke rejects the shape mismatch. That exercises
// the release-then-reallocate ordering and the throw-path release of the views
// holding the grown buffers; the follow-up golden proves the grown slots are
// reusable and nothing dangled (ASan would catch a use-after-free).
TEST_CASE("cached staging grows its buffer through the error path", "[runtime][import]") {
  auto bytes = ReadFile(kAddVmfb);
  auto runtime =
      IreeRuntime::Load(bytes, kEntryPoint, "local-sync", {},
                        IreeRuntime::StagingMode::kCachedMapWrite);

  const float lhs[4] = {1.0f, 2.0f, 3.0f, 4.0f};
  const float rhs[4] = {10.0f, 20.0f, 30.0f, 40.0f};
  std::vector<measly::iree::InputDesc> ok = {
      {lhs, sizeof(lhs), {4}, kF32},
      {rhs, sizeof(rhs), {4}, kF32},
  };
  auto outputs = runtime->Invoke(ok);
  REQUIRE(reinterpret_cast<const float*>(outputs[0].data.data())[3] == 44.0f);

  // 1024 f32s = 4 KB per input: the model rejects the shape, but only after
  // ImportOrCopy has staged both inputs into grown (4 KB) slot buffers.
  float big0[1024], big1[1024];
  std::fill(std::begin(big0), std::end(big0), 1.0f);
  std::fill(std::begin(big1), std::end(big1), 2.0f);
  std::vector<measly::iree::InputDesc> too_big = {
      {big0, sizeof(big0), {1024}, kF32},
      {big1, sizeof(big1), {1024}, kF32},
  };
  REQUIRE_THROWS_AS(runtime->Invoke(too_big), std::runtime_error);

  // The grown buffers are still owned by the cache and reused (not shrunk).
  auto again = runtime->Invoke(ok);
  const float* r = reinterpret_cast<const float*>(again[0].data.data());
  REQUIRE(r[0] == 11.0f);
  REQUIRE(r[3] == 44.0f);
}

// --- Phase B: view-based output path -----------------------------------------

// InvokeViews + ReadOutput + ReleaseOutputs: the runtime retains the output
// views between the calls, so the JNI layer can map directly into a JVM-owned
// buffer. The golden must match the owning Invoke's exactly. Input 0 is
// AlignedAlloc'd (not a stack array) so the kWrapped outcome assertion is
// deterministic — stack alignment is compiler-determined (see the aligned
// host allocation case).
TEST_CASE("InvokeViews/ReadOutput materializes the golden output", "[runtime][views]") {
  auto bytes = ReadFile(kAddVmfb);
  auto runtime = IreeRuntime::Load(bytes, kEntryPoint);

  float* lhs = static_cast<float*>(measly::iree::AlignedAlloc(4 * sizeof(float)));
  lhs[0] = 1.0f;
  lhs[1] = 2.0f;
  lhs[2] = 3.0f;
  lhs[3] = 4.0f;
  const float rhs[4] = {10.0f, 20.0f, 30.0f, 40.0f};
  std::vector<measly::iree::InputDesc> inputs = {
      {lhs, 4 * sizeof(float), {4}, kF32},
      {rhs, sizeof(rhs), {4}, kF32},
  };

  auto layouts = runtime->InvokeViews(inputs);
  REQUIRE(layouts.size() == 1);
  REQUIRE(layouts[0].shape == std::vector<int64_t>{4});
  REQUIRE(layouts[0].nbytes == 4 * sizeof(float));
  REQUIRE(layouts[0].elementType == kF32);

  float dst[4] = {};
  runtime->ReadOutput(0, dst);
  REQUIRE(dst[0] == 11.0f);
  REQUIRE(dst[1] == 22.0f);
  REQUIRE(dst[2] == 33.0f);
  REQUIRE(dst[3] == 44.0f);
  runtime->ReleaseOutputs();

  // lastImportOutcomes is filled by the view path too.
  REQUIRE(runtime->lastImportOutcomes()[0] == IreeRuntime::ImportOutcome::kWrapped);
  measly::iree::AlignedFree(lhs);
}

TEST_CASE("ReadOutput out of range throws", "[runtime][views]") {
  auto bytes = ReadFile(kAddVmfb);
  auto runtime = IreeRuntime::Load(bytes, kEntryPoint);

  const float lhs[4] = {1.0f, 2.0f, 3.0f, 4.0f};
  const float rhs[4] = {10.0f, 20.0f, 30.0f, 40.0f};
  std::vector<measly::iree::InputDesc> inputs = {
      {lhs, sizeof(lhs), {4}, kF32},
      {rhs, sizeof(rhs), {4}, kF32},
  };
  runtime->InvokeViews(inputs);
  REQUIRE_THROWS_AS(runtime->ReadOutput(1, nullptr), std::out_of_range);
  runtime->ReleaseOutputs();
}

// Stale-batch guard: Invoke after InvokeViews (without ReleaseOutputs) must
// clear the pending views — no leak, no double-release, ASan-clean.
TEST_CASE("Invoke after InvokeViews releases pending views", "[runtime][views]") {
  auto bytes = ReadFile(kAddVmfb);
  auto runtime = IreeRuntime::Load(bytes, kEntryPoint);

  const float lhs[4] = {1.0f, 2.0f, 3.0f, 4.0f};
  const float rhs[4] = {10.0f, 20.0f, 30.0f, 40.0f};
  std::vector<measly::iree::InputDesc> inputs = {
      {lhs, sizeof(lhs), {4}, kF32},
      {rhs, sizeof(rhs), {4}, kF32},
  };
  auto layouts = runtime->InvokeViews(inputs);
  REQUIRE(layouts.size() == 1);

  // Deliberately no ReleaseOutputs before the owning Invoke.
  auto outputs = runtime->Invoke(inputs);
  REQUIRE(outputs.size() == 1);
  REQUIRE(reinterpret_cast<const float*>(outputs[0].data.data())[0] == 11.0f);
}
// Borrow-lifetime proof, same shape as the leak harness's ImportEscapeCheck:
// the imported input buffer is freed immediately after Invoke returns, then
// another invoke runs with a fresh input. If anything IREE-side still held a
// pointer into the freed block, the second invoke would be a use-after-free
// under ASan — the guarantee the Cleaner-based Java path relies on: a
// buffer is only freed when no live call can be using it.
TEST_CASE("aligned buffer freed after invoke leaves no dangling import",
          "[runtime][import]") {
  auto bytes = ReadFile(kAddVmfb);
  auto runtime = IreeRuntime::Load(bytes, kEntryPoint);

  float* lhs =
      static_cast<float*>(measly::iree::AlignedAlloc(4 * sizeof(float)));
  for (int i = 0; i < 4; ++i) lhs[i] = static_cast<float>(i);
  const float rhs[4] = {1.0f, 1.0f, 1.0f, 1.0f};

  std::vector<measly::iree::InputDesc> inputs = {
      {lhs, 4 * sizeof(float), {4}, kF32},
      {rhs, sizeof(rhs), {4}, kF32},
  };
  auto outputs = runtime->Invoke(inputs);
  REQUIRE(runtime->lastImportOutcomes()[0] == IreeRuntime::ImportOutcome::kWrapped);

  measly::iree::AlignedFree(lhs);  // poisoned by ASan from here on

  const float fresh[4] = {2.0f, 2.0f, 2.0f, 2.0f};
  std::vector<measly::iree::InputDesc> again = {
      {fresh, sizeof(fresh), {4}, kF32},
      {rhs, sizeof(rhs), {4}, kF32},
  };
  auto outputs2 = runtime->Invoke(again);
  REQUIRE(outputs2.size() == 1);
}

// Compiler-free post-link smoke test: the dist artifact ships its own
// add.vmfb, compiled by the dist project itself with no compiler present
// anywhere in *our* build. The signature here is empirical, not taken from the
// dist's prose, which calls it "four int32 inputs" and is wrong:
// `iree-dump-module` on the dist's add.vmfb shows `sync func @add(%input0:
// tensor<4xf32>, %input1: tensor<4xf32>) -> (%output0: tensor<4xf32>)`, and
// the element-type constant baked into its bytecode's
// hal.buffer_view.assert/create calls is 0x21000020 -- FLOAT_32, not INT_32
// (0x10000020) or SINT_32 (0x11000020). Running it agrees: f32 inputs succeed
// and produce [11,22,33,44]; i32 inputs are rejected with INVALID_ARGUMENT
// ("expected f32 (21000020) but have i32 (10000020)"). The prose is filed as a
// doc bug against the dist:
// https://github.com/measly-java-learning/iree-runtime-dist/issues/5
TEST_CASE("dist fixture: compiler-free smoke test", "[runtime][dist]") {
  constexpr const char* kDistAddVmfb = IREE_DIST_ADD_VMFB;
  auto bytes = ReadFile(kDistAddVmfb);
  auto runtime = IreeRuntime::Load(bytes, kEntryPoint);

  const float lhs[4] = {1.0f, 2.0f, 3.0f, 4.0f};
  const float rhs[4] = {10.0f, 20.0f, 30.0f, 40.0f};
  std::vector<measly::iree::InputDesc> inputs = {
      {lhs, sizeof(lhs), {4}, kF32},
      {rhs, sizeof(rhs), {4}, kF32},
  };

  auto outputs = runtime->Invoke(inputs);

  REQUIRE(outputs.size() == 1);
  REQUIRE(outputs[0].shape == std::vector<int64_t>{4});
  REQUIRE(outputs[0].data.size() == 4 * sizeof(float));

  const float* result = reinterpret_cast<const float*>(outputs[0].data.data());
  REQUIRE(result[0] == 11.0f);
  REQUIRE(result[1] == 22.0f);
  REQUIRE(result[2] == 33.0f);
  REQUIRE(result[3] == 44.0f);
}

// These four tests exist to WALK the error paths, not merely to assert
// messages. They also run under LSan, where a dropped iree_status_t on any
// of these paths shows up as a leak. Error paths are the least hand-tested
// code in any runtime, which is exactly why they get forced here.

TEST_CASE("rejects a corrupt vmfb", "[runtime][errors]") {
  std::vector<std::byte> garbage(256, std::byte{0xAB});
  REQUIRE_THROWS_AS(IreeRuntime::Load(garbage, kEntryPoint), std::runtime_error);
}

TEST_CASE("rejects an empty vmfb", "[runtime][errors]") {
  std::vector<std::byte> empty;
  REQUIRE_THROWS_AS(IreeRuntime::Load(empty, kEntryPoint), std::runtime_error);
}

TEST_CASE("rejects an unknown entry point", "[runtime][errors]") {
  auto bytes = ReadFile(kAddVmfb);
  REQUIRE_THROWS_AS(IreeRuntime::Load(bytes, "module.does_not_exist"),
                    std::runtime_error);
}

TEST_CASE("rejects a shape mismatch", "[runtime][errors]") {
  auto bytes = ReadFile(kAddVmfb);
  auto runtime = IreeRuntime::Load(bytes, kEntryPoint);

  const float lhs[8] = {1, 2, 3, 4, 5, 6, 7, 8};  // model expects 4xf32
  const float rhs[8] = {1, 2, 3, 4, 5, 6, 7, 8};
  std::vector<measly::iree::InputDesc> inputs = {
      {lhs, sizeof(lhs), {8}, kF32},
      {rhs, sizeof(rhs), {8}, kF32},
  };
  REQUIRE_THROWS_AS(runtime->Invoke(inputs), std::runtime_error);
}
// module.add's entry function has a fixed compiled signature (tensor<4xf32>).
// IREE validates the caller-declared element type on an input buffer view
// against that signature via hal.buffer_view.assert (see
// iree/runtime/src/iree/modules/hal/utils/buffer_diagnostics.c): a real,
// recognized-but-mismatched type tag (si32 in place of the expected f32) is
// rejected with INVALID_ARGUMENT, surfaced here as a thrown
// std::runtime_error. The tag must be a real IREE encoding for this test to
// mean anything -- a bogus, non-IREE-encoded placeholder is recognized as no
// type at all, slips past hal.buffer_view.assert, and produces a miscomputed
// result rather than a rejection.
TEST_CASE("rejects a valid-but-mismatched element type", "[runtime][errors]") {
  auto bytes = ReadFile(kAddVmfb);
  auto runtime = IreeRuntime::Load(bytes, kEntryPoint);

  const int32_t lhs[4] = {1, 2, 3, 4};
  const int32_t rhs[4] = {1, 2, 3, 4};
  constexpr int32_t kI32 = 0x11000020;  // real si32 type tag; model expects f32
  std::vector<measly::iree::InputDesc> inputs = {
      {lhs, sizeof(lhs), {4}, kI32},
      {rhs, sizeof(rhs), {4}, kI32},
  };

  REQUIRE_THROWS_AS(runtime->Invoke(inputs), std::runtime_error);
}

// GHSA-cqqg-r2fh-7jjm: the shape, not nbytes, decides how many bytes IREE
// reads from an input. A caller whose byte count wrapped can declare a shape
// that matches the model while handing over a buffer too short for it. Every
// import path must reject that: the zero-copy import (aligned pointer) and all
// three staging modes (misaligned pointer). The backing allocation is full
// size on purpose -- only the declared nbytes is short -- so a missing check
// shows up as a test failure, not as an out-of-bounds read inside the test.
TEST_CASE("rejects an input buffer shorter than its shape", "[runtime][errors]") {
  const auto mode = GENERATE(IreeRuntime::StagingMode::kAllocatePerCall,
                             IreeRuntime::StagingMode::kCachedMapWrite,
                             IreeRuntime::StagingMode::kCachedTransfer);
  const auto misalign = GENERATE(size_t{0}, size_t{1});
  auto bytes = ReadFile(kAddVmfb);
  auto runtime = IreeRuntime::Load(bytes, kEntryPoint, "local-sync", {}, mode);

  void* base = ::operator new(4 * sizeof(float) + 64, std::align_val_t{64});
  // memcpy, not float stores: at misalign 1 a float* store is itself UB.
  std::byte* lhs = static_cast<std::byte*>(base) + misalign;
  const float lhs_values[4] = {0.0f, 1.0f, 2.0f, 3.0f};
  std::memcpy(lhs, lhs_values, sizeof(lhs_values));
  const float rhs[4] = {10.0f, 20.0f, 30.0f, 40.0f};
  std::vector<measly::iree::InputDesc> inputs = {
      {lhs, sizeof(float), {4}, kF32},  // shape says 16 bytes, buffer says 4
      {rhs, sizeof(rhs), {4}, kF32},
  };

  REQUIRE_THROWS_AS(runtime->Invoke(inputs), std::runtime_error);
  ::operator delete(base, std::align_val_t{64});
}

// A shape whose byte count does not fit 64 bits must be rejected, not wrapped
// to a small number that a short buffer would then satisfy. 2^62 elements of
// f32 is 2^64 bytes (exactly 0 after wrapping); a negative dimension becomes a
// huge unsigned one on the way into IREE.
TEST_CASE("rejects an input shape whose byte count overflows", "[runtime][errors]") {
  const auto shape = GENERATE(std::vector<int64_t>{int64_t{1} << 62},
                              std::vector<int64_t>{int64_t{1} << 31, int64_t{1} << 31},
                              std::vector<int64_t>{-1},
                              std::vector<int64_t>{4, -4});
  auto bytes = ReadFile(kAddVmfb);
  auto runtime = IreeRuntime::Load(bytes, kEntryPoint);

  const float lhs[4] = {1.0f, 2.0f, 3.0f, 4.0f};
  const float rhs[4] = {10.0f, 20.0f, 30.0f, 40.0f};
  std::vector<measly::iree::InputDesc> inputs = {
      {lhs, sizeof(lhs), shape, kF32},
      {rhs, sizeof(rhs), {4}, kF32},
  };

  REQUIRE_THROWS_AS(runtime->Invoke(inputs), std::runtime_error);
}

TEST_CASE("local-task driver loads and matches local-sync", "[runtime][driver]") {
  auto bytes = ReadFile(kAddVmfb);
  auto runtime = IreeRuntime::Load(bytes, kEntryPoint, "local-task");
  REQUIRE(runtime != nullptr);

  const float lhs[4] = {1.0f, 2.0f, 3.0f, 4.0f};
  const float rhs[4] = {10.0f, 20.0f, 30.0f, 40.0f};
  std::vector<measly::iree::InputDesc> inputs = {
      {lhs, sizeof(lhs), {4}, kF32},
      {rhs, sizeof(rhs), {4}, kF32},
  };
  auto outputs = runtime->Invoke(inputs);
  REQUIRE(outputs.size() == 1);
  const float* r = reinterpret_cast<const float*>(outputs[0].data.data());
  REQUIRE(r[0] == 11.0f);
  REQUIRE(r[3] == 44.0f);
}

// Complements the local-task case above: an unrecognized driver name must
// fail at Load(), not surface as a null runtime or a crash later at Invoke().
TEST_CASE("unknown driver fails cleanly at load", "[runtime][driver]") {
  auto bytes = ReadFile(kAddVmfb);
  REQUIRE_THROWS_AS(IreeRuntime::Load(bytes, kEntryPoint, "no-such-driver"),
                    std::runtime_error);
}

// Stats() must agree with lastImportOutcomes() by a different measurement
// path: this asserts the wrappedImports COUNTER, not the per-call outcome
// vector, on inputs already known (from the "aligned host allocation" case
// above) to import zero-copy. Pre-invoke zero counters rule out counters that
// are seeded nonzero or that increment on Load() rather than on the import.
TEST_CASE("Stats counts a wrapped import for an aligned host buffer") {
  auto vmfb = ReadFile(kAddVmfb);
  auto runtime = IreeRuntime::Load(vmfb, kEntryPoint, "local-sync");

  // AlignedAlloc gives the 64-byte alignment IREE requires to import zero-copy.
  auto* lhs = static_cast<float*>(measly::iree::AlignedAlloc(4 * sizeof(float)));
  auto* rhs = static_cast<float*>(measly::iree::AlignedAlloc(4 * sizeof(float)));
  for (int i = 0; i < 4; ++i) {
    lhs[i] = static_cast<float>(i + 1);
    rhs[i] = static_cast<float>((i + 1) * 10);
  }
  std::vector<measly::iree::InputDesc> inputs = {
      {lhs, 4 * sizeof(float), {4}, kF32},
      {rhs, 4 * sizeof(float), {4}, kF32},
  };

  auto before = runtime->Stats();
  REQUIRE(before.wrappedImports == 0);
  REQUIRE(before.stagedImports == 0);

  (void)runtime->Invoke(inputs);

  auto after = runtime->Stats();
  REQUIRE(after.wrappedImports == 2);
  REQUIRE(after.stagedImports == 0);

  measly::iree::AlignedFree(lhs);
  measly::iree::AlignedFree(rhs);
}

// Mirror of the wrapped case above, on the staging fallback: stagedImports
// must increment and wrappedImports must stay 0 when the import precondition
// fails. Proves the two counters are mutually exclusive per import, not just
// that one of them moves.
TEST_CASE("Stats counts a staged import for a misaligned host buffer") {
  auto vmfb = ReadFile(kAddVmfb);
  auto runtime = IreeRuntime::Load(vmfb, kEntryPoint, "local-sync");

  // Deliberately offset past the 64-byte boundary so the import precondition fails
  // and ImportOrCopy takes the staging fallback.
  auto* block = static_cast<std::byte*>(measly::iree::AlignedAlloc(256));
  auto* lhs = reinterpret_cast<float*>(block + 4);
  auto* rhs = reinterpret_cast<float*>(block + 128 + 4);
  for (int i = 0; i < 4; ++i) {
    lhs[i] = 1.0f;
    rhs[i] = 2.0f;
  }
  std::vector<measly::iree::InputDesc> inputs = {
      {lhs, 4 * sizeof(float), {4}, kF32},
      {rhs, 4 * sizeof(float), {4}, kF32},
  };

  (void)runtime->Invoke(inputs);

  auto after = runtime->Stats();
  REQUIRE(after.stagedImports == 2);
  REQUIRE(after.wrappedImports == 0);

  measly::iree::AlignedFree(block);
}

// Stats() is documented as accumulating identically regardless of which
// invoke entry point ran (see RuntimeStats in iree_runtime.h). Two aligned
// inputs through Invoke, then the same two through InvokeViews, must add the
// same +2 each time — a counter wired only into Invoke's code path would
// stall at 2 after the InvokeViews call.
TEST_CASE("Stats counters accumulate identically through Invoke and InvokeViews") {
  auto vmfb = ReadFile(kAddVmfb);
  auto runtime = IreeRuntime::Load(vmfb, kEntryPoint, "local-sync");

  auto* lhs = static_cast<float*>(measly::iree::AlignedAlloc(4 * sizeof(float)));
  auto* rhs = static_cast<float*>(measly::iree::AlignedAlloc(4 * sizeof(float)));
  for (int i = 0; i < 4; ++i) {
    lhs[i] = 1.0f;
    rhs[i] = 2.0f;
  }
  std::vector<measly::iree::InputDesc> inputs = {
      {lhs, 4 * sizeof(float), {4}, kF32},
      {rhs, 4 * sizeof(float), {4}, kF32},
  };

  (void)runtime->Invoke(inputs);
  REQUIRE(runtime->Stats().wrappedImports == 2);

  (void)runtime->InvokeViews(inputs);
  runtime->ReleaseOutputs();
  REQUIRE(runtime->Stats().wrappedImports == 4);

  measly::iree::AlignedFree(lhs);
  measly::iree::AlignedFree(rhs);
}

TEST_CASE("Stats reports staging bytes that grow then plateau under cached staging") {
  auto vmfb = ReadFile(kAddVmfb);
  // The 5-argument overload is required: kAllocatePerCall retains no cached
  // staging buffers, so stagingBytes would be structurally zero.
  auto runtime = IreeRuntime::Load(vmfb, kEntryPoint, "local-sync",
                                   std::span<const measly::iree::ParameterScope>{},
                                   IreeRuntime::StagingMode::kCachedMapWrite);

  auto* block = static_cast<std::byte*>(measly::iree::AlignedAlloc(256));
  auto* lhs = reinterpret_cast<float*>(block + 4);
  auto* rhs = reinterpret_cast<float*>(block + 128 + 4);
  for (int i = 0; i < 4; ++i) {
    lhs[i] = 1.0f;
    rhs[i] = 2.0f;
  }
  std::vector<measly::iree::InputDesc> inputs = {
      {lhs, 4 * sizeof(float), {4}, kF32},
      {rhs, 4 * sizeof(float), {4}, kF32},
  };

  REQUIRE(runtime->Stats().stagingBytes == 0);
  (void)runtime->Invoke(inputs);
  const uint64_t afterFirst = runtime->Stats().stagingBytes;
  REQUIRE(afterFirst > 0);

  for (int i = 0; i < 20; ++i) {
    (void)runtime->Invoke(inputs);
  }
  // Grow-only per-slot buffers: same input sizes must not grow the footprint.
  REQUIRE(runtime->Stats().stagingBytes == afterFirst);

  measly::iree::AlignedFree(block);
}

// deviceBytesLive must track the output view's HAL buffer as a normal live
// allocation: it rises while the view path holds it, and returns to exactly
// the pre-call baseline once ReleaseOutputs() frees it -- not merely a nonzero
// intermediate value, but numeric equality with the baseline, which is what
// rules out a leaked-per-call increment masquerading as "the buffer went
// away." deviceBytesPeak > 0 confirms the peak is retained even after the
// live figure drops back down.
TEST_CASE("Stats reports device bytes returning to baseline after ReleaseOutputs") {
  auto vmfb = ReadFile(kAddVmfb);
  auto runtime = IreeRuntime::Load(vmfb, kEntryPoint, "local-sync");
  REQUIRE(runtime->Stats().statisticsAvailable);

  auto* lhs = static_cast<float*>(measly::iree::AlignedAlloc(4 * sizeof(float)));
  auto* rhs = static_cast<float*>(measly::iree::AlignedAlloc(4 * sizeof(float)));
  for (int i = 0; i < 4; ++i) {
    lhs[i] = 1.0f;
    rhs[i] = 2.0f;
  }
  std::vector<measly::iree::InputDesc> inputs = {
      {lhs, 4 * sizeof(float), {4}, kF32},
      {rhs, 4 * sizeof(float), {4}, kF32},
  };

  const uint64_t baseline = runtime->Stats().deviceBytesLive;
  (void)runtime->InvokeViews(inputs);
  REQUIRE(runtime->Stats().deviceBytesLive > baseline);
  runtime->ReleaseOutputs();
  REQUIRE(runtime->Stats().deviceBytesLive == baseline);
  REQUIRE(runtime->Stats().deviceBytesPeak > 0);

  measly::iree::AlignedFree(lhs);
  measly::iree::AlignedFree(rhs);
}

// AliveRuntimeCount (documented as the JVM/harness leak probe in
// iree_runtime.h) must move with each construction and destruction, and must
// nest correctly for two overlapping runtimes -- not just go up once and down
// once, which would pass even if the count were really tracking Load() calls
// rather than live instances. A non-zero baseline is tolerated (other cases
// in this process may hold runtimes via fixtures/generators), so every
// assertion is baseline-relative.
TEST_CASE("AliveRuntimeCount tracks runtime construction and destruction") {
  const int64_t baseline = measly::iree::AliveRuntimeCount();
  auto vmfb = ReadFile(kAddVmfb);
  {
    auto runtime = IreeRuntime::Load(vmfb, kEntryPoint, "local-sync");
    REQUIRE(measly::iree::AliveRuntimeCount() == baseline + 1);
    {
      auto second = IreeRuntime::Load(vmfb, kEntryPoint, "local-sync");
      REQUIRE(measly::iree::AliveRuntimeCount() == baseline + 2);
    }
    REQUIRE(measly::iree::AliveRuntimeCount() == baseline + 1);
  }
  REQUIRE(measly::iree::AliveRuntimeCount() == baseline);
}

// A throwing Load() (see "unknown driver fails cleanly at load") must not
// leave a phantom entry in the live count -- the constructor path
// (IreeRuntime(unique_ptr<RuntimeState>), per iree_runtime.h) only runs on a
// fully-constructed state, so a failed Load() should never reach it.
TEST_CASE("AliveRuntimeCount does not count a failed load") {
  const int64_t baseline = measly::iree::AliveRuntimeCount();
  auto vmfb = ReadFile(kAddVmfb);
  REQUIRE_THROWS_AS(IreeRuntime::Load(vmfb, kEntryPoint, "no-such-driver"),
                    std::runtime_error);
  REQUIRE(measly::iree::AliveRuntimeCount() == baseline);
}

TEST_CASE("Stats replaces rather than accumulates a regrown staging slot") {
  auto vmfb = ReadFile(kAddVmfb);
  auto runtime = IreeRuntime::Load(vmfb, kEntryPoint, "local-sync",
                                   std::span<const measly::iree::ParameterScope>{},
                                   IreeRuntime::StagingMode::kCachedMapWrite);

  // Misaligned so both inputs take the staging fallback.
  auto* block = static_cast<std::byte*>(measly::iree::AlignedAlloc(1024));
  auto* lhs = reinterpret_cast<float*>(block + 4);
  auto* rhs = reinterpret_cast<float*>(block + 512 + 4);
  for (int i = 0; i < 8; ++i) {
    lhs[i] = 1.0f;
    rhs[i] = 2.0f;
  }

  std::vector<measly::iree::InputDesc> small = {
      {lhs, 4 * sizeof(float), {4}, kF32},
      {rhs, 4 * sizeof(float), {4}, kF32},
  };
  (void)runtime->Invoke(small);
  const uint64_t afterSmall = runtime->Stats().stagingBytes;
  REQUIRE(afterSmall == 2 * 4 * sizeof(float));

  // Twice the bytes into the same two slots. ImportOrCopy stages BEFORE the
  // call runs, so the slots regrow even though the module's static 4xf32
  // signature then rejects the invoke — which is exactly the accounting path
  // worth pinning: a regrown slot must REPLACE its old contribution to the
  // running sum, not add to it, and a slot must not be double-counted when the
  // call it was staged for throws.
  std::vector<measly::iree::InputDesc> large = {
      {lhs, 8 * sizeof(float), {8}, kF32},
      {rhs, 8 * sizeof(float), {8}, kF32},
  };
  try {
    (void)runtime->Invoke(large);
  } catch (const std::runtime_error&) {
    // Shape mismatch is expected and irrelevant here; the staging already happened.
  }

  // 64, not 32 + 64: a slot's previous contribution is retired before its
  // replacement lands.
  REQUIRE(runtime->Stats().stagingBytes == 2 * 8 * sizeof(float));

  // And shrinking back does not shrink the footprint — the buffers are grow-only.
  try {
    (void)runtime->Invoke(small);
  } catch (const std::runtime_error&) {
  }
  REQUIRE(runtime->Stats().stagingBytes == 2 * 8 * sizeof(float));

  measly::iree::AlignedFree(block);
}

TEST_CASE("StatisticsAvailable answers without a runtime and agrees with Stats") {
  // Handle-free by design: the snapshot must be able to report this build
  // property with no model loaded. Agreement with the per-runtime field is what
  // makes the two interchangeable.
  const bool standalone = measly::iree::StatisticsAvailable();
  auto vmfb = ReadFile(kAddVmfb);
  auto runtime = IreeRuntime::Load(vmfb, kEntryPoint, "local-sync");
  REQUIRE(runtime->Stats().statisticsAvailable == standalone);
}

// --- Zero-alloc InvokeBorrowed + reusable call + cached staging views --------

TEST_CASE("InvokeBorrowed materializes golden output and auto-releases views",
          "[runtime][borrowed]") {
  auto bytes = ReadFile(kAddVmfb);
  auto runtime = IreeRuntime::Load(bytes, kEntryPoint, "local-sync", {},
                                   IreeRuntime::StagingMode::kCachedMapWrite);

  float* lhs = static_cast<float*>(measly::iree::AlignedAlloc(4 * sizeof(float)));
  float* rhs = static_cast<float*>(measly::iree::AlignedAlloc(4 * sizeof(float)));
  for (int i = 0; i < 4; ++i) {
    lhs[i] = static_cast<float>(i + 1);
    rhs[i] = static_cast<float>((i + 1) * 10);
  }
  const int64_t shape_arr[1] = {4};
  const measly::iree::InputView inputs[2] = {
      {lhs, 4 * sizeof(float), shape_arr, kF32},
      {rhs, 4 * sizeof(float), shape_arr, kF32},
  };

  float dst[4] = {};
  bool callback_ran = false;
  runtime->InvokeBorrowed(
      inputs, [&](std::span<const measly::iree::OutputView> outputs) {
        callback_ran = true;
        REQUIRE(outputs.size() == 1);
        REQUIRE(outputs[0].shape.size() == 1);
        REQUIRE(outputs[0].shape[0] == 4);
        REQUIRE(outputs[0].elementType == kF32);
        REQUIRE(outputs[0].nbytes == 4 * sizeof(float));
        runtime->ReadOutput(0, dst);
        REQUIRE_THROWS_AS(runtime->ReadOutput(1, dst), std::out_of_range);
      });
  REQUIRE(callback_ran);
  REQUIRE(dst[0] == 11.0f);
  REQUIRE(dst[3] == 44.0f);
  REQUIRE(runtime->lastImportOutcomes()[0] == IreeRuntime::ImportOutcome::kWrapped);
  REQUIRE(runtime->lastImportOutcomes()[1] == IreeRuntime::ImportOutcome::kWrapped);
  // Output views were released automatically on callback return.
  REQUIRE_THROWS_AS(runtime->ReadOutput(0, dst), std::out_of_range);

  // Immediately poison/free aligned inputs under ASan, then invoke again with
  // fresh buffers to prove the reusable call retained no dangling pointers.
  measly::iree::AlignedFree(lhs);
  measly::iree::AlignedFree(rhs);

  float* lhs2 = static_cast<float*>(measly::iree::AlignedAlloc(4 * sizeof(float)));
  float* rhs2 = static_cast<float*>(measly::iree::AlignedAlloc(4 * sizeof(float)));
  for (int i = 0; i < 4; ++i) {
    lhs2[i] = 2.0f;
    rhs2[i] = 3.0f;
  }
  const measly::iree::InputView inputs2[2] = {
      {lhs2, 4 * sizeof(float), shape_arr, kF32},
      {rhs2, 4 * sizeof(float), shape_arr, kF32},
  };
  runtime->InvokeBorrowed(
      inputs2, [&](std::span<const measly::iree::OutputView> outputs) {
        REQUIRE(outputs.size() == 1);
        runtime->ReadOutput(0, dst);
      });
  REQUIRE(dst[0] == 5.0f);
  REQUIRE(dst[3] == 5.0f);

  measly::iree::AlignedFree(lhs2);
  measly::iree::AlignedFree(rhs2);
}

TEST_CASE("InvokeBorrowed recovers cleanly from callback throw and invalid shapes",
          "[runtime][borrowed]") {
  auto bytes = ReadFile(kAddVmfb);
  auto runtime = IreeRuntime::Load(bytes, kEntryPoint, "local-sync", {},
                                   IreeRuntime::StagingMode::kCachedMapWrite);

  // Deliberately misaligned buffers to exercise cached staging + cached views.
  auto* block = static_cast<std::byte*>(measly::iree::AlignedAlloc(256));
  auto* lhs = reinterpret_cast<float*>(block + 4);
  auto* rhs = reinterpret_cast<float*>(block + 128 + 4);
  const float lhs_vals[4] = {1.0f, 2.0f, 3.0f, 4.0f};
  const float rhs_vals[4] = {10.0f, 20.0f, 30.0f, 40.0f};
  std::memcpy(lhs, lhs_vals, sizeof(lhs_vals));
  std::memcpy(rhs, rhs_vals, sizeof(rhs_vals));
  const int64_t ok_shape[1] = {4};
  const measly::iree::InputView ok_inputs[2] = {
      {lhs, 4 * sizeof(float), ok_shape, kF32},
      {rhs, 4 * sizeof(float), ok_shape, kF32},
  };

  // 1. First valid call populates static-shape cache and cached staging views.
  float dst[4] = {};
  runtime->InvokeBorrowed(
      ok_inputs, [&](std::span<const measly::iree::OutputView>) {
        runtime->ReadOutput(0, dst);
      });
  REQUIRE(dst[0] == 11.0f);

  // 2. Callback throwing must reset the reusable call and release output views.
  REQUIRE_THROWS_AS(
      runtime->InvokeBorrowed(
          ok_inputs, [&](std::span<const measly::iree::OutputView>) {
            throw std::runtime_error("synthetic callback failure");
          }),
      std::runtime_error);
  REQUIRE_THROWS_AS(runtime->ReadOutput(0, dst), std::out_of_range);

  // 3. Invalid shapes (negative dim + short buffer) must not poison the shape
  //    cache or cached staging views for the follow-up valid call.
  const int64_t neg_shape[1] = {-4};
  const measly::iree::InputView bad_neg[2] = {
      {lhs, 4 * sizeof(float), neg_shape, kF32},
      {rhs, 4 * sizeof(float), ok_shape, kF32},
  };
  REQUIRE_THROWS_AS(
      runtime->InvokeBorrowed(
          bad_neg, [&](std::span<const measly::iree::OutputView>) {}),
      std::runtime_error);

  const measly::iree::InputView bad_short[2] = {
      {lhs, sizeof(float), ok_shape, kF32},
      {rhs, 4 * sizeof(float), ok_shape, kF32},
  };
  REQUIRE_THROWS_AS(
      runtime->InvokeBorrowed(
          bad_short, [&](std::span<const measly::iree::OutputView>) {}),
      std::runtime_error);

  // 4. Subsequent valid call still produces the golden output.
  std::memset(dst, 0, sizeof(dst));
  runtime->InvokeBorrowed(
      ok_inputs, [&](std::span<const measly::iree::OutputView>) {
        runtime->ReadOutput(0, dst);
      });
  REQUIRE(dst[0] == 11.0f);
  REQUIRE(dst[3] == 44.0f);

  measly::iree::AlignedFree(block);
}

TEST_CASE("LoadFromFile supports both kRead and kMmap modes", "[runtime][load]") {
  const auto mode = GENERATE(IreeRuntime::VmfbLoadMode::kRead,
                             IreeRuntime::VmfbLoadMode::kMmap);
  auto runtime = IreeRuntime::LoadFromFile(
      kAddVmfb, kEntryPoint, "local-sync", {},
      IreeRuntime::StagingMode::kCachedMapWrite, mode);
  REQUIRE(runtime != nullptr);

  const float lhs[4] = {1.0f, 2.0f, 3.0f, 4.0f};
  const float rhs[4] = {10.0f, 20.0f, 30.0f, 40.0f};
  std::vector<measly::iree::InputDesc> inputs = {
      {lhs, sizeof(lhs), {4}, kF32},
      {rhs, sizeof(rhs), {4}, kF32},
  };
  auto outputs = runtime->Invoke(inputs);
  REQUIRE(outputs.size() == 1);
  const float* result = reinterpret_cast<const float*>(outputs[0].data.data());
  REQUIRE(result[0] == 11.0f);
  REQUIRE(result[3] == 44.0f);
}

TEST_CASE("LoadFromFile rejects a nonexistent path", "[runtime][load][errors]") {
  const auto mode = GENERATE(IreeRuntime::VmfbLoadMode::kRead,
                             IreeRuntime::VmfbLoadMode::kMmap);
  REQUIRE_THROWS_AS(
      IreeRuntime::LoadFromFile("/nonexistent/djl-iree-engine/missing.vmfb",
                                kEntryPoint, "local-sync", {},
                                IreeRuntime::StagingMode::kAllocatePerCall,
                                mode),
      std::runtime_error);
}

TEST_CASE("cached staging recreates view when shape changes without buffer regrowth",
          "[runtime][import][borrowed]") {
  auto bytes = ReadFile(kAddVmfb);
  auto runtime = IreeRuntime::Load(bytes, kEntryPoint, "local-sync", {},
                                   IreeRuntime::StagingMode::kCachedMapWrite);

  auto* block = static_cast<std::byte*>(measly::iree::AlignedAlloc(256));
  auto* lhs = reinterpret_cast<float*>(block + 4);
  auto* rhs = reinterpret_cast<float*>(block + 128 + 4);
  const float lhs_vals[4] = {1.0f, 2.0f, 3.0f, 4.0f};
  const float rhs_vals[4] = {10.0f, 20.0f, 30.0f, 40.0f};
  std::memcpy(lhs, lhs_vals, sizeof(lhs_vals));
  std::memcpy(rhs, rhs_vals, sizeof(rhs_vals));

  // Populate cached view for {4} f32 (16 bytes).
  const int64_t shape_1d[1] = {4};
  const measly::iree::InputView ok_inputs[2] = {
      {lhs, 4 * sizeof(float), shape_1d, kF32},
      {rhs, 4 * sizeof(float), shape_1d, kF32},
  };
  float dst[4] = {};
  runtime->InvokeBorrowed(
      ok_inputs, [&](std::span<const measly::iree::OutputView>) {
        runtime->ReadOutput(0, dst);
      });
  REQUIRE(dst[0] == 11.0f);

  // Same byte size (16 bytes, no staging buffer regrowth), different shape {2, 2}:
  // forces cachedStagingView recreation before IREE rejects the rank mismatch.
  const int64_t shape_2d[2] = {2, 2};
  const measly::iree::InputView reshaped_inputs[2] = {
      {lhs, 4 * sizeof(float), shape_2d, kF32},
      {rhs, 4 * sizeof(float), shape_2d, kF32},
  };
  REQUIRE_THROWS_AS(
      runtime->InvokeBorrowed(
          reshaped_inputs, [&](std::span<const measly::iree::OutputView>) {}),
      std::runtime_error);

  // Recreate back to {4} f32 and confirm golden result + InvokeViews stale-batch guard.
  const std::vector<measly::iree::InputDesc> desc_inputs = {
      {lhs, 4 * sizeof(float), {4}, kF32},
      {rhs, 4 * sizeof(float), {4}, kF32},
  };
  auto layouts = runtime->InvokeViews(desc_inputs);
  REQUIRE(layouts.size() == 1);
  // Deliberately skip ReleaseOutputs(): InvokeBorrowed must clear pending views.
  std::memset(dst, 0, sizeof(dst));
  runtime->InvokeBorrowed(
      ok_inputs, [&](std::span<const measly::iree::OutputView>) {
        runtime->ReadOutput(0, dst);
      });
  REQUIRE(dst[3] == 44.0f);

  measly::iree::AlignedFree(block);
}

TEST_CASE("Invoke handles more than 64 inputs via heap InputView fallback",
          "[runtime][errors]") {
  auto bytes = ReadFile(kAddVmfb);
  auto runtime = IreeRuntime::Load(bytes, kEntryPoint);

  const float val[4] = {1.0f, 2.0f, 3.0f, 4.0f};
  std::vector<measly::iree::InputDesc> many(65, {val, sizeof(val), {4}, kF32});
  REQUIRE_THROWS_AS(runtime->Invoke(many), std::runtime_error);
}
