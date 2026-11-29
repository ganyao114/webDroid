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

    public static native int nativeStep(int value);
    public static native void expireWorkerBudget();
}
