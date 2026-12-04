package android.icu.util;

import java.io.Serializable;
import java.util.Date;
import java.util.Locale;

public class Calendar implements Serializable, Comparable<Calendar>, Cloneable {
    public static final int ERA = 0, YEAR = 1, MONTH = 2, WEEK_OF_YEAR = 3, WEEK_OF_MONTH = 4,
            DATE = 5, DAY_OF_MONTH = DATE, DAY_OF_YEAR = 6, DAY_OF_WEEK = 7, DAY_OF_WEEK_IN_MONTH = 8,
            AM_PM = 9, HOUR = 10, HOUR_OF_DAY = 11, MINUTE = 12, SECOND = 13, MILLISECOND = 14,
            ZONE_OFFSET = 15, DST_OFFSET = 16;
    public static final int JULIAN_DAY = 20;
    public static final int SUNDAY = 1, MONDAY = 2, TUESDAY = 3, WEDNESDAY = 4, THURSDAY = 5,
            FRIDAY = 6, SATURDAY = 7;
    public static final int JANUARY = 0, FEBRUARY = 1, MARCH = 2, APRIL = 3, MAY = 4, JUNE = 5,
            JULY = 6, AUGUST = 7, SEPTEMBER = 8, OCTOBER = 9, NOVEMBER = 10, DECEMBER = 11,
            UNDECIMBER = 12;
    public static final int AM = 0, PM = 1;

    private final java.util.Calendar calendar;

    Calendar(java.util.Calendar calendar) { this.calendar = calendar; }

    /** @hide */
    public static Calendar fromJavaCalendar(java.util.Calendar calendar) {
        return calendar instanceof java.util.GregorianCalendar
                ? new GregorianCalendar((java.util.GregorianCalendar) calendar) : new Calendar(calendar);
    }

    /** @hide */
    public java.util.Calendar toJavaCalendar() { return calendar; }

    public static Calendar getInstance() { return fromJavaCalendar(java.util.Calendar.getInstance()); }
    public static Calendar getInstance(Locale locale) {
        return fromJavaCalendar(java.util.Calendar.getInstance(locale));
    }
    public static Calendar getInstance(ULocale locale) { return getInstance(locale.toLocale()); }
    public static Calendar getInstance(TimeZone zone) {
        return fromJavaCalendar(java.util.Calendar.getInstance(zone.toJavaTimeZone()));
    }
    public static Calendar getInstance(TimeZone zone, Locale locale) {
        return fromJavaCalendar(java.util.Calendar.getInstance(zone.toJavaTimeZone(), locale));
    }
    public static Calendar getInstance(TimeZone zone, ULocale locale) { return getInstance(zone, locale.toLocale()); }
    public static Locale[] getAvailableLocales() { return java.util.Calendar.getAvailableLocales(); }
    public static ULocale[] getAvailableULocales() { return ULocale.getAvailableLocales(); }

    public final Date getTime() { return calendar.getTime(); }
    public final void setTime(Date date) { calendar.setTime(date); }
    public long getTimeInMillis() { return calendar.getTimeInMillis(); }
    public void setTimeInMillis(long time) { calendar.setTimeInMillis(time); }
    public final int get(int field) {
        if (field == JULIAN_DAY) {
            long time = getTimeInMillis();
            long day = Math.floorDiv(time, 86400000L);
            long localMillis = Math.floorMod(time, 86400000L) + calendar.getTimeZone().getOffset(time);
            return (int) (2440588L + day + Math.floorDiv(localMillis, 86400000L));
        }
        return calendar.get(field);
    }
    public final void set(int field, int value) { calendar.set(field, value); }
    public final void set(int year, int month, int day) { calendar.set(year, month, day); }
    public final void set(int year, int month, int day, int hour, int minute) {
        calendar.set(year, month, day, hour, minute);
    }
    public final void set(int year, int month, int day, int hour, int minute, int second) {
        calendar.set(year, month, day, hour, minute, second);
    }
    public final void clear() { calendar.clear(); }
    public final void clear(int field) { calendar.clear(field); }
    public final boolean isSet(int field) { return calendar.isSet(field); }
    public void add(int field, int amount) { calendar.add(field, amount); }
    public void roll(int field, int amount) { calendar.roll(field, amount); }
    public final void roll(int field, boolean up) { calendar.roll(field, up); }
    public int getMinimum(int field) { return calendar.getMinimum(field); }
    public int getMaximum(int field) { return calendar.getMaximum(field); }
    public int getActualMinimum(int field) { return calendar.getActualMinimum(field); }
    public int getActualMaximum(int field) { return calendar.getActualMaximum(field); }
    public int getGreatestMinimum(int field) { return calendar.getGreatestMinimum(field); }
    public int getLeastMaximum(int field) { return calendar.getLeastMaximum(field); }
    public TimeZone getTimeZone() { return TimeZone.fromJavaTimeZone(calendar.getTimeZone()); }
    public void setTimeZone(TimeZone zone) { calendar.setTimeZone(zone.toJavaTimeZone()); }
    public int getFirstDayOfWeek() { return calendar.getFirstDayOfWeek(); }
    public void setFirstDayOfWeek(int value) { calendar.setFirstDayOfWeek(value); }
    public int getMinimalDaysInFirstWeek() { return calendar.getMinimalDaysInFirstWeek(); }
    public void setMinimalDaysInFirstWeek(int value) { calendar.setMinimalDaysInFirstWeek(value); }
    public boolean isLenient() { return calendar.isLenient(); }
    public void setLenient(boolean value) { calendar.setLenient(value); }
    public boolean before(Object other) { return other instanceof Calendar && compareTo((Calendar) other) < 0; }
    public boolean after(Object other) { return other instanceof Calendar && compareTo((Calendar) other) > 0; }
    @Override public int compareTo(Calendar other) { return calendar.compareTo(other.calendar); }
    @Override public Object clone() { return fromJavaCalendar((java.util.Calendar) calendar.clone()); }
    @Override public int hashCode() { return calendar.hashCode(); }
    @Override public boolean equals(Object other) {
        return other instanceof Calendar && calendar.equals(((Calendar) other).calendar);
    }
}
