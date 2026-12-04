namespace {

struct JpegStream {
    JNIEnv* env;
    jobject stream;
    jmethodID write;
    jbyteArray scratch;
    std::vector<jbyte> pending;
    std::vector<jbyte> app1;
    size_t used = 0;
    size_t before_exif = 2;
    bool failed = false;

    void Flush() {
        if (used == 0 || failed) return;
        const auto count = static_cast<jint>(used);
        env->SetByteArrayRegion(scratch, 0, count, pending.data());
        if (!env->ExceptionCheck()) env->CallVoidMethod(stream, write, scratch, 0, count);
        failed = env->ExceptionCheck();
        used = 0;
    }

    void Append(std::span<const jbyte> bytes) {
        while (!bytes.empty() && !failed) {
            const auto count = std::min(bytes.size(), pending.size() - used);
            std::memcpy(pending.data() + used, bytes.data(), count);
            used += count;
            bytes = bytes.subspan(count);
            if (used == pending.size()) Flush();
        }
    }

    static void Write(void* context, void* data, int size) {
        auto& output = *static_cast<JpegStream*>(context);
        auto bytes = std::span(static_cast<const jbyte*>(data), static_cast<size_t>(size));
        if (!output.app1.empty() && output.before_exif) {
            const auto count = std::min(bytes.size(), output.before_exif);
            output.Append(bytes.first(count));
            bytes = bytes.subspan(count);
            output.before_exif -= count;
            if (!output.before_exif) output.Append(output.app1);
        }
        output.Append(bytes);
    }
};

std::optional<std::vector<jbyte>> JpegExif(JNIEnv* env, jbyteArray exif) {
    const jint size = exif ? env->GetArrayLength(exif) : 0;
    if (size == 0) return std::vector<jbyte>{};
    if (size > UINT16_MAX - 2) return std::nullopt;
    constexpr std::array<jbyte, 6> signature{'E', 'x', 'i', 'f', 0, 0};
    std::array<jbyte, signature.size()> prefix{};
    if (size >= jsize(prefix.size())) env->GetByteArrayRegion(exif, 0, prefix.size(), prefix.data());
    const bool prefixed = prefix == signature;
    const size_t extra = prefixed ? 0 : signature.size();
    const size_t length = 2 + extra + size;
    if (length > UINT16_MAX || env->ExceptionCheck()) return std::nullopt;
    std::vector<jbyte> segment(2 + length);
    segment[0] = static_cast<jbyte>(0xff);
    segment[1] = static_cast<jbyte>(0xe1);
    segment[2] = static_cast<jbyte>(length >> 8);
    segment[3] = static_cast<jbyte>(length);
    if (!prefixed) std::ranges::copy(signature, segment.begin() + 4);
    env->GetByteArrayRegion(exif, 0, size, segment.data() + 4 + extra);
    if (env->ExceptionCheck()) return std::nullopt;
    return segment;
}

constexpr jint kNv21 = 17, kYuy2 = 20, kYuv420 = 35;
using YuvPlanes = std::array<jint, 3>;

jboolean EncodeYuvJpeg(JNIEnv* env, jbyteArray data, jint format, jint width, jint height,
                       const YuvPlanes& offset, const YuvPlanes& stride, jint quality, jobject stream,
                       jbyteArray scratch, jbyteArray exif) {
    const bool nv21 = format == kNv21, packed = format == kYuy2, planar = format == kYuv420;
    if (width <= 0 || height <= 0 || width > UINT16_MAX || height > UINT16_MAX ||
        (!planar && width % 2) || (nv21 && height % 2) || int64_t(width) * height > INT32_MAX / 3 ||
        quality < 0 || quality > 100 || !data || !stream || !scratch) return false;
    const jint buffer_size = std::min(32768, env->GetArrayLength(scratch));
    if (buffer_size == 0) return false;
    const auto data_size = env->GetArrayLength(data);
    const auto fits = [&](int plane, int rows, int row_bytes) {
        return offset[plane] >= 0 && stride[plane] >= row_bytes &&
            offset[plane] + int64_t(rows - 1) * stride[plane] + row_bytes <= data_size;
    };
    const jint row_bytes = packed ? width * 2 : width;
    const jint chroma_rows = (height + 1) / 2, chroma_width = (width + 1) / 2;
    const jint chroma_bytes = nv21 ? width : planar ? chroma_width : 0;
    if (!fits(0, height, row_bytes) || (!packed && !fits(1, chroma_rows, chroma_bytes)) ||
        (planar && !fits(2, chroma_rows, chroma_width))) return false;
    auto app1 = JpegExif(env, exif);
    if (!app1) return false;

    std::vector<uint8_t> rgb(size_t(width) * height * 3);
    std::vector<jbyte> row(row_bytes), chroma(chroma_bytes), v(planar ? chroma_width : 0);
    const auto channel = [](int y, int delta) {
        return static_cast<uint8_t>(std::clamp(y + ((delta + 32768) >> 16), 0, 255));
    };
    auto* pixel = rgb.data();
    for (jint y = 0; y < height; ++y) {
        env->GetByteArrayRegion(data, offset[0] + y * stride[0], row_bytes, row.data());
        if (!packed && y % 2 == 0 && !env->ExceptionCheck()) {
            env->GetByteArrayRegion(data, offset[1] + (y / 2) * stride[1], chroma_bytes, chroma.data());
            if (planar && !env->ExceptionCheck())
                env->GetByteArrayRegion(data, offset[2] + (y / 2) * stride[2], chroma_width, v.data());
        }
        if (env->ExceptionCheck()) return false;
        for (jint x = 0; x < width; x += 2) {
            const auto* pair = row.data() + (packed ? x * 2 : x);
            const int cb = uint8_t(packed ? pair[1] : nv21 ? chroma[x + 1] : chroma[x / 2]) - 128;
            const int cr = uint8_t(packed ? pair[3] : nv21 ? chroma[x] : v[x / 2]) - 128;
            // The camera JPEG path uses full-range YCbCr (BT.601 coefficients).
            const auto write_pixel = [&](int luma) {
                *pixel++ = channel(luma, 91881 * cr);
                *pixel++ = channel(luma, -22554 * cb - 46802 * cr);
                *pixel++ = channel(luma, 116130 * cb);
            };
            write_pixel(uint8_t(pair[0]));
            if (x + 1 < width) write_pixel(uint8_t(pair[packed ? 2 : 1]));
        }
    }
    const auto type = env->GetObjectClass(stream);
    const auto write = env->GetMethodID(type, "write", "([BII)V");
    env->DeleteLocalRef(type);
    if (!write) return false;
    JpegStream output{env, stream, write, scratch, std::vector<jbyte>(buffer_size), std::move(*app1)};
    // stb uses zero to request its default quality.
    if (!stbi_write_jpg_to_func(JpegStream::Write, &output, width, height, 3, rgb.data(),
                                std::max(1, quality))) return false;
    output.Flush();
    return !output.failed;
}

jboolean CompressYuvJpeg(JNIEnv* env, jclass, jbyteArray data, jint format, jint width, jint height,
                         jintArray offsets, jintArray strides, jint quality, jobject stream,
                         jbyteArray scratch) {
    return CallSafely(env, [&]() -> jboolean {
        if (format != kNv21 && format != kYuy2) return false;
        const jint planes = format == kNv21 ? 2 : 1;
        if (!offsets || !strides || env->GetArrayLength(offsets) < planes ||
            env->GetArrayLength(strides) < planes) return false;
        YuvPlanes offset{}, stride{};
        env->GetIntArrayRegion(offsets, 0, planes, offset.data());
        env->GetIntArrayRegion(strides, 0, planes, stride.data());
        if (env->ExceptionCheck()) return false;
        return EncodeYuvJpeg(env, data, format, width, height, offset, stride, quality, stream, scratch, nullptr);
    });
}

jboolean CompressYuvJpegR(JNIEnv* env, jclass, jbyteArray, jint, jbyteArray sdr, jint format, jint width,
                          jint height, jint quality, jobject stream, jbyteArray scratch, jbyteArray exif,
                          jintArray, jintArray strides) {
    // Encode the SDR image independently of the HDR enhancement data.
    return CallSafely(env, [&]() -> jboolean {
        const int planes = format == kYuv420 ? 3 : format == kNv21 ? 2 : format == kYuy2 ? 1 : 0;
        if (!planes || !strides || env->GetArrayLength(strides) < planes || height <= 0) return false;
        YuvPlanes offset{}, stride{};
        env->GetIntArrayRegion(strides, 0, planes, stride.data());
        if (env->ExceptionCheck()) return false;
        int64_t end = 0;
        for (int i = 1; i < planes; ++i) {
            end += int64_t(stride[i - 1]) * (i == 1 ? height : (int64_t(height) + 1) / 2);
            if (end < 0 || end > INT32_MAX) return false;
            offset[i] = end;
        }
        return EncodeYuvJpeg(env, sdr, format, width, height, offset, stride, quality, stream, scratch, exif);
    });
}

} // namespace
