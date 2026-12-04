package android.icu.util;

import java.util.Date;
import java.util.Locale;

public class GregorianCalendar extends Calendar {
    public static final int BC = 0, AD = 1;

    GregorianCalendar(java.util.GregorianCalendar calendar) { super(calendar); }
    public GregorianCalendar() { this(new java.util.GregorianCalendar()); }
    public GregorianCalendar(Locale locale) { this(new java.util.GregorianCalendar(locale)); }
    public GregorianCalendar(ULocale locale) { this(locale.toLocale()); }
    public GregorianCalendar(TimeZone zone) { this(new java.util.GregorianCalendar(zone.toJavaTimeZone())); }
    public GregorianCalendar(TimeZone zone, Locale locale) {
        this(new java.util.GregorianCalendar(zone.toJavaTimeZone(), locale));
    }
    public GregorianCalendar(TimeZone zone, ULocale locale) { this(zone, locale.toLocale()); }
    public GregorianCalendar(int year, int month, int day) { this(new java.util.GregorianCalendar(year, month, day)); }
    public GregorianCalendar(int year, int month, int day, int hour, int minute) {
        this(new java.util.GregorianCalendar(year, month, day, hour, minute));
    }
    public GregorianCalendar(int year, int month, int day, int hour, int minute, int second) {
        this(new java.util.GregorianCalendar(year, month, day, hour, minute, second));
    }

    private java.util.GregorianCalendar delegate() { return (java.util.GregorianCalendar) toJavaCalendar(); }

    public void setGregorianChange(Date date) { delegate().setGregorianChange(date); }
    public final Date getGregorianChange() { return delegate().getGregorianChange(); }
    public boolean isLeapYear(int year) { return delegate().isLeapYear(year); }
}
