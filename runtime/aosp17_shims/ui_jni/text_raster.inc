#include "software_font.inc"

#ifdef __EMSCRIPTEN__
EM_JS(uintptr_t, BrowserTextMask,
      (const char* utf8, uint32_t length, float size, uint32_t weight, uint32_t face,
       jint align, int italic, int rtl, jint style, float stroke, float letter_spacing, float word_spacing,
       const float* transform, const float* clip, int32_t* bounds), {
    const mask = globalThis.waSurfaceFonts?.rasterize?.(UTF8ToString(utf8 >>> 0, length, true), {
        size, weight, face, align, italic, rtl, style, stroke, letterSpacing: letter_spacing,
        wordSpacing: word_spacing, matrix: HEAPF32.subarray(transform >>> 2, (transform >>> 2) + 6),
        clip: HEAPF32.subarray(clip >>> 2, (clip >>> 2) + 4),
    });
    if (!mask) return 0;
    if (!mask.data) return 1;
    const count = mask.data.length / 4;
    const pixels = _malloc(count) >>> 0;
    if (!pixels) return 0;
    HEAP32.set(mask.bounds, bounds >>> 2);
    for (let i = 0; i < count; ++i) HEAPU8[pixels + i] = mask.data[i * 4 + 3];
    return pixels;
});

bool RasterizeBrowserText(const CanvasTarget& canvas, const PaintData& paint, std::u16string_view text,
                          const Matrix9& matrix, bool rtl) {
    const auto& frame = canvas.data->frame;
    if (matrix[6] || matrix[7] || matrix[8] != 1 || paint.mask_filter) return false;
    const auto bytes = Utf8(text);
    const std::array clip{frame.clip.l, frame.clip.t, frame.clip.r, frame.clip.b};
    std::array<int32_t, 4> area{};
    const auto mask = BrowserTextMask(bytes.data(), bytes.size(), paint.text_size, paint.Weight(), paint.Face(),
        paint.align, paint.Italic(), rtl, paint.style, paint.stroke_width, paint.letter_spacing * paint.text_size,
        paint.word_spacing, matrix.data(), clip.data(), area.data());
    if (mask <= 1) return mask != 0;
    const std::unique_ptr<uint8_t, decltype(&std::free)> pixels(reinterpret_cast<uint8_t*>(mask), std::free);
    const RasterBounds bounds{area[0], area[1], area[2], area[3]};
    const size_t count = static_cast<size_t>(bounds.Width()) * bounds.Height();
    if (!(paint.flags & PaintData::kAntiAlias)) {
        for (size_t i = 0; i < count; ++i) pixels.get()[i] = pixels.get()[i] >= 128 ? 255 : 0;
    }
    CompositeCoverage(canvas, bounds, {pixels.get(), count}, paint, PaintSampler(canvas, paint));
    return true;
}
#endif

void RasterizeCanvasText(const CanvasTarget& canvas, const PaintData& paint, std::u16string_view text,
                         float x, float y, bool rtl = false, float angle = 0) {
    if ((!canvas.bitmap && !canvas.display) || text.empty() || !HasArea(canvas.data->frame.clip) ||
        !std::isfinite(x) || !std::isfinite(y) || !(paint.text_size > 0) || !std::isfinite(paint.text_size) ||
        !std::isfinite(paint.text_scale) || paint.text_scale == 0 || !std::isfinite(paint.text_skew) ||
        !std::isfinite(paint.letter_spacing) || !std::isfinite(paint.word_spacing)) return;

    const auto baseline = Multiply(Translation(x, y), Degrees(angle));
    const auto scale = Scaling(paint.text_scale, 1);
#ifdef __EMSCRIPTEN__
    const auto local = Multiply(baseline, Multiply(scale, Skew(paint.text_skew, 0)));
    if (RasterizeBrowserText(canvas, paint, text, Multiply(canvas.data->frame.matrix, local), rtl)) return;
#endif
    auto path = SoftwareTextPath(text, paint, rtl);
    if (path.Empty()) return;
    const float skew = paint.text_skew - (paint.Italic() ? 0.25f : 0.f);
    path.Transform(Multiply(baseline, Multiply(scale, Skew(skew, 0))));
    const bool antialias = paint.flags & PaintData::kAntiAlias;
    if (paint.Weight() >= 600 && paint.style == 0) {
        auto bold = paint;
        bold.style = 2;
        bold.stroke_width = paint.text_size * .035f;
        bold.join = 1;
        RasterizePath(canvas, path, bold, nullptr, {}, antialias);
    } else {
        RasterizePath(canvas, path, paint, nullptr, {}, antialias);
    }
}
