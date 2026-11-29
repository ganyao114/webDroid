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
#endif

namespace wa::interp {

#if WA_INTERP_HGRAPH
namespace {

bool IsLeafCode(const art::CodeItemDebugInfoAccessor& code) {
  if (code.TriesSize()) return false;
  using I = art::Instruction;
  for (const auto& instruction : code) {
    const auto op = instruction->Opcode();
    const bool scalar = (op >= I::MOVE && op <= I::MOVE_WIDE_16) ||
        (op >= I::RETURN_VOID && op <= I::RETURN_WIDE) ||
        (op >= I::CONST_4 && op <= I::CONST_WIDE_HIGH16) ||
        (op >= I::GOTO && op <= I::GOTO_32) ||
        (op == I::PACKED_SWITCH || op == I::SPARSE_SWITCH) ||
        (op >= I::CMPL_FLOAT && op <= I::IF_LEZ) ||
        (op >= I::NEG_INT && op <= I::USHR_INT_LIT8) || op == I::NOP;
    if (!scalar || (op != I::NOP && instruction->IsThrow())) return false;
  }
  return true;
}

}  // namespace
#endif

void Runtime::Promote(Method& method) {
#if WA_INTERP_HGRAPH
  if (!method.code || !method.IsStatic() || method.shorty.find('L') != std::string::npos) return;
  constexpr auto excluded = art::kAccSynchronized | art::kAccDeclaredSynchronized | art::kAccConstructor;
  if (method.flags & excluded) return;
  const art::DexFile& dex = *method.owner->dex;
  const art::DexCompilationUnit unit({}, nullptr, dex, method.code, method.owner->definition,
                                    method.index, method.flags, nullptr, {});
  const art::CodeItemDebugInfoAccessor code(dex, method.code, method.index);
  if (!IsLeafCode(code)) return;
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
    const auto wasm = wa::hgraph::CodeGeneratorWasm::Compile(std::span{&candidate, 1});
    if (auto callable = options.install_wasm(wasm, entry, method.shorty)) {
      method.compiled = [callable = std::move(callable)](Object*, std::span<const Value> args) {
        return callable(args);
      };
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
