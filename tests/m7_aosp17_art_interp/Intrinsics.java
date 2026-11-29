package kotlin.jvm.internal;

public final class Intrinsics {
    public static void checkNotNullParameter(Object value, String parameter) {
        if (value == null) throw new NullPointerException(parameter);
    }

    public static void checkNotNullExpressionValue(Object value, String expression) {
        if (value == null) throw new NullPointerException(expression);
    }
}
