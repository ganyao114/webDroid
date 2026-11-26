package com.wasmandroid.cpppthread;

import android.app.Activity;
import android.os.Bundle;
import android.os.ConditionVariable;
import android.os.Debug;
import android.os.Handler;
import android.os.Looper;
import android.widget.LinearLayout;
import android.widget.TextView;

public final class CppActivity extends Activity {
    private LinearLayout root;
    private int callbacks;
    private final Object nativeMonitor = new Object();
    private boolean nativeNotified;

    @Override protected void onCreate(Bundle state) {
        super.onCreate(state);
        root = new LinearLayout(this);
        root.setOrientation(LinearLayout.VERTICAL);
        root.setPadding(20, 20, 20, 20);
        setContentView(root);
        System.loadLibrary("cpp_pthread_jni");
        if (runChecks() != 0 || callbacks != 1 || beginReferenceTest() != 0 || finishReferenceTest() != 0)
            throw new AssertionError("NDK checks or Java callback failed");
        int monitorResult = runMonitorTest();
        if (monitorResult != 0) throw new IllegalStateException("JNI monitor callback failed: " + monitorResult);
        ConditionVariable looperReturned = new ConditionVariable();
        int[] looperResult = {-1};
        new Thread(() -> {
            looperResult[0] = runLooperTest();
            looperReturned.open();
        }, "looper-callback").start();
        if (!looperReturned.block(1500) || looperResult[0] != 0)
            throw new IllegalStateException("Looper blocked a JNI callback");
        Runtime runtime = Runtime.getRuntime();
        long total = runtime.totalMemory(), free = runtime.freeMemory();
        long reserved = Debug.getNativeHeapSize(), allocated = Debug.getNativeHeapAllocatedSize();
        if (total <= 0 || free < 0 || free > total || total > runtime.maxMemory()
                || allocated <= 0 || reserved != allocated + Debug.getNativeHeapFreeSize()) {
            throw new AssertionError("Invalid managed or native heap statistics");
        }
    }

    private native int runChecks();
    private native int beginReferenceTest();
    private native int finishReferenceTest();
    private native int runMonitorTest();
    private native int runLooperTest();

    private boolean dispatchNativeLooper() {
        Looper.prepare();
        Looper looper = Looper.myLooper();
        Handler handler = new Handler(looper);
        int[] callbacks = {0};
        handler.post(() -> callbacks[0]++);
        handler.postDelayed(() -> {
            callbacks[0]++;
            looper.quit();
        }, 250);
        Looper.loop();
        looper.quit();
        return callbacks[0] == 1;
    }

    private boolean awaitNativeNotification() throws InterruptedException {
        synchronized (nativeMonitor) {
            if (!nativeNotified) nativeMonitor.wait(1000);
            return nativeNotified;
        }
    }

    private void notifyFromNative() {
        synchronized (nativeMonitor) {
            nativeNotified = true;
            nativeMonitor.notifyAll();
        }
    }

    private void onNativeReport(String containers, String exception, String threads, String runtime) {
        callbacks++;
        for (String text : new String[]{containers, exception, threads, runtime}) {
            TextView badge = new TextView(this);
            badge.setText(text);
            badge.setTextSize(20);
            badge.setPadding(0, 4, 0, 4);
            root.addView(badge);
        }
    }
}
