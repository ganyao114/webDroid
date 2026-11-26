package java.net;

import java.io.IOException;
import java.io.InputStream;
import java.io.InterruptedIOException;
import java.io.OutputStream;
import java.util.HashMap;
import java.util.Map;
import java.util.Objects;

/** Nonblocking TCP sockets over the embedder's network transport. */
final class EmbeddedSocketImpl extends SocketImpl {
    private static final int WOULD_BLOCK = -2;
    private final Map<Integer, Integer> options = new HashMap<>();
    private int readTimeout;
    private boolean connected;

    @Override protected void create(boolean stream) throws IOException {
        if (!stream) throw new SocketException("Hosted sockets support TCP streams");
    }

    private native void open(InetAddress address, int port) throws IOException;
    private native boolean finishConnect() throws IOException;
    private native int receive(byte[] bytes, int offset, int count) throws IOException;
    private native int send(byte[] bytes, int offset, int count) throws IOException;
    private native void applyOption(int option, int value) throws SocketException;
    private native void shutdown(int how) throws IOException;
    private native void dispose();

    @Override protected void connect(String host, int port) throws IOException {
        connect(new InetSocketAddress(host, port), 0);
    }

    @Override protected void connect(InetAddress host, int port) throws IOException {
        connect(new InetSocketAddress(host, port), 0);
    }

    @Override protected void connect(SocketAddress endpoint, int timeout) throws IOException {
        if (!(endpoint instanceof InetSocketAddress target)) throw new IllegalArgumentException("Expected an IP endpoint");
        if (target.isUnresolved()) throw new UnknownHostException(target.getHostString());
        open(target.getAddress(), target.getPort());
        long deadline = deadline(timeout);
        try {
            for (var option : options.entrySet()) applyOption(option.getKey(), option.getValue());
            while (!finishConnect()) waitForIo(deadline);
            address = target.getAddress();
            port = target.getPort();
            connected = true;
        } catch (IOException | RuntimeException failure) {
            dispose();
            throw failure;
        }
    }

    private static long deadline(int timeout) {
        return timeout == 0 ? 0 : System.nanoTime() + timeout * 1_000_000L;
    }

    private static void waitForIo(long deadline) throws IOException {
        if (deadline != 0 && System.nanoTime() - deadline >= 0) throw new SocketTimeoutException("TCP I/O timed out");
        try {
            // The guest scheduler can run the other worker and foreground callbacks while we wait.
            Thread.sleep(1);
        } catch (InterruptedException failure) {
            Thread.currentThread().interrupt();
            throw new InterruptedIOException("TCP I/O interrupted");
        }
    }

    @Override protected void bind(InetAddress host, int port) throws IOException {
        if (!host.isAnyLocalAddress() || port != 0) throw new SocketException("Hosted TCP assigns the local endpoint");
    }

    @Override protected void listen(int backlog) throws IOException { throw new SocketException("Hosted TCP supports client sockets"); }
    @Override protected void accept(SocketImpl socket) throws IOException { throw new SocketException("Hosted TCP supports client sockets"); }
    @Override protected void sendUrgentData(int data) throws IOException { throw new SocketException("Hosted TCP has no urgent data"); }
    @Override protected boolean supportsUrgentData() { return false; }

    @Override protected native int available() throws IOException;

    @Override protected InputStream getInputStream() {
        return new InputStream() {
            @Override public int read() throws IOException {
                byte[] one = new byte[1];
                return read(one, 0, 1) < 0 ? -1 : one[0] & 0xff;
            }

            @Override public int read(byte[] bytes, int offset, int count) throws IOException {
                Objects.checkFromIndexSize(offset, count, bytes.length);
                long until = deadline(readTimeout);
                int received;
                while ((received = receive(bytes, offset, count)) == WOULD_BLOCK) waitForIo(until);
                return received;
            }

            @Override public int available() throws IOException { return EmbeddedSocketImpl.this.available(); }
            @Override public void close() throws IOException { getSocket().close(); }
        };
    }

    @Override protected OutputStream getOutputStream() {
        return new OutputStream() {
            @Override public void write(int value) throws IOException { write(new byte[] {(byte) value}); }

            @Override public void write(byte[] bytes, int offset, int count) throws IOException {
                Objects.checkFromIndexSize(offset, count, bytes.length);
                while (count > 0) {
                    int sent = send(bytes, offset, count);
                    if (sent <= 0) waitForIo(0);
                    else {
                        offset += sent;
                        count -= sent;
                    }
                }
            }

            @Override public void close() throws IOException { getSocket().close(); }
        };
    }

    @Override protected void close() {
        dispose();
        connected = false;
    }

    @Override protected void shutdownInput() throws IOException { shutdown(0); }
    @Override protected void shutdownOutput() throws IOException { shutdown(1); }

    @Override public void setOption(int option, Object value) throws SocketException {
        if (option == SO_TIMEOUT) {
            if (!(value instanceof Integer timeout) || timeout < 0) throw new SocketException("Invalid SO_TIMEOUT");
            readTimeout = timeout;
            return;
        }
        int setting = switch (option) {
            case TCP_NODELAY, SO_KEEPALIVE, SO_REUSEADDR -> value instanceof Boolean enabled ? enabled ? 1 : 0 : -1;
            case SO_SNDBUF, SO_RCVBUF -> value instanceof Integer size && size > 0 ? size : -1;
            default -> throw new SocketException("Unsupported hosted TCP option " + option);
        };
        if (setting < 0) throw new SocketException("Invalid hosted TCP option value");
        if (connected) applyOption(option, setting);
        options.put(option, setting);
    }

    @Override public Object getOption(int option) throws SocketException {
        return switch (option) {
            case SO_TIMEOUT -> readTimeout;
            case TCP_NODELAY, SO_KEEPALIVE, SO_REUSEADDR -> options.getOrDefault(option, 0) != 0;
            case SO_SNDBUF, SO_RCVBUF -> options.getOrDefault(option, 0);
            case SO_BINDADDR -> InetAddress.anyLocalAddress();
            default -> throw new SocketException("Unsupported hosted TCP option " + option);
        };
    }
}
