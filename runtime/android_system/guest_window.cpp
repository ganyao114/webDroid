#include "hybrid_jni_bridge.h"

#include "bionic_internal.h"
#include "bitmap_access.h"
#include "guest_media.h"

#include <algorithm>
#include <cerrno>

namespace wa::system {
namespace {

class LocalFrame {
  public:
    explicit LocalFrame(JNIEnv* env) : env_(env) {
        if (env_->PushLocalFrame(24) != JNI_OK) throw interp::ManagedException{};
    }
    ~LocalFrame() { env_->PopLocalFrame(nullptr); }

  private:
    JNIEnv* env_;
};

void SetWindowError(wa_host_call_ctx_t& ctx, int error) {
    ctx.ret0 = static_cast<uint32_t>(-dbt::GuestErrno(error));
}

// Mirror the guest pointer layout of AOSP libs/nativewindow/include/system/window.h.
template<class Word> struct NativeWindowAbi {
    uint32_t magic = ('_' << 24) | ('w' << 16) | ('n' << 8) | 'd';
    int32_t version = sizeof(NativeWindowAbi);
    Word reserved[4]{};
    Word inc_ref = 0, dec_ref = 0;
    uint32_t flags = 0;
    int32_t min_swap_interval = 0, max_swap_interval = 0;
    float xdpi = 0, ydpi = 0;
    Word oem[4]{};
    Word set_swap_interval = 0;
    Word dequeue_deprecated = 0, lock_deprecated = 0, queue_deprecated = 0;
    Word query = 0, perform = 0, cancel_deprecated = 0;
    Word dequeue = 0, queue = 0, cancel = 0;
};
static_assert(offsetof(NativeWindowAbi<uint64_t>, query) == 0x90);
static_assert(offsetof(NativeWindowAbi<uint32_t>, query) == 0x54);

enum class WindowQuery : int32_t {
    Width = 0, Height = 1, Format = 2, ConcreteType = 5, IsValid = 17,
};
enum class WindowPerform : int32_t {
    SetUsage = 0, SetBuffersGeometry = 5, Lock = 11, UnlockAndPost = 12, Connect = 13, Disconnect = 14,
};

constexpr int kRgba8888 = ANDROID_BITMAP_FORMAT_RGBA_8888;
constexpr int kRgbx8888 = 2;
constexpr int kRgb565 = ANDROID_BITMAP_FORMAT_RGB_565;
constexpr int kYv12 = 0x32315659;
constexpr uint32_t kCpuUsageMask = 0x33; // GRALLOC_USAGE_SW_READ_OFTEN | GRALLOC_USAGE_SW_WRITE_OFTEN
constexpr const char* kTexture = "Landroid/graphics/SurfaceTexture;";
constexpr const char* kBitmap = "Landroid/graphics/Bitmap;";

struct Yv12Layout {
    explicit Yv12Layout(const AndroidBitmapInfo& info)
        : stride(dbt::AlignUp(info.width, 16)), chroma_stride(dbt::AlignUp(stride / 2, 16)),
          cr_offset(stride * info.height), cb_offset(cr_offset + chroma_stride * (info.height / 2)) {}

    size_t Size() const { return cb_offset + (cb_offset - cr_offset); }

    size_t stride, chroma_stride, cr_offset, cb_offset;
};

void PackYv12(std::span<const uint8_t> rgba, std::span<uint8_t> yv12, const AndroidBitmapInfo& info,
              const Yv12Layout& layout) {
    // Limited-range BT.601. One chroma sample represents four pixels.
    for (uint32_t y = 0; y < info.height; y += 2) {
        for (uint32_t x = 0; x < info.width; x += 2) {
            int red = 0, green = 0, blue = 0;
            for (uint32_t dy = 0; dy < 2; ++dy) {
                for (uint32_t dx = 0; dx < 2; ++dx) {
                    const auto* pixel = rgba.data() + size_t(y + dy) * info.stride + 4 * (x + dx);
                    yv12[(y + dy) * layout.stride + x + dx] =
                        16 + ((66 * pixel[0] + 129 * pixel[1] + 25 * pixel[2] + 128) >> 8);
                    red += pixel[0];
                    green += pixel[1];
                    blue += pixel[2];
                }
            }
            const auto chroma = (y / 2) * layout.chroma_stride + x / 2;
            yv12[layout.cr_offset + chroma] = 128 + ((112 * red - 94 * green - 18 * blue + 512) >> 10);
            yv12[layout.cb_offset + chroma] = 128 + ((-38 * red - 74 * green + 112 * blue + 512) >> 10);
        }
    }
}

void UnpackYv12(std::span<const uint8_t> yv12, std::span<uint8_t> rgba, const AndroidBitmapInfo& info,
                const Yv12Layout& layout) {
    static constexpr auto kLuma = [] {
        std::array<int, 256> table{};
        for (int i = 0; i < 256; ++i) table[i] = i > 16 ? 298 * (i - 16) : 0;
        return table;
    }();
    const auto clamp_u8 = [](int value) noexcept -> uint8_t {
        return static_cast<uint8_t>(value <= 0 ? 0 : value >= 255 ? 255 : value);
    };
    const auto write_pixel = [&](uint8_t* dst, uint8_t y_sample, int r_delta, int g_delta, int b_delta) noexcept {
        const int luma = kLuma[y_sample];
        dst[0] = clamp_u8((luma + r_delta) >> 8);
        dst[1] = clamp_u8((luma + g_delta) >> 8);
        dst[2] = clamp_u8((luma + b_delta) >> 8);
        dst[3] = 0xff;
    };
    const uint8_t* const y_base = yv12.data();
    const uint8_t* const cr_base = yv12.data() + layout.cr_offset;
    const uint8_t* const cb_base = yv12.data() + layout.cb_offset;
    uint8_t* const dst_base = rgba.data();
    for (uint32_t y = 0; y < info.height; y += 2) {
        const uint8_t* const y0 = y_base + size_t(y) * layout.stride;
        const uint8_t* const y1 = y0 + layout.stride;
        const size_t chroma_row = size_t(y >> 1) * layout.chroma_stride;
        const uint8_t* const cr_row = cr_base + chroma_row;
        const uint8_t* const cb_row = cb_base + chroma_row;
        uint8_t* dst0 = dst_base + size_t(y) * info.stride;
        uint8_t* dst1 = dst0 + info.stride;
        for (uint32_t x = 0; x < info.width; x += 2) {
            const uint32_t cx = x >> 1;
            const int cr = int(cr_row[cx]) - 128;
            const int cb = int(cb_row[cx]) - 128;
            const int r_delta = 409 * cr + 128;
            const int g_delta = -100 * cb - 208 * cr + 128;
            const int b_delta = 516 * cb + 128;
            write_pixel(dst0, y0[x], r_delta, g_delta, b_delta);
            write_pixel(dst0 + 4, y0[x + 1], r_delta, g_delta, b_delta);
            write_pixel(dst1, y1[x], r_delta, g_delta, b_delta);
            write_pixel(dst1 + 4, y1[x + 1], r_delta, g_delta, b_delta);
            dst0 += 8;
            dst1 += 8;
        }
    }
}

size_t PackWindowPixels(std::span<uint8_t> rgba, int32_t format) {
    if (format != kRgb565) return rgba.size();
    for (size_t pixel = 0; pixel < rgba.size() / 4; ++pixel) {
        const auto* color = rgba.data() + pixel * 4;
        const uint16_t packed = (color[0] >> 3) << 11 | (color[1] >> 2) << 5 | (color[2] >> 3);
        rgba[pixel * 2] = static_cast<uint8_t>(packed);
        rgba[pixel * 2 + 1] = static_cast<uint8_t>(packed >> 8);
    }
    return rgba.size() / 2;
}

void UnpackWindowPixels(std::span<uint8_t> rgba, int32_t format) {
    if (format == kRgb565) {
        for (size_t count = rgba.size() / 4; count; --count) {
            const size_t pixel = count - 1;
            const uint16_t packed = rgba[pixel * 2] | uint16_t(rgba[pixel * 2 + 1]) << 8;
            const unsigned r = packed >> 11, g = (packed >> 5) & 63, b = packed & 31;
            auto* color = rgba.data() + pixel * 4;
            color[0] = (r << 3) | (r >> 2);
            color[1] = (g << 2) | (g >> 4);
            color[2] = (b << 3) | (b >> 2);
            color[3] = 0xff;
        }
    } else if (format == kRgbx8888) {
        for (size_t alpha = 3; alpha < rgba.size(); alpha += 4) rgba[alpha] = 0xff;
    }
}

std::pair<jint, jint> WindowSize(JNIEnv* env, jobject surface, jclass type) {
    const auto size = env->GetMethodID(type, "getDefaultSize", "()Landroid/graphics/Point;");
    const auto point = env->CallObjectMethod(surface, size);
    if (!point) return {};
    const auto point_type = env->GetObjectClass(point);
    return {env->GetIntField(point, env->GetFieldID(point_type, "x", "I")),
            env->GetIntField(point, env->GetFieldID(point_type, "y", "I"))};
}

jobject SurfaceTexture(JNIEnv* env, jobject surface, jclass type) {
    return env->GetObjectField(surface, env->GetFieldID(type, "mTexture", kTexture));
}

} // namespace

struct CodecSurface::Peer {
    JNIEnv* env;
    jobject texture = nullptr;
    jmethodID bind = nullptr, unbind = nullptr, present = nullptr;
    ~Peer() { if (texture) env->DeleteGlobalRef(texture); }
};

CodecSurface::CodecSurface(std::unique_ptr<Peer> peer) : peer_(std::move(peer)) {}
CodecSurface::~CodecSurface() = default;

std::unique_ptr<CodecSurface> CodecSurface::FromJava(JNIEnv* env, jobject surface) {
    if (!surface) return {};
    const auto type = env->GetObjectClass(surface);
    const auto valid = env->GetMethodID(type, "isValid", "()Z");
    if (!valid || !env->CallBooleanMethod(surface, valid)) return {};
    const auto texture = SurfaceTexture(env, surface, type);
    if (!texture) return {};
    const auto texture_type = env->GetObjectClass(texture);
    auto peer = std::make_unique<Peer>(Peer{.env = env});
    peer->bind = env->GetMethodID(texture_type, "bindEmbeddedVideo", "(IIZ)V");
    peer->unbind = env->GetMethodID(texture_type, "unbindEmbeddedVideo", "(I)V");
    peer->present = env->GetMethodID(texture_type, "postEmbeddedVideoFrame", "(IJ)V");
    if (!peer->bind || !peer->unbind || !peer->present) return {};
    // A SurfaceControl can move between views while this producer stays connected.
    peer->texture = env->NewGlobalRef(texture);
    if (!peer->texture) return {};
    return std::unique_ptr<CodecSurface>(new CodecSurface(std::move(peer)));
}

void CodecSurface::Bind(uint32_t stream, int32_t rotation, bool crop) {
    auto* env = peer_->env;
    env->CallVoidMethod(peer_->texture, peer_->bind, static_cast<jint>(stream),
                        static_cast<jint>(rotation), static_cast<jboolean>(crop));
}

void CodecSurface::Unbind(uint32_t stream) {
    auto* env = peer_->env;
    env->CallVoidMethod(peer_->texture, peer_->unbind, static_cast<jint>(stream));
}

void CodecSurface::Present(uint32_t stream, int64_t timestamp_ns) {
    peer_->env->CallVoidMethod(peer_->texture, peer_->present, static_cast<jint>(stream),
                               static_cast<jlong>(timestamp_ns));
}

JNIEnv* HybridJniBridge::MediaEnvironment() {
    return jni_.IsVmThread() && !Env()->ExceptionCheck() ? Env() : nullptr;
}

jobject HybridJniBridge::NativeWindowSurface(uint64_t window) {
    const auto found = windows_.find(window);
    return found == windows_.end() ? nullptr : found->second.surface;
}

void HybridJniBridge::UpdateNativeWindowSize(interp::Object* texture, int32_t width, int32_t height) {
    std::lock_guard lock(windows_mutex_);
    for (auto& [address, window] : windows_) {
        if (window.texture != texture) continue;
        window.width = width;
        window.height = height;
    }
}

template<HybridJniBridge::WindowOp operation>
int32_t HybridJniBridge::WindowCall(wa_host_call_ctx_t* ctx, void* user) {
    auto& bridge = *static_cast<HybridJniBridge*>(user);
    if constexpr (operation == WindowOp::Width || operation == WindowOp::Height || operation == WindowOp::Format) {
        std::lock_guard lock(bridge.windows_mutex_);
        const auto found = bridge.windows_.find(ctx->args[0]);
        if (found == bridge.windows_.end()) SetWindowError(*ctx, EINVAL);
        else if constexpr (operation == WindowOp::Width) ctx->ret0 = found->second.width;
        else if constexpr (operation == WindowOp::Height) ctx->ret0 = found->second.height;
        else ctx->ret0 = found->second.format;
        return WA_OK;
    }
    auto* env = bridge.Env();
    if (!bridge.jni_.IsVmThread() || env->ExceptionCheck()) return WA_ERR_INVALID;
    try {
        LocalFrame frame(env);
        bridge.DispatchWindow(operation, *ctx);
        if (!env->ExceptionCheck()) return WA_OK;
    } catch (const interp::ManagedException&) {
    } catch (const dbt::GuestFault& fault) {
        if (fault.status != WA_ERR_NOMEM) return fault.status;
        if (operation != WindowOp::FromSurface) SetWindowError(*ctx, ENOMEM);
        return WA_OK;
    } catch (const std::bad_alloc&) {
        if (operation != WindowOp::FromSurface) SetWindowError(*ctx, ENOMEM);
        return WA_OK;
    }
    env->ExceptionClear();
    if (operation != WindowOp::FromSurface) SetWindowError(*ctx, EINVAL);
    return WA_OK;
}

void HybridJniBridge::RegisterNativeWindow() {
    const dbt::Builtin functions[] = {
        {"ANativeWindow_fromSurface", WindowCall<WindowOp::FromSurface>},
        {"ANativeWindow_acquire", WindowCall<WindowOp::Acquire>},
        {"ANativeWindow_release", WindowCall<WindowOp::Release>},
        {"ANativeWindow_setBuffersGeometry", WindowCall<WindowOp::Geometry>},
        {"ANativeWindow_lock", WindowCall<WindowOp::Lock>},
        {"ANativeWindow_unlockAndPost", WindowCall<WindowOp::Post>},
    };
    for (const auto& function : functions)
        dbt::CheckGuest(wa_dbt_register_symbol(&dbt_, "libandroid.so", function.name, function.function, this));
    const dbt::Builtin queries[] = {
        {"ANativeWindow_getWidth", WindowCall<WindowOp::Width>},
        {"ANativeWindow_getHeight", WindowCall<WindowOp::Height>},
        {"ANativeWindow_getFormat", WindowCall<WindowOp::Format>},
    };
    for (const auto& function : queries)
        dbt::CheckGuest(dbt::RegisterHost(dbt_, "libandroid.so", function.name, function.function, this,
                                          false, nullptr, false, dbt::HostAffinity::WorkerSafe));
    const auto hook = [&](std::string_view name, wa_host_symbol_fn function, uint64_t& address) {
        dbt::CheckGuest(dbt::RegisterHost(dbt_, "ANativeWindow", name, function, this, false, &address));
    };
    hook("incRef", WindowCall<WindowOp::Acquire>, window_hooks_.acquire);
    hook("decRef", WindowCall<WindowOp::Release>, window_hooks_.release);
    hook("query", WindowCall<WindowOp::Query>, window_hooks_.query);
    hook("perform", WindowCall<WindowOp::Perform>, window_hooks_.perform);
    hook("unsupported", WindowCall<WindowOp::Unsupported>, window_hooks_.unsupported);
}

void HybridJniBridge::ClearWindowLock(GuestWindow& window) {
    if (window.canvas) jni_.DeleteGlobal(std::exchange(window.canvas, nullptr));
    if (window.bitmap) jni_.DeleteGlobal(std::exchange(window.bitmap, nullptr));
}

void HybridJniBridge::DispatchWindow(WindowOp operation, wa_host_call_ctx_t& ctx) {
    auto* env = Env();
    if (operation == WindowOp::FromSurface) {
        if (ctx.args[0] != jni_env_ || !ctx.args[1]) return;
        const auto surface = Ref(ctx.args[1]);
        const auto type = env->FindClass("android/view/Surface");
        if (!type || !env->IsInstanceOf(surface, type) ||
            !env->CallBooleanMethod(surface, env->GetMethodID(type, "isValid", "()Z"))) return;
        const jvalue texture{.l = SurfaceTexture(env, surface, type)};
        // Keep an independent Java Surface so release() on the caller's reference
        // does not invalidate the native handle to the same producer.
        const auto constructor = env->GetMethodID(type, "<init>", "(Landroid/graphics/SurfaceTexture;)V");
        const auto peer = env->NewObjectA(type, constructor, &texture);
        if (!peer) return;
        const auto [width, height] = WindowSize(env, peer, type);
        if (env->ExceptionCheck()) return;
        const auto create_abi = [&]<class Word>() {
            NativeWindowAbi<Word> abi;
            abi.inc_ref = static_cast<Word>(window_hooks_.acquire);
            abi.dec_ref = static_cast<Word>(window_hooks_.release);
            abi.query = static_cast<Word>(window_hooks_.query);
            abi.perform = static_cast<Word>(window_hooks_.perform);
            const auto unsupported = static_cast<Word>(window_hooks_.unsupported);
            abi.set_swap_interval = unsupported;
            abi.dequeue_deprecated = abi.lock_deprecated = abi.queue_deprecated = abi.cancel_deprecated = unsupported;
            abi.dequeue = abi.queue = abi.cancel = unsupported;
            auto storage = AllocateMemory(sizeof(abi));
            memory_.Write(storage->GuestAddress(), abi);
            return storage;
        };
        auto storage = arch_ == WA_ARCH_ARM64 ? create_abi.operator()<uint64_t>() : create_abi.operator()<uint32_t>();
        const auto address = storage->GuestAddress();
        auto* global = env->NewGlobalRef(peer);
        if (!global) return;
        try {
            std::lock_guard lock(windows_mutex_);
            windows_.emplace(address, GuestWindow{.surface = global, .texture = interp::JniBridge::Read(texture.l),
                                                  .width = width, .height = height, .abi = std::move(storage)});
        } catch (...) {
            jni_.DeleteGlobal(global);
            throw;
        }
        ctx.ret0 = address;
        return;
    }

    const auto found = windows_.find(ctx.args[0]);
    if (found == windows_.end()) {
        if (operation != WindowOp::Acquire && operation != WindowOp::Release) SetWindowError(ctx, EINVAL);
        return;
    }
    auto& window = found->second;
    const auto type = env->GetObjectClass(window.surface);
    switch (operation) {
    case WindowOp::Acquire: ++window.references; return;
    case WindowOp::Release:
        if (--window.references == 0) {
            if (window.canvas) {
                const auto texture = SurfaceTexture(env, window.surface, type);
                const auto texture_class = env->GetObjectClass(texture);
                env->SetObjectField(texture, env->GetFieldID(texture_class, "mWorkingFrame", kBitmap), nullptr);
            }
            ClearWindowLock(window);
            window.pixels.reset();
            jni_.DeleteGlobal(window.surface);
            std::lock_guard lock(windows_mutex_);
            windows_.erase(found);
        }
        return;
    case WindowOp::Query: {
        if (!ctx.args[2]) return SetWindowError(ctx, EINVAL);
        int32_t value;
        const auto query = static_cast<WindowQuery>(ctx.args[1]);
        switch (query) {
        case WindowQuery::Width: value = window.width; break;
        case WindowQuery::Height: value = window.height; break;
        case WindowQuery::Format: value = window.format; break;
        case WindowQuery::ConcreteType: value = 1; break; // NATIVE_WINDOW_SURFACE
        case WindowQuery::IsValid:
            value = env->CallBooleanMethod(window.surface, env->GetMethodID(type, "isValid", "()Z"));
            break;
        default: return SetWindowError(ctx, EINVAL);
        }
        memory_.Write<int32_t>(ctx.args[2], value);
        return;
    }
    case WindowOp::Perform: {
        const auto op = static_cast<WindowPerform>(ctx.args[1]);
        const auto api = static_cast<int32_t>(ctx.args[2]);
        switch (op) {
        case WindowPerform::SetUsage:
            if (static_cast<uint32_t>(ctx.args[2]) & ~kCpuUsageMask) return SetWindowError(ctx, ENOTSUP);
            return; // Window buffers are backed by CPU-readable and writable memory.
        case WindowPerform::Connect:
            if (api < 1 || api > 4 || window.connected_api) return SetWindowError(ctx, EINVAL);
            window.connected_api = api;
            return;
        case WindowPerform::Disconnect:
            if (!api || window.connected_api != api) return SetWindowError(ctx, EINVAL);
            window.connected_api = 0;
            return;
        case WindowPerform::SetBuffersGeometry: case WindowPerform::Lock: case WindowPerform::UnlockAndPost:
            std::move(ctx.args + 2, ctx.args + 5, ctx.args + 1);
            DispatchWindow(op == WindowPerform::SetBuffersGeometry ? WindowOp::Geometry :
                           op == WindowPerform::Lock ? WindowOp::Lock : WindowOp::Post, ctx);
            return;
        default: return SetWindowError(ctx, ENOENT);
        }
    }
    case WindowOp::Unsupported: return SetWindowError(ctx, ENOTSUP);
    case WindowOp::Geometry: {
        const auto width = static_cast<int32_t>(ctx.args[1]), height = static_cast<int32_t>(ctx.args[2]);
        const auto format = static_cast<int32_t>(ctx.args[3]);
        if (window.canvas) return SetWindowError(ctx, EBUSY);
        if (width < 0 || height < 0 || (!width != !height) ||
                (format && format != kRgba8888 && format != kRgbx8888 && format != kRgb565 && format != kYv12))
            return SetWindowError(ctx, EINVAL);
        if (format == kYv12 && ((width ? width : window.width) % 2 || (height ? height : window.height) % 2))
            return SetWindowError(ctx, EINVAL);
        if (width && height) {
            const auto texture = SurfaceTexture(env, window.surface, type);
            const auto size = env->GetMethodID(env->GetObjectClass(texture), "setDefaultBufferSize", "(II)V");
            env->CallVoidMethod(texture, size, width, height);
        }
        if (!env->ExceptionCheck()) {
            std::lock_guard lock(windows_mutex_);
            window.format = format ? format : kRgba8888;
        }
        return;
    }
    case WindowOp::Lock: {
        if (!ctx.args[1] || window.canvas) return SetWindowError(ctx, EINVAL);
        const auto lock = env->GetMethodID(type, "lockCanvas", "(Landroid/graphics/Rect;)Landroid/graphics/Canvas;");
        const auto locked_canvas = env->GetFieldID(type, "mLockedCanvas", "Landroid/graphics/Canvas;");
        const auto texture = SurfaceTexture(env, window.surface, type);
        const auto working_frame = env->GetFieldID(env->GetObjectClass(texture), "mWorkingFrame", kBitmap);
        std::array<jint, 4> dirty{};
        jobject rect = nullptr;
        if (ctx.args[2]) {
            memory_.Read(ctx.args[2], dirty.data(), sizeof(dirty));
            const auto rect_class = env->FindClass("android/graphics/Rect");
            const auto constructor = env->GetMethodID(rect_class, "<init>", "(IIII)V");
            rect = env->NewObject(rect_class, constructor, dirty[0], dirty[1], dirty[2], dirty[3]);
            if (!rect) return SetWindowError(ctx, EINVAL);
        }
        const auto canvas = env->CallObjectMethod(window.surface, lock, rect);
        if (!canvas) return SetWindowError(ctx, EINVAL);
        const auto cancel = [&] {
            env->SetObjectField(texture, working_frame, nullptr);
            env->SetObjectField(window.surface, locked_canvas, nullptr);
            ClearWindowLock(window);
        };
        try {
            const auto image = env->GetObjectField(texture, working_frame);
            const auto bitmap = ui_jni::AccessNativeBitmap(env, image);
            const bool yv12 = window.format == kYv12;
            if (!bitmap.data || !bitmap.writable || bitmap.info.format != kRgba8888 ||
                    (yv12 && (bitmap.info.width % 2 || bitmap.info.height % 2))) {
                cancel();
                return SetWindowError(ctx, EINVAL);
            }
            size_t stride = bitmap.info.stride / sizeof(uint32_t);
            size_t buffer_size = 0;
            // Full-surface YV12 locks (e.g. software video output) overwrite
            // the whole frame; skip reading back and re-encoding RGBA pixels.
            if (yv12 && !rect) {
                const Yv12Layout layout(bitmap.info);
                stride = layout.stride;
                buffer_size = layout.Size();
                if (!window.pixels || window.pixels->size < buffer_size) {
                    window.pixels = AllocateMemory(buffer_size);
                }
            } else {
                const size_t rgba_size = size_t(bitmap.info.stride) * bitmap.info.height;
                window.scratch_rgba.resize(rgba_size);
                ui_jni::CopyNativeBitmapPixels(bitmap, window.scratch_rgba, false);
                std::span<const uint8_t> packed;
                if (yv12) {
                    const Yv12Layout layout(bitmap.info);
                    window.scratch_planar.resize(layout.Size());
                    PackYv12(window.scratch_rgba, window.scratch_planar, bitmap.info, layout);
                    stride = layout.stride;
                    packed = window.scratch_planar;
                } else {
                    packed = std::span(window.scratch_rgba).first(PackWindowPixels(window.scratch_rgba, window.format));
                }
                buffer_size = packed.size();
                if (!window.pixels || window.pixels->size < buffer_size) {
                    window.pixels = AllocateMemory(buffer_size);
                }
                if (!window.pixels->Write(0, packed)) throw dbt::GuestFault{WA_ERR_FAULT};
            }
            window.canvas = env->NewGlobalRef(canvas);
            window.bitmap = env->NewGlobalRef(image);
            if (!window.canvas || !window.bitmap) throw std::bad_alloc();
            const uint32_t header[]{bitmap.info.width, bitmap.info.height, static_cast<uint32_t>(stride),
                                    static_cast<uint32_t>(window.format)};
            const uint32_t reserved[6]{};
            memory_.Write(ctx.args[1], header, sizeof(header));
            memory_.WriteWord(ctx.args[1] + sizeof(header), window.pixels->GuestAddress());
            memory_.Write(ctx.args[1] + sizeof(header) + memory_.width(), reserved, sizeof(reserved));
            if (rect) {
                const auto rect_class = env->GetObjectClass(rect);
                constexpr const char* fields[]{"left", "top", "right", "bottom"};
                for (size_t i = 0; i < dirty.size(); ++i)
                    dirty[i] = env->GetIntField(rect, env->GetFieldID(rect_class, fields[i], "I"));
                memory_.Write(ctx.args[2], dirty.data(), sizeof(dirty));
            }
        } catch (...) {
            cancel();
            throw;
        }
        return;
    }
    case WindowOp::Post: {
        if (!window.canvas) return SetWindowError(ctx, EINVAL);
        const auto bitmap = ui_jni::AccessNativeBitmap(env, window.bitmap);
        if (!bitmap.data || !bitmap.writable) return SetWindowError(ctx, EINVAL);
        const size_t rgba_size = size_t(bitmap.info.stride) * bitmap.info.height;
        window.scratch_rgba.resize(rgba_size);
        if (window.format == kYv12) {
            const Yv12Layout layout(bitmap.info);
            window.scratch_planar.resize(layout.Size());
            if (!window.pixels->Read(0, window.scratch_planar)) return SetWindowError(ctx, EFAULT);
            UnpackYv12(window.scratch_planar, window.scratch_rgba, bitmap.info, layout);
        } else {
            const auto packed = std::span(window.scratch_rgba).first(
                window.format == kRgb565 ? rgba_size / 2 : rgba_size);
            if (!window.pixels->Read(0, packed)) return SetWindowError(ctx, EFAULT);
            UnpackWindowPixels(window.scratch_rgba, window.format);
        }
        ui_jni::CopyNativeBitmapPixels(bitmap, window.scratch_rgba, true);
        const auto post = env->GetMethodID(type, "unlockCanvasAndPost", "(Landroid/graphics/Canvas;)V");
        env->CallVoidMethod(window.surface, post, window.canvas);
        ClearWindowLock(window);
        return;
    }
    case WindowOp::FromSurface: case WindowOp::Width: case WindowOp::Height: case WindowOp::Format: return;
    }
}

} // namespace wa::system
