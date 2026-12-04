#include "art_interp.h"
#include "jni_bridge.h"
#include "ui_bridge.h"
#include "../../runtime/android_system/guest_audio.h"
#include "../../runtime/hal_surfaceflinger/font_advances.h"
#include <wasmandroid/hal_gfx.h>

#include <dex/class_accessor-inl.h>
#include <dex/dex_file_loader.h>
#include <ziparchive/zip_archive.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstring>
#include <fstream>
#include <iostream>
#include <iterator>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <unordered_set>
#include <vector>

namespace {

using wa::interp::Value;
using wa::interp::Vm;
using wa::ui_jni::IntentRequest;
using wa::ui_jni::PackageActivity;

constexpr char kActivity[] = "Lorg/wasmandroid/uismoke/SmokeActivity;";
// The fixture's footer must fit below the card after the window applies its system insets.
constexpr uint32_t kLayer = 42, kWidth = 400, kHeight = 432, kDpi = 240;
constexpr std::string_view kUnavailableGraphicsNatives[] = {
#include "unavailable_graphics_natives.inc"
};
static_assert(std::ranges::is_sorted(kUnavailableGraphicsNatives));

void Require(bool condition, std::string_view message) {
    if (!condition)
        throw std::runtime_error(std::string(message));
}

void AuditFrameworkNatives(Vm& vm, std::string_view upstream, std::string_view fallback) {
    auto& linker = wa::interp::JniBridge::From(vm.JniEnv()).Vm().linker;
    const auto archive = [](std::string_view name) { return name.substr(0, name.rfind('!')); };
    std::unordered_set<std::string_view> classes;
    std::vector<uint32_t> method_ids;
    size_t declarations = 0;
    size_t unavailable = 0;
    std::string missing;
    for (const auto& dex : linker.LoadedDexFiles()) {
        const std::string_view location = dex->GetLocation();
        const auto owner = archive(location);
        if (owner != upstream && owner != fallback) continue;
        if (owner == upstream) {
            const auto name = art::DexFileLoader::GetMultiDexZipEntryName(method_ids.size());
            Require(location.substr(owner.size()) == "!" + name, "Framework DEX shard order");
            const uint32_t methods = dex->NumMethodIds();
            Require(methods > 0 && methods <= (1u << 16), "DEX method ID limit in " + name);
            Require(dex->NumTypeIds() > 0 && dex->NumTypeIds() <= 0xffffu, "DEX type ID limit in " + name);
            method_ids.push_back(methods);
        }
        for (uint32_t i = 0; i < dex->NumClassDefs(); ++i) {
            const auto& definition = dex->GetClassDef(i);
            const auto name = dex->GetTypeDescriptorView(definition.class_idx_);
            Require(classes.insert(name).second, "Duplicate framework DEX class " + std::string(name));
            if (owner != upstream) continue;
            const bool art_boot = name == "Ljava/io/FileInputStream;" || name == "Ljava/io/FileOutputStream;" ||
                name == "Ljava/io/RandomAccessFile;" || name == "Ljava/util/regex/Pattern;" ||
                name == "Ljava/lang/ref/ReferenceQueue;" ||
                name == "Landroid/os/Debug;" || name == "Landroid/system/Os;" ||
                name == "Ljava/lang/reflect/Field;" || name == "Ljava/lang/reflect/Executable;" ||
                name == "Ldalvik/system/VMRuntime;" || name == "Ljava/security/MessageDigest$EmbeddedDigest;" ||
                name == "Lsun/misc/Unsafe;" || name == "Ljava/lang/ThreadGroup;" ||
                name == "Ljava/util/zip/CRC32;" || name == "Ljava/util/zip/Deflater;" ||
                name == "Landroid/net/LocalSocketImpl;";
            const bool ui_bridge = name == "Landroid/content/pm/PackageManager;" ||
                name == "Landroid/content/res/AssetManager;" ||
                name == "Landroid/media/AudioTrack;" || name == "Landroid/app/Activity;" ||
                name == "Ldalvik/system/DexFile;" || name == "Ljava/text/Bidi;" ||
                name == "Landroid/icu/util/ULocale;";
            const bool local_apis = name.starts_with("Landroid/media/AudioRecord") ||
                name.starts_with("Landroid/media/ImageReader") ||
                name.starts_with("Landroid/media/MediaExtractor") ||
                name.starts_with("Landroid/media/MediaMetadataRetriever") ||
                name.starts_with("Landroid/media/MediaPlayer") ||
                name.starts_with("Landroid/media/SoundPool") ||
                name.starts_with("Landroid/media/MediaActionSound") ||
                name.starts_with("Landroid/media/MediaRecorder") ||
                name.starts_with("Landroid/media/audiofx/") ||
                name.starts_with("Landroid/media/ExifInterface") ||
                name.starts_with("Landroid/view/SurfaceControl") ||
                name.starts_with("Landroid/widget/Magnifier") ||
                name == "Landroid/media/ThumbnailUtils;" || name == "Landroid/view/FrameMetrics;" ||
                name == "Ljava/util/zip/Adler32;" || name == "Ljava/text/DecimalFormat;" ||
                name.starts_with("Landroid/renderscript/");
            const bool sdk_contracts = name.starts_with("Landroid/view/textservice/") ||
                name.starts_with("Landroid/media/browse/MediaBrowser") ||
                name.starts_with("Landroid/hardware/fingerprint/FingerprintManager") ||
                name.starts_with("Landroid/hardware/input/InputManager") ||
                name.starts_with("Landroid/webkit/WebViewFactory") ||
                name == "Landroid/hardware/SyncFence;" || name == "Landroid/opengl/EGLExt;" ||
                name == "Landroid/media/AudioManager;" || name == "Landroid/media/MediaDescrambler;" ||
                name.starts_with("Landroid/hardware/camera2/") || name.starts_with("Landroid/hardware/usb/") ||
                name.starts_with("Landroid/telephony/") || name.starts_with("Landroid/bluetooth/") ||
                name.starts_with("Landroid/nfc/") || name.starts_with("Landroid/net/wifi/ScanResult") ||
                name == "Landroid/location/Address;" || name == "Landroid/location/Geocoder;" ||
                name == "Landroid/app/RemoteAction;" || name == "Landroid/app/TaskStackBuilder;" ||
                name.starts_with("Landroid/app/PictureInPictureUiState") ||
                name == "Landroid/os/ServiceManager;";
            const bool apache = name.starts_with("Lorg/apache/");
            if (!art_boot && !ui_bridge && !local_apis && !sdk_contracts && !apache && !name.starts_with("Landroid/graphics/") &&
                !name.starts_with("Lcom/android/internal/util/") &&
                name != "Landroid/text/AndroidCharacter;" && name != "Landroid/text/Hyphenator;" &&
                name != "Landroid/view/MotionEvent;" && name != "Landroid/view/KeyEvent;")
                continue;
            const auto* type = art_boot ? &linker.Resolve(name) : linker.FindLinkedClass(name);
            for (const auto& method : art::ClassAccessor(*dex, definition).GetMethods()) {
                if (!(method.GetAccessFlags() & art::kAccNative)) continue;
                ++declarations;
                const auto& id = dex->GetMethodId(method.GetIndex());
                const auto method_name = dex->GetMethodNameView(id);
                const auto signature = dex->GetMethodSignature(id).ToString();
                if (type) {
                    const auto found = type->methods.find(wa::interp::MemberKey(method_name, signature));
                    if (found != type->methods.end() && (found->second.native || found->second.builtin))
                        continue;
                }
                const auto declaration = std::string(name) + "->" + std::string(method_name) + signature;
                if (std::ranges::binary_search(kUnavailableGraphicsNatives, std::string_view(declaration))) {
                    ++unavailable;
                    continue;
                }
                missing += declaration + '\n';
            }
        }
    }
    Require(method_ids.size() >= 3, "The framework spans multiple DEX shards before adding the test probe");
    Require(declarations != 0, "The upstream DEX declares native methods");
    Require(unavailable == std::size(kUnavailableGraphicsNatives), "Every unavailable native is declared and unbound");
    Require(missing.empty(), "Unregistered upstream JNI declarations\n" + missing);
    std::cout << "Audited " << declarations << " upstream framework JNI declarations, "
              << unavailable << " documented unavailable natives, 0 unexpected unbound methods, "
              << "0 duplicate DEX classes. Framework DEX method IDs by shard";
    for (const auto methods : method_ids) std::cout << ' ' << methods;
    std::cout << '\n';
}

void VerifyCrossShardLinkage(Vm& vm, std::string_view upstream) {
    constexpr auto probe = "Lorg/wasmandroid/frameworktest/FrameworkShardProbe;";
    const auto probe_location = vm.DexLocation(probe);
    const auto base_location = vm.DexLocation("Landroid/graphics/Point;");
    Require(probe_location.starts_with(upstream) && base_location.starts_with(upstream) &&
            probe_location != base_location, "The probe and its superclass come from different framework shards");
    Require(vm.CallStatic(probe, "run", "()I").i() == 69,
            "A class in a secondary framework shard can call methods on its superclass");
}

void VerifyMediaStoreImages(Vm& vm, std::string_view upstream) {
    constexpr auto images = "Landroid/provider/MediaStore$Images$Media;";
    constexpr auto uri_type = "Landroid/net/Uri;";
    constexpr auto string_type = "Ljava/lang/String;";
    Require(vm.DexLocation(images).starts_with(upstream), "MediaStore images are in the upstream framework archive");
    wa::interp::ScopedHandleScope roots(vm);
    const auto uri_string = [&](Value value) {
        auto* uri = roots.Hold(value.ref());
        return vm.StringUtf8(vm.CallVirtual(uri, "toString", "()Ljava/lang/String;").ref());
    };
    Require(uri_string(vm.ReadStaticField(images, "EXTERNAL_CONTENT_URI", uri_type)) ==
                "content://media/external/images/media" &&
            uri_string(vm.ReadStaticField(images, "INTERNAL_CONTENT_URI", uri_type)) ==
                "content://media/internal/images/media", "MediaStore's image collection URIs");
    auto* volume = roots.Hold(vm.NewString("external_primary"));
    Require(uri_string(vm.CallStatic(images, "getContentUri", "(Ljava/lang/String;J)Landroid/net/Uri;",
                std::array{Value::Ref(volume), Value::Long(42)})) ==
                "content://media/external_primary/images/media/42", "MediaStore's image row URI");
    const auto column = [&](std::string_view name) {
        return vm.StringUtf8(vm.ReadStaticField(images, name, string_type).ref());
    };
    Require(column("_ID") == "_id" && column("DISPLAY_NAME") == "_display_name" &&
            column("BUCKET_DISPLAY_NAME") == "bucket_display_name", "MediaStore's inherited image columns");
    std::cout << "Verified upstream MediaStore image URIs and columns\n";
}

void VerifyLegacyHttp(Vm& vm, std::string_view upstream) {
    constexpr auto client_type = "Lorg/apache/http/impl/client/DefaultHttpClient;";
    Require(vm.DexLocation(client_type).starts_with(upstream), "Apache HTTP Legacy is in the primary framework archive");
    wa::interp::ScopedHandleScope roots(vm);
    const auto to_ascii = [&](std::string_view name) {
        auto* domain = roots.Hold(vm.NewString(name));
        return vm.CallStatic("Ljava/net/IDN;", "toASCII", "(Ljava/lang/String;I)Ljava/lang/String;",
                             std::array{Value::Ref(domain), Value::Int(2)}).ref();
    };
    Require(vm.StringUtf8(to_ascii("cdn-1.Example.com.")) == "cdn-1.Example.com.",
            "IDN preserves a valid ASCII hostname and trailing dot");
    try {
        to_ascii("invalid_label.example");
        throw std::logic_error("IDN accepted an invalid STD3 label");
    } catch (const wa::interp::ManagedException&) {
        Require(vm.ExceptionSummary().starts_with("Ljava/lang/IllegalArgumentException;"), vm.ExceptionSummary());
        vm.ClearException();
    }
    auto* client = roots.Hold(vm.NewObject(client_type));
    const auto url = roots.Hold(Value::Ref(vm.NewString("https://example.invalid/hello%20%E4%BD%A0")));
    auto* post = roots.Hold(vm.NewObject("Lorg/apache/http/client/methods/HttpPost;",
        "(Ljava/lang/String;)V", std::array{url}));
    auto* uri = roots.Hold(vm.CallVirtual(post, "getURI", "()Ljava/net/URI;").ref());
    Require(vm.StringUtf8(vm.CallVirtual(uri, "getPath", "()Ljava/lang/String;").ref()) == "/hello 你",
            "Apache HttpPost decodes percent-encoded UTF-8 using libcore URI");
    try {
        vm.CallVirtual(client, "execute",
            "(Lorg/apache/http/client/methods/HttpUriRequest;)Lorg/apache/http/HttpResponse;",
            std::array{Value::Ref(post)});
    } catch (const wa::interp::ManagedException&) {
        const auto failure = vm.ExceptionSummary();
        vm.ClearException();
        Require(failure == "Ljava/net/UnknownHostException;: example.invalid", failure);
        return;
    }
    throw std::runtime_error("Apache HTTP must report unavailable guest DNS through IOException");
}

std::vector<uint8_t> ExtractDex(const char* apk) {
    ZipArchiveHandle archive = nullptr;
    Require(OpenArchive(apk, &archive) == 0, "Open smoke APK");
    std::unique_ptr<ZipArchive, decltype(&CloseArchive)> owner(archive, CloseArchive);
    ZipEntry64 entry{};
    Require(FindEntry(archive, "classes.dex", &entry) == 0, "APK contains compiled app DEX");
    std::vector<uint8_t> dex(entry.uncompressed_length);
    Require(ExtractToMemory(archive, &entry, dex.data(), dex.size()) == 0,
            "Extract APK classes.dex");
    return dex;
}

class Packet {
  public:
    explicit Packet(wa_sf_t* sf) : sf_(sf), frame_(wa_sf_frame_acquire(sf)) {
        Require(frame_ != nullptr, "SurfaceFlinger published a frame");
    }
    ~Packet() { Release(); }
    Packet(const Packet&) = delete;
    Packet& operator=(const Packet&) = delete;
    const wa_sf_frame_packet_t& operator*() const { return *frame_; }
    const wa_sf_frame_packet_t* operator->() const { return frame_; }
    void Release() {
        if (frame_) {
            wa_sf_frame_release(sf_, frame_);
            frame_ = nullptr;
        }
    }

  private:
    wa_sf_t* sf_;
    const wa_sf_frame_packet_t* frame_;
};

struct DisplayList {
    struct BitmapSample {
        uint32_t width, height;
        std::array<uint8_t, 4> rgba;
    };

    std::array<uint32_t, WA_CANVAS_DRAW_TEXT + 1> counts{};
    std::array<uint32_t, WA_PATH_CLOSE + 1> verbs{};
    uint32_t bytes = 0;
    uint32_t commands = 0;
    uint32_t sequence = 0;
    uint32_t layers = 0;
    float min_translation_x = 0;
    bool rounded_card = false;
    bool window_background = false;
    bool adaptive_mask = false;
    bool stroke_path = false;
    bool even_odd = false;
    bool authored_bitmap = false;
    bool resource_bitmap = false;
    unsigned shader_bitmaps = 0;
    std::vector<std::string> text;
    std::vector<BitmapSample> bitmaps;

    bool HasText(std::string_view value) const {
        return std::ranges::find(text, value) != text.end();
    }
};

template <class Record> Record Read(const uint8_t* data) {
    Record result;
    std::memcpy(&result, data, sizeof(result));
    return result;
}

DisplayList Inspect(wa_sf_t* sf, const Packet& packet, uint32_t layer_id = kLayer) {
    Require(packet->magic == WA_SF_FRAME_MAGIC && packet->abi_version == WA_SF_ABI_VERSION,
            "Frame ABI is valid");
    Require(packet->viewport_w == kWidth && packet->viewport_h == kHeight, "Frame viewport");
    Require(packet->layers_offset >= sizeof(*packet) && packet->layer_count <= WA_SF_MAX_LAYERS &&
                packet->payload_offset >=
                    packet->layers_offset + packet->layer_count * sizeof(wa_sf_frame_layer_t) &&
                packet->byte_size == packet->payload_offset + packet->payload_size,
            "Frame header and payload bounds");
    const auto* layers = wa_sf_frame_layers(&*packet);
    const wa_sf_frame_layer_t* layer = nullptr;
    for (uint32_t i = 0; i < packet->layer_count; ++i) {
        if (layers[i].desc.layer_id == layer_id)
            layer = &layers[i];
    }
    Require(layer && layer->desc.width == kWidth && layer->desc.height == kHeight &&
                layer->desc.surface_kind == WA_SF_SURFACE_DISPLAY_LIST,
            "Java window uses the bound display-list layer");
    Require(layer->list_size > 0 && layer->list_offset >= packet->payload_offset &&
                layer->list_offset <= packet->byte_size &&
                layer->list_size <= packet->byte_size - layer->list_offset &&
                layer->list_generation > 0,
            "Display-list packet bounds");

    DisplayList stats;
    stats.bytes = layer->list_size;
    stats.sequence = packet->sequence;
    stats.layers = packet->layer_count;
    const uint8_t* bytes = wa_sf_frame_list(&*packet, layer);
    uint32_t save_depth = 0;
    for (size_t at = 0; at < layer->list_size;) {
        Require(layer->list_size - at >= sizeof(wa_canvas_record_t), "Complete record header");
        auto record = Read<wa_canvas_record_t>(bytes + at);
        Require(record.opcode > 0 && record.opcode < stats.counts.size() &&
                    record.byte_size >= sizeof(record) && record.byte_size % 4 == 0 &&
                    record.byte_size <= layer->list_size - at,
                "Record has a known opcode and fits the packet");
        stats.counts[record.opcode]++;
        stats.commands++;
        const uint8_t* body = bytes + at + sizeof(record);
        const size_t body_size = record.byte_size - sizeof(record);

        switch (record.opcode) {
        case WA_CANVAS_SAVE:
            ++save_depth;
            break;
        case WA_CANVAS_RESTORE:
            Require(save_depth != 0, "Canvas restore is balanced");
            --save_depth;
            break;
        case WA_CANVAS_TRANSLATE: {
            Require(body_size == sizeof(wa_canvas_xy_t), "Translate payload");
            auto translate = Read<wa_canvas_xy_t>(body);
            stats.min_translation_x = std::min(stats.min_translation_x, translate.x);
            break;
        }
        case WA_CANVAS_DRAW_RECT: {
            Require(body_size == sizeof(wa_canvas_rect_draw_t), "Rectangle payload");
            auto draw = Read<wa_canvas_rect_draw_t>(body);
            stats.window_background |= draw.paint.argb == 0xff10223c &&
                    draw.paint.style == WA_PAINT_FILL && draw.rect.l == 0 && draw.rect.t == 0 &&
                    draw.rect.r == kWidth && draw.rect.b == kHeight;
            break;
        }
        case WA_CANVAS_DRAW_ROUND_RECT: {
            Require(body_size == sizeof(wa_canvas_round_draw_t), "Rounded shape payload");
            auto shape = Read<wa_canvas_round_draw_t>(body);
            stats.rounded_card |= shape.paint.argb == 0xff29466b && shape.shape.rx == 21 &&
                                  shape.shape.rect.r > shape.shape.rect.l &&
                                  shape.shape.rect.b > shape.shape.rect.t;
            break;
        }
        case WA_CANVAS_CLIP_ROUND_RECT: {
            Require(body_size == sizeof(wa_round_rect_t), "Rounded clip payload");
            break;
        }
        case WA_CANVAS_DRAW_PATH: {
            Require(body_size >= sizeof(wa_canvas_path_t), "Path header payload");
            auto path = Read<wa_canvas_path_t>(body);
            stats.stroke_path |= path.paint.style == WA_PAINT_STROKE && path.paint.stroke_width > 0;
            stats.even_odd |= path.fill_rule == WA_PATH_EVEN_ODD;
            size_t position = sizeof(path);
            constexpr std::array<size_t, 6> coords{0, 2, 2, 4, 6, 0};
            for (uint32_t i = 0; i < path.verb_count; ++i) {
                Require(body_size - position >= sizeof(uint32_t), "Path verb fits");
                uint32_t verb = Read<uint32_t>(body + position);
                position += sizeof(verb);
                Require(verb > 0 && verb < coords.size() && (i != 0 || verb == WA_PATH_MOVE),
                        "Path verb type");
                Require(coords[verb] * sizeof(float) <= body_size - position,
                        "Path coordinates fit");
                stats.verbs[verb]++;
                for (size_t point = 0; point < coords[verb]; ++point) {
                    Require(std::isfinite(Read<float>(body + position)), "Finite path coordinates");
                    position += sizeof(float);
                }
            }
            Require(position == body_size, "Complete serialized path");
            break;
        }
        case WA_CANVAS_DRAW_BITMAP: {
            Require(body_size == sizeof(wa_canvas_bitmap_t), "Bitmap payload");
            auto draw = Read<wa_canvas_bitmap_t>(body);
            auto* store = wa_sf_bitmaps(sf);
            auto* view = wa_bitmap_acquire(store, draw.bitmap_id);
            Require(view != nullptr, "Published bitmap is available to frame consumers");
            const uint8_t* pixels = wa_bitmap_pixels(view);
            const auto center = view->height / 2 * view->stride + view->width / 2 * 4;
            stats.bitmaps.push_back({view->width, view->height, Read<std::array<uint8_t, 4>>(pixels + center)});
            if (view->width == 2 && view->height == 2) {
                constexpr std::array<uint8_t, 8> expected{0x26, 0x71, 0xc4, 0xff,
                                                          0xe9, 0x49, 0x50, 0xff};
                stats.authored_bitmap = std::ranges::equal(expected, std::span(pixels, 8));
            } else if (view->width == 3 && view->height == 2) {
                constexpr std::array<uint8_t, 4> left{0x66, 0xcc, 0x33, 0xff};
                constexpr std::array<uint8_t, 4> right{0x33, 0x66, 0x99, 0x80};
                stats.resource_bitmap = true;
                for (uint32_t y = 0; y < view->height; ++y) {
                    const auto* row = pixels + y * view->stride;
                    stats.resource_bitmap &= std::ranges::equal(left, std::span(row, 4)) &&
                            std::ranges::equal(right, std::span(row + 8, 4));
                }
            } else if (view->width == view->height && view->width > 2) {
                stats.adaptive_mask |= pixels[3] < 255 && pixels[center + 3] == 255;
            }
            if (view->width >= 16 && view->width <= 26 && view->height >= 16 && view->height <= 26) {
                bool blue = false, orange = false, transparent = false;
                for (uint32_t y = 0; y < view->height; ++y) {
                    for (uint32_t x = 0; x < view->width; ++x) {
                        const auto* p = pixels + y * view->stride + x * 4;
                        blue |= p[0] == 0x21 && p[1] == 0x63 && p[2] == 0xce && p[3] == 128;
                        orange |= p[0] == 0xdf && p[1] == 0x97 && p[2] == 0x31 && p[3] == 128;
                        transparent |= p[3] == 0;
                    }
                }
                stats.shader_bitmaps += blue && orange && transparent;
            }
            wa_bitmap_release(store, view);
            break;
        }
        case WA_CANVAS_DRAW_TEXT: {
            Require(body_size >= sizeof(wa_canvas_text_t), "Text payload");
            auto text = Read<wa_canvas_text_t>(body);
            Require(text.utf8_offset == sizeof(record) + sizeof(text) &&
                        text.utf8_len <= record.byte_size - text.utf8_offset &&
                        text.font_size > 0 && std::isfinite(text.y) && text.y > 0,
                    "Text bytes and measured baseline fit the record");
            stats.text.emplace_back(reinterpret_cast<const char*>(bytes + at + text.utf8_offset),
                                    text.utf8_len);
            break;
        }
        }
        at += record.byte_size;
    }
    Require(save_depth == 0, "Canvas stack is balanced at commit");
    return stats;
}

int ReadInt(Vm& vm, const char* method) {
    return vm.CallStatic(kActivity, method, "()I").i();
}
bool ReadBool(Vm& vm, const char* method) {
    return vm.CallStatic(kActivity, method, "()Z").i();
}

std::string ReadString(Vm& vm, const char* method) {
    return vm.StringUtf8(vm.CallStatic(kActivity, method, "()Ljava/lang/String;").ref());
}

void Push(wa_sf_t* sf, const wa_input_event_t& event) {
    Require(wa_input_push(wa_sf_input(sf), &event) == WA_SF_OK,
            "Input queued in the compositor ring");
}

void Motion(wa_sf_t* sf, uint32_t action, double time, float x, float y,
            uint32_t pointer_id = 3, float dx = 0, float dy = 0) {
    wa_input_event_t event{};
    event.kind = WA_INPUT_MOTION;
    event.action = action;
    event.pointer_id = pointer_id;
    event.event_time_ms = time;
    event.x = x;
    event.y = y;
    event.dx = dx;
    event.dy = dy;
    Push(sf, event);
}

void Key(wa_sf_t* sf, uint32_t action, double time, uint32_t code) {
    wa_input_event_t event{};
    event.kind = WA_INPUT_KEY;
    event.action = action;
    event.keycode = code;
    event.event_time_ms = time;
    Push(sf, event);
}

void Ime(wa_sf_t* sf, uint32_t action, uint32_t flags, double time, std::string_view text) {
    wa_input_event_t event{};
    event.kind = WA_INPUT_IME;
    event.action = action;
    event.flags = flags;
    event.event_time_ms = time;
    Require(text.size() <= sizeof(event.text), "IME text fits a ring record");
    event.text_len = text.size();
    std::memcpy(event.text, text.data(), text.size());
    Push(sf, event);
}

void PrintList(std::string_view label, const DisplayList& frame) {
    std::cout << label << " seq=" << frame.sequence << " layers=" << frame.layers
              << " bytes=" << frame.bytes << " commands=" << frame.commands
              << " round_rect=" << frame.counts[WA_CANVAS_DRAW_ROUND_RECT]
              << " path=" << frame.counts[WA_CANVAS_DRAW_PATH]
              << " text=" << frame.counts[WA_CANVAS_DRAW_TEXT]
              << " bitmap=" << frame.counts[WA_CANVAS_DRAW_BITMAP]
              << " round_clip=" << frame.counts[WA_CANVAS_CLIP_ROUND_RECT] << '\n';
}

void VerifyVmRuntime(Vm& vm) {
    constexpr auto owner = "Ldalvik/system/VMRuntime;";
    constexpr auto runtime_type = "()Ldalvik/system/VMRuntime;";
    wa::interp::ScopedHandleScope scope(vm);
    auto* runtime = scope.Hold(vm.CallStatic(owner, "getRuntime", runtime_type).ref());
    Require(runtime && runtime == vm.CallStatic(owner, "getRuntime", runtime_type).ref(), "VMRuntime singleton");
    Require(vm.CallVirtual(runtime, "is64Bit", "()Z").i() &&
            vm.StringUtf8(vm.CallVirtual(runtime, "vmInstructionSet", "()Ljava/lang/String;").ref()) == "arm64",
            "VMRuntime reports the Android guest architecture");
    const auto previous = vm.CallVirtual(runtime, "getTargetSdkVersion", "()I");
    vm.SetAndroidTargetSdkVersion(34);
    Require(vm.CallVirtual(runtime, "getTargetSdkVersion", "()I").i() == 34, "VMRuntime sees the manifest target SDK");
    vm.CallVirtual(runtime, "setTargetSdkVersion", "(I)V", std::array{Value::Int(31)});
    Require(vm.CallVirtual(runtime, "getTargetSdkVersion", "()I").i() == 31, "VMRuntime updates the target SDK");
    vm.CallVirtual(runtime, "setTargetSdkVersion", "(I)V", std::array{previous});

    const auto component = vm.ReadStaticField("Ljava/lang/Integer;", "TYPE", "Ljava/lang/Class;");
    const auto array = scope.Hold(vm.CallVirtual(runtime, "newNonMovableArray", "(Ljava/lang/Class;I)Ljava/lang/Object;",
        std::array{component, Value::Int(2)}));
    const auto address_of = [&] {
        return vm.CallVirtual(runtime, "addressOf", "(Ljava/lang/Object;)J", std::array{array}).j();
    };
    const auto address = address_of();
    Require(address != 0, "Non-movable primitive array has an address");
    auto* env = vm.JniEnv();
    auto& jni = wa::interp::JniBridge::From(env);
    auto ref = static_cast<jintArray>(jni.Local(array.ref()));
    jint written = 0x12345678, read = 0;
    env->SetIntArrayRegion(ref, 1, 1, &written);
    auto* data = reinterpret_cast<jint*>(static_cast<uintptr_t>(address));
    Require(data[1] == written && address_of() == address, "JNI writes use stable non-movable array storage");
    data[0] = 37;
    env->GetIntArrayRegion(ref, 0, 1, &read);
    Require(read == 37, "JNI reads reflect writes to the backing storage");
    jni.DeleteLocal(ref);
    auto* prefixes = scope.Hold(jni.Vm().NewArray(jni.Vm().linker.Resolve("[Ljava/lang/String;"), 0));
    vm.CallVirtual(runtime, "setHiddenApiExemptions", "([Ljava/lang/String;)V", std::array{Value::Ref(prefixes)});
}

#ifdef __EMSCRIPTEN__
void VerifyManagedInitialization(const char* upstream, const char* framework, const char* apk) {
    constexpr auto probe = "Lorg/wasmandroid/uismoke/ManagedInitializationProbe;";
    Vm vm({.gc_interval = 137, .browser_worker_scheduling = true});
    vm.LoadDexFile(upstream);
    vm.LoadFallbackDexFile(framework);
    vm.LoadDexFile(std::string(apk) + "!classes.dex", ExtractDex(apk));
    vm.CallStatic(probe, "start", "()V");
    vm.PumpManagedWorkers(std::chrono::milliseconds(10));
    vm.CallStatic(probe, "startReader", "()V");
    for (int i = 0; i < 20 && vm.CallStatic(probe, "entered", "()I").i() < 2; ++i)
        vm.PumpManagedWorkers(std::chrono::milliseconds(10));
    Require(vm.CallStatic(probe, "entered", "()I").i() == 2 &&
                vm.CallStatic(probe, "result", "()I").i() == 0,
            "A proxy caller can park inside a superclass initializer while a second reader waits");
    vm.Collect();
    vm.CallStatic(probe, "release", "()V");
    for (int i = 0; i < 20 && vm.CallStatic(probe, "result", "()I").i() == 0; ++i)
        vm.PumpManagedWorkers(std::chrono::milliseconds(10));
    Require(vm.CallStatic(probe, "result", "()I").i() == 1,
            "Resuming a superclass initializer publishes its result once and resumes both readers");
}

void VerifyDexWasmTier(const char* upstream, const char* framework, const char* apk) {
    constexpr auto probe = "Lorg/wasmandroid/uismoke/Tier1Probe;";
    Vm vm({.gc_interval = 7, .hotness_threshold = 4, .wasm_jit = true,
           .browser_worker_scheduling = true});
    try {
        vm.LoadDexFile(upstream);
        vm.LoadFallbackDexFile(framework);
        vm.LoadDexFile(std::string(apk) + "!classes.dex", ExtractDex(apk));
        for (int turn = 0; turn < 12; ++turn) {
            const std::array words{Value::Long(-1), Value::Int(turn)};
            Require(vm.CallStatic(probe, "scalar", "(JI)J", words).bits() == (0xedcba9876543210fULL >> turn),
                    "The compiled leaf preserves wide arguments and return values");
            const std::array floats{Value::Float(-3.5f), Value::Double(2.25)};
            Require(vm.CallStatic(probe, "floatLeaf", "(FD)F", floats).f() == -4.75f,
                    "The compiled leaf preserves floating-point argument and result types");
            Require(vm.CallStatic(probe, "verify", "()I").i() == 1,
                    "Virtual and interface calls retain reference identity and compiled synchronized code handles exceptions");
            vm.Collect();
        }
        for (const auto& [name, signature] : {std::pair{"scalar", "(JI)J"}, std::pair{"floatLeaf", "(FD)F"}}) {
            Require(vm.GetMethodStats(probe, name, signature).tier1_hits > 0, "Expected Wasm leaf execution");
        }
        Require(vm.GetLinkedVirtualMethodStats(probe, "select", "(Ljava/lang/Object;I)Ljava/lang/Object;").tier1_hits > 0,
                "Expected Wasm instance leaf execution");
        Require(vm.GetMethodStats(probe, "divide", "(I)I").tier1_hits > 0, "Expected synchronized Wasm execution");
        vm.CallStatic(probe, "startWorker", "()V");
        vm.PumpManagedWorkers(std::chrono::milliseconds(1));
        Require(vm.CallStatic(probe, "workerResult", "()I").i() == 0, "Managed loop yields at its deadline");
        for (int i = 0; i < 200 && vm.CallStatic(probe, "workerResult", "()I").i() == 0; ++i)
            vm.PumpManagedWorkers(std::chrono::milliseconds(2));
        Require(vm.CallStatic(probe, "workerResult", "()I").i() == 1'409'965'408,
                "Managed loop resumes without repeating compiled calls or updates");
    } catch (const wa::interp::ManagedException&) {
        throw std::runtime_error("DEX Wasm test: " + vm.ExceptionSummary());
    }
}
#endif

void VerifyProcessExit(const char* upstream, const char* framework, const char* apk) {
    constexpr auto probe = "Lorg/wasmandroid/uismoke/Tier1Probe;";
    Vm vm;
    vm.LoadDexFile(upstream);
    vm.LoadFallbackDexFile(framework);
    vm.LoadDexFile(std::string(apk) + "!classes.dex", ExtractDex(apk));
    try {
        vm.CallStatic(probe, "exit", "()V");
        Require(false, "System.exit returned to managed code");
    } catch (const wa::interp::GuestProcessExit& exit) {
        Require(exit.status == 17, "System.exit propagates the guest exit status");
    } catch (const wa::interp::ManagedException&) {
        throw std::runtime_error(vm.ExceptionSummary());
    }
    Require(vm.ReadStaticField(probe, "exitState", "I").i() == 2,
            "System.exit runs the registered shutdown hook and skips Java exception handlers");
}

void Run(Vm& vm, const char* upstream, const char* framework, const char* apk, const char* system_resources) {
    vm.LoadDexFile(upstream);
    vm.LoadFallbackDexFile(framework);
    vm.LoadDexFile(std::string(apk) + "!classes.dex", ExtractDex(apk));
    vm.SetSystemProperty("org.wasmandroid.foreground", "true");
    std::unique_ptr<wa_sf_t, decltype(&wa_sf_destroy)> sf(wa_sf_create(), wa_sf_destroy);
    Require(sf != nullptr, "SurfaceFlinger allocation");
    wa::ui_jni::UiBridge bridge;
    bridge.BindSurfaceFlinger(sf.get(), kLayer);
    bridge.RegisterNatives(vm);
    AuditFrameworkNatives(vm, upstream, framework);
    VerifyCrossShardLinkage(vm, upstream);
    VerifyMediaStoreImages(vm, upstream);
    VerifyLegacyHttp(vm, upstream);
    VerifyVmRuntime(vm);
    {
        wa::interp::ScopedHandleScope scope(vm);
        auto* local = scope.Hold(vm.NewObject("Ljava/lang/ThreadLocal;", "()V"));
        Require(!vm.CallVirtual(local, "get", "()Ljava/lang/Object;").ref(),
                "ThreadLocal initializes the current thread before its first use");
    }
    const std::array<uint8_t, 4> mounted{0x10, 0x23, 0x45, 0x67};
    vm.MountReadOnlyFile("/data/mounted.bin", mounted);
    Require(ReadInt(vm, "verifyFileStreams") == 1, "Guest stream and read-only file operations");
    std::ifstream zip_fixture(apk, std::ios::binary);
    const std::vector<uint8_t> zip_bytes{std::istreambuf_iterator<char>(zip_fixture), {}};
    Require(!zip_bytes.empty(), "Read the smoke APK for the guest ZipFile test");
    vm.MountReadOnlyFile("/data/zip-probe.apk", zip_bytes);
    Require(ReadInt(vm, "verifyZipFile") == 1, "ZipFile reads stored and deflated entries on the guest filesystem");
    Require(ReadInt(vm, "verifyDuration") == 1, "Duration normalizes negative offsets and parses ISO durations");
    Require(ReadInt(vm, "verifyGenericCollections") == 1, "Core collections expose generic interfaces to deserializers");
    Require(ReadInt(vm, "verifyEmbeddedStorage") == 1, "Environment reports the guest's emulated storage volume");
    Require(ReadInt(vm, "verifyReadWriteLock") == 1, "Cooperative locks preserve hold counts and park permits");
    Require(ReadInt(vm, "verifyThreadStack") == 1, "Thread stack traces report the active guest frames");
    Require(ReadInt(vm, "verifyHandlerThread") == 1, "HandlerThread signals a waiting caller and resumes its callback");
    Require(ReadInt(vm, "verifyNestedWorkerLooper") == 1, "A nested worker Looper blocks until the queue quits");
    Require(ReadInt(vm, "verifyNestedThreadWait") == 1, "A worker can wait after notifying an outer monitor waiter");
    Require(ReadInt(vm, "verifySynchronizedWorkerSleep") == 1, "A worker can sleep inside a synchronized method");
    Require(ReadInt(vm, "verifyUncaughtWorkerException") == 1, "A throwing uncaught-exception handler stays on its worker");
    Require(ReadInt(vm, "verifyReadyParkedCaller") == 1, "An unparked caller resumes before unrelated ready workers");
    Require(ReadInt(vm, "verifyParkHandoff") == 1, "An unparked caller can release a monitor before the next task needs it");
    Require(ReadInt(vm, "verifyExecutorDependency") == 1, "A future can dispatch the executor worker that owns its task");
    Require(ReadInt(vm, "verifyReflectiveWorkerWait") == 1, "A reflected method can wait and return from a resumed worker");
    Require(ReadInt(vm, "verifySuspendedMonitorOwnership") == 1, "A parked worker retains its other monitors");
    Require(ReadInt(vm, "postForegroundWait") == 0, "Post a blocking main Looper message followed by another message");
    const auto dispatchForeground = [&] {
        vm.BeginForegroundWork();
        try {
            vm.CallStatic("Landroid/os/Looper;", "dispatchAllDueMessages", "(J)V",
                          std::array{Value::Long(std::numeric_limits<int64_t>::max())});
        } catch (const wa::interp::ForegroundDispatchPaused&) {
            vm.EndForegroundWork();
            return false;
        }
        vm.EndForegroundWork();
        return true;
    };
    Require(!dispatchForeground() && vm.MainThreadWaiting(), "Main Looper yields during Object.wait");
    vm.Collect();
    Require(!dispatchForeground() && ReadInt(vm, "notifyForegroundWait") == 1,
            "Later main messages stay queued while the monitor wait is pending");
    vm.PumpManagedWorkers(std::chrono::milliseconds(5));
    Require(dispatchForeground() && !vm.MainThreadWaiting() && ReadInt(vm, "foregroundWaitState") == 4,
            "A notification resumes the waiting message with its reentrant monitor before the next message");
    Require(ReadInt(vm, "postForegroundMonitorEnter") == 0, "Post a main callback that needs a worker's monitor");
    vm.RunReadyThreads();
    Require(!dispatchForeground() && !vm.MainDispatchReady(), "Main Looper yields at the contended monitor");
    Require(ReadInt(vm, "wakeForegroundMonitorWorkers") == 1, "Wake unrelated work before the monitor owner");
    vm.PumpManagedWorkers(std::chrono::milliseconds(5));
    Require(vm.MainDispatchReady() && dispatchForeground() && ReadInt(vm, "foregroundLockState") == 3,
            "The managed pump releases the main Looper's monitor before servicing unrelated work");
    vm.RunReadyThreads();
    Require(ReadInt(vm, "verifyPathMeasure") == 1, "PathMeasure samples, trims, and advances contours");
    Require(ReadInt(vm, "verifyDashPathEffect") == 1, "DashPathEffect paints dashes and leaves transparent gaps");
    Require(ReadInt(vm, "verifyLinkedTransferQueue") == 1, "A transfer queue handles timeouts and hands an item to a worker");
    Require(ReadInt(vm, "verifyReferenceQueue") == 1, "ReferenceQueue wakes its removal consumer and preserves FIFO state");
    Require(ReadInt(vm, "verifyForkJoin") == 1, "ForkJoin workers join, complete, and compensate for blocking");
    Require(ReadInt(vm, "verifyLocalSockets") == 1, "Guest local sockets bind, transfer streams, and release addresses");
    Require(ReadInt(vm, "verifyCrc32") == 1, "Upstream CRC32 handles single bytes and read-only buffers");
    Require(ReadInt(vm, "verifyDeflater") == 1, "Upstream Deflater completes a zlib stream in partial writes");
    Require(ReadInt(vm, "verifyRegex") == 1, "Upstream regex captures and Unicode classes use the guest backend");
    Require(ReadInt(vm, "verifyLegacyTime") == 1, "Android Time round-trips a fixed-offset timestamp");
    Require(ReadInt(vm, "verifyGenericSuperclass") == 1, "Class reflection parses DEX generic superclass signatures");
    Require(ReadInt(vm, "verifyConcurrentKeySet") == 1, "ConcurrentHashMap exposes a mutable backed key set");
    Require(ReadInt(vm, "verifyConcurrentMapKeys") == 1, "ConcurrentHashMap enumerates keys across updates");
    Require(ReadInt(vm, "verifyCopiesList") == 1, "Collections.nCopies keeps an immutable repeated-value view");
    Require(ReadInt(vm, "verifyArrayBackedListType") == 1, "Array views and immutable lists have distinct runtime types");
    Require(ReadInt(vm, "verifyPriorityQueue") == 1, "PriorityQueue grows while preserving comparator order");
    Require(ReadInt(vm, "verifyUtf32") == 1, "UTF-32 preserves supplementary characters in both byte orders");
    Require(ReadInt(vm, "verifyStreamingCharsetEncoder") == 1, "Streaming encoding preserves buffer positions and errors");
    Require(ReadInt(vm, "verifyCaseInsensitiveHeaders") == 1, "HTTP headers support case-insensitive lookup and ordering");
    Require(ReadInt(vm, "verifyStringBuilderReplacement") == 1, "StringBuilder replaces the clamped range in place");
    Require(vm.CallStatic("Ljava/lang/Long;", "rotateLeft", "(JI)J",
                          std::array{Value::Long(1), Value::Int(-1)}).bits() == (uint64_t{1} << 63),
            "Long.rotateLeft wraps negative rotation distances");
    Require(ReadInt(vm, "verifyTlsTrustProvider") == 1, "JSSE loads the CA store and initializes a BoringSSL client socket");
    Require(ReadInt(vm, "verifyWebp") == 1, "BitmapFactory decodes WebP bounds, color and transparency");
    Require(ReadInt(vm, "verifyNioPaths") == 1, "NIO directory and attribute operations share the guest file system");
    Require(ReadInt(vm, "verifyOsStat") == 1, "Android stat reports guest file metadata and typed path errors");
    Require(ReadInt(vm, "verifyFreeSpace") == 1, "File space reports the backing volume and rejects invalid paths");
    Require(ReadInt(vm, "verifyNumericDateFormat") == 1, "Numeric DateFormat works without ICU symbols");
    Require(ReadInt(vm, "verifyLocalizedDateFormat") == 1, "SimpleDateFormat preserves unquoted Unicode literals");
    Require(ReadInt(vm, "verifyPicture") == 1, "Picture records, copies, and scales real canvas output");
    Require(ReadInt(vm, "verifyRenderNode") == 1, "RenderNode records, transforms, clips, composites, and discards drawing");
    Require(ReadInt(vm, "verifyVirtualKeyboard") == 1, "The virtual keyboard exposes its AOSP layout and produces key events");
    Require(ReadInt(vm, "verifyFieldReflection") == 1, "Field reflection reads DEX metadata and respects final fields");
    Require(ReadInt(vm, "verifyClassAnnotations") == 1, "Class reflection reads declared and inherited DEX annotations");
    Require(ReadInt(vm, "verifyParameterReflection") == 1, "Parameter reflection calls the bound AOSP annotation native");
    Require(ReadInt(vm, "verifyReflectiveArrayStore") == 1,
            "Reflective array stores use reference checks and primitive widening");
    vm.SetAndroidTargetSdkVersion(34);
    Require(ReadInt(vm, "verifyLegacyFieldReflection") == 1, "Legacy Android apps can reflectively update static final fields");
    vm.SetAndroidTargetSdkVersion(0);
    Require(ReadInt(vm, "verifyBigInteger") == 1, "BigInteger performs pure Java multiplication, division and modular exponentiation");
    Require(ReadInt(vm, "verifyDecimalRounding") == 1, "BigDecimal rounds compact decimal values");
    Require(ReadInt(vm, "verifyArrayListHierarchy") == 1, "ArrayList dispatches through the libcore AbstractCollection hierarchy");
    Require(ReadInt(vm, "verifySlashWrapping") == 1, "Text wraps at the slash in compound labels");
    Require(ReadInt(vm, "verifyEmbeddedDom") == 1, "Java DOM parses XML streams and reports malformed input with a location");
    Require(ReadInt(vm, "verifyDigest") == 1, "Guest digest API matches SHA-1, MD5, and SHA-256 test vectors");
    Require(ReadInt(vm, "verifyJson") == 1, "Upstream JSON serializes and reads nested values");
    Require(ReadInt(vm, "verifyEmbeddedUrl") == 1, "URL resolves paths and reports unavailable transports as I/O errors");

    const auto icon = static_cast<uint32_t>(ReadInt(vm, "iconResource"));
    unsigned queried = 0, applications = 0, launches = 0;
    bool user_forwarded = false;
    PackageActivity notes{"org.wasmandroid.notes", "org.wasmandroid.notes.MainActivity", "Notes",
                          apk, icon};
    bridge.SetPackageCallbacks({
        .query_activities =
            [&](const IntentRequest& request) {
                ++queried;
                user_forwarded |= request.user_id == 10;
                if (std::ranges::contains(request.categories, "android.intent.category.INFO") ||
                    (request.package_name && *request.package_name != notes.package_name)) {
                    return std::vector<PackageActivity>{};
                }
                Require(
                    request.action == "android.intent.action.MAIN" &&
                        std::ranges::find(request.categories, "android.intent.category.LAUNCHER") !=
                            request.categories.end(),
                    "Package query forwards Android action and categories");
                return std::vector{notes};
            },
        .get_application = [&](std::string_view name, uint64_t flags,
                               int32_t user) -> std::optional<PackageActivity> {
            ++applications;
            Require(name == notes.package_name && flags == 0 && (user == 0 || user == 10),
                    "Application info lookup");
            return notes;
        },
        .start_activity =
            [&](const IntentRequest& request) {
                ++launches;
                Require(request.package_name == notes.package_name &&
                            request.activity_name == notes.activity_name &&
                            (request.intent_flags & 0x10000000) != 0,
                        "Activity launch reaches the host with explicit component and flags");
                return true;
            },
    });

    uint32_t frame_number = 0;
    auto frame = [&](uint64_t time_ms, uint32_t dpi = kDpi) {
        wa_sf_vsync_state_t tick{time_ms * 1'000'000, ++frame_number, kWidth, kHeight, dpi};
        wa_sf_vsync_write(wa_sf_vsync(sf.get()), &tick);
        return bridge.DoFrame(vm);
    };

    std::cout << "Launching compiled SmokeActivity\n";
    bridge.LaunchActivity(vm, {.apk_path = apk,
                               .locale = "en-US",
                               .density_dpi = kDpi,
                               .width = kWidth,
                               .height = kHeight,
                               .framework_resource_apk = system_resources});
    Require(ReadInt(vm, "lifecycle") == 123, "Launch ran onCreate/onStart/onResume");
    Require(ReadInt(vm, "verifyDisplayDensity") == 1, "Resource overrides leave the host display density stable");
    Require(ReadInt(vm, "verifyPackageContext") == 1, "Package contexts use the mounted application identity");
    Require(ReadInt(vm, "verifyDelayedWorkerMessage") == 1, "HandlerThread delivers a delayed message before the first frame");
    Require(ReadInt(vm, "verifyResultReceiver") == 1, "Parcel ResultReceiver delivers results on its Handler");
    Require(ReadInt(vm, "verifyRunningTask") == 1, "ActivityManager reports the current embedded task");
    Require(ReadInt(vm, "verifyHostedNetworkServices") == 1, "Hosted Wi-Fi and telephony services and network interfaces resolve");
    Require(ReadInt(vm, "verifySQLiteCursorFactories") == 1,
            "SQLite queries use the selected cursor factory and its bindings");
    Require(ReadInt(vm, "verifyProviderQuery") == 1, "ContentResolver queries installed providers in its user");
    Require(ReadInt(vm, "verifyProviderCall") == 1, "ContentResolver calls installed providers in its user");
    Require(ReadInt(vm, "verifyResolverMissingProvider") == 1,
            "ContentResolver reports a missing asset with FileNotFoundException");
    Require(ReadInt(vm, "verifyManifestServiceProcess") == 1, "Only services assigned to the current process start locally");
    Require(ReadBool(vm, "resourcesVerified"),
            "Compiled resources, styles, included layout, and merge inflated");
    Require(vm.DexLocation("Landroid/widget/GridLayout;").starts_with(upstream) &&
            vm.DexLocation("Landroid/widget/GridLayout$LayoutParams;").starts_with(upstream),
            "The framework archive includes GridLayout and its layout parameters");
    Require(ReadBool(vm, "verifyFrameworkGrid"),
            "Framework widgets resolve for DEX, inflation, and reflection, and absent optional classes can be caught");
    Require(ReadBool(vm, "verifyFrameworkWidgets"), "Inflate the platform widgets identified in compiled APK layouts");
    Require(ReadBool(vm, "packagesVerified") && user_forwarded && queried == 2 && applications >= 1,
            "PackageManager and LauncherApps query the host and load icon resources");
    vm.CallStatic("Lorg/wasmandroid/uismoke/NativeGraphicsProbe;", "verify", "()V");
    {
        wa::interp::ScopedHandleScope roots(vm);
        const auto activity = roots.Hold(vm.ReadStaticField(kActivity, "active", kActivity));
        const std::array args{activity};
        for (const auto method : {"verifyScaledPatch", "verifyScrollFooter"}) {
            vm.CallStatic("Lorg/wasmandroid/uismoke/NativeGraphicsProbe;", method, "(Landroid/content/Context;)V", args);
        }
        vm.CallStatic("Lorg/wasmandroid/uismoke/FontProbe;", "verify", "(Landroid/content/Context;)V", args);
        vm.CallStatic("Lorg/wasmandroid/uismoke/AudioTrackProbe;", "verify", "(Landroid/content/Context;)V", args);
    }
    Require(ReadInt(vm, "verifyAudioFocusRequest") == 1, "AudioFocusRequest preserves and validates its builder settings");
    const auto* pcm = wa_guest_audio_ring();
    Require(pcm->sample_rate == 48000 && pcm->channels == 2 && pcm->write_pos == 482,
            "AudioTrack publishes resampled, interleaved stereo PCM");
    const auto* samples = reinterpret_cast<const float*>(pcm + 1);
    Require(samples[0] == .25f && samples[1] == .5f && samples[958] == .25f && samples[959] == .5f &&
            samples[960] == .75f && samples[961] == -.25f && samples[962] == .5f && samples[963] == -.5f,
            "AudioTrack preserves byte/short/direct writes, channel gain and float PCM");
    Require(ReadBool(vm, "verifyUpstreamPackages"), "Run APIs from the expanded upstream framework packages");
    Require(ReadBool(vm, "verifyEmbeddedHardwareContracts"),
            "Verify camera, telephony, Bluetooth, USB, and standalone SDK behavior");

    wa_font_metric_t& font =
        wa_sf_font_metrics(sf.get())[WA_FONT_ROBOTO * WA_FONT_WEIGHT_COUNT + 6];
    __atomic_store_n(&font.sequence, 1u, __ATOMIC_RELEASE);
    __atomic_store_n(&font.latin_q16, 49152u, __ATOMIC_RELAXED);
    __atomic_store_n(&font.wide_q16, 65536u, __ATOMIC_RELAXED);
    __atomic_store_n(&font.ascent_q16, 49152u, __ATOMIC_RELAXED);
    __atomic_store_n(&font.descent_q16, 16384u, __ATOMIC_RELAXED);
    __atomic_store_n(&font.sequence, 2u, __ATOMIC_RELEASE);
    const float heading_width = vm.CallStatic(kActivity, "headingAdvance", "()F").f();
    Require(heading_width >= 40.5f && heading_width <= 41.f &&
                vm.CallStatic(kActivity, "headingAscent", "()F").f() == -20.25f,
            "Paint measures text with SurfaceFlinger-published font metrics");

    auto& widths = wa_sf_font_advances(sf.get())[WA_FONT_ROBOTO * WA_FONT_WEIGHT_COUNT + 6];
    std::ranges::fill(widths.ascii_q16, 32768u);
    widths.ascii_q16['M' - WA_FONT_ASCII_FIRST] = 58983;
    widths.ascii_q16['W' - WA_FONT_ASCII_FIRST] = 62260;
    widths.ascii_q16['m' - WA_FONT_ASCII_FIRST] = 62260;
    widths.ascii_q16['l' - WA_FONT_ASCII_FIRST] = 19661;
    widths.ascii_q16[' ' - WA_FONT_ASCII_FIRST] = 16384;
    widths.wide_q16 = 65536;
    __atomic_store_n(&widths.sequence, 2u, __ATOMIC_RELEASE);
    struct Title { const char* text; float width_at_16px; };
    for (const auto& title : {Title{"Apps", 32}, Title{"Modes", 46.4f}, Title{"Communal", 75.2f},
                             Title{"WasmAndroid 3D Cube", 158.4f}, Title{"系统设置", 64}}) {
        const Value text[] = {Value::Ref(vm.NewString(title.text))};
        const float measured = vm.CallStatic(kActivity, "titleAdvance", "(Ljava/lang/String;)F", text).f();
        const float actual = title.width_at_16px * 27 / 16;
        Require(measured >= actual && measured <= actual + 2, std::string("Calibrated Paint width for ") + title.text);
    }
    __atomic_store_n(&widths.sequence, 0u, __ATOMIC_RELEASE);

    Require(frame(990) == WA_SF_OK, "Startup screen commits before browser calibration");
    const auto text_measures = [&] {
        return vm.GetInstanceMethodStats("Landroid/widget/TextView;", "onMeasure", "(II)V").invocations;
    };
    const auto startup_measures = text_measures();
    auto* advances = wa_sf_font_advances(sf.get());
    __atomic_store_n(&widths.sequence, 2u, __ATOMIC_RELEASE);
    __atomic_store_n(&advances[WA_FONT_FACE_COUNT * WA_FONT_WEIGHT_COUNT - 1].sequence,
                     2u, __ATOMIC_RELEASE);
    Require(frame(1000) == WA_SF_OK && text_measures() > startup_measures,
            "The first browser frame remeasures the startup screen after font calibration");
    Packet first(sf.get());
    auto initial = Inspect(sf.get(), first);
    PrintList("initial", initial);
    Require(first->density_dpi == kDpi && ReadInt(vm, "tileWidth") > 150 &&
                ReadInt(vm, "tileHeight") == 162,
            "Measured custom view bounds respect XML margins, padding and density");
    Require(ReadInt(vm, "handlerValue") == 7, "Handler dispatched delayed Message");
    Require(static_cast<uint32_t>(ReadInt(vm, "swatchPixel")) == 0xffe94950u,
            "Reading a presented bitmap through the SurfaceFlinger store preserves ARGB");
    Require(initial.rounded_card, "The rounded card uses its authored paint and radius");
    Require(initial.adaptive_mask, "The adaptive icon has transparent corners and an opaque center");
    Require(initial.stroke_path && initial.even_odd &&
                initial.verbs[WA_PATH_CUBIC] > 0 && initial.verbs[WA_PATH_QUAD] > 0 &&
                initial.verbs[WA_PATH_CLOSE] > 0,
            "Vector paths preserve stroke, fill rule and curve verbs");
    Require(initial.authored_bitmap, "The programmatic bitmap preserves its authored pixels");
    Require(initial.shader_bitmaps == 3, "Recorded round rect, circle and path preserve shader pixels and masks");
    Require(initial.resource_bitmap, "The density-scaled PNG preserves its edge colors and alpha");
    Require(initial.HasText("Ready to launch") && initial.HasText("Launcher tile"),
            "The display list contains both fixture labels");
    Require(initial.window_background, "The window records its full-size themed background");

    const float x = ReadInt(vm, "tileX"), y = ReadInt(vm, "tileY") + 25;
    Motion(sf.get(), WA_ACTION_DOWN, 1005, x + 45, y);
    Motion(sf.get(), WA_ACTION_UP, 1010, x + 45, y);
    Require(bridge.DispatchInputEvents(vm, sf.get()) == 2 && ReadInt(vm, "clickCount") == 1 &&
                launches == 1,
            "MotionEvent tap invoked OnClickListener");
    Require(frame(1016) == WA_SF_OK, "Tap publishes the next display list");
    {
        Packet second(sf.get());
        auto clicked = Inspect(sf.get(), second);
        PrintList("tap", clicked);
        Require(clicked.HasText("Tile clicked") && clicked.sequence == initial.sequence + 1,
                "Tap changes TextView on the next frame");
    }
    Require(frame(1032) == WA_SF_BUSY, "A reader holding the previous packet delays atomic commit");
    {
        Packet published(sf.get());
        Require(published->sequence == initial.sequence + 1,
                "An incomplete transaction is never exposed");
    }
    first.Release();
    Require(frame(1032) == WA_SF_OK, "Busy commit resumes without replaying Java traversal");
    Require(ReadInt(vm, "animationUpdates") >= 3,
            "ValueAnimator drove updates on Choreographer ticks");

    Key(sf.get(), WA_ACTION_DOWN, 1033, 22);
    Key(sf.get(), WA_ACTION_UP, 1034, 22);
    Ime(sf.get(), WA_IME_COMPOSING, 0, 1035, "输入");
    Ime(sf.get(), WA_IME_COMMIT, WA_IME_MORE, 1036, "输入");
    Ime(sf.get(), WA_IME_COMMIT, WA_IME_CONTINUATION, 1037, " ✓");
    Require(bridge.DispatchInputEvents(vm, sf.get()) == 5 && ReadInt(vm, "keyCount") == 1 &&
                ReadString(vm, "composed") == "输入" && ReadString(vm, "committed") == "输入 ✓",
            "Key and multipart IME events reach the focused Java View");

    Motion(sf.get(), WA_ACTION_DOWN, 1050, x + 170, y);
    Motion(sf.get(), WA_ACTION_MOVE, 1060, x + 137, y);
    Motion(sf.get(), WA_ACTION_MOVE, 1070, x + 104, y);
    Motion(sf.get(), WA_ACTION_MOVE, 1080, x + 71, y);
    Motion(sf.get(), WA_ACTION_UP, 1090, x + 38, y);
    Require(bridge.DispatchInputEvents(vm, sf.get(), true) == 5 && ReadInt(vm, "motionEvents") == 5 &&
                ReadInt(vm, "moveHistory") == 2 && ReadBool(vm, "flinging") && ReadInt(vm, "clickCount") == 1,
            "One batched MOVE preserves original samples and releases into an upstream OverScroller fling");
    const int released = ReadInt(vm, "scroll");
    std::vector<int> offsets{released};
    DisplayList scrolled;
    for (uint64_t millis : {1106, 1122, 1138, 1154, 1170, 1186}) {
        Require(frame(millis) == WA_SF_OK, "Fling frame commits");
        offsets.push_back(ReadInt(vm, "scroll"));
        Packet published(sf.get());
        scrolled = Inspect(sf.get(), published);
    }
    Require(std::ranges::adjacent_find(offsets, std::greater_equal{}) == offsets.end() &&
                scrolled.min_translation_x == -offsets.back(),
            "Multiple Choreographer ticks advance the actual display-list scroll");
    PrintList("fling", scrolled);
    std::cout << "fling scroll px";
    for (int px : offsets)
        std::cout << ' ' << px;
    std::cout << '\n';

    vm.CallStatic(kActivity, "beginInputTrace", "()V");
    Motion(sf.get(), WA_ACTION_DOWN, 1187, x + 45, y);
    Motion(sf.get(), WA_ACTION_MOVE, 1188, x + 44, y);
    Motion(sf.get(), WA_ACTION_MOVE, 1189, x + 43, y);
    Key(sf.get(), WA_ACTION_DOWN, 1190, 22);
    Motion(sf.get(), WA_ACTION_MOVE, 1191, x + 42, y);
    Ime(sf.get(), WA_IME_COMMIT, 0, 1192, "顺序");
    Motion(sf.get(), WA_ACTION_MOVE, 1193, x + 41, y);
    Motion(sf.get(), WA_ACTION_DOWN, 1194, x + 43, y, 4);
    Motion(sf.get(), WA_ACTION_MOVE, 1195, x + 40, y);
    Motion(sf.get(), WA_ACTION_MOVE, 1196, x + 42, y, 4);
    Motion(sf.get(), WA_ACTION_UP, 1197, x + 42, y, 4);
    Motion(sf.get(), WA_ACTION_MOVE, 1198, x + 39, y);
    Motion(sf.get(), WA_ACTION_CANCEL, 1199, x + 39, y);
    Motion(sf.get(), WA_ACTION_SCROLL, 1200, x + 45, y, 3, 1, -2);
    Motion(sf.get(), WA_ACTION_SCROLL, 1201, x + 44, y, 3, 4, -6);
    Require(bridge.DispatchInputEvents(vm, sf.get(), true) == 15 &&
                ReadString(vm, "inputTrace") == "T0/0 T2/1 K T2/0 I T2/0 T5/0 T2/0 T2/0 T6/0 T2/0 T3/0 S5/-8 ",
            "Input batches preserve lifecycle, pointer, key, and IME ordering and sum wheel deltas");

    const auto before = vm.HeapStats();
    const auto collected = vm.Collect();
    Require(collected.collections == before.collections + 1 && collected.live > 0 &&
                collected.reclaimed > 0,
            "Exact GC reclaimed objects while the Activity remained rooted");
    Require(frame(1202) == WA_SF_OK && ReadInt(vm, "clickCount") == 1,
            "Views survive exact GC and render again");
    {
        Packet after_gc(sf.get());
        Require(Inspect(sf.get(), after_gc).HasText("Tile clicked"),
                "Text and drawable references survive GC");
    }
    std::cout << "exact GC collections=" << collected.collections << " live=" << collected.live
              << " reclaimed=" << collected.reclaimed << '\n';

    bridge.PauseActivity(vm);
    bridge.StopActivity(vm);
    Require(ReadInt(vm, "lifecycle") == 12345, "Activity paused and stopped");
    bridge.ResumeActivity(vm);
    Require(ReadInt(vm, "lifecycle") == 12345723, "Activity restarted and resumed");
    Key(sf.get(), WA_ACTION_UP, 1204, 4);
    Require(bridge.DispatchInputEvents(vm, sf.get()) == 1 && ReadInt(vm, "lifecycle") == 12345723,
            "An untracked Back release does not finish the Activity");
    Key(sf.get(), WA_ACTION_DOWN, 1205, 4);
    Key(sf.get(), WA_ACTION_UP, 1206, 4);
    Require(bridge.DispatchInputEvents(vm, sf.get()) == 2 && ReadInt(vm, "lifecycle") == 345723456,
            "Back dispatch finishes the Activity and runs lifecycle cleanup");
    Require(frame(1208) == WA_SF_OK, "Finished Activity clears its display layer");
    {
        Packet removed(sf.get());
        Require(removed->layer_count == 0 && removed->payload_size == 0,
                "Layer removal is published atomically");
    }

    bridge.LaunchActivity(vm, {.apk_path = apk,
                               .class_name = ".SmokeActivity",
                               .locale = "zh-rCN",
                               .density_dpi = 160,
                               .width = kWidth,
                               .height = kHeight,
                               .framework_resource_apk = system_resources});
    Require(ReadBool(vm, "resourcesVerified"), "Compiled resources verified at 160 dpi");
    Require(ReadBool(vm, "platformResources"),
            "Package 0x01 resolves through supplied platform assets");
    Require(frame(1220, 160) == WA_SF_OK, "Localized screen commits");
    {
        Packet chinese(sf.get());
        const auto localized = Inspect(sf.get(), chinese);
        PrintList("zh-CN", localized);
        Require(chinese->density_dpi == 160 && localized.HasText("准备启动") &&
                    localized.HasText("启动磁贴"),
                "AOSP resource selection resolves zh-rCN and records UTF-8 text");
    }
    Require(ReadInt(vm, "verifyScheduledExecutor") == 1, "Scheduled work runs through the guest Looper");
    Require(ReadInt(vm, "verifyScheduledWorkerWait") == 1, "A scheduled worker can wait for the main Looper");
    Require(ReadInt(vm, "verifyNestedLooper") == 1, "Nested main Looper resumes into its original exception handlers");
    Require(ReadInt(vm, "verifyEmbeddedPackage") == 1, "Embedded package exposes manifest version and mount source");
    Require(ReadInt(vm, "verifyPackageArchive") == 1, "Package archive lookup reads metadata from the actual APK");
    Require(ReadInt(vm, "verifyLocalMediaSession") == 1, "A parcelled local media session token resolves playback state");
    Require(ReadInt(vm, "verifyExecutorAndRegisterShutdownHook") == 1, "Executor honors its rejection policy");
    {
        wa::interp::ScopedHandleScope roots(vm);
        constexpr auto root_type = "Landroid/view/ViewRootImpl;";
        constexpr auto runtime = "Landroid/app/UiRuntime;";
        const auto context = roots.Hold(vm.ReadStaticField(kActivity, "active", kActivity));
        const auto display = roots.Hold(vm.CallVirtual(context.ref(), "getDisplay", "()Landroid/view/Display;"));
        auto* foreground = roots.Hold(vm.ReadStaticField(runtime, "root", root_type)).ref();
        auto* background = roots.Hold(vm.NewObject(root_type, "(Landroid/content/Context;Landroid/view/Display;)V",
            std::array{context, display}));
        auto* text = roots.Hold(vm.NewObject("Landroid/widget/TextView;", "(Landroid/content/Context;)V",
            std::array{context}));
        auto* attrs = roots.Hold(vm.NewObject("Landroid/view/WindowManager$LayoutParams;"));
        vm.CallVirtual(background, "setView",
            "(Landroid/view/View;Landroid/view/WindowManager$LayoutParams;Landroid/view/View;)V",
            std::array{Value::Ref(text), Value::Ref(attrs), Value{}});
        const auto set_background = [&](Value value) {
            vm.CallVirtual(foreground, "setEmbeddedBackground", "(Landroid/view/ViewRootImpl;)V",
                std::array{value});
        };
        const auto set_label = [&](std::string_view label) {
            vm.CallVirtual(text, "setText", "(Ljava/lang/CharSequence;)V",
                std::array{Value::Ref(vm.NewString(label))});
        };
        set_label("Previous activity");
        set_background(Value::Ref(background));
        Require(frame(1236, 160) == WA_SF_OK && Packet(sf.get())->layer_count == 1,
                "An opaque window hides the previous activity");
        vm.CallStatic(kActivity, "makeWindowTranslucent", "()V");
        set_background(Value::Ref(background));
        const auto verify_background = [&](std::string_view label) {
            Packet packet(sf.get());
            const auto* layers = wa_sf_frame_layers(&*packet);
            Require(packet->layer_count == 2 && layers[0].desc.z_order < layers[1].desc.z_order &&
                        layers[1].desc.layer_id == kLayer && Inspect(sf.get(), packet, layers[0].desc.layer_id).HasText(label),
                    "The previous activity is drawn beneath the translucent window");
        };
        Require(frame(1252, 160) == WA_SF_OK, "Translucent window commits");
        verify_background("Previous activity");
        set_label("Background updated");
        Require(frame(1268, 160) == WA_SF_OK, "Invalidating the previous activity commits a frame");
        verify_background("Background updated");
        set_background(Value{});
        Require(frame(1284, 160) == WA_SF_OK && Packet(sf.get())->layer_count == 1,
                "Removing the previous activity removes its layer");
        vm.CallVirtual(background, "detach", "()V");
    }
    vm.CallStatic(kActivity, "showMinifiedBitmaps", "()V");
    Require(frame(1300, 160) == WA_SF_OK, "Minified bitmaps render within the scene upload budget");
    {
        const auto list = Inspect(sf.get(), Packet(sf.get()));
        constexpr std::array<std::array<uint8_t, 4>, 4> colors{{
            {0xa0, 0x20, 0x20, 0xff}, {0x20, 0xa0, 0x20, 0xff},
            {0x20, 0x20, 0xa0, 0xff}, {0xa0, 0x60, 0x20, 0xff},
        }};
        for (const auto& rgba : colors) {
            Require(std::ranges::any_of(list.bitmaps, [&](const auto& image) {
                constexpr uint32_t tile = 24, padded_tile = tile + 2;
                return image.width >= tile && image.width <= padded_tile &&
                       image.height >= tile && image.height <= padded_tile && image.rgba == rgba;
            }), "Each minified bitmap keeps its visible dimensions and color");
        }
    }
    bridge.DestroyActivity(vm);
    vm.RunShutdownHooks();
    Require(ReadBool(vm, "shutdownHookRan"), "Guest shutdown hooks run with their registered thread");
    vm.Collect();

    const uint64_t apk_calls = vm.NativeCalls("Landroid/content/res/ApkAssets;");
    const uint64_t xml_calls = vm.NativeCalls("Landroid/content/res/XmlBlock;");
    const uint64_t asset_calls = vm.NativeCalls("Landroid/content/res/AssetManager;");
    Require(apk_calls > 0 && xml_calls > 0 && asset_calls > 0, "Original AOSP resource JNI ran");
    std::cout << "AOSP native calls apk=" << apk_calls << " xml=" << xml_calls
              << " assets=" << asset_calls
              << " canvas=" << vm.NativeCalls("Landroid/graphics/Canvas;") << '\n';
}

} // namespace

int main(int argc, char** argv) {
    const bool audit = argc == 4 && std::string_view(argv[1]) == "--missing-classes";
    if (argc != 5 && !audit) {
        std::cerr
            << "Usage: test_aosp17_ui_framework FRAMEWORK.jar CORE.dex APP.apk PLATFORM_RESOURCES.apk\n"
            << "       test_aosp17_ui_framework --missing-classes FRAMEWORK.jar CORE.dex < descriptors\n";
        return 2;
    }
    Vm vm({.gc_interval = 137, .capture_exception_stack = true});
    try {
        if (audit) {
            vm.LoadDexFile(argv[2]);
            vm.LoadFallbackDexFile(argv[3]);
            for (std::string descriptor; std::getline(std::cin, descriptor);) {
                if (!vm.HasClass(descriptor)) std::cout << descriptor << '\n';
            }
            return std::cin.eof() ? 0 : 1;
        }
#ifdef __EMSCRIPTEN__
        VerifyManagedInitialization(argv[1], argv[2], argv[3]);
        VerifyDexWasmTier(argv[1], argv[2], argv[3]);
#endif
        VerifyProcessExit(argv[1], argv[2], argv[3]);
        Run(vm, argv[1], argv[2], argv[3], argv[4]);
        return 0;
    } catch (const wa::interp::ManagedException&) {
        std::cerr << vm.ExceptionSummary() << '\n';
        for (const auto& frame : vm.ExceptionStackTrace()) std::cerr << frame << '\n';
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
    }
    return 1;
}
