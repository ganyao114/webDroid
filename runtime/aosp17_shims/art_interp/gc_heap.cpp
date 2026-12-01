#include "jni_bridge.h"

#include <algorithm>
#include <cassert>
#include <stdexcept>

namespace wa::interp {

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
  return interval != 0 && since_collection_ >= std::max(interval, next_collection_);
}

Object* GcHeap::Allocate(Runtime& runtime, Class& cls) {
  if (!runtime.gc_paused && ShouldCollect(runtime.options.gc_interval)) {
    Collect(runtime);
  }
  if (!free_) {
    slabs_.push_back(std::make_unique<Object[]>(kSlabSize));
    Object* slab = slabs_.back().get();
    for (size_t i = kSlabSize; i-- != 0;) {
      slab[i].next_free = free_;
      free_ = &slab[i];
    }
  }
  return AllocateFromFreeList(cls);
}

Object* GcHeap::TryAllocate(Runtime& runtime, Class& cls) noexcept {
  if (!free_ || (!runtime.gc_paused && ShouldCollect(runtime.options.gc_interval))) return nullptr;
  try {
    return AllocateFromFreeList(cls);
  } catch (const std::bad_alloc&) {
    return nullptr;
  }
}

Object* GcHeap::AllocateFromFreeList(Class& cls) {
  Object* object = free_;
  object->ResizeFields(cls.instance_slots);
  allocated_.push_back(object);
  free_ = object->next_free;
  object->next_free = nullptr;
  object->type = &cls;
  ++since_collection_;
  ++stats_.live;
  return object;
}

GcStats GcHeap::Collect(Runtime& runtime) {
  const auto mark = [&](Object* object) {
    if (!object || object->marked) return;
    if (!object->type) [[unlikely]] throw std::logic_error("Dangling managed reference during GC");
    object->marked = true;
    if (object->weak_referent) weak_references_.push_back(object);
    const auto& type = *object->type;
    if (type.IsArray()) {
      if (type.IsPrimitiveArray() || !object->ArrayLength()) return;
    } else if (type.reference_slots.empty() && object->native_values.empty() && !object->payload.ref() &&
               !object->weak_queue && !object->table) {
      return;
    }
    worklist_.push_back(object);
  };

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
    if (worker.suspension) mark_frames(worker.suspension->frames);
  }
  for (Object* string : runtime.dex_literals) mark(string);
  runtime.linker.VisitRoots(mark);
  runtime.jni->VisitRoots(mark);
  mark(runtime.exception);
  while (!worklist_.empty()) {
    const Object* object = worklist_.back();
    worklist_.pop_back();
    if (object->type->IsArray()) {
      for (auto* element : object->ReferenceArray()) mark(element);
      continue;
    }
    for (const auto slot : object->type->reference_slots) mark(object->fields[slot].ref());
    for (Value value : object->native_values) mark(value.ref());
    mark(object->payload.ref());
    mark(object->weak_queue);
    if (object->table) {
      for (Object* entry : object->table->order) mark(entry);
    }
  }

  for (Object* object : weak_references_) {
    if (!object->weak_referent->marked) {
      object->weak_referent = nullptr;
      runtime.EnqueueReference(*object);
    }
  }
  weak_references_.clear();
  runtime.jni->SweepNativePeers();
  if (runtime.direct_arrays)
    std::erase_if(*runtime.direct_arrays, [](const auto& entry) { return !entry.first->marked; });
  {
    std::lock_guard lock(runtime.file_handles_mutex);
    std::erase_if(runtime.file_handles, [](const auto& entry) { return !entry.first->marked; });
    std::erase_if(runtime.stream_sockets, [](const auto& entry) { return !entry.first->marked; });
  }
  std::erase_if(runtime.zlib_streams, [](const auto& entry) { return !entry.first->marked; });
  std::erase_if(runtime.tls_clients, [](const auto& entry) { return !entry.first->marked; });
  std::erase_if(runtime.regex_programs, [](const auto& entry) { return !entry.first->marked; });
  std::erase_if(runtime.interned, [](const auto& entry) { return !entry.second->marked; });
  auto survivor = allocated_.begin();
  for (Object* object : allocated_) {
    if (object->marked) {
      object->marked = false;
      *survivor++ = object;
      continue;
    }
    std::destroy_at(object);
    std::construct_at(object);
    object->next_free = free_;
    free_ = object;
  }
  allocated_.erase(survivor, allocated_.end());
  stats_.reclaimed += stats_.live - allocated_.size();
  stats_.live = allocated_.size();
  ++stats_.collections;
  since_collection_ = 0;
  // Growth of the tenured live set should not force a full scan for every nursery-sized batch.
  next_collection_ = stats_.live / 2;
  return stats_;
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
