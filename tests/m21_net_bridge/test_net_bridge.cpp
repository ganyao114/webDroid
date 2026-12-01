#include "wasmandroid/softmmu_linker.h"
#include "../../runtime/linker_ffi/bionic_internal.h"

#include <array>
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

bool TestFirstReactorWait() {
    using namespace wa::dbt;
    uint64_t routine = 0;
    if (wa_dbt_find_symbol(dbt.get(), "wa_guest_return_argument", &routine) != WA_OK) return false;
    auto& state = *dbt->bionic;
    const std::array ids{state.next_thread++, state.next_thread++, state.next_thread++, state.next_thread++};
    for (const auto id : ids) {
        auto& worker = state.threads[id];
        worker.id = id;
        if (StartThread(*dbt, worker, routine, id) != WA_OK) return false;
    }
    auto& reactor = state.threads.at(ids[0]);
    auto& playback = state.threads.at(ids[1]);
    auto& relay = state.threads.at(ids[2]);
    auto& producer = state.threads.at(ids[3]);
    const auto epoll = wa_kern_fd_table_epoll_create(state.fds.get(), 0);
    if (epoll < 0) return false;
    reactor.fd_wait = wa::fd::get(state.fds.get(), epoll);
    reactor.epoll_wait_set = reactor.fd_wait;
    reactor.fd_epoch = reactor.fd_wait->epoch.load();
    reactor.wait = {WaitKind::Epoll, reinterpret_cast<uintptr_t>(reactor.fd_wait.get())};
    playback.audio_queue_worker = true;
    {
        ScopedCurrentThread current(*dbt, reactor);
        NoteWorkerWake(*dbt, playback);
        NoteWorkerWake(*dbt, relay);
    }
    {
        ScopedCurrentThread current(*dbt, relay);
        NoteWorkerWake(*dbt, producer);
    }

    // The reactor has already posted work and parked when the first waiter
    // arrives. There is no producer history for this condition yet.
    NoteBrowserSocketRead(*dbt);
    const auto deadline = Clock::now() + std::chrono::milliseconds(1200);
    state.main.resumable = true;
    dbt->defer_callbacks = true;
    bool parked = false;
    try {
        Park(*dbt, WaitKind::Cond, kGuestScratch, deadline);
    } catch (const GuestFault& fault) {
        parked = fault.status == kThreadParked;
    }
    dbt->defer_callbacks = false;
    const bool promoted = parked && state.main.wait.reactor_condition && !state.main.wait.wake_dependency &&
        relay.notification_deadline == deadline && producer.notification_deadline == deadline &&
        playback.notification_deadline == kNoDeadline;
    const bool serviced = promoted && RunReadyWorker(*dbt, WorkerSelection::Deadline) &&
        RunReadyWorker(*dbt, WorkerSelection::Deadline) && relay.exited && producer.exited && !playback.exited;
    state.main.wait = {};
    state.main.resumable = false;
    for (const auto id : ids) {
        auto& worker = state.threads.at(id);
        if (!worker.exited) ReleaseThread(*dbt, worker);
        state.threads.erase(id);
    }
    return wa_kern_fd_table_close(state.fds.get(), epoll) == WA_OK && serviced;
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
    const int status = Call("wa_guest_http", {port, unused_port});
    if (status || TestFirstReactorWait()) return status;
    std::fprintf(stderr, "The first reactor wait did not prioritize its notified workers\n");
    return WA_ERR_INTERNAL;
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
