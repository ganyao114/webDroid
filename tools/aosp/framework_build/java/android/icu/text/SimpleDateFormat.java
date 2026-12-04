package android.icu.text;

import android.icu.util.ULocale;
import java.util.Date;
import java.util.Locale;

public class SimpleDateFormat extends DateFormat {
    SimpleDateFormat(java.text.SimpleDateFormat format) { super(format); }
    public SimpleDateFormat() { this(new java.text.SimpleDateFormat()); }
    public SimpleDateFormat(String pattern) { this(new java.text.SimpleDateFormat(pattern)); }
    public SimpleDateFormat(String pattern, Locale locale) { this(new java.text.SimpleDateFormat(pattern, locale)); }
    public SimpleDateFormat(String pattern, ULocale locale) { this(pattern, locale.toLocale()); }
    public SimpleDateFormat(String pattern, DateFormatSymbols symbols) {
        this(new java.text.SimpleDateFormat(pattern, symbols.symbols));
    }

    private java.text.SimpleDateFormat delegate() { return (java.text.SimpleDateFormat) format; }

    public String toPattern() { return delegate().toPattern(); }
    public String toLocalizedPattern() { return delegate().toLocalizedPattern(); }
    public void applyPattern(String pattern) { delegate().applyPattern(pattern); }
    public void applyLocalizedPattern(String pattern) { delegate().applyLocalizedPattern(pattern); }
    public Date get2DigitYearStart() { return delegate().get2DigitYearStart(); }
    public void set2DigitYearStart(Date start) { delegate().set2DigitYearStart(start); }
    public DateFormatSymbols getDateFormatSymbols() { return new DateFormatSymbols(delegate().getDateFormatSymbols()); }
    public void setDateFormatSymbols(DateFormatSymbols symbols) { delegate().setDateFormatSymbols(symbols.symbols); }
}
