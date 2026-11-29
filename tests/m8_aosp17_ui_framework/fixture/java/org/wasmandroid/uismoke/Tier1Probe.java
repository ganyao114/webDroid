package org.wasmandroid.uismoke;

interface LeafReceiver {
    Object select(Object other, int mode);
}

public final class Tier1Probe implements LeafReceiver {
    private static final Tier1Probe receiver = new Tier1Probe();
    private static int workerResult;
    public static int exitState;

    public static long scalar(long input, int shift) {
        return (input ^ 0x123456789abcdef0L) >>> shift;
    }

    public static float floatLeaf(float input, double offset) {
        return input * 2f + (float) offset;
    }

    @Override public Object select(Object other, int mode) {
        if (mode == 0 || other == null) return this;
        return other;
    }

    private static synchronized int divide(int divisor) {
        try {
            return 42 / divisor;
        } catch (ArithmeticException expected) {
            return -1;
        }
    }

    public static int verify() {
        Object other = new Object();
        LeafReceiver throughInterface = receiver;
        if (receiver.select(other, 0) != receiver || throughInterface.select(other, 1) != other
                || receiver.select(null, 1) != receiver || divide(0) != -1 || divide(7) != 6) return 0;
        return 1;
    }

    public static void startWorker() {
        new Thread(() -> {
            int result = 0;
            for (int i = 0; i < 200_000; i++) {
                result += (int) scalar(0x123456789abcdef0L ^ i, 1);
            }
            workerResult = result;
        }).start();
    }

    public static int workerResult() { return workerResult; }

    public static void exit() {
        Runtime.getRuntime().addShutdownHook(new Thread(() -> exitState = 2));
        try {
            System.exit(17);
        } catch (Throwable failure) {
            exitState = 3;
        }
        exitState = 4;
    }
}
