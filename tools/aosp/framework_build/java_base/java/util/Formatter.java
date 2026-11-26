package java.util;

import java.io.BufferedWriter;
import java.io.Closeable;
import java.io.File;
import java.io.FileNotFoundException;
import java.io.FileOutputStream;
import java.io.Flushable;
import java.io.IOException;
import java.io.OutputStream;
import java.io.OutputStreamWriter;
import java.io.PrintStream;
import java.io.UnsupportedEncodingException;
import java.nio.charset.Charset;
import java.nio.charset.IllegalCharsetNameException;
import java.nio.charset.UnsupportedCharsetException;

/** Uses the embedded runtime's String.format implementation for formatted output. */
public final class Formatter implements Closeable, Flushable {
    private Appendable destination;
    private final Locale locale;
    private IOException lastException;

    public Formatter() { this((Appendable) null); }

    public Formatter(Appendable destination) { this(destination, Locale.getDefault()); }

    public Formatter(Locale locale) { this(null, locale); }

    public Formatter(Appendable destination, Locale locale) {
        this.destination = destination == null ? new StringBuilder() : destination;
        this.locale = locale;
    }

    public Formatter(PrintStream stream) { this((Appendable) Objects.requireNonNull(stream)); }

    public Formatter(OutputStream stream) { this(stream, Charset.defaultCharset(), Locale.getDefault()); }

    public Formatter(OutputStream stream, String charset) throws UnsupportedEncodingException {
        this(stream, charset, Locale.getDefault());
    }

    public Formatter(OutputStream stream, String charset, Locale locale)
            throws UnsupportedEncodingException {
        this(stream, lookupCharset(charset), locale);
    }

    public Formatter(OutputStream stream, Charset charset, Locale locale) {
        this(new BufferedWriter(new OutputStreamWriter(stream, charset)), locale);
    }

    public Formatter(String filename) throws FileNotFoundException { this(new File(filename)); }

    public Formatter(String filename, String charset)
            throws FileNotFoundException, UnsupportedEncodingException {
        this(new File(filename), charset);
    }

    public Formatter(String filename, String charset, Locale locale)
            throws FileNotFoundException, UnsupportedEncodingException {
        this(new File(filename), charset, locale);
    }

    public Formatter(String filename, Charset charset, Locale locale) throws IOException {
        this(new File(filename), charset, locale);
    }

    public Formatter(File file) throws FileNotFoundException {
        this(file, Charset.defaultCharset(), Locale.getDefault());
    }

    public Formatter(File file, String charset)
            throws FileNotFoundException, UnsupportedEncodingException {
        this(file, charset, Locale.getDefault());
    }

    public Formatter(File file, String charset, Locale locale)
            throws FileNotFoundException, UnsupportedEncodingException {
        this(file, lookupCharset(charset), locale);
    }

    public Formatter(File file, Charset charset, Locale locale) throws FileNotFoundException {
        this(open(file, charset), charset, locale);
    }

    private static FileOutputStream open(File file, Charset charset) throws FileNotFoundException {
        Objects.requireNonNull(charset);
        return new FileOutputStream(file);
    }

    private static Charset lookupCharset(String name) throws UnsupportedEncodingException {
        Objects.requireNonNull(name);
        try {
            return Charset.forName(name);
        } catch (IllegalCharsetNameException | UnsupportedCharsetException error) {
            throw new UnsupportedEncodingException(name);
        }
    }

    public Locale locale() {
        out();
        return locale;
    }

    public Appendable out() {
        if (destination == null) throw new FormatterClosedException();
        return destination;
    }

    @Override public String toString() { return out().toString(); }

    public Formatter format(String format, Object... args) { return format(locale, format, args); }

    public Formatter format(Locale locale, String format, Object... args) {
        Appendable out = out();
        try {
            out.append(String.format(locale, format, args));
        } catch (IOException error) {
            lastException = error;
        }
        return this;
    }

    @Override public void flush() {
        if (out() instanceof Flushable flushable) {
            try {
                flushable.flush();
            } catch (IOException error) {
                lastException = error;
            }
        }
    }

    @Override public void close() {
        try {
            if (destination instanceof Closeable closeable) closeable.close();
        } catch (IOException error) {
            lastException = error;
        } finally {
            destination = null;
        }
    }

    public IOException ioException() { return lastException; }
}
