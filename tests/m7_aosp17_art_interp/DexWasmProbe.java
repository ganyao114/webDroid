package wasmandroid.jit;

import java.util.concurrent.locks.LockSupport;
import kotlin.jvm.internal.Intrinsics;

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

        void store(Object value) { ref = value; }
    }

    public static void storeField(Cell holder, Object value) {
        holder.ref = value;
    }

    public static void storeArray(Object[] holder, Object value) {
        holder[0] = value;
    }

    public static void storeInline(Cell holder, Object value) {
        holder.store(value);
    }

    public static void storeStatic(Object value) {
        Cell.sr = value;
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

    public static float floatArray(float[] array, int store, int load, float value) {
        array[store] = value;
        return array[load];
    }

    public static double doubleArray(double[] array, int store, int load, double value) {
        array[store] = value;
        return array[load];
    }

    public static long longArray(long[] array, int store, int load, long value) {
        array[store] = value;
        return array[load];
    }

    public static int subwordArrays(byte[] bytes, char[] chars, short[] shorts, int store, int load, int value) {
        bytes[store] = (byte) value;
        chars[store] = (char) value;
        shorts[store] = (short) value;
        return bytes[load] + 3 * chars[load] + 5 * shorts[load];
    }

    public static Object matrix(Object[][] array, Object[] row, Object value) {
        array[1] = row;
        array[1][1] = value;
        return array[1][1];
    }

    public static Object[] fillArrays() {
        byte[] bytes = {-128, 127, -1, 0, 42, 12, 67, -123};
        char[] chars = {0xfffe, 'A', 0x8000, 5, 8, 3, 26, 0x9876};
        int[] ints = {0x81234567, -114, 1234567, 8, 12, -1, 19, 11281};
        long[] longs = {0xfedcba9876543210L, 0x123456789abcL, 2, -4, 8, 13, -1, 0x1234567890L};
        return new Object[]{bytes, chars, ints, longs};
    }

    public static void copyArray(Object source, int from, Object target, int to, int count) {
        System.arraycopy(source, from, target, to, count);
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

    public static int stringHash(String value) {
        return value.hashCode();
    }

    public static boolean stringEquals(String value, Object other) {
        return value.equals(other);
    }

    public static int stringFailures(String value, int index) {
        try { return stringOps(value, index); }
        catch (NullPointerException expected) { return -2; }
        catch (StringIndexOutOfBoundsException expected) { return -3; }
    }

    static final class Allocation {
        int zero;
        Object reference;
    }

    public static int allocateAndCollect(Object reference) {
        Allocation cell = new Allocation();
        cell.reference = reference;
        DexWasmPeer.collectNow();
        return cell.reference == reference ? cell.zero + 71 : -1;
    }

    static final class LateAllocation {
        static int count;
        static { count++; }
        int zero;
    }

    public static int allocateLate(boolean allocate) {
        if (!allocate) return -1;
        return new LateAllocation().zero + LateAllocation.count;
    }

    static class Finalizable {
        @Override protected void finalize() {}
    }

    static final class InheritsFinalizer extends Finalizable {}

    public static Object allocateFinalizable() {
        return new InheritsFinalizer();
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

    public static int consecutiveBridges(Object ignored, int value) {
        int live = value + 31;
        DexWasmPeer.collectNow();
        DexWasmPeer.collectNow();
        return live;
    }

    public static int catchRoots(int value) {
        Cell onlyInCatch = new Cell(new Object());
        onlyInCatch.i = value + 137;
        try {
            DexWasmPeer.collectNow();
            return DexWasmPeer.divide(9, value);
        } catch (ArithmeticException expected) {
            return onlyInCatch.ref != null ? onlyInCatch.i : -1;
        }
    }

    public static int upgradeFast(int value) {
        return DexWasmPeer.divide(777, value) + 8;
    }

    public static int managedSmall(int value) {
        int[] result = {value + 17};
        return result[0];
    }

    public static int upgradeManaged(int value) {
        return managedSmall(value) + 9;
    }

    public interface RangeOp {
        int small(int value);
        int range(int a, int b, int c, long d, int e);
    }

    public static final class RangeImplementation implements RangeOp {
        public int small(int value) { return managedSmall(value) + 5; }
        public int range(int a, int b, int c, long d, int e) { return managedStaticRange(a, b, c, d, e) + 6; }
    }

    private int directSmall(int value) { return managedSmall(value) + 3; }
    private int directRange(int a, int b, int c, long d, int e) { return managedStaticRange(a, b, c, d, e) + 7; }
    private static int managedStaticRange(int a, int b, int c, long d, int e) {
        return managedSmall(a + b + c + (int) d + e);
    }

    @Override public int managedRange(int a, int b, int c, long d, int e) {
        return super.managedRange(a, b, c, d, e) + 100;
    }

    public int shortInvokes(DexWasmPeer receiver, RangeOp op, int value) {
        return managedSmall(value) + directSmall(value) + super.virtualSmall(value) +
                receiver.virtualSmall(value) + op.small(value);
    }

    public int rangeInvokes(DexWasmPeer receiver, RangeOp op, int value, long wide) {
        return managedStaticRange(value, 1, 2, wide, 3) + directRange(value, 1, 2, wide, 3) +
                super.managedRange(value, 1, 2, wide, 3) + receiver.managedRange(value, 1, 2, wide, 3) +
                op.range(value, 1, 2, wide, 3);
    }

    public static int leafStatic(int value) { return 3 * value + 11; }
    @Override public int readStored() { return super.readStored() + 23; }

    public static int inlineLeaves(DexWasmPeer receiver, int value) {
        receiver.setStored(value);
        return receiver.readStored() + leafStatic(value);
    }

    public static Class<?> classOf(Object value) { return value.getClass(); }
    public static Object constant(boolean type) { return type ? Cell.class : "cached JIT literal"; }
    public static boolean isPeer(Object value) { return value instanceof DexWasmPeer; }
    public static DexWasmPeer asPeer(Object value) { return (DexWasmPeer) value; }

    public static int mathInt(int op, int a, int b) {
        return switch (op) {
            case 0 -> Math.abs(a);
            case 1 -> Math.min(a, b);
            case 2 -> Math.max(a, b);
            case 3 -> Integer.numberOfLeadingZeros(a);
            case 4 -> Integer.numberOfTrailingZeros(a);
            default -> Integer.bitCount(a);
        };
    }

    public static long mathLong(int op, long a, long b) {
        return switch (op) {
            case 0 -> Math.abs(a);
            case 1 -> Math.min(a, b);
            case 2 -> Math.max(a, b);
            case 3 -> Long.numberOfLeadingZeros(a);
            case 4 -> Long.numberOfTrailingZeros(a);
            default -> Long.bitCount(a);
        };
    }

    public static int mathFloat(int op, int aBits, int bBits) {
        float a = Float.intBitsToFloat(aBits);
        float b = Float.intBitsToFloat(bBits);
        float result = switch (op) {
            case 0 -> Math.abs(a);
            case 1 -> Math.min(a, b);
            case 2 -> Math.max(a, b);
            default -> a;
        };
        return Float.floatToRawIntBits(result);
    }

    public static long mathDouble(int op, long aBits, long bBits) {
        double a = Double.longBitsToDouble(aBits);
        double b = Double.longBitsToDouble(bBits);
        double result = switch (op) {
            case 0 -> Math.abs(a);
            case 1 -> Math.min(a, b);
            case 2 -> Math.max(a, b);
            case 3 -> Math.sqrt(a);
            default -> a;
        };
        return Double.doubleToRawLongBits(result);
    }

    public static int kotlinChecks(Object parameter, Object expression) {
        try {
            Intrinsics.checkNotNullParameter(parameter, "parameter");
            Intrinsics.checkNotNullExpressionValue(expression, "expression");
            return 1;
        } catch (NullPointerException expected) {
            return expected.getMessage().length();
        }
    }

    public static long wideLoop(long bits, int count) {
        for (int i = 0; i < count; ++i) bits = (bits * 13) ^ (bits >>> 37);
        return bits;
    }

    public static double doubleLoop(double number, int count) {
        for (int i = 0; i < count; ++i) number = number * -0.75 + i;
        return number;
    }

    public static long mixedWidths(long number, int n) {
        long wide = number * 13;
        int narrow = (int) wide + n;
        if (n == 0) return wide;
        return (long) narrow << 20;
    }

    public static int nestedLoops(int count, int stop) {
        int sum = 0;
        try {
            for (int i = 0; i < count; ++i) {
                if ((i & 1) == 0) continue;
                for (int j = 0; j < i; ++j) {
                    if (j == stop) break;
                    if (j == 2) continue;
                    sum += 99 / (count - j);
                }
            }
            return sum + 80 / stop;
        } catch (ArithmeticException expected) {
            return sum - 91;
        }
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
        int result = mode == 5 ? inlineWorker(iterations) : workerChild(mode, iterations);
        return ((Cell) held).ref == workerLock ? result : -10;
    }

    static int inlineWorker(int iterations) {
        Cell held = new Cell(workerLock);
        if (iterations != 0) {
            if (!DexWasmPeer.hasInlineFrame()) return -11;
            workerStage = 1;
            LockSupport.park();
        }
        DexWasmPeer.collectNow();
        return held.ref == workerLock ? 99 + iterations / 2 : -12;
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
        if (mode == 2 || mode == 5) LockSupport.unpark(worker);
    }

    static int exitStage;
    public static void exit() {
        try { System.exit(19); }
        catch (Throwable failure) { exitStage = -1; }
        finally { exitStage = -2; }
    }
}
