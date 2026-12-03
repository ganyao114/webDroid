struct BitmapRegionData {
    EncodedImageInfo info;
    std::vector<uint8_t> encoded;
};

namespace {

jobject RegionInputError(JNIEnv* env, const char* message) {
    if (!env->ExceptionCheck()) Throw(env, "java/io/IOException", message);
    return nullptr;
}

jobject NewRegionDecoder(JNIEnv* env, std::vector<uint8_t> encoded) {
    const auto info = ReadImageInfo(encoded);
    if (!info || info->width <= 0 || info->height <= 0 ||
        int64_t(info->width) * info->height > int64_t(kMaxDimension) * kMaxDimension)
        return RegionInputError(env, "Image format or dimensions are unsupported");
    auto* state = GetState(env);
    const auto type = env->FindClass("android/graphics/BitmapRegionDecoder");
    if (!state || !type) return nullptr;
    const auto ctor = env->GetMethodID(type, "<init>", "(J)V");
    if (!ctor) return nullptr;
    auto& peers = Peers<BitmapRegionData, &State::bitmap_regions>(*state);
    const auto id = peers.Insert({*info, std::move(encoded)});
    const auto object = env->NewObject(type, ctor, id);
    if (!object || env->ExceptionCheck()) {
        peers.Erase(id);
        return nullptr;
    }
    peers.Retain(env, object, id);
    return object;
}

jobject RegionFromByteArray(JNIEnv* env, jclass, jbyteArray array, jint offset, jint length) {
    return CallSafely(env, [&]() -> jobject {
        if (!array) {
            Throw(env, "java/lang/NullPointerException", "Image byte array is null");
            return nullptr;
        }
        if (offset < 0 || length < 0 || offset > env->GetArrayLength(array) - length) {
            Throw(env, "java/lang/ArrayIndexOutOfBoundsException", "Image byte range is outside the array");
            return nullptr;
        }
        if (size_t(length) > kMaxEncodedSize) return RegionInputError(env, "Encoded image is too large");
        std::vector<uint8_t> bytes(length);
        env->GetByteArrayRegion(array, offset, length, reinterpret_cast<jbyte*>(bytes.data()));
        return env->ExceptionCheck() ? nullptr : NewRegionDecoder(env, std::move(bytes));
    });
}

jobject RegionFromStream(JNIEnv* env, jclass, jobject stream, jbyteArray scratch) {
    return CallSafely(env, [&]() -> jobject {
        if (!stream) return nullptr;
        auto bytes = ReadImageStream(env, stream, scratch);
        return bytes ? NewRegionDecoder(env, std::move(*bytes)) : RegionInputError(env, "Unable to read image stream");
    });
}

jobject RegionFromDescriptor(JNIEnv* env, jclass, jobject descriptor) {
    return CallSafely(env, [&]() -> jobject {
        if (!descriptor) {
            Throw(env, "java/lang/NullPointerException", "File descriptor is null");
            return nullptr;
        }
        auto& vm = interp::JniBridge::From(env).Vm();
        const auto guest = vm.FindFileHandle(interp::JniBridge::Read(descriptor));
        const auto pin = guest ? guest->Pin() : fd::DescriptorPtr{};
        const int file = guest ? -1 : FileDescriptor(env, descriptor);
        if (!pin && file < 0) return RegionInputError(env, "Invalid image file descriptor");
        std::vector<uint8_t> bytes;
        std::array<uint8_t, 16 * 1024> buffer;
        for (;;) {
            const auto count = pin ? fd::transfer(pin, buffer.data(), buffer.size(), false, bytes.size(), true)
                                   : pread(file, buffer.data(), buffer.size(), bytes.size());
            if (pin ? count == -linux_errno(EINTR) : count < 0 && errno == EINTR) continue;
            if (count < 0 || bytes.size() + count > kMaxEncodedSize)
                return RegionInputError(env, "Unable to read image file descriptor");
            if (count == 0) return NewRegionDecoder(env, std::move(bytes));
            bytes.insert(bytes.end(), buffer.begin(), buffer.begin() + count);
        }
    });
}

void TrackRegionAsset(JNIEnv* env, jclass, jlong handle, jboolean live) {
    CallSafely(env, [&] {
        if (auto* state = GetState(env); state && handle) {
            if (live) state->region_assets.insert(handle);
            else state->region_assets.erase(handle);
        }
    });
}

jobject RegionFromAsset(JNIEnv* env, jclass, jlong handle) {
    return CallSafely(env, [&]() -> jobject {
        const auto* state = GetState(env);
        if (!state || !state->region_assets.contains(handle))
            return RegionInputError(env, "Invalid image asset handle");
        auto* asset = reinterpret_cast<android::Asset*>(static_cast<uintptr_t>(handle));
        const auto length = asset->getLength();
        if (length <= 0 || size_t(length) > kMaxEncodedSize)
            return RegionInputError(env, "Invalid image asset size");
        const auto* bytes = static_cast<const uint8_t*>(asset->getBuffer(false));
        if (!bytes) return RegionInputError(env, "Unable to read image asset");
        return NewRegionDecoder(env, {bytes, bytes + length});
    });
}

template <int EncodedImageInfo::*Dimension>
jint RegionDimension(JNIEnv* env, jclass, jlong id) {
    const auto* region = Peer<BitmapRegionData, &State::bitmap_regions>(env, id);
    return region ? region->info.*Dimension : 0;
}

void CleanRegionDecoder(JNIEnv* env, jclass, jlong id) {
    if (auto* state = GetState(env); state && state->bitmap_regions) state->bitmap_regions->Erase(id);
}

struct RegionAxis {
    int start, extent, padding, pixels, output;

    int Source(int index, int sample) const {
        return start + std::min(extent - 1, index * sample + std::min(sample, extent) / 2);
    }
};

RegionAxis ClipRegionAxis(int from, int length, int limit, int sample) {
    const int start = std::max(0, from);
    const auto end = std::min<int64_t>(int64_t(from) + length, limit);
    if (end <= start) return {};
    const int extent = end - start;
    const int before = (int64_t(start) - from) / sample;
    const int after = (int64_t(from) + length - end) / sample;
    const int pixels = std::max(1, extent / sample);
    return {start, extent, before, pixels, before + pixels + after};
}

jobject DecodeRegion(JNIEnv* env, jclass, jlong id, jint x, jint y, jint width, jint height,
                     jobject options, jlong reused, jlong) {
    return CallSafely(env, [&]() -> jobject {
        const DecodeOptions opts{env, options};
        SetDecodeInfo(opts, -1, -1, nullptr);
        const auto* region = Peer<BitmapRegionData, &State::bitmap_regions>(env, id);
        if (!region) return nullptr;
        const auto sample = std::max(1, opts.Int("inSampleSize"));
        auto info = region->info;
        const auto cols = ClipRegionAxis(x, width, info.width, sample);
        const auto rows = ClipRegionAxis(y, height, info.height, sample);
        if (cols.extent <= 0 || rows.extent <= 0) return nullptr;
        if (opts.Bool("inJustDecodeBounds")) {
            SetDecodeInfo(opts, width, height, info.MimeType());
            return nullptr;
        }
        if (!ValidSize(cols.output, rows.output)) return nullptr;
        const auto rgba = ReadImagePixels(region->encoded, info);
        if (!rgba) return nullptr;

        const bool alpha = info.channels == 2 || info.channels == 4;
        auto bitmap = NewBitmapData(cols.output, rows.output, PreferredConfig(opts), opts.Bool("inMutable") || reused,
                                    alpha, opts.Bool("inPremultiplied", true));
        for (jint row = 0; row < rows.pixels; ++row) {
            auto* dest = bitmap.pixels.data() + (row + rows.padding) * cols.output + cols.padding;
            const int sy = rows.Source(row, sample);
            for (jint col = 0; col < cols.pixels; ++col)
                dest[col] = bitmap.PutColor(ImagePixel(rgba.get(), info.width, cols.Source(col, sample), sy));
        }
        SetDecodeInfo(opts, cols.output, rows.output, info.MimeType());
        if (env->ExceptionCheck()) return nullptr;
        if (reused) return ReuseDecodedBitmap(env, opts, reused, std::move(bitmap));
        return WrapBitmap(env, std::move(bitmap));
    });
}

void RegisterBitmapRegions(interp::Vm& vm) {
    RegisterIfDeclared(vm, "android/content/res/AssetManager",
                       Method<TrackRegionAsset>(vm, "nativeTrackRegionAsset", "(JZ)V"));
    constexpr auto name = "android/graphics/BitmapRegionDecoder";
    if (!RegisterIfDeclared(vm, name,
            Method<RegionFromAsset>(vm, "nativeNewInstance", "(J)Landroid/graphics/BitmapRegionDecoder;"))) return;
    Register(vm, name,
             Method<RegionFromByteArray>(vm, "nativeNewInstance", "([BII)Landroid/graphics/BitmapRegionDecoder;"),
             Method<RegionFromStream>(vm, "nativeNewInstance", "(Ljava/io/InputStream;[B)Landroid/graphics/BitmapRegionDecoder;"),
             Method<RegionFromDescriptor>(vm, "nativeNewInstance", "(Ljava/io/FileDescriptor;)Landroid/graphics/BitmapRegionDecoder;"),
             Method<RegionDimension<&EncodedImageInfo::width>>(vm, "nativeGetWidth", "(J)I"),
             Method<RegionDimension<&EncodedImageInfo::height>>(vm, "nativeGetHeight", "(J)I"),
             Method<CleanRegionDecoder>(vm, "nativeClean", "(J)V"),
             Method<DecodeRegion>(vm, "nativeDecodeRegion",
                 "(JIIIILandroid/graphics/BitmapFactory$Options;JJ)Landroid/graphics/Bitmap;"));
}

} // namespace
