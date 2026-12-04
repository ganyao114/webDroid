package org.wasmandroid.interp;

import org.wasmandroid.ui.ThreadContext;

public final class ManagedWaitProbe {
    public static int calls;

    public static int parkAndNotify(Object lock, long nanos) {
        ++calls;
        ThreadContext.park(false, nanos);
        synchronized (lock) {
            lock.notify();
        }
        return 19;
    }

    public static int waitForSignal(Object lock, long millis) {
        ++calls;
        synchronized (lock) {
            synchronized (lock) {
                try {
                    lock.wait(millis);
                } catch (InterruptedException e) {
                    return -1;
                }
                return Thread.holdsLock(lock) ? 23 : -2;
            }
        }
    }

    public static int sleep(Object ignored, long millis) {
        ++calls;
        try {
            Thread.sleep(millis);
            return 29;
        } catch (InterruptedException e) {
            return Thread.currentThread().isInterrupted() ? -2 : -1;
        }
    }

    public static final class Constructed {
        final int value;

        public Constructed() {
            ++calls;
            ThreadContext.park(false, 0);
            value = 37;
        }
    }

    public static int reflectivelyConstruct(Object ignored, long unused) throws ReflectiveOperationException {
        return Constructed.class.getConstructor().newInstance().value;
    }

    private static final class Unparker extends Thread {
        private final Thread target;

        Unparker(Thread target) { this.target = target; }

        @Override public void run() { ThreadContext.unpark(target); }
    }

    public static void startUnparker(Thread target) {
        new Unparker(target).start();
    }
}
