namespace {

struct JpegStream {
    JNIEnv* env;
    jobject stream;
    jmethodID write;
    jbyteArray scratch;
    std::vector<jbyte> pending;
    size_t used = 0;
    bool failed = false;

    void Flush() {
        if (used == 0 || failed) return;
        const auto count = static_cast<jint>(used);
        env->SetByteArrayRegion(scratch, 0, count, pending.data());
        if (!env->ExceptionCheck()) env->CallVoidMethod(stream, write, scratch, 0, count);
        failed = env->ExceptionCheck();
        used = 0;
    }

    static void Write(void* context, void* data, int size) {
        auto& output = *static_cast<JpegStream*>(context);
        auto bytes = std::span(static_cast<const jbyte*>(data), static_cast<size_t>(size));
        while (!bytes.empty() && !output.failed) {
            const auto count = std::min(bytes.size(), output.pending.size() - output.used);
            std::memcpy(output.pending.data() + output.used, bytes.data(), count);
            output.used += count;
            bytes = bytes.subspan(count);
            if (output.used == output.pending.size()) output.Flush();
        }
    }
};

jboolean CompressYuvJpeg(JNIEnv* env, jclass, jbyteArray data, jint format, jint width, jint height,
                         jintArray offsets, jintArray strides, jint quality, jobject stream,
                         jbyteArray scratch) {
    return CallSafely(env, [&]() -> jboolean {
        constexpr jint kNv21 = 17, kYuy2 = 20;
        const bool nv21 = format == kNv21;
        const jint planes = nv21 ? 2 : 1;
        if ((!nv21 && format != kYuy2) || width <= 0 || height <= 0 ||
            width > UINT16_MAX || height > UINT16_MAX || width % 2 || (nv21 && height % 2) ||
            int64_t(width) * height > INT32_MAX / 3 || quality < 0 || quality > 100 ||
            !data || !offsets || !strides || !stream || !scratch ||
            env->GetArrayLength(offsets) < planes || env->GetArrayLength(strides) < planes) return false;
        const jint buffer_size = std::min(32768, env->GetArrayLength(scratch));
        if (buffer_size == 0) return false;

        std::array<jint, 2> offset{}, stride{};
        env->GetIntArrayRegion(offsets, 0, planes, offset.data());
        env->GetIntArrayRegion(strides, 0, planes, stride.data());
        if (env->ExceptionCheck()) return false;
        const auto data_size = env->GetArrayLength(data);
        const auto fits = [&](int plane, int rows, int row_bytes) {
            return offset[plane] >= 0 && stride[plane] >= row_bytes &&
                offset[plane] + int64_t(rows - 1) * stride[plane] + row_bytes <= data_size;
        };
        const jint row_bytes = nv21 ? width : width * 2;
        if (!fits(0, height, row_bytes) || (nv21 && !fits(1, height / 2, width))) return false;

        std::vector<uint8_t> rgb(size_t(width) * height * 3);
        std::vector<jbyte> row(row_bytes), chroma(nv21 ? width : 0);
        const auto channel = [](int y, int delta) {
            return static_cast<uint8_t>(std::clamp(y + ((delta + 32768) >> 16), 0, 255));
        };
        auto* pixel = rgb.data();
        for (jint y = 0; y < height; ++y) {
            env->GetByteArrayRegion(data, offset[0] + y * stride[0], row_bytes, row.data());
            if (nv21 && y % 2 == 0)
                env->GetByteArrayRegion(data, offset[1] + (y / 2) * stride[1], width, chroma.data());
            if (env->ExceptionCheck()) return false;
            for (jint x = 0; x < width; x += 2) {
                const auto* pair = row.data() + (nv21 ? x : x * 2);
                const int cb = static_cast<uint8_t>(nv21 ? chroma[x + 1] : pair[1]) - 128;
                const int cr = static_cast<uint8_t>(nv21 ? chroma[x] : pair[3]) - 128;
                // The camera JPEG path uses full-range YCbCr (BT.601 coefficients).
                for (int i : {0, nv21 ? 1 : 2}) {
                    const int luma = static_cast<uint8_t>(pair[i]);
                    *pixel++ = channel(luma, 91881 * cr);
                    *pixel++ = channel(luma, -22554 * cb - 46802 * cr);
                    *pixel++ = channel(luma, 116130 * cb);
                }
            }
        }
        const auto type = env->GetObjectClass(stream);
        const auto write = env->GetMethodID(type, "write", "([BII)V");
        env->DeleteLocalRef(type);
        if (!write) return false;
        JpegStream output{env, stream, write, scratch, std::vector<jbyte>(buffer_size)};
        // stb uses zero to request its default quality.
        if (!stbi_write_jpg_to_func(JpegStream::Write, &output, width, height, 3, rgb.data(),
                                    std::max(1, quality))) return false;
        output.Flush();
        return !output.failed;
    });
}

} // namespace
