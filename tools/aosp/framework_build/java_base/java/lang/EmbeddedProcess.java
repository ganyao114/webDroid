package java.lang;

import java.io.ByteArrayInputStream;
import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import java.nio.charset.StandardCharsets;
import java.util.StringTokenizer;

/** A completed command executed against the guest's system state. */
final class EmbeddedProcess extends Process {
    private final InputStream output;
    private final InputStream error = new ByteArrayInputStream(new byte[0]);
    private final OutputStream input = OutputStream.nullOutputStream();

    private EmbeddedProcess(String output) {
        this.output = new ByteArrayInputStream(output.getBytes(StandardCharsets.UTF_8));
    }

    static Process start(String command) throws IOException {
        if (command.isEmpty()) throw new IllegalArgumentException("Empty command");
        var words = new StringTokenizer(command);
        if (!words.hasMoreTokens()) throw new IOException("Missing command");
        String executable = words.nextToken();
        if ((!executable.equals("getprop") && !executable.equals("/system/bin/getprop"))
                || words.countTokens() != 1) {
            throw new IOException("Command unavailable in the guest: " + executable);
        }
        return new EmbeddedProcess(getProperty(words.nextToken()) + "\n");
    }

    private static native String getProperty(String name);

    @Override public OutputStream getOutputStream() { return input; }
    @Override public InputStream getInputStream() { return output; }
    @Override public InputStream getErrorStream() { return error; }
    @Override public int waitFor() { return 0; }
    @Override public int exitValue() { return 0; }
    @Override public void destroy() {}
}
