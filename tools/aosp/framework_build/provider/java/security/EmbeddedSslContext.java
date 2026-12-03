package java.security;

import java.io.EOFException;
import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import java.net.InetAddress;
import java.net.InetSocketAddress;
import java.net.Socket;
import java.net.SocketAddress;
import java.net.SocketException;
import java.security.cert.Certificate;
import java.security.cert.CertificateException;
import java.security.cert.X509Certificate;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.LinkedHashMap;
import java.util.List;
import java.util.Map;
import java.util.Objects;
import javax.net.ssl.HandshakeCompletedEvent;
import javax.net.ssl.HandshakeCompletedListener;
import javax.net.ssl.KeyManager;
import javax.net.ssl.SNIHostName;
import javax.net.ssl.SNIServerName;
import javax.net.ssl.SSLContextSpi;
import javax.net.ssl.SSLEngine;
import javax.net.ssl.SSLException;
import javax.net.ssl.SSLHandshakeException;
import javax.net.ssl.SSLParameters;
import javax.net.ssl.SSLPeerUnverifiedException;
import javax.net.ssl.SSLServerSocketFactory;
import javax.net.ssl.SSLSession;
import javax.net.ssl.SSLSessionBindingEvent;
import javax.net.ssl.SSLSessionBindingListener;
import javax.net.ssl.SSLSessionContext;
import javax.net.ssl.SSLSocket;
import javax.net.ssl.SSLSocketFactory;
import javax.net.ssl.TrustManager;
import javax.net.ssl.TrustManagerFactory;
import javax.net.ssl.X509TrustManager;

/** JSSE client sockets backed by BoringSSL and the guest's stream sockets. */
final class EmbeddedSslContext extends SSLContextSpi {
    private static final String TLS12 = "TLSv1.2";
    private static final String TLS13 = "TLSv1.3";
    private final String[] protocols;
    private ClientFactory factory;

    EmbeddedSslContext(String protocol) throws NoSuchAlgorithmException {
        protocols = switch (protocol) {
            case TLS12 -> new String[] {TLS12};
            case TLS13 -> new String[] {TLS13};
            default -> new String[] {TLS13, TLS12};
        };
        if (protocol.equals("Default")) {
            try {
                engineInit(null, null, null);
            } catch (KeyManagementException failure) {
                throw new NoSuchAlgorithmException("Could not initialize the default TLS context", failure);
            }
        }
    }

    @Override protected void engineInit(KeyManager[] keys, TrustManager[] managers, SecureRandom random)
            throws KeyManagementException {
        if (keys != null && keys.length != 0) throw new KeyManagementException("TLS client keys are unsupported");
        if (managers == null) {
            try {
                var trust = TrustManagerFactory.getInstance(TrustManagerFactory.getDefaultAlgorithm());
                trust.init((KeyStore) null);
                managers = trust.getTrustManagers();
            } catch (GeneralSecurityException failure) {
                throw new KeyManagementException("Could not initialize the TLS trust manager", failure);
            }
        }
        for (TrustManager manager : managers) {
            if (manager instanceof X509TrustManager x509) {
                factory = new ClientFactory(x509, protocols);
                return;
            }
        }
        throw new KeyManagementException("An X.509 trust manager is required");
    }

    @Override protected SSLSocketFactory engineGetSocketFactory() {
        if (factory == null) throw new IllegalStateException("Initialize the TLS context before creating sockets");
        return factory;
    }

    @Override protected SSLParameters engineGetDefaultSSLParameters() {
        return new SSLParameters(ClientSocket.supportedCiphers(), protocols);
    }

    @Override protected SSLParameters engineGetSupportedSSLParameters() {
        return new SSLParameters(ClientSocket.supportedCiphers(), new String[] {TLS13, TLS12});
    }

    @Override protected SSLServerSocketFactory engineGetServerSocketFactory() {
        throw new UnsupportedOperationException("The hosted TLS provider supports client sockets");
    }

    @Override protected SSLEngine engineCreateSSLEngine() {
        throw new UnsupportedOperationException("The hosted TLS provider supplies SSLSocket transport");
    }

    @Override protected SSLEngine engineCreateSSLEngine(String host, int port) { return engineCreateSSLEngine(); }
    @Override protected SSLSessionContext engineGetClientSessionContext() { return null; }
    @Override protected SSLSessionContext engineGetServerSessionContext() { return null; }

    private static final class ClientFactory extends SSLSocketFactory {
        private final X509TrustManager trust;
        private final String[] protocols;

        ClientFactory(X509TrustManager trust, String[] protocols) {
            this.trust = trust;
            this.protocols = protocols;
        }

        @Override public String[] getDefaultCipherSuites() { return getSupportedCipherSuites(); }
        @Override public String[] getSupportedCipherSuites() { return ClientSocket.supportedCiphers(); }

        @Override public Socket createSocket() throws IOException {
            return new ClientSocket(new Socket(), "", true, trust, protocols);
        }

        @Override public Socket createSocket(Socket socket, String host, int port, boolean autoClose)
                throws IOException {
            if (!socket.isConnected()) throw new SocketException("Underlying socket is unconnected");
            return new ClientSocket(socket, host, autoClose, trust, protocols);
        }

        private Socket connect(InetSocketAddress target, InetSocketAddress local) throws IOException {
            var socket = (ClientSocket) createSocket();
            try {
                if (local != null) socket.bind(local);
                socket.connect(target);
                return socket;
            } catch (IOException | RuntimeException failure) {
                try {
                    socket.close();
                } catch (IOException closeFailure) {
                    failure.addSuppressed(closeFailure);
                }
                throw failure;
            }
        }

        @Override public Socket createSocket(String host, int port) throws IOException {
            return connect(new InetSocketAddress(host, port), null);
        }

        @Override public Socket createSocket(InetAddress host, int port) throws IOException {
            return connect(new InetSocketAddress(host, port), null);
        }

        @Override public Socket createSocket(String host, int port, InetAddress local, int localPort)
                throws IOException {
            return connect(new InetSocketAddress(host, port), new InetSocketAddress(local, localPort));
        }

        @Override public Socket createSocket(InetAddress host, int port, InetAddress local, int localPort)
                throws IOException {
            return connect(new InetSocketAddress(host, port), new InetSocketAddress(local, localPort));
        }
    }

    private static final class ClientSocket extends SSLSocket {
        private static final int HANDSHAKE = 0, READ = 1, WRITE = 2, CLOSE = 3, SUPPLY = 4, DRAIN = 5;
        private static final int WANT_READ = -2, WANT_WRITE = -3;
        private static final int TLS_RECORD = 16 * 1024;
        private final Socket transport;
        private final boolean autoClose;
        private final X509TrustManager trust;
        private final List<HandshakeCompletedListener> listeners = new ArrayList<>();
        private String host;
        private String[] protocols;
        private String[] ciphers;
        private String[] alpn = new String[0];
        private String endpointIdentification;
        private List<SNIServerName> serverNames;
        private boolean allowNewSession = true;
        private boolean closed;
        private volatile Session session;
        private InputStream wireIn;
        private OutputStream wireOut;
        private byte[] encrypted;

        ClientSocket(Socket transport, String host, boolean autoClose, X509TrustManager trust, String[] protocols) {
            this.transport = Objects.requireNonNull(transport);
            this.host = Objects.requireNonNull(host);
            this.autoClose = autoClose;
            this.trust = trust;
            this.protocols = protocols.clone();
            ciphers = supportedCiphers();
        }

        private static native String[] supportedCiphers();
        private native void begin(String host, int versions, String[] ciphers, String[] alpn) throws SSLException;
        private native int step(int operation, byte[] data, int offset, int count) throws SSLException;
        private native byte[][] certificates() throws SSLException;
        private native String[] details();
        private native byte[] sessionId();
        private static native void checkHost(byte[] certificate, String host) throws SSLException;
        private native void dispose();

        @Override public void connect(SocketAddress endpoint) throws IOException { connect(endpoint, 0); }

        @Override public void connect(SocketAddress endpoint, int timeout) throws IOException {
            transport.connect(endpoint, timeout);
            if (endpoint instanceof InetSocketAddress inet) host = inet.getHostString();
        }

        @Override public void bind(SocketAddress endpoint) throws IOException { transport.bind(endpoint); }
        @Override public InetAddress getInetAddress() { return transport.getInetAddress(); }
        @Override public InetAddress getLocalAddress() { return transport.getLocalAddress(); }
        @Override public int getPort() { return transport.getPort(); }
        @Override public int getLocalPort() { return transport.getLocalPort(); }
        @Override public SocketAddress getRemoteSocketAddress() { return transport.getRemoteSocketAddress(); }
        @Override public SocketAddress getLocalSocketAddress() { return transport.getLocalSocketAddress(); }
        @Override public boolean isBound() { return transport.isBound(); }
        @Override public boolean isConnected() { return transport.isConnected(); }
        @Override public boolean isClosed() { return closed || transport.isClosed(); }
        @Override public void setSoTimeout(int timeout) throws SocketException { transport.setSoTimeout(timeout); }
        @Override public int getSoTimeout() throws SocketException { return transport.getSoTimeout(); }
        @Override public void setTcpNoDelay(boolean enable) throws SocketException { transport.setTcpNoDelay(enable); }
        @Override public boolean getTcpNoDelay() throws SocketException { return transport.getTcpNoDelay(); }
        @Override public void setKeepAlive(boolean enable) throws SocketException { transport.setKeepAlive(enable); }
        @Override public boolean getKeepAlive() throws SocketException { return transport.getKeepAlive(); }

        @Override public String[] getSupportedCipherSuites() { return supportedCiphers(); }
        @Override public String[] getEnabledCipherSuites() { return ciphers.clone(); }
        @Override public void setEnabledCipherSuites(String[] suites) { ciphers = checked(suites, supportedCiphers()); }
        @Override public String[] getSupportedProtocols() { return new String[] {TLS13, TLS12}; }
        @Override public String[] getEnabledProtocols() { return protocols.clone(); }
        @Override public void setEnabledProtocols(String[] values) { protocols = checked(values, getSupportedProtocols()); }

        private static String[] checked(String[] selected, String[] available) {
            if (selected == null) throw new IllegalArgumentException("TLS options must be non-null");
            for (String item : selected) {
                if (!Arrays.asList(available).contains(item)) throw new IllegalArgumentException("Unsupported TLS option " + item);
            }
            return selected.clone();
        }

        @Override public SSLParameters getSSLParameters() {
            var parameters = super.getSSLParameters();
            parameters.setEndpointIdentificationAlgorithm(endpointIdentification);
            parameters.setServerNames(serverNames);
            parameters.setApplicationProtocols(alpn);
            return parameters;
        }

        @Override public void setSSLParameters(SSLParameters parameters) {
            super.setSSLParameters(parameters);
            endpointIdentification = parameters.getEndpointIdentificationAlgorithm();
            serverNames = parameters.getServerNames();
            alpn = parameters.getApplicationProtocols();
        }

        @Override public void setUseClientMode(boolean client) {
            if (!client) throw new IllegalArgumentException("This TLS socket supports client mode");
        }

        @Override public boolean getUseClientMode() { return true; }
        @Override public void setNeedClientAuth(boolean need) { if (need) setUseClientMode(false); }
        @Override public boolean getNeedClientAuth() { return false; }
        @Override public void setWantClientAuth(boolean want) { if (want) setUseClientMode(false); }
        @Override public boolean getWantClientAuth() { return false; }
        @Override public void setEnableSessionCreation(boolean enable) { allowNewSession = enable; }
        @Override public boolean getEnableSessionCreation() { return allowNewSession; }

        private String serverName() {
            if (serverNames == null) return host;
            for (SNIServerName name : serverNames) {
                if (name.getType() == 0) return new SNIHostName(name.getEncoded()).getAsciiName();
            }
            return "";
        }

        @Override public synchronized void addHandshakeCompletedListener(HandshakeCompletedListener listener) {
            if (listener == null) throw new IllegalArgumentException("Missing TLS handshake listener");
            listeners.add(listener);
        }

        @Override public synchronized void removeHandshakeCompletedListener(HandshakeCompletedListener listener) {
            if (!listeners.remove(listener)) throw new IllegalArgumentException("Unknown TLS handshake listener");
        }

        private void flushRecords() throws IOException {
            int sent;
            while ((sent = step(DRAIN, encrypted, 0, encrypted.length)) > 0) wireOut.write(encrypted, 0, sent);
            wireOut.flush();
        }

        private int exchange(int operation, byte[] bytes, int offset, int count) throws IOException {
            while (true) {
                int status = step(operation, bytes, offset, count);
                flushRecords();
                if (status == WANT_READ) {
                    int received = wireIn.read(encrypted, 0, encrypted.length);
                    if (received < 0) throw new EOFException("TLS transport closed without close_notify");
                    step(SUPPLY, encrypted, 0, received);
                } else if (status != WANT_WRITE) {
                    return status;
                }
            }
        }

        @Override public synchronized void startHandshake() throws IOException {
            if (isClosed()) throw new SocketException("Socket closed");
            if (session != null) return;
            if (!allowNewSession) throw new SSLHandshakeException("TLS session creation is disabled");
            if (endpointIdentification != null && !endpointIdentification.isEmpty()
                    && !endpointIdentification.equalsIgnoreCase("HTTPS")) {
                throw new SSLHandshakeException("Unsupported TLS endpoint identification algorithm");
            }
            wireIn = transport.getInputStream();
            wireOut = transport.getOutputStream();
            encrypted = new byte[TLS_RECORD];
            String[] names = protocols;
            var requested = Arrays.asList(names);
            int versions = (requested.contains(TLS12) ? 1 : 0) | (requested.contains(TLS13) ? 2 : 0);
            try {
                begin(serverName(), versions, ciphers, alpn);
                exchange(HANDSHAKE, null, 0, 0);
                // Guest trust managers decide acceptance before any application bytes are exchanged.
                byte[][] der = certificates();
                X509Certificate[] chain = new X509Certificate[der.length];
                for (int i = 0; i < der.length; i++) chain[i] = EmbeddedTlsProvider.decode(der[i]);
                trust.checkServerTrusted(chain, chain[0].getPublicKey().getAlgorithm());
                if ("HTTPS".equalsIgnoreCase(endpointIdentification)) checkHost(der[0], host);
                String[] negotiated = details();
                if (!Arrays.asList(ciphers).contains(negotiated[1])) {
                    throw new SSLHandshakeException("Peer negotiated a disabled cipher suite");
                }
                session = new Session(host, getPort(), sessionId(), negotiated, chain);
            } catch (CertificateException failure) {
                failHandshake();
                var error = new SSLHandshakeException(failure.getMessage());
                error.initCause(failure);
                throw error;
            } catch (IOException | RuntimeException failure) {
                failHandshake();
                throw failure;
            }
            var event = new HandshakeCompletedEvent(this, session);
            for (var listener : new ArrayList<>(listeners)) listener.handshakeCompleted(event);
        }

        private void failHandshake() {
            dispose();
            closed = true;
            if (autoClose) {
                try { transport.close(); } catch (IOException ignored) { }
            }
        }

        @Override public SSLSession getSession() {
            var existing = session;
            if (existing != null) return existing;
            try {
                startHandshake();
                return session;
            } catch (IOException failure) {
                return new Session(host, getPort(), new byte[0], new String[] {"NONE", "SSL_NULL_WITH_NULL_NULL", ""}, null);
            }
        }

        @Override public String getApplicationProtocol() { return session == null ? null : session.alpn; }

        @Override public InputStream getInputStream() throws IOException {
            if (!isConnected() || isClosed()) throw new SocketException("TLS socket is unavailable");
            return new InputStream() {
                @Override public int read() throws IOException {
                    byte[] one = new byte[1];
                    return read(one, 0, 1) < 0 ? -1 : one[0] & 0xff;
                }

                @Override public int read(byte[] bytes, int offset, int count) throws IOException {
                    Objects.checkFromIndexSize(offset, count, bytes.length);
                    if (count == 0) return 0;
                    synchronized (ClientSocket.this) {
                        startHandshake();
                        return exchange(READ, bytes, offset, count);
                    }
                }

                @Override public void close() throws IOException { ClientSocket.this.close(); }
            };
        }

        @Override public OutputStream getOutputStream() throws IOException {
            if (!isConnected() || isClosed()) throw new SocketException("TLS socket is unavailable");
            return new OutputStream() {
                @Override public void write(int value) throws IOException { write(new byte[] {(byte) value}); }

                @Override public void write(byte[] bytes, int offset, int count) throws IOException {
                    Objects.checkFromIndexSize(offset, count, bytes.length);
                    synchronized (ClientSocket.this) {
                        if (count == 0) return;
                        startHandshake();
                        while (count > 0) {
                            int written = exchange(WRITE, bytes, offset, count);
                            offset += written;
                            count -= written;
                        }
                    }
                }

                @Override public void close() throws IOException { ClientSocket.this.close(); }
            };
        }

        @Override public synchronized void close() throws IOException {
            if (closed) return;
            closed = true;
            try {
                if (session != null) {
                    step(CLOSE, null, 0, 0);
                    flushRecords();
                }
            } finally {
                dispose();
                if (autoClose) transport.close();
            }
        }
    }

    private static final class Session implements SSLSession {
        private final String host;
        private final int port;
        private final byte[] id;
        private final long created = System.currentTimeMillis();
        private final String protocol;
        private final String cipher;
        private final String alpn;
        private final X509Certificate[] peer;
        private final Map<String, Object> values = new LinkedHashMap<>();
        private boolean invalidated;

        Session(String host, int port, byte[] id, String[] details, X509Certificate[] peer) {
            this.host = host;
            this.port = port;
            this.id = id;
            protocol = details[0];
            cipher = details[1];
            alpn = details[2];
            this.peer = peer;
        }

        @Override public byte[] getId() { return id.clone(); }
        @Override public SSLSessionContext getSessionContext() { return null; }
        @Override public long getCreationTime() { return created; }
        @Override public long getLastAccessedTime() { return created; }
        @Override public void invalidate() { invalidated = true; }
        @Override public boolean isValid() { return !invalidated && peer != null; }

        @Override public void putValue(String name, Object value) {
            if (name == null || value == null) throw new IllegalArgumentException("Missing SSL session binding");
            var old = values.put(name, value);
            if (old instanceof SSLSessionBindingListener listener) listener.valueUnbound(new SSLSessionBindingEvent(this, name));
            if (value instanceof SSLSessionBindingListener listener) listener.valueBound(new SSLSessionBindingEvent(this, name));
        }

        @Override public Object getValue(String name) {
            if (name == null) throw new IllegalArgumentException("Missing SSL session binding name");
            return values.get(name);
        }

        @Override public void removeValue(String name) {
            if (name == null) throw new IllegalArgumentException("Missing SSL session binding name");
            if (values.remove(name) instanceof SSLSessionBindingListener listener)
                listener.valueUnbound(new SSLSessionBindingEvent(this, name));
        }

        @Override public String[] getValueNames() { return values.keySet().toArray(new String[0]); }

        @Override public Certificate[] getPeerCertificates() throws SSLPeerUnverifiedException {
            if (peer == null) throw new SSLPeerUnverifiedException("TLS peer is unauthenticated");
            return peer.clone();
        }

        @Override public Certificate[] getLocalCertificates() { return null; }

        @Override public javax.security.cert.X509Certificate[] getPeerCertificateChain() throws SSLPeerUnverifiedException {
            throw new SSLPeerUnverifiedException("Use getPeerCertificates for the validated X.509 chain");
        }

        @Override public Principal getPeerPrincipal() throws SSLPeerUnverifiedException {
            if (peer == null) throw new SSLPeerUnverifiedException("TLS peer is unauthenticated");
            return peer[0].getSubjectX500Principal();
        }

        @Override public Principal getLocalPrincipal() { return null; }
        @Override public String getCipherSuite() { return cipher; }
        @Override public String getProtocol() { return protocol; }
        @Override public String getPeerHost() { return host; }
        @Override public int getPeerPort() { return port; }
        @Override public int getPacketBufferSize() { return 16 * 1024 + 2048; }
        @Override public int getApplicationBufferSize() { return 16 * 1024; }
    }
}
