// Implementation of the measly::iree facade declared in iree_runtime.h --
// the middle layer of the JVM -> JNI -> IREE path. This file is where every
// IREE C API call in the facade actually happens: instance/device/session
// setup, parameter archive loading, input import/staging, and invoke/output
// handling. native/jni/ never calls into IREE directly; it only calls the
// types and functions this file defines.
#include "core/iree_runtime.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstring>
#include "core/aligned_alloc.h"
#include "core/iree_handles.h"
#include "core/iree_status.h"
#include "iree/hal/buffer_view_util.h"
#include "iree/io/file_contents.h"
#include "iree/io/file_handle.h"
#include "iree/io/formats/parser_registry.h"
#include "iree/io/parameter_index.h"
#include "iree/io/parameter_index_provider.h"
#include "iree/modules/hal/types.h"
#include "iree/modules/io/parameters/module.h"
#include "iree/runtime/api.h"

namespace measly::iree {

// iree_hal_dim_t is iree_host_size_t (64-bit unsigned on 64-bit targets).
// Valid tensor dimensions are non-negative and <= INT64_MAX, so layout
// compatibility lets InputView/OutputView pass shape pointers across IREE's C
// API without per-call temporary std::vector<iree_hal_dim_t> copies.
static_assert(sizeof(iree_hal_dim_t) == sizeof(int64_t),
              "iree_hal_dim_t/int64_t size mismatch");

namespace {
std::atomic<int64_t> g_runtimes_live{0};
}  // namespace

int64_t AliveRuntimeCount() {
  return g_runtimes_live.load(std::memory_order_relaxed);
}

bool StatisticsAvailable() {
#if IREE_STATISTICS_ENABLE
  return true;
#else
  return false;
#endif
}

// Per-input-slot state retained across calls on a runtime:
// - Static-shape validation cache: avoids repeating 64-bit division overflow
//   checks in RequireInputCoversShape when an input's shape and element type
//   are unchanged from the prior call.
// - Grow-only staging buffer + cached buffer view (kCached* modes): reuses
//   both the backing HAL buffer and its immutable buffer-view descriptor when
//   buffer capacity, shape, and element type are unchanged.
//
// Teardown ordering: cachedStagingView is declared AFTER stagingBuffer so the
// view releases its reference to the buffer before stagingBuffer releases.
struct InputSlot {
  std::vector<int64_t> validatedShape;
  int32_t validatedElementType = 0;
  uint64_t validatedRequiredBytes = 0;
  bool hasValidatedShape = false;

  BufferPtr stagingBuffer;
  iree_device_size_t stagingCapacity = 0;

  BufferViewPtr cachedStagingView;
  std::vector<int64_t> viewShape;
  int32_t viewElementType = 0;
};

// Teardown ordering: members destruct in reverse declaration order, and that
// reverse order is what keeps this safe. borrowedOutputPtrs and
// outputViewsScratch (non-owning) clear first; call (VM input/output lists)
// deinitializes before pendingOutputs and inputSlots; pendingOutputs and
// inputSlots release before session; session releases before device; device
// releases before instance -- each handle only ever tears down after
// everything that could reference it. Do not reorder these fields without
// re-checking that this dependency chain still holds; see also the per-field
// comments below on why vmfb is declared first.
struct RuntimeState {
  // Owns the flatbuffer backing memory — either an owned byte vector (from
  // Load()) or an IREE file-contents allocation/mapping (from LoadFromFile()).
  // append_bytecode_module_from_memory with a null allocator does NOT copy, so
  // whichever backing store is active must outlive |session|. Declared first so
  // both are destroyed last (after session, device, and instance).
  std::vector<std::byte> vmfb;
  FileContentsPtr vmfbFileContents;
  std::string entryPoint;
  InstancePtr instance;
  DevicePtr device;
  // No parameter-chain members here. IREE retains every level of the chain
  // internally (file handle <- index <- provider <- io_parameters module <-
  // session/context), so the caller holds none of it -- the file/index/
  // provider/module are scoped locally inside Load's parameter-loading block
  // and released before Load returns. Maintainer rule: IREE retains every
  // level; hold nothing. Verified under ASan by deliberate-drop probing; see
  // the ownership table and the FILE-backed differential in
  // docs/2026-07-25-irpa-spike-findings.md for the full evidence.
  SessionPtr session;
  // Resolved once at Load() to avoid per-call function-name lookup.
  iree_vm_function_t entryFunction{};
  std::vector<IreeRuntime::ImportOutcome> lastImportOutcomes;

  // Cumulative import outcomes, for the observability snapshot. Updated once
  // per call in RunCallInPlace, which is the single input-preparation path for
  // Invoke, InvokeViews, and InvokeBorrowed. Atomic with relaxed ordering:
  // RunCallInPlace writes them from the model's thread while Stats() may read
  // them from a monitoring poll, and a bare uint64_t would be a data race.
  // Relaxed is sufficient — each counter is a standalone cumulative count with
  // no ordering constraints against the read side.
  std::atomic<uint64_t> wrappedImports{0};
  std::atomic<uint64_t> stagedImports{0};

  // Staged-input fallback policy. The cached modes retain one grow-only
  // staging buffer (and cached buffer view) PER INPUT SLOT for the runtime's
  // lifetime — see ImportOrStageInput. Lock-free by contract:
  // Invoke/InvokeViews/InvokeBorrowed are single-flight per model (README:
  // forward() is not thread-safe on the same model).
  IreeRuntime::StagingMode stagingMode = IreeRuntime::StagingMode::kAllocatePerCall;
  std::vector<InputSlot> inputSlots;

  // Running sum of InputSlot::stagingCapacity, maintained alongside it in
  // ImportOrStageInput. Stats() reads THIS rather than iterating inputSlots,
  // which would be a data race: the vector reallocates on resize() and its
  // elements are written on every slot regrowth, both from the model's thread,
  // while a monitoring poll reads from another. One relaxed fetch_add on the
  // rare growth path keeps stagingBytes exact at all times.
  std::atomic<uint64_t> stagingBytesTotal{0};

  // Output views retained by InvokeViews() until ReleaseOutputs(). Every
  // invoke entry point clears this first (stale-batch guard), so a caller that
  // forgets ReleaseOutputs leaks nothing and double-release is impossible.
  std::vector<BufferViewPtr> pendingOutputs;

  // Reusable call state (pre-allocated input/output iree_vm_list_t), reset via
  // iree_runtime_call_reset on every call exit (normal or throw) so no input
  // or output buffer views ever linger between calls.
  CallGuard call;

  // Non-owning scratch buffers used strictly during InvokeBorrowed()'s
  // synchronous callback; cleared before call is reset. Retains capacity
  // across calls so steady-state InvokeBorrowed() does zero heap allocations.
  std::vector<iree_hal_buffer_view_t*> borrowedOutputPtrs;
  std::vector<OutputView> outputViewsScratch;
};

IreeRuntime::IreeRuntime(std::unique_ptr<RuntimeState> state)
    : state_(std::move(state)) {
  // Incremented here rather than in Load() so a construction that never
  // happens — a throwing Load — is never counted.
  ++g_runtimes_live;
}

IreeRuntime::~IreeRuntime() { --g_runtimes_live; }

std::unique_ptr<IreeRuntime> IreeRuntime::Load(std::span<const std::byte> vmfb,
                                               std::string_view entryPoint,
                                               std::string_view driver) {
  return Load(vmfb, entryPoint, driver, std::span<const ParameterScope>{});
}

std::unique_ptr<IreeRuntime> IreeRuntime::Load(
    std::span<const std::byte> vmfb, std::string_view entryPoint,
    std::string_view driver, std::span<const ParameterScope> parameters) {
  return Load(vmfb, entryPoint, driver, parameters, StagingMode::kAllocatePerCall);
}

namespace {

// Shared setup for Load() and LoadFromFile(): assumes |state| already owns its
// flatbuffer backing store (state->vmfb or state->vmfbFileContents), which is
// passed as |vmfb_span| and must outlive state->session.
std::unique_ptr<IreeRuntime> InitializeRuntimeState(
    std::unique_ptr<RuntimeState> state, iree_const_byte_span_t vmfb_span,
    std::string_view driver, std::span<const ParameterScope> parameters) {
  iree_runtime_instance_options_t options;
  iree_runtime_instance_options_initialize(&options);
  iree_runtime_instance_options_use_all_available_drivers(&options);

  iree_runtime_instance_t* raw_instance = nullptr;
  IREE_CHECK_OR_THROW(iree_runtime_instance_create(
      &options, iree_allocator_system(), &raw_instance));
  state->instance.reset(raw_instance);

  iree_hal_device_t* raw_device = nullptr;
  // Driver selection: "local-sync" (the default) runs the invoke inline on
  // the calling thread; "local-task" dispatches through a worker pool. Both
  // are compiled into this linked runtime (see
  // iree_runtime_instance_options_use_all_available_drivers above), so the
  // choice is a runtime string, not a build-time one; an unrecognized driver
  // name is rejected by try_create_default_device below with a thrown
  // std::runtime_error, not a silent fallback to the default.
  //
  // Copy into a std::string: std::string_view is not guaranteed null-terminated,
  // so we need a contiguous, sized buffer to hand IREE (same reasoning as
  // entryPoint above) — do not collapse this to iree_make_cstring_view(driver.data()).
  std::string driver_name(driver);
  IREE_CHECK_OR_THROW(iree_runtime_instance_try_create_default_device(
      state->instance.get(),
      iree_make_string_view(driver_name.data(), driver_name.size()),
      &raw_device));
  state->device.reset(raw_device);

  iree_runtime_session_options_t session_options;
  iree_runtime_session_options_initialize(&session_options);
  iree_runtime_session_t* raw_session = nullptr;
  IREE_CHECK_OR_THROW(iree_runtime_session_create_with_device(
      state->instance.get(), &session_options, state->device.get(),
      iree_allocator_system(), &raw_session));
  state->session.reset(raw_session);

  // Parameter archives, if any. This MUST happen before the bytecode module is
  // appended: import resolution runs when the bytecode module is registered
  // against the modules already in the context.
  if (!parameters.empty()) {
    std::vector<iree_io_parameter_provider_t*> raw_providers;
    raw_providers.reserve(parameters.size());
    // Locally scoped: the io_parameters module retains each provider (verified
    // under ASan), so nothing here needs to outlive this block.
    std::vector<ParameterProviderPtr> scoped_providers;
    scoped_providers.reserve(parameters.size());

    for (const auto& param : parameters) {
      // 1. Open the archive. RANDOM_ACCESS is the mode used for the pread(2)s
      //    that later fetch parameter spans (hal/utils/fd_file.c:311) -- IREE
      //    only mmaps this file transiently, inside iree_io_parse_file_index
      //    below, to parse the index (irpa_parser.c:334), then unmaps it.
      //    Locally scoped: the parameter index retains the file handle for
      //    every FILE-backed entry it is given (verified by source reading,
      //    io/parameter_index.c:185, FILE branch).
      iree_io_file_handle_t* raw_file = nullptr;
      IREE_CHECK_OR_THROW(iree_io_file_handle_open(
          IREE_IO_FILE_MODE_READ | IREE_IO_FILE_MODE_RANDOM_ACCESS,
          iree_make_string_view(param.path.data(), param.path.size()),
          iree_allocator_system(), &raw_file));
      FileHandlePtr scoped_file(raw_file);

      // 2. Parse it into an index. The path is passed too so the registry can
      //    pick a parser by extension. Locally scoped: the index provider
      //    retains the index (verified under ASan).
      iree_io_parameter_index_t* raw_index = nullptr;
      IREE_CHECK_OR_THROW(
          iree_io_parameter_index_create(iree_allocator_system(), &raw_index));
      ParameterIndexPtr scoped_index(raw_index);
      IREE_CHECK_OR_THROW(iree_io_parse_file_index(
          iree_make_string_view(param.path.data(), param.path.size()),
          scoped_file.get(), scoped_index.get(),
          iree_allocator_system()));
      // Explicit release right here: the index has already retained the handle.
      scoped_file.reset();

      // 3. Wrap in a provider bound to the caller's scope name.
      iree_io_parameter_provider_t* raw_provider = nullptr;
      IREE_CHECK_OR_THROW(iree_io_parameter_index_provider_create(
          iree_make_string_view(param.scope.data(), param.scope.size()),
          scoped_index.get(),
          IREE_IO_PARAMETER_INDEX_PROVIDER_DEFAULT_MAX_CONCURRENT_OPERATIONS,
          iree_allocator_system(), &raw_provider));
      scoped_providers.emplace_back(raw_provider);
      raw_providers.push_back(scoped_providers.back().get());
    }

    // 4. One module for all providers -- module_create takes an array, so
    //    multiple scopes need one module, not several. Locally scoped: the
    //    session/context retains the module (verified under ASan).
    iree_vm_module_t* raw_module = nullptr;
    IREE_CHECK_OR_THROW(iree_io_parameters_module_create(
        iree_runtime_instance_vm_instance(state->instance.get()),
        raw_providers.size(), raw_providers.data(), iree_allocator_system(),
        &raw_module));
    VmModulePtr scoped_module(raw_module);

    // 5. Append BEFORE the bytecode module.
    IREE_CHECK_OR_THROW(iree_runtime_session_append_module(
        state->session.get(), scoped_module.get()));
    // scoped_module releases here, before Load returns.
  }

  IREE_CHECK_OR_THROW(iree_runtime_session_append_bytecode_module_from_memory(
      state->session.get(), vmfb_span, iree_allocator_null()));

  // Resolve the entry point once at load time (failing fast if missing) and
  // initialize the reusable call state (pre-allocating input/output VM lists).
  IREE_CHECK_OR_THROW(iree_runtime_session_lookup_function(
      state->session.get(),
      iree_make_string_view(state->entryPoint.data(), state->entryPoint.size()),
      &state->entryFunction));
  IREE_CHECK_OR_THROW(iree_runtime_call_initialize(
      state->session.get(), state->entryFunction, state->call.get()));
  state->call.mark_initialized();

  return std::make_unique<IreeRuntime>(std::move(state));
}

}  // namespace

std::unique_ptr<IreeRuntime> IreeRuntime::Load(
    std::span<const std::byte> vmfb, std::string_view entryPoint,
    std::string_view driver, std::span<const ParameterScope> parameters,
    IreeRuntime::StagingMode staging) {
  std::vector<std::byte> copy(vmfb.begin(), vmfb.end());
  return Load(std::move(copy), entryPoint, driver, parameters, staging);
}

std::unique_ptr<IreeRuntime> IreeRuntime::Load(
    std::vector<std::byte>&& vmfb, std::string_view entryPoint,
    std::string_view driver, std::span<const ParameterScope> parameters,
    IreeRuntime::StagingMode staging) {
  auto state = std::make_unique<RuntimeState>();
  state->stagingMode = staging;
  state->vmfb = std::move(vmfb);
  state->entryPoint = std::string(entryPoint);
  const iree_const_byte_span_t vmfb_span =
      iree_make_const_byte_span(state->vmfb.data(), state->vmfb.size());
  return InitializeRuntimeState(std::move(state), vmfb_span, driver, parameters);
}

std::unique_ptr<IreeRuntime> IreeRuntime::LoadFromFile(
    std::string_view vmfbPath, std::string_view entryPoint,
    std::string_view driver, std::span<const ParameterScope> parameters,
    IreeRuntime::StagingMode staging, IreeRuntime::VmfbLoadMode loadMode) {
  auto state = std::make_unique<RuntimeState>();
  state->stagingMode = staging;
  state->entryPoint = std::string(entryPoint);

  iree_io_file_contents_t* raw_contents = nullptr;
  const iree_string_view_t path_view =
      iree_make_string_view(vmfbPath.data(), vmfbPath.size());
  if (loadMode == VmfbLoadMode::kMmap) {
    IREE_CHECK_OR_THROW(iree_io_file_contents_map(
        path_view, IREE_IO_FILE_ACCESS_READ, iree_allocator_system(),
        &raw_contents));
  } else {
    IREE_CHECK_OR_THROW(iree_io_file_contents_read(
        path_view, iree_allocator_system(), &raw_contents));
  }
  state->vmfbFileContents.reset(raw_contents);
  // Capture the span BEFORE moving |state|: C++ argument evaluation order is
  // unspecified, so std::move(state) can null |state| before evaluating
  // state->vmfbFileContents (caught by UBSan on aarch64).
  const iree_const_byte_span_t vmfb_span =
      state->vmfbFileContents->const_buffer;
  return InitializeRuntimeState(std::move(state), vmfb_span, driver,
                                parameters);
}

std::span<const IreeRuntime::ImportOutcome> IreeRuntime::lastImportOutcomes() const {
  return state_->lastImportOutcomes;
}

RuntimeStats IreeRuntime::Stats() const {
  RuntimeStats out{};
  out.wrappedImports = state_->wrappedImports.load(std::memory_order_relaxed);
  out.stagedImports = state_->stagedImports.load(std::memory_order_relaxed);

  // Lock-free and exact: one relaxed load of the running sum ImportOrCopy
  // maintains. Reading state_->cachedStagingSizes directly would race the
  // model's thread — see RuntimeState::stagingBytesTotal.
  out.stagingBytes = state_->stagingBytesTotal.load(std::memory_order_relaxed);

  out.statisticsAvailable = StatisticsAvailable();
#if IREE_STATISTICS_ENABLE
  iree_hal_allocator_statistics_t stats;
  memset(&stats, 0, sizeof(stats));
  iree_hal_allocator_query_statistics(
      iree_hal_device_allocator(state_->device.get()), &stats);
  out.deviceBytesPeak = static_cast<uint64_t>(stats.device_bytes_peak);
  // freed can never exceed allocated, but clamp rather than underflow a
  // uint64_t if a future allocator implementation disagrees.
  out.deviceBytesLive =
      stats.device_bytes_allocated >= stats.device_bytes_freed
          ? static_cast<uint64_t>(stats.device_bytes_allocated -
                                  stats.device_bytes_freed)
          : 0;
#else
  // Statistics compiled out: report the literal figure 0, not a sentinel.
  // statisticsAvailable (set above) is what actually tells the caller these
  // two fields are meaningless; the "-1 = unavailable" convention some
  // callers use is applied above this layer (IreeSymbolBlock.toStats() on the
  // Java side), not here -- this facade only ever reports a real byte count
  // or 0-because-not-compiled-in, never a negative sentinel of its own.
  out.deviceBytesPeak = 0;
  out.deviceBytesLive = 0;
#endif

  return out;
}

namespace {

// Throws unless the caller's buffer covers every byte its declared shape and
// element type make IREE read. Borrows |input| for the duration of the call;
// retains nothing.
//
// The shape, not nbytes, is what IREE sizes reads from, and it only polices the
// mismatch on some paths: the zero-copy import and the cached staging modes
// already fail inside IREE (measured against add.vmfb), but kAllocatePerCall
// sizes its staging buffer from the shape and copies just nbytes into it, so a
// short buffer runs the kernel over uninitialized allocator memory and can
// return stale bytes in the outputs (GHSA-cqqg-r2fh-7jjm, where the short
// buffer came from a 32-bit wrap on the Java side). Checking here covers every
// path the same way, ahead of any allocation.
//
// Static-shape fast path: when |input|'s shape and elementType match the last
// validated call for this slot, reuse the cached required byte count instead of
// repeating the per-dim overflow divisions. Cache is populated ONLY after full
// validation succeeds, so an invalid shape never poisons recovery on a later
// valid call.
//
// The arithmetic is overflow-checked by division rather than with
// __builtin_mul_overflow, which MSVC lacks. A negative dimension is rejected
// before it can become a huge unsigned one inside IREE. Element types with a
// zero bit count (opaque, or an unknown tag) give a minimum of zero and are
// left to IREE's own type check.
void RequireInputCoversShape(const InputView& input, size_t input_index,
                             InputSlot& slot) {
  if (slot.hasValidatedShape &&
      slot.validatedElementType == input.elementType &&
      slot.validatedShape.size() == input.shape.size() &&
      std::equal(slot.validatedShape.begin(), slot.validatedShape.end(),
                 input.shape.begin())) {
    if (static_cast<uint64_t>(input.nbytes) < slot.validatedRequiredBytes) {
      throw std::runtime_error("input " + std::to_string(input_index) +
                               " buffer holds " + std::to_string(input.nbytes) +
                               " bytes but its shape needs " +
                               std::to_string(slot.validatedRequiredBytes));
    }
    return;
  }

  constexpr uint64_t kMax = UINT64_MAX;
  uint64_t bits = iree_hal_element_bit_count(
      static_cast<iree_hal_element_type_t>(input.elementType));
  for (const int64_t dim : input.shape) {
    if (dim < 0) {
      throw std::runtime_error("input " + std::to_string(input_index) +
                               " has a negative dimension");
    }
    const uint64_t d = static_cast<uint64_t>(dim);
    if (d != 0 && bits > kMax / d) {
      throw std::runtime_error("input " + std::to_string(input_index) +
                               " shape overflows a 64-bit byte count");
    }
    bits *= d;
  }
  // Round up: a packed sub-byte tensor still occupies its final partial byte.
  const uint64_t required = bits / 8 + (bits % 8 != 0 ? 1 : 0);
  if (static_cast<uint64_t>(input.nbytes) < required) {
    throw std::runtime_error("input " + std::to_string(input_index) + " buffer holds " +
                             std::to_string(input.nbytes) + " bytes but its shape needs " +
                             std::to_string(required));
  }

  slot.validatedShape.assign(input.shape.begin(), input.shape.end());
  slot.validatedElementType = input.elementType;
  slot.validatedRequiredBytes = required;
  slot.hasValidatedShape = true;
}

// Ensures the reusable iree_runtime_call_t (and optional borrowed output ptr
// scratch) is always reset when leaving an invoke scope, including on throws,
// so no borrowed input buffers or output views ever linger between calls.
class CallResetGuard {
 public:
  explicit CallResetGuard(
      iree_runtime_call_t* call,
      std::vector<iree_hal_buffer_view_t*>* borrowed_outputs = nullptr)
      : call_(call), borrowed_outputs_(borrowed_outputs) {}
  ~CallResetGuard() {
    if (borrowed_outputs_ != nullptr) {
      borrowed_outputs_->clear();
    }
    iree_runtime_call_reset(call_);
  }
  CallResetGuard(const CallResetGuard&) = delete;
  CallResetGuard& operator=(const CallResetGuard&) = delete;

 private:
  iree_runtime_call_t* call_;
  std::vector<iree_hal_buffer_view_t*>* borrowed_outputs_;
};

// Batches per-input import outcome increments into at most two relaxed atomic
// fetch_adds per invoke, while still flushing partial counts if a later input
// throws inside the preparation loop.
class ImportCounterFlusher {
 public:
  explicit ImportCounterFlusher(RuntimeState& state) : state_(state) {}
  ~ImportCounterFlusher() { Flush(); }

  void record(IreeRuntime::ImportOutcome outcome) {
    if (outcome == IreeRuntime::ImportOutcome::kWrapped) {
      ++wrapped_;
    } else {
      ++staged_;
    }
  }

  void Flush() {
    if (wrapped_ != 0) {
      state_.wrappedImports.fetch_add(wrapped_, std::memory_order_relaxed);
      wrapped_ = 0;
    }
    if (staged_ != 0) {
      state_.stagedImports.fetch_add(staged_, std::memory_order_relaxed);
      staged_ = 0;
    }
  }

 private:
  RuntimeState& state_;
  uint64_t wrapped_ = 0;
  uint64_t staged_ = 0;
};

// Attempts a zero-copy import of host memory and pushes the resulting buffer
// view directly into |call|; falls back to a staged copy when alignment or
// allocator preconditions are unmet. `call->inputs` retains the pushed view
// until CallResetGuard resets the call.
void ImportOrStageInput(iree_hal_device_t* device,
                        iree_hal_allocator_t* allocator,
                        iree_runtime_call_t* call, const InputView& input,
                        InputSlot& slot, RuntimeState& state,
                        IreeRuntime::ImportOutcome* out_outcome) {
  // RequireInputCoversShape has already rejected negative dims; combined with
  // static_assert(sizeof(iree_hal_dim_t) == sizeof(int64_t)), we can pass the
  // shape span directly without allocating a temporary vector.
  const iree_hal_dim_t* shape_dims =
      input.shape.empty()
          ? nullptr
          : reinterpret_cast<const iree_hal_dim_t*>(input.shape.data());
  const iree_host_size_t shape_rank = input.shape.size();

  iree_hal_buffer_params_t params = {};
  params.type = IREE_HAL_MEMORY_TYPE_DEVICE_LOCAL | IREE_HAL_MEMORY_TYPE_HOST_VISIBLE;
  params.usage = IREE_HAL_BUFFER_USAGE_DEFAULT | IREE_HAL_BUFFER_USAGE_MAPPING;
  params.access = IREE_HAL_MEMORY_ACCESS_ALL;

  // 1. Fast alignment pre-check before calling iree_hal_allocator_import_buffer.
  //    IREE's heap allocator unconditionally rejects pointers below
  //    IREE_HAL_HEAP_BUFFER_ALIGNMENT (64, buffer_heap.c:183) by heap-allocating
  //    an iree_status_t error payload. Skipping the doomed call on misaligned
  //    pointers (the common case for default JDK direct ByteBuffers) avoids one
  //    heap status alloc/free per unaligned input per call, with identical
  //    kStaged semantics. Aligned pointers still go through import_buffer and
  //    fall back cleanly if the allocator ever refuses for another reason.
  const bool is_aligned =
      (reinterpret_cast<uintptr_t>(input.data) & (kBufferAlignment - 1)) == 0;
  if (is_aligned) {
    iree_hal_external_buffer_t external = {};
    external.type = IREE_HAL_EXTERNAL_BUFFER_TYPE_HOST_ALLOCATION;
    external.flags = IREE_HAL_EXTERNAL_BUFFER_FLAG_NONE;
    external.size = static_cast<iree_device_size_t>(input.nbytes);
    external.handle.host_allocation.ptr = const_cast<void*>(input.data);

    iree_hal_buffer_t* imported = nullptr;
    iree_status_t import_status = iree_hal_allocator_import_buffer(
        allocator, params, &external,
        iree_hal_buffer_release_callback_null(), &imported);

    if (iree_status_is_ok(import_status)) {
      iree_status_ignore(import_status);
      iree_hal_buffer_view_t* raw_view = nullptr;
      iree_status_t view_status = iree_hal_buffer_view_create(
          imported, shape_rank, shape_dims,
          static_cast<iree_hal_element_type_t>(input.elementType),
          IREE_HAL_ENCODING_TYPE_DENSE_ROW_MAJOR, iree_allocator_system(),
          &raw_view);
      // The view retains the buffer; drop our own reference either way.
      iree_hal_buffer_release(imported);
      IREE_CHECK_OR_THROW(view_status);
      BufferViewPtr view(raw_view);
      IREE_CHECK_OR_THROW(
          iree_runtime_call_inputs_push_back_buffer_view(call, view.get()));
      *out_outcome = IreeRuntime::ImportOutcome::kWrapped;
      return;
    }

    // Import refused: consume the status so its heap payload cannot leak.
    iree_status_free(import_status);
  }

  // 2. Staged copy fallback.
  if (state.stagingMode == IreeRuntime::StagingMode::kAllocatePerCall) {
    iree_hal_buffer_view_t* raw_view = nullptr;
    IREE_CHECK_OR_THROW(iree_hal_buffer_view_allocate_buffer_copy(
        device, allocator, shape_rank, shape_dims,
        static_cast<iree_hal_element_type_t>(input.elementType),
        IREE_HAL_ENCODING_TYPE_DENSE_ROW_MAJOR, params,
        iree_make_const_byte_span(input.data, input.nbytes), &raw_view));
    BufferViewPtr view(raw_view);
    IREE_CHECK_OR_THROW(
        iree_runtime_call_inputs_push_back_buffer_view(call, view.get()));
  } else {
    // Cached staging: one grow-only buffer + cached buffer view per input SLOT,
    // reused across calls. Per-slot (not a single shared buffer) is
    // load-bearing so earlier inputs in the same call are never clobbered.
    if (slot.stagingBuffer == nullptr || slot.stagingCapacity < input.nbytes) {
      // Release the cached view BEFORE retiring the outgoing buffer so the old
      // view never keeps the old buffer alive or points past a failed growth.
      slot.cachedStagingView.reset();
      slot.viewShape.clear();
      slot.viewElementType = 0;

      // Retire the outgoing buffer and its contribution to the running sum
      // together, BEFORE attempting the new allocation. IREE_CHECK_OR_THROW
      // below can leave this slot empty, and dropping the contribution first
      // keeps stagingBytesTotal exact and prevents subtraction underflow.
      slot.stagingBuffer.reset();
      state.stagingBytesTotal.fetch_sub(
          static_cast<uint64_t>(slot.stagingCapacity),
          std::memory_order_relaxed);
      slot.stagingCapacity = 0;

      iree_hal_buffer_t* raw_buffer = nullptr;
      IREE_CHECK_OR_THROW(iree_hal_allocator_allocate_buffer(
          allocator, params, static_cast<iree_device_size_t>(input.nbytes),
          &raw_buffer));
      slot.stagingBuffer.reset(raw_buffer);
      slot.stagingCapacity = static_cast<iree_device_size_t>(input.nbytes);
      state.stagingBytesTotal.fetch_add(
          static_cast<uint64_t>(slot.stagingCapacity),
          std::memory_order_relaxed);
    }

    if (state.stagingMode == IreeRuntime::StagingMode::kCachedMapWrite) {
      IREE_CHECK_OR_THROW(iree_hal_buffer_map_write(
          slot.stagingBuffer.get(), 0, input.data,
          static_cast<iree_device_size_t>(input.nbytes)));
    } else {
      IREE_CHECK_OR_THROW(iree_hal_device_transfer_h2d(
          device, input.data, slot.stagingBuffer.get(), 0,
          static_cast<iree_device_size_t>(input.nbytes),
          IREE_HAL_TRANSFER_BUFFER_FLAG_DEFAULT, iree_infinite_timeout()));
    }

    // Reuse the immutable buffer view whenever the backing staging buffer did
    // not reallocate and shape + element type are unchanged.
    const bool view_matches =
        slot.cachedStagingView != nullptr &&
        slot.viewElementType == input.elementType &&
        slot.viewShape.size() == input.shape.size() &&
        std::equal(slot.viewShape.begin(), slot.viewShape.end(),
                   input.shape.begin());
    if (!view_matches) {
      slot.cachedStagingView.reset();
      slot.viewShape.clear();
      slot.viewElementType = 0;
      iree_hal_buffer_view_t* raw_view = nullptr;
      IREE_CHECK_OR_THROW(iree_hal_buffer_view_create(
          slot.stagingBuffer.get(), shape_rank, shape_dims,
          static_cast<iree_hal_element_type_t>(input.elementType),
          IREE_HAL_ENCODING_TYPE_DENSE_ROW_MAJOR, iree_allocator_system(),
          &raw_view));
      slot.cachedStagingView.reset(raw_view);
      slot.viewShape.assign(input.shape.begin(), input.shape.end());
      slot.viewElementType = input.elementType;
    }

    IREE_CHECK_OR_THROW(iree_runtime_call_inputs_push_back_buffer_view(
        call, slot.cachedStagingView.get()));
  }
  *out_outcome = IreeRuntime::ImportOutcome::kStaged;
}

// Validates all inputs, prepares them into state.call, invokes synchronously,
// and immediately clears state.call's inputs list so borrowed host buffers are
// released as soon as execution completes. Caller MUST hold a CallResetGuard
// over state.call to release outputs on scope exit.
void RunCallInPlace(RuntimeState& state, std::span<const InputView> inputs) {
  if (state.inputSlots.size() < inputs.size()) {
    state.inputSlots.resize(inputs.size());
  }
  // All inputs up front, so a rejected one costs no IREE call or staging work.
  for (size_t i = 0; i < inputs.size(); ++i) {
    RequireInputCoversShape(inputs[i], i, state.inputSlots[i]);
  }

  iree_hal_allocator_t* allocator =
      iree_runtime_session_device_allocator(state.session.get());

  state.lastImportOutcomes.assign(inputs.size(), IreeRuntime::ImportOutcome::kStaged);

  {
    ImportCounterFlusher counter_flusher(state);
    for (size_t i = 0; i < inputs.size(); ++i) {
      ImportOrStageInput(state.device.get(), allocator, state.call.get(),
                         inputs[i], state.inputSlots[i], state,
                         &state.lastImportOutcomes[i]);
      counter_flusher.record(state.lastImportOutcomes[i]);
    }
  }

  IREE_CHECK_OR_THROW(iree_runtime_call_invoke(state.call.get(), /*flags=*/0));

  // Drop every input buffer-view ref immediately upon completion so no
  // imported host buffer outlives execution even during output materialization.
  IREE_CHECK_OR_THROW(
      iree_vm_list_resize(iree_runtime_call_inputs(state.call.get()), 0));
}

// Adapts owning InputDescs into non-owning InputViews without heap allocation
// for models with <= 64 inputs.
template <typename Fn>
decltype(auto) WithInputViews(std::span<const InputDesc> descs, Fn&& fn) {
  constexpr size_t kStackInputs = 64;
  std::array<InputView, kStackInputs> stack_views;
  std::vector<InputView> heap_views;
  InputView* views = stack_views.data();
  if (descs.size() > kStackInputs) {
    heap_views.resize(descs.size());
    views = heap_views.data();
  }
  for (size_t i = 0; i < descs.size(); ++i) {
    views[i] = InputView{descs[i].data, descs[i].nbytes, descs[i].shape,
                         descs[i].elementType};
  }
  return fn(std::span<const InputView>(views, descs.size()));
}

}  // namespace

std::vector<OutputBuffer> IreeRuntime::Invoke(std::span<const InputDesc> inputs) {
  // Stale-batch guard: a prior InvokeViews without ReleaseOutputs cannot leak
  // or double-release — the next call clears the pending views first.
  state_->pendingOutputs.clear();

  return WithInputViews(inputs, [&](std::span<const InputView> input_views) {
    CallResetGuard reset_guard(state_->call.get());
    RunCallInPlace(*state_, input_views);

    iree_vm_list_t* outputs_list = iree_runtime_call_outputs(state_->call.get());
    const iree_host_size_t output_count = iree_vm_list_size(outputs_list);

    // Copy out. The owning Invoke materializes every output before returning —
    // nothing IREE-side outlives the caller's owning buffers.
    std::vector<OutputBuffer> outputs;
    outputs.reserve(output_count);
    for (iree_host_size_t i = 0; i < output_count; ++i) {
      iree_hal_buffer_view_t* view =
          iree_vm_list_get_buffer_view_assign(outputs_list, i);
      if (view == nullptr) {
        throw std::runtime_error("output " + std::to_string(i) +
                                 " is not a HAL buffer view");
      }
      OutputBuffer out;
      out.elementType =
          static_cast<int32_t>(iree_hal_buffer_view_element_type(view));
      const iree_host_size_t rank = iree_hal_buffer_view_shape_rank(view);
      const iree_hal_dim_t* dims = iree_hal_buffer_view_shape_dims(view);
      out.shape.assign(dims, dims + rank);

      const iree_device_size_t nbytes = iree_hal_buffer_view_byte_length(view);
      out.data.resize(static_cast<size_t>(nbytes));
      // CPU host memory is coherent, so this is a straight copy. A non-CPU
      // backend would need an invalidate-range before reading.
      IREE_CHECK_OR_THROW(iree_hal_buffer_map_read(
          iree_hal_buffer_view_buffer(view), 0, out.data.data(), nbytes));

      outputs.push_back(std::move(out));
    }

    return outputs;
  });
}

std::vector<OutputLayout> IreeRuntime::InvokeViews(std::span<const InputDesc> inputs) {
  state_->pendingOutputs.clear();  // stale-batch guard, same as Invoke

  return WithInputViews(inputs, [&](std::span<const InputView> input_views) {
    CallResetGuard reset_guard(state_->call.get());
    RunCallInPlace(*state_, input_views);

    iree_vm_list_t* outputs_list = iree_runtime_call_outputs(state_->call.get());
    const iree_host_size_t output_count = iree_vm_list_size(outputs_list);

    state_->pendingOutputs.reserve(output_count);
    std::vector<OutputLayout> layouts;
    layouts.reserve(output_count);
    for (iree_host_size_t i = 0; i < output_count; ++i) {
      iree_hal_buffer_view_t* retained =
          iree_vm_list_get_buffer_view_retain(outputs_list, i);
      if (retained == nullptr) {
        state_->pendingOutputs.clear();
        throw std::runtime_error("output " + std::to_string(i) +
                                 " is not a HAL buffer view");
      }
      state_->pendingOutputs.emplace_back(retained);

      OutputLayout layout;
      layout.elementType =
          static_cast<int32_t>(iree_hal_buffer_view_element_type(retained));
      const iree_host_size_t rank = iree_hal_buffer_view_shape_rank(retained);
      const iree_hal_dim_t* dims = iree_hal_buffer_view_shape_dims(retained);
      layout.shape.assign(dims, dims + rank);
      layout.nbytes =
          static_cast<uint64_t>(iree_hal_buffer_view_byte_length(retained));
      layouts.push_back(std::move(layout));
    }
    return layouts;
  });
}

void IreeRuntime::InvokeBorrowed(std::span<const InputView> inputs,
                                 OutputCallback callback, void* user_data) {
  state_->pendingOutputs.clear();  // stale-batch guard
  CallResetGuard reset_guard(state_->call.get(), &state_->borrowedOutputPtrs);
  RunCallInPlace(*state_, inputs);

  iree_vm_list_t* outputs_list = iree_runtime_call_outputs(state_->call.get());
  const iree_host_size_t output_count = iree_vm_list_size(outputs_list);

  state_->borrowedOutputPtrs.clear();
  state_->borrowedOutputPtrs.reserve(output_count);
  state_->outputViewsScratch.clear();
  state_->outputViewsScratch.reserve(output_count);

  for (iree_host_size_t i = 0; i < output_count; ++i) {
    iree_hal_buffer_view_t* view =
        iree_vm_list_get_buffer_view_assign(outputs_list, i);
    if (view == nullptr) {
      throw std::runtime_error("output " + std::to_string(i) +
                               " is not a HAL buffer view");
    }
    state_->borrowedOutputPtrs.push_back(view);
    const iree_host_size_t rank = iree_hal_buffer_view_shape_rank(view);
    const iree_hal_dim_t* dims = iree_hal_buffer_view_shape_dims(view);
    state_->outputViewsScratch.push_back(OutputView{
        std::span<const int64_t>(
            rank == 0 ? nullptr : reinterpret_cast<const int64_t*>(dims), rank),
        static_cast<int32_t>(iree_hal_buffer_view_element_type(view)),
        static_cast<uint64_t>(iree_hal_buffer_view_byte_length(view)),
    });
  }

  callback(state_->outputViewsScratch, user_data);
}

void IreeRuntime::ReadOutput(size_t index, void* dst) {
  iree_hal_buffer_view_t* view = nullptr;
  if (!state_->borrowedOutputPtrs.empty()) {
    if (index >= state_->borrowedOutputPtrs.size()) {
      throw std::out_of_range("output index out of range");
    }
    view = state_->borrowedOutputPtrs[index];
  } else {
    if (index >= state_->pendingOutputs.size()) {
      throw std::out_of_range("output index out of range");
    }
    view = state_->pendingOutputs[index].get();
  }
  const iree_device_size_t nbytes = iree_hal_buffer_view_byte_length(view);
  IREE_CHECK_OR_THROW(iree_hal_buffer_map_read(
      iree_hal_buffer_view_buffer(view), 0, dst, nbytes));
}

void IreeRuntime::ReleaseOutputs() {
  state_->pendingOutputs.clear();
}

}  // namespace measly::iree
