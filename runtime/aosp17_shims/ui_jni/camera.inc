struct CameraData {
    struct Transform {
        Matrix9 rotation = kIdentity;
        std::array<float, 3> origin{};
    } transform;
    std::vector<Transform> stack;
    static constexpr float kPointsPerInch = 72.f;
    std::array<float, 3> location{0, 0, -8 * kPointsPerInch};

    Matrix9 Projection() const {
        const auto& r = transform.rotation;
        const auto& o = transform.origin;
        // Sk3DView projects the transformed plane with X right, Y up and Z forward.
        // Screen Y points down. Normalize the homogeneous matrix at the plane's origin.
        const float depth = o[2] - location[2];
        const float distance = -location[2];
        return {distance * r[0] / depth, -distance * r[1] / depth,
                distance * (o[0] - location[0]) / depth,
                -distance * r[3] / depth, distance * r[4] / depth,
                -distance * (o[1] - location[1]) / depth,
                r[6] / depth, -r[7] / depth, 1};
    }
};

namespace {

jfieldID CameraHandleField(JNIEnv* env, jobject camera) {
    return env->GetFieldID(env->GetObjectClass(camera), "native_instance", "J");
}

CameraData* Camera(JNIEnv* env, jobject camera) {
    const auto field = CameraHandleField(env, camera);
    return field ? Peer<CameraData, &State::cameras>(env, env->GetLongField(camera, field)) : nullptr;
}

void CreateCamera(JNIEnv* env, jobject camera) {
    CallSafely(env, [&] {
        auto* state = GetState(env);
        const auto field = CameraHandleField(env, camera);
        if (!state || !field) return;
        auto& peers = Peers<CameraData, &State::cameras>(*state);
        const auto handle = peers.Insert();
        peers.Retain(env, camera, handle);
        env->SetLongField(camera, field, handle);
    });
}

void DestroyCamera(JNIEnv* env, jobject camera) {
    auto* state = GetState(env);
    const auto field = CameraHandleField(env, camera);
    if (!state || !state->cameras || !field) return;
    state->cameras->Erase(env->GetLongField(camera, field));
    env->SetLongField(camera, field, 0);
}

void SaveCamera(JNIEnv* env, jobject object) {
    CallSafely(env, [&] {
        if (auto* camera = Camera(env, object)) camera->stack.push_back(camera->transform);
    });
}

void RestoreCamera(JNIEnv* env, jobject object) {
    if (auto* camera = Camera(env, object); camera && !camera->stack.empty()) {
        camera->transform = camera->stack.back();
        camera->stack.pop_back();
    }
}

void TranslateCamera(JNIEnv* env, jobject object, jfloat x, jfloat y, jfloat z) {
    if (auto* camera = Camera(env, object)) {
        auto& [r, origin] = camera->transform;
        for (size_t row = 0; row < 3; ++row)
            origin[row] += r[row * 3] * x + r[row * 3 + 1] * y + r[row * 3 + 2] * z;
    }
}

template <int Axis>
void RotateCamera(CameraData& camera, float degrees) {
    const float radians = degrees * std::numbers::pi_v<float> / 180.f;
    const float c = std::cos(radians), s = std::sin(radians);
    Matrix9 rotation;
    if constexpr (Axis == 0) rotation = {1, 0, 0, 0, c, -s, 0, s, c};
    if constexpr (Axis == 1) rotation = {c, 0, -s, 0, 1, 0, s, 0, c};
    if constexpr (Axis == 2) rotation = {c, -s, 0, s, c, 0, 0, 0, 1};
    camera.transform.rotation = Multiply(camera.transform.rotation, rotation);
}

template <int Axis>
void RotateCameraAxis(JNIEnv* env, jobject object, jfloat degrees) {
    if (auto* camera = Camera(env, object)) RotateCamera<Axis>(*camera, degrees);
}

void RotateCameraAxes(JNIEnv* env, jobject object, jfloat x, jfloat y, jfloat z) {
    if (auto* camera = Camera(env, object)) {
        RotateCamera<0>(*camera, x);
        RotateCamera<1>(*camera, y);
        RotateCamera<2>(*camera, z);
    }
}

void SetCameraLocation(JNIEnv* env, jobject object, jfloat x, jfloat y, jfloat z) {
    constexpr auto scale = CameraData::kPointsPerInch;
    if (auto* camera = Camera(env, object)) camera->location = {x * scale, y * scale, z * scale};
}

template <int Axis>
jfloat GetCameraLocation(JNIEnv* env, jobject object) {
    const auto* camera = Camera(env, object);
    return camera ? camera->location[Axis] / CameraData::kPointsPerInch : 0.f;
}

jfloat DotCameraNormal(JNIEnv* env, jobject object, jfloat x, jfloat y, jfloat z) {
    if (const auto* camera = Camera(env, object)) {
        const auto& r = camera->transform.rotation;
        // The normal is the cross product of the plane's +X and -Y axes.
        return (r[6] * r[4] - r[3] * r[7]) * x + (r[0] * r[7] - r[6] * r[1]) * y +
               (r[3] * r[1] - r[0] * r[4]) * z;
    }
    return 0.f;
}

void GetCameraMatrix(JNIEnv* env, jobject object, jlong matrix) {
    if (const auto* camera = Camera(env, object))
        if (auto* values = MatrixValues(env, matrix)) *values = camera->Projection();
}

void ApplyCamera(JNIEnv* env, jobject object, jlong canvas) {
    if (const auto* camera = Camera(env, object))
        if (auto target = Canvas(env, canvas)) ConcatCanvas(target, camera->Projection());
}

void RegisterCamera(interp::Vm& vm) {
    constexpr auto name = "android/graphics/Camera";
    if (!RegisterIfDeclared(vm, name, Method<CreateCamera>(vm, "nativeConstructor", "()V"))) return;
    Register(vm, name,
             Method<DestroyCamera>(vm, "nativeDestructor", "()V"),
             Method<SaveCamera>(vm, "save", "()V"),
             Method<RestoreCamera>(vm, "restore", "()V"),
             Method<TranslateCamera>(vm, "translate", "(FFF)V"),
             Method<RotateCameraAxis<0>>(vm, "rotateX", "(F)V"),
             Method<RotateCameraAxis<1>>(vm, "rotateY", "(F)V"),
             Method<RotateCameraAxis<2>>(vm, "rotateZ", "(F)V"),
             Method<RotateCameraAxes>(vm, "rotate", "(FFF)V"),
             Method<SetCameraLocation>(vm, "setLocation", "(FFF)V"),
             Method<GetCameraLocation<0>>(vm, "getLocationX", "()F"),
             Method<GetCameraLocation<1>>(vm, "getLocationY", "()F"),
             Method<GetCameraLocation<2>>(vm, "getLocationZ", "()F"),
             Method<DotCameraNormal>(vm, "dotWithNormal", "(FFF)F"),
             Method<GetCameraMatrix>(vm, "nativeGetMatrix", "(J)V"),
             Method<ApplyCamera>(vm, "nativeApplyToCanvas", "(J)V"));
}

} // namespace
