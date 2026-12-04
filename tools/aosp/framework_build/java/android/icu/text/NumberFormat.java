package android.icu.text;

import android.icu.util.ULocale;
import java.math.BigDecimal;
import java.math.BigInteger;
import java.math.RoundingMode;
import java.text.FieldPosition;
import java.text.Format;
import java.text.ParseException;
import java.text.ParsePosition;
import java.util.Locale;

public class NumberFormat extends Format {
    public static final int INTEGER_FIELD = 0, FRACTION_FIELD = 1;
    public static final int NUMBERSTYLE = 0, CURRENCYSTYLE = 1, PERCENTSTYLE = 2, SCIENTIFICSTYLE = 3,
            INTEGERSTYLE = 4;

    final java.text.NumberFormat format;

    NumberFormat(java.text.NumberFormat format) { this.format = format; }

    private static NumberFormat wrap(java.text.NumberFormat format) {
        return format instanceof java.text.DecimalFormat
                ? new DecimalFormat((java.text.DecimalFormat) format) : new NumberFormat(format);
    }

    public static NumberFormat getInstance() { return wrap(java.text.NumberFormat.getInstance()); }
    public static NumberFormat getInstance(Locale locale) { return wrap(java.text.NumberFormat.getInstance(locale)); }
    public static NumberFormat getInstance(ULocale locale) { return getInstance(locale.toLocale()); }
    public static NumberFormat getInstance(int style) { return getInstance(ULocale.getDefault(), style); }
    public static NumberFormat getInstance(Locale locale, int style) {
        switch (style) {
            case NUMBERSTYLE: return getInstance(locale);
            case CURRENCYSTYLE: return getCurrencyInstance(locale);
            case PERCENTSTYLE: return getPercentInstance(locale);
            case SCIENTIFICSTYLE: return getScientificInstance(locale);
            case INTEGERSTYLE: return getIntegerInstance(locale);
            default: throw new IllegalArgumentException("Unknown number format style " + style);
        }
    }
    public static NumberFormat getInstance(ULocale locale, int style) { return getInstance(locale.toLocale(), style); }
    public static NumberFormat getNumberInstance() { return getInstance(); }
    public static NumberFormat getNumberInstance(Locale locale) { return getInstance(locale); }
    public static NumberFormat getNumberInstance(ULocale locale) { return getInstance(locale); }
    public static NumberFormat getCurrencyInstance() { return wrap(java.text.NumberFormat.getCurrencyInstance()); }
    public static NumberFormat getCurrencyInstance(Locale locale) {
        return wrap(java.text.NumberFormat.getCurrencyInstance(locale));
    }
    public static NumberFormat getCurrencyInstance(ULocale locale) { return getCurrencyInstance(locale.toLocale()); }
    public static NumberFormat getPercentInstance() { return wrap(java.text.NumberFormat.getPercentInstance()); }
    public static NumberFormat getPercentInstance(Locale locale) {
        return wrap(java.text.NumberFormat.getPercentInstance(locale));
    }
    public static NumberFormat getPercentInstance(ULocale locale) { return getPercentInstance(locale.toLocale()); }
    public static NumberFormat getIntegerInstance() { return wrap(java.text.NumberFormat.getIntegerInstance()); }
    public static NumberFormat getIntegerInstance(Locale locale) {
        return wrap(java.text.NumberFormat.getIntegerInstance(locale));
    }
    public static NumberFormat getIntegerInstance(ULocale locale) { return getIntegerInstance(locale.toLocale()); }
    public static NumberFormat getScientificInstance() { return getScientificInstance(Locale.getDefault(Locale.Category.FORMAT)); }
    public static NumberFormat getScientificInstance(Locale locale) {
        return new DecimalFormat("0.######E0", new DecimalFormatSymbols(locale));
    }
    public static NumberFormat getScientificInstance(ULocale locale) { return getScientificInstance(locale.toLocale()); }
    public static Locale[] getAvailableLocales() { return java.text.NumberFormat.getAvailableLocales(); }
    public static ULocale[] getAvailableULocales() { return ULocale.getAvailableLocales(); }

    public final String format(double number) { return format.format(number); }
    public final String format(long number) { return format.format(number); }
    public final String format(BigInteger number) { return format.format(number); }
    public final String format(BigDecimal number) { return format.format(number); }
    public StringBuffer format(double number, StringBuffer output, FieldPosition field) {
        return format.format(number, output, field);
    }
    public StringBuffer format(long number, StringBuffer output, FieldPosition field) {
        return format.format(number, output, field);
    }
    public StringBuffer format(BigInteger number, StringBuffer output, FieldPosition field) {
        return format.format(number, output, field);
    }
    public StringBuffer format(BigDecimal number, StringBuffer output, FieldPosition field) {
        return format.format(number, output, field);
    }
    @Override public StringBuffer format(Object value, StringBuffer output, FieldPosition field) {
        return format.format(value, output, field);
    }
    public Number parse(String input) throws ParseException { return format.parse(input); }
    public Number parse(String input, ParsePosition position) { return format.parse(input, position); }
    @Override public final Object parseObject(String input, ParsePosition position) { return parse(input, position); }

    public boolean isGroupingUsed() { return format.isGroupingUsed(); }
    public void setGroupingUsed(boolean value) { format.setGroupingUsed(value); }
    public boolean isParseIntegerOnly() { return format.isParseIntegerOnly(); }
    public void setParseIntegerOnly(boolean value) { format.setParseIntegerOnly(value); }
    public int getMinimumIntegerDigits() { return format.getMinimumIntegerDigits(); }
    public void setMinimumIntegerDigits(int value) { format.setMinimumIntegerDigits(value); }
    public int getMaximumIntegerDigits() { return format.getMaximumIntegerDigits(); }
    public void setMaximumIntegerDigits(int value) { format.setMaximumIntegerDigits(value); }
    public int getMinimumFractionDigits() { return format.getMinimumFractionDigits(); }
    public void setMinimumFractionDigits(int value) { format.setMinimumFractionDigits(value); }
    public int getMaximumFractionDigits() { return format.getMaximumFractionDigits(); }
    public void setMaximumFractionDigits(int value) { format.setMaximumFractionDigits(value); }
    public int getRoundingMode() { return format.getRoundingMode().ordinal(); }
    public void setRoundingMode(int value) { format.setRoundingMode(RoundingMode.valueOf(value)); }
    @Override public Object clone() { return wrap((java.text.NumberFormat) format.clone()); }
    @Override public int hashCode() { return format.hashCode(); }
    @Override public boolean equals(Object other) {
        return other instanceof NumberFormat && format.equals(((NumberFormat) other).format);
    }
}
