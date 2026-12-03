namespace {

constexpr jint kPathIteratorDone = 6;

jlong CreatePathIterator(JNIEnv* env, jclass, jlong path) {
    return CallSafely(env, [&]() -> jlong {
        auto* state = GetState(env);
        if (!state || !Path(env, path)) return 0;
        return Peers<PathIteratorData, &State::path_iterators>(*state).Insert({path});
    });
}

jlong PathIteratorFinalizer(JNIEnv*, jclass) { return kFinalizePathIterator; }

const wa_path_verb_t* IteratorVerb(JNIEnv* env, const PathIteratorData& iterator) {
    const auto* path = Path(env, iterator.path);
    return path && iterator.index < path->verbs.size() ? &path->verbs[iterator.index] : nullptr;
}

jint JavaPathVerb(const wa_path_verb_t& verb) {
    constexpr std::array verbs{kPathIteratorDone, 0, 1, 2, 4, 5, 3};
    return verbs[verb.command];
}

jint PeekPathIterator(JNIEnv* env, jclass, jlong id) {
    const auto* iterator = Peer<PathIteratorData, &State::path_iterators>(env, id);
    const auto* verb = iterator ? IteratorVerb(env, *iterator) : nullptr;
    return verb ? JavaPathVerb(*verb) : kPathIteratorDone;
}

template <class Write>
jint NextPathVerb(JNIEnv* env, jlong id, Write write) {
    auto* iterator = Peer<PathIteratorData, &State::path_iterators>(env, id);
    const auto* verb = iterator ? IteratorVerb(env, *iterator) : nullptr;
    if (!verb) return kPathIteratorDone;
    const int count = PathCoordinates(verb->command);
    if (count) {
        std::array<jfloat, 8> points;
        const int prefix = verb->command == WA_PATH_MOVE ? 0 : 2;
        if (prefix) std::ranges::copy(iterator->last_point, points.begin());
        std::copy_n(verb->points, count, points.begin() + prefix);
        const bool conic = verb->command == kPathConic;
        if (conic) points[6] = verb->points[4];
        if (!write(std::span<const jfloat>(points.data(), prefix + count + conic)))
            return kPathIteratorDone;
        iterator->last_point = {verb->points[count - 2], verb->points[count - 1]};
    }
    ++iterator->index;
    return JavaPathVerb(*verb);
}

jint NextPathIteratorHost(JNIEnv* env, jclass, jlong id, jfloatArray array) {
    return NextPathVerb(env, id, [&](std::span<const jfloat> points) {
        env->SetFloatArrayRegion(array, 0, points.size(), points.data());
        return !env->ExceptionCheck();
    });
}

jint NextPathIterator(JNIEnv* env, jclass, jlong id, jlong address) {
    return NextPathVerb(env, id, [&](std::span<const jfloat> points) {
        // VMRuntime.addressOf can refer to guest memory in an APK session.
        const auto& arrays = interp::JniBridge::From(env).Vm().direct_arrays;
        if (arrays && address) {
            for (const auto& [array, memory] : *arrays) {
                if (memory->Address() == static_cast<uint64_t>(address) &&
                    array->type->descriptor == "[F" && memory->size >= points.size_bytes() &&
                    memory->Write(0, {reinterpret_cast<const uint8_t*>(points.data()), points.size_bytes()}))
                    return true;
            }
        }
        Throw(env, "java/lang/IllegalArgumentException", "Invalid path iterator point array");
        return false;
    });
}

void RegisterPathIterator(interp::Vm& vm) {
    constexpr auto name = "android/graphics/PathIterator";
    if (!RegisterIfDeclared(vm, name, Method<CreatePathIterator>(vm, "nCreate", "(J)J"))) return;
    Register(vm, name,
             Method<PathIteratorFinalizer>(vm, "nGetFinalizer", "()J"),
             Method<NextPathIterator>(vm, "nNext", "(JJ)I"),
             Method<NextPathIteratorHost>(vm, "nNextHost", "(J[F)I"),
             Method<PeekPathIterator>(vm, "nPeek", "(J)I"));
}

} // namespace
