package wasmandroid.jit;

import java.util.concurrent.locks.LockSupport;

public final class DexWasmProbe extends DexWasmPeer {
    interface Operation {
        int apply(int value);
    }

    static final class Cell {
        boolean z;
        byte b;
        char c;
        short s;
        int i;
        long j;
        Object ref;
        static boolean sz;
        static byte sb;
        static char sc;
        static short ss;
        static int si;
        static long sj;
        static Object sr;

        Cell(Object ref) { this.ref = ref; }
    }

    static int initialized;
    static final class Late {
        static int value = setUp();
        private static int setUp() { initialized++; return 71; }
    }

    public static int lateField(boolean read) {
        if (!read) return -1;
        return ++Late.value;
    }

    public static long fields(int value, long wide, Object marker) {
        Cell cell = new Cell(marker);
        cell.z = (value & 1) != 0;
        cell.b = (byte) value;
        cell.c = (char) value;
        cell.s = (short) value;
        cell.i = value;
        cell.j = wide;
        Cell.sz = cell.z;
        Cell.sb = cell.b;
        Cell.sc = cell.c;
        Cell.ss = cell.s;
        Cell.si = cell.i;
        Cell.sj = cell.j;
        Cell.sr = cell.ref;
        return Cell.sj + Cell.si * 3L + Cell.ss * 5L + Cell.sc * 7L + Cell.sb * 11L
                + (Cell.sz ? 13 : 0) + (Cell.sr == marker ? 17 : 0);
    }

    public static int intMath(int a, int b, int shift) {
        return (a / b) ^ (a % b) ^ (a << shift) ^ (a >> shift) ^ (a >>> shift) ^ (7 - a);
    }

    public static long longMath(long a, long b, int shift) {
        return (a / b) ^ (a % b) ^ (a << shift) ^ (a >> shift) ^ (a >>> shift);
    }

    public static long narrow(float a, double b) {
        return ((long) (int) a << 32) | ((int) b & 0xffffffffL);
    }

    public static long wideCast(float a, double b) {
        return (long) a ^ (long) b;
    }

    public static double remainder(float a, float b, double c, double d) {
        return (a % b) + (c % d);
    }

    public static int compare(float a, float b, double c, double d, long e, long f) {
        int flags = a < b ? 1 : 0;
        if (a > b) flags += 2;
        if (c < d) flags += 4;
        if (c > d) flags += 8;
        if (e < f) flags += 16;
        if (e > f) flags += 32;
        return flags;
    }

    public static long arrays(int value, long wide, Object marker) {
        int[] payload = {2, 4, 8, -16, 32, 64, -128, 256, 512, 1024};
        int length = (value & 3) + 1;
        boolean[] z = new boolean[length];
        byte[] b = new byte[length];
        char[] c = new char[length];
        short[] s = new short[length];
        long[] j = new long[length];
        Object[] ref = new Object[length];
        int i = length - 1;
        z[i] = (value & 1) != 0;
        b[i] = (byte) value;
        c[i] = (char) value;
        s[i] = (short) value;
        j[i] = wide;
        ref[i] = marker;
        ref[0] = null;
        payload[i] = value;
        return j[i] + payload[i] + payload[9] + b[i] * 3L + c[i] * 5L + s[i] * 7L
                + (z[i] ? 11 : 0) + (ref[i] == marker ? 13 : 0) + ref.length;
    }

    public static int byteArray(byte[] array, int index, int value) {
        array[index] = (byte) value;
        return 5 * array.length + array[index];
    }

    public static int arrayFailures(Object[] refs, Object item, int[] ints, int index) {
        int result = 0;
        try { refs[0] = item; }
        catch (ArrayStoreException expected) { result += 1; }
        try { result += ints[index]; }
        catch (ArrayIndexOutOfBoundsException expected) { result += 10; }
        try { return result + new int[index].length; }
        catch (NegativeArraySizeException expected) { return result + 100; }
    }

    public static int stringOps(String value, int index) {
        return value.isEmpty() ? -1 : value.length() * 11 + value.charAt(index);
    }

    public static int stringFailures(String value, int index) {
        try { return stringOps(value, index); }
        catch (NullPointerException expected) { return -2; }
        catch (StringIndexOutOfBoundsException expected) { return -3; }
    }

    public static int switches(int a, int b) {
        int total = switch (a) {
            case -5 -> 3;
            case -4 -> 4;
            case -3 -> 77;
            case -2 -> 7;
            case -1 -> 11;
            case 0 -> 13;
            case 1 -> 17;
            case 2 -> 19;
            case 3 -> 53;
            case 4 -> 22;
            case 5 -> 61;
            default -> 23;
        };
        return total + switch (b) {
            case -380003 -> 133;
            case -16718 -> 95;
            case -7003 -> 29;
            case 10 -> 47;
            case 19 -> 31;
            case 30007 -> 37;
            case 40150 -> 83;
            case 50900 -> 17;
            case 63541 -> 24;
            case 99007 -> 22;
            default -> 41;
        };
    }

    public static int casts(Object value) {
        if (value instanceof String) return ((String) value).length();
        try { return ((Cell) value).i; }
        catch (ClassCastException expected) { return -9; }
        catch (NullPointerException expected) { return -7; }
    }

    @Override public int step(int value) { return value * 5 + 2; }
    private int throughSuper(int value) { return super.step(value); }
    private static int throughInterface(Operation operation, int value) { return operation.apply(value); }
    private static int many(int a, int b, int c, long d, Object e, int f) {
        return a + b + c + (int) d + (e == null ? 0 : 1) + f;
    }

    public static int crossDex(DexWasmPeer peer, int value) {
        long mixed = DexWasmPeer.mix(value, value);
        Operation operation = new Op(peer);
        return (int) mixed + peer.step(value) + new DexWasmProbe().throughSuper(value)
                + throughInterface(operation, value) + many(1, 2, 3, mixed, peer, 5)
                + DexWasmPeer.nativeStep(value) + DexWasmPeer.divide(30, value);
    }

    static final class Op implements Operation {
        final DexWasmPeer peer;
        Op(DexWasmPeer peer) { this.peer = peer; }
        public int apply(int value) { return peer.step(value + 1); }
    }

    static int finallyCount;
    public static int catches(DexWasmPeer peer, String text, int n) {
        try {
            try {
                return crossDex(peer, n) + stringOps(text, n);
            } catch (ArithmeticException | StringIndexOutOfBoundsException expected) {
                return 79;
            } finally {
                finallyCount++;
            }
        } catch (NullPointerException expected) {
            return 83;
        }
    }

    public static synchronized int monitors(Object lock, boolean fail) {
        synchronized (lock) {
            if (fail) throw new IllegalArgumentException("monitor unwind");
            return Thread.holdsLock(lock) ? 97 : -97;
        }
    }

    public static int allocations(Object marker, int iterations) {
        Cell keep = new Cell(marker);
        String text = new String(new char[] {'a', '\u4e2d', '\ud83d', '\ude00'});
        Object[] keepArray = {keep, text, marker, new Object(), new Object(), new Object()};
        int sum = 0;
        for (int i = 0; i < iterations; ++i) {
            long bits = ((long) i << 32) | 0xdeadbeefL;
            Cell other = new Cell(new Object());
            other.j = bits;
            other.i = text.charAt(i & 3);
            if (((Cell) keepArray[0]).ref != marker || keepArray[1] != text || keepArray[2] != marker)
                return -1;
            sum += other.i + (int) (other.j >>> 32);
        }
        return sum;
    }

    public static int literals(Object marker) {
        Object[] small = {marker, "literal", new Cell(marker)};
        return small[0] == marker && small[2].getClass() == Cell.class ? ((String) small[1]).length() : -1;
    }

    public static int hotLoop(int iterations) {
        int result = 7;
        for (int i = 0; i < iterations; ++i) result = 3 * result + i;
        return result;
    }

    static volatile int workerStage;
    static final Object workerLock = new Object();
    static Thread worker;
    public static void start(int mode, int iterations) {
        workerStage = 0;
        worker = new Thread(new Worker(mode, iterations));
        worker.start();
    }

    static final class Worker implements Runnable {
        final int mode, iterations;
        Worker(int mode, int iterations) { this.mode = mode; this.iterations = iterations; }
        public void run() {
            try { workerStage = workerParent(mode, iterations); }
            catch (Throwable failure) { workerStage = -9; }
        }
    }

    static final class WorkerInitializer {
        static int value;
        static {
            try {
                workerStage = 1;
                Thread.sleep(3);
                value = 23;
            } catch (InterruptedException failure) {
                value = -23;
            }
        }
    }

    static int workerParent(int mode, int iterations) throws InterruptedException {
        Object held = new Cell(workerLock);
        int result = workerChild(mode, iterations);
        return ((Cell) held).ref == workerLock ? result : -10;
    }

    static synchronized int workerChild(int mode, int iterations) throws InterruptedException {
        if (mode == 0) { workerStage = 1; Thread.sleep(3); }
        if (mode == 1) {
            synchronized (workerLock) {
                workerStage = 1;
                workerLock.wait();
            }
        }
        if (mode == 2) { workerStage = 1; LockSupport.park(); }
        if (mode == 3) DexWasmPeer.expireWorkerBudget();
        int result = 99 + (mode == 4 ? WorkerInitializer.value : 0);
        for (int i = 0; i < iterations; ++i) result += i & 1;
        return result;
    }

    public static void release(int mode) {
        if (mode == 1) {
            synchronized (workerLock) { workerLock.notifyAll(); }
        }
        if (mode == 2) LockSupport.unpark(worker);
    }

    static int exitStage;
    public static void exit() {
        try { System.exit(19); }
        catch (Throwable failure) { exitStage = -1; }
        finally { exitStage = -2; }
    }
}
