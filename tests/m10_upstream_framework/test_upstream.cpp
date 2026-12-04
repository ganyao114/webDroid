#include "art_interp.h"
#include "base/mem_map.h"
#include "dex/art_dex_file_loader.h"
#include "dex/class_accessor-inl.h"
#include "dex/dex_file-inl.h"
#include "dex/dex_file_verifier.h"
#include "dex/dex_instruction-inl.h"
#include "native_methods.h"

#include <array>
#include <cmath>
#include <cstring>
#include <fstream>
#include <iostream>
#include <iterator>
#include <map>
#include <memory>
#include <stdexcept>
#include <string_view>
#include <utility>
#include <vector>

namespace android {
int register_android_content_res_ApkAssets(JNIEnv*);
int register_android_content_XmlBlock(JNIEnv*);
int register_android_content_StringBlock(JNIEnv*);
}

namespace {

using wa::interp::ScopedHandleScope;
using wa::interp::Value;
using wa::interp::Vm;
using wa::ui_jni::detail::Method;
using wa::ui_jni::detail::Register;

void Require(bool condition, std::string_view explanation) {
    if (!condition) {
        throw std::runtime_error(std::string(explanation));
    }
}

struct Counts {
    size_t methods = 0;
    size_t instructions = 0;
};

using Minimum = std::pair<std::string_view, size_t>;
constexpr Minimum kFrameworkClasses[] = {
    {"Landroid/content/ComponentName;", 20},
    {"Landroid/content/IntentFilter;", 80},
    {"Landroid/content/res/ApkAssets;", 35},
    {"Landroid/content/res/XmlBlock$Parser;", 45},
    {"Landroid/graphics/BaseCanvas;", 70},
    {"Landroid/graphics/Canvas;", 110},
    {"Landroid/graphics/Color;", 40},
    {"Landroid/graphics/Matrix;", 60},
    {"Landroid/graphics/Paint;", 175},
    {"Landroid/graphics/Path;", 50},
    {"Landroid/graphics/Rect;", 40},
    {"Landroid/graphics/RectF;", 35},
    {"Landroid/os/BaseBundle;", 70},
    {"Landroid/os/Bundle;", 70},
    {"Landroid/os/Handler;", 55},
    {"Landroid/os/Looper;", 25},
    {"Landroid/os/Message;", 25},
    {"Landroid/os/MessageQueue;", 40},
    {"Landroid/view/Gravity;", 10},
    {"Landroid/view/LayoutInflater;", 30},
    {"Lcom/android/internal/R$styleable;", 1},
    {"Llibcore/util/HexEncoding;", 10},
};
constexpr Minimum kServiceClasses[] = {
    {"Lcom/android/server/IntentResolver;", 30},
    {"Lcom/android/server/am/AppErrorResult;", 3},
    {"Lcom/android/server/pm/PackageKeySetData;", 8},
    {"Lcom/android/server/wm/utils/RotationCache;", 2},
};

void Verify(const char* path, std::span<const Minimum> minimums) {
    std::ifstream input(path, std::ios::binary);
    Require(input.is_open(), std::string("Cannot open ") + path);
    const std::vector<uint8_t> bytes{std::istreambuf_iterator<char>(input),
                                     std::istreambuf_iterator<char>()};
    art::ArtDexFileLoader loader(bytes.data(), bytes.size(), path);
    std::string error;
    art::MemMap::Init();
    std::vector<std::unique_ptr<const art::DexFile>> dexes;
    const bool opened = loader.Open(/*verify=*/true, /*verify_checksum=*/true, &error, &dexes);
    Require(opened && !dexes.empty(), error);
    std::map<std::string_view, Counts> classes;
    Counts total;
    size_t method_ids = 0;
    for (const auto& dex : dexes) {
        method_ids += dex->NumMethodIds();
        for (const art::ClassAccessor cls : dex->GetClasses()) {
            auto& count = classes[cls.GetDescriptorView()];
            for (const auto& method : cls.GetMethods()) {
                ++count.methods;
                const auto code = method.GetInstructionsAndData();
                if (!code.HasCodeItem()) {
                    continue;
                }
                size_t offset = 0;
                for (auto insn = code.begin(); insn != code.end(); ++insn) {
                    Require(insn.DexPc() == offset, "Noncontiguous DEX instruction offsets");
                    offset += insn->SizeInCodeUnits();
                    if (insn->Opcode() != art::Instruction::NOP || insn->VRegA_10x() == 0) {
                        ++count.instructions;
                    }
                }
                Require(offset == code.InsnsSizeInCodeUnits(), "DEX instruction sizes disagree");
            }
            total.methods += count.methods;
            total.instructions += count.instructions;
        }
    }
    std::cout << "ART verified " << path << " with 0 errors, " << bytes.size()
              << " bytes in " << dexes.size() << " DEX files, " << classes.size() << " classes, "
              << total.methods << " defined methods, " << method_ids << " method IDs, "
              << total.instructions << " instructions\n";
    for (const auto& [descriptor, minimum] : minimums) {
        const auto it = classes.find(descriptor);
        Require(it != classes.end() && it->second.methods >= minimum,
                "Missing upstream class or methods for " + std::string(descriptor));
        const auto [methods, instructions] = it->second;
        std::cout << "  " << descriptor << ' ' << methods << " methods, "
                  << instructions << " instructions\n";
    }
}

jlong FixtureTime(JNIEnv*, jclass) {
    return 100'000'000;
}

void Dispatch(Vm& vm) {
    Register(vm, "android/os/SystemClock",
             Method<FixtureTime>(vm, "elapsedRealtimeNanos", "()J"));
    Require(vm.CallStatic("Lorg/wasmandroid/test/FrameworkProbe;", "dispatchMessages", "()I").i()
                == 2134, "Looper dispatch order or quitSafely failed");
    Require(vm.GetMethodStats("Landroid/os/Looper;", "loop", "()V").interpreted == 1,
            "The interpreter did not run Looper.loop");
    Require(vm.GetInstanceMethodStats("Landroid/os/MessageQueue;", "next", "(J)Landroid/os/Message;").interpreted >= 4,
            "The interpreter did not drain the managed MessageQueue");
    std::cout << "Executed upstream Looper, Handler and MessageQueue, delivered 2, 1, 3, 4\n";
}

template <typename T>
T ReadRecord(const uint8_t* bytes, size_t size, size_t offset) {
    Require(offset <= size && size - offset >= sizeof(T), "Truncated SurfaceFlinger record");
    T value{};
    std::memcpy(&value, bytes + offset, sizeof(T));
    return value;
}

template <class Draw>
auto RecordCanvas(Vm& vm, wa_sf_t* surface, Draw&& draw) {
    auto& state = *wa::ui_jni::detail::GetState(vm.JniEnv());
    Require(state.Begin({.viewport_w = 16, .viewport_h = 16, .density_dpi = 160}) == WA_SF_OK,
            "Cannot start the graphics test frame");
    const wa_sf_layer_desc_t layer{.layer_id = 1, .width = 16, .height = 16,
        .scale_x = 1, .scale_y = 1, .alpha = 1, .flags = WA_SF_VISIBLE,
        .surface_kind = WA_SF_SURFACE_DISPLAY_LIST};
    Require(wa_sf_set_layer(surface, &layer) == WA_SF_OK, "Cannot set up the graphics test layer");
    state.canvas = wa_canvas_begin(surface, layer.layer_id);
    Require(state.canvas != nullptr, "Cannot open the graphics test display list");
    ScopedHandleScope scope(vm);
    const auto canvas = scope.Hold(vm.NewObject("Landroid/graphics/Canvas;", "(III)V",
        std::array{Value::Int(16), Value::Int(16), Value::Int(160)}));
    draw(canvas, scope);
    Require(state.result == WA_SF_OK && wa_canvas_end(state.canvas) == WA_SF_OK,
            "Cannot record the graphics test display list");
    state.canvas = nullptr;
    Require(state.Commit() == WA_SF_OK, "Cannot publish the graphics test display list");
    const auto release = [surface](const wa_sf_frame_packet_t* frame) { wa_sf_frame_release(surface, frame); };
    return std::unique_ptr<const wa_sf_frame_packet_t, decltype(release)>(wa_sf_frame_acquire(surface), release);
}

void Draw(Vm& vm, uint32_t argb) {
    const std::unique_ptr<wa_sf_t, decltype(&wa_sf_destroy)> surface(wa_sf_create(), wa_sf_destroy);
    Require(surface != nullptr, "Cannot create a SurfaceFlinger scene");
    wa::ui_jni::UiBridge bridge;
    bridge.RegisterNatives(vm);
    bridge.BindSurfaceFlinger(surface.get(), 1);
    const auto frame = RecordCanvas(vm, surface.get(), [&](auto canvas, ScopedHandleScope& scope) {
        const auto svg = scope.Hold(vm.NewString("M1,2 L3,2 L3,6 Z"));
        const auto parsed = scope.Hold(vm.CallStatic("Landroid/util/PathParser;", "createPathFromPathData",
            "(Ljava/lang/String;)Landroid/graphics/Path;", std::array{Value::Ref(svg)}));
        Require(parsed.ref() && !vm.CallVirtual(parsed.ref(), "isEmpty", "()Z").i(),
                "The UI JNI did not parse path data");
        constexpr auto probe = "Lorg/wasmandroid/test/FrameworkProbe;";
        const auto path = scope.Hold(vm.CallStatic(probe, "translatedPath", "()Landroid/graphics/Path;"));
        vm.CallVirtual(canvas, "drawARGB", "(IIII)V",
            std::array{Value::Int(0xff), Value::Int(0x24), Value::Int(0x31), Value::Int(0x47)});
        const auto paint = scope.Hold(vm.NewObject("Landroid/graphics/Paint;"));
        vm.CallVirtual(paint, "setColor", "(I)V", std::array{Value::Bits(argb)});
        vm.CallVirtual(canvas, "drawPath", "(Landroid/graphics/Path;Landroid/graphics/Paint;)V",
                       std::array{path, Value::Ref(paint)});
        vm.CallStatic(probe, "drawPrimitives", "(Landroid/graphics/Canvas;Landroid/graphics/Paint;)V",
                      std::array{Value::Ref(canvas), Value::Ref(paint)});
    });
    Require(frame && frame->layer_count == 1 && frame->viewport_w == 16,
            "Unexpected SurfaceFlinger frame metadata");
    const auto* entry = wa_sf_frame_layers(frame.get());
    Require(entry && entry->desc.layer_id == 1, "Unexpected SurfaceFlinger layer");
    const uint8_t* list = wa_sf_frame_list(frame.get(), entry);
    Require(list != nullptr, "Missing SurfaceFlinger display list");
    const auto background = ReadRecord<wa_canvas_record_t>(list, entry->list_size, 0);
    Require(background.opcode == WA_CANVAS_DRAW_COLOR
                && background.byte_size == sizeof(background) + sizeof(uint32_t)
                && ReadRecord<uint32_t>(list, entry->list_size, sizeof(background)) == 0xff243147,
            "Upstream Canvas lost the background color");
    list += background.byte_size;
    const size_t remaining = entry->list_size - background.byte_size;
    const auto record = ReadRecord<wa_canvas_record_t>(list, remaining, 0);
    Require(record.opcode == WA_CANVAS_DRAW_PATH && record.byte_size <= remaining
                && record.byte_size >= sizeof(record) + sizeof(wa_canvas_path_t) + sizeof(uint32_t),
            "The frame does not contain the path after the background");
    const auto header = ReadRecord<wa_canvas_path_t>(list, record.byte_size, sizeof(record));
    Require(header.paint.argb == argb && header.verb_count == 4 && header.fill_rule == WA_PATH_NONZERO,
            "The path record lost drawing state");
    const size_t point_start = sizeof(record) + sizeof(header);
    const std::array coordinates{wa_canvas_xy_t{6, 9}, wa_canvas_xy_t{8, 9}, wa_canvas_xy_t{8, 13}};
    for (size_t index = 0; index < coordinates.size(); ++index) {
        const size_t offset = point_start + index * (sizeof(uint32_t) + sizeof(wa_canvas_xy_t));
        const auto command = ReadRecord<uint32_t>(list, record.byte_size, offset);
        const auto xy = ReadRecord<wa_canvas_xy_t>(list, record.byte_size, offset + sizeof(command));
        Require(command == (index == 0 ? WA_PATH_MOVE : WA_PATH_LINE)
                    && xy.x == coordinates[index].x && xy.y == coordinates[index].y,
                "The frame lost an upstream Path vertex or its Matrix translation");
    }
    Require(ReadRecord<uint32_t>(list, record.byte_size, record.byte_size - sizeof(uint32_t))
                == WA_PATH_CLOSE, "The path did not close");
    size_t offset = record.byte_size;
    const auto round = ReadRecord<wa_canvas_record_t>(list, remaining, offset);
    Require(round.opcode == WA_CANVAS_DRAW_ROUND_RECT
                && round.byte_size == sizeof(round) + sizeof(wa_canvas_round_draw_t),
            "Missing round rect record");
    const auto shape = ReadRecord<wa_canvas_round_draw_t>(list, remaining, offset + sizeof(round));
    Require(shape.shape.rect.l == 1 && shape.shape.rect.t == 2
                && shape.shape.rect.r == 14 && shape.shape.rect.b == 15
                && shape.shape.rx == 2 && shape.shape.ry == 3 && shape.paint.argb == argb,
            "The round rect record lost geometry or paint state");
    offset += round.byte_size;

    const auto text = ReadRecord<wa_canvas_record_t>(list, remaining, offset);
    Require(text.opcode == WA_CANVAS_DRAW_TEXT && text.byte_size <= remaining - offset,
            "Missing text record");
    const auto run = ReadRecord<wa_canvas_text_t>(list + offset, text.byte_size, sizeof(text));
    Require(run.x == 2 && run.y == 10 && run.font_size == 8 && run.argb == argb
                && run.utf8_len == 4 && run.utf8_offset <= text.byte_size
                && run.utf8_len <= text.byte_size - run.utf8_offset
                && std::memcmp(list + offset + run.utf8_offset, "AOSP", 4) == 0,
            "The text record lost its content, paint state or baseline");
    offset += text.byte_size;

    const auto bitmap = ReadRecord<wa_canvas_record_t>(list, remaining, offset);
    Require(bitmap.opcode == WA_CANVAS_DRAW_BITMAP && bitmap.byte_size == remaining - offset
                && bitmap.byte_size == sizeof(bitmap) + sizeof(wa_canvas_bitmap_t),
            "Missing bitmap record");
    const auto blit = ReadRecord<wa_canvas_bitmap_t>(list, remaining, offset + sizeof(bitmap));
    Require(blit.bitmap_id != 0 && blit.src.r == 2 && blit.src.b == 2
                && blit.dst.l == 8 && blit.dst.t == 9 && blit.dst.r == 10 && blit.dst.b == 11,
            "The bitmap record lost the source and destination geometry");
    auto* store = wa_sf_bitmaps(surface.get());
    const auto release_bitmap = [store](const wa_bitmap_view_t* image) { wa_bitmap_release(store, image); };
    const std::unique_ptr<const wa_bitmap_view_t, decltype(release_bitmap)> image(
        wa_bitmap_acquire(store, blit.bitmap_id), release_bitmap);
    constexpr std::array<uint8_t, 16> expected{
        0x12, 0x34, 0x56, 0xff, 0x32, 0x63, 0x94, 0x80, 0x65, 0x43, 0x21, 0xff, 0x10, 0x20, 0x30, 0xff};
    Require(image && image->byte_size == expected.size()
                && std::memcmp(wa_bitmap_pixels(image.get()), expected.data(), expected.size()) == 0,
            "The bitmap upload lost pixels, stride or alpha");
    std::cout << "Executed upstream Canvas, Matrix, Path and Paint with verified path, round rect, text and bitmap records\n";
}

void Execute(Vm& vm) {
    ScopedHandleScope scope(vm);
    constexpr auto rect_type = "Landroid/graphics/Rect;";
    const auto rect = scope.Hold(vm.NewObject(rect_type, "(IIII)V",
        std::array{Value::Int(0), Value::Int(0), Value::Int(20), Value::Int(30)}));
    Require(vm.CallVirtual(rect, "intersect", "(IIII)Z",
        std::array{Value::Int(5), Value::Int(7), Value::Int(25), Value::Int(20)}).i(),
        "Rect intersection failed");
    Require(vm.CallVirtual(rect, "width", "()I").i() == 15
            && vm.CallVirtual(rect, "height", "()I").i() == 13
            && vm.ReadField(rect, "left", "I").i() == 5
            && vm.ReadField(rect, "top", "I").i() == 7, "Incorrect Rect intersection");
    const auto out = scope.Hold(vm.NewObject(rect_type));
    vm.CallStatic("Landroid/view/Gravity;", "apply", "(IIILandroid/graphics/Rect;Landroid/graphics/Rect;)V",
        std::array{Value::Int(17), Value::Int(3), Value::Int(5), Value::Ref(rect), Value::Ref(out)});
    Require(vm.ReadField(out, "left", "I").i() == 11 && vm.ReadField(out, "top", "I").i() == 11,
            "Gravity.CENTER did not position the child in the intersection");

    constexpr auto component_type = "Landroid/content/ComponentName;";
    const auto flattened = scope.Hold(vm.NewString("org.example/.Home"));
    const auto component = scope.Hold(vm.CallStatic(component_type, "unflattenFromString",
        "(Ljava/lang/String;)Landroid/content/ComponentName;", std::array{Value::Ref(flattened)}));
    Require(component.ref() != nullptr && vm.StringUtf8(vm.CallVirtual(component.ref(), "getClassName",
        "()Ljava/lang/String;").ref()) == "org.example.Home", "ComponentName unflatten failed");
    Require(vm.StringUtf8(vm.CallVirtual(component.ref(), "flattenToShortString",
        "()Ljava/lang/String;").ref()) == "org.example/.Home", "ComponentName roundtrip failed");

    const auto argb = vm.CallStatic("Landroid/graphics/Color;", "argb", "(IIII)I",
        std::array{Value::Int(0x99), Value::Int(0x12), Value::Int(0x34), Value::Int(0x56)});
    Require(static_cast<uint32_t>(argb.i()) == 0x99123456, "Color.argb channel packing failed");
    std::cout << "Executed upstream Rect, Gravity, ComponentName and Color\n";

    const auto bundle = scope.Hold(vm.NewObject("Landroid/os/Bundle;"));
    const auto key = scope.Hold(vm.NewString("component"));
    vm.CallVirtual(bundle, "putString", "(Ljava/lang/String;Ljava/lang/String;)V",
                   std::array{Value::Ref(key), Value::Ref(flattened)});
    const auto copy = scope.Hold(vm.NewObject("Landroid/os/Bundle;", "(Landroid/os/Bundle;)V",
                                               std::array{Value::Ref(bundle)}));
    Require(vm.CallVirtual(copy, "size", "()I").i() == 1
                && vm.StringUtf8(vm.CallVirtual(copy, "getString", "(Ljava/lang/String;)Ljava/lang/String;",
                                               std::array{Value::Ref(key)}).ref()) == "org.example/.Home",
            "Bundle did not preserve the component string across a copy");
    std::cout << "Executed upstream Bundle typed put, copy and get\n";

    const auto keysets = scope.Hold(vm.NewObject("Lcom/android/server/pm/PackageKeySetData;"));
    const auto alias = scope.Hold(vm.NewString("verified"));
    vm.CallVirtual(keysets, "addDefinedKeySet", "(JLjava/lang/String;)V",
                   std::array{Value::Long(41), Value::Ref(alias)});
    vm.CallVirtual(keysets, "addUpgradeKeySet", "(Ljava/lang/String;)V",
                   std::array{Value::Ref(alias)});
    Require(vm.CallVirtual(keysets, "isUsingUpgradeKeySets", "()Z").i(),
            "Package Manager did not recognize an upgrade keyset");
    vm.CallVirtual(keysets, "removeAllUpgradeKeySets", "()V");
    Require(!vm.CallVirtual(keysets, "isUsingUpgradeKeySets", "()Z").i(),
            "Package Manager did not clear the upgrade keysets");
    std::cout << "Executed upstream PackageKeySetData alias and upgrade-keyset operations\n";
    Require(vm.CallStatic("Lorg/wasmandroid/test/FrameworkProbe;", "indexFilters", "()I").i() == 0,
            "IntentResolver indexing, MIME matching or filter removal failed");
    std::cout << "Executed upstream IntentResolver and IntentFilter MIME matching\n";

    Dispatch(vm);
    Draw(vm, static_cast<uint32_t>(argb.i()));
}

void VerifyCanvasRaster(Vm& vm) {
    constexpr auto probe = "Lorg/wasmandroid/test/CanvasProbe;";
    const std::unique_ptr<wa_sf_t, decltype(&wa_sf_destroy)> surface(wa_sf_create(), wa_sf_destroy);
    Require(surface != nullptr, "Cannot create the graphics test scene");
    wa::ui_jni::UiBridge bridge;
    bridge.RegisterNatives(vm);
    bridge.BindSurfaceFlinger(surface.get(), 1);
    vm.CallStatic(probe, "offscreenText", "()V");
    vm.CallStatic(probe, "colorMatrix", "()V");
    vm.CallStatic(probe, "drawFilter", "()V");
    vm.CallStatic(probe, "lightingColorFilter", "()V");
    vm.CallStatic(probe, "pathEffects", "()V");
    vm.CallStatic(probe, "stampedPaths", "()V");
    vm.CallStatic(probe, "tableMask", "()V");
    vm.CallStatic(probe, "embossMask", "()V");
    vm.CallStatic(probe, "movieFrames", "()V");
    vm.CallStatic(probe, "yuvJpeg", "()V");
    vm.CallStatic(probe, "yuvJpegR", "()V");
    vm.CallStatic(probe, "gaussianBlur", "()V");
    vm.CallStatic(probe, "bitmapRegions", "()V");
    vm.CallStatic(probe, "cameraProjection", "()V");
    // Exercise the addressed VMRuntime array on Wasm and the JNI array on the host.
#ifdef __EMSCRIPTEN__
    vm.SetSystemProperty("java.vm.name", "Dalvik");
#endif
    vm.CallStatic(probe, "pathIterator", "()V");

    {
        const auto movie = RecordCanvas(vm, surface.get(), [&](auto canvas, ScopedHandleScope&) {
            vm.CallStatic(probe, "recordMovie", "(Landroid/graphics/Canvas;)V", std::array{Value::Ref(canvas)});
        });
        Require(movie && movie->layer_count == 1, "Missing the Movie display-list layer");
        const auto* layer = wa_sf_frame_layers(movie.get());
        const auto* records = wa_sf_frame_list(movie.get(), layer);
        Require(records != nullptr, "Missing the recorded Movie frames");
        auto* store = wa_sf_bitmaps(surface.get());
        const auto release_bitmap = [store](const wa_bitmap_view_t* image) { wa_bitmap_release(store, image); };
        size_t frames = 0;
        for (size_t offset = 0; offset < layer->list_size;) {
            const auto header = ReadRecord<wa_canvas_record_t>(records, layer->list_size, offset);
            Require(header.byte_size >= sizeof(header) && header.byte_size <= layer->list_size - offset,
                    "Invalid Movie display-list record");
            if (header.opcode == WA_CANVAS_DRAW_BITMAP) {
                const auto draw = ReadRecord<wa_canvas_bitmap_t>(records + offset, header.byte_size, sizeof(header));
                const std::unique_ptr<const wa_bitmap_view_t, decltype(release_bitmap)> image(
                    wa_bitmap_acquire(store, draw.bitmap_id), release_bitmap);
                Require(frames < 2 && image && image->width == 3 && image->height == 2 &&
                        draw.dst.l == (frames == 0 ? 1 : 7) && draw.dst.t == 1, "Movie frame geometry");
                const std::array<uint8_t, 4> expected = frames == 0 ? std::array<uint8_t, 4>{255, 0, 0, 255}
                                                                   : std::array<uint8_t, 4>{0, 0, 255, 255};
                Require(std::memcmp(wa_bitmap_pixels(image.get()), expected.data(), expected.size()) == 0,
                        "Display list must preserve the Movie frame active when drawn");
                ++frames;
            }
            offset += header.byte_size;
        }
        Require(frames == 2, "Movie must record both frames");
    }

    auto frame = RecordCanvas(vm, surface.get(), [&](auto canvas, ScopedHandleScope&) {
        vm.CallStatic(probe, "recordColorMatrix", "(Landroid/graphics/Canvas;)V", std::array{Value::Ref(canvas)});
    });
    Require(frame && frame->layer_count == 1, "Missing the color matrix display-list layer");
    const auto* entry = wa_sf_frame_layers(frame.get());
    const auto* list = wa_sf_frame_list(frame.get(), entry);
    Require(list != nullptr, "Missing the color matrix display list");
    const auto size = entry->list_size;
    size_t rects = 0, texts = 0, bitmaps = 0;
    for (size_t offset = 0; offset < size;) {
        const auto header = ReadRecord<wa_canvas_record_t>(list, size, offset);
        Require(header.byte_size >= sizeof(header) && header.byte_size <= size - offset, "Invalid graphics record");
        const auto* record = list + offset;
        if (header.opcode == WA_CANVAS_DRAW_RECT) {
            const auto rect = ReadRecord<wa_canvas_rect_draw_t>(record, header.byte_size, sizeof(header));
            Require(rect.paint.argb == (rects++ == 0 ? 0xc6ff00ae : 0xff3264c8),
                    "Recorded shape color did not reflect the matrix at draw time");
        } else if (header.opcode == WA_CANVAS_DRAW_TEXT) {
            const auto text = ReadRecord<wa_canvas_text_t>(record, header.byte_size, sizeof(header));
            Require(text.argb == 0xc6ff00ae, "Recorded text lost its filtered color");
            ++texts;
        } else if (header.opcode == WA_CANVAS_DRAW_BITMAP) {
            const auto bitmap = ReadRecord<wa_canvas_bitmap_t>(record, header.byte_size, sizeof(header));
            auto* store = wa_sf_bitmaps(surface.get());
            const auto release_bitmap = [store](const wa_bitmap_view_t* bitmap) { wa_bitmap_release(store, bitmap); };
            const std::unique_ptr<const wa_bitmap_view_t, decltype(release_bitmap)> image(
                wa_bitmap_acquire(store, bitmap.bitmap_id), release_bitmap);
            Require(image && bitmap.dst.l <= 6 && bitmap.dst.r > 6 && bitmap.dst.t <= 1 && bitmap.dst.b > 1,
                    "Missing the recorded color matrix bitmap");
            const auto x = static_cast<size_t>(6 - bitmap.dst.l);
            const auto y = static_cast<size_t>(1 - bitmap.dst.t);
            const std::array<uint8_t, 4> expected{255, 0, 110, 134};
            Require(x < image->width && y < image->height &&
                    std::memcmp(wa_bitmap_pixels(image.get()) + y * image->stride + x * 4,
                                expected.data(), expected.size()) == 0,
                    "Recorded bitmap pixels lost the color matrix transformation");
            ++bitmaps;
        }
        offset += header.byte_size;
    }
    Require(rects == 2 && texts == 1 && bitmaps == 1, "Color matrix recording dropped a draw operation");
    frame.reset();

    const auto effects = RecordCanvas(vm, surface.get(), [&](auto canvas, ScopedHandleScope&) {
        vm.CallStatic(probe, "recordEffects", "(Landroid/graphics/Canvas;)V", std::array{Value::Ref(canvas)});
    });
    Require(effects && effects->layer_count == 1, "Missing the effects display-list layer");
    const auto* layer = wa_sf_frame_layers(effects.get());
    const auto* records = wa_sf_frame_list(effects.get(), layer);
    Require(records != nullptr, "Missing the effects display list");
    size_t lighting_rects = 0, lighting_bitmaps = 0, rounded_paths = 0;
    for (size_t offset = 0; offset < layer->list_size;) {
        const auto header = ReadRecord<wa_canvas_record_t>(records, layer->list_size, offset);
        Require(header.byte_size >= sizeof(header) && header.byte_size <= layer->list_size - offset,
                "Invalid recorded effect");
        const auto* record = records + offset;
        if (header.opcode == WA_CANVAS_DRAW_RECT) {
            const auto rect = ReadRecord<wa_canvas_rect_draw_t>(record, header.byte_size, sizeof(header));
            Require(rect.paint.argb == (lighting_rects++ == 0 ? 0x801c42ff : 0x80016666),
                    "Lighting parameters were not captured at draw time");
        } else if (header.opcode == WA_CANVAS_DRAW_BITMAP) {
            const auto bitmap = ReadRecord<wa_canvas_bitmap_t>(record, header.byte_size, sizeof(header));
            auto* store = wa_sf_bitmaps(surface.get());
            const auto release_bitmap = [store](const wa_bitmap_view_t* bitmap) { wa_bitmap_release(store, bitmap); };
            const std::unique_ptr<const wa_bitmap_view_t, decltype(release_bitmap)> image(
                wa_bitmap_acquire(store, bitmap.bitmap_id), release_bitmap);
            Require(image && bitmap.dst.l <= 3 && bitmap.dst.r > 3 && bitmap.dst.t <= 1 && bitmap.dst.b > 1,
                    "Missing the recorded lighting bitmap");
            const auto x = static_cast<size_t>(3 - bitmap.dst.l);
            const auto y = static_cast<size_t>(1 - bitmap.dst.t);
            const std::array<uint8_t, 4> expected{28, 66, 255, 128};
            Require(x < image->width && y < image->height &&
                    std::memcmp(wa_bitmap_pixels(image.get()) + y * image->stride + x * 4,
                                expected.data(), expected.size()) == 0, "Recorded bitmap lost its lighting filter");
            ++lighting_bitmaps;
        } else if (header.opcode == WA_CANVAS_DRAW_PATH) {
            const auto path = ReadRecord<wa_canvas_path_t>(record, header.byte_size, sizeof(header));
            Require(path.verb_count >= 9, "Recorded rounded rectangle lost its corner segments");
            ++rounded_paths;
        }
        offset += header.byte_size;
    }
    Require(lighting_rects == 2 && lighting_bitmaps == 1 && rounded_paths == 1,
            "The display list dropped an effects draw operation");

    const auto stamped = RecordCanvas(vm, surface.get(), [&](auto canvas, ScopedHandleScope&) {
        vm.CallStatic(probe, "recordStamps", "(Landroid/graphics/Canvas;)V", std::array{Value::Ref(canvas)});
    });
    Require(stamped && stamped->layer_count == 1, "Missing the stamped and perturbed paths");
    const auto* stamped_layer = wa_sf_frame_layers(stamped.get());
    const auto* stamped_records = wa_sf_frame_list(stamped.get(), stamped_layer);
    Require(stamped_records != nullptr, "Missing the path-effect display list");
    size_t jittered_paths = 0, stamped_paths = 0;
    for (size_t offset = 0; offset < stamped_layer->list_size;) {
        const auto header = ReadRecord<wa_canvas_record_t>(stamped_records, stamped_layer->list_size, offset);
        Require(header.byte_size >= sizeof(header) && header.byte_size <= stamped_layer->list_size - offset,
                "Invalid stamped path record");
        if (header.opcode == WA_CANVAS_DRAW_PATH) {
            const auto* record = stamped_records + offset;
            const auto path = ReadRecord<wa_canvas_path_t>(record, header.byte_size, sizeof(header));
            size_t verb_at = sizeof(header) + sizeof(path);
            size_t moves = 0;
            bool jittered = false;
            for (size_t i = 0; i < path.verb_count; ++i) {
                const auto command = ReadRecord<uint32_t>(record, header.byte_size, verb_at);
                constexpr std::array coordinates{0, 2, 2, 4, 6, 0};
                Require(command >= WA_PATH_MOVE && command <= WA_PATH_CLOSE, "Invalid path command");
                verb_at += sizeof(command);
                if (coordinates[command] >= 2) {
                    const auto point = ReadRecord<wa_canvas_xy_t>(record, header.byte_size, verb_at);
                    jittered |= std::abs(point.y - 10) > 1;
                    if (command == WA_PATH_MOVE && path.paint.argb == 0xff7a2cb5) {
                        Require(point.x == 4 + 10 * moves && point.y == 20, "Incorrect recorded stamp placement");
                        ++moves;
                    }
                }
                verb_at += coordinates[command] * sizeof(float);
            }
            if (path.paint.argb == 0xff2e76b5) {
                Require(path.paint.style == WA_PAINT_STROKE && path.verb_count >= 12 && jittered,
                        "Recorded sum lost its perturbed stroke");
                ++jittered_paths;
            } else if (path.paint.argb == 0xff7a2cb5) {
                Require(path.paint.style == WA_PAINT_FILL && path.verb_count == 15 && moves == 3,
                        "Recorded stamps are filled copies of the stamp geometry");
                ++stamped_paths;
            }
        }
        offset += header.byte_size;
    }
    Require(jittered_paths == 1 && stamped_paths == 1, "Recorded path effects dropped a draw operation");
    std::cout << "Verified JPEG decoding, Gaussian blur, alpha tables and bitmap and recorded path effects\n";
}

void ReadFrameworkResources(Vm& vm, const char* framework_res) {
    auto* env = vm.JniEnv();
    Require(env->PushLocalFrame(32) == JNI_OK, "Cannot allocate a resource JNI frame");
    for (auto register_natives : {android::register_android_content_StringBlock,
                                 android::register_android_content_XmlBlock,
                                 android::register_android_content_res_ApkAssets}) {
        Require(register_natives(env) == JNI_OK, "Cannot register upstream resource JNI");
    }
    env->PopLocalFrame(nullptr);

    ScopedHandleScope scope(vm);
    constexpr auto apk_type = "Landroid/content/res/ApkAssets;";
    constexpr auto inflater_type = "Landroid/view/LayoutInflater;";
    constexpr auto scan_layout = "(Lorg/xmlpull/v1/XmlPullParser;)V";
    constexpr auto load_apk = "(Ljava/lang/String;)Landroid/content/res/ApkAssets;";
    constexpr auto open_xml = "(Ljava/lang/String;)Landroid/content/res/XmlResourceParser;";
    const auto path = scope.Hold(Value::Ref(vm.NewString(framework_res)));
    const auto assets = scope.Hold(vm.CallStatic(apk_type, "loadFromPath", load_apk, std::array{path}));
    Require(vm.StringUtf8(vm.CallVirtual(assets.ref(), "getAssetPath", "()Ljava/lang/String;").ref())
                == framework_res, "ApkAssets loaded an unexpected file");
    const auto layout = scope.Hold(Value::Ref(vm.NewString("res/layout/simple_list_item_1.xml")));
    const auto parser = scope.Hold(vm.CallVirtual(assets.ref(), "openXml", open_xml, std::array{layout}));
    const std::array parser_args{parser};
    vm.CallStatic(inflater_type, "advanceToRootNode", scan_layout, parser_args);
    Require(vm.CallStatic("Lorg/wasmandroid/test/FrameworkProbe;", "checkLayoutAttributes",
                          "(Landroid/content/res/XmlResourceParser;)Z", parser_args).i(),
            "The framework binary layout disagrees with its generated resource IDs");
    vm.CallStatic(inflater_type, "consumeChildElements", scan_layout, parser_args);
    Require(vm.CallVirtual(parser.ref(), "getEventType", "()I").i() == 3 // END_TAG
                && vm.CallVirtual(parser.ref(), "next", "()I").i() == 1, // END_DOCUMENT
            "LayoutInflater did not consume the complete layout element");
    vm.CallVirtual(parser.ref(), "close", "()V");
    vm.CallVirtual(assets.ref(), "close", "()V");
    Require(vm.GetMethodStats(apk_type, "loadFromPath", load_apk).interpreted == 1
            && vm.GetMethodStats(inflater_type, "advanceToRootNode", scan_layout).interpreted == 1
            && vm.GetMethodStats(inflater_type, "consumeChildElements", scan_layout).interpreted == 1
            && vm.NativeCalls(apk_type) >= 4
            && vm.NativeCalls("Landroid/content/res/XmlBlock;") >= 4
            && vm.NativeCalls("Landroid/content/res/StringBlock;") > 0,
            "The framework layout did not use upstream resource JNI and Java bytecode");
    std::cout << "Traversed upstream simple_list_item_1 binary XML with ApkAssets, XmlBlock and LayoutInflater\n";
}

}  // namespace

int main(int argc, char** argv) {
    try {
        Require(argc >= 4, "Expected mode, framework DEX and services DEX");
#ifdef __EMSCRIPTEN__
        static_assert(sizeof(void*) == 4);
#endif
        const std::string_view mode(argv[1]);
        if (mode == "verify") {
            Verify(argv[2], kFrameworkClasses);
            Verify(argv[3], kServiceClasses);
        } else if (mode == "execute" || mode == "resources" || mode == "graphics") {
            Require(argc == 6, "Expected runtime fixture inputs");
            Vm vm({.capture_exception_stack = true});
            try {
                vm.LoadDexFile(argv[2]);
                vm.LoadDexFile(argv[3]);
                vm.LoadDexFile(argv[4]);
                if (mode == "resources") {
                    ReadFrameworkResources(vm, argv[5]);
                } else {
                    vm.LoadFallbackDexFile(argv[5]);
                    if (mode == "graphics") {
                        VerifyCanvasRaster(vm);
                    } else {
                        Execute(vm);
                    }
                }
            } catch (const wa::interp::ManagedException&) {
                for (const auto& frame : vm.ExceptionStackTrace()) std::cerr << frame << '\n';
                throw std::runtime_error(vm.ExceptionSummary());
            }
        } else {
            throw std::runtime_error("Unknown mode");
        }
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
