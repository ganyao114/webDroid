package android.icu.util;

import java.io.Serializable;
import java.util.Date;
import java.util.Locale;

public class TimeZone implements Serializable, Cloneable {
    public static final int SHORT = java.util.TimeZone.SHORT, LONG = java.util.TimeZone.LONG;
    public static final String UNKNOWN_ZONE_ID = "Etc/Unknown";
    public static final TimeZone GMT_ZONE = getFrozenTimeZone("GMT");
    public static final TimeZone UNKNOWN_ZONE = getFrozenTimeZone(UNKNOWN_ZONE_ID);

    private final java.util.TimeZone zone;
    private boolean frozen;

    private TimeZone(java.util.TimeZone zone) { this.zone = zone; }

    /** @hide */
    public static TimeZone fromJavaTimeZone(java.util.TimeZone zone) { return new TimeZone(zone); }

    /** @hide */
    public java.util.TimeZone toJavaTimeZone() { return (java.util.TimeZone) zone.clone(); }

    public static TimeZone getTimeZone(String id) {
        java.util.TimeZone zone = java.util.TimeZone.getTimeZone(id);
        if (zone.getID().equals("GMT") && !id.equals("GMT")) zone.setID(UNKNOWN_ZONE_ID);
        return new TimeZone(zone);
    }
    public static TimeZone getFrozenTimeZone(String id) { return getTimeZone(id).freeze(); }
    public static String[] getAvailableIDs() { return java.util.TimeZone.getAvailableIDs(); }
    public static String[] getAvailableIDs(int offset) { return java.util.TimeZone.getAvailableIDs(offset); }
    public static TimeZone getDefault() { return fromJavaTimeZone(java.util.TimeZone.getDefault()); }
    public static void setDefault(TimeZone zone) {
        java.util.TimeZone.setDefault(zone == null ? null : zone.toJavaTimeZone());
    }

    public String getID() { return zone.getID(); }
    public void setID(String id) { checkMutable(); zone.setID(id); }
    public int getRawOffset() { return zone.getRawOffset(); }
    public void setRawOffset(int offset) { checkMutable(); zone.setRawOffset(offset); }
    public int getOffset(long time) { return zone.getOffset(time); }
    public int getOffset(int era, int year, int month, int day, int dayOfWeek, int milliseconds) {
        return zone.getOffset(era, year, month, day, dayOfWeek, milliseconds);
    }
    public int getDSTSavings() { return zone.getDSTSavings(); }
    public boolean useDaylightTime() { return zone.useDaylightTime(); }
    public boolean observesDaylightTime() { return zone.observesDaylightTime(); }
    public boolean inDaylightTime(Date date) { return zone.inDaylightTime(date); }
    public boolean hasSameRules(TimeZone other) { return other != null && zone.hasSameRules(other.zone); }
    public final String getDisplayName() { return zone.getDisplayName(); }
    public final String getDisplayName(Locale locale) { return zone.getDisplayName(locale); }
    public final String getDisplayName(ULocale locale) { return getDisplayName(locale.toLocale()); }
    public final String getDisplayName(boolean daylight, int style) { return zone.getDisplayName(daylight, style); }
    public String getDisplayName(boolean daylight, int style, Locale locale) {
        return zone.getDisplayName(daylight, style, locale);
    }
    public String getDisplayName(boolean daylight, int style, ULocale locale) {
        return getDisplayName(daylight, style, locale.toLocale());
    }

    public boolean isFrozen() { return frozen; }
    public TimeZone freeze() { frozen = true; return this; }
    public TimeZone cloneAsThawed() { return new TimeZone(toJavaTimeZone()); }
    private void checkMutable() {
        if (frozen) throw new UnsupportedOperationException("Time zone is frozen");
    }
    @Override public Object clone() { return frozen ? this : cloneAsThawed(); }
    @Override public int hashCode() { return zone.hashCode(); }
    @Override public boolean equals(Object other) {
        return other instanceof TimeZone && zone.equals(((TimeZone) other).zone);
    }
}
