struct MovieFrame {
    BitmapData bitmap;
    int64_t end_time;
};

struct MovieData {
    std::vector<MovieFrame> frames;
    size_t current = 0;
    bool opaque = true;

    void AddFrame(int width, int height, std::vector<jint> pixels, int delay) {
        const bool alpha = std::ranges::any_of(pixels, [](uint32_t color) { return color >> 24 != 255; });
        opaque &= !alpha;
        const int64_t start = frames.empty() ? 0 : frames.back().end_time;
        BitmapData frame;
        frame.width = width;
        frame.height = height;
        frame.has_alpha = alpha;
        frame.immutable = true;
        frame.pixels = std::move(pixels);
        frames.push_back({std::move(frame), start + delay});
    }

    size_t FrameAt(jint milliseconds) const {
        const auto time = std::max(0, milliseconds);
        if (frames.back().end_time == 0) return 0;
        const auto next = std::ranges::upper_bound(frames, time, {}, &MovieFrame::end_time);
        return next == frames.end() ? frames.size() - 1 : next - frames.begin();
    }
};

namespace {

// GIF stores multibyte fields and LZW codes in least-significant-byte order.
uint16_t GifWord(std::span<const uint8_t> bytes, size_t offset) {
    return bytes[offset] | uint16_t(bytes[offset + 1]) << 8;
}

bool DecodeGifIndices(std::span<const uint8_t> bytes, int minimum_bits, std::span<uint8_t> pixels) {
    if (minimum_bits < 2 || minimum_bits > 8) return false;
    constexpr int kCodes = 4096;
    std::array<uint16_t, kCodes> prefix;
    std::array<uint8_t, kCodes> suffix, decoded;
    const int clear = 1 << minimum_bits, end = clear + 1;
    int next = end + 1, code_bits = minimum_bits + 1, previous = -1;
    uint32_t bits = 0;
    int available = 0;
    uint8_t first = 0;
    size_t written = 0;
    for (;;) {
        while (available < code_bits) {
            if (bytes.empty()) return false;
            bits |= uint32_t(bytes.front()) << available;
            available += 8;
            bytes = bytes.subspan(1);
        }
        const int code = bits & ((1 << code_bits) - 1);
        bits >>= code_bits;
        available -= code_bits;
        if (code == end) return written == pixels.size();
        if (code == clear) {
            next = end + 1;
            code_bits = minimum_bits + 1;
            previous = -1;
            continue;
        }
        if (code > next || (code == next && previous < 0)) return false;

        size_t count = 0;
        int entry = code;
        if (entry == next) {
            // The encoder just used the entry this code will add to the dictionary.
            decoded[count++] = first;
            entry = previous;
        }
        while (entry >= clear) {
            decoded[count++] = suffix[entry];
            entry = prefix[entry];
        }
        first = entry;
        decoded[count++] = first;
        if (count > pixels.size() - written) return false;
        while (count) pixels[written++] = decoded[--count];

        if (previous >= 0 && next < kCodes) {
            prefix[next] = previous;
            suffix[next++] = first;
            if (next == (1 << code_bits) && next < kCodes) ++code_bits;
        }
        previous = code;
    }
}

class GifReader {
  public:
    explicit GifReader(std::span<const uint8_t> bytes) : bytes_(bytes) {}

    bool Read(MovieData& movie) {
        const auto screen = Take(7);
        if (screen.empty()) return false;
        const int width = GifWord(screen, 0), height = GifWord(screen, 2);
        if (!ValidSize(width, height)) return false;
        Palette global;
        if (!ReadPalette(screen[4], global)) return false;
        const auto background = screen[5] < global.size() ? global[screen[5]] : 0;
        const size_t area = size_t(width) * height;
        const size_t max_frames = std::max<size_t>(1, kMaxEncodedSize / (area * sizeof(jint) + sizeof(MovieFrame)));
        std::vector<jint> canvas;
        GraphicControl control;
        while (!bytes_.empty()) {
            const auto tag = Take(1).front();
            if (tag == 0x3b) return !movie.frames.empty();
            if (tag == 0x21) {
                if (!ReadExtension(control)) return false;
                continue;
            }
            if (tag != 0x2c || movie.frames.size() == max_frames) return false;
            const auto descriptor = Take(9);
            if (descriptor.empty()) return false;
            const int x = GifWord(descriptor, 0), y = GifWord(descriptor, 2);
            const int w = GifWord(descriptor, 4), h = GifWord(descriptor, 6);
            if (w == 0 || h == 0 || x + w > width || y + h > height) return false;
            Palette local;
            if (!ReadPalette(descriptor[8], local)) return false;
            const auto& palette = local.empty() ? global : local;
            if (palette.empty() || bytes_.empty()) return false;

            const auto minimum_bits = Take(1).front();
            std::vector<uint8_t> compressed;
            if (!ReadBlocks(&compressed)) return false;
            std::vector<uint8_t> indices(size_t(w) * h);
            if (!DecodeGifIndices(compressed, minimum_bits, indices)) return false;

            const auto clear = control.transparent < 0 ? background : 0;
            if (canvas.empty()) canvas.assign(area, clear);
            auto pixels = canvas;
            size_t at = 0;
            const auto draw_rows = [&](int first, int step) {
                for (int row = first; row < h; row += step) {
                    auto* output = pixels.data() + size_t(y + row) * width + x;
                    for (int column = 0; column < w; ++column) {
                        const int index = indices[at++];
                        if (index == control.transparent) continue;
                        if (size_t(index) >= palette.size()) return false;
                        output[column] = palette[index];
                    }
                }
                return true;
            };
            if (descriptor[8] & 0x40) {
                if (!draw_rows(0, 8) || !draw_rows(4, 8) || !draw_rows(2, 4) || !draw_rows(1, 2))
                    return false;
            } else if (!draw_rows(0, 1)) {
                return false;
            }

            switch (control.disposal) {
                case 2:
                    for (int row = 0; row < h; ++row)
                        std::fill_n(canvas.data() + size_t(y + row) * width + x, w, clear);
                    break;
                case 3:
                    break; // The working canvas still contains the pixels from before this frame.
                default:
                    canvas = pixels;
                    break;
            }
            movie.AddFrame(width, height, std::move(pixels), control.delay);
            control = {};
        }
        return false;
    }

  private:
    using Palette = std::vector<jint>;
    struct GraphicControl {
        int delay = 0, transparent = -1, disposal = 0;
    };

    std::span<const uint8_t> Take(size_t count) {
        if (count > bytes_.size()) return {};
        const auto result = bytes_.first(count);
        bytes_ = bytes_.subspan(count);
        return result;
    }

    bool ReadPalette(uint8_t flags, Palette& palette) {
        if (!(flags & 0x80)) return true;
        const size_t count = 2 << (flags & 7);
        const auto rgb = Take(count * 3);
        if (rgb.empty()) return false;
        palette.reserve(count);
        for (size_t i = 0; i < rgb.size(); i += 3)
            palette.push_back(0xff000000u | uint32_t(rgb[i]) << 16 | uint32_t(rgb[i + 1]) << 8 | rgb[i + 2]);
        return true;
    }

    bool ReadBlocks(std::vector<uint8_t>* data = nullptr) {
        while (!bytes_.empty()) {
            const auto size = Take(1).front();
            if (size == 0) return true;
            const auto block = Take(size);
            if (block.empty()) return false;
            if (data) data->insert(data->end(), block.begin(), block.end());
        }
        return false;
    }

    bool ReadExtension(GraphicControl& control) {
        if (bytes_.empty()) return false;
        const auto label = Take(1).front();
        if (label == 0xf9) {
            const auto block = Take(6);
            if (block.empty() || block[0] != 4 || block[5] != 0) return false;
            control = {10 * GifWord(block, 2), block[1] & 1 ? block[4] : -1, (block[1] >> 2) & 7};
            return true;
        }
        if (label == 0x01) control = {}; // Plain text consumes the pending graphic control block.
        return ReadBlocks();
    }

    std::span<const uint8_t> bytes_;
};

jobject DecodeMovie(JNIEnv* env, jclass type, std::span<const uint8_t> bytes) {
    MovieData movie;
    if (bytes.size() >= 6 && (std::memcmp(bytes.data(), "GIF87a", 6) == 0 ||
                             std::memcmp(bytes.data(), "GIF89a", 6) == 0)) {
        if (!GifReader(bytes.subspan(6)).Read(movie)) return nullptr;
        if (movie.frames.size() > 1 && movie.frames.back().end_time == 0) {
            // Some animations omit timing entirely, including multi-image GIF87a files.
            int64_t end = 0;
            for (auto& frame : movie.frames) frame.end_time = (end += 100);
        }
        movie.current = movie.FrameAt(0);
    } else {
        auto info = ReadImageInfo(bytes);
        if (!info || !ValidSize(info->width, info->height)) return nullptr;
        const auto rgba = ReadImagePixels(bytes, *info);
        if (!rgba) return nullptr;
        std::vector<jint> pixels(size_t(info->width) * info->height);
        for (int y = 0; y < info->height; ++y)
            for (int x = 0; x < info->width; ++x)
                pixels[size_t(y) * info->width + x] = ImagePixel(rgba.get(), info->width, x, y);
        movie.AddFrame(info->width, info->height, std::move(pixels), 0);
    }
    auto* state = GetState(env);
    const auto ctor = env->GetMethodID(type, "<init>", "(J)V");
    if (!state || !ctor) return nullptr;
    auto& peers = Peers<MovieData, &State::movies>(*state);
    const auto handle = peers.Insert(std::move(movie));
    const auto object = env->NewObject(type, ctor, handle);
    if (!object || env->ExceptionCheck()) {
        peers.Erase(handle);
        return nullptr;
    }
    peers.Retain(env, object, handle);
    return object;
}

jobject MovieFromByteArray(JNIEnv* env, jclass type, jbyteArray array, jint offset, jint length) {
    return CallSafely(env, [&]() -> jobject {
        if (!array) {
            Throw(env, "java/lang/NullPointerException", "Movie byte array is null");
            return nullptr;
        }
        if (offset < 0 || length < 0 || offset > env->GetArrayLength(array) - length) {
            Throw(env, "java/lang/ArrayIndexOutOfBoundsException", "Movie byte range is outside the array");
            return nullptr;
        }
        if (length < 6 || size_t(length) > kMaxEncodedSize) return nullptr;
        std::vector<uint8_t> bytes(length);
        env->GetByteArrayRegion(array, offset, length, reinterpret_cast<jbyte*>(bytes.data()));
        return env->ExceptionCheck() ? nullptr : DecodeMovie(env, type, bytes);
    });
}

jobject MovieFromStream(JNIEnv* env, jclass type, jobject stream) {
    return CallSafely(env, [&]() -> jobject {
        const auto scratch = env->NewByteArray(8192);
        const auto bytes = ReadImageStream(env, stream, scratch);
        return bytes ? DecodeMovie(env, type, *bytes) : nullptr;
    });
}

jobject MovieFromAsset(JNIEnv* env, jclass type, jlong handle) {
    return CallSafely(env, [&]() -> jobject {
        const auto* state = GetState(env);
        if (!state || !state->region_assets.contains(handle)) return nullptr;
        auto* asset = reinterpret_cast<android::Asset*>(static_cast<uintptr_t>(handle));
        const auto remaining = asset->getRemainingLength();
        if (remaining <= 0 || remaining > kMaxEncodedSize) return nullptr;
        const auto* bytes = static_cast<const uint8_t*>(asset->getBuffer(false));
        if (!bytes) return nullptr;
        return DecodeMovie(env, type, {bytes + (asset->getLength() - remaining), size_t(remaining)});
    });
}

MovieData* Movie(JNIEnv* env, jobject object) {
    const auto type = env->GetObjectClass(object);
    const auto field = env->GetFieldID(type, "mNativeMovie", "J");
    env->DeleteLocalRef(type);
    return field ? Peer<MovieData, &State::movies>(env, env->GetLongField(object, field)) : nullptr;
}

template <jint BitmapData::*Member>
jint MovieDimension(JNIEnv* env, jobject object) {
    const auto* movie = Movie(env, object);
    return movie ? movie->frames.front().bitmap.*Member : 0;
}

jboolean MovieOpaque(JNIEnv* env, jobject object) {
    const auto* movie = Movie(env, object);
    return movie && movie->opaque;
}

jint MovieDuration(JNIEnv* env, jobject object) {
    const auto* movie = Movie(env, object);
    return movie ? std::min<int64_t>(movie->frames.back().end_time, INT32_MAX) : 0;
}

jboolean SetMovieTime(JNIEnv* env, jobject object, jint milliseconds) {
    auto* movie = Movie(env, object);
    if (!movie) return false;
    const auto frame = movie->FrameAt(milliseconds);
    return std::exchange(movie->current, frame) != frame;
}

void DrawMovie(JNIEnv* env, jobject object, jlong canvas, jfloat x, jfloat y, jlong paint) {
    CallSafely(env, [&] {
        if (const auto* movie = Movie(env, object))
            DrawMovieFrame(env, canvas, movie->frames[movie->current].bitmap, x, y, paint);
    });
}

void ReleaseMovie(JNIEnv* env, jclass, jlong handle) {
    if (auto* state = GetState(env); state && state->movies) state->movies->Erase(handle);
}

void RegisterMovies(interp::Vm& vm) {
    constexpr auto type = "android/graphics/Movie";
    if (!vm.HasClass("Landroid/graphics/Movie;")) return;
    Register(vm, type, Method<MovieFromByteArray>(vm, "decodeByteArray", "([BII)Landroid/graphics/Movie;"),
             Method<MovieFromStream>(vm, "nativeDecodeStream", "(Ljava/io/InputStream;)Landroid/graphics/Movie;"),
             Method<MovieFromAsset>(vm, "nativeDecodeAsset", "(J)Landroid/graphics/Movie;"),
             Method<MovieDimension<&BitmapData::width>>(vm, "width", "()I"),
             Method<MovieDimension<&BitmapData::height>>(vm, "height", "()I"),
             Method<MovieOpaque>(vm, "isOpaque", "()Z"), Method<MovieDuration>(vm, "duration", "()I"),
             Method<SetMovieTime>(vm, "setTime", "(I)Z"), Method<DrawMovie>(vm, "nDraw", "(JFFJ)V"),
             Method<ReleaseMovie>(vm, "nativeDestructor", "(J)V"));
}

} // namespace
