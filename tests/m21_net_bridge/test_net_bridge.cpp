#include "wasmandroid/softmmu_linker.h"

#include <cstdio>
#include <cstring>
#include <initializer_list>
#include <memory>
#include <span>
#include <emscripten.h>

namespace {

using Mmu = std::unique_ptr<wa_softmmu_t, decltype(&wa_softmmu_destroy)>;
using Dbt = std::unique_ptr<wa_dbt_t, decltype(&wa_dbt_destroy)>;
constexpr uint64_t kGuestScratch = 0x30000000;
constexpr size_t kScratchBytes = 64 * 1024;
Mmu mmu(nullptr, wa_softmmu_destroy);
Dbt dbt(nullptr, wa_dbt_destroy);
std::span<const uint8_t> guest_elf;

int64_t ReadElf(void*, uint32_t file, void* data, size_t size, uint64_t offset) {
    if (file != 1 || offset > guest_elf.size() || size > guest_elf.size() - offset) return WA_ERR_FAULT;
    std::memcpy(data, guest_elf.data() + offset, size);
    return size;
}

int Call(const char* symbol, std::initializer_list<uint64_t> args) {
    uint64_t pc = 0, value = 0;
    int status = wa_dbt_find_symbol(dbt.get(), symbol, &pc);
    if (status == WA_OK) status = wa_dbt_call(dbt.get(), pc, args.begin(), args.size(), &value);
    if (status == WA_OK) return static_cast<int32_t>(value);
    std::fprintf(stderr, "%s failed in DBT (%d)\n", symbol, status);
    return -10000 + status;
}

} // namespace

extern "C" {

EMSCRIPTEN_KEEPALIVE int wa_m21_net_load(const uint8_t* elf, size_t size) {
    dbt.reset();
    guest_elf = {elf, size};
    mmu.reset(wa_softmmu_create(ReadElf, nullptr));
    if (!mmu) return WA_ERR_NOMEM;
    dbt.reset(wa_dbt_create(WA_ARCH_ARM64, mmu.get()));
    if (!dbt) return WA_ERR_NOMEM;
    const int status = wa_softmmu_map_anon(mmu.get(), kGuestScratch, kScratchBytes, WA_PROT_READ | WA_PROT_WRITE);
    if (status != WA_OK) return status;
    uint64_t base = 0;
    return wa_dbt_load_elf(dbt.get(), 1, elf, size, 0x12000000, &base);
}

EMSCRIPTEN_KEEPALIVE int wa_m21_net_http(uint32_t port, uint32_t unused_port) {
    return Call("wa_guest_http", {port, unused_port});
}

EMSCRIPTEN_KEEPALIVE int wa_m21_net_open(uint32_t port) { return Call("wa_guest_open", {port}); }

EMSCRIPTEN_KEEPALIVE int wa_m21_net_dns(const char* name, size_t length, uint8_t* ipv4) {
    if (!length || length > 256 || name[length - 1] ||
        wa_softmmu_write(mmu.get(), kGuestScratch, name, length) != WA_OK) return WA_ERR_FAULT;
    const uint64_t address = kGuestScratch + 256;
    const int status = Call("wa_guest_dns", {kGuestScratch, address});
    if (status == 0 && wa_softmmu_read(mmu.get(), address, ipv4, 4) != WA_OK) return WA_ERR_FAULT;
    return status;
}

EMSCRIPTEN_KEEPALIVE int wa_m21_net_send(uint32_t fd, const void* data, size_t size) {
    if (size > kScratchBytes || wa_softmmu_write(mmu.get(), kGuestScratch, data, size) != WA_OK) return -10000;
    return Call("wa_guest_send", {fd, kGuestScratch, size});
}

EMSCRIPTEN_KEEPALIVE int wa_m21_net_recv(uint32_t fd, void* data, size_t size) {
    if (size > kScratchBytes) return -10000;
    const int received = Call("wa_guest_recv", {fd, kGuestScratch, size});
    if (received > 0 && wa_softmmu_read(mmu.get(), kGuestScratch, data, received) != WA_OK) return -10000;
    return received;
}

EMSCRIPTEN_KEEPALIVE int wa_m21_net_close(uint32_t fd) { return Call("wa_guest_close", {fd}); }

EMSCRIPTEN_KEEPALIVE void wa_m21_net_destroy() {
    dbt.reset();
    mmu.reset();
    guest_elf = {};
}

}
