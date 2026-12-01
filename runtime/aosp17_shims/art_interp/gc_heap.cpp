#include "jni_bridge.h"

#include <algorithm>
#include <cassert>
#include <stdexcept>

#ifdef __EMSCRIPTEN__
#include <emscripten/emscripten.h>
#include <emscripten/heap.h>
#include <unistd.h>

EM_JS(void, RecordGcPause, (double milliseconds, bool major, bool immediate), {
  globalThis.waGcTiming?.push({ milliseconds, major: !!major, immediate: !!immediate });
});
#endif

namespace wa::interp {

namespace {
constexpr size_t kMaxMinorOldObjects = 512 * 1024;
constexpr size_t kLargeHeapHeadroom = 4 * kMaxMinorOldObjects;
constexpr size_t kLatencySensitiveHeadroom = 10 * kMaxMinorOldObjects;
}  // namespace

void Object::AllocateArrayElements(uint32_t length) {
  assert(type->IsArray() && !array_storage);
  const bool primitive = type->IsPrimitiveArray();
  if (length != 0) {
    const auto width = primitive ? size_t{1} << type->primitive_array_shift : sizeof(Object*);
    if (length > SIZE_MAX / width) throw std::bad_alloc();
    array_storage.reset(primitive ? std::calloc(length, width) : std::malloc(length * width));
    if (!array_storage) throw std::bad_alloc();
    jit_elements_data = array_storage.get();
  }
  jit_elements_len = length;
  if (!primitive) std::ranges::fill(ReferenceArray(), nullptr);
}

std::vector<Value> Object::CopyReferenceValues() const {
  std::vector<Value> values;
  values.reserve(ArrayLength());
  for (auto* object : ReferenceArray()) values.push_back(Value::Ref(object));
  return values;
}

Value Object::GetArrayElement(size_t i) const {
  assert(i < ArrayLength() && HasArrayData());
  switch (type->component->kind) {
    case 'Z': return Value::Int(ByteArrayData()[i]);
    case 'B': return Value::Int(static_cast<int8_t>(ByteArrayData()[i]));
    case 'C': return Value::Int(CharArrayData()[i]);
    case 'S': return Value::Int(ArrayDataAs<int16_t>()[i]);
    case 'I': return Value::Int(IntArrayData()[i]);
    case 'F': return Value::Float(FloatArrayData()[i]);
    case 'J': return Value::Long(LongArrayData()[i]);
    case 'D': return Value::Double(DoubleArrayData()[i]);
    default: return Value::Ref(ReferenceArray()[i]);
  }
}

void Object::SetArrayElement(size_t i, Value value) {
  assert(i < ArrayLength() && HasArrayData());
  switch (type->component->kind) {
    case 'Z': ByteArrayData()[i] = value.i() & 1; break;
    case 'B': ByteArrayData()[i] = static_cast<uint8_t>(value.i()); break;
    case 'C': CharArrayData()[i] = static_cast<char16_t>(value.i()); break;
    case 'S': ArrayDataAs<int16_t>()[i] = static_cast<int16_t>(value.i()); break;
    case 'I': IntArrayData()[i] = value.i(); break;
    case 'F': FloatArrayData()[i] = value.f(); break;
    case 'J': LongArrayData()[i] = value.j(); break;
    case 'D': DoubleArrayData()[i] = value.d(); break;
    default: ReferenceArray()[i] = value.ref(); break;
  }
}

int32_t Object::StringHashCode() noexcept {
  if (text_hash == 0) {
    uint32_t hash = 0;
    for (char16_t ch : text) hash = 31 * hash + ch;
    text_hash = static_cast<int32_t>(hash);
  }
  return text_hash;
}

RootScope::RootScope(Runtime& rt, std::span<const Value> borrowed, Object* receiver)
    : runtime(rt), previous(rt.roots), borrowed(borrowed), receiver(receiver) {
  runtime.roots = this;
}

RootScope::~RootScope() {
  assert(runtime.roots == this);
  runtime.roots = previous;
}

bool GcHeap::ShouldCollect(size_t interval) const {
  return interval != 0 && allocated_.size() - survivor_end_ >= std::max(interval, collection_headroom_);
}

void GcHeap::SetLatencySensitive(bool active) {
  if (latency_sensitive_ == active) return;
  latency_sensitive_ = active;
  UpdateCollectionHeadroom();
}

void GcHeap::UpdateCollectionHeadroom() {
  if (old_end_ < kMaxMinorOldObjects) {
    // Amortize the bounded old scan as the live heap grows.
    collection_headroom_ = old_end_ / 4;
    return;
  }
  // Reserve more room for allocation bursts while delivering media deadlines.
  // Allocation failure can still trigger a full collection on either budget.
  const size_t minimum = latency_sensitive_ ? kLatencySensitiveHeadroom : kLargeHeapHeadroom;
  collection_headroom_ = std::max(minimum, old_end_ / 2);
}

void GcHeap::CollectIfNeeded(Runtime& runtime) {
  const auto interval = runtime.options.gc_interval;
  if (runtime.gc_paused || !ShouldCollect(interval)) return;
#ifdef __EMSCRIPTEN__
  if (latency_sensitive_ && old_end_ >= kMaxMinorOldObjects) {
    // Size each extension against the fixed Wasm heap. Leave room for media
    // buffers, native allocations and an emergency trace.
    constexpr size_t kPlaybackMemoryReserve = 384 * 1024 * 1024;
    const auto heap_size = emscripten_get_heap_size();
    const auto heap_end = reinterpret_cast<uintptr_t>(sbrk(0));
    if (heap_end < heap_size && heap_size - heap_end > kPlaybackMemoryReserve) {
      collection_headroom_ = allocated_.size() - survivor_end_ + kMaxMinorOldObjects;
      return;
    }
  }
#endif
  // Transient nursery churn does not consume full-heap growth headroom.
  constexpr size_t kMinMajorGrowthIntervals = 16;
  const auto promoted = old_end_ - last_major_live_;
  const bool major = old_end_ >= kMaxMinorOldObjects ||
                     (promoted / kMinMajorGrowthIntervals >= interval && promoted >= last_major_live_);
  Collect(runtime, major, /*reclaim_immediately=*/false);
}

Object* GcHeap::Allocate(Runtime& runtime, Class& cls) {
  CollectIfNeeded(runtime);
  const auto allocate = [&] {
    if (!free_ && !retired_) {
      slabs_.push_back(std::make_unique<Object[]>(kSlabSize));
      Object* slab = slabs_.back().get();
      for (size_t i = kSlabSize; i-- != 0;) {
        slab[i].next_free = free_;
        free_ = &slab[i];
      }
    }
    return AllocateFromFreeList(cls);
  };
  for (;;) {
    try {
      return allocate();
    } catch (const std::bad_alloc&) {
      if (!RecoverAllocation(runtime)) throw;
    }
  }
}

Object* GcHeap::TryAllocate(Runtime& runtime, Class& cls) noexcept {
  if ((!free_ && !retired_) || (!runtime.gc_paused && ShouldCollect(runtime.options.gc_interval))) return nullptr;
  try {
    return AllocateFromFreeList(cls);
  } catch (const std::bad_alloc&) {
    return nullptr;
  }
}

Object* GcHeap::AllocateFromFreeList(Class& cls) {
  if (retired_) ReclaimRetired(cls.instance_slots);
  Object* object = free_;
  object->ResizeFields(cls.instance_slots);
  allocated_.push_back(object);
  free_ = object->next_free;
  object->heap_index = allocated_.size() - 1;
  object->type = &cls;
  if (cls.IsArray()) {
    object->gc_shape = cls.IsPrimitiveArray() ? Object::GcShape::PrimitiveArray : Object::GcShape::ReferenceArray;
  } else if (!cls.reference_slots.empty()) {
    object->gc_shape = Object::GcShape::ReferenceFields;
  }
  return object;
}

void GcHeap::Retire(Runtime& runtime, Object* object) {
  for (auto* key = object->interned_key; key;) {
    const auto entry = runtime.interned.find(*key);
    assert(entry != runtime.interned.end() && entry->second.object == object);
    key = entry->second.previous_key;
    runtime.interned.erase(entry);
  }
  object->interned_key = nullptr;
  object->type = nullptr;
  object->next_free = retired_;
  retired_ = object;
}

void GcHeap::ReclaimRetired(std::optional<size_t> reuse_fields) {
  Object* object = retired_;
  retired_ = object->next_free;
  std::vector<Value> fields;
  if (reuse_fields == object->fields.size()) {
    fields = std::move(object->fields);
    std::ranges::fill(fields, Value{});
  }
  std::destroy_at(object);
  std::construct_at(object);
  object->fields = std::move(fields);
  object->next_free = free_;
  free_ = object;
}

void GcHeap::ReclaimPending() {
  while (retired_) ReclaimRetired();
}

bool GcHeap::RecoverAllocation(Runtime& runtime) {
  if (retired_) {
    ReclaimPending();
    return true;
  }
  if (runtime.gc_paused || runtime.options.gc_interval == 0) return false;
  const auto live = allocated_.size();
  Collect(runtime, /*major=*/true, /*reclaim_immediately=*/true);
  return allocated_.size() < live;
}

bool GcHeap::IsMarked(size_t index) const {
  const auto offset = index - trace_begin_;
  return marks_[offset / 64] & (uint64_t{1} << (offset % 64));
}

bool GcHeap::IsLiveForCollection(const Object* object) const {
  return object->type && (object->heap_index < trace_begin_ || IsMarked(object->heap_index));
}

void GcHeap::SweepMinor(Runtime& runtime) {
  size_t write = old_end_;
  size_t promoted_end = old_end_;
  for (size_t index = old_end_; index < allocated_.size(); ++index) {
    auto* object = allocated_[index];
    if (!IsMarked(index)) {
      Retire(runtime, object);
      continue;
    }
    if (write != index) {
      allocated_[write] = object;
      object->heap_index = write;
    }
    ++write;
    if (index < survivor_end_) ++promoted_end;
  }
  allocated_.resize(write);
  old_end_ = promoted_end;
  old_literal_end_ = survivor_literal_end_;
}

void GcHeap::SweepMajor(Runtime& runtime) {
  // Fill holes from the end. All-live words leave the object slabs untouched.
  size_t end = allocated_.size();
  for (size_t word = 0; word * 64 < end; ++word) {
    for (auto dead = ~marks_[word]; dead; dead &= dead - 1) {
      const size_t index = word * 64 + std::countr_zero(dead);
      if (index >= end) break;
      Retire(runtime, allocated_[index]);
      --end;
      while (index < end && !IsMarked(end)) Retire(runtime, allocated_[end--]);
      if (index < end) {
        auto* moved = allocated_[end];
        allocated_[index] = moved;
        moved->heap_index = index;
      }
    }
  }
  allocated_.resize(end);
  old_end_ = last_major_live_ = end;
  old_literal_end_ = runtime.dex_literals.size();
}

GcStats GcHeap::Collect(Runtime& runtime) {
  Collect(runtime, /*major=*/true, /*reclaim_immediately=*/true);
  return Stats();
}

void GcHeap::Collect(Runtime& runtime, bool major, bool reclaim_immediately) {
  const auto started = std::chrono::steady_clock::now();
  const auto live_before = allocated_.size();
  const size_t trace_begin = major ? 0 : old_end_;
  trace_begin_ = trace_begin;
  const auto traced = live_before - trace_begin;
  marks_.assign(traced / 64 + (traced % 64 != 0), 0);
  worklist_.clear();
  weak_references_.clear();

  // Reject most old targets without loading their headers. Address blocks can
  // collide, so a hit still checks the object's exact heap index.
  constexpr size_t kAddressBuckets = 1 << 15;
  std::array<uint64_t, kAddressBuckets / 64> nursery_blocks{};
  const auto bucket_for = [](const Object* object) {
    return (reinterpret_cast<uintptr_t>(object) >> 12) & (kAddressBuckets - 1);
  };
  const bool check_blocks = trace_begin > traced;
  if (check_blocks) {
    for (auto* object : std::span(allocated_).subspan(trace_begin)) {
      const auto bucket = bucket_for(object);
      nursery_blocks[bucket / 64] |= uint64_t{1} << (bucket % 64);
    }
  }

  const auto mark = [&](Object* object) {
    if (!object) return;
    if (check_blocks) {
      const auto bucket = bucket_for(object);
      if (!(nursery_blocks[bucket / 64] & (uint64_t{1} << (bucket % 64)))) {
        assert(object->type && object->heap_index < trace_begin);
        return;
      }
    }
    if (!object->type) [[unlikely]] throw std::logic_error("Dangling managed reference during GC");
    const auto index = object->heap_index;
    if (index < trace_begin) return;
    assert(index < live_before && allocated_[index] == object);
    const auto offset = index - trace_begin;
    auto& word = marks_[offset / 64];
    const auto bit = uint64_t{1} << (offset % 64);
    if (word & bit) return;
    word |= bit;
    if (object->weak_referent) weak_references_.push_back(object);
    if (object->gc_shape == Object::GcShape::PrimitiveArray) return;
    if (object->gc_shape == Object::GcShape::ReferenceArray) {
      if (object->ArrayLength() == 0) return;
    } else if (object->gc_shape == Object::GcShape::NoReferenceFields && object->native_values.empty() &&
               !object->payload.ref() && !object->weak_queue && !object->table) {
      return;
    }
    worklist_.push_back(object);
  };
  const auto scan = [&](const Object& object) {
    if (object.gc_shape == Object::GcShape::PrimitiveArray) return;
    if (object.gc_shape == Object::GcShape::ReferenceArray) {
      for (auto* element : object.ReferenceArray()) mark(element);
      return;
    }
    if (object.gc_shape == Object::GcShape::ReferenceFields) {
      for (const auto slot : object.type->reference_slots) mark(object.fields[slot].ref());
    }
    for (Value value : object.native_values) mark(value.ref());
    mark(object.payload.ref());
    mark(object.weak_queue);
    if (object.table) {
      for (auto* entry : object.table->order) mark(entry);
    }
  };

  // Builtins and generated Wasm can keep raw slot aliases across safepoints.
  // Only small heaps use this conservative scan to preserve those writes.
  assert(!trace_begin || trace_begin < kMaxMinorOldObjects);
  for (size_t index = 0; index < trace_begin; ++index) {
    auto* object = allocated_[index];
    if (object->weak_referent && object->weak_referent->heap_index >= trace_begin)
      weak_references_.push_back(object);
    scan(*object);
  }

  for (const RootScope* scope = runtime.roots; scope; scope = scope->previous) {
    mark(scope->receiver);
    for (const Value& value : scope->borrowed) mark(value.ref());
    for (const Value& value : scope->values) mark(value.ref());
  }
#ifdef __EMSCRIPTEN__
  for (auto* trace = runtime.active_trace; trace; trace = trace->caller) {
    const auto* frame = trace->jit_frame;
    if (!frame) continue;
    const auto slots = frame->Slots();
    if (frame->flags & DexWasmFrame::kInterpreting) {
      for (Value value : slots) mark(value.ref());
    } else {
      for (const uint32_t reg : frame->LiveReferences()) mark(slots[reg].ref());
    }
  }
#endif
  const auto mark_frames = [&](std::span<const Runtime::SuspendedFrame> frames) {
    for (const auto& frame : frames) {
      for (const auto& value : frame.slots) mark(value.ref());
      for (const auto& monitor : frame.monitors) mark(monitor.ref());
      mark(frame.method_monitor);
    }
  };
  // Monitor owners are managed threads rooted by the scheduler and its
  // suspended waits. Active monitors can also be held by native callers.
  for (auto* monitor = runtime.method_monitor; monitor; monitor = monitor->caller) mark(monitor->object);
  for (auto* wait = runtime.monitor_wait; wait; wait = wait->previous) {
    mark(&wait->monitor);
    mark(wait->thread);
  }
  for (const auto& loop : runtime.suspended_loops) mark_frames(loop);
  mark_frames(runtime.pending_loop_frames);
  if (const auto& wait = runtime.suspended_main_dispatch) {
    mark(wait->thread);
    mark(wait->monitor);
    mark(wait->dependency);
    mark_frames(wait->frames);
  }
  for (const auto& worker : runtime.workers) {
    mark(worker.thread);
    mark(worker.monitor);
    mark(worker.acquire);
    mark(worker.uncaught);
    mark_frames(worker.frames);
    if (worker.suspension) {
      mark(worker.suspension->monitor);
      mark(worker.suspension->acquire);
      mark_frames(worker.suspension->frames);
    }
  }
  const auto literal_begin = major ? 0 : old_literal_end_;
  for (auto* string : std::span(runtime.dex_literals).subspan(literal_begin)) mark(string);
  runtime.linker.VisitRoots(mark);
  runtime.jni->VisitRoots(mark);
  mark(runtime.exception);
  mark(runtime.uncaught_exception);
  while (!worklist_.empty()) {
    const Object* object = worklist_.back();
    worklist_.pop_back();
    scan(*object);
  }

  for (Object* object : weak_references_) {
    if (!IsLiveForCollection(object->weak_referent)) {
      runtime.EnqueueReference(*object);
      object->weak_referent = nullptr;
    }
  }
  weak_references_.clear();
  runtime.jni->SweepNativePeers();
  const auto dead_key = [&](const auto& entry) { return !IsLiveForCollection(entry.first); };
  if (runtime.direct_arrays) std::erase_if(*runtime.direct_arrays, dead_key);
  {
    std::lock_guard lock(runtime.file_handles_mutex);
    std::erase_if(runtime.file_handles, dead_key);
    std::erase_if(runtime.stream_sockets, dead_key);
  }
  std::erase_if(runtime.zlib_streams, dead_key);
  std::erase_if(runtime.tls_clients, dead_key);
  std::erase_if(runtime.regex_programs, dead_key);

  if (major) SweepMajor(runtime);
  else SweepMinor(runtime);
  if (reclaim_immediately) ReclaimPending();
  survivor_end_ = allocated_.size();
  survivor_literal_end_ = runtime.dex_literals.size();
  UpdateCollectionHeadroom();
  stats_.reclaimed += live_before - allocated_.size();
  ++stats_.collections;
  if (major) ++stats_.major_count;
  else ++stats_.minor_count;

  const double pause = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count();
  stats_.pause_max_ms = std::max(stats_.pause_max_ms, pause);
  try {
    pause_ms_.push_back(pause);
  } catch (const std::bad_alloc&) {
    // Under memory pressure the collector can still reclaim managed storage.
  }
#ifdef __EMSCRIPTEN__
  RecordGcPause(pause, major, reclaim_immediately);
#endif
}

GcStats GcHeap::Stats() const {
  const auto samples = pause_ms_.size();
  if (summarized_pauses_ != samples) {
    const auto percentile = pause_ms_.begin() + samples - 1 - samples / 20;
    std::nth_element(pause_ms_.begin(), percentile, pause_ms_.end());
    pause_p95_ms_ = *percentile;
    summarized_pauses_ = samples;
  }
  auto stats = stats_;
  stats.live = allocated_.size();
  stats.pause_p95_ms = pause_p95_ms_;
  return stats;
}

bool Runtime::EnqueueReference(Object& reference) {
  auto* queue = reference.weak_queue;
  if (!queue) return false;

  auto& queue_class = linker.Resolve("Ljava/lang/ref/ReferenceQueue;");
  const auto& lock = linker.FindField(queue_class, "lock", "Ljava/lang/Object;", false);
  queue->native_values.push_back(Value::Ref(&reference));
  reference.weak_queue = nullptr;
  reference.weak_enqueued = true;
  if (auto* monitor = queue->fields[lock.slot].ref()) NotifyWaiters(*monitor, true);
  return true;
}

}  // namespace wa::interp
