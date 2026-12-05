#include "native_workers.h"

#include "wasm_jit.h"

#include <cerrno>
#include <emscripten.h>
#include <emscripten/threading.h>
#include <pthread.h>

// Emscripten's allocator and libc locks use their own futex entry point.
extern "C" int __real_emscripten_futex_wait(volatile void*, uint32_t, double);
extern "C" int __wrap_emscripten_futex_wait(volatile void* address, uint32_t expected, double timeout) {
    if (!wa_kern_is_ui_thread()) return __real_emscripten_futex_wait(address, expected, timeout);
    const auto* word = static_cast<volatile uint32_t*>(address);
    if (__atomic_load_n(word, __ATOMIC_ACQUIRE) != expected) return -EWOULDBLOCK;
    if (timeout == 0) return -ETIMEDOUT;
    emscripten_main_thread_process_queued_calls();
    return 0; // Let libc recheck the lock or its absolute deadline.
}

namespace wa::dbt {
namespace {

unsigned worker_count = 0;

EM_JS_DEPS(wa_native_worker_threads, "$PThread");

EM_JS(void, OpenOwnerBus, (wa_dbt* owner, const uint32_t* signal), {
    const buses = Module['waDbtNativeBuses'] ||= new Map();
    const bus = { ports: [], units: new Map(), ownerThread: true };
    buses.set(owner, bus);
    const wake = Module['waDbtNativeWake'];
    if (!wake) return;
    const word = signal >>> 2;
    void (async () => {
        let observed = Atomics.load(HEAP32, word);
        while (buses.get(owner) === bus) {
            await Atomics.waitAsync(HEAP32, word, observed).value;
            if (buses.get(owner) !== bus) break;
            observed = Atomics.load(HEAP32, word);
            wake();
        }
    })();
});

// MessagePorts carry compiled modules directly between workers. Each worker
// joins the mesh before its first scheduling turn.
EM_JS(void, ConnectWorkers, (wa_dbt* owner, const pthread_t* threads, unsigned count,
                             const uint32_t* network_signal), {
    const bus = Module['waDbtNativeBuses'].get(owner);
    const peers = Array.from({ length: count }, (_, i) => PThread.pthreads[HEAPU32[(threads >>> 2) + i]]);
    const ports = peers.map(() => []);
    function receive({ data }) {
        const filter = Module['waDbtJitPcFilters']?.get(owner);
        for (const unit of data) {
            const old = bus.units.get(unit.pc);
            if (!old || old.generation <= unit.generation) {
                bus.units.set(unit.pc, unit);
                filter?.receive(unit);
            }
        }
    }
    for (let i = 0; i < count; ++i) {
        const channel = new MessageChannel();
        channel.port1.onmessage = receive;
        bus.ports.push(channel.port1);
        ports[i].push(channel.port2);
        for (let j = 0; j < i; ++j) {
            const pair = new MessageChannel();
            ports[i].push(pair.port1);
            ports[j].push(pair.port2);
        }
    }
    if (count && network_signal && typeof Module['waNetBridge']?.setGuestPoolActive === 'function') {
        bus.guestPool = true;
        Module['waNetBridge'].setGuestPoolActive(owner, true);
    }
    for (let i = 0; i < count; ++i) peers[i].postMessage({
        waDbtOwner: owner, ports: ports[i], apk: Module['waDbtApkHandle'],
        networkSignal: network_signal,
    }, ports[i]);
});

EM_JS(void, CloseBus, (wa_dbt* owner), {
    const buses = Module['waDbtNativeBuses'];
    const bus = buses?.get(owner);
    if (!bus) return;
    buses.delete(owner);
    if (bus.guestPool) Module['waNetBridge']?.setGuestPoolActive?.(owner, false);
    if (bus.networkWord) Atomics.notify(HEAP32, bus.networkWord);
    for (const port of bus.ports) port.close();
    bus.apk?.close();
    if (bus.apk) delete Module['waDbtApkAccess'];
});

EM_JS(void, StartWorkerLoop, (wa_dbt* owner, NativeWorker* worker, const uint32_t* signal), {
    const word = signal >>> 2;
    const turns = new MessageChannel();
    const schedule = () => turns.port2.postMessage(0);
    const run = () => {
        // Clear the signal before checking the queues and stop state. A
        // notification after the check either wakes this wait or changes its word.
        Atomics.store(HEAP32, word, 0);
        if (_wa_dbt_native_worker_stopping(worker)) {
            turns.port1.close();
            turns.port2.close();
            try {
                _wa_dbt_native_worker_exit(worker);
            } catch (error) {
                if (error !== 'unwind') throw error;
            }
            return;
        }
        const start = globalThis.waDbtTrace ? performance.now() : 0;
        const delay = _wa_dbt_native_worker_turn(worker);
        if (start && performance.now() - start > 0.05) {
            performance.measure('Native DBT burst', { start });
            performance.clearMeasures('Native DBT burst');
        }
        if (delay === 0) schedule();
        else {
            const wait = Atomics.waitAsync(HEAP32, word, 0, delay < 0 ? Infinity : delay);
            if (wait.async) wait.value.then(run);
            else schedule();
        }
    };
    turns.port1.onmessage = run;
    const buses = Module['waDbtNativeBuses'] ||= new Map();
    const connect = data => {
        if (data?.waDbtOwner !== owner || !data.ports) return;
        removeListener();
        const bus = { ports: data.ports, units: new Map() };
        buses.set(owner, bus);
        if (data.networkSignal) {
            // The transport wakes one waiting pthread per notification. Any
            // pool worker can drain the rings and make socket waiters runnable.
            const networkWord = bus.networkWord = data.networkSignal >>> 2;
            void (async () => {
                let observed = Atomics.load(HEAP32, networkWord);
                while (buses.get(owner) === bus) {
                    await Atomics.waitAsync(HEAP32, networkWord, observed).value;
                    if (buses.get(owner) !== bus) break;
                    observed = Atomics.load(HEAP32, networkWord);
                    if (Atomics.exchange(HEAP32, word, 1) === 0) Atomics.notify(HEAP32, word, 1);
                }
            })();
        }
        for (const port of bus.ports) {
            port.onmessage = ({ data }) => {
                const filter = Module['waDbtJitPcFilters']?.get(owner);
                for (const unit of data) {
                    const old = bus.units.get(unit.pc);
                    if (!old || old.generation <= unit.generation) {
                        bus.units.set(unit.pc, unit);
                        filter?.receive(unit);
                    }
                }
            };
        }
        if (!data.apk) schedule();
        else void data.apk.createSyncAccessHandle({ mode: 'read-only' }).then(apk => {
            bus.apk = apk;
            Module['waDbtApkAccess'] = apk;
            schedule();
        }, error => {
            console.error('Could not open the native worker APK backing', error);
            schedule();
        });
    };
    let removeListener;
    if (typeof parentPort !== 'undefined' && parentPort) {
        parentPort.on('message', connect);
        removeListener = () => parentPort.off('message', connect);
    } else {
        const listener = event => connect(event.data);
        globalThis.addEventListener('message', listener);
        removeListener = () => globalThis.removeEventListener('message', listener);
    }
});

void* WorkerEntry(void* argument) {
    auto& worker = *static_cast<NativeWorker*>(argument);
    wa_kern_set_ui_thread(0);
    try {
        worker.jit = std::make_unique<WasmJit>(worker.pool.dbt);
    } catch (const std::bad_alloc&) {
        // A worker can still run Tier 0 if a local JIT allocation fails.
    }
    StartWorkerLoop(&worker.pool.dbt, &worker, &worker.work_signal);
    emscripten_exit_with_live_runtime();
}

class BrowserNativeWorkers final : public NativeWorkers {
  public:
    using NativeWorkers::NativeWorkers;

    bool Start(unsigned count) {
        workers_.reserve(count);
        std::vector<pthread_t> ids;
        ids.reserve(count);
        OpenOwnerBus(&dbt, ForegroundSignal());
        pthread_attr_t attributes;
        pthread_attr_init(&attributes);
        pthread_attr_setdetachstate(&attributes, PTHREAD_CREATE_DETACHED);
        for (unsigned i = 0; i < count; ++i) {
            auto worker = std::make_unique<NativeWorker>(*this, i);
            pthread_t thread;
            AddStartingWorker();
            if (pthread_create(&thread, &attributes, WorkerEntry, worker.get())) {
                WorkerStopped();
                break;
            }
            workers_.push_back(std::move(worker));
            ids.push_back(thread);
        }
        pthread_attr_destroy(&attributes);
        // Publish the completed vector before any worker can take a turn.
        std::lock_guard lock(dbt.scheduler_mutex);
        ConnectWorkers(&dbt, ids.data(), ids.size(), dbt.bionic->browser_network ? BrowserGuestNetworkSignal() : nullptr);
        return !ids.empty();
    }

    ~BrowserNativeWorkers() override { Shutdown(); }

    void Shutdown() override {
        if (Stopping()) return;
        BeginStop();
        CloseBus(&dbt);
        WaitForWorkers();
    }
};

std::unique_ptr<NativeWorkers> CreateBrowserWorkers(wa_dbt& dbt) {
    auto pool = std::make_unique<BrowserNativeWorkers>(dbt);
    return pool->Start(worker_count) ? std::move(pool) : nullptr;
}

} // namespace

extern "C" EMSCRIPTEN_KEEPALIVE void wa_dbt_configure_native_workers(unsigned count) {
    worker_count = count;
    SetNativeWorkerFactory(count ? CreateBrowserWorkers : nullptr);
}

extern "C" EMSCRIPTEN_KEEPALIVE bool wa_dbt_native_worker_stopping(const NativeWorker* worker) {
    return worker->pool.Stopping();
}

extern "C" EMSCRIPTEN_KEEPALIVE double wa_dbt_native_worker_turn(NativeWorker* worker) {
    return worker->pool.RunBurst(*worker);
}

extern "C" EMSCRIPTEN_KEEPALIVE void wa_dbt_native_worker_exit(NativeWorker* worker) {
    auto& pool = worker->pool;
    CloseBus(&pool.dbt);
    worker->jit.reset();
    pool.WorkerStopped();
    pthread_exit(nullptr);
}

} // namespace wa::dbt
