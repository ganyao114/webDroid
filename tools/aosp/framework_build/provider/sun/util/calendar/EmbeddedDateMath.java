package sun.util.calendar;

public final class EmbeddedDateMath {
    private EmbeddedDateMath() {}

    public static int toIntExact(long value) {
        int narrowed = (int) value;
        if (narrowed != value) throw new ArithmeticException("integer overflow");
        return narrowed;
    }
}
