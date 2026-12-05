#include "wasmandroid/foreground_activity.h"

#include "apk_manifest.h"
#include "../softmmu_opfs/boot_profile.h"
#include "art_interp.h"
#include "guest_media.h"
#include "hybrid_native_runtime.h"
#include "jni_bridge.h"
#include "mounted_apk.h"
#include "native_methods.h"
#include "ui_bridge.h"
#include "ziparchive/zip_archive.h"
#ifdef WA_FOREGROUND_TESTING
#include "foreground_test_access.h"
#endif

#include <algorithm>
#include <array>
#include <charconv>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <functional>
#include <map>
#include <numeric>
#include <stdexcept>
#include <utility>
#include <vector>

#ifdef __EMSCRIPTEN__
#include "bionic_internal.h"
#include <emscripten/emscripten.h>
#include <emscripten/heap.h>
#include <emscripten/stack.h>
#endif

namespace {

using Clock = std::chrono::steady_clock;
using wa::BootProfile;
using wa::interp::Object;
using wa::interp::ScopedHandleScope;
using wa::interp::Value;
using wa::interp::Vm;
using wa::system::ApkComponent;
using wa::system::ApkIntentFilter;
using wa::system::LauncherPackage;
using wa::system::MountedApk;
using wa::ui_jni::IntentRequest;
using wa::ui_jni::PackageActivity;

constexpr char kUiRuntime[] = "Landroid/app/UiRuntime;";
constexpr char kViewRoot[] = "Landroid/view/ViewRootImpl;";
constexpr char kActivity[] = "Landroid/app/Activity;";
constexpr char kResources[] = "Landroid/content/res/Resources;";
constexpr char kIntent[] = "Landroid/content/Intent;";
constexpr int32_t kBack = 4;
constexpr uint32_t kActivityLayer = 1;
constexpr uint64_t kMatchDisabled = 0x200;
constexpr uint64_t kMatchDefaultOnly = 0x10000;
constexpr std::string_view kAssetPath = "/android_asset/";
constexpr std::string_view kUserDataPath = "/data/user/0/";
constexpr size_t kMaxWebViewFileSize = 2 * 1024 * 1024;

#ifdef __EMSCRIPTEN__
EM_JS(void, RecordBrowserFrameTick, (double milliseconds), {
    globalThis.waDbtTiming?.ticks.push(milliseconds);
});
#endif

double MillisecondsSince(Clock::time_point start) {
    return std::chrono::duration<double, std::milli>(Clock::now() - start).count();
}

int32_t CopyText(std::string_view text, char* out, size_t cap) {
    if (!out || cap == 0) return WA_ERR_INVALID;
    if (text.size() >= cap || !std::in_range<int32_t>(text.size())) {
        out[0] = '\0';
        return WA_ERR_OVERFLOW;
    }
    std::memcpy(out, text.data(), text.size());
    out[text.size()] = '\0';
    return static_cast<int32_t>(text.size());
}

std::string Quote(std::string_view text) {
    std::string result = "\"";
    for (unsigned char ch : text) {
        if (ch == '"' || ch == '\\') result += '\\';
        if (ch >= 0x20) {
            result += static_cast<char>(ch);
        } else {
            char escape[7];
            std::snprintf(escape, sizeof(escape), "\\u%04x", unsigned(ch));
            result += escape;
        }
    }
    return result + '"';
}

void DescribeHotspots(std::string& json, const BootProfile& profile) {
    const auto append = [&]<class Map, class Rank, class Format>(
                            std::string_view label, const Map& map, Rank rank, Format format) {
        std::vector<const typename Map::value_type*> entries;
        for (const auto& entry : map) entries.push_back(&entry);
        const auto count = std::min<size_t>(20, entries.size());
        std::partial_sort(entries.begin(), entries.begin() + count, entries.end(),
            [&](const auto* a, const auto* b) {
                const auto first = std::invoke(rank, a->second), second = std::invoke(rank, b->second);
                return first == second ? a->first < b->first : first > second;
            });
        json += ',' + Quote(label) + ":[";
        for (size_t i = 0; i < count; ++i) {
            const auto& [name, value] = *entries[i];
            if (i) json += ',';
            json += "{\"name\":" + Quote(name) + format(value) + '}';
        }
        json += ']';
    };
    const auto host = [](const BootProfile::HostCallStats& calls) {
        return ",\"calls\":" + std::to_string(calls.calls) + ",\"ms\":" +
            std::to_string(std::chrono::duration<double, std::milli>(calls.elapsed).count());
    };
    append("hostCallsByCount", profile.host_calls, &BootProfile::HostCallStats::calls, host);
    append("hostCallsByTime", profile.host_calls, &BootProfile::HostCallStats::elapsed, host);
    append("inflatedApkEntries", profile.inflated_entries, std::identity{},
        [](uint64_t bytes) { return ",\"bytes\":" + std::to_string(bytes); });
}

std::string DescribeBootProfile(const BootProfile& profile) {
    const auto ms = [](auto duration) {
        return std::to_string(std::chrono::duration<double, std::milli>(duration).count());
    };
    std::string json = "{\"arm64Instructions\":" + std::to_string(profile.arm64_instructions) +
        ",\"arm64FastInstructions\":" + std::to_string(profile.arm64_fast_instructions) +
        ",\"wasmUnitsCompiled\":" + std::to_string(profile.dbt_stats.wasm_units_compiled) +
        ",\"wasmBytesEmitted\":" + std::to_string(profile.dbt_stats.wasm_bytes_emitted) +
        ",\"jitEntries\":" + std::to_string(profile.dbt_stats.jit_entries) +
        ",\"jitChains\":" + std::to_string(profile.dbt_stats.jit_chains) +
        ",\"jitDirectChains\":" + std::to_string(profile.dbt_stats.jit_direct_chains) +
        ",\"jitEvictions\":" + std::to_string(profile.dbt_stats.jit_evictions) +
        ",\"jitFastHostCalls\":" + std::to_string(profile.dbt_stats.jit_fast_host_calls) +
        ",\"jitInlineHostCalls\":" + std::to_string(profile.dbt_stats.jit_inline_host_calls) +
        ",\"jitAtomicFallbacks\":" + std::to_string(profile.dbt_stats.jit_atomic_fallbacks) +
        ",\"jitExecSamples\":" + std::to_string(profile.dbt_stats.jit_exec_samples) +
        ",\"jitCompileFailures\":" + std::to_string(profile.dbt_stats.jit_compile_failures) +
        ",\"jitCompileMs\":" + std::to_string(profile.dbt_stats.jit_compile_ms) +
        ",\"jitEmitMs\":" + std::to_string(profile.dbt_stats.jit_emit_ms) +
        ",\"jitInstallMs\":" + std::to_string(profile.dbt_stats.jit_install_ms) +
        ",\"jitExecMs\":" + std::to_string(profile.dbt_stats.jit_exec_ms) +
        ",\"tier0Insns\":" + std::to_string(profile.dbt_stats.tier0_insns) +
        ",\"iotlbSlowReads\":" + std::to_string(profile.dbt_stats.iotlb_slow_reads) +
        ",\"iotlbSlowWrites\":" + std::to_string(profile.dbt_stats.iotlb_slow_writes) +
        ",\"apkEntryReadCalls\":" + std::to_string(profile.entry_read_calls) +
        ",\"apkEntryReadBytes\":" + std::to_string(profile.entry_read_bytes) +
        ",\"apkEntryInflatedBytes\":" + std::to_string(profile.inflated_bytes) +
        ",\"apkEntryReplayedInflatedBytes\":" + std::to_string(profile.replayed_inflated_bytes);
    for (size_t i = 0; i < BootProfile::names.size(); ++i)
        json += ',' + Quote(BootProfile::names[i]) + ':' + ms(profile.elapsed[i]);

    // Bound the state JSON even when the APK loads hundreds of libraries.
    using Library = decltype(profile.libraries)::value_type;
    std::vector<const Library*> libraries;
    for (const auto& library : profile.libraries) libraries.push_back(&library);
    const size_t count = std::min<size_t>(8, libraries.size());
    std::partial_sort(libraries.begin(), libraries.begin() + count, libraries.end(),
        [](const Library* a, const Library* b) {
            return a->second.constructors.elapsed + a->second.jni_on_load.elapsed >
                   b->second.constructors.elapsed + b->second.jni_on_load.elapsed;
        });
    json += ",\"slowestLibraryInitializers\":[";
    for (size_t i = 0; i < count; ++i) {
        const auto& [name, calls] = *libraries[i];
        if (i) json += ',';
        json += "{\"library\":" + Quote(name) + ",\"constructorsMs\":" + ms(calls.constructors.elapsed) +
            ",\"constructorInstructions\":" + std::to_string(calls.constructors.instructions) +
            ",\"jniOnLoadMs\":" + ms(calls.jni_on_load.elapsed) +
            ",\"jniOnLoadInstructions\":" + std::to_string(calls.jni_on_load.instructions) + '}';
    }
    json += ']';
    if (profile.collect_hotspots) DescribeHotspots(json, profile);
    return json + '}';
}

std::string Descriptor(std::string name) {
    std::ranges::replace(name, '.', '/');
    return "L" + name + ";";
}

bool ValidDisplay(int32_t width, int32_t height, int32_t dpi) {
    return width > 0 && width <= 0x3fffffff && height > 0 && height <= 0x3fffffff &&
        dpi > 0 && dpi <= UINT16_MAX;
}

enum class Orientation { Flexible, Portrait, Landscape };

Orientation RequestedOrientation(int32_t value) {
    // ActivityInfo's fixed, sensor and user orientations with an axis.
    switch (value) {
        case 1: case 7: case 9: case 12: return Orientation::Portrait;
        case 0: case 6: case 8: case 11: return Orientation::Landscape;
        default: return Orientation::Flexible;
    }
}

int32_t SurfaceStatus(int32_t status) {
    switch (status) {
    case WA_SF_OK: return WA_OK;
    case WA_SF_BUSY: return WA_ERR_BUSY;
    case WA_SF_FULL: return WA_ERR_OVERFLOW;
    case WA_SF_NOMEM: return WA_ERR_NOMEM;
    case WA_SF_INVALID: return WA_ERR_INVALID;
    default: return WA_ERR_INTERNAL;
    }
}

bool Contains(const auto& entries, const auto& entry) {
    return std::ranges::find(entries, entry) != entries.end();
}

bool MimeMatches(std::string_view pattern, std::string_view type) {
    const size_t p = pattern.find('/'), t = type.find('/');
    if (p == pattern.npos || t == type.npos) return false;
    const auto part = [](std::string_view a, std::string_view b) {
        return a == b || a == "*" || b == "*";
    };
    return part(pattern.substr(0, p), type.substr(0, t)) &&
        part(pattern.substr(p + 1), type.substr(t + 1));
}

bool Matches(const ApkIntentFilter& filter, const IntentRequest& intent) {
    if (filter.restricted_uri || (intent.action && !Contains(filter.actions, *intent.action)) ||
        ((intent.query_flags & kMatchDefaultOnly) &&
            !Contains(filter.categories, "android.intent.category.DEFAULT")) ||
        !std::ranges::all_of(intent.categories, [&](const auto& category) {
            return Contains(filter.categories, category);
        })) return false;

    if (intent.mime_type) {
        if (!std::ranges::any_of(filter.mime_types, [&](const auto& type) {
                return MimeMatches(type, *intent.mime_type);
            })) return false;
    } else if (!filter.mime_types.empty()) {
        return false;
    }

    if (!intent.data_uri) return filter.schemes.empty();
    const auto separator = intent.data_uri->find(':');
    const auto scheme = separator == std::string::npos ? std::string_view{} :
        std::string_view(*intent.data_uri).substr(0, separator);
    return filter.schemes.empty() ? intent.mime_type && (scheme.empty() || scheme == "content" ||
        scheme == "file") : Contains(filter.schemes, scheme);
}

struct Package {
    LauncherPackage manifest;
    std::unique_ptr<MountedApk> mount;

    PackageActivity Describe(const ApkComponent* activity = nullptr) const {
        return {manifest.package, activity ? activity->name : "",
                activity ? activity->label : manifest.label, mount->path(),
                activity ? activity->icon : manifest.icon,
                activity ? activity->enabled : manifest.enabled,
                manifest.process, activity ? activity->process : ""};
    }
};

struct WebViewLayer {
    std::string url, submitted_url;
    wa_sf_layer_desc_t layer{};
    bool navigate = false;
};

struct DeleteGlobalRef {
    JNIEnv* env;
    void operator()(jobject value) const { env->DeleteGlobalRef(value); }
};

using GlobalRef = std::unique_ptr<_jobject, DeleteGlobalRef>;

struct StoppedActivity {
    GlobalRef activity, root;
    int32_t request_code;
    std::string name;
};

std::string WebViewFilePath(std::string_view url, std::string_view package) {
    constexpr std::string_view scheme = "file://";
    if (!url.starts_with(scheme) || url.size() > WA_WEBVIEW_TEXT_CAPACITY) return {};
    url.remove_prefix(scheme.size());
    if (!url.starts_with('/')) return {};
    url = url.substr(0, url.find_first_of("?#"));
    std::string path;
    for (size_t i = 0; i < url.size(); ++i) {
        char ch = url[i];
        if (ch == '%') {
            if (url.size() - i < 3) return {};
            unsigned value;
            const char* end = url.data() + i + 3;
            const auto result = std::from_chars(end - 2, end, value, 16);
            if (result.ec != std::errc{} || result.ptr != end) return {};
            ch = static_cast<char>(value);
            i += 2;
        }
        if (ch == '\0' || ch == '\\') return {};
        path += ch;
    }
    const std::string data_path = std::string(kUserDataPath) + std::string(package) + '/';
    const std::string_view root = path.starts_with(kAssetPath) ? kAssetPath : std::string_view(data_path);
    if (!path.starts_with(root)) return {};
    // A normalized path must stay in the same root.
    path = std::filesystem::path(path).lexically_normal().string();
    return path.starts_with(root) && path.size() > root.size() ? path : std::string{};
}

int32_t WebViewFileSize(uint64_t size, const uint8_t* out, size_t cap) {
    if (size > kMaxWebViewFileSize || (out && cap < size)) return WA_ERR_OVERFLOW;
    return static_cast<int32_t>(size);
}

#ifndef __EMSCRIPTEN__
struct HostAppData {
    void Create() {
        auto directory = (std::filesystem::canonical(std::filesystem::temp_directory_path()) /
                          "wa-app-data-XXXXXX").string();
        if (!mkdtemp(directory.data())) throw std::runtime_error("Cannot create private app data directory");
        path = std::move(directory);
    }

    ~HostAppData() {
        if (path.empty()) return;
        std::error_code error;
        std::filesystem::remove_all(path, error);
    }

    std::string path;
};
#endif

struct Session {
    Session(int32_t width, int32_t height, int32_t dpi, const char* language)
        : display{.viewport_w = static_cast<uint32_t>(width),
                  .viewport_h = static_cast<uint32_t>(height),
                  .density_dpi = static_cast<uint32_t>(dpi)},
          locale(language), scene(wa_sf_create(), wa_sf_destroy), media(scene.get()) {
        if (!scene) throw std::bad_alloc{};
    }

    void UpdateSystemDisplay(uint32_t width, uint32_t height, uint32_t dpi) {
        ScopedHandleScope roots(vm);
        auto* resources = roots.Hold(vm.CallStatic(kResources, "getSystem", "()Landroid/content/res/Resources;").ref());
        const std::array dimensions{Value::Int(static_cast<int32_t>(width)),
                                    Value::Int(static_cast<int32_t>(height)),
                                    Value::Int(static_cast<int32_t>(dpi))};
        vm.CallVirtual(resources, "updateDisplay", "(III)V", dimensions);
    }

    void Resize(uint32_t width, uint32_t height, uint32_t dpi) {
        const auto fit = [](uint64_t side, uint64_t opposite) {
            return std::max<uint64_t>(1, (side * side + opposite / 2) / opposite);
        };
        if (orientation == Orientation::Portrait && width > height) width = fit(height, width);
        else if (orientation == Orientation::Landscape && height > width) height = fit(width, height);
        if (booted && (width != display.viewport_w || height != display.viewport_h || dpi != display.density_dpi))
            UpdateSystemDisplay(width, height, dpi);
        display.viewport_w = width;
        display.viewport_h = height;
        display.density_dpi = dpi;
    }

    Object* Activity() {
        return vm.CallStatic(kUiRuntime, "getActivity", "()Landroid/app/Activity;").ref();
    }

    wa::interp::JniBridge& Jni() { return wa::interp::JniBridge::From(vm.JniEnv()); }

    Value& RuntimeField(std::string_view name, std::string_view signature) {
        auto& linker = Jni().Vm().linker;
        return linker.FindField(linker.Resolve(kUiRuntime), name, signature, true).value;
    }

    Value& Member(Object* object, std::string_view name, std::string_view signature) {
        auto& linker = Jni().Vm().linker;
        return object->fields[linker.FindField(*object->type, name, signature, false).slot];
    }

    GlobalRef Keep(Object* object) { return GlobalRef(Jni().Global(object), {vm.JniEnv()}); }

    void SetActive(Object* activity, Object* root, std::string name) {
        RuntimeField("current", kActivity) = Value::Ref(activity);
        RuntimeField("root", kViewRoot) = Value::Ref(root);
        Object* previous_root = nullptr;
        const auto link_background = [&](Object* window_root) {
            vm.CallVirtual(window_root, "setEmbeddedBackground", "(Landroid/view/ViewRootImpl;)V",
                std::array{Value::Ref(previous_root)});
            previous_root = window_root;
        };
        for (const auto& entry : activity_stack) link_background(Jni().Read(entry.root.get()));
        link_background(root);
        vm.CallVirtual(root, "invalidate", "()V");
        Member(activity, "mEmbeddedHasParent", "Z") = Value::Int(!activity_stack.empty());
        auto* base = activity_stack.empty() ? activity : Jni().Read(activity_stack.front().activity.get());
        vm.CallStatic("Landroid/app/ActivityThread;", "updateEmbeddedTask",
            "(Landroid/app/Activity;Landroid/app/Activity;I)V",
            std::array{Value::Ref(base), Value::Ref(activity),
                       Value::Int(static_cast<int32_t>(activity_stack.size() + 1))});
        activity_class = std::move(name);
        activity_descriptor = activity->type->descriptor;
        ++activity_revision;
        finishing = false;
    }

    void DestroyStopped(Object* activity, Object* root) {
        vm.CallVirtual(activity, "performDestroy", "()V");
        vm.CallVirtual(root, "detach", "()V");
    }

    void DestroyActivityStack() {
        while (!activity_stack.empty()) {
            auto entry = std::move(activity_stack.back());
            activity_stack.pop_back();
            DestroyStopped(Jni().Read(entry.activity.get()), Jni().Read(entry.root.get()));
        }
    }

    bool FinishRequested(Object* activity) {
        return Member(activity, "mEmbeddedFinishPending", "Z").i() || Member(activity, "mFinished", "Z").i();
    }

    void RemoveFinishedParents() {
        const auto removed = std::erase_if(activity_stack, [&](const StoppedActivity& entry) {
            auto* activity = Jni().Read(entry.activity.get());
            if (!FinishRequested(activity)) return false;
            DestroyStopped(activity, Jni().Read(entry.root.get()));
            return true;
        });
        if (!removed) return;
        if (!activity_stack.empty()) {
            Member(Jni().Read(activity_stack.front().activity.get()), "mEmbeddedHasParent", "Z") = Value::Int(0);
        }
        if (auto* activity = Activity()) {
            SetActive(activity, RuntimeField("root", kViewRoot).ref(), activity_class);
        }
    }

    void DeliverIntent(Object* activity, Object* intent) {
        vm.CallVirtual(activity, "performNewIntent", "(Landroid/content/Intent;)V", std::array{Value::Ref(intent)});
        if (!FinishRequested(activity)) ui.ResumeActivity(vm);
    }

    void CollectTransitionGarbage() {
#ifdef __EMSCRIPTEN__
        // The Wasm heap is fixed. Activity inflation and bitmap allocation may
        // need space well before the managed object-count threshold is reached.
        constexpr size_t reserve = 64 * 1024 * 1024;
        const auto end = reinterpret_cast<uintptr_t>(sbrk(0));
        if (booted && emscripten_get_heap_size() - end < reserve) vm.Collect();
#endif
    }

#ifdef __EMSCRIPTEN__
    void ObserveStartupLibraries() {
        if (!startup_pending) return;
        bool app_image = false;
        bool tsmsc_initialized = false;
        for (const auto& image : vm.GetGuestNativeImages()) {
            if (!image.mapped_base || !image.error.empty()) continue;
            app_image |= image.name == "libapp.so" || image.name.ends_with("/libapp.so");
            tsmsc_initialized |= image.name == "libtsmsc.so" && image.jni_on_load == "returned";
        }
        startup_pending = !app_image || !tsmsc_initialized;
    }
#endif

    bool ApplyActivityRequest() {
        ScopedHandleScope roots(vm);
        auto* current = roots.Hold(Activity());
        if (!current) return false;
        auto* request = roots.Hold(vm.CallVirtual(current, "pollEmbeddedLaunch",
            "()Landroid/app/Activity$EmbeddedLaunch;").ref());
        const bool finish = Member(current, "mEmbeddedFinishPending", "Z").i() != 0;
        if (!request && !finish) return false;
        CollectTransitionGarbage();

        auto* old_root = roots.Hold(RuntimeField("root", kViewRoot).ref());
        if (request) {
            auto* intent = roots.Hold(Member(request, "intent", kIntent).ref());
            const auto request_code = Member(request, "requestCode", "I").i();
            auto* component = roots.Hold(vm.CallVirtual(intent, "getComponent",
                "()Landroid/content/ComponentName;").ref());
            auto* name = roots.Hold(vm.CallVirtual(component, "getClassName", "()Ljava/lang/String;").ref());
            auto class_name = vm.StringUtf8(name);
            const auto& package = catalog.at(package_name);
            const auto entry = std::ranges::find(package.manifest.activities, class_name, &ApkComponent::name);
            const auto launch_mode = entry == package.manifest.activities.end() ? 0 : entry->launch_mode;
            const auto flags = vm.CallVirtual(intent, "getFlags", "()I").i();
            constexpr int32_t single_top_flag = 0x20000000;
            constexpr int32_t clear_top_flag = 0x04000000;
            const bool reuse = launch_mode != 0 || (flags & single_top_flag);
            const bool clear_top = launch_mode >= 2 || (flags & clear_top_flag);
            if (class_name == activity_class && reuse && !finish) {
                DeliverIntent(current, intent);
                return true;
            }

            bool cleared_current = false;
            if (clear_top) {
                const auto target = std::find_if(activity_stack.rbegin(), activity_stack.rend(),
                    [&](const StoppedActivity& stopped) { return stopped.name == class_name; });
                const bool found = target != activity_stack.rend();
                if (found || class_name == activity_class) {
                    const auto keep = found ? static_cast<size_t>(target.base() - activity_stack.begin())
                                            : activity_stack.size();
                    ui.StopActivity(vm);
                    DestroyStopped(current, old_root);
                    cleared_current = true;
                    while (activity_stack.size() > keep) {
                        auto removed = std::move(activity_stack.back());
                        activity_stack.pop_back();
                        DestroyStopped(Jni().Read(removed.activity.get()), Jni().Read(removed.root.get()));
                    }
                    if (found) {
                        auto match = std::move(activity_stack.back());
                        activity_stack.pop_back();
                        auto* previous = Jni().Read(match.activity.get());
                        auto* previous_root = Jni().Read(match.root.get());
                        if (reuse) {
                            SetActive(previous, previous_root, std::move(class_name));
                            DeliverIntent(previous, intent);
                            return true;
                        }
                        DestroyStopped(previous, previous_root);
                    }
                }
            }
            auto* context = roots.Hold(RuntimeField("context", "Landroid/app/UiRuntime$AppContext;").ref());
            auto* manifest_activity = roots.Hold(vm.CallStatic(kUiRuntime, "resolveActivity",
                "(Landroid/app/UiRuntime$AppContext;Ljava/lang/String;)Landroid/app/UiRuntime$ManifestActivity;",
                std::array{Value::Ref(context), Value::Ref(name)}).ref());
            const auto theme = Member(manifest_activity, "theme", "I");
            const auto activity_flags = Member(manifest_activity, "activityPrivateFlags", "I");
            auto* next = roots.Hold(vm.CallStatic(kUiRuntime, "createActivity",
                "(Landroid/app/UiRuntime$AppContext;Landroid/app/UiRuntime$ManifestActivity;Landroid/content/Intent;)"
                "Landroid/app/Activity;",
                std::array{Value::Ref(context), Value::Ref(manifest_activity), Value::Ref(intent)}).ref());
            const bool has_parent = (!cleared_current && !finish) || !activity_stack.empty();
            auto* root = roots.Hold(vm.CallVirtual(next, "attachEmbeddedRoot",
                "(Landroid/content/Context;Landroid/content/Intent;IZI)Landroid/view/ViewRootImpl;",
                std::array{Value::Ref(context), Value::Ref(intent), theme, Value::Int(has_parent), activity_flags}).ref());

            if (!cleared_current) {
                if (!FinishRequested(current) && vm.CallVirtual(root, "isEmbeddedTranslucent", "()Z").i())
                    ui.PauseActivity(vm);
                else ui.StopActivity(vm);
                if (FinishRequested(current)) DestroyStopped(current, old_root);
                else {
                    if (request_code >= 0) {
                        auto* caller = roots.Hold(vm.CallVirtual(current, "getComponentName",
                            "()Landroid/content/ComponentName;").ref());
                        Member(next, "mEmbeddedCallingActivity", "Landroid/content/ComponentName;") = Value::Ref(caller);
                    }
                    activity_stack.push_back({Keep(current), Keep(old_root), request_code, activity_class});
                }
            }
            SetActive(next, root, std::move(class_name));
            vm.CallVirtual(next, "performCreate", "(Landroid/os/Bundle;)V", std::array{Value{}});
            ui.ResumeActivity(vm);
            return true;
        }

        if (activity_stack.empty()) {
            ui.DestroyActivity(vm);
            finishing = true;
            return true;
        }
        const auto result_code = Member(current, "mResultCode", "I");
        const auto result = roots.Hold(Member(current, "mResultData", kIntent));
        ui.StopActivity(vm);
        DestroyStopped(current, old_root);
        auto parent = std::move(activity_stack.back());
        activity_stack.pop_back();
        auto* previous = Jni().Read(parent.activity.get());
        SetActive(previous, Jni().Read(parent.root.get()), std::move(parent.name));
        if (parent.request_code >= 0) {
            vm.CallVirtual(previous, "onActivityResult", "(IILandroid/content/Intent;)V",
                std::array{Value::Int(parent.request_code), result_code, result});
        }
        ui.ResumeActivity(vm);
        return true;
    }

    bool ApplyActivityRequests() {
        if (!vm.HasClass("Landroid/app/Activity$EmbeddedLaunch;")) return false;
        RemoveFinishedParents();
        for (int count = 0;; ++count) {
            if (!ApplyActivityRequest()) {
                if (count) CollectTransitionGarbage();
                return count != 0;
            }
            if (count == 31) throw std::logic_error("Too many foreground activity transitions in one frame");
        }
    }

    std::vector<PackageActivity> Query(const IntentRequest& intent) const {
        std::vector<PackageActivity> result;
        if (intent.user_id != 0) return result;
        for (const auto& [name, package] : catalog) {
            if (intent.package_name && *intent.package_name != name) continue;
            for (const auto& activity : package.manifest.activities) {
                if ((!activity.exported && name != package_name) ||
                    (!activity.enabled && !(intent.query_flags & kMatchDisabled))) continue;
                const bool matched = intent.activity_name ? activity.name == *intent.activity_name :
                    std::ranges::any_of(activity.filters, [&](const auto& filter) {
                        return Matches(filter, intent);
                    });
                if (matched) result.push_back(package.Describe(&activity));
            }
        }
        return result;
    }

    std::optional<PackageActivity> GetApplication(std::string_view name, uint64_t flags,
                                                   int32_t user) const {
        const auto entry = catalog.find(name);
        if (user != 0 || entry == catalog.end() ||
            (!entry->second.manifest.enabled && !(flags & kMatchDisabled))) return std::nullopt;
        return entry->second.Describe();
    }

    void ReadIcon(Object* activity) {
        if (!icon_resource) return;
        ScopedHandleScope roots(vm);
        auto* resources = roots.Hold(vm.CallVirtual(activity, "getResources",
                                                    "()Landroid/content/res/Resources;").ref());
        const std::array args{Value::Int(static_cast<int32_t>(icon_resource))};
        try {
            icon_name = vm.StringUtf8(vm.CallVirtual(resources, "getResourceName",
                                                     "(I)Ljava/lang/String;", args).ref());
            auto* icon = vm.CallVirtual(resources, "getDrawable",
                                        "(I)Landroid/graphics/drawable/Drawable;", args).ref();
            icon_loaded = icon != nullptr;
        } catch (const wa::interp::ManagedException&) {
            vm.ClearException();
        }
    }

    void ObserveActivity() {
        ScopedHandleScope roots(vm);
        auto* activity = roots.Hold(Activity());
        finishing = !activity || vm.CallVirtual(activity, "isFinishing", "()Z").i() != 0;
        ime_focused = !finishing && vm.CallStatic(kUiRuntime, "hasTextInputFocus", "()Z").i();
    }

    void CountCommands() {
        const auto* frame = wa_sf_frame_acquire(scene.get());
        if (!frame) return;
        if (frame->sequence != sequence) {
            sequence = frame->sequence;
            draw_commands = 0;
            const auto* layers = wa_sf_frame_layers(frame);
            for (uint32_t i = 0; i < frame->layer_count; ++i) {
                const auto& layer = layers[i];
                if (layer.desc.layer_id != kActivityLayer) continue;
                const auto* list = wa_sf_frame_list(frame, &layer);
                for (uint32_t offset = 0; list && layer.list_size - offset >= sizeof(wa_canvas_record_t);) {
                    wa_canvas_record_t record;
                    std::memcpy(&record, list + offset, sizeof(record));
                    if (record.byte_size < sizeof(record) || record.byte_size > layer.list_size - offset)
                        break;
                    if (record.opcode >= WA_CANVAS_DRAW_COLOR && record.opcode <= WA_CANVAS_DRAW_TEXT)
                        ++draw_commands;
                    offset += record.byte_size;
                }
            }
        }
        wa_sf_frame_release(scene.get(), frame);
    }

    int32_t Draw(uint64_t nanos, bool browser_frame = false) {
        const bool playback = browser_frame && media.HasVideoStreams();
#ifdef __EMSCRIPTEN__
        // A suspended JNI call can keep the worker pump on the stack while
        // its frame callback starts playback.
        if (browser_frame) vm.SetGcLatencySensitive(playback);
#endif
        if (!playback) vm.CollectIfNeeded();
        struct ForegroundWork {
            Vm& vm;
            ~ForegroundWork() {
                vm.SetGcPaused(false);
                vm.EndForegroundWork();
            }
        } work{vm};
        vm.BeginForegroundWork(browser_frame);
        vm.SetGcPaused(true);
        if (!frame_pending) {
            if (!vm.MainThreadWaiting()) {
                const BootProfile::Scope phase(BootProfile::ActivityTransition);
                ApplyActivityRequests();
            }
            if (booted && !worker_pump) {
                vm.PumpManagedWorkers(std::chrono::milliseconds(6));
                vm.PumpNativeWorkers(std::chrono::milliseconds(5));
            }
        }
        if (!frame_pending && !vm.MainThreadWaiting()) {
            input_events += ui.DispatchInputEvents(vm, scene.get(), browser_frame);
        }
        auto tick = display;
        tick.frame_time_ns = nanos;
        tick.frame_number = frames + 1;
        if (media.TakeSurfaceRedraw()) wa::ui_jni::detail::GetState(vm.JniEnv())->needs_draw = true;
        const int32_t status = ui.DoFrame(vm, tick, false);
        // The foreground draw clears needs_draw after recording its background.
        // A binding changed during traversal still needs a complete redraw.
        if (media.TakeSurfaceRedraw()) wa::ui_jni::detail::GetState(vm.JniEnv())->needs_draw = true;
        if (!browser_frame) vm.SetGcPaused(false);
        frame_pending = status == WA_SF_BUSY;
        if (status != WA_SF_OK && !frame_pending) return SurfaceStatus(status);
        if (!browser_frame && !frame_pending) CountCommands();
        // Posted focus changes can complete on a later tick than the originating input.
        if (!vm.MainThreadWaiting()) ObserveActivity();
        return SurfaceStatus(status);
    }

    int32_t DrawWebViews() {
        for (auto it = webviews.begin(); it != webviews.end();) {
            auto& [id, view] = *it;
            const bool visible = view.layer.width > 0 && view.layer.height > 0 &&
                !view.url.empty() && view.url != "about:blank";
            if (visible && (view.navigate || view.submitted_url.empty())) {
                const wa_webview_desc_t request{id, id, view.url.data(),
                                               static_cast<uint32_t>(view.url.size())};
                const int32_t status = wa_webview_open(scene.get(), &request);
                if (status == WA_SF_OK) {
                    view.submitted_url = view.url;
                    view.navigate = false;
                }
                else if (status != WA_SF_FULL) return status;
            } else if (!visible && !view.submitted_url.empty()) {
                const int32_t status = wa_webview_close(scene.get(), id);
                if (status == WA_SF_OK) view.submitted_url.clear();
                else if (status != WA_SF_FULL) return status;
            }
            const int32_t status = visible && !view.submitted_url.empty()
                ? wa_sf_set_layer(scene.get(), &view.layer) : wa_sf_remove_layer(scene.get(), id);
            if (status != WA_SF_OK) return status;
            if (view.url.empty() && view.submitted_url.empty()) it = webviews.erase(it);
            else ++it;
        }
        return WA_SF_OK;
    }

    std::string Describe() {
        CountCommands();
#ifdef __EMSCRIPTEN__
        ObserveStartupLibraries();
#endif
        const auto gc = vm.HeapStats();
        const auto samples = std::min<size_t>(frames, frame_ms.size());
        const double average = samples ? std::accumulate(frame_ms.begin(), frame_ms.begin() + samples, 0.0)
            / samples : 0.0;
        const auto app_create = vm.GetLinkedVirtualMethodStats(application_descriptor, "onCreate", "()V");
        const auto app_attach = vm.GetLinkedVirtualMethodStats(application_descriptor, "attachBaseContext",
                                                               "(Landroid/content/Context;)V");
        const auto providers = vm.GetLinkedVirtualMethodStats("Landroid/content/ContentProvider;",
            "attachInfo", "(Landroid/content/Context;Landroid/content/pm/ProviderInfo;)V").returned;
        const auto on_destroy = vm.GetLinkedVirtualMethodStats(activity_descriptor, "onDestroy", "()V").returned;
        char numbers[1024];
        std::snprintf(numbers, sizeof(numbers),
            ",\"frames\":%u,\"bootMs\":%.3f,\"lastFrameMs\":%.3f,\"avgFrameMs\":%.3f,"
            "\"drawCommands\":%zu,\"inputEventsProcessed\":%zu,\"gcLive\":%zu,\"gcCollections\":%zu,"
            "\"dexFiles\":%zu,\"dexClasses\":%zu,\"dexBytes\":%zu,\"dexLoadMs\":%.3f,"
            "\"iconResource\":%u,\"catalogPackages\":%zu,"
            "\"executedActivityMethods\":%zu,\"executedApplicationMethods\":%zu,"
            "\"attachBaseContextCalls\":%llu,\"attachBaseContextReturns\":%llu,"
            "\"applicationCreateCalls\":%llu,\"applicationCreateReturns\":%llu,\"providersCreated\":%llu,"
            "\"onCreateCalls\":%llu,\"onStartCalls\":%llu,\"onResumeCalls\":%llu,\"onDestroyCalls\":%llu",
            frames, boot_ms, frames ? frame_ms[(frames - 1) % frame_ms.size()] : 0.0, average,
            draw_commands, input_events, gc.live, gc.collections, dex_files, dex_classes, dex_bytes, dex_load_ms,
            icon_resource, catalog.size(), vm.InterpretedMethodCount(activity_descriptor),
            vm.InterpretedMethodCount(application_descriptor),
            static_cast<unsigned long long>(app_attach.invocations),
            static_cast<unsigned long long>(app_attach.returned),
            static_cast<unsigned long long>(app_create.invocations),
            static_cast<unsigned long long>(app_create.returned),
            static_cast<unsigned long long>(providers),
            on_create, on_start, on_resume, static_cast<unsigned long long>(on_destroy));
        auto state = std::string("{\"booted\":") + (booted ? "true" : "false") +
            ",\"finishing\":" + (finishing ? "true" : "false") +
            ",\"videoActive\":" + (media.HasVideoStreams() ? "true" : "false") +
            ",\"imeFocused\":" + (ime_focused ? "true" : "false") +
            ",\"package\":" + Quote(package_name) + ",\"activity\":" + Quote(activity_class) +
            ",\"launchActivity\":" + Quote(launch_activity) +
            ",\"application\":" + Quote(application_class) +
            ",\"iconName\":" + Quote(icon_name) + ",\"iconLoaded\":" + (icon_loaded ? "true" : "false") +
            ",\"orientation\":" + Quote(orientation == Orientation::Portrait ? "portrait" :
                                           orientation == Orientation::Landscape ? "landscape" : "flexible") +
            numbers +
            ",\"gcMinorCount\":" + std::to_string(gc.minor_count) +
            ",\"gcMajorCount\":" + std::to_string(gc.major_count) +
            ",\"gcPauseP95Ms\":" + std::to_string(gc.pause_p95_ms) +
            ",\"gcPauseMaxMs\":" + std::to_string(gc.pause_max_ms);
        if (const auto active = catalog.find(package_name); active != catalog.end()) {
            const auto& manifest = active->second.manifest;
            state += ",\"versionName\":" + Quote(manifest.version_name) +
                ",\"versionCode\":" + std::to_string(manifest.version_code);
        }
        const auto native = vm.GetGuestNativeStats();
        const auto tier1 = vm.GetTier1Stats();
        const auto loads = vm.GetMethodStats("Ljava/lang/System;", "loadLibrary", "(Ljava/lang/String;)V");
        state += ",\"nativeLoadCalls\":" + std::to_string(loads.invocations) +
            ",\"nativeLoadReturns\":" + std::to_string(loads.returned) +
            ",\"nativeAbi\":" + Quote(native.abi) +
            ",\"nativeLibraries\":" + std::to_string(native.libraries) +
            ",\"nativeHostCalls\":" + std::to_string(native.calls) +
            ",\"nativeCallbacks\":" + std::to_string(native.callbacks) +
            ",\"nativeFileFaults\":" + std::to_string(native.file_faults) +
            ",\"nativeJitTier0Exits\":" + std::to_string(native.jit_tier0_exits) +
            ",\"nativeTier0Dispatches\":" + std::to_string(native.tier0_dispatches) +
            ",\"nativeTier0Instructions\":" + std::to_string(native.tier0_instructions) +
            ",\"nativeJitUnitsInstalled\":" + std::to_string(native.jit_units_installed) +
            ",\"javaTier1Attempts\":" + std::to_string(tier1.attempts) +
            ",\"javaTier1Compiles\":" + std::to_string(tier1.compilations) +
            ",\"javaTier1Calls\":" + std::to_string(tier1.calls) +
            ",\"javaTier1Bytes\":" + std::to_string(tier1.compiled_bytes) +
            ",\"javaTier1ModuleCount\":" + std::to_string(tier1.modules) +
            ",\"javaTier1CompileMs\":" + std::to_string(tier1.compile_ms);
#ifdef __EMSCRIPTEN__
        state += ",\"javaTier1CacheHits\":" + std::to_string(tier1.cache_hits) +
            ",\"javaTier1CacheMisses\":" + std::to_string(tier1.cache_misses);
#endif
        if (!native.native_pool.empty()) state += ",\"nativePool\":" + native.native_pool;
        if (boot_attempted) {
            if (boot_profile_json.empty()) boot_profile_json = DescribeBootProfile(boot_profile);
            state += ",\"bootProfile\":" + boot_profile_json;
        }
#ifdef __EMSCRIPTEN__
        state += std::string(",\"startupPending\":") + (startup_pending ? "true" : "false") +
            ",\"wasmLinearBytes\":" + std::to_string(emscripten_get_heap_size()) +
            ",\"wasmHeapEndBytes\":" + std::to_string(reinterpret_cast<uintptr_t>(sbrk(0)));
#endif
        return state + "}";
    }

    wa_sf_vsync_state_t display;
    Orientation orientation = Orientation::Flexible;
    std::string locale;
    std::unique_ptr<wa_sf_t, decltype(&wa_sf_destroy)> scene;
    std::unique_ptr<MountedApk> framework_resources;
    std::map<std::string, Package, std::less<>> catalog;
    std::map<uint32_t, WebViewLayer> webviews;
#ifndef __EMSCRIPTEN__
    HostAppData app_data;
#endif
    Vm vm{wa::interp::Options{.gc_interval = 4096,
#ifdef __EMSCRIPTEN__
        // Deep Compose measure and layout chains need the extra stack space
        // reserved by the large-APK runtime.
        .max_call_depth = emscripten_stack_get_free() >= 4 * 1024 * 1024 ? 1024
            : wa::interp::Options::kDefaultMaxCallDepth,
        .wasm_jit = true,
#endif
        .verify_dex = true, .capture_exception_stack = true,
        .sandboxed_files = true,
#ifdef __EMSCRIPTEN__
        .browser_worker_scheduling = wa::dbt::BrowserSocketsEnabled(),
#endif
        .system_properties = {{"org.wasmandroid.foreground", "true"}, {"os.arch", "aarch64"},
            {"ro.product.name", "webdroid"},
            {"ro.product.brand", "WebDroid"},
            {"ro.product.model", "WebDroid"},
            {"ro.product.manufacturer", "WebDroid"},
            {"ro.product.device", "webdroid"},
            {"ro.product.board", "webdroid"},
            {"ro.product.first_api_level", "37"},
            {"ro.product.cpu.abilist", "arm64-v8a,armeabi-v7a"},
            {"ro.product.cpu.abilist64", "arm64-v8a"},
            {"ro.product.cpu.abilist32", "armeabi-v7a"},
            {"ro.hardware", "webdroid"},
            {"ro.board.platform", "webdroid"},
            {"ro.build.id", "WebDroid17"},
            {"ro.build.type", "eng"},
            {"ro.build.tags", "dev-keys"},
            {"ro.build.version.release", "17"},
            {"ro.build.version.release_or_codename", "17"},
            {"ro.build.version.sdk", "37"},
            {"ro.build.version.sdk_full", "37.0"},
            {"ro.build.version.codename", "REL"},
            {"ro.build.version.all_codenames", "REL"}}}};
    wa::ui_jni::UiBridge ui;
    wa::system::MediaCodecs media;
    std::vector<StoppedActivity> activity_stack;
    std::string package_name, activity_class, activity_descriptor, application_class,
        application_descriptor, launch_activity, launch_descriptor, icon_name;
    uint32_t frames = 0, sequence = 0, icon_resource = 0, activity_revision = 0, frame_input_read = 0;
    uint64_t last_time = 0;
    size_t input_events = 0, draw_commands = 0, dex_files = 0, dex_classes = 0, dex_bytes = 0;
    unsigned long long on_create = 0, on_start = 0, on_resume = 0;
    double boot_ms = 0, dex_load_ms = 0;
    BootProfile boot_profile;
    std::string boot_profile_json;
    std::array<double, 120> frame_ms{};
    bool framework_loaded = false, fallback_loaded = false, boot_attempted = false, booted = false;
    bool natives_registered = false, process_exited = false;
    bool worker_pump = false;
#ifdef __EMSCRIPTEN__
    bool startup_pending = false;
    struct FrameError {
        int32_t status;
        std::string message;
    };
    std::optional<uint64_t> pending_browser_frame;
    std::optional<FrameError> waiting_worker_frame_error;
#endif
    bool icon_loaded = false, finishing = false, ime_focused = false, frame_pending = false;
};

std::unique_ptr<Session> session;
std::string last_error;

jboolean WebViewNavigate(JNIEnv* env, jclass, jint id, jstring url) {
    return wa::ui_jni::detail::CallSafely(env, [&]() -> jboolean {
        auto text = wa::ui_jni::detail::Utf8(env, url);
        if (id <= static_cast<jint>(kActivityLayer) || text.size() > WA_WEBVIEW_TEXT_CAPACITY ||
            (text != "about:blank" && !text.starts_with("https://") && !text.starts_with("http://") &&
             WebViewFilePath(text, session->package_name).empty()))
            return JNI_FALSE;
        auto& view = session->webviews[id];
        view.url = std::move(text);
        view.navigate = true;
        return JNI_TRUE;
    });
}

void WebViewPlace(JNIEnv* env, jclass, jint id, jint x, jint y, jint width, jint height) {
    wa::ui_jni::detail::CallSafely(env, [&] {
        const auto view = session->webviews.find(id);
        if (view == session->webviews.end()) return;
        view->second.layer = {.layer_id = static_cast<uint32_t>(id), .parent_id = kActivityLayer,
            .x = static_cast<float>(x), .y = static_cast<float>(y),
            .width = static_cast<float>(width), .height = static_cast<float>(height),
            .scale_x = 1, .scale_y = 1, .alpha = 1, .clip_w = static_cast<float>(width),
            .clip_h = static_cast<float>(height), .flags = WA_SF_VISIBLE | WA_SF_CLIP_BOUNDS,
            .surface_kind = WA_SF_SURFACE_IFRAME_WEBVIEW, .resource_id = static_cast<uint32_t>(id)};
    });
}

void WebViewClose(JNIEnv*, jclass, jint id) {
    const auto view = session->webviews.find(id);
    if (view != session->webviews.end()) view->second.url.clear();
}

void RegisterWebView(Session& s) {
    if (!s.vm.HasClass("Landroid/webkit/WebView;")) return;
    using wa::ui_jni::detail::Method;
    wa::ui_jni::detail::Register(s.vm, "android/webkit/WebView",
        Method<WebViewNavigate>(s.vm, "nativeNavigate", "(ILjava/lang/String;)Z"),
        Method<WebViewPlace>(s.vm, "nativePlace", "(IIIII)V"),
        Method<WebViewClose>(s.vm, "nativeClose", "(I)V"));
    s.ui.SetFrameDecorator([&s](auto*, const auto&, const auto&) { return s.DrawWebViews(); });
}

jstring LocalClockText(JNIEnv* env, jobject, jboolean date) {
    const auto now = std::time(nullptr);
    std::tm local{};
    if (!localtime_r(&now, &local)) return env->NewStringUTF("");

    char text[64]{};
    if (date) {
        std::strftime(text, sizeof(text), "%a, %b %d", &local);
    } else if (session->locale == "en-US") {
        std::snprintf(text, sizeof(text), "%d:%02d %s", (local.tm_hour + 11) % 12 + 1,
                      local.tm_min, local.tm_hour < 12 ? "AM" : "PM");
    } else {
        std::strftime(text, sizeof(text), "%H:%M", &local);
    }
    return env->NewStringUTF(text);
}

void RegisterClock(Session& s, std::string_view apk_dex_prefix) {
    constexpr auto descriptor = "Lcom/android/deskclock/DeskClock$ForegroundClock;";
    if (!s.vm.DexLocation(descriptor).starts_with(apk_dex_prefix)) return;
    using wa::ui_jni::detail::Method;
    wa::ui_jni::detail::Register(s.vm, "com/android/deskclock/DeskClock$ForegroundClock",
        Method<LocalClockText>(s.vm, "localText", "(Z)Ljava/lang/String;"));
}

template <class Call>
int32_t Api(const char* operation, Call call) {
    last_error.clear();
    try {
        const int32_t status = call();
        if (status < 0) last_error = std::string(operation) + " (" + std::to_string(status) + ")";
        return status;
    } catch (const wa::interp::ManagedException&) {
        auto& vm = session->vm;
        last_error = std::string(operation) + ": " + vm.ExceptionSummary();
        if (session->boot_attempted && !session->booted) {
            for (const auto& image : vm.GetGuestNativeImages()) {
                if (image.error.empty()) continue;
                if (last_error.size() + image.name.size() + image.error.size() + 3 > 4096) break;
                last_error += "\n" + image.name + ": " + image.error;
            }
        }
        for (const auto& frame : vm.ExceptionStackTrace()) {
            if (last_error.size() + frame.size() > 8192) break;
            last_error += "\n" + frame;
        }
        vm.ClearException();
        return WA_ERR_INVALID;
    } catch (const wa::interp::GuestProcessExit& exit) {
        session->process_exited = true;
        session->booted = false;
        session->vm.SyncGuestNativeFiles();
        last_error = "Guest process exited with status " + std::to_string(exit.status) + exit.trace;
        return WA_ERR_CANCELED;
    } catch (const std::bad_alloc&) {
        last_error = "Foreground process allocation failed";
#ifdef __EMSCRIPTEN__
        last_error += " (Wasm heap break " + std::to_string(reinterpret_cast<uintptr_t>(sbrk(0))) +
            " of " + std::to_string(emscripten_get_heap_size()) + " bytes)";
#endif
        return WA_ERR_NOMEM;
    } catch (const std::exception& error) {
        last_error = std::string(operation) + ": " + error.what();
        return WA_ERR_INVALID;
    }
}

template <class Call>
int32_t Prepared(const char* operation, Call call) {
    return Api(operation, [&]() -> int32_t {
        if (!session) return WA_ERR_NOENT;
        if (session->boot_attempted) return WA_ERR_BUSY;
        return call(*session);
    });
}

template <class Call>
int32_t Running(const char* operation, Call call) {
    return Api(operation, [&]() -> int32_t {
        if (!session || !session->booted) return WA_ERR_NOENT;
        return call(*session);
    });
}

bool SelectActivity(const ApkComponent& activity, std::string_view requested) {
    if (!activity.enabled) return false;
    if (!requested.empty()) return activity.name == requested;
    return activity.exported && std::ranges::any_of(activity.filters, [](const auto& filter) {
        return Contains(filter.actions, "android.intent.action.MAIN") &&
            Contains(filter.categories, "android.intent.category.LAUNCHER");
    });
}

} // namespace

#ifdef WA_FOREGROUND_TESTING
int32_t wa::system::RunForegroundProbe(ForegroundProbe probe, char* out, size_t cap) {
    return Running("Probe foreground VM", [&](Session& s) -> int32_t {
        ScopedHandleScope roots(s.vm);
        auto* activity = roots.Hold(s.Activity());
        if (!activity) return WA_ERR_NOENT;
        return CopyText(probe(s.vm, activity), out, cap);
    });
}

int32_t wa::system::RunForegroundVmProbe(ForegroundVmProbe probe) {
    return Api("Probe foreground VM", [&]() -> int32_t {
        if (!session) return WA_ERR_NOENT;
        probe(session->vm);
        return WA_OK;
    });
}
#endif

int32_t wa_system_app_create(int32_t width, int32_t height, int32_t dpi, const char* locale) {
    return Api("Create foreground process", [&]() -> int32_t {
        if (session) return WA_ERR_BUSY;
        if (!ValidDisplay(width, height, dpi) || !locale || !*locale) return WA_ERR_INVALID;
        session = std::make_unique<Session>(width, height, dpi, locale);
        return WA_OK;
    });
}

void wa_system_app_destroy() {
    if (session && session->natives_registered && !session->process_exited) {
        Api("Destroy stopped foreground activities", [] {
            session->DestroyActivityStack();
            return WA_OK;
        });
        Api("Destroy foreground process", [] {
            session->ui.DestroyActivity(session->vm);
            return WA_OK;
        });
        Api("Run foreground process shutdown hooks", [] {
            session->vm.RunShutdownHooks();
            return WA_OK;
        });
    }
    if (session) session->vm.ReleaseGuestNativeSource();
    session.reset();
    last_error.clear();
}

#ifdef __EMSCRIPTEN__
extern "C" void wa_system_app_flush_java_jit_cache() {
    if (session) session->vm.FlushDexWasmCache();
}

extern "C" EMSCRIPTEN_KEEPALIVE void wa_system_app_destroy_async() {
    const wa::dbt::BrowserEventLoopTurn turn;
    wa_system_app_destroy();
}
#endif

wa_sf_t* wa_system_app_sf_ctx() { return session ? session->scene.get() : nullptr; }

int32_t wa_system_app_load_framework_dex(const uint8_t* bytes, size_t size) {
    return Prepared("Load upstream framework DEX archive", [&](Session& s) -> int32_t {
        if (!bytes || !size) return WA_ERR_INVALID;
        if (s.framework_loaded) return WA_ERR_BUSY;
        s.vm.LoadDexArchive("aosp17_upstream_framework.jar", std::span(bytes, size));
        s.framework_loaded = true;
        return WA_OK;
    });
}

int32_t wa_system_app_load_framework_fallback_dex(const uint8_t* bytes, size_t size) {
    return Prepared("Load framework compatibility DEX", [&](Session& s) -> int32_t {
        if (!bytes || !size || !s.framework_loaded) return WA_ERR_INVALID;
        if (s.fallback_loaded) return WA_ERR_BUSY;
        s.vm.LoadFallbackDexFile("aosp17_framework_core.dex", {bytes, bytes + size});
        s.fallback_loaded = true;
        return WA_OK;
    });
}

int32_t wa_system_app_set_framework_res_apk(const uint8_t* bytes, size_t size) {
    return Prepared("Mount framework resources", [&](Session& s) -> int32_t {
        if (!bytes || !size) return WA_ERR_INVALID;
        s.framework_resources = std::make_unique<MountedApk>(std::span(bytes, size));
        return WA_OK;
    });
}

int32_t wa_system_app_install_package_catalog_apk(const char* name, const uint8_t* bytes, size_t size) {
    return Prepared("Index catalog APK", [&](Session& s) -> int32_t {
        if (!name || !*name || !bytes || !size) return WA_ERR_INVALID;
        Package package;
        const int32_t status = wa::system::ReadLauncherPackage({bytes, size}, s.locale.c_str(),
                                                               s.display.density_dpi, package.manifest);
        if (status != WA_OK) return status;
        package.mount = std::make_unique<MountedApk>(std::span(bytes, size));
        const auto key = package.manifest.package;
        s.catalog.insert_or_assign(key, std::move(package));
        return WA_OK;
    });
}

int32_t wa_system_app_install_package_catalog_apk_file(const char* name, const char* path) {
    return Prepared("Index catalog APK file", [&](Session& s) -> int32_t {
        if (!name || !*name || !path || !*path) return WA_ERR_INVALID;
        Package package;
        package.mount = std::make_unique<MountedApk>(MountedApk::BrowserFile{}, path);
        const auto status = wa::system::ReadLauncherPackage(package.mount->path(), s.locale.c_str(),
            s.display.density_dpi, package.manifest);
        if (status != WA_OK) return status;
        const auto key = package.manifest.package;
        s.catalog.insert_or_assign(key, std::move(package));
        return WA_OK;
    });
}

namespace {

void MountProcessFiles(Vm& vm, const std::string& process) {
    const auto mount = [&](std::string_view file, std::string_view data) {
        const auto bytes = std::span(reinterpret_cast<const uint8_t*>(data.data()), data.size());
        vm.MountReadOnlyFile("/proc/self/" + std::string(file), bytes);
        vm.MountReadOnlyFile("/proc/1/" + std::string(file), bytes);
    };
    mount("cmdline", std::string_view(process.c_str(), process.size() + 1));
    mount("cgroup", "0::/\n");
    // Linux truncates the comm field to 15 bytes. cmdline retains the package process name.
    auto comm = process.substr(0, 15);
    std::ranges::replace(comm, '\n', '?');
    mount("status", "Name:\t" + comm + "\nState:\tR (running)\nTgid:\t1\nPid:\t1\nPPid:\t0\n"
        "TracerPid:\t0\nUid:\t10000\t10000\t10000\t10000\nGid:\t10000\t10000\t10000\t10000\n");
    std::string stat = "1 (" + comm + ") R";
    for (int field = 4; field <= 52; ++field) {
        const int value = field == 5 || field == 6 || field == 20 ? 1 :
            field == 18 ? 20 : field == 8 ? -1 : 0;
        stat += ' ' + std::to_string(value);
    }
    mount("stat", stat + '\n');
    const auto maps = [&vm] { return vm.GuestNativeProcessMaps(); };
    vm.MountReadOnlyGeneratedFile("/proc/self/maps", maps);
    vm.MountReadOnlyGeneratedFile("/proc/1/maps", maps);
    vm.MountReadOnlyGeneratedFile("/proc/meminfo", [] {
        const auto memory = wa::interp::GetPlatformMemoryStats();
        return "MemTotal:\t" + std::to_string(memory.total / 1024) +
            " kB\nMemFree:\t" + std::to_string(memory.free / 1024) +
            " kB\nMemAvailable:\t" + std::to_string(memory.available / 1024) +
            " kB\nBuffers:\t0 kB\nCached:\t0 kB\nSwapTotal:\t0 kB\nSwapFree:\t0 kB\n";
    });
}

int32_t BootForeground(Session& s, Package package, const char* activity) {
    struct BootTimer {
        double& elapsed;
        Clock::time_point start = Clock::now();
        ~BootTimer() { elapsed = MillisecondsSince(start); }
    } timer{s.boot_ms};
#ifdef WA_PROFILE_BOOT_HOTSPOTS
    s.boot_profile.collect_hotspots = true;
#endif
    const BootProfile::Capture profile(s.boot_profile);
    const auto& pkg = package.manifest.package;
    const auto requested = wa::system::ActivityClassName(pkg, activity ? activity : "");
    const auto chosen = std::ranges::find_if(package.manifest.activities,
        [&](const auto& candidate) { return SelectActivity(candidate, requested); });
    if (chosen == package.manifest.activities.end()) return WA_ERR_NOENT;
#ifdef __EMSCRIPTEN__
    // WeChat 8.0.80 draws WelcomeActivity before the worker finishes loading
    // its startup images. Opening SettingsLanguageUI in that interval can
    // enter its action-bar setup with an uninitialized back button.
    s.startup_pending = wa::dbt::BrowserSocketsEnabled() && pkg == "com.tencent.mm" &&
        package.manifest.version_name == "8.0.80" && chosen->name == "com.tencent.mm.ui.LauncherUI";
#endif
    s.orientation = RequestedOrientation(chosen->screen_orientation);
    s.Resize(s.display.viewport_w, s.display.viewport_h, s.display.density_dpi);
    s.activity_class = chosen->name;
    s.activity_descriptor = Descriptor(chosen->target_activity.empty() ? chosen->name : chosen->target_activity);
    s.launch_activity = s.activity_class;
    s.launch_descriptor = s.activity_descriptor;
    s.package_name = pkg;
    s.application_class = package.manifest.application.empty() ? "android.app.Application" :
        package.manifest.application;
    s.application_descriptor = Descriptor(s.application_class);
    s.icon_resource = chosen->icon ? chosen->icon : package.manifest.icon;
    const std::string apk_path = package.mount->path();
    const auto process = package.manifest.process;
    s.vm.SetAndroidTargetSdkVersion(package.manifest.target_sdk);
    s.catalog.insert_or_assign(s.package_name, std::move(package));
    s.boot_attempted = true;

    s.vm.SetSystemProperty("org.wasmandroid.processName", process);
    const auto& data_package = s.package_name;
    if (data_package.empty() || data_package.starts_with('.') || data_package.ends_with('.') ||
        data_package.contains("..") ||
        data_package.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789._") != data_package.npos)
        return WA_ERR_INVALID;
    const auto data_root = std::string(kUserDataPath) + data_package;
#ifdef __EMSCRIPTEN__
    s.vm.SetAppDataDirectory(data_root);
#else
    s.app_data.Create();
    s.vm.SetAppDataDirectory(data_root, s.app_data.path);
#endif
    MountProcessFiles(s.vm, process);
    s.vm.MountReadOnlyHostFile(apk_path);
    const auto dex_start = Clock::now();
    {
        const BootProfile::Scope phase(BootProfile::Dex);
        s.vm.LoadApkDexFiles(apk_path);
    }
    s.dex_load_ms = MillisecondsSince(dex_start);
    const auto prefix = apk_path + '!';
    for (const auto& file : s.vm.GetDexStats().files) {
        if (!file.location.starts_with(prefix)) continue;
        ++s.dex_files;
        s.dex_classes += file.class_definitions;
        s.dex_bytes += file.bytes;
    }
    if (!s.vm.DexLocation(s.activity_descriptor).starts_with(prefix))
        throw std::invalid_argument("Launcher activity is absent from the APK DEX files");
    struct InflateCleanup {
        std::function<void()> trim;
        void Run() {
            if (trim) std::exchange(trim, {})();
        }
        ~InflateCleanup() { Run(); }
    } inflate_cleanup;
    const auto native_library_dir = wa::system::MountGuestApkLibraries(s.vm, apk_path, s.package_name,
                                                                      &inflate_cleanup.trim);
    s.ui.RegisterNatives(s.vm);
    s.natives_registered = true;
    s.ui.BindSurfaceFlinger(s.scene.get(), kActivityLayer);
    s.media.RegisterJava(s.vm);
    RegisterWebView(s);
    RegisterClock(s, prefix);
    s.ui.SetPackageCallbacks({
        .query_activities = [&s](const auto& intent) { return s.Query(intent); },
        .get_application = [&s](auto pkg, auto flags, auto user) {
            return s.GetApplication(pkg, flags, user);
        },
    });
    const auto record_lifecycle = [&] {
        s.on_create = s.vm.GetLinkedVirtualMethodStats(s.launch_descriptor, "onCreate",
                                                       "(Landroid/os/Bundle;)V").returned;
        s.on_start = s.vm.GetLinkedVirtualMethodStats(s.launch_descriptor, "onStart", "()V").returned;
        s.on_resume = s.vm.GetLinkedVirtualMethodStats(s.launch_descriptor, "onResume", "()V").returned;
    };
    const BootProfile::Scope java(BootProfile::Java);
    try {
        s.ui.LaunchActivity(s.vm, {.apk_path = apk_path, .class_name = s.activity_class,
            .locale = s.locale, .density_dpi = static_cast<int32_t>(s.display.density_dpi),
            .width = static_cast<int32_t>(s.display.viewport_w),
            .height = static_cast<int32_t>(s.display.viewport_h),
            .framework_resource_apk = s.framework_resources->path(), .native_library_dir = native_library_dir});
    } catch (...) {
        record_lifecycle();
        throw;
    }
    record_lifecycle();
    // Launch mounts a separate system Resources instance. Publish the display
    // before the first Looper dispatch, which can read it during view layout.
    s.UpdateSystemDisplay(s.display.viewport_w, s.display.viewport_h, s.display.density_dpi);
    {
        ScopedHandleScope roots(s.vm);
        auto* current = roots.Hold(s.Activity());
        if (!current) throw std::runtime_error("Activity finished during launch");
        s.activity_descriptor = current->type->descriptor;
        // SystemUI owns the bars outside the foreground scene.
        auto* window = roots.Hold(s.vm.CallVirtual(current, "getWindow", "()Landroid/view/Window;").ref());
        const std::array fit{Value::Int(0)};
        s.vm.CallVirtual(window, "setDecorFitsSystemWindows", "(Z)V", fit);
        auto* app = roots.Hold(s.vm.CallVirtual(current, "getApplication",
                                               "()Landroid/app/Application;").ref());
        auto* cls = roots.Hold(s.vm.CallVirtual(app, "getClass", "()Ljava/lang/Class;").ref());
        s.application_class = s.vm.StringUtf8(s.vm.CallVirtual(cls, "getName",
                                                                "()Ljava/lang/String;").ref());
        s.application_descriptor = Descriptor(s.application_class);
        s.ReadIcon(current);
    }
#ifndef __EMSCRIPTEN__
    // The host has no asynchronous worker pump during boot.
    s.vm.PumpNativeWorkers(std::chrono::milliseconds(5));
    s.vm.PumpManagedWorkers(std::chrono::milliseconds(6));
#endif
    // Publish the initial browser frame before pumping background work. A
    // guest JNI wait can yield and service frames only in the async pump.
    const BootProfile::Scope first_frame(BootProfile::FirstFrame);
    const int32_t frame = s.Draw(0);
    if (frame != WA_OK) return frame;
    // Keep the shared ZIP windows and mapped guest pages. Cold-start readers'
    // zlib checkpoints can be recreated when a later fault needs the entry.
    inflate_cleanup.Run();
    s.vm.Collect();
    s.booted = true;
    return WA_OK;
}

} // namespace

int32_t wa_system_app_boot_apk(const char* name, const uint8_t* bytes, size_t size, const char* activity) {
    return Prepared("Boot foreground APK", [&](Session& s) -> int32_t {
        if (!name || !*name || !bytes || !size || !s.framework_loaded || !s.fallback_loaded ||
            !s.framework_resources)
            return WA_ERR_INVALID;

        Package package;
        const auto status = wa::system::ReadLauncherPackage({bytes, size}, s.locale.c_str(),
                                                            s.display.density_dpi, package.manifest);
        if (status != WA_OK) return status;
        package.mount = std::make_unique<MountedApk>(std::span(bytes, size));
        return BootForeground(s, std::move(package), activity);
    });
}

int32_t wa_system_app_boot_apk_file(const char* name, const char* path, const char* activity) {
    return Prepared("Boot foreground APK file", [&](Session& s) -> int32_t {
        if (!name || !*name || !path || !*path || !s.framework_loaded || !s.fallback_loaded ||
            !s.framework_resources)
            return WA_ERR_INVALID;
        Package package;
        package.mount = std::make_unique<MountedApk>(MountedApk::BrowserFile{}, path);
        const auto status = wa::system::ReadLauncherPackage(package.mount->path(), s.locale.c_str(),
            s.display.density_dpi, package.manifest);
        if (status != WA_OK) return status;
        return BootForeground(s, std::move(package), activity);
    });
}

static int32_t TickForeground(int64_t nanos, bool browser_frame) {
    return Running("Tick foreground activity", [&](Session& s) -> int32_t {
        const auto start = Clock::now();
        // Keep drawing (and draining input) when a host clock repeats or moves backwards.
        if (nanos >= 0) s.last_time = std::max(s.last_time, static_cast<uint64_t>(nanos));
        s.media.Pump();
        wa_webview_event_t event{};
        while (!s.vm.MainThreadWaiting() && wa_webview_poll(s.scene.get(), &event) == 1) {
            if (event.status != WA_WEBVIEW_PAGE_LOADED || event.text_len > sizeof(event.text)) continue;
            const auto view = s.webviews.find(event.webview_id);
            const std::string_view payload(event.text, event.text_len);
            const auto separator = payload.find('\0');
            const auto url = payload.substr(0, separator);
            if (view == s.webviews.end() || view->second.url != url || view->second.submitted_url != url) continue;
            ScopedHandleScope roots(s.vm);
            auto* address = roots.Hold(s.vm.NewString(url));
            auto* title = separator == payload.npos ? nullptr : roots.Hold(s.vm.NewString(payload.substr(separator + 1)));
            s.vm.CallStatic("Landroid/webkit/WebView;", "dispatchEmbeddedPageLoaded",
                "(ILjava/lang/String;Ljava/lang/String;)V",
                std::array{Value::Int(event.webview_id), Value::Ref(address), Value::Ref(title)});
        }
        const int32_t status = s.Draw(s.last_time, browser_frame);
        if (status == WA_OK) {
            s.frame_input_read = static_cast<uint32_t>(s.input_events);
            const auto elapsed = MillisecondsSince(start);
            s.frame_ms[s.frames % s.frame_ms.size()] = elapsed;
#ifdef __EMSCRIPTEN__
            // A suspended worker pump can draw the frame in place of tickAsync.
            if (browser_frame) RecordBrowserFrameTick(elapsed);
#endif
            ++s.frames;
        }
        return status;
    });
}

int32_t wa_system_app_tick(int64_t nanos) {
    return TickForeground(nanos, false);
}

int32_t wa_system_app_pump_workers(void) {
    return Running("Pump foreground guest threads", [](Session& s) -> int32_t {
        using namespace std::chrono;
        s.worker_pump = true;
        s.media.Pump();
        const bool playing = s.media.HasVideoStreams();
#ifdef __EMSCRIPTEN__
        s.vm.SetGcLatencySensitive(playing);
        // Keep startup I/O off the drawing stack. During playback the regular
        // native turn arbitrates between I/O deadlines and media handoffs.
        if (!playing && s.vm.PumpNativeDeadlineWorkers(milliseconds(8))) {
            s.vm.PumpManagedWorkers(milliseconds(2));
            return 0;
        }
#endif
        s.vm.CollectIfNeeded();
        std::optional<Clock::time_point> native;
        if (playing) {
            // Service ready media handoffs before a managed call can hold
            // the foreground turn. Both producers get a turn during playback.
            native = s.vm.PumpNativeWorkers(milliseconds(9));
            s.vm.PumpManagedWorkers(milliseconds(3));
        } else {
            s.vm.PumpManagedWorkers(milliseconds(6));
            native = s.vm.PumpNativeWorkers(milliseconds(4));
        }
        const auto next_managed = s.vm.NextManagedWorkerWakeup();
        const auto wakeup = std::min(native.value_or(Clock::time_point::max()),
                                     next_managed.value_or(Clock::time_point::max()));
        if (wakeup == Clock::time_point::max()) return INT32_MAX;
        const auto now = Clock::now();
        if (wakeup <= now) return 0;
        return std::min<int64_t>(ceil<milliseconds>(wakeup - now).count(), INT32_MAX);
    });
}

#ifdef __EMSCRIPTEN__
extern "C" EMSCRIPTEN_KEEPALIVE int32_t wa_system_app_tick_async(uint64_t frame_time_ns) {
    const wa::dbt::BrowserEventLoopTurn turn;
    return TickForeground(frame_time_ns, true);
}

extern "C" EMSCRIPTEN_KEEPALIVE void wa_system_app_queue_frame(uint64_t frame_time_ns) {
    if (session && session->booted && !session->finishing) session->pending_browser_frame = frame_time_ns;
}

extern "C" EMSCRIPTEN_KEEPALIVE int32_t wa_system_app_pump_workers_async() {
    const wa::dbt::BrowserEventLoopTurn turn;
    if (!session || !session->booted) return wa_system_app_pump_workers();
    auto& s = *session;
    struct Reset {
        Session& session;
        ~Reset() {
            session.vm.SetWaitingWorkerFramePump({}, {});
            session.pending_browser_frame.reset();
            session.waiting_worker_frame_error.reset();
        }
    } reset{s};
    s.vm.SetWaitingWorkerFramePump(
        [&s] { return s.pending_browser_frame && *s.pending_browser_frame > s.last_time &&
                      !s.finishing && !s.waiting_worker_frame_error; },
        [&s] {
            const auto time = *std::exchange(s.pending_browser_frame, std::nullopt);
            // A suspended JNI call can keep the worker pump from reaching its
            // next collection boundary while these frames continue allocating.
            if (s.media.HasVideoStreams()) {
                s.vm.SetGcLatencySensitive(true);
                s.vm.CollectIfNeeded();
            }
            const auto status = TickForeground(time, true);
            if (status != WA_OK && status != WA_ERR_BUSY)
                s.waiting_worker_frame_error.emplace(status, std::move(last_error));
        });
    const auto delay = wa_system_app_pump_workers();
    if (!s.waiting_worker_frame_error) return delay;
    last_error = std::move(s.waiting_worker_frame_error->message);
    return s.waiting_worker_frame_error->status;
}
#endif

void wa_system_app_sync_data(void) {
    if (session) session->vm.SyncGuestNativeFiles();
}

void wa_system_app_sync_preferences(void) {
    if (session) session->vm.SyncGuestNativeFiles(true);
}

int32_t wa_system_app_resize(int32_t width, int32_t height, int32_t dpi) {
    return Api("Resize foreground activity", [&]() -> int32_t {
        if (!session) return WA_ERR_NOENT;
        if (!ValidDisplay(width, height, dpi)) return WA_ERR_INVALID;
        session->Resize(width, height, dpi);
        return WA_OK;
    });
}

int32_t wa_system_app_send_back() {
    return Running("Dispatch foreground Back", [](Session& s) -> int32_t {
        if (s.finishing) return 0;
        const auto time = Value::Long(s.last_time / 1'000'000);
        for (int action : {WA_ACTION_DOWN, WA_ACTION_UP}) {
            const Value args[] = {time, Value::Int(action), Value::Int(kBack), Value::Int(0)};
            s.vm.CallStatic(kUiRuntime, "dispatchKey", "(JIII)Z", args);
        }
        s.ApplyActivityRequests();
        s.ObserveActivity();
        return s.finishing ? 0 : 1;
    });
}

int32_t wa_system_app_state_json(char* out, size_t cap) {
    return Api("Read foreground state", [&]() -> int32_t {
        if (!session) return WA_ERR_NOENT;
        return CopyText(session->Describe(), out, cap);
    });
}

int32_t wa_system_app_frame_info(wa_system_app_frame_info_t* out) {
    if (!session || !out) return WA_ERR_INVALID;
    const auto& s = *session;
#ifdef __EMSCRIPTEN__
    // A frame can fail while the guest worker pump is still suspended.
    if (s.waiting_worker_frame_error) return s.waiting_worker_frame_error->status;
#endif
    *out = {
        static_cast<uint32_t>((s.finishing ? WA_APP_FINISHING : 0) |
            (s.ime_focused ? WA_APP_IME_FOCUSED : 0) |
            (s.media.HasVideoStreams() ? WA_APP_VIDEO_ACTIVE : 0) |
            (s.vm.MainThreadWaiting() ? WA_APP_MAIN_WAITING : 0)),
        static_cast<uint32_t>(s.orientation), s.frame_input_read, s.frames, s.activity_revision,
    };
    return WA_OK;
}

int32_t wa_system_app_read_webview_file(uint32_t id, const char* url, uint8_t* out, size_t cap) {
    return Api("Read foreground WebView file", [&]() -> int32_t {
        if (!session) return WA_ERR_NOENT;
        if (!url || (!out && cap)) return WA_ERR_INVALID;
        const auto view = session->webviews.find(id);
        if (view == session->webviews.end() || !view->second.submitted_url.starts_with("file://")) {
            return WA_ERR_NOENT;
        }
        const auto path = WebViewFilePath(url, session->package_name);
        if (path.empty()) return WA_ERR_INVALID;
        if (path.starts_with(kAssetPath)) {
            const auto package = session->catalog.find(session->package_name);
            if (package == session->catalog.end()) return WA_ERR_NOENT;
            ZipArchiveHandle handle;
            if (OpenArchive(package->second.mount->path(), &handle) != 0) return WA_ERR_INTERNAL;
            const std::unique_ptr<ZipArchive, decltype(&CloseArchive)> archive(handle, CloseArchive);
            const auto name = "assets/" + path.substr(kAssetPath.size());
            ZipEntry64 entry;
            if (FindEntry(archive.get(), name, &entry) != 0) return WA_ERR_NOENT;
            const int32_t size = WebViewFileSize(entry.uncompressed_length, out, cap);
            if (size > 0 && out && ExtractToMemory(archive.get(), &entry, out, size) != 0) return WA_ERR_INTERNAL;
            return size;
        }
        if (const auto bytes = session->vm.ReadGuestFile(path)) {
            const int32_t size = WebViewFileSize(bytes->size(), out, cap);
            if (size > 0 && out) std::memcpy(out, bytes->data(), size);
            return size;
        }
        // Native code can create symlinks. A WebView file must remain in the app's data directory.
        const auto& vm = session->Jni().Vm();
        if (!vm.IsAppDataPath(path)) return WA_ERR_NOENT;
        std::error_code error;
        const auto resolved = std::filesystem::canonical(vm.AppDataBackingPath(path), error).string();
        const auto root = vm.AppDataBackingPath(vm.app_data_directory) + '/';
        if (error || !resolved.starts_with(root) || !std::filesystem::is_regular_file(resolved, error))
            return WA_ERR_NOENT;
        const auto length = std::filesystem::file_size(resolved, error);
        if (error) return WA_ERR_INTERNAL;
        const int32_t size = WebViewFileSize(length, out, cap);
        if (size <= 0 || !out) return size;
        const std::unique_ptr<std::FILE, decltype(&std::fclose)> file(std::fopen(resolved.c_str(), "rb"), std::fclose);
        return file && std::fread(out, 1, size, file.get()) == static_cast<size_t>(size) ? size : WA_ERR_INTERNAL;
    });
}

int32_t wa_system_app_last_error(char* out, size_t cap) {
#ifdef __EMSCRIPTEN__
    if (session && session->waiting_worker_frame_error)
        return CopyText(session->waiting_worker_frame_error->message, out, cap);
#endif
    return CopyText(last_error, out, cap);
}
