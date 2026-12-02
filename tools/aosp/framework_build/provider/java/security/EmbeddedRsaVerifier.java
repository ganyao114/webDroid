package java.security;

import java.math.BigInteger;
import java.security.interfaces.RSAPublicKey;
import java.util.Arrays;

/** RSA PKCS#1 v1.5 signature verification with SHA-256. */
final class EmbeddedRsaVerifier extends SignatureSpi {
    private static final byte[] DIGEST_INFO = {
            0x30, 0x31, 0x30, 0x0d, 0x06, 0x09, 0x60, (byte) 0x86, 0x48,
            0x01, 0x65, 0x03, 0x04, 0x02, 0x01, 0x05, 0x00, 0x04, 0x20
    };

    private final MessageDigest digest = MessageDigest.getInstance("SHA-256");
    private RSAPublicKey key;

    EmbeddedRsaVerifier() throws NoSuchAlgorithmException {}

    @Override protected void engineInitVerify(PublicKey publicKey) throws InvalidKeyException {
        key = null;
        Key translated = new EmbeddedRsaKeyFactory().engineTranslateKey(publicKey);
        if (!(translated instanceof RSAPublicKey rsa)) throw new InvalidKeyException("Expected an RSA public key");
        digest.reset();
        key = rsa;
    }

    @Override protected void engineInitSign(PrivateKey privateKey) throws InvalidKeyException {
        key = null;
        throw new InvalidKeyException("The embedded RSA signature engine supports verification");
    }

    @Override protected void engineUpdate(byte value) {
        digest.update(value);
    }

    @Override protected void engineUpdate(byte[] input, int offset, int length) {
        digest.update(input, offset, length);
    }

    @Override protected byte[] engineSign() throws SignatureException {
        throw new SignatureException("RSA signing is unavailable");
    }

    @Override protected boolean engineVerify(byte[] signature) {
        byte[] hash = digest.digest();
        BigInteger modulus = key.getModulus();
        int length = (modulus.bitLength() + 7) / 8;
        if (signature.length != length || length < DIGEST_INFO.length + hash.length + 11) return false;

        BigInteger encoded = new BigInteger(1, signature);
        if (encoded.compareTo(modulus) >= 0) return false;
        byte[] recovered = encoded.modPow(key.getPublicExponent(), modulus).toByteArray();
        // The expected encoding starts with 00 01, so toByteArray omits exactly one byte.
        if (recovered.length != length - 1) return false;

        byte[] expected = new byte[length - 1];
        expected[0] = 1;
        int prefix = expected.length - DIGEST_INFO.length - hash.length;
        Arrays.fill(expected, 1, prefix - 1, (byte) 0xff);
        System.arraycopy(DIGEST_INFO, 0, expected, prefix, DIGEST_INFO.length);
        System.arraycopy(hash, 0, expected, prefix + DIGEST_INFO.length, hash.length);
        return MessageDigest.isEqual(expected, recovered);
    }

    @Override @Deprecated protected void engineSetParameter(String name, Object value) {
        throw new InvalidParameterException("SHA256withRSA takes no algorithm parameters");
    }

    @Override @Deprecated protected Object engineGetParameter(String name) {
        throw new InvalidParameterException("SHA256withRSA takes no algorithm parameters");
    }
}
