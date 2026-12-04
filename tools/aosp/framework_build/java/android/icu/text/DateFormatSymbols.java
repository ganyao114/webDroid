package android.icu.text;

import android.icu.util.ULocale;
import android.icu.util.Calendar;
import java.io.Serializable;
import java.time.DayOfWeek;
import java.time.Month;
import java.time.format.TextStyle;
import java.util.Locale;

public class DateFormatSymbols implements Serializable, Cloneable {
    public static final int FORMAT = 0, STANDALONE = 1;
    public static final int ABBREVIATED = 0, WIDE = 1, NARROW = 2, SHORT = 3;

    final java.text.DateFormatSymbols symbols;
    private final Locale locale;

    DateFormatSymbols(java.text.DateFormatSymbols symbols) { this(symbols, Locale.getDefault(Locale.Category.FORMAT)); }
    private DateFormatSymbols(java.text.DateFormatSymbols symbols, Locale locale) {
        this.symbols = symbols;
        this.locale = locale;
    }
    public DateFormatSymbols() { this(Locale.getDefault(Locale.Category.FORMAT)); }
    public DateFormatSymbols(Locale locale) { this(java.text.DateFormatSymbols.getInstance(locale), locale); }
    public DateFormatSymbols(ULocale locale) { this(locale.toLocale()); }
    public DateFormatSymbols(Class<? extends Calendar> type, Locale locale) { this(locale); }
    public DateFormatSymbols(Class<? extends Calendar> type, ULocale locale) { this(locale); }
    public static DateFormatSymbols getInstance() { return new DateFormatSymbols(); }
    public static DateFormatSymbols getInstance(Locale locale) { return new DateFormatSymbols(locale); }
    public static DateFormatSymbols getInstance(ULocale locale) { return new DateFormatSymbols(locale); }

    public String[] getEras() { return symbols.getEras(); }
    public void setEras(String[] values) { symbols.setEras(values); }
    public String[] getMonths() { return symbols.getMonths(); }
    public String[] getMonths(int context, int width) {
        if (context == FORMAT && width == WIDE) return getMonths();
        if (context == FORMAT && width == ABBREVIATED) return getShortMonths();
        TextStyle style = textStyle(context, width);
        String[] result = new String[12];
        for (int i = 0; i < result.length; i++) result[i] = Month.of(i + 1).getDisplayName(style, locale);
        return result;
    }
    public void setMonths(String[] values) { symbols.setMonths(values); }
    public String[] getShortMonths() { return symbols.getShortMonths(); }
    public void setShortMonths(String[] values) { symbols.setShortMonths(values); }
    public String[] getWeekdays() { return symbols.getWeekdays(); }
    public String[] getWeekdays(int context, int width) {
        if (context == FORMAT && width == WIDE) return getWeekdays();
        if (context == FORMAT && width == ABBREVIATED) return getShortWeekdays();
        TextStyle style = textStyle(context, width);
        String[] result = new String[8];
        result[0] = "";
        for (int i = 1; i < result.length; i++) {
            result[i] = DayOfWeek.of(i == 1 ? 7 : i - 1).getDisplayName(style, locale);
        }
        return result;
    }
    public void setWeekdays(String[] values) { symbols.setWeekdays(values); }
    public String[] getShortWeekdays() { return symbols.getShortWeekdays(); }
    public void setShortWeekdays(String[] values) { symbols.setShortWeekdays(values); }
    public String[] getAmPmStrings() { return symbols.getAmPmStrings(); }
    public void setAmPmStrings(String[] values) { symbols.setAmPmStrings(values); }
    public String getLocalPatternChars() { return symbols.getLocalPatternChars(); }
    public void setLocalPatternChars(String values) { symbols.setLocalPatternChars(values); }
    private static TextStyle textStyle(int context, int width) {
        switch (width) {
            case WIDE: return context == STANDALONE ? TextStyle.FULL_STANDALONE : TextStyle.FULL;
            case NARROW: return context == STANDALONE ? TextStyle.NARROW_STANDALONE : TextStyle.NARROW;
            default: return context == STANDALONE ? TextStyle.SHORT_STANDALONE : TextStyle.SHORT;
        }
    }
    @Override public Object clone() { return new DateFormatSymbols((java.text.DateFormatSymbols) symbols.clone(), locale); }
    @Override public int hashCode() { return symbols.hashCode(); }
    @Override public boolean equals(Object other) {
        return other instanceof DateFormatSymbols && symbols.equals(((DateFormatSymbols) other).symbols);
    }
}
