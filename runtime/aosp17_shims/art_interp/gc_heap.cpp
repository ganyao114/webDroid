#include "jni_bridge.h"

#include <algorithm>
#include <cassert>
#include <cstring>
#include <functional>
#include <stdexcept>
#include <unordered_set>

#ifdef __EMSCRIPTEN__
#include <emscripten/emscripten.h>

EM_JS(void, RecordGcPause, (double milliseconds, bool major, bool immediate), {
  globalThis.waGcTiming?.push({ milliseconds, major: !!major, immediate: !!immediate });
});
#endif

namespace wa::interp {

namespace {
constexpr double kTargetPlaybackPauseMs = 4.0;
constexpr double kTargetMinorPauseMs = 5.5;
constexpr size_t kMinPlaybackHeadroom = 8 * 1024;
constexpr size_t kMaxPlaybackHeadroom = 96 * 1024;
constexpr size_t kMinorHeadroomStep = 4 * 1024;
constexpr size_t kMinTwoIntervalNursery = 4 * 1024;

// A miss rules out the nursery without loading the target's object header.
class NurseryBlocks {
 public:
  explicit NurseryBlocks(std::span<Object* const> nursery) {
    size_t previous = kBuckets;
    for (auto* object : nursery) {
      const auto bucket = BucketFor(object);
      if (bucket == previous) continue;
      words_[bucket / 64] |= uint64_t{1} << (bucket % 64);
      previous = bucket;
    }
  }

  bool MayContain(const Object* object) const {
    const auto bucket = BucketFor(object);
    return words_[bucket / 64] & (uint64_t{1} << (bucket % 64));
  }

 private:
  static constexpr size_t kBucketBits = 18;
  static constexpr size_t kBuckets = 1 << kBucketBits;
  static size_t BucketFor(const Object* object) {
    // Small blocks distinguish old neighbors from reused nursery slots.
    const auto block = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(object) >> 8);
    return (block * uint32_t{0x9e3779b9}) >> (32 - kBucketBits);
  }
  std::array<uint64_t, kBuckets / 64> words_{};
};

template<class Predicate>
bool AnyStrongReference(const Object& object, Predicate matches) {
  if (object.gc_shape == Object::GcShape::PrimitiveArray) return false;
  if (object.gc_shape == Object::GcShape::ReferenceArray) {
    return std::ranges::any_of(object.ReferenceArray(), matches);
  }
  if (object.gc_shape == Object::GcShape::ReferenceFields) {
    for (const auto slot : object.type->reference_slots) {
      if (matches(object.fields[slot].ref())) return true;
    }
  }
  return std::ranges::any_of(object.native_values, matches, &Value::ref) ||
         matches(object.payload.ref()) || matches(object.weak_queue) ||
         (object.table && std::ranges::any_of(object.table->order, matches));
}

template<class Predicate>
bool AnyReference(const Object& object, Predicate matches) {
  return matches(object.weak_referent) || AnyStrongReference(object, matches);
}

double PausePercentile(std::vector<double>& samples) {
  if (samples.empty()) return 0;
  const auto percentile = samples.end() - 1 - samples.size() / 20;
  std::nth_element(samples.begin(), percentile, samples.end());
  return *percentile;
}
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
  if (!primitive) std::ranges::fill(MutableReferenceArray(), nullptr);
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
    default: SetReferenceElement(i, value.ref()); break;
  }
}

void Object::FillReferenceElements(size_t first, size_t count, Object* value) {
  if (count) RememberReference(value);
  std::ranges::fill(MutableReferenceArray().subspan(first, count), value);
}

void Object::CopyReferenceElements(size_t first, std::span<Object* const> source) {
  if (source.empty()) return;
  heap->WriteBarrier(this, nullptr);
  const auto destination = MutableReferenceArray().subspan(first, source.size());
  std::memmove(destination.data(), source.data(), source.size_bytes());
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
  const size_t limit = latency_sensitive_ ? playback_minor_headroom_ : minor_headroom_;
  // Count new allocations so each batch stays young for a full interval.
  const size_t headroom = std::min(old_end_ / 4, limit);
  return interval != 0 && allocated_.size() - survivor_end_ >= std::max(interval, headroom);
}

void GcHeap::SetLatencySensitive(bool active) {
  latency_sensitive_ = active;
}

void GcHeap::CollectIfNeeded(Runtime& runtime) {
  const auto interval = runtime.options.gc_interval;
  if (runtime.gc_paused || !ShouldCollect(interval)) return;
  // Promotions consume the major collection budget. Latency-sensitive work
  // still collects the nursery and can recover from allocation failure.
  constexpr size_t kMinMajorGrowthIntervals = 16;
  const auto promoted = old_end_ - last_major_live_;
  const bool major = !latency_sensitive_ && promoted / kMinMajorGrowthIntervals >= interval &&
                     promoted >= last_major_live_;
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
  object->heap = this;
  object->type = &cls;
  if (cls.IsArray()) {
    object->gc_shape = cls.IsPrimitiveArray() ? Object::GcShape::PrimitiveArray : Object::GcShape::ReferenceArray;
  } else if (!cls.reference_slots.empty()) {
    object->gc_shape = Object::GcShape::ReferenceFields;
  }
  return object;
}

void GcHeap::Retire(Runtime& runtime, Object* object) {
  if (object->has_native_resources) {
    runtime.jni->ReleaseNativePeers(object);
    if (runtime.direct_arrays) runtime.direct_arrays->erase(object);
    {
      std::lock_guard lock(runtime.file_handles_mutex);
      runtime.file_handles.erase(object);
      runtime.stream_sockets.erase(object);
    }
    runtime.zlib_streams.erase(object);
    runtime.tls_clients.erase(object);
    runtime.regex_programs.erase(object);
  }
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

void GcHeap::VerifyRememberedSet() const {
  std::unordered_set<const Object*> entries;
  entries.reserve(remembered_.size());
  for (const auto* object : remembered_) {
    if (object->heap_index >= old_end_ || allocated_[object->heap_index] != object ||
        !object->dirty_old || !entries.insert(object).second) {
      throw std::logic_error("Invalid GC remembered-set entry");
    }
  }
  const auto is_young = [&](const Object* target) { return target && target->heap_index >= old_end_; };
  for (const auto* object : std::span(allocated_).first(old_end_)) {
    if ((object->dirty_old || AnyReference(*object, is_young)) && !entries.contains(object)) {
      throw std::logic_error("Missing GC write barrier for " + object->type->descriptor);
    }
  }
}

void GcHeap::RememberPromotedObjects(size_t previous_old_end) {
  if (previous_old_end == old_end_ || old_end_ == allocated_.size()) return;
  const auto young = std::span(allocated_).subspan(old_end_);
  const bool check_blocks = old_end_ > young.size();
  const NurseryBlocks blocks(check_blocks ? young : std::span<Object*>{});
  const auto is_young = [&](const Object* target) {
    return target && (!check_blocks || blocks.MayContain(target)) && target->heap_index >= old_end_;
  };
  // Any newly promoted holder may still point into the surviving nursery.
  for (auto* object : std::span(allocated_).subspan(previous_old_end, old_end_ - previous_old_end)) {
    if (AnyReference(*object, is_young)) WriteBarrier(object, nullptr);
  }
}

void GcHeap::SweepMinor(Runtime& runtime, size_t promotion_limit) {
  size_t write = old_end_;
  size_t promoted_end = old_end_;
  size_t next_promotion_end = old_end_;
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
    promoted_end += index < promotion_limit;
    next_promotion_end += index < survivor_end_;
  }
  allocated_.resize(write);
  old_end_ = promoted_end;
  promotion_end_ = next_promotion_end;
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
  promotion_end_ = old_end_ = last_major_live_ = end;
  promotion_literal_end_ = old_literal_end_ = runtime.dex_literals.size();
}

GcStats GcHeap::Collect(Runtime& runtime) {
  Collect(runtime, /*major=*/true, /*reclaim_immediately=*/true);
  return Stats();
}

void GcHeap::Collect(Runtime& runtime, bool major, bool reclaim_immediately) {
  if (verify_remembered_set_) {
    VerifyRememberedSet();
    runtime.linker.VerifyYoungRoots();
  }
  const auto started = std::chrono::steady_clock::now();
  const auto live_before = allocated_.size();
  const size_t trace_begin = major ? 0 : old_end_;
  trace_begin_ = trace_begin;
  const auto traced = live_before - trace_begin;
  // Retain two age batches at foreground allocation intervals. Embeddings
  // with very frequent safepoint collections keep the shorter nursery window.
  const bool retain_second_batch = runtime.options.gc_interval >= kMinTwoIntervalNursery;
  const auto promotion_limit = retain_second_batch ? promotion_end_ : survivor_end_;
  // Reserve before promotions so barriers in generated code and native
  // unwinding can always append without allocating.
  const auto capacity_needed = major ? live_before : promotion_limit;
  if (remembered_.capacity() < capacity_needed) {
    remembered_.reserve(std::max(capacity_needed, remembered_.capacity() * 2));
  }
  marks_.assign(traced / 64 + (traced % 64 != 0), 0);
  worklist_.clear();
  weak_references_.clear();

  const bool check_blocks = trace_begin > traced;
  const NurseryBlocks nursery_blocks(check_blocks ? std::span(allocated_).subspan(trace_begin) : std::span<Object*>{});

  const auto mark = [&](Object* object) -> bool {
    if (!object) return false;
    if (check_blocks && !nursery_blocks.MayContain(object)) {
      assert(object->type && object->heap_index < trace_begin);
      return false;
    }
    if (!object->type) [[unlikely]] throw std::logic_error("Dangling managed reference during GC");
    const auto index = object->heap_index;
    if (index < trace_begin) return false;
    const bool stays_young = index >= promotion_limit;
    assert(index < live_before && allocated_[index] == object);
    const auto offset = index - trace_begin;
    auto& word = marks_[offset / 64];
    const auto bit = uint64_t{1} << (offset % 64);
    if (word & bit) return stays_young;
    word |= bit;
    if (object->weak_referent) weak_references_.push_back(object);
    if (object->gc_shape == Object::GcShape::PrimitiveArray) return stays_young;
    if (object->gc_shape == Object::GcShape::ReferenceArray) {
      if (object->ArrayLength() == 0) return stays_young;
    } else if (object->gc_shape == Object::GcShape::NoReferenceFields && object->native_values.empty() &&
               !object->payload.ref() && !object->weak_queue && !object->table) {
      return stays_young;
    }
    worklist_.push_back(object);
    return stays_young;
  };
  const auto scan = [&](const Object& object) {
    bool stays_remembered = false;
    AnyStrongReference(object, [&](Object* target) {
      stays_remembered |= mark(target);
      return false;
    });
    return stays_remembered;
  };

  if (!major) {
    last_minor_old_objects_traced_ = remembered_.size();
    auto keep = remembered_.begin();
    for (auto* object : remembered_) {
      const auto* referent = object->weak_referent;
      if (referent && referent->heap_index >= trace_begin)
        weak_references_.push_back(object);
      // Keep strong edges to the surviving nursery during this same scan.
      if (scan(*object)) {
        *keep++ = object;
      } else {
        object->dirty_old = 0;
      }
    }
    remembered_.erase(keep, remembered_.end());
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
      mark(frame.constructed_result);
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
  const auto mark_worker = [&](const Runtime::Worker& worker) {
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
  };
  for (const auto& worker : runtime.workers) mark_worker(worker);
  for (const auto& [thread, worker] : runtime.attached_workers) mark_worker(worker);
  const auto literal_begin = major ? 0 : old_literal_end_;
  for (auto* string : std::span(runtime.dex_literals).subspan(literal_begin)) mark(string);
  const std::function<void(Object*)> mark_root = std::cref(mark);
  runtime.linker.VisitRoots(mark_root, major);
  runtime.jni->VisitRoots(mark_root);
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
    } else if (!major && object->heap_index < trace_begin && object->weak_referent->heap_index >= promotion_limit) {
      WriteBarrier(object, object->weak_referent);
    }
  }
  weak_references_.clear();
  runtime.jni->SweepWeakGlobals(major, promotion_limit);

  if (major) {
    for (auto* object : remembered_) object->dirty_old = 0;
    remembered_.clear();
    SweepMajor(runtime);
  } else {
    SweepMinor(runtime, promotion_limit);
    old_literal_end_ = retain_second_batch ? promotion_literal_end_ : survivor_literal_end_;
    promotion_literal_end_ = survivor_literal_end_;
    RememberPromotedObjects(trace_begin);
  }
  runtime.linker.PruneYoungRoots();
  if (reclaim_immediately) ReclaimPending();
  survivor_end_ = allocated_.size();
  survivor_literal_end_ = runtime.dex_literals.size();
  stats_.reclaimed += live_before - allocated_.size();
  ++stats_.collections;
  if (major) ++stats_.major_count;
  else ++stats_.minor_count;

  const double pause = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count();
  if (!major) {
    auto& headroom = latency_sensitive_ ? playback_minor_headroom_ : minor_headroom_;
    if (trace_begin / 4 >= headroom && runtime.options.gc_interval < headroom) {
      // Adapt when the limit controls collection frequency and leave enough
      // headroom for short-lived objects to expire between minor collections.
      if (latency_sensitive_) {
        if (pause > kTargetPlaybackPauseMs) {
          headroom = std::max(kMinPlaybackHeadroom, headroom * 3 / 4);
        } else if (pause < kTargetPlaybackPauseMs - 1.5) {
          headroom = std::min(kMaxPlaybackHeadroom, headroom + 1024);
        }
      } else if (pause > kTargetMinorPauseMs) {
        headroom = std::max(kMaxMinorHeadroom / 2, headroom - kMinorHeadroomStep);
      } else if (pause < kTargetMinorPauseMs - 1.0) {
        headroom = std::min(kMaxMinorHeadroom, headroom + kMinorHeadroomStep);
      }
    }
  }
  stats_.pause_max_ms = std::max(stats_.pause_max_ms, pause);
  try {
    pause_ms_.push_back(pause);
    if (!major) minor_pause_ms_.push_back(pause);
  } catch (const std::bad_alloc&) {
    // Under memory pressure the collector can still reclaim managed storage.
  }
#ifdef __EMSCRIPTEN__
  RecordGcPause(pause, major, reclaim_immediately);
#endif
}

GcStats GcHeap::Stats() const {
  if (summarized_pauses_ != pause_ms_.size()) {
    pause_p95_ms_ = PausePercentile(pause_ms_);
    minor_pause_p95_ms_ = PausePercentile(minor_pause_ms_);
    summarized_pauses_ = pause_ms_.size();
  }
  auto stats = stats_;
  stats.live = allocated_.size();
  stats.pause_p95_ms = pause_p95_ms_;
  stats.minor_pause_p95_ms = minor_pause_p95_ms_;
  return stats;
}

bool Runtime::EnqueueReference(Object& reference) {
  auto* queue = reference.weak_queue;
  if (!queue) return false;

  auto& queue_class = linker.Resolve("Ljava/lang/ref/ReferenceQueue;");
  const auto& lock = linker.FindField(queue_class, "lock", "Ljava/lang/Object;", false);
  queue->AppendNativeValue(Value::Ref(&reference));
  reference.weak_queue = nullptr;
  reference.weak_enqueued = true;
  if (auto* monitor = queue->fields[lock.slot].ref()) NotifyWaiters(*monitor, true);
  return true;
}

}  // namespace wa::interp
