package org.wasmandroid.uismoke;

import java.lang.reflect.Proxy;

public final class ManagedInitializationProbe {
    public interface Reader {
        int read();
    }

    private static final Object gate = new Object();
    private static int entered;
    private static int initialized;
    private static int first;
    private static int second;
    private static boolean released;

    private static class Parent {
        static final int VALUE = initialize();

        private static int initialize() {
            synchronized (gate) {
                ++initialized;
                try {
                    while (!released) gate.wait();
                } catch (InterruptedException error) {
                    throw new AssertionError(error);
                }
            }
            return 40;
        }
    }

    private static final class Child extends Parent {
        static final int VALUE = Parent.VALUE + 2;
    }

    public static void start() {
        Reader proxy = (Reader) Proxy.newProxyInstance(Reader.class.getClassLoader(),
                new Class<?>[] {Reader.class}, (receiver, method, args) -> Child.VALUE);
        new Thread(() -> {
            ++entered;
            first = proxy.read();
        }).start();
    }

    public static void startReader() {
        new Thread(() -> {
            ++entered;
            second = Child.VALUE;
        }).start();
    }

    public static void release() {
        synchronized (gate) {
            released = true;
            gate.notifyAll();
        }
    }

    public static int entered() { return entered; }
    public static int result() { return initialized == 1 && first == 42 && second == 42 ? 1 : 0; }
}
