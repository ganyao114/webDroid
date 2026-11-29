#include "runtime_internal.h"

#if WA_INTERP_HGRAPH
#include <stdexcept>

#include "base/arena_allocator.h"
#include "base/calloc_arena_pool.h"
#include "base/scoped_arena_allocator.h"
#include "code_generator_wasm_hgraph.h"
#include "dex/code_item_accessors-inl.h"
#include "driver/dex_compilation_unit.h"
#include "optimizing/builder.h"
#include "optimizing/data_type-inl.h"
#include "optimizing/graph_checker.h"
#include "optimizing/nodes.h"
#include "runtime_globals.h"
#include "standalone_runtime.h"

#ifdef __EMSCRIPTEN__
#include <emscripten/emscripten.h>
#endif
#endif

namespace wa::interp {

#if WA_INTERP_HGRAPH
namespace {

#ifdef __EMSCRIPTEN__
EM_JS_DEPS(wa_art_leaf_table, "$addFunction,$removeFunction");
EM_JS(int, SharedLeafMemory, (), {
  return typeof SharedArrayBuffer !== 'undefined' && wasmMemory.buffer instanceof SharedArrayBuffer;
});
EM_JS(uint32_t, InstallLeaf, (const uint8_t* bytes, size_t size), {
  try {
    const module = new WebAssembly.Module(HEAPU8.subarray(bytes, bytes + size));
    const callable = new WebAssembly.Instance(module, {env: {memory: wasmMemory}}).exports.invoke;
    return addFunction(callable);
  } catch {
    return 0;
  }
});
EM_JS(void, ReleaseLeaf, (uint32_t slot), {
  removeFunction(slot);
});

struct LeafSlot {
  uint32_t slot = 0;
  ~LeafSlot() { if (slot) ReleaseLeaf(slot); }
};
#endif

bool IsLeafCode(const art::CodeItemDebugInfoAccessor& code, bool foreground) {
  if (code.TriesSize()) return false;
  if (foreground && (code.InsnsSizeInCodeUnits() < 6 || code.InsnsSizeInCodeUnits() > 128)) return false;
  using I = art::Instruction;
  for (const auto& instruction : code) {
    const auto op = instruction->Opcode();
    const bool scalar = (op >= I::MOVE && op <= (foreground ? I::MOVE_OBJECT_16 : I::MOVE_WIDE_16)) ||
        (op >= I::RETURN_VOID && op <= (foreground ? I::RETURN_OBJECT : I::RETURN_WIDE)) ||
        (op >= I::CONST_4 && op <= I::CONST_WIDE_HIGH16) ||
        (op >= I::GOTO && op <= I::GOTO_32) ||
        (!foreground && (op == I::PACKED_SWITCH || op == I::SPARSE_SWITCH)) ||
        (op >= I::CMPL_FLOAT && op <= I::IF_LEZ) ||
        (op >= I::NEG_INT && op <= I::USHR_INT_LIT8) || op == I::NOP;
    if (!scalar || (op != I::NOP && instruction->IsThrow())) return false;
    // Foreground worker continuations capture interpreter frames. Limit the
    // native entry to bounded, acyclic work so it needs no yielding frame.
    if (foreground && instruction->IsBranch() && instruction->GetTargetOffset() <= 0) return false;
  }
  return true;
}

}  // namespace
#endif

void Runtime::Promote(Method& method) {
#if WA_INTERP_HGRAPH
  const bool foreground = options.wasm_leaf_jit;
  if (!method.code || (!foreground && (!method.IsStatic() || method.shorty.find('L') != std::string::npos))) return;
  constexpr uint64_t kMaxForegroundAttempts = 512;
  if (foreground && tier1.attempts >= kMaxForegroundAttempts) return;
  constexpr auto excluded = art::kAccSynchronized | art::kAccDeclaredSynchronized | art::kAccConstructor;
  if (method.flags & excluded) return;
  const art::DexFile& dex = *method.owner->dex;
  const art::DexCompilationUnit unit({}, nullptr, dex, method.code, method.owner->definition,
                                    method.index, method.flags, nullptr, {});
  const art::CodeItemDebugInfoAccessor code(dex, method.code, method.index);
  if (!IsLeafCode(code, foreground)) return;
  std::optional<wa::hgraph::ScopedObjectCompilation> objects;
  if (foreground) objects.emplace(dex);
  if (!wa::hgraph::IsStandaloneMethod(unit)) return;

  struct CompileTimer {
    Tier1Stats& stats;
    std::chrono::steady_clock::time_point start = std::chrono::steady_clock::now();
    ~CompileTimer() {
      stats.compile_ms += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
    }
  } timer{tier1};
  ++tier1.attempts;
  try {
    art::CallocArenaPool pool;
    art::ArenaAllocator allocator(&pool);
    art::ArenaStack stack(&pool);
    auto* graph = new (&allocator) art::HGraph(&allocator, &stack, nullptr, dex, method.index,
        art::InstructionSet::kNone, method.IsStatic() ? art::kStatic : art::kVirtual);
    art::HGraphBuilder builder(graph, &unit, code, art::DataType::FromShorty(method.shorty[0]));
    if (builder.BuildGraph() != art::kAnalysisSuccess || !graph->IsInSsaForm()) return;
    art::GraphChecker checker(graph);
    checker.Run();
    if (!checker.IsValid()) return;

    constexpr std::string_view entry = "invoke";
    const wa::hgraph::WasmMethod candidate{graph, entry};
    std::vector<uint8_t> wasm;
    if (foreground) {
#ifdef __EMSCRIPTEN__
      wasm = wa::hgraph::CodeGeneratorWasm::CompileLeaf(candidate, {
          sizeof(Value), Value::BitsOffset(), Value::ReferenceOffset(), SharedLeafMemory() != 0});
      auto installed = std::make_shared<LeafSlot>();
      installed->slot = InstallLeaf(wasm.data(), wasm.size());
      if (!installed->slot) return;
      const bool reference_result = method.shorty.front() == 'L';
      method.compiled = [installed = std::move(installed), reference_result](Object* receiver,
                                                                          std::span<const Value> args) {
        using WasmEntry = uint64_t (*)(Object*, const Value*);
        const auto result = reinterpret_cast<WasmEntry>(installed->slot)(receiver, args.data());
        return reference_result ? Value::Ref(reinterpret_cast<Object*>(static_cast<uintptr_t>(result))) :
                                  Value::Bits(result);
      };
#endif
    } else {
      wasm = wa::hgraph::CodeGeneratorWasm::Compile(std::span{&candidate, 1});
      if (auto callable = options.install_wasm(wasm, entry, method.shorty)) {
        method.compiled = [callable = std::move(callable)](Object*, std::span<const Value> args) {
          return callable(args);
        };
      }
    }
    if (method.compiled) {
      method.stats.compiled_bytes = wasm.size();
      tier1.compiled_bytes += wasm.size();
      ++tier1.compilations;
    }
  } catch (const std::exception&) {
    // Unsupported SSA or a host that cannot install the module stays in Tier 0.
  }
#endif
}

}  // namespace wa::interp
