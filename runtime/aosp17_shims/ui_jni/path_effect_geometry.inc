class MeasuredContour {
  public:
    MeasuredContour(const interp::software_raster::Contour& contour, bool close)
        : closed(contour.closed || close) {
        if (contour.points.empty()) return;
        points.push_back(contour.points.front());
        for (size_t i = 1; i < contour.points.size(); ++i) {
            if (!Append(contour.points[i])) return;
        }
        if (closed) Append(points.front());
    }

    double Length() const { return distances.back(); }

    std::pair<Point, Point> Sample(double distance) const {
        distance = std::clamp(distance, 0.0, Length());
        const auto end = std::ranges::upper_bound(distances, distance) - distances.begin();
        const size_t i = std::min(size_t(end), distances.size() - 1);
        const auto tangent = (points[i] - points[i - 1]) * (1 / (distances[i] - distances[i - 1]));
        return {points[i - 1] + tangent * (distance - distances[i - 1]), tangent};
    }

    const bool closed;
    std::vector<Point> points;

  private:
    bool Append(Point point) {
        const auto delta = point - points.back();
        const double length = std::hypot(delta.x, delta.y);
        if (!std::isfinite(length)) {
            points.clear();
            distances.resize(1);
            return false;
        }
        const double distance = distances.back() + length;
        if (distance > distances.back()) {
            points.push_back(point);
            distances.push_back(distance);
        }
        return true;
    }

    std::vector<double> distances{0};
};

constexpr size_t kMaxEffectVerbs = WA_SF_LAYER_LIST_CAPACITY / sizeof(uint32_t);

std::optional<PathGeometry> DiscretePath(const PathGeometry& path, const DiscretePathData& effect, bool fill) {
    if (effect.deviation == 0) return std::nullopt;
    PathGeometry result;
    result.fill = path.fill;
    const auto values = RasterPathValues(path);
    const auto contours = interp::software_raster::Flatten(values, values.size() / 7);
    std::optional<uint32_t> seed;
    bool perturbed = false;
    for (const auto& contour : contours) {
        const MeasuredContour measured(contour, fill);
        const auto length = measured.Length();
        if (length == 0) continue;
        if (!seed) {
            const auto rounded = static_cast<uint32_t>(std::fmod(std::round(length), 4294967296.0));
            seed = rounded ^ std::rotl(rounded, 16);
        }
        const size_t remaining = kMaxEffectVerbs - result.verbs.size();
        if (length < effect.segment_length * (fill ? 3. : 2.)) {
            if (measured.points.size() + measured.closed > remaining) return std::nullopt;
            result.Move(measured.points.front().x, measured.points.front().y);
            for (const auto& point : std::span(measured.points).subspan(1)) result.Line(point.x, point.y);
        } else {
            if (remaining < 3) return std::nullopt;
            const auto segments = static_cast<size_t>(
                std::min(std::round(length / effect.segment_length), double(remaining - 1)));
            const double step = length / segments;
            for (size_t i = 0; i < segments + !measured.closed; ++i) {
                const auto [point, tangent] = measured.Sample(step * (i + (measured.closed ? .5 : 0)));
                *seed = *seed * 1664525u + 1013904223u;
                const double jitter = (double(*seed >> 16) / 32768. - 1) * effect.deviation;
                const auto displaced = point + Point{-tangent.y, tangent.x} * jitter;
                if (i == 0) result.Move(displaced.x, displaced.y);
                else result.Line(displaced.x, displaced.y);
            }
            perturbed = true;
        }
        if (measured.closed) result.Close();
    }
    if (!perturbed) return std::nullopt;
    return result;
}

void MorphStamp(PathGeometry& output, const PathGeometry& shape, const MeasuredContour& contour, double distance) {
    const auto map = [&](Point local) {
        const auto [p, t] = contour.Sample(distance + local.x);
        return p + Point{-t.y, t.x} * local.y;
    };
    Point current{}, start{};
    const auto line_to = [&](Point end) {
        const auto middle = map((current + end) * .5);
        const auto p = map(end);
        output.Quad(middle.x, middle.y, p.x, p.y);
    };
    for (const auto& verb : shape.verbs) {
        const auto& p = verb.points;
        const Point first{p[0], p[1]}, second{p[2], p[3]}, third{p[4], p[5]};
        switch (verb.command) {
        case WA_PATH_MOVE: {
            const auto a = map(first);
            output.Move(a.x, a.y);
            current = start = first;
            break;
        }
        case WA_PATH_LINE:
            line_to(first);
            current = first;
            break;
        case WA_PATH_QUAD:
        case kPathConic: {
            const auto a = map(first), b = map(second);
            output.Conic(a.x, a.y, b.x, b.y, verb.command == kPathConic ? p[4] : 1.f);
            current = second;
            break;
        }
        case WA_PATH_CUBIC: {
            const auto a = map(first), b = map(second), c = map(third);
            output.Cubic(a.x, a.y, b.x, b.y, c.x, c.y);
            current = third;
            break;
        }
        case WA_PATH_CLOSE:
            if (current != start) line_to(start);
            output.Close();
            current = start;
            break;
        }
    }
}

PathGeometry StampedPath(const PathGeometry& path, const PathDashData& effect) {
    PathGeometry result;
    result.fill = effect.shape->fill & 1;
    const auto values = RasterPathValues(path);
    const auto contours = interp::software_raster::Flatten(values, values.size() / 7);
    const auto extra_closing_edges = effect.style == PathDashStyle::Morph
        ? std::ranges::count(effect.shape->verbs, WA_PATH_CLOSE, &wa_path_verb_t::command) : 0;
    const auto stamp_size = effect.shape->verbs.size() + extra_closing_edges;
    PathGeometry stamp;
    for (const auto& contour : contours) {
        const MeasuredContour measured(contour, false);
        for (double distance = effect.offset; distance < measured.Length(); distance += effect.advance) {
            if (stamp_size > kMaxEffectVerbs - result.verbs.size() || distance + effect.advance <= distance)
                return result;
            if (effect.style == PathDashStyle::Morph) {
                MorphStamp(result, *effect.shape, measured, distance);
            } else {
                const auto [point, tangent] = measured.Sample(distance);
                stamp = *effect.shape;
                auto transform = Translation(point.x, point.y);
                if (effect.style == PathDashStyle::Rotate)
                    transform = Multiply(transform, Rotation(tangent.y, tangent.x));
                stamp.Transform(transform);
                result.verbs.insert(result.verbs.end(), stamp.verbs.begin(), stamp.verbs.end());
            }
        }
    }
    return result;
}
