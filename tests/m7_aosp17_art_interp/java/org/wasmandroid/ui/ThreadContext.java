package org.wasmandroid.ui;

// The interpreter supplies this class at runtime.
public final class ThreadContext {
    public static native void park(boolean absolute, long time);
    public static native void unpark(Thread thread);
}
