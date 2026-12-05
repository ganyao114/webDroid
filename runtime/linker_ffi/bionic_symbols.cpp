#include "bionic_crypto.h"
#include "bionic_internal.h"
#include "guest_format.h"
#include "softmmu_internal.h"

#include <cerrno>
#include <unistd.h>
#include <utility>

namespace wa::dbt {

void RegisterOpenSl(wa_dbt& dbt);
void DestroyOpenSl(BionicState& bionic);

namespace {

template <bool FromVaList, unsigned Offset = 0> void LogPrint(wa_host_call_ctx_t& ctx) {
    const GuestMemory memory(ctx);
    const auto tag = ctx.args[Offset + 1] ? memory.String(ctx.args[Offset + 1], 255, true) : "Android";
    const auto output = FormatGuest(ctx, ctx.args[Offset + 2], Offset + 3,
                                    FromVaList ? std::optional(ctx.args[Offset + 3]) : std::nullopt, 4095);
    std::fprintf(ctx.args[Offset] >= 6 ? stderr : stdout, "[%s] %s\n", tag.c_str(), output.c_str());
    ctx.ret0 = 1;
}

void LogWrite(wa_host_call_ctx_t& ctx) {
    const GuestMemory memory(ctx);
    const auto tag = ctx.args[1] ? memory.String(ctx.args[1], 255, true) : "Android";
    const auto output = memory.String(ctx.args[2], 4095, true);
    std::fprintf(ctx.args[0] >= 6 ? stderr : stdout, "[%s] %s\n", tag.c_str(), output.c_str());
    ctx.ret0 = 1;
}

void EabiAtExit(wa_host_call_ctx_t& ctx) {
    std::lock_guard lock(ctx.dbt->runtime_meta_mutex);
    ctx.dbt->exit_handlers.push_back({ctx.args[1], ctx.args[0], ctx.args[2]});
}

template <int Operation> void Guard(wa_host_call_ctx_t& ctx) {
    auto& dbt = *ctx.dbt;
    auto& caller = *CurrentThread(dbt);
    const GuestMemory memory(ctx);
    auto& owners = dbt.bionic->once_owners;
    const auto address = ctx.args[0];
    if constexpr (Operation == 0) {
        for (;;) {
            {
                std::lock_guard lock(dbt.runtime_meta_mutex);
                if (memory.Read<uint8_t>(address) & 1) {
                    caller.wait = {};
                    return;
                }
                const auto [owner, inserted] = owners.try_emplace(address, caller.id);
                if (inserted) {
                    caller.wait = {};
                    ctx.ret0 = 1;
                    return;
                }
                if (owner->second == caller.id) throw GuestFault{WA_ERR_BUSY};
                ArmWait(dbt, WaitKind::Guard, address);
            }
            if (Park(dbt, WaitKind::Guard, address)) throw GuestFault{WA_ERR_BUSY};
        }
    } else {
        std::lock_guard lock(dbt.runtime_meta_mutex);
        memory.Write<uint8_t>(address, Operation == 1);
        owners.erase(address);
        Wake(dbt, WaitKind::Guard, address);
    }
}

void Abort(wa_host_call_ctx_t& ctx) {
    std::string message;
    {
        std::lock_guard lock(ctx.dbt->runtime_meta_mutex);
        message = ctx.dbt->bionic->abort_message;
    }
    if (!message.empty()) std::fprintf(stderr, "Guest abort: %s\n", message.c_str());
    throw GuestFault{WA_ERR_FAULT};
}

void AbortMessage(wa_host_call_ctx_t& ctx) {
    std::lock_guard lock(ctx.dbt->runtime_meta_mutex);
    ctx.dbt->bionic->abort_message = GuestMemory(ctx).String(ctx.args[0], 4096, true);
}

void LogAssert(wa_host_call_ctx_t& ctx) {
    const GuestMemory mem(ctx);
    const auto tag = ctx.args[1] ? mem.String(ctx.args[1], 255, true) : "Android";
    const auto message = ctx.args[2] ? FormatGuest(ctx, ctx.args[2], 3, std::nullopt, 4095) :
        ctx.args[0] ? "Assertion failed: " + mem.String(ctx.args[0], 4095, true) : "Assertion failed";
    {
        std::lock_guard lock(ctx.dbt->runtime_meta_mutex);
        ctx.dbt->bionic->abort_message = '[' + tag + "] " + message;
    }
    Abort(ctx);
}

void RegisterAtFork(wa_host_call_ctx_t&) {
    // Guest processes have no fork entry point.
}

std::optional<std::string_view> Property(const wa_dbt& dbt, std::string_view name) {
    if (const auto& read = dbt.bionic->read_system_property) {
        if (auto property = read(name)) return property;
    }
    if (name == "ro.build.version.sdk") return "37";
    return std::nullopt;
}

constexpr size_t kMaxPropertyName = 31, kMaxPropertyValue = 91;

void WritePropertyString(const GuestMemory& mem, uint64_t address, std::string_view value) {
    mem.Write(address, value.data(), value.size());
    mem.Write<uint8_t>(address + value.size(), 0);
}

void PropertyGet(wa_host_call_ctx_t& ctx) {
    const GuestMemory mem(ctx);
    const auto name = mem.String(ctx.args[0]);
    const auto value = Property(*ctx.dbt, name).value_or("").substr(0, kMaxPropertyValue);
    WritePropertyString(mem, ctx.args[1], value);
    ctx.ret0 = value.size();
}

uint64_t PropertyHandle(wa_dbt& dbt, std::string_view name) {
    if (!Property(dbt, name)) return 0;
    // The prop_info identity is stable for the lifetime of this guest process.
    const auto handle = InternString(dbt, name);
    std::lock_guard lock(dbt.runtime_meta_mutex);
    dbt.bionic->property_handles.try_emplace(handle, GuestProperty{.name = std::string(name)});
    return handle;
}

void PropertyFind(wa_host_call_ctx_t& ctx) {
    const auto name = GuestMemory(ctx).String(ctx.args[0]);
    ctx.ret0 = PropertyHandle(*ctx.dbt, name);
}

void PropertyForeach(wa_host_call_ctx_t& ctx) {
    auto& dbt = *ctx.dbt;
    if (!ctx.args[0]) return Fail(ctx, EINVAL);
    std::set<std::string> names{"ro.build.version.sdk"};
    if (const auto& list = dbt.bionic->list_system_properties) {
        const auto extra = list();
        names.insert(extra.begin(), extra.end());
    }
    for (const auto& name : names) {
        const auto handle = PropertyHandle(dbt, name);
        if (!handle) continue;
        const uint64_t args[]{handle, ctx.args[1]};
        uint64_t ignored;
        CheckGuest(wa_dbt_call(&dbt, ctx.args[0], args, 2, &ignored));
    }
}

void PropertyRead(wa_host_call_ctx_t& ctx) {
    const auto& dbt = *ctx.dbt;
    std::lock_guard lock(dbt.runtime_meta_mutex);
    const auto entry = dbt.bionic->property_handles.find(ctx.args[0]);
    if (entry == dbt.bionic->property_handles.end()) return Fail(ctx, EINVAL);
    const std::string_view name = entry->second.name;
    const auto value = Property(dbt, name).value_or("").substr(0, kMaxPropertyValue);
    const GuestMemory mem(ctx);
    if (ctx.args[1]) WritePropertyString(mem, ctx.args[1], name.substr(0, kMaxPropertyName));
    WritePropertyString(mem, ctx.args[2], value);
    ctx.ret0 = value.size();
}

void PropertyReadCallback(wa_host_call_ctx_t& ctx) {
    auto& dbt = *ctx.dbt;
    GuestProperty property;
    {
        std::lock_guard lock(dbt.runtime_meta_mutex);
        const auto entry = dbt.bionic->property_handles.find(ctx.args[0]);
        if (entry == dbt.bionic->property_handles.end() || !ctx.args[1]) throw GuestFault{WA_ERR_FAULT};
        auto& stored = entry->second;
        const auto value = Property(dbt, stored.name).value_or("");
        if (stored.value != value) {
            stored.value = value;
            stored.serial += 2;
        }
        property = stored;
    }
    const GuestMemory mem(ctx);
    GuestBuffer name(dbt, property.name.size() + 1);
    GuestBuffer snapshot(dbt, property.value.size() + 1);
    mem.Write(name.address, property.name.c_str(), property.name.size() + 1);
    mem.Write(snapshot.address, property.value.c_str(), property.value.size() + 1);
    const uint64_t args[]{ctx.args[2], name.address, snapshot.address, property.serial};
    uint64_t ignored;
    CheckGuest(wa_dbt_call(&dbt, ctx.args[1], args, 4, &ignored));
}

} // namespace

void Register(wa_dbt& dbt, std::string_view library, std::span<const Builtin> bindings) {
    for (const auto& binding : bindings)
        CheckGuest(RegisterHost(dbt, library, binding.name, binding.function, nullptr, true));
}

BionicState::~BionicState() {
    DestroyGuestCrypto(*this);
    DestroyOpenSl(*this);
    FlushSharedMappings();
    for (const auto& [address, stream] : files)
        if (stream.owned)
            std::fclose(stream.host);
    for (const auto& [address, dir] : directories)
        if (dir.host) closedir(dir.host);

}

uint64_t CopyString(wa_dbt& dbt, std::string_view text) {
    const auto address = AllocateGuest(dbt, text.size() + 1);
    if (!address)
        throw GuestFault{WA_ERR_NOMEM};
    GuestMemory mem(dbt.mmu, dbt.arch);
    mem.Write(address, text.data(), text.size());
    mem.Write<uint8_t>(address + text.size(), 0);
    return address;
}

uint64_t InternString(wa_dbt& dbt, std::string_view text) {
    std::lock_guard lock(dbt.bionic->strings_mutex);
    auto& strings = dbt.bionic->strings;
    const auto found = strings.find(text);
    if (found != strings.end())
        return found->second;
    const auto address = CopyString(dbt, text);
    strings.emplace(text, address);
    return address;
}

void RegisterSupplementalBuiltins(wa_dbt& dbt) {
    const Builtin log[] = {
        {"__android_log_write", Dispatch<LogWrite>},
        {"__android_log_print", Dispatch<LogPrint<false>>},
        {"__android_log_vprint", Dispatch<LogPrint<true>>},
        {"__android_log_buf_print", Dispatch<LogPrint<false, 1>>},
        {"__android_log_assert", Dispatch<LogAssert>},
    };
    Register(dbt, "liblog.so", log);
    const Builtin libc[] = {
        {"abort", Dispatch<Abort>},
        {"android_set_abort_message", Dispatch<AbortMessage>},
        {"__system_property_get", Dispatch<PropertyGet>},
        {"__system_property_find", Dispatch<PropertyFind>},
        {"__system_property_foreach", Dispatch<PropertyForeach>},
        {"__system_property_read", Dispatch<PropertyRead>},
        {"__system_property_read_callback", Dispatch<PropertyReadCallback>},
        {"__aeabi_atexit", Dispatch<EabiAtExit>},
        {"__register_atfork", Dispatch<RegisterAtFork>},
        {"__cxa_guard_acquire", Dispatch<Guard<0>>},
        {"__cxa_guard_release", Dispatch<Guard<1>>},
        {"__cxa_guard_abort", Dispatch<Guard<2>>},
    };
    Register(dbt, "libc.so", libc);
    RegisterPthread(dbt);
    RegisterStdio(dbt);
    RegisterLocale(dbt);
    RegisterPosix(dbt);
    RegisterFiles(dbt);
    RegisterNetwork(dbt);
    RegisterStrings(dbt);
    RegisterMath(dbt);
    RegisterDynamicLinker(dbt);
    RegisterGraphics(dbt);
    RegisterOpenSl(dbt);
    RegisterNativeLooper(dbt);
    RegisterTimedPthread(dbt);
}

} // namespace wa::dbt
