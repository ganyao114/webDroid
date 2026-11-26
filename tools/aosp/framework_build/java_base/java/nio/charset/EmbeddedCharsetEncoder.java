package java.nio.charset;

import java.nio.ByteBuffer;
import java.nio.CharBuffer;
import java.util.Arrays;

final class EmbeddedCharsetEncoder extends CharsetEncoder {
    private static final int ASCII = 0;
    private static final int LATIN1 = 1;
    private static final int UTF8 = 2;
    private static final int UTF16 = 3;
    private static final int UTF32 = 4;

    private final int encoding;
    private final boolean littleEndian;
    private final boolean emitsBom;
    private boolean pendingBom;

    EmbeddedCharsetEncoder(Charset charset) {
        this(charset, encodingOf(charset.name()), charset.name().endsWith("LE"), charset.name().equals("UTF-16"));
    }

    private EmbeddedCharsetEncoder(Charset charset, int encoding, boolean littleEndian, boolean emitsBom) {
        super(charset, encoding == UTF32 ? 4 : encoding == UTF16 ? 2 : 1,
                encoding == UTF32 || emitsBom ? 4 : encoding == UTF16 ? 2 : encoding == UTF8 ? 3 : 1,
                replacementFor(encoding, littleEndian));
        this.encoding = encoding;
        this.littleEndian = littleEndian;
        this.emitsBom = emitsBom;
        implReset();
    }

    private static int encodingOf(String name) {
        return switch (name) {
            case "US-ASCII" -> ASCII;
            case "ISO-8859-1" -> LATIN1;
            case "UTF-8" -> UTF8;
            case "UTF-16", "UTF-16LE", "UTF-16BE" -> UTF16;
            case "UTF-32", "UTF-32LE", "UTF-32BE" -> UTF32;
            default -> throw new UnsupportedCharsetException(name);
        };
    }

    private static byte[] replacementFor(int encoding, boolean littleEndian) {
        return switch (encoding) {
            case UTF16 -> littleEndian ? new byte[] {(byte) 0xfd, (byte) 0xff} : new byte[] {(byte) 0xff, (byte) 0xfd};
            case UTF32 -> littleEndian ? new byte[] {(byte) 0xfd, (byte) 0xff, 0, 0} : new byte[] {0, 0, (byte) 0xff, (byte) 0xfd};
            default -> new byte[] {'?'};
        };
    }

    @Override protected void implReset() {
        pendingBom = emitsBom;
    }

    @Override public boolean isLegalReplacement(byte[] bytes) {
        String name = charset().name();
        Charset charset = switch (name) {
            case "UTF-16" -> Charset.forName("UTF-16BE");
            case "UTF-32" -> Charset.forName("UTF-32BE");
            default -> charset();
        };
        return Arrays.equals(bytes, new String(bytes, charset).getBytes(charset));
    }

    @Override protected CoderResult encodeLoop(CharBuffer input, ByteBuffer output) {
        if (pendingBom && input.hasRemaining()) {
            if (output.remaining() < 2) return CoderResult.OVERFLOW;
            putWord(output, 0xfeff, 2);
            pendingBom = false;
        }
        while (input.hasRemaining()) {
            int index = input.position();
            char first = input.get(index);
            int scalar = first;
            int units = 1;
            if (Character.isHighSurrogate(first)) {
                if (input.remaining() < 2) return CoderResult.UNDERFLOW;
                char second = input.get(index + 1);
                if (!Character.isLowSurrogate(second)) return CoderResult.malformedForLength(1);
                scalar = Character.toCodePoint(first, second);
                units = 2;
            } else if (Character.isLowSurrogate(first)) {
                return CoderResult.malformedForLength(1);
            }

            switch (encoding) {
                case ASCII, LATIN1 -> {
                    if (scalar > (encoding == ASCII ? 0x7f : 0xff)) return CoderResult.unmappableForLength(units);
                    if (!output.hasRemaining()) return CoderResult.OVERFLOW;
                    output.put((byte) scalar);
                }
                case UTF8 -> {
                    int bytes = scalar < 0x80 ? 1 : scalar < 0x800 ? 2 : scalar < 0x10000 ? 3 : 4;
                    if (output.remaining() < bytes) return CoderResult.OVERFLOW;
                    if (bytes == 1) output.put((byte) scalar);
                    else {
                        output.put((byte) ((0xff << (8 - bytes)) | (scalar >>> ((bytes - 1) * 6))));
                        for (int shift = (bytes - 2) * 6; shift >= 0; shift -= 6) {
                            output.put((byte) (0x80 | ((scalar >>> shift) & 0x3f)));
                        }
                    }
                }
                case UTF16 -> {
                    if (output.remaining() < 2 * units) return CoderResult.OVERFLOW;
                    putWord(output, first, 2);
                    if (units == 2) putWord(output, input.get(index + 1), 2);
                }
                case UTF32 -> {
                    if (output.remaining() < 4) return CoderResult.OVERFLOW;
                    putWord(output, scalar, 4);
                }
            }
            input.position(index + units);
        }
        return CoderResult.UNDERFLOW;
    }

    private void putWord(ByteBuffer output, int value, int bytes) {
        for (int byteIndex = 0; byteIndex < bytes; byteIndex++) {
            int shift = (littleEndian ? byteIndex : bytes - byteIndex - 1) * 8;
            output.put((byte) (value >>> shift));
        }
    }
}
