package android.icu.text;

import android.icu.util.Calendar;
import android.icu.util.TimeZone;
import android.icu.util.ULocale;
import java.text.FieldPosition;
import java.text.Format;
import java.text.ParseException;
import java.text.ParsePosition;
import java.util.Date;
import java.util.Locale;

public class DateFormat extends Format {
    public static final int FULL = 0, LONG = 1, MEDIUM = 2, SHORT = 3, DEFAULT = MEDIUM, NONE = -1;

    final java.text.DateFormat format;
    private DisplayContext capitalization = DisplayContext.CAPITALIZATION_NONE;

    DateFormat(java.text.DateFormat format) { this.format = format; }

    private static DateFormat wrap(java.text.DateFormat format) {
        return format instanceof java.text.SimpleDateFormat
                ? new SimpleDateFormat((java.text.SimpleDateFormat) format) : new DateFormat(format);
    }

    public static DateFormat getInstance() { return wrap(java.text.DateFormat.getInstance()); }
    public static DateFormat getDateInstance() { return wrap(java.text.DateFormat.getDateInstance()); }
    public static DateFormat getDateInstance(int style) { return wrap(java.text.DateFormat.getDateInstance(style)); }
    public static DateFormat getDateInstance(int style, Locale locale) {
        return wrap(java.text.DateFormat.getDateInstance(style, locale));
    }
    public static DateFormat getDateInstance(int style, ULocale locale) { return getDateInstance(style, locale.toLocale()); }
    public static DateFormat getTimeInstance() { return wrap(java.text.DateFormat.getTimeInstance()); }
    public static DateFormat getTimeInstance(int style) { return wrap(java.text.DateFormat.getTimeInstance(style)); }
    public static DateFormat getTimeInstance(int style, Locale locale) {
        return wrap(java.text.DateFormat.getTimeInstance(style, locale));
    }
    public static DateFormat getTimeInstance(int style, ULocale locale) { return getTimeInstance(style, locale.toLocale()); }
    public static DateFormat getDateTimeInstance() { return wrap(java.text.DateFormat.getDateTimeInstance()); }
    public static DateFormat getDateTimeInstance(int date, int time) {
        return getDateTimeInstance(date, time, Locale.getDefault(Locale.Category.FORMAT));
    }
    public static DateFormat getDateTimeInstance(int date, int time, Locale locale) {
        if (date == NONE) return getTimeInstance(time, locale);
        if (time == NONE) return getDateInstance(date, locale);
        return wrap(java.text.DateFormat.getDateTimeInstance(date, time, locale));
    }
    public static DateFormat getDateTimeInstance(int date, int time, ULocale locale) {
        return getDateTimeInstance(date, time, locale.toLocale());
    }
    public static Locale[] getAvailableLocales() { return java.text.DateFormat.getAvailableLocales(); }
    public static ULocale[] getAvailableULocales() { return ULocale.getAvailableLocales(); }

    public final String format(Date date) { return format(date, new StringBuffer(), new FieldPosition(0)).toString(); }
    public StringBuffer format(Date date, StringBuffer output, FieldPosition field) {
        int start = output.length();
        format.format(date, output, field);
        return capitalize(output, start);
    }
    public StringBuffer format(Calendar calendar, StringBuffer output, FieldPosition field) {
        java.text.DateFormat formatter = (java.text.DateFormat) format.clone();
        formatter.setTimeZone(calendar.toJavaCalendar().getTimeZone());
        int start = output.length();
        formatter.format(calendar.getTime(), output, field);
        return capitalize(output, start);
    }
    @Override public final StringBuffer format(Object value, StringBuffer output, FieldPosition field) {
        if (value instanceof Calendar) return format((Calendar) value, output, field);
        if (value instanceof Date) return format((Date) value, output, field);
        if (value instanceof Number) return format(new Date(((Number) value).longValue()), output, field);
        throw new IllegalArgumentException("Expected a date, calendar or epoch time");
    }
    public void setContext(DisplayContext context) {
        if (context.type() == DisplayContext.Type.CAPITALIZATION) capitalization = context;
    }
    public DisplayContext getContext(DisplayContext.Type type) {
        return type == DisplayContext.Type.CAPITALIZATION ? capitalization : DisplayContext.STANDARD_NAMES;
    }
    private StringBuffer capitalize(StringBuffer result, int start) {
        if (capitalization == DisplayContext.CAPITALIZATION_FOR_BEGINNING_OF_SENTENCE && start < result.length()) {
            result.setCharAt(start, Character.toTitleCase(result.charAt(start)));
        }
        return result;
    }
    public Date parse(String input) throws ParseException { return format.parse(input); }
    public Date parse(String input, ParsePosition position) { return format.parse(input, position); }
    public void parse(String input, Calendar calendar, ParsePosition position) {
        Date value = parse(input, position);
        if (value != null) calendar.setTime(value);
    }
    @Override public Object parseObject(String input, ParsePosition position) { return parse(input, position); }
    public Calendar getCalendar() {
        java.util.Calendar calendar = format.getCalendar();
        if (calendar == null) {
            calendar = java.util.Calendar.getInstance(format.getTimeZone());
            calendar.setLenient(format.isLenient());
            format.setCalendar(calendar);
        }
        return Calendar.fromJavaCalendar(calendar);
    }
    public void setCalendar(Calendar calendar) { format.setCalendar(calendar.toJavaCalendar()); }
    public TimeZone getTimeZone() { return TimeZone.fromJavaTimeZone(format.getTimeZone()); }
    public void setTimeZone(TimeZone zone) { format.setTimeZone(zone.toJavaTimeZone()); }
    public boolean isLenient() { return format.isLenient(); }
    public void setLenient(boolean value) { format.setLenient(value); }
    @Override public Object clone() {
        DateFormat copy = wrap((java.text.DateFormat) format.clone());
        copy.capitalization = capitalization;
        return copy;
    }
    @Override public int hashCode() { return format.hashCode(); }
    @Override public boolean equals(Object other) {
        return other instanceof DateFormat && format.equals(((DateFormat) other).format);
    }
}
