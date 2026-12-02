#include "foreground_test.h"
#include "foreground_test_access.h"
#include "guest_audio.h"
#include "runtime_internal.h"
#include "wasmandroid/hal_gfx.h"

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <iomanip>
#include <iostream>
#include <map>
#include <memory>
#include <optional>
#include <ranges>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <vector>

namespace {

using hybrid_test::Check;
using hybrid_test::Require;
using wa::interp::Object;
using wa::interp::ScopedHandleScope;
using wa::interp::Value;
using wa::interp::Vm;

constexpr auto kPackage = "com.ss.android.ugc.aweme";
constexpr auto kSplash = "com.ss.android.ugc.aweme.splash.SplashActivity";
constexpr auto kMainActivity = "Lcom/ss/android/ugc/aweme/main/MainActivity;";
constexpr auto kFactory = "Lcom/ss/android/ugc/aweme/app/host/AwemeAppComponentFactory;";
constexpr auto kPrivacyDialog = "Lcom/ss/android/ugc/aweme/compliance/business/privacydialog/dialog/PrivacyPolicyDialogNew;";
constexpr int64_t kFrameNanos = 16'666'667;
constexpr int kStableFeedFrames = 3;
constexpr auto kCronetContext = "Lcom/ttnet/org/chromium/net/impl/CronetUrlRequestContext;";

uint64_t Metric(const std::string& state, std::string_view name) {
    const auto key = "\"" + std::string(name) + "\":";
    const auto offset = state.find(key);
    Require(offset != state.npos, "Missing foreground metric " + std::string(name));
    return std::stoull(state.substr(offset + key.size()));
}

void PrintStartup(Vm& vm) {
    const auto print_method = [&](std::string_view name, std::string_view signature) {
        const auto stats = vm.GetLinkedDeclaredMethodStats(kFactory, name, signature);
        std::cout << "Factory " << name << " entered=" << stats.invocations
                  << " returned=" << stats.returned << '\n';
    };
    print_method("instantiateClassLoader",
                 "(Ljava/lang/ClassLoader;Landroid/content/pm/ApplicationInfo;)Ljava/lang/ClassLoader;");
    print_method("instantiateApplication",
                 "(Ljava/lang/ClassLoader;Ljava/lang/String;)Landroid/app/Application;");
    print_method("instantiateProvider",
                 "(Ljava/lang/ClassLoader;Ljava/lang/String;)Landroid/content/ContentProvider;");
    print_method("instantiateActivity",
                 "(Ljava/lang/ClassLoader;Ljava/lang/String;Landroid/content/Intent;)Landroid/app/Activity;");
    for (const auto& [name, signature] : {
             std::pair{"onCreate", "(Landroid/os/Bundle;)V"}, {"onStart", "()V"}, {"onResume", "()V"}}) {
        const auto stats = vm.GetLinkedVirtualMethodStats(kMainActivity, name, signature);
        std::cout << "MainActivity " << name << " entered=" << stats.invocations
                  << " returned=" << stats.returned << '\n';
    }
    const auto privacy = vm.GetLinkedDeclaredMethodStats(kPrivacyDialog, "show", "()V");
    std::cout << "Privacy dialog show entered=" << privacy.invocations << " returned=" << privacy.returned << '\n';
    const auto cronet = vm.GetLinkedDeclaredMethodStats(kCronetContext, "onContextInitCompleted", "()V");
    std::cout << "Cronet context initialization entered=" << cronet.invocations << " returned=" << cronet.returned << '\n';
    for (const auto& image : vm.GetGuestNativeImages()) {
        std::cout << "Native image " << image.name << " base=" << image.mapped_base
                  << " JNI_OnLoad=" << image.jni_on_load << " host_calls=" << image.host_calls
                  << " callbacks=" << image.callbacks;
        if (!image.error.empty()) std::cout << " error=" << image.error;
        std::cout << '\n';
    }
}

void VerifyManifest(Vm& vm) {
    constexpr auto kResources = "Landroid/content/res/Resources;";
    constexpr auto kUiRuntime = "Landroid/app/UiRuntime;";
    ScopedHandleScope roots(vm);
    const auto location = vm.DexLocation(kMainActivity);
    auto* apk = roots.Hold(vm.NewString(location.substr(0, location.rfind('!'))));
    auto* locale = roots.Hold(vm.NewString("zh-CN"));
    auto* resources = roots.Hold(vm.CallStatic(kResources, "forApk",
        "(Ljava/lang/String;Ljava/lang/String;I)Landroid/content/res/Resources;",
        std::array{Value::Ref(apk), Value::Ref(locale), Value::Int(160)}).ref());
    const auto read_manifest = [&](const char* component) {
        auto* requested = component ? roots.Hold(vm.NewString(component)) : nullptr;
        return roots.Hold(vm.CallStatic(kUiRuntime, "readManifest",
            "(Landroid/content/res/Resources;Ljava/lang/String;Ljava/lang/String;I)Landroid/app/UiRuntime$Manifest;",
            std::array{Value::Ref(resources), Value::Ref(apk), Value::Ref(requested), Value::Int(0)}).ref());
    };
    auto* manifest = read_manifest(nullptr);
    const auto name = [&](Object* object, const char* field) {
        return vm.StringUtf8(vm.ReadField(object, field, "Ljava/lang/String;").ref());
    };
    Require(name(manifest, "activity") == kSplash &&
            name(manifest, "activityClass") == "com.ss.android.ugc.aweme.main.MainActivity" &&
            vm.ReadField(manifest, "theme", "I").i() == 0x7f1200b1, "Resolve Douyin's launcher alias and theme");
    auto* info = roots.Hold(vm.ReadField(manifest, "info", "Landroid/content/pm/ApplicationInfo;").ref());
    Require(name(info, "packageName") == kPackage &&
            name(info, "appComponentFactory") == "com.ss.android.ugc.aweme.app.host.AwemeAppComponentFactory",
            "Read the declared Douyin package and component factory");
    auto* version = roots.Hold(vm.ReadField(manifest, "packageInfo", "Landroid/content/pm/PackageInfo;").ref());
    Require(vm.CallVirtual(version, "getLongVersionCode", "()J").j() == 410301 &&
            name(version, "versionName") == "41.3.0", "Match Douyin version 41.3.0 (410301)");
    auto* handover = read_manifest(".main.HonorHandoverMainActivityAlias");
    Require(name(handover, "activityClass") == "com.ss.android.ugc.aweme.main.MainActivity" &&
            vm.ReadField(handover, "theme", "I").i() == 0x7f1200b1, "Inherit the target theme for an unthemed alias");
    try {
        read_manifest(".splash.PadIconSplashActivity");
        throw std::runtime_error("Disabled launcher alias was resolved");
    } catch (const wa::interp::ManagedException&) {
        const auto error = vm.ExceptionSummary();
        vm.ClearException();
        Require(error.find("Activity absent from manifest") != error.npos, error);
    }
    vm.CallVirtual(resources, "close", "()V");
    std::cout << "Manifest verified for Douyin 41.3.0 (410301) and its launcher alias\n";
}

void VerifyRouteMonitorConfig(Vm& vm) {
    ScopedHandleScope roots(vm);
    auto* name = roots.Hold(vm.NewString("com.ss.android.ugc.route_monitor.impl.route_in.config.RouteInMonitorConfig"));
    auto* type = roots.Hold(vm.CallStatic("Ljava/lang/Class;", "forName",
        "(Ljava/lang/String;)Ljava/lang/Class;", std::array{Value::Ref(name)}).ref());
    auto* gson = roots.Hold(vm.NewObject("Lcom/google/gson/Gson;"));
    // A returning user's cached route configuration can contain a nonempty list.
    auto* json = roots.Hold(vm.NewString("[{}]"));
    auto* config = roots.Hold(vm.CallVirtual(gson, "fromJson",
        "(Ljava/lang/String;Ljava/lang/Class;)Ljava/lang/Object;",
        std::array{Value::Ref(json), Value::Ref(type)}).ref());
    Require(config && vm.CallVirtual(config, "size", "()I").i() == 1, "Read the cached route configuration");
    auto* entry = vm.CallVirtual(config, "get", "(I)Ljava/lang/Object;", std::array{Value::Int(0)}).ref();
    Require(entry && entry->type->descriptor ==
        "Lcom/ss/android/ugc/route_monitor/impl/route_in/config/SingleRouteInMonitorConfig;",
        "Gson must restore typed entries in Douyin's cached route configuration");
}

class ScopedWorkingDirectory {
  public:
    ScopedWorkingDirectory() : previous_(std::filesystem::current_path()) {
        auto pattern = (std::filesystem::temp_directory_path() / "wa-douyin-XXXXXX").string();
        if (!mkdtemp(pattern.data())) {
            throw std::system_error(errno, std::generic_category(), "Create Douyin test directory");
        }
        directory_ = std::move(pattern);
        std::error_code error;
        std::filesystem::current_path(directory_, error);
        if (error) {
            std::error_code ignored;
            std::filesystem::remove(directory_, ignored);
            throw std::filesystem::filesystem_error("Enter Douyin test directory", directory_, error);
        }
    }

    ~ScopedWorkingDirectory() {
        std::error_code ignored;
        std::filesystem::current_path(previous_, ignored);
        std::filesystem::remove_all(directory_, ignored);
    }

    ScopedWorkingDirectory(const ScopedWorkingDirectory&) = delete;
    ScopedWorkingDirectory& operator=(const ScopedWorkingDirectory&) = delete;

  private:
    std::filesystem::path previous_, directory_;
};

struct LabelPosition {
    float x, y;
};

struct Frame {
    static constexpr int kSamples = 24;
    using Pixels = std::array<uint8_t, kSamples * kSamples * 3>;
    uint32_t sequence = 0;
    std::map<std::string, LabelPosition, std::less<>> labels;
    std::optional<Pixels> video;
};

struct Transform {
    float x, y, sx, sy;
};

Frame ReadFrame(bool sample_video = false) {
    auto* scene = wa_system_app_sf_ctx();
    const auto release = [scene](const wa_sf_frame_packet_t* frame) { wa_sf_frame_release(scene, frame); };
    const std::unique_ptr<const wa_sf_frame_packet_t, decltype(release)> packet(wa_sf_frame_acquire(scene), release);
    if (!packet) return {};
    Frame frame{.sequence = packet->sequence};
    float sampled_area = 0;
    const auto* layers = wa_sf_frame_layers(packet.get());
    for (uint32_t index = 0; index < packet->layer_count; ++index) {
        const auto& layer = layers[index];
        if (!(layer.desc.flags & WA_SF_VISIBLE) || layer.desc.alpha <= 0 ||
            layer.desc.surface_kind != WA_SF_SURFACE_DISPLAY_LIST) continue;
        const auto* list = wa_sf_frame_list(packet.get(), &layer);
        Require(list || !layer.list_size, "Missing frame display list");
        Transform transform{layer.desc.x - layer.desc.scroll_x, layer.desc.y - layer.desc.scroll_y,
                            layer.desc.scale_x, layer.desc.scale_y};
        std::vector<Transform> stack;
        for (size_t offset = 0; offset < layer.list_size;) {
            wa_canvas_record_t record{};
            const auto remaining = layer.list_size - offset;
            Require(remaining >= sizeof(record), "Truncated canvas record");
            std::memcpy(&record, list + offset, sizeof(record));
            Require(record.byte_size >= sizeof(record) && record.byte_size <= remaining, "Invalid canvas record");
            const auto* payload = list + offset + sizeof(record);
            switch (record.opcode) {
            case WA_CANVAS_SAVE:
                stack.push_back(transform);
                break;
            case WA_CANVAS_RESTORE:
                Require(!stack.empty(), "Unbalanced canvas restore");
                transform = stack.back();
                stack.pop_back();
                break;
            case WA_CANVAS_TRANSLATE:
            case WA_CANVAS_SCALE: {
                wa_canvas_xy_t xy{};
                Require(record.byte_size >= sizeof(record) + sizeof(xy), "Truncated canvas transform");
                std::memcpy(&xy, payload, sizeof(xy));
                if (record.opcode == WA_CANVAS_TRANSLATE) {
                    transform.x += transform.sx * xy.x;
                    transform.y += transform.sy * xy.y;
                } else {
                    transform.sx *= xy.x;
                    transform.sy *= xy.y;
                }
                break;
            }
            case WA_CANVAS_DRAW_BITMAP: {
                if (!sample_video) break;
                wa_canvas_bitmap_t draw;
                Require(record.byte_size >= sizeof(record) + sizeof(draw), "Truncated bitmap draw");
                std::memcpy(&draw, payload, sizeof(draw));
                const float w = (draw.dst.r - draw.dst.l) * transform.sx;
                const float h = (draw.dst.b - draw.dst.t) * transform.sy;
                const float x = transform.x + draw.dst.l * transform.sx;
                const float y = transform.y + draw.dst.t * transform.sy;
                const float cx = packet->viewport_w * .5f, cy = packet->viewport_h * .42f;
                if (draw.alpha < .9f || draw.mask != WA_MASK_RECT || w < cx || h < cy * .65f ||
                    x > cx || x + w < cx || y > cy || y + h < cy || w * h < sampled_area) break;
                auto* store = wa_sf_bitmaps(scene);
                const auto* bitmap = wa_bitmap_acquire(store, draw.bitmap_id);
                if (!bitmap) break;
                auto& sample = frame.video.emplace();
                const auto* rgba = wa_bitmap_pixels(bitmap);
                for (int row = 0; row < Frame::kSamples; ++row) {
                    const float v = (row + .5f) / Frame::kSamples;
                    const auto sy = std::clamp(int(std::lerp(draw.src.t, draw.src.b, v)), 0, int(bitmap->height) - 1);
                    for (int col = 0; col < Frame::kSamples; ++col) {
                        const float u = (col + .5f) / Frame::kSamples;
                        const auto sx = std::clamp(int(std::lerp(draw.src.l, draw.src.r, u)), 0, int(bitmap->width) - 1);
                        const auto* pixel = rgba + sy * bitmap->stride + sx * 4;
                        std::copy_n(pixel, 3, sample.begin() + (row * Frame::kSamples + col) * 3);
                    }
                }
                wa_bitmap_release(store, bitmap);
                sampled_area = w * h;
                break;
            }
            case WA_CANVAS_DRAW_TEXT: {
                wa_canvas_text_t text{};
                Require(record.byte_size >= sizeof(record) + sizeof(text), "Truncated canvas text");
                std::memcpy(&text, payload, sizeof(text));
                Require(text.utf8_offset >= sizeof(record) + sizeof(text) &&
                        text.utf8_offset <= record.byte_size &&
                        text.utf8_len <= record.byte_size - text.utf8_offset, "Invalid canvas text bounds");
                if (!text.utf8_len || !(text.argb >> 24)) break;
                const auto* bytes = reinterpret_cast<const char*>(list + offset + text.utf8_offset);
                const auto metrics = wa_canvas_measure_text(scene, bytes, text.utf8_len, text.font_size,
                                                            text.weight, text.font_face);
                const float width = text.max_width > 0 ? std::min(metrics.advance, text.max_width) : metrics.advance;
                const LabelPosition position{
                    transform.x + transform.sx * (text.x + width * (1.f - text.align) / 2.f),
                    transform.y + transform.sy * (text.y + (metrics.descent - metrics.ascent) / 2.f)};
                frame.labels.insert_or_assign(std::string(bytes, text.utf8_len), position);
                break;
            }
            default:
                break;
            }
            offset += record.byte_size;
        }
    }
    return frame;
}

double PixelDifference(const Frame::Pixels& first, const Frame::Pixels& second) {
    unsigned sum = 0;
    for (size_t i = 0; i < first.size(); ++i) sum += std::abs(int(first[i]) - int(second[i]));
    return double(sum) / first.size();
}

void PrintFrame(const Frame& frame) {
    std::cout << "Frame " << frame.sequence << " labels";
    for (const auto& [label, position] : frame.labels) {
        std::cout << ' ' << std::quoted(label) << "@(" << position.x << ',' << position.y << ')';
    }
    std::cout << '\n';
}

void Tap(LabelPosition point, int64_t nanos) {
    auto* input = wa_sf_input(wa_system_app_sf_ctx());
    for (auto action : {WA_ACTION_DOWN, WA_ACTION_UP}) {
        const wa_input_event_t event{.kind = WA_INPUT_MOTION, .action = action,
            .event_time_ms = nanos / 1e6 + 2 * action, .x = point.x, .y = point.y};
        Check(wa_input_push(input, &event), "Queue tap on rendered Douyin label");
    }
}

void Swipe(int64_t nanos, float start_y, float end_y) {
    auto* input = wa_sf_input(wa_system_app_sf_ctx());
    constexpr int steps = 8;
    for (int step = 0; step <= steps; ++step) {
        const auto action = step == 0 ? WA_ACTION_DOWN : step == steps ? WA_ACTION_UP : WA_ACTION_MOVE;
        const wa_input_event_t event{.kind = WA_INPUT_MOTION, .action = action,
            .event_time_ms = nanos / 1e6 + step * 16., .x = 240,
            .y = start_y + (end_y - start_y) * step / steps};
        Check(wa_input_push(input, &event), "Queue Douyin feed gesture");
    }
}

void PullToRefresh(int64_t nanos) {
    Swipe(nanos, 305.f, 601.f);
    std::cout << "Issued feed pull-to-refresh gesture\n";
}

std::string VerifyActivity(Vm& vm, Object* activity) {
    Require(activity->type->descriptor == kMainActivity, "Douyin launches MainActivity");
    ScopedHandleScope roots(vm);
    auto* component = roots.Hold(vm.CallVirtual(activity, "getComponentName",
        "()Landroid/content/ComponentName;").ref());
    return vm.StringUtf8(vm.CallVirtual(component, "getClassName", "()Ljava/lang/String;").ref());
}

std::string VerifyConnectivity(Vm& vm, Object* activity) {
    ScopedHandleScope roots(vm);
    auto* service = roots.Hold(vm.NewString("connectivity"));
    auto* manager = roots.Hold(vm.CallVirtual(activity, "getSystemService",
        "(Ljava/lang/String;)Ljava/lang/Object;", std::array{Value::Ref(service)}).ref());
    Require(manager, "Resolve Android's connectivity service");
    auto* network = roots.Hold(vm.CallVirtual(manager, "getActiveNetwork", "()Landroid/net/Network;").ref());
    auto* info = roots.Hold(vm.CallVirtual(manager, "getActiveNetworkInfo", "()Landroid/net/NetworkInfo;").ref());
    if (!network) {
        Require(!info, "Unavailable hosted transport reports no active network info");
        return "unavailable";
    }
    Require(info && vm.CallVirtual(info, "isConnected", "()Z").i(), "Hosted network is connected");
    auto* capabilities = roots.Hold(vm.CallVirtual(manager, "getNetworkCapabilities",
        "(Landroid/net/Network;)Landroid/net/NetworkCapabilities;", std::array{Value::Ref(network)}).ref());
    Require(capabilities, "Read hosted network capabilities");
    constexpr auto kCapabilities = "Landroid/net/NetworkCapabilities;";
    const auto has_capability = [&](const char* name) {
        const auto id = vm.ReadStaticField(kCapabilities, name, "I");
        return vm.CallVirtual(capabilities, "hasCapability", "(I)Z", std::array{id}).i();
    };
    const auto wifi = vm.ReadStaticField(kCapabilities, "TRANSPORT_WIFI", "I");
    Require(vm.CallVirtual(capabilities, "hasTransport", "(I)Z", std::array{wifi}).i() &&
            has_capability("NET_CAPABILITY_INTERNET") && has_capability("NET_CAPABILITY_VALIDATED"),
            "Hosted network reports Wi-Fi, internet and validated capabilities");
    auto* loopback = roots.Hold(vm.NewString("localhost"));
    auto* address = roots.Hold(vm.CallVirtual(network, "getByName",
        "(Ljava/lang/String;)Ljava/net/InetAddress;", std::array{Value::Ref(loopback)}).ref());
    Require(address && vm.CallVirtual(address, "isLoopbackAddress", "()Z").i(),
            "The Android default network uses the host resolver");
    auto* properties = roots.Hold(vm.CallVirtual(manager, "getLinkProperties",
        "(Landroid/net/Network;)Landroid/net/LinkProperties;", std::array{Value::Ref(network)}).ref());
    const auto count = [&](const char* method) {
        auto* list = roots.Hold(vm.CallVirtual(properties, method, "()Ljava/util/List;").ref());
        return vm.CallVirtual(list, "size", "()I").i();
    };
    Require(properties, "Read hosted link properties");
    return "connected, DNS servers=" + std::to_string(count("getDnsServers")) +
           ", routes=" + std::to_string(count("getRoutes")) + ", localhost resolved";
}

} // namespace

int main(int argc, char** argv) try {
    std::cout << std::unitbuf;
    Require(argc <= 2, "Expected an optional path to the official Douyin APK");
    const auto apk = std::filesystem::absolute(argc == 2 ? argv[1] : WA_DOUYIN_APK);
    if (!std::filesystem::exists(apk)) {
        Require(argc == 1, "Douyin APK is missing at " + apk.string());
        std::cout << "Douyin APK is absent\n";
        return 0;
    }
    const ScopedWorkingDirectory working_directory;
    hybrid_test::Foreground foreground(WA_DOUYIN_FRAMEWORK, WA_DOUYIN_FALLBACK, WA_DOUYIN_RESOURCES, "zh-CN");
    Check(wa::system::RunForegroundVmProbe([](Vm& vm) {
        vm.SetGuestLibraryObserver([](std::string_view name) {
            std::cout << "Native library request " << name << '\n';
        });
    }), "Observe Java native library requests");
    const auto status = foreground.Boot(apk);
    const auto boot_error = status < 0 ? hybrid_test::LastError() : std::string{};
    auto state = hybrid_test::State();
    std::cout << "Cold boot status=" << status << ' ' << state << '\n';
    Require(Metric(state, "dexFiles") == 54 && Metric(state, "dexClasses") == 570034 &&
            state.contains("\"launchActivity\":\"com.ss.android.ugc.aweme.splash.SplashActivity\""),
            "Match Douyin launcher and 54 DEX files with 570,034 class definitions");
    if (status < 0) {
        std::cerr << boot_error << '\n';
        if (const auto frame = ReadFrame(); frame.sequence) PrintFrame(frame);
        Check(wa::system::RunForegroundVmProbe(PrintStartup), "Inspect interrupted startup");
        Check(wa::system::RunForegroundVmProbe(VerifyManifest), "Verify manifest after interrupted startup");
        return 1;
    }
    Check(wa::system::RunForegroundVmProbe(VerifyManifest), "Verify manifest");
    Check(wa::system::RunForegroundVmProbe(VerifyRouteMonitorConfig), "Deserialize cached route configuration");
    Require(Metric(state, "attachBaseContextReturns") == 1 && Metric(state, "providersCreated") > 0 &&
            Metric(state, "applicationCreateReturns") == 1 && Metric(state, "onCreateCalls") == 1 &&
            Metric(state, "onStartCalls") == 1 && Metric(state, "onResumeCalls") == 1,
            "Complete Application attach, providers, Application onCreate and MainActivity lifecycle");
    Require(Metric(state, "nativeLibraries") > 0 && Metric(state, "nativeLoadReturns") > 0 &&
            state.contains("\"nativeAbi\":\"arm64-v8a\""), "Execute Douyin's ARM64 native libraries");
    std::array<char, 128> component{};
    Check(wa::system::RunForegroundProbe(VerifyActivity, component.data(), component.size()), "Inspect launched activity");
    Require(std::string_view(component.data()) == kSplash, "Preserve the launcher alias in the activity component");
    std::cout << "Launcher alias " << component.data() << " instantiated MainActivity\n";
    std::array<char, 128> connectivity{};
    Check(wa::system::RunForegroundProbe(VerifyConnectivity, connectivity.data(), connectivity.size()),
          "Verify default Android network");
    std::cout << "Hosted connectivity " << connectivity.data() << '\n';

    bool consent_tapped = false;
    int stable_feed_frames = 0;
    const bool observe_live = std::getenv("WA_DOUYIN_LIVE") != nullptr;
    using Clock = std::chrono::steady_clock;
    const auto start = Clock::now();
    Clock::duration longest_tick{};
    const auto frame_time = [&] {
        return std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - start).count();
    };
    auto deadline = start + std::chrono::seconds(observe_live ? 190 : 45);
    auto next_refresh = Clock::time_point::min();
    unsigned live_refreshes = 0;
    std::string first_author;
    std::string observed_author;
    std::optional<Frame::Pixels> initial_pixels;
    uint64_t pcm_frames = 0, initial_pcm_frames = 0;
    bool second_video = false;
    Frame frame;
    for (int tick = 0; Clock::now() < deadline; ++tick) {
        auto next = ReadFrame(observe_live);
        if (next.sequence != frame.sequence) {
            const bool labels_changed = !std::ranges::equal(frame.labels | std::views::keys,
                                                            next.labels | std::views::keys);
            frame = std::move(next);
            if (labels_changed) PrintFrame(frame);
            const auto agree = frame.labels.find("同意");
            const auto feed = frame.labels.find("推荐");
            if (agree != frame.labels.end() && (frame.labels.contains("个人信息保护指引") ||
                                               frame.labels.contains("用户协议及隐私保护"))) {
                if (!consent_tapped) {
                    Tap(agree->second, frame_time());
                    consent_tapped = true;
                    if (observe_live) {
                        const auto now = Clock::now();
                        deadline = std::max(deadline, now + std::chrono::seconds(120));
                        next_refresh = now + std::chrono::seconds(6);
                        live_refreshes = 0;
                        std::cout << "Accepted the privacy prompt" << std::endl;
                    } else {
                        deadline = Clock::now() + std::chrono::seconds(5);
                    }
                }
                stable_feed_frames = 0;
            } else if (consent_tapped && agree == frame.labels.end() && feed != frame.labels.end() &&
                       frame.labels.contains("首页")) {
                ++stable_feed_frames;
                if (!observe_live && stable_feed_frames >= kStableFeedFrames) break;
            } else {
                stable_feed_frames = 0;
            }
        }
        if (observe_live && consent_tapped && tick % 50 == 0 && observed_author.empty() && live_refreshes < 5 &&
            std::ranges::none_of(frame.labels, [](const auto& label) { return label.first.starts_with('@'); }) &&
            Clock::now() >= next_refresh && frame.labels.contains("推荐") &&
            !frame.labels.contains("同意")) {
            std::array<char, 16> readiness{};
            Check(wa::system::RunForegroundProbe([](Vm& vm, Object*) -> std::string {
                return vm.GetLinkedDeclaredMethodStats(kCronetContext, "onContextInitCompleted", "()V").returned
                    ? "initialized" : "pending";
            }, readiness.data(), readiness.size()), "Inspect Cronet context initialization");
            if (std::string_view(readiness.data()) == "initialized") {
                const auto refresh = frame.labels.find("刷新");
                if (refresh != frame.labels.end()) Tap(refresh->second, frame_time());
                else PullToRefresh(frame_time());
                std::cout << "Refreshed the recommendation tab after Cronet initialization\n";
                ++live_refreshes;
                next_refresh = Clock::now() + std::chrono::seconds(28);
            }
        }
        if (observe_live && consent_tapped) {
            std::array<float, 8192> pcm;
            pcm_frames += wa_audio_ring_read(wa::audio::Ring(), pcm.data(), pcm.size() / 2);
            const auto author = std::ranges::find_if(frame.labels, [](const auto& label) {
                return label.first.starts_with('@');
            });
            if (author != frame.labels.end() && author->first != first_author && frame.video) {
                if (!initial_pixels || observed_author != author->first) {
                    observed_author = author->first;
                    initial_pixels = frame.video;
                    initial_pcm_frames = pcm_frames;
                }
                const auto motion = PixelDifference(*initial_pixels, *frame.video);
                const auto audio = pcm_frames - initial_pcm_frames;
                if (motion >= 3 && audio >= WA_AUDIO_SAMPLE_RATE / 4) {
                    std::cout << "Host live video " << (first_author.empty() ? 1 : 2) << ' '
                              << author->first << ", RGB difference " << motion << ", 48 kHz PCM frames "
                              << audio << std::endl;
                    if (!first_author.empty()) {
                        second_video = true;
                        break;
                    }
                    first_author = observed_author;
                    initial_pixels.reset();
                    deadline = std::max(deadline, Clock::now() + std::chrono::seconds(120));
                    Swipe(frame_time(), 645.f, 245.f);
                }
            }
        }
        // Cold consent depends on asynchronous guest work even in the UI-only
        // check. Pump it independently of rendering, on the same clock as input.
        const auto next_frame = Clock::now() + std::chrono::nanoseconds(kFrameNanos);
        do {
            const auto wakeup_ms = wa_system_app_pump_workers();
            Check(wakeup_ms >= 0, "Pump Douyin guest workers");
            if (wakeup_ms > 0) {
                std::this_thread::sleep_until(
                    std::min(next_frame, Clock::now() + std::chrono::milliseconds(wakeup_ms)));
            }
        } while (Clock::now() < next_frame);
        const auto tick_start = Clock::now();
        Check(wa_system_app_tick(frame_time()), "Advance Douyin foreground frame");
        longest_tick = std::max(longest_tick, Clock::now() - tick_start);
    }
    frame = ReadFrame();
    PrintFrame(frame);
    std::cout << "Privacy prompt tapped=" << consent_tapped << ", stable feed frames=" << stable_feed_frames << '\n';
    state = hybrid_test::State();
    std::cout << "Final foreground state " << state << '\n';
    Check(wa::system::RunForegroundVmProbe(PrintStartup), "Inspect completed startup and native images");
    Require(consent_tapped, "Display the privacy dialog on a fresh install");
    Require(stable_feed_frames >= kStableFeedFrames && frame.labels.contains("推荐") && Metric(state, "inputEventsProcessed") >= 2 &&
            state.contains("\"finishing\":false"),
            "Dismiss the privacy dialog with a tap and render the recommendation feed");
    if (observe_live) {
        std::cout << "Host live longest tick ms="
                  << std::chrono::duration<double, std::milli>(longest_tick).count() << '\n';
        Require(!first_author.empty(), "The first live video did not render changing pixels with PCM");
        Require(second_video, "The video after the upward swipe did not render changing pixels with PCM");
    }
    return 0;
} catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
}
