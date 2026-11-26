package java.security;

import java.math.BigInteger;
import java.security.cert.CertificateException;
import java.security.cert.CertificateExpiredException;
import java.security.cert.CertificateNotYetValidException;
import java.security.cert.CertificateParsingException;
import java.security.cert.X509Certificate;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.Collection;
import java.util.Date;
import java.util.LinkedHashSet;
import java.util.List;
import java.util.Set;
import javax.security.auth.x500.X500Principal;

/** A DER certificate decoded and inspected by the platform certificate library. */
final class EmbeddedX509Certificate extends X509Certificate {
    private final byte[] der;

    EmbeddedX509Certificate(byte[] der) {
        this.der = der;
    }

    private static native byte[] readBytes(byte[] der, int field);
    private static native long readNumber(byte[] der, int field);
    private static native String readString(byte[] der, int field);
    private static native String[] extensions(byte[] der, int field) throws CertificateParsingException;
    private static native byte[] extensionValue(byte[] der, String oid);
    private static native Object[][] alternativeNames(byte[] der, boolean issuer) throws CertificateParsingException;
    private static native void verifySignature(byte[] certificate, byte[] key)
            throws CertificateException, InvalidKeyException, SignatureException;

    private static final int SUBJECT = 0, ISSUER = 1, PUBLIC_KEY = 2, SERIAL = 3,
            TBS = 4, SIGNATURE = 5, SIGNATURE_PARAMETERS = 6;
    private static final int NOT_BEFORE = 0, NOT_AFTER = 1, VERSION = 2, BASIC_CONSTRAINTS = 3,
            KEY_USAGE = 4, UNSUPPORTED_CRITICAL = 5, ISSUER_UID = 6, SUBJECT_UID = 7;
    private static final int SIGNATURE_ALGORITHM = 0, SIGNATURE_OID = 1, PUBLIC_KEY_ALGORITHM = 2;
    private static final int EXTENDED_KEY_USAGE = 0, CRITICAL_EXTENSIONS = 1, NONCRITICAL_EXTENSIONS = 2;

    @Override public byte[] getEncoded() { return der.clone(); }
    @Override public int getVersion() { return (int) readNumber(der, VERSION); }
    @Override public BigInteger getSerialNumber() { return new BigInteger(readBytes(der, SERIAL)); }
    @Override public X500Principal getIssuerX500Principal() { return new X500Principal(readBytes(der, ISSUER)); }
    @Override public X500Principal getSubjectX500Principal() { return new X500Principal(readBytes(der, SUBJECT)); }
    @Override public Principal getIssuerDN() { return getIssuerX500Principal(); }
    @Override public Principal getSubjectDN() { return getSubjectX500Principal(); }
    @Override public Date getNotBefore() { return new Date(readNumber(der, NOT_BEFORE)); }
    @Override public Date getNotAfter() { return new Date(readNumber(der, NOT_AFTER)); }
    @Override public byte[] getTBSCertificate() { return readBytes(der, TBS); }
    @Override public byte[] getSignature() { return readBytes(der, SIGNATURE); }
    @Override public String getSigAlgName() { return readString(der, SIGNATURE_ALGORITHM); }
    @Override public String getSigAlgOID() { return readString(der, SIGNATURE_OID); }
    @Override public byte[] getSigAlgParams() { return readBytes(der, SIGNATURE_PARAMETERS); }
    @Override public int getBasicConstraints() { return (int) readNumber(der, BASIC_CONSTRAINTS); }

    @Override public void checkValidity() throws CertificateExpiredException, CertificateNotYetValidException {
        checkValidity(new Date());
    }

    @Override public void checkValidity(Date date) throws CertificateExpiredException, CertificateNotYetValidException {
        long instant = date.getTime();
        if (instant < readNumber(der, NOT_BEFORE)) throw new CertificateNotYetValidException();
        if (instant > readNumber(der, NOT_AFTER)) throw new CertificateExpiredException();
    }

    @Override public boolean[] getKeyUsage() {
        long mask = readNumber(der, KEY_USAGE);
        return mask < 0 ? null : bits(mask, 9);
    }

    private static boolean[] bits(long mask, int count) {
        boolean[] flags = new boolean[count];
        for (int i = 0; i < count; ++i) flags[i] = (mask & (1L << i)) != 0;
        return flags;
    }

    @Override public boolean[] getIssuerUniqueID() { return uniqueId(ISSUER_UID); }
    @Override public boolean[] getSubjectUniqueID() { return uniqueId(SUBJECT_UID); }

    private boolean[] uniqueId(int field) {
        byte[] id = readBytes(der, field == ISSUER_UID ? 7 : 8);
        if (id == null) return null;
        boolean[] result = new boolean[(int) readNumber(der, field)];
        for (int i = 0; i < result.length; ++i) result[i] = (id[i / 8] & (0x80 >>> (i % 8))) != 0;
        return result;
    }

    @Override public List<String> getExtendedKeyUsage() throws CertificateParsingException {
        String[] values = extensions(der, EXTENDED_KEY_USAGE);
        return values == null ? null : Arrays.asList(values);
    }

    @Override public boolean hasUnsupportedCriticalExtension() {
        return readNumber(der, UNSUPPORTED_CRITICAL) != 0;
    }

    @Override public Set<String> getCriticalExtensionOIDs() { return extensionSet(CRITICAL_EXTENSIONS); }
    @Override public Set<String> getNonCriticalExtensionOIDs() { return extensionSet(NONCRITICAL_EXTENSIONS); }

    private Set<String> extensionSet(int field) {
        try {
            String[] oids = extensions(der, field);
            return oids == null ? null : new LinkedHashSet<>(Arrays.asList(oids));
        } catch (CertificateParsingException e) {
            throw new ProviderException("Invalid certificate extensions", e);
        }
    }

    @Override public byte[] getExtensionValue(String oid) { return extensionValue(der, oid); }

    @Override public Collection<List<?>> getSubjectAlternativeNames() throws CertificateParsingException {
        return names(false);
    }

    @Override public Collection<List<?>> getIssuerAlternativeNames() throws CertificateParsingException {
        return names(true);
    }

    private Collection<List<?>> names(boolean issuer) throws CertificateParsingException {
        Object[][] entries = alternativeNames(der, issuer);
        if (entries == null) return null;
        List<List<?>> result = new ArrayList<>(entries.length);
        for (Object[] entry : entries) result.add(Arrays.asList(entry));
        return result;
    }

    @Override public PublicKey getPublicKey() {
        byte[] key = readBytes(der, PUBLIC_KEY);
        return new EncodedPublicKey(readString(der, PUBLIC_KEY_ALGORITHM), key);
    }

    @Override public void verify(PublicKey key) throws CertificateException, InvalidKeyException, SignatureException {
        if (key == null || !"X.509".equalsIgnoreCase(key.getFormat())) {
            throw new InvalidKeyException("Expected a DER SubjectPublicKeyInfo");
        }
        verifySignature(der, key.getEncoded());
    }

    @Override public void verify(PublicKey key, String provider) throws CertificateException, InvalidKeyException,
            NoSuchProviderException, NoSuchAlgorithmException, SignatureException {
        if (provider != null && !provider.isEmpty()) {
            Provider resolved = Security.getProvider(provider);
            if (resolved == null) throw new NoSuchProviderException(provider);
            verify(key, resolved);
        } else {
            verify(key);
        }
    }

    @Override public void verify(PublicKey key, Provider provider) throws CertificateException, InvalidKeyException,
            NoSuchAlgorithmException, SignatureException {
        if (provider != null && !(provider instanceof EmbeddedTlsProvider)) {
            throw new NoSuchAlgorithmException("Certificate signature verification is unavailable from " + provider);
        }
        verify(key);
    }

    @Override public String toString() {
        return "X.509 certificate subject=" + getSubjectDN() + ", issuer=" + getIssuerDN();
    }

    private static final class EncodedPublicKey implements PublicKey {
        private final String algorithm;
        private final byte[] encoded;

        private EncodedPublicKey(String algorithm, byte[] encoded) {
            this.algorithm = algorithm;
            this.encoded = encoded;
        }

        @Override public String getAlgorithm() { return algorithm; }
        @Override public String getFormat() { return "X.509"; }
        @Override public byte[] getEncoded() { return encoded.clone(); }
        @Override public int hashCode() { return Arrays.hashCode(encoded); }
        @Override public boolean equals(Object other) {
            return other instanceof PublicKey && Arrays.equals(encoded, ((PublicKey) other).getEncoded());
        }
    }
}
