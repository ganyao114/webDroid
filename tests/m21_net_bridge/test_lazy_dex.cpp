#include "art_interp.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <stdexcept>
#include <string_view>

#ifdef __EMSCRIPTEN__
#include <emscripten.h>

EM_JS(void, IndexedApk, (), { Module['onIndexed']?.(); });
#endif

namespace {

using Clock = std::chrono::steady_clock;
double Millis(Clock::time_point start) {
    return std::chrono::duration<double, std::milli>(Clock::now() - start).count();
}

void Check(bool condition, const char* message) {
    if (!condition) throw std::runtime_error(message);
}

void Probe(const char* path, bool douyin) {
    const size_t dex_files = douyin ? 54 : 18;
    const size_t dex_classes = douyin ? 570034 : 255001;
    const size_t dex_bytes = douyin ? 470850788 : 191163220;
    const char* first = douyin ? "CdnTrackerInfo" : "a16/n";
    const char* last = douyin ? "O/O" : "J/N";
    const auto descriptor = [](std::string_view name) { return "L" + std::string(name) + ';'; };
    wa::interp::Vm vm;
    const auto start = Clock::now();
    vm.LoadApkDexFiles(path);
    const double cold_ms = Millis(start);
#ifdef __EMSCRIPTEN__
    IndexedApk();
#endif
    const auto indexed = vm.GetDexStats();
    Check(indexed.files.size() == dex_files, "DEX file count");
    size_t definitions = 0, bytes = 0;
    for (const auto& shard : indexed.files) {
        definitions += shard.class_definitions;
        bytes += shard.bytes;
        Check(!shard.loaded, "Indexed shard already resident");
    }
    Check(definitions == dex_classes && bytes == dex_bytes, "APK DEX metadata count");
    Check(indexed.loaded_dex_files == 0 && indexed.loaded_dex_bytes == 0, "No DEX bytes resident after indexing");
    Check(vm.HasClass(descriptor(first)) && vm.HasClass(descriptor(last)), "Descriptors indexed");
    Check(vm.DexLocation(descriptor(first)) == std::string(path) + "!classes.dex", "Primary DEX location");
    Check(vm.DexLocation(descriptor(last)) == std::string(path) + "!classes" + std::to_string(dex_files) + ".dex",
          "Secondary DEX location");
    Check(vm.GetDexStats().loaded_dex_files == 0, "Descriptor lookup materialized a shard");

    const auto link = Clock::now();
    auto* env = vm.JniEnv();
    for (unsigned i = 0; i < 2; ++i) {
        auto cls = env->FindClass(last);
        Check(cls, "Could not link secondary DEX class");
        env->DeleteLocalRef(cls);
        const auto resolved = vm.GetDexStats();
        Check(resolved.loaded_dex_files == 1 && resolved.files.back().loaded &&
              resolved.loaded_dex_bytes == indexed.files.back().bytes, "First demand load used the wrong shard");
    }
    auto cls = env->FindClass(first);
    Check(cls, "Could not link primary DEX class");
    env->DeleteLocalRef(cls);
    const auto resident = vm.GetDexStats();
    Check(resident.files.size() == indexed.files.size() && resident.indexed_classes == indexed.indexed_classes,
          "Materialization changed index metadata");
    Check(resident.loaded_dex_files == 2 && resident.files.front().loaded &&
          resident.loaded_dex_bytes == indexed.files.front().bytes + indexed.files.back().bytes,
          "Each requested shard should stay resident exactly once");
    std::printf("dexFiles=%zu dexClasses=%zu dexBytes=%zu indexMs=%.3f loadedAfterIndex=0 "
                "loadedDexFiles=%zu loadedDexBytes=%zu linkMs=%.3f\n",
                dex_files, definitions, bytes, cold_ms, resident.loaded_dex_files,
                resident.loaded_dex_bytes, Millis(link));
}

} // namespace

#ifdef __EMSCRIPTEN__
extern "C" EMSCRIPTEN_KEEPALIVE int wa_m21_probe_dex(const char* path, int douyin) {
#else
int main(int argc, char** argv) {
    if (argc != 2) return 1;
    const char* path = argv[1];
    if (!std::filesystem::exists(path)) return 77;
    const bool douyin = std::string_view(path).ends_with("douyin_arm64.apk");
#endif
    try {
        Probe(path, douyin);
        return 0;
    } catch (const std::exception& error) {
        std::fprintf(stderr, "%s\n", error.what());
        return 1;
    }
}
