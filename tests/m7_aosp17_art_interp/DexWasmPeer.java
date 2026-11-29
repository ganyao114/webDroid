package wasmandroid.jit;

public class DexWasmPeer {
    public int step(int value) {
        return value * 3 + 1;
    }

    public static long mix(long input, int shift) {
        return (input ^ 0x123456789abcdef0L) >>> shift;
    }

    public static int divide(int numerator, int divisor) {
        return numerator / divisor;
    }

    public int managedRange(int a, int b, int c, long d, int e) {
        int[] values = {a + b + c + (int) d + e};
        return values[0];
    }

    public int virtualSmall(int value) { return managedRange(value, 1, 2, 3, 4); }

    private int stored;
    public int readStored() { return stored; }
    public void setStored(int value) { stored = value; }

    public static native int nativeStep(int value);
    public static native void expireWorkerBudget();
    public static native void collectNow();
    public static native boolean hasInlineFrame();
}
