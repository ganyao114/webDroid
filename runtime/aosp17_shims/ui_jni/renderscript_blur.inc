namespace {

void BlurAllocation(JNIEnv* env, jclass, jobject source, jobject destination, jfloat radius,
                    jint left, jint top, jint right, jint bottom) {
    CallSafely(env, [&] {
        const auto input = AccessNativeBitmap(env, source);
        const auto output = AccessNativeBitmap(env, destination);
        if (env->ExceptionCheck()) return;
        if (!input.data || !output.data || !output.writable || !(radius > 0 && radius <= 25) ||
            input.data->width != output.data->width || input.data->height != output.data->height ||
            input.data->config != output.data->config || left < 0 || top < 0 ||
            right > input.data->width || bottom > input.data->height) {
            Throw(env, "android/renderscript/RSIllegalArgumentException", "Invalid blur bitmap allocation");
            return;
        }
        if (left >= right || top >= bottom) return;

        const auto& in = *input.data;
        auto& out = *output.data;
        const int extent = std::ceil(radius);
        const float sigma = .4f * radius + .6f;
        std::array<float, 51> kernel{};
        float sum = 0;
        for (int i = -extent; i <= extent; ++i)
            sum += kernel[i + extent] = std::exp(-(i * i) / (2 * sigma * sigma));
        for (auto& weight : kernel) weight /= sum;

        const int columns = right - left;
        const int cached_rows = std::min(2 * extent + 1, in.height);
        using Pixel = std::array<float, 4>;
        std::vector<Pixel> horizontal(size_t(columns) * cached_rows);
        const auto horizontal_row = [&](int y) {
            return horizontal.data() + size_t(y % cached_rows) * columns;
        };
        const auto filter_row = [&](int y) {
            const auto* row = in.pixels.data() + size_t(y) * in.width;
            auto* target = horizontal_row(y);
            for (int x = left; x < right; ++x) {
                Pixel accum{};
                for (int k = -extent; k <= extent; ++k) {
                    const uint32_t color = row[std::clamp(x + k, 0, in.width - 1)];
                    const float alpha = color >> 24;
                    const float weight = kernel[k + extent];
                    const float coverage = weight * alpha / 255;
                    accum[0] += alpha * weight;
                    accum[1] += ((color >> 16) & 255) * coverage;
                    accum[2] += ((color >> 8) & 255) * coverage;
                    accum[3] += (color & 255) * coverage;
                }
                target[x - left] = accum;
            }
        };
        const auto byte = [](float value) -> uint32_t {
            return std::lround(std::clamp(value, 0.f, 255.f));
        };
        int next_row = std::max(0, top - extent);
        for (int y = top; y < bottom; ++y) {
            // Cache every source row needed by the vertical pass before writing
            // the output row. This also permits input and output to share storage.
            const int last_sample = std::min(y + extent, in.height - 1);
            while (next_row <= last_sample) filter_row(next_row++);
            auto* row = out.pixels.data() + size_t(y) * out.width;
            for (int x = left; x < right; ++x) {
                Pixel accum{};
                for (int k = -extent; k <= extent; ++k) {
                    const auto sample_y = std::clamp(y + k, 0, in.height - 1);
                    const auto& pixel = horizontal_row(sample_y)[x - left];
                    for (size_t channel = 0; channel < accum.size(); ++channel)
                        accum[channel] += pixel[channel] * kernel[k + extent];
                }
                const auto alpha = byte(accum[0]);
                uint32_t color = alpha << 24;
                if (alpha != 0 && out.config != 1) {
                    const float scale = 255 / accum[0];
                    color |= byte(accum[1] * scale) << 16 | byte(accum[2] * scale) << 8 | byte(accum[3] * scale);
                }
                row[x] = out.PutColor(color);
            }
        }
        out.Changed();
    });
}

} // namespace
