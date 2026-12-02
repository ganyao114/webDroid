package java.security;

import java.io.ByteArrayOutputStream;
import java.io.File;
import java.io.FileInputStream;
import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import java.nio.charset.StandardCharsets;
import java.security.cert.CRL;
import java.security.cert.CRLException;
import java.security.cert.Certificate;
import java.security.cert.CertificateEncodingException;
import java.security.cert.CertificateException;
import java.security.cert.CertificateFactorySpi;
import java.security.cert.X509Certificate;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.Collection;
import java.util.Collections;
import java.util.Date;
import java.util.Enumeration;
import java.util.Iterator;
import java.util.LinkedHashMap;
import java.util.List;
import java.util.Map;
import javax.net.ssl.ManagerFactoryParameters;
import javax.net.ssl.TrustManager;
import javax.net.ssl.TrustManagerFactorySpi;
import javax.net.ssl.X509TrustManager;

/** Java TLS and trust services shared by the host and WebAssembly runtimes. */
public final class EmbeddedTlsProvider extends Provider {
    public static final String MEMORY_STORE = "WasmAndroidCertificates";
    private static final String SYSTEM_STORE = "AndroidCAStore";

    public EmbeddedTlsProvider() {
        super("WasmAndroidTLS", 1.0, "WasmAndroid TLS client, certificates and trust services");
        for (String protocol : new String[] {"TLS", "TLSv1.2", "TLSv1.3", "Default"}) {
            putService(new Service(this, "SSLContext", protocol, EmbeddedSslContext.class.getName(), null, null) {
                @Override public Object newInstance(Object parameter) throws NoSuchAlgorithmException {
                    requireNoParameter(parameter);
                    return new EmbeddedSslContext(protocol);
                }
            });
        }
        putService(new Service(this, "CertificateFactory", "X.509", Certificates.class.getName(),
                Collections.singletonList("X509"), null) {
            @Override public Object newInstance(Object parameter) throws NoSuchAlgorithmException {
                requireNoParameter(parameter);
                return new Certificates();
            }
        });
        putService(new Service(this, "TrustManagerFactory", "PKIX", Factory.class.getName(),
                Arrays.asList("X509", "X.509"), null) {
            @Override public Object newInstance(Object parameter) throws NoSuchAlgorithmException {
                requireNoParameter(parameter);
                return new Factory();
            }
        });
        putService(new Service(this, "KeyFactory", "RSA", EmbeddedRsaKeyFactory.class.getName(),
                Arrays.asList("1.2.840.113549.1.1.1", "OID.1.2.840.113549.1.1.1"), null) {
            @Override public Object newInstance(Object parameter) throws NoSuchAlgorithmException {
                requireNoParameter(parameter);
                return new EmbeddedRsaKeyFactory();
            }
        });
        putService(new Service(this, "Signature", "SHA256withRSA", EmbeddedRsaVerifier.class.getName(),
                Arrays.asList("1.2.840.113549.1.1.11", "OID.1.2.840.113549.1.1.11"), null) {
            @Override public Object newInstance(Object parameter) throws NoSuchAlgorithmException {
                requireNoParameter(parameter);
                return new EmbeddedRsaVerifier();
            }
        });
        putMac("HmacMD5", "MD5");
        putMac("HmacSHA1", "SHA-1");
        putMac("HmacSHA256", "SHA-256");
        putStore(SYSTEM_STORE, true);
        putStore(MEMORY_STORE, false);
        putService(new Service(this, "Cipher", "AES/GCM/NoPadding", EmbeddedAesGcm.class.getName(), null, null) {
            @Override public Object newInstance(Object parameter) throws NoSuchAlgorithmException {
                requireNoParameter(parameter);
                return new EmbeddedAesGcm();
            }
        });
    }

    private void putMac(String algorithm, String digest) {
        putService(new Service(this, "Mac", algorithm, EmbeddedHmac.class.getName(), null, null) {
            @Override public Object newInstance(Object parameter) throws NoSuchAlgorithmException {
                requireNoParameter(parameter);
                return new EmbeddedHmac(digest);
            }
        });
    }

    private void putStore(String type, boolean system) {
        putService(new Service(this, "KeyStore", type, CertificateStore.class.getName(), null, null) {
            @Override public Object newInstance(Object parameter) throws NoSuchAlgorithmException {
                requireNoParameter(parameter);
                return new CertificateStore(system);
            }
        });
    }

    private static void requireNoParameter(Object parameter) throws NoSuchAlgorithmException {
        if (parameter != null) throw new NoSuchAlgorithmException("Unexpected constructor parameter");
    }

    private static native byte[][] decodeCertificates(byte[] input, boolean permitBundle)
            throws CertificateException;

    private static native byte[][] verifyChain(byte[][] chain, byte[][] roots, boolean client, String host)
            throws CertificateException;

    public static X509Certificate decode(byte[] input) throws CertificateException {
        return new EmbeddedX509Certificate(decodeCertificates(input, false)[0]);
    }

    private static byte[][] encoded(X509Certificate[] certificates) throws CertificateEncodingException {
        byte[][] result = new byte[certificates.length][];
        for (int i = 0; i < certificates.length; ++i) result[i] = certificates[i].getEncoded();
        return result;
    }

    public static final class Manager implements X509TrustManager {
        private final byte[][] roots;
        private final X509Certificate[] acceptedIssuers;
        private final boolean system;

        private Manager(KeyStore store) throws KeyStoreException, CertificateEncodingException {
            if (store != null) store.size();
            system = store == null || (SYSTEM_STORE.equalsIgnoreCase(store.getType())
                    && store.getProvider() instanceof EmbeddedTlsProvider);
            if (system) {
                roots = null;
                acceptedIssuers = null;
                return;
            }
            acceptedIssuers = issuers(store);
            roots = encoded(acceptedIssuers);
        }

        private static X509Certificate[] issuers(KeyStore store) throws KeyStoreException {
            List<X509Certificate> result = new ArrayList<>();
            for (Enumeration<String> aliases = store.aliases(); aliases.hasMoreElements();) {
                Certificate cert = store.getCertificate(aliases.nextElement());
                if (cert instanceof X509Certificate) result.add((X509Certificate) cert);
            }
            return result.toArray(new X509Certificate[0]);
        }

        @Override public X509Certificate[] getAcceptedIssuers() {
            if (!system) return acceptedIssuers.clone();
            try {
                CertificateStore store = new CertificateStore(true);
                store.engineLoad(null, (char[]) null);
                return store.entries.values().toArray(new X509Certificate[0]);
            } catch (GeneralSecurityException | IOException e) {
                throw new ProviderException("Could not read Android system CA certificates", e);
            }
        }

        @Override public void checkClientTrusted(X509Certificate[] chain, String authType)
                throws CertificateException {
            validate(chain, authType, null, true);
        }

        @Override public void checkServerTrusted(X509Certificate[] chain, String authType)
                throws CertificateException {
            validate(chain, authType, null, false);
        }

        public List<X509Certificate> checkServerTrusted(X509Certificate[] chain, String authType,
                String host) throws CertificateException {
            byte[][] verified = validate(chain, authType, host, false);
            List<X509Certificate> certificates = new ArrayList<>(verified.length);
            for (byte[] certificate : verified) certificates.add(new EmbeddedX509Certificate(certificate));
            return certificates;
        }

        public List<X509Certificate> checkServerTrusted(X509Certificate[] chain, byte[] ocsp,
                byte[] sct, String authType, String host) throws CertificateException {
            // The networking stack applies its OCSP and CT policies to the verified chain.
            return checkServerTrusted(chain, authType, host);
        }

        private byte[][] validate(X509Certificate[] chain, String authType, String host, boolean client)
                throws CertificateException {
            if (chain == null || chain.length == 0 || authType == null || authType.isEmpty()) {
                throw new IllegalArgumentException("Empty certificate chain or authentication type");
            }
            for (X509Certificate certificate : chain) {
                if (certificate == null) throw new CertificateException("Null certificate in chain");
            }
            return verifyChain(encoded(chain), roots, client, host);
        }
    }

    private static final class Factory extends TrustManagerFactorySpi {
        private Manager manager;

        @Override protected void engineInit(KeyStore store) throws KeyStoreException {
            try {
                manager = new Manager(store);
            } catch (CertificateEncodingException e) {
                throw new KeyStoreException("Could not encode trust anchors", e);
            }
        }

        @Override protected void engineInit(ManagerFactoryParameters parameters)
                throws InvalidAlgorithmParameterException {
            throw new InvalidAlgorithmParameterException("Initialize the PKIX trust manager with a KeyStore");
        }

        @Override protected TrustManager[] engineGetTrustManagers() {
            if (manager == null) throw new IllegalStateException("TrustManagerFactory has not been initialized");
            return new TrustManager[] { manager };
        }
    }

    private static final class Certificates extends CertificateFactorySpi {
        private static final int MAX_OBJECT_BYTES = 16 * 1024 * 1024;

        @Override public Certificate engineGenerateCertificate(InputStream input) throws CertificateException {
            byte[] object = nextObject(input);
            if (object == null) throw new CertificateException("No certificate in stream");
            return decode(object);
        }

        @Override public Collection<? extends Certificate> engineGenerateCertificates(InputStream input)
                throws CertificateException {
            List<Certificate> certificates = new ArrayList<>();
            byte[] object;
            while ((object = nextObject(input)) != null) {
                for (byte[] der : decodeCertificates(object, true)) {
                    certificates.add(new EmbeddedX509Certificate(der));
                }
            }
            return certificates;
        }

        private static byte[] nextObject(InputStream input) throws CertificateException {
            if (input == null) throw new CertificateException("Missing certificate stream");
            try {
                int tag;
                do {
                    tag = input.read();
                } while (tag == ' ' || tag == '\t' || tag == '\n' || tag == '\r');
                if (tag == -1) return null;
                if (tag == '-') return readPem(input);
                if (tag != 0x30) throw new CertificateException("Expected a DER or PEM certificate");

                ByteArrayOutputStream object = new ByteArrayOutputStream();
                object.write(tag);
                int length = readByte(input);
                object.write(length);
                if ((length & 0x80) != 0) {
                    int size = length & 0x7f;
                    if (size == 0 || size > 4) throw new CertificateException("Invalid DER length");
                    length = 0;
                    for (int i = 0; i < size; ++i) {
                        int octet = readByte(input);
                        object.write(octet);
                        if (length > (MAX_OBJECT_BYTES - octet) / 256) {
                            throw new CertificateException("Certificate object is too large");
                        }
                        length = length * 256 + octet;
                    }
                }
                byte[] contents = input.readNBytes(length);
                if (contents.length != length) throw new CertificateException("Truncated DER certificate");
                object.write(contents);
                return object.toByteArray();
            } catch (IOException e) {
                throw new CertificateException("Could not read certificate stream", e);
            }
        }

        private static int readByte(InputStream input) throws IOException, CertificateException {
            int value = input.read();
            if (value < 0) throw new CertificateException("Truncated certificate");
            return value;
        }

        private static byte[] readPem(InputStream input) throws IOException, CertificateException {
            ByteArrayOutputStream block = new ByteArrayOutputStream();
            ByteArrayOutputStream line = new ByteArrayOutputStream();
            line.write('-');
            while (block.size() + line.size() < MAX_OBJECT_BYTES) {
                int value = input.read();
                if (value == '\n' || value == -1) {
                    byte[] bytes = line.toByteArray();
                    block.write(bytes);
                    block.write('\n');
                    String text = new String(bytes, StandardCharsets.US_ASCII).trim();
                    if (text.equals("-----END CERTIFICATE-----") || text.equals("-----END PKCS7-----")) {
                        return block.toByteArray();
                    }
                    if (value == -1) break;
                    line.reset();
                } else {
                    line.write(value);
                }
            }
            throw new CertificateException("Incomplete or oversized PEM certificate");
        }

        @Override public CRL engineGenerateCRL(InputStream input) throws CRLException {
            throw new CRLException("CRL parsing is unavailable");
        }

        @Override public Collection<? extends CRL> engineGenerateCRLs(InputStream input) throws CRLException {
            throw new CRLException("CRL parsing is unavailable");
        }
    }

    private static final class CertificateStore extends KeyStoreSpi {
        private static final File ROOTS = new File("/system/etc/security/cacerts");
        private final boolean system;
        private Map<String, Certificate> entries = new LinkedHashMap<>();

        private CertificateStore(boolean system) {
            this.system = system;
        }

        @Override public void engineLoad(InputStream input, char[] password) throws IOException, CertificateException {
            if (input != null) throw new IOException("This certificate store does not accept stream input");
            Map<String, Certificate> loaded = new LinkedHashMap<>();
            if (system) {
                String[] names = ROOTS.list();
                if (names == null || names.length == 0) throw new IOException("Android system CA store is unavailable");
                Certificates certificates = new Certificates();
                for (String name : names) {
                    try (InputStream file = new FileInputStream(new File(ROOTS, name))) {
                        loaded.put("system:" + name, certificates.engineGenerateCertificate(file));
                    }
                }
            }
            entries = loaded;
        }

        @Override public void engineStore(OutputStream output, char[] password) throws IOException {
            throw new IOException("This certificate store has no persistent output format");
        }

        @Override public Certificate engineGetCertificate(String alias) { return entries.get(alias); }
        @Override public boolean engineContainsAlias(String alias) { return entries.containsKey(alias); }
        @Override public int engineSize() { return entries.size(); }
        @Override public Enumeration<String> engineAliases() {
            Iterator<String> aliases = new ArrayList<>(entries.keySet()).iterator();
            return new Enumeration<String>() {
                @Override public boolean hasMoreElements() { return aliases.hasNext(); }
                @Override public String nextElement() { return aliases.next(); }
            };
        }
        @Override public boolean engineIsCertificateEntry(String alias) { return entries.containsKey(alias); }
        @Override public boolean engineIsKeyEntry(String alias) { return false; }
        @Override public Key engineGetKey(String alias, char[] password) { return null; }
        @Override public Certificate[] engineGetCertificateChain(String alias) { return null; }
        @Override public Date engineGetCreationDate(String alias) {
            return entries.containsKey(alias) ? new Date(0) : null;
        }

        @Override public String engineGetCertificateAlias(Certificate certificate) {
            for (Map.Entry<String, Certificate> entry : entries.entrySet()) {
                if (entry.getValue().equals(certificate)) return entry.getKey();
            }
            return null;
        }

        @Override public void engineSetCertificateEntry(String alias, Certificate certificate)
                throws KeyStoreException {
            if (system) throw new KeyStoreException("AndroidCAStore is read-only");
            if (!(certificate instanceof X509Certificate)) throw new KeyStoreException("Expected an X.509 certificate");
            entries.put(alias, certificate);
        }

        @Override public void engineDeleteEntry(String alias) throws KeyStoreException {
            if (system) throw new KeyStoreException("AndroidCAStore is read-only");
            entries.remove(alias);
        }

        @Override public void engineSetKeyEntry(String alias, Key key, char[] password, Certificate[] chain)
                throws KeyStoreException {
            throw new KeyStoreException("This store accepts certificates");
        }

        @Override public void engineSetKeyEntry(String alias, byte[] key, Certificate[] chain)
                throws KeyStoreException {
            throw new KeyStoreException("This store accepts certificates");
        }
    }
}
