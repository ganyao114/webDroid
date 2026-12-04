package android.icu.text;

import android.icu.util.ULocale;
import java.text.CharacterIterator;
import java.util.Locale;

public abstract class BreakIterator implements Cloneable {
    public static final int DONE = -1;

    protected BreakIterator() {}

    public abstract int first();
    public abstract int last();
    public abstract int next(int count);
    public abstract int next();
    public abstract int previous();
    public abstract int following(int offset);
    public abstract int current();
    public abstract CharacterIterator getText();
    public abstract void setText(CharacterIterator text);

    public void setText(String text) { setText(new java.text.StringCharacterIterator(text)); }
    public void setText(CharSequence text) { setText(text.toString()); }
    public int preceding(int offset) {
        int next = following(offset);
        while (next >= offset) next = previous();
        return next;
    }
    public boolean isBoundary(int offset) {
        return offset == getText().getBeginIndex() || following(offset - 1) == offset;
    }

    public static BreakIterator getCharacterInstance() { return wrap(java.text.BreakIterator.getCharacterInstance()); }
    public static BreakIterator getCharacterInstance(Locale locale) {
        return wrap(java.text.BreakIterator.getCharacterInstance(locale));
    }
    public static BreakIterator getCharacterInstance(ULocale locale) { return getCharacterInstance(locale.toLocale()); }
    public static BreakIterator getWordInstance() { return wrap(java.text.BreakIterator.getWordInstance()); }
    public static BreakIterator getWordInstance(Locale locale) { return wrap(java.text.BreakIterator.getWordInstance(locale)); }
    public static BreakIterator getWordInstance(ULocale locale) { return getWordInstance(locale.toLocale()); }
    public static BreakIterator getLineInstance() { return wrap(java.text.BreakIterator.getLineInstance()); }
    public static BreakIterator getLineInstance(Locale locale) { return wrap(java.text.BreakIterator.getLineInstance(locale)); }
    public static BreakIterator getLineInstance(ULocale locale) { return getLineInstance(locale.toLocale()); }
    public static BreakIterator getSentenceInstance() { return wrap(java.text.BreakIterator.getSentenceInstance()); }
    public static BreakIterator getSentenceInstance(Locale locale) {
        return wrap(java.text.BreakIterator.getSentenceInstance(locale));
    }
    public static BreakIterator getSentenceInstance(ULocale locale) { return getSentenceInstance(locale.toLocale()); }
    public static BreakIterator getTitleInstance() { return getWordInstance(); }
    public static BreakIterator getTitleInstance(Locale locale) { return getWordInstance(locale); }
    public static BreakIterator getTitleInstance(ULocale locale) { return getWordInstance(locale); }
    public static Locale[] getAvailableLocales() { return java.text.BreakIterator.getAvailableLocales(); }
    public static ULocale[] getAvailableULocales() { return ULocale.getAvailableLocales(); }
    public int getRuleStatus() { return 0; }
    public int getRuleStatusVec(int[] values) {
        if (values != null && values.length != 0) values[0] = getRuleStatus();
        return 1;
    }

    @Override public Object clone() {
        try {
            return super.clone();
        } catch (CloneNotSupportedException e) {
            throw new AssertionError(e);
        }
    }

    private static BreakIterator wrap(java.text.BreakIterator iterator) { return new Delegate(iterator); }

    private static final class Delegate extends BreakIterator {
        private final java.text.BreakIterator iterator;

        Delegate(java.text.BreakIterator iterator) { this.iterator = iterator; }
        @Override public int first() { return iterator.first(); }
        @Override public int last() { return iterator.last(); }
        @Override public int next(int count) { return iterator.next(count); }
        @Override public int next() { return iterator.next(); }
        @Override public int previous() { return iterator.previous(); }
        @Override public int following(int offset) { return iterator.following(offset); }
        @Override public int preceding(int offset) { return iterator.preceding(offset); }
        @Override public boolean isBoundary(int offset) { return iterator.isBoundary(offset); }
        @Override public int current() { return iterator.current(); }
        @Override public CharacterIterator getText() { return iterator.getText(); }
        @Override public void setText(CharacterIterator text) { iterator.setText(text); }
        @Override public Object clone() { return wrap((java.text.BreakIterator) iterator.clone()); }
    }
}
