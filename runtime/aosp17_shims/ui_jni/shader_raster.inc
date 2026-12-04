using interp::software_raster::Point;

int TilePixel(double coordinate, int size, jint mode) {
    if (mode == 0) return static_cast<int>(std::clamp(coordinate, 0.0, double(size - 1)));
    if (mode == 3) return coordinate < 0 || coordinate >= size ? -1 : static_cast<int>(coordinate);
    const double period = mode == 2 ? 2.0 * size : size;
    double wrapped = std::fmod(coordinate, period);
    if (wrapped < 0) wrapped += period;
    if (mode == 2 && wrapped >= size) wrapped = period - wrapped - 1;
    return static_cast<int>(wrapped);
}

uint32_t SampleBitmap(const BitmapData& bitmap, jint tile_x, jint tile_y, bool filter,
                      float x, float y, uint32_t paint_color) {
    if (bitmap.pixels.empty() || !std::isfinite(x) || !std::isfinite(y)) return 0;
    const auto pixel = [&](int sx, int sy) -> uint32_t {
        if (sx < 0 || sy < 0) return 0;
        const auto color = static_cast<uint32_t>(bitmap.pixels[static_cast<size_t>(sy) * bitmap.width + sx]);
        if (bitmap.config == 1) return (color & 0xff000000u) | (paint_color & 0xffffffu);
        return bitmap.has_alpha ? color : color | 0xff000000u;
    };
    if (!filter) return pixel(TilePixel(std::floor(x), bitmap.width, tile_x),
                              TilePixel(std::floor(y), bitmap.height, tile_y));
    const double px = double(x) - 0.5, py = double(y) - 0.5;
    const double left = std::floor(px), top = std::floor(py);
    const double fx = px - left, fy = py - top;
    const int x0 = TilePixel(left, bitmap.width, tile_x), y0 = TilePixel(top, bitmap.height, tile_y);
    if (fx == 0 && fy == 0) {
        // At a pixel center the other samples have zero weight.
        const auto color = pixel(x0, y0);
        return color >> 24 ? color : 0;
    }
    const int x1 = TilePixel(left + 1, bitmap.width, tile_x), y1 = TilePixel(top + 1, bitmap.height, tile_y);
    const std::array colors{pixel(x0, y0), pixel(x1, y0), pixel(x0, y1), pixel(x1, y1)};
    const std::array weights{(1 - fx) * (1 - fy), fx * (1 - fy), (1 - fx) * fy, fx * fy};
    return InterpolateColors(colors, weights);
}

uint32_t SamplePaintBitmap(const BitmapData& bitmap, const PaintData& paint, float x, float y) {
    const auto color = SampleBitmap(bitmap, 0, 0, paint.flags & PaintData::kFilterBitmap, x, y, paint.color);
    const auto* table = bitmap.config == 1 ? paint.CoverageTable() : nullptr;
    if (!table) return color;
    const uint32_t alpha = (*table)[color >> 24];
    return alpha << 24 | (paint.color & 0xffffffu);
}

uint32_t SampleGradientShader(const GradientData& gradient, float sx, float sy) {
    const auto [x0, y0, x1, y1] = gradient.geometry;
    const double dx = sx - x0, dy = sy - y0;
    double t = 0;
    if (gradient.type == 1) {
        const double vx = x1 - x0, vy = y1 - y0;
        const double length = vx * vx + vy * vy;
        t = length > 0 ? (dx * vx + dy * vy) / length : 1;
    } else if (gradient.type == 2) {
        t = std::hypot(dx, dy) / x1;
    } else {
        t = std::atan2(dy, dx) / (2 * std::numbers::pi);
        if (t < 0) t += 1;
    }
    if (!std::isfinite(t) || (gradient.tile == 3 && (t < 0 || t > 1))) return 0;
    if (gradient.tile == 1) t -= std::floor(t);
    if (gradient.tile == 2) t = 1 - std::abs(t - 2 * std::floor(t / 2) - 1);
    const auto& stops = gradient.positions;
    if (t <= stops.front()) return gradient.colors.front();
    if (t >= stops.back()) return gradient.colors.back();
    const auto index = std::ranges::upper_bound(stops, t) - stops.begin();
    const double weight = (t - stops[index - 1]) / (stops[index] - stops[index - 1]);
    const std::array colors{uint32_t(gradient.colors[index - 1]), uint32_t(gradient.colors[index])};
    const std::array weights{1 - weight, weight};
    return InterpolateColors(colors, weights);
}

uint32_t SampleShader(const ShaderData& shader, float x, float y, uint32_t paint_color) {
    if (!shader.inverse) return 0;
    const auto [sx, sy] = MapPoint(*shader.inverse, x, y);
    if (const auto* image = std::get_if<BitmapShaderData>(&shader.content))
        return SampleBitmap(*image->bitmap, image->tile_x, image->tile_y, image->filter, sx, sy, paint_color);
    if (const auto* compose = std::get_if<ComposeShaderData>(&shader.content)) {
        return BlendColor(SampleShader(*compose->source, sx, sy, paint_color),
                          SampleShader(*compose->destination, sx, sy, paint_color), compose->mode);
    }
    return SampleGradientShader(std::get<GradientData>(shader.content), sx, sy);
}

bool ContainsPath(const PathClip& path, float x, float y) {
    int winding = 0;
    for (const auto& [from, to] : path.edges) {
        if (y < std::min(from.y, to.y) || y >= std::max(from.y, to.y)) continue;
        if (x < from.x + (to.x - from.x) * (y - from.y) / (to.y - from.y))
            winding += from.y < to.y ? 1 : -1;
    }
    return path.even_odd ? winding % 2 != 0 : winding != 0;
}

float ClipOpacity(const CanvasData::Frame& frame, std::span<const float> transform, float x, float y) {
    if (!interp::software_raster::InsideClips(transform, x, y)) return 0;
    float alpha = 1;
    for (const auto& clip : frame.masks) {
        const auto [sx, sy] = MapPoint(clip->inverse, x, y);
        float coverage;
        if (const auto* path = std::get_if<PathClip>(&clip->source)) {
            coverage = ContainsPath(*path, sx, sy);
        } else {
            const auto& shader = std::get<std::shared_ptr<const ShaderData>>(clip->source);
            coverage = (SampleShader(*shader, sx, sy, 0xff000000u) >> 24) / 255.f;
        }
        alpha *= clip->difference ? 1 - coverage : coverage;
        if (alpha == 0) break;
    }
    return alpha;
}

uint32_t BlendWithCoverage(uint32_t source, uint32_t destination, jint blend, double coverage) {
    const auto blended = BlendColor(source, destination, blend);
    if (coverage == 1) return blended;
    const std::array colors{destination, blended};
    const std::array weights{1 - coverage, coverage};
    return InterpolateColors(colors, weights);
}

struct RasterBounds {
    int left, top, right, bottom;
    int Width() const { return right - left; }
    int Height() const { return bottom - top; }
};

RasterBounds PathRasterBounds(const CanvasData& canvas, const PathGeometry& path, const PaintData& paint) {
    auto bounds = canvas.frame.clip;
    if (const auto* emboss = paint.Emboss()) {
        const auto margin = std::ceil(emboss->radius) + 1;
        bounds = {bounds.l - margin, bounds.t - margin, bounds.r + margin, bounds.b + margin};
    }
    if (path.fill < 2) {
        auto shape = path.Bounds();
        const float stroke = paint.style == 0 ? 0.f : paint.stroke_width * std::max(1.f, paint.miter) / 2;
        shape = MapRect(canvas.frame.matrix, {shape.l - stroke, shape.t - stroke,
                                             shape.r + stroke, shape.b + stroke});
        const float margin = 1 + paint.BlurRadius();
        bounds = Intersect(bounds, {shape.l - margin, shape.t - margin, shape.r + margin, shape.b + margin});
    }
    if (!HasArea(bounds)) return {};
    return {int(std::max(0.f, std::floor(bounds.l))), int(std::max(0.f, std::floor(bounds.t))),
            int(std::min(float(canvas.width), std::ceil(bounds.r))),
            int(std::min(float(canvas.height), std::ceil(bounds.b)))};
}

std::vector<uint8_t> BlurCoverage(std::span<const uint8_t> coverage, int width, int height, float blur) {
    const int radius = std::min<double>(std::ceil(blur), std::max(width, height));
    std::vector<uint8_t> horizontal(coverage.size()), blurred(coverage.size());
    interp::software_raster::BoxBlur(coverage, horizontal, height, width, 1, width, radius);
    interp::software_raster::BoxBlur(horizontal, blurred, width, height, width, 1, radius);
    return blurred;
}

std::vector<uint8_t> RasterizeCoverage(const PathGeometry& path, const PaintData& paint,
                                       std::span<const float> transform, RasterBounds bounds,
                                       bool antialias = false) {
    using namespace interp::software_raster;
    const int width = bounds.Width(), height = bounds.Height();
    std::vector<uint8_t> coverage(static_cast<size_t>(width) * height);
    const auto values = RasterPathValues(path);
    auto contours = Flatten(values, values.size() / 7);
    std::array<std::vector<Edge>, 2> edges;
    if (paint.style != 1) {
        for (const auto& contour : contours) AppendEdges(edges[0], contour.points, transform, false);
    }
    if (paint.style != 0)
        edges[1] = StrokeEdges(std::move(contours), transform, paint.stroke_width, paint.cap, paint.join, paint.miter);
    std::vector<std::tuple<double, int, int>> crossings;
    crossings.reserve(edges[0].size() + edges[1].size());
    const int samples = antialias ? 4 : 1;
    for (int row = 0; row < height; ++row) {
        auto* result = coverage.data() + static_cast<size_t>(row) * width;
        for (int sample = 0; sample < samples; ++sample) {
            const double scan = bounds.top + row + (sample + .5) / samples;
            crossings.clear();
            for (int channel = 0; channel < 2; ++channel) {
                for (const auto& [a, b] : edges[channel]) {
                    if (scan < std::min(a.y, b.y) || scan >= std::max(a.y, b.y)) continue;
                    const double x = a.x + (b.x - a.x) * (scan - a.y) / (b.y - a.y);
                    crossings.emplace_back(x, a.y < b.y ? 1 : -1, channel);
                }
            }
            std::ranges::sort(crossings);
            std::array<int, 2> winding{};
            int begin = 0;
            const auto fill_to = [&](int end) {
                const bool fill = path.fill & 1 ? winding[0] % 2 != 0 : winding[0] != 0;
                if ((paint.style != 1 && fill == (path.fill < 2)) || winding[1] != 0) {
                    if (!antialias) {
                        std::fill(result + begin, result + end, 255);
                    } else {
                        while (begin < end) {
                            const int column = begin / samples;
                            const int next = std::min(end, (column + 1) * samples);
                            result[column] += next - begin;
                            begin = next;
                        }
                    }
                }
                begin = end;
            };
            for (auto [x, sign, channel] : crossings) {
                const auto column = std::ceil((x - bounds.left) * samples - .5);
                fill_to(static_cast<int>(std::clamp(column, 0.0, double(width) * samples)));
                winding[channel] += sign;
            }
            fill_to(width * samples);
        }
        if (antialias) {
            const int area = samples * samples;
            for (int column = 0; column < width; ++column)
                result[column] = (result[column] * 255 + area / 2) / area;
        }
    }
    if (const auto* table = paint.CoverageTable()) {
        for (auto& alpha : coverage) alpha = (*table)[alpha];
        return coverage;
    }
    const float blur = paint.BlurRadius();
    if (blur > 0 && std::isfinite(blur)) {
        auto blurred = BlurCoverage(coverage, width, height, blur);
        const auto style = (uint64_t(paint.mask_filter) >> 32) - 1;
        for (size_t i = 0; i < coverage.size(); ++i) {
            if (style == 1) blurred[i] = std::max(blurred[i], coverage[i]);
            if ((style == 2 && coverage[i]) || (style == 3 && !coverage[i])) blurred[i] = 0;
        }
        return blurred;
    }
    return coverage;
}

uint32_t EmbossColor(const EmbossMaskData& emboss, std::span<const uint8_t> height, int width, int rows,
                     int x, int y, uint32_t color) {
    const auto sample = [&](int sx, int sy) -> int {
        return sx >= 0 && sx < width && sy >= 0 && sy < rows ? height[size_t(sy) * width + sx] : 0;
    };
    // The gradient of the blurred alpha height field supplies the surface normal.
    const float nx = sample(x - 1, y) - sample(x + 1, y);
    const float ny = sample(x, y - 1) - sample(x, y + 1);
    constexpr float nz = 128;
    const float inverse = 1.f / std::sqrt(nx * nx + ny * ny + nz * nz);
    const auto& light = emboss.light;
    const float diffuse = std::clamp((nx * light[0] + ny * light[1] + nz * light[2]) * inverse, 0.f, 1.f);
    const float illumination = emboss.ambient + (1.f - emboss.ambient) * diffuse;
    float highlight = 0;
    if (emboss.specular > 0 && diffuse > 0) {
        const float reflection = std::clamp(2 * diffuse * nz * inverse - light[2], 0.f, 1.f);
        highlight = 255 * std::pow(reflection, emboss.specular);
    }
    uint32_t shaded = color & 0xff000000u;
    for (int channel = 0; channel < 24; channel += 8) {
        const auto value = ((color >> channel) & 255) * illumination + highlight;
        shaded |= uint32_t(std::lround(std::min(255.f, value))) << channel;
    }
    return shaded;
}

template <class Sample>
void CompositeCoverage(const CanvasTarget& canvas, RasterBounds bounds, std::span<const uint8_t> coverage,
                       const PaintData& paint, Sample&& sample, std::span<const uint8_t> mask = {},
                       bool sample_alpha = false) {
    const auto& frame = canvas.data->frame;
    const auto inverse = Inverse(frame.matrix);
    const int width = bounds.Width(), height = bounds.Height();
    if (!inverse || width <= 0 || height <= 0) return;

    const auto* emboss = paint.Emboss();
    std::vector<uint8_t> sampled_height, blurred_height;
    auto height_field = coverage;
    if (emboss && sample_alpha) {
        sampled_height.resize(coverage.size());
        for (int row = 0; row < height; ++row) {
            for (int column = 0; column < width; ++column) {
                const size_t index = size_t(row) * width + column;
                if (coverage[index] == 0) continue;
                const auto local = MapPoint(*inverse, bounds.left + column + .5f, bounds.top + row + .5f);
                sampled_height[index] = (coverage[index] * (sample(local[0], local[1]) >> 24) + 127) / 255;
            }
        }
        height_field = sampled_height;
    }
    if (emboss && emboss->radius > 0) {
        blurred_height = BlurCoverage(height_field, width, height, emboss->radius);
        height_field = blurred_height;
    }

    const auto clips = RasterTransform(frame);
    std::vector<jint> pixels(coverage.size());
    bool visible = false;
    for (int row = 0; row < height; ++row) {
        const int y = bounds.top + row;
        const auto* original = canvas.bitmap ?
            canvas.bitmap->pixels.data() + static_cast<size_t>(y) * canvas.bitmap->width + bounds.left : nullptr;
        auto* output = pixels.data() + static_cast<size_t>(row) * width;
        if (original) std::copy_n(original, width, output);
        for (int column = 0; column < width; ++column) {
            const int x = bounds.left + column;
            const size_t index = static_cast<size_t>(row) * width + column;
            const auto mask_alpha = coverage[index];
            if (!mask_alpha || x + 0.5f < frame.clip.l || x + 0.5f >= frame.clip.r ||
                y + 0.5f < frame.clip.t || y + 0.5f >= frame.clip.b) continue;
            double opacity = mask_alpha / 255.0 * ClipOpacity(frame, clips, x + .5f, y + .5f);
            if (!mask.empty())
                opacity *= mask[static_cast<size_t>(y) * canvas.bitmap->width + x] / 255.0;
            if (opacity == 0) continue;
            const auto local = MapPoint(*inverse, x + .5f, y + .5f);
            auto color = sample(local[0], local[1]);
            if (emboss && color >> 24)
                color = EmbossColor(*emboss, height_field, width, height, column, row, color);
            if (original) {
                auto& pixel = output[column];
                pixel = canvas.bitmap->PutColor(BlendWithCoverage(color, pixel, paint.blend, opacity));
                visible = true;
            } else {
                const auto sampled = Opacity(color, opacity);
                // Display images use the upload format directly.
                CopyRgba(reinterpret_cast<uint8_t*>(&pixels[index]), sampled);
                visible |= (sampled >> 24) != 0;
            }
        }
    }
    if (!visible) return;
    if (canvas.bitmap) {
        // Keep the source pixels stable while sampling a bitmap into itself.
        for (int row = 0; row < height; ++row) {
            auto* output = canvas.bitmap->pixels.data() +
                static_cast<size_t>(bounds.top + row) * canvas.bitmap->width + bounds.left;
            std::copy_n(pixels.data() + static_cast<size_t>(row) * width, width, output);
        }
        canvas.bitmap->Changed();
        return;
    }
    const auto image = PublishRgbaPixels(*canvas.state, reinterpret_cast<const uint8_t*>(pixels.data()),
                                         width, height);
    if (!image) return;
    canvas.state->recording_images.push_back(image);
    auto& result = canvas.state->result;
    result = wa_canvas_save(canvas.display);
    if (result != WA_SF_OK) return;
    EmitMatrix(canvas, *inverse);
    if (result == WA_SF_OK) {
        const wa_canvas_bitmap_t draw{image, WA_MASK_RECT, {0, 0, float(width), float(height)},
            {float(bounds.left), float(bounds.top), float(bounds.right), float(bounds.bottom)}, 0, 1};
        result = wa_canvas_draw_bitmap(canvas.display, &draw);
    }
    const auto restored = wa_canvas_restore(canvas.display);
    if (result == WA_SF_OK) result = restored;
}

// A recording owns the sampled pixels, including any color filter applied at draw time.
template <class Sample>
void RasterizePaintedPath(const CanvasTarget& canvas, const PathGeometry& path,
                          const PaintData& paint, Sample&& sample, std::span<const uint8_t> mask = {},
                          bool antialias = false, bool sample_alpha = false) {
    auto bounds = PathRasterBounds(*canvas.data, path, paint);
    if (canvas.bitmap) {
        bounds.right = std::min(bounds.right, canvas.bitmap->width);
        bounds.bottom = std::min(bounds.bottom, canvas.bitmap->height);
    }
    if (bounds.Width() <= 0 || bounds.Height() <= 0 || (!canvas.bitmap && !canvas.display)) return;
    const bool draw_filter_aa = paint.flags & canvas.data->set_paint_flags & PaintData::kAntiAlias;
    const bool mask_aa = paint.mask_transform && (paint.flags & PaintData::kAntiAlias);
    const auto coverage = RasterizeCoverage(path, paint, canvas.data->frame.matrix, bounds,
                                            antialias || draw_filter_aa || mask_aa);
    CompositeCoverage(canvas, bounds, coverage, paint, std::forward<Sample>(sample), mask, sample_alpha);
}

auto PaintSampler(const CanvasTarget& canvas, const PaintData& paint, const GradientData* gradient = nullptr) {
    const float alpha = canvas.data->frame.alpha;
    const auto solid = Opacity(FilterColor(paint, paint.color), alpha);
    return [&paint, gradient, solid, alpha](float x, float y) {
        if (!paint.shader && !gradient) return solid;
        const auto color = gradient ? SampleGradientShader(*gradient, x, y)
                                    : SampleShader(*paint.shader, x, y, paint.color);
        return Opacity(FilterColor(paint, color), alpha * (paint.color >> 24) / 255.f);
    };
}

void RasterizePath(const CanvasTarget& canvas, const PathGeometry& path, const PaintData& paint,
                   const GradientData* gradient = nullptr, std::span<const uint8_t> mask = {},
                   bool antialias = false) {
    RasterizePaintedPath(canvas, path, paint, PaintSampler(canvas, paint, gradient), mask, antialias);
}

void RasterizeBitmap(const CanvasTarget& canvas, const BitmapData& bitmap, wa_rect_t src, wa_rect_t dst,
                     const PaintData& paint, jint mask, float radius) {
    const auto& frame = canvas.data->frame;
    const auto inverse = Inverse(frame.matrix);
    const auto area = Intersect(MapRect(frame.matrix, dst), frame.clip);
    if (!inverse || !HasArea(area)) return;
    auto& target = *canvas.bitmap;
    const auto clamp = [](float x, int limit) {
        return static_cast<int>(std::clamp(std::ceil(x - .5f), 0.f, float(limit)));
    };
    const int l = clamp(area.l, target.width), r = clamp(area.r, target.width);
    const int t = clamp(area.t, target.height), b = clamp(area.b, target.height);
    if (l >= r || t >= b) return;
    const auto snapshot = &bitmap == &target ? std::optional<BitmapData>(bitmap) : std::nullopt;
    const auto& source = snapshot ? *snapshot : bitmap;
    const bool has_complex_clip = !frame.raster_clips.empty() || !frame.masks.empty();
    const auto clips = has_complex_clip ? RasterTransform(frame) : std::vector<float>{};
    const float opacity = frame.alpha * (paint.color >> 24) / 255.f;
    const auto* table = bitmap.config != 1 ? paint.CoverageTable() : nullptr;
    const float mask_opacity = table ? (*table)[255] / 255.f : 1.f;
    const float half_width = (dst.r - dst.l) / 2, half_height = (dst.b - dst.t) / 2;
    const float corner = std::clamp(radius, 0.f, std::min(half_width, half_height));
    const auto inside = [&](float x, float y) {
        const float dx = std::abs(x - dst.l - half_width), dy = std::abs(y - dst.t - half_height);
        if (mask == WA_MASK_ROUNDED_RECT && corner > 0)
            return std::hypot(std::max(0.f, dx - half_width + corner),
                              std::max(0.f, dy - half_height + corner)) <= corner;
        const float u = dx / half_width, v = dy / half_height;
        if (mask == WA_MASK_CIRCLE) return u * u + v * v <= 1;
        if (mask == WA_MASK_SQUIRCLE) return u * u * u * u + v * v * v * v <= 1;
        return true;
    };
    bool changed = false;
    for (int y = t; y < b; ++y) {
        for (int x = l; x < r; ++x) {
            const float device_x = x + .5f, device_y = y + .5f;
            const auto [px, py] = MapPoint(*inverse, device_x, device_y);
            if (!(px >= dst.l && px < dst.r && py >= dst.t && py < dst.b) || !inside(px, py)) continue;
            const float sx = std::lerp(src.l, src.r, (px - dst.l) / (dst.r - dst.l));
            const float sy = std::lerp(src.t, src.b, (py - dst.t) / (dst.b - dst.t));
            if (!(sx >= 0 && sx < source.width && sy >= 0 && sy < source.height)) continue;
            // The raster bounds already account for the rectangular clip.
            const auto coverage = has_complex_clip ? ClipOpacity(frame, clips, device_x, device_y) * mask_opacity
                                                   : mask_opacity;
            if (coverage == 0) continue;
            const auto color = SamplePaintBitmap(source, paint, sx, sy);
            auto& out = target.pixels[static_cast<size_t>(y) * target.width + x];
            out = target.PutColor(BlendWithCoverage(Opacity(FilterColor(paint, color), opacity), out,
                                                    paint.blend, coverage));
            changed = true;
        }
    }
    if (changed) target.Changed();
}
