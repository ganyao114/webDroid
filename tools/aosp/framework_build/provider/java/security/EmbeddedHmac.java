package java.security;

import java.security.spec.AlgorithmParameterSpec;
import java.util.Arrays;
import javax.crypto.MacSpi;
import javax.crypto.SecretKey;

/** HMAC over the digest engines already available in the embedded VM. */
final class EmbeddedHmac extends MacSpi implements Cloneable {
    private static final int BLOCK_LENGTH = 64;

    private MessageDigest digest;
    private byte[] inner;
    private byte[] outer;

    EmbeddedHmac(String algorithm) throws NoSuchAlgorithmException {
        digest = MessageDigest.getInstance(algorithm);
    }

    @Override protected int engineGetMacLength() {
        return digest.getDigestLength();
    }

    @Override protected void engineInit(Key key, AlgorithmParameterSpec parameters)
            throws InvalidKeyException, InvalidAlgorithmParameterException {
        if (parameters != null) {
            throw new InvalidAlgorithmParameterException("HMAC takes no algorithm parameters");
        }
        if (!(key instanceof SecretKey) || !"RAW".equalsIgnoreCase(key.getFormat())) {
            throw new InvalidKeyException("HMAC requires a raw secret key");
        }
        byte[] encoded = key.getEncoded();
        if (encoded == null || encoded.length == 0) {
            throw new InvalidKeyException("HMAC requires a nonempty key");
        }
        digest.reset();
        byte[] hashedKey = encoded.length > BLOCK_LENGTH ? digest.digest(encoded) : null;
        byte[] material = hashedKey == null ? encoded : hashedKey;
        if (inner == null) {
            inner = new byte[BLOCK_LENGTH];
            outer = new byte[BLOCK_LENGTH];
        }
        for (int i = 0; i < BLOCK_LENGTH; i++) {
            int value = i < material.length ? material[i] : 0;
            inner[i] = (byte) (value ^ 0x36);
            outer[i] = (byte) (value ^ 0x5c);
        }
        if (hashedKey != null) Arrays.fill(hashedKey, (byte) 0);
        engineReset();
    }

    @Override protected void engineUpdate(byte value) {
        digest.update(value);
    }

    @Override protected void engineUpdate(byte[] input, int offset, int length) {
        digest.update(input, offset, length);
    }

    @Override protected byte[] engineDoFinal() {
        byte[] message = digest.digest();
        digest.update(outer);
        byte[] result = digest.digest(message);
        Arrays.fill(message, (byte) 0);
        engineReset();
        return result;
    }

    @Override protected void engineReset() {
        digest.reset();
        if (inner != null) digest.update(inner);
    }

    @Override public Object clone() throws CloneNotSupportedException {
        EmbeddedHmac copy = (EmbeddedHmac) super.clone();
        copy.digest = (MessageDigest) digest.clone();
        copy.inner = inner == null ? null : inner.clone();
        copy.outer = outer == null ? null : outer.clone();
        return copy;
    }
}
