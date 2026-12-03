package java.nio.channels;

import java.io.IOException;
import java.net.InetSocketAddress;
import java.net.Socket;
import java.net.SocketAddress;
import java.net.SocketOption;
import java.nio.ByteBuffer;
import java.nio.ReadOnlyBufferException;
import java.nio.channels.spi.SelectorProvider;
import java.util.Objects;
import java.util.Set;

/** Blocking NIO access to the embedded stream socket transport. */
public final class EmbeddedSocketChannel extends SocketChannel {
    private final Socket socket = new Socket();
    private final Object reader = new Object();
    private final Object writer = new Object();

    public EmbeddedSocketChannel(SelectorProvider provider) {
        super(provider);
    }

    @Override
    public Socket socket() { return socket; }

    @Override
    public boolean isConnected() { return isOpen() && socket.isConnected(); }

    @Override
    public boolean isConnectionPending() { return false; }

    @Override
    public boolean connect(SocketAddress remote) throws IOException {
        synchronized (blockingLock()) {
            requireOpen();
            if (isConnected()) throw new AlreadyConnectedException();
            Objects.requireNonNull(remote);
            if (!(remote instanceof InetSocketAddress address)) throw new UnsupportedAddressTypeException();
            if (address.isUnresolved()) throw new UnresolvedAddressException();
            try {
                socket.connect(address);
                return true;
            } catch (IOException e) {
                try {
                    close();
                } catch (IOException closeError) {
                    e.addSuppressed(closeError);
                }
                throw e;
            }
        }
    }

    @Override
    public boolean finishConnect() throws IOException {
        requireOpen();
        if (!isConnected()) throw new NoConnectionPendingException();
        return true;
    }

    @Override
    public SocketChannel bind(SocketAddress local) throws IOException {
        requireOpen();
        if (socket.isBound()) throw new AlreadyBoundException();
        if (local != null && !(local instanceof InetSocketAddress)) throw new UnsupportedAddressTypeException();
        if (local instanceof InetSocketAddress address && address.isUnresolved()) throw new UnresolvedAddressException();
        socket.bind(local);
        return this;
    }

    @Override
    public <T> SocketChannel setOption(SocketOption<T> option, T value) throws IOException {
        requireOpen();
        socket.setOption(option, value);
        return this;
    }

    @Override
    public <T> T getOption(SocketOption<T> option) throws IOException {
        requireOpen();
        return socket.getOption(option);
    }

    @Override
    public Set<SocketOption<?>> supportedOptions() {
        return socket.supportedOptions();
    }

    @Override
    public SocketChannel shutdownInput() throws IOException {
        requireConnected();
        socket.shutdownInput();
        return this;
    }

    @Override
    public SocketChannel shutdownOutput() throws IOException {
        requireConnected();
        socket.shutdownOutput();
        return this;
    }

    @Override
    public SocketAddress getLocalAddress() throws IOException {
        requireOpen();
        return socket.getLocalSocketAddress();
    }

    @Override
    public SocketAddress getRemoteAddress() throws IOException {
        requireOpen();
        return socket.getRemoteSocketAddress();
    }

    @Override
    public int read(ByteBuffer dst) throws IOException {
        synchronized (reader) {
            requireConnected();
            if (dst.isReadOnly()) throw new ReadOnlyBufferException();
            if (!dst.hasRemaining()) return 0;
            if (socket.isInputShutdown()) return -1;
            byte[] bytes = new byte[Math.min(dst.remaining(), 8192)];
            int count = socket.getInputStream().read(bytes);
            if (count > 0) dst.put(bytes, 0, count);
            return count;
        }
    }

    @Override
    public long read(ByteBuffer[] dsts, int offset, int length) throws IOException {
        Objects.checkFromIndexSize(offset, length, dsts.length);
        synchronized (reader) {
            requireConnected();
            for (int i = offset; i < offset + length; i++) {
                if (dsts[i].isReadOnly()) throw new ReadOnlyBufferException();
            }
            long count = 0;
            for (int i = offset; i < offset + length; i++) {
                if (!dsts[i].hasRemaining()) continue;
                if (count > 0 && socket.getInputStream().available() == 0) break;
                int got = read(dsts[i]);
                if (got < 0) return count == 0 ? -1 : count;
                count += got;
                if (dsts[i].hasRemaining()) break;
            }
            return count;
        }
    }

    @Override
    public int write(ByteBuffer src) throws IOException {
        synchronized (writer) {
            requireConnected();
            if (socket.isOutputShutdown()) throw new ClosedChannelException();
            int count = Math.min(src.remaining(), 8192);
            if (count == 0) return 0;
            byte[] bytes = new byte[count];
            src.duplicate().get(bytes);
            socket.getOutputStream().write(bytes);
            src.position(src.position() + count);
            return count;
        }
    }

    @Override
    public long write(ByteBuffer[] srcs, int offset, int length) throws IOException {
        Objects.checkFromIndexSize(offset, length, srcs.length);
        synchronized (writer) {
            requireConnected();
            long count = 0;
            for (int i = offset; i < offset + length; i++) {
                count += write(srcs[i]);
                if (srcs[i].hasRemaining()) break;
            }
            return count;
        }
    }

    @Override
    protected void implCloseSelectableChannel() throws IOException {
        socket.close();
    }

    @Override
    protected void implConfigureBlocking(boolean block) {
        if (!block) throw new UnsupportedOperationException("Non-blocking socket channels are unavailable");
    }

    private void requireOpen() throws ClosedChannelException {
        if (!isOpen() || socket.isClosed()) throw new ClosedChannelException();
    }

    private void requireConnected() throws ClosedChannelException {
        requireOpen();
        if (!socket.isConnected()) throw new NotYetConnectedException();
    }
}
