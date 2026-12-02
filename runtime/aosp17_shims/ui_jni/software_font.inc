#include "software_font_data.inc"

// The headless font uses the same scalable outlines on Host and wasm32.
// A browser can supply shaped glyphs and its system font fallback instead.
class SoftwareFont {
public:
    struct Glyph {
        uint32_t codepoint, outline;
        uint16_t advance;
    };

    SoftwareFont() : bytes_(kSoftwareFontSize) {
        constexpr std::string_view alphabet = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
        constexpr auto values = [](std::string_view chars) {
            std::array<uint8_t, 128> result{};
            for (size_t i = 0; i < chars.size(); ++i) result[chars[i]] = i;
            return result;
        }(alphabet);
        std::vector<uint8_t> compressed;
        compressed.reserve(std::size(kSoftwareFontData) * 72);
        uint32_t bits = 0;
        int count = 0;
        for (const auto& row : kSoftwareFontData) {
            for (const char c : row) {
                if (c == '\0' || c == '=') break;
                bits = (bits << 6) | values[static_cast<uint8_t>(c)];
                count += 6;
                if (count >= 8) {
                    count -= 8;
                    compressed.push_back(bits >> count);
                }
            }
        }
        uLongf size = bytes_.size();
        if (uncompress(bytes_.data(), &size, compressed.data(), compressed.size()) != Z_OK || size != bytes_.size())
            throw std::runtime_error("Cannot unpack software Canvas font");

        // Little-endian units and glyph count, followed by sorted index entries.
        const auto* next = bytes_.data();
        units = Read16(next);
        glyphs_.resize(Read16(next));
        for (auto& glyph : glyphs_) {
            glyph.codepoint = Read32(next);
            glyph.outline = Read32(next);
            glyph.advance = Read16(next);
        }
        outline_start_ = next - bytes_.data();
    }

    const Glyph& Find(uint32_t cp) const {
        const auto it = std::ranges::lower_bound(glyphs_, cp, {}, &Glyph::codepoint);
        return it != glyphs_.end() && it->codepoint == cp ? *it : glyphs_.front();
    }

    void AddOutline(PathGeometry& path, const Glyph& glyph, float x, float scale) const {
        const auto* next = bytes_.data() + outline_start_ + glyph.outline;
        // Each command holds zero or more signed coordinate pairs in font units.
        constexpr std::array counts{0, 1, 1, 2, 3, 0};
        while (const auto command = *next++) {
            wa_path_verb_t verb{command, {}};
            for (int point = 0; point < counts[command]; ++point) {
                verb.points[point * 2] = x + scale * std::bit_cast<int16_t>(Read16(next));
                verb.points[point * 2 + 1] = -scale * std::bit_cast<int16_t>(Read16(next));
            }
            path.verbs.push_back(verb);
        }
    }

    uint16_t units = 0;

private:
    static uint16_t Read16(const uint8_t*& next) {
        const uint16_t value = uint16_t(next[0]) | uint16_t(next[1]) << 8;
        next += 2;
        return value;
    }

    static uint32_t Read32(const uint8_t*& next) {
        const uint32_t low = Read16(next);
        return low | uint32_t(Read16(next)) << 16;
    }

    std::vector<uint8_t> bytes_;
    std::vector<Glyph> glyphs_;
    size_t outline_start_ = 0;
};

PathGeometry SoftwareTextPath(std::u16string_view text, const PaintData& paint, bool rtl) {
    static const SoftwareFont font;
    struct Placement {
        const SoftwareFont::Glyph* glyph;
        float x, advance;
    };
    std::vector<Placement> glyphs;
    glyphs.reserve(text.size());
    const float scale = paint.text_size / font.units;
    const float letter_spacing = paint.letter_spacing * paint.text_size;
    float width = 0;
    for (size_t i = 0; i < text.size(); ++i) {
        uint32_t cp = text[i];
        if (cp >= 0xd800 && cp <= 0xdbff && i + 1 < text.size() && text[i + 1] >= 0xdc00 && text[i + 1] <= 0xdfff)
            cp = 0x10000 + ((cp - 0xd800) << 10) + text[++i] - 0xdc00;
        if (cp < 32 || cp == 0x7f || cp == 0xfeff || (cp >= 0x200b && cp <= 0x200f) ||
            (cp >= 0xfe00 && cp <= 0xfe0f)) continue;
        const auto& glyph = font.Find(cp);
        const float advance = paint.Face() == WA_FONT_MONOSPACE && glyph.advance ? paint.text_size * .6f
                                                                                : scale * glyph.advance;
        glyphs.push_back({&glyph, width, advance});
        width += advance + letter_spacing + (cp == ' ' ? paint.word_spacing : 0.f);
    }

    PathGeometry path;
    if (glyphs.empty()) return path;
    width -= letter_spacing;
    const float origin = paint.align == WA_TEXT_RIGHT ? -width : paint.align == WA_TEXT_CENTER ? -width / 2 : 0;
    for (const auto& [glyph, x, advance] : glyphs) {
        const float position = rtl ? width - x - advance : x;
        font.AddOutline(path, *glyph, origin + position + (advance - scale * glyph->advance) / 2, scale);
    }
    return path;
}
