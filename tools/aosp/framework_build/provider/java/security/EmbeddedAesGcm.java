package java.security;

import java.io.ByteArrayOutputStream;
import java.security.spec.AlgorithmParameterSpec;
import java.security.spec.InvalidParameterSpecException;
import java.util.Arrays;
import javax.crypto.AEADBadTagException;
import javax.crypto.Cipher;
import javax.crypto.CipherSpi;
import javax.crypto.NoSuchPaddingException;
import javax.crypto.ShortBufferException;
import javax.crypto.spec.GCMParameterSpec;

/** JCA adapter for BoringSSL's authenticated AES-GCM cipher. */
final class EmbeddedAesGcm extends CipherSpi {
    private final ByteArrayOutputStream input = new ByteArrayOutputStream();
    private final ByteArrayOutputStream aad = new ByteArrayOutputStream();
    private byte[] key, iv, lastEncryptionKey, lastEncryptionIv;
    private int tagBytes;
    private boolean encrypt, initialized, dataStarted;

    @Override protected void engineSetMode(String mode) throws NoSuchAlgorithmException {
        if (!"GCM".equalsIgnoreCase(mode)) throw new NoSuchAlgorithmException(mode);
    }

    @Override protected void engineSetPadding(String padding) throws NoSuchPaddingException {
        if (!"NoPadding".equalsIgnoreCase(padding)) throw new NoSuchPaddingException(padding);
    }

    @Override protected int engineGetBlockSize() { return 16; }

    @Override protected int engineGetOutputSize(int additional) {
        long size = (long) input.size() + additional + (encrypt ? tagBytes : -tagBytes);
        return (int) Math.max(0, Math.min(Integer.MAX_VALUE, size));
    }

    @Override protected byte[] engineGetIV() { return iv == null ? null : iv.clone(); }

    @Override protected AlgorithmParameters engineGetParameters() {
        if (iv == null) return null;
        try {
            AlgorithmParameters parameters = AlgorithmParameters.getInstance("GCM");
            parameters.init(new GCMParameterSpec(tagBytes * 8, iv));
            return parameters;
        } catch (NoSuchAlgorithmException e) {
            return null;
        } catch (InvalidParameterSpecException e) {
            throw new ProviderException(e);
        }
    }

    private static byte[] encodeKey(Key key) throws InvalidKeyException {
        byte[] bytes = key == null ? null : key.getEncoded();
        if (bytes == null || !"AES".equalsIgnoreCase(key.getAlgorithm())
                || (bytes.length != 16 && bytes.length != 24 && bytes.length != 32)) {
            throw new InvalidKeyException("Expected a 128-, 192-, or 256-bit AES key");
        }
        return bytes;
    }

    @Override protected int engineGetKeySize(Key key) throws InvalidKeyException {
        return encodeKey(key).length * 8;
    }

    @Override protected void engineInit(int mode, Key key, SecureRandom random) throws InvalidKeyException {
        try {
            engineInit(mode, key, (AlgorithmParameterSpec) null, random);
        } catch (InvalidAlgorithmParameterException e) {
            throw new InvalidKeyException(e);
        }
    }

    @Override protected void engineInit(int mode, Key key, AlgorithmParameters parameters, SecureRandom random)
            throws InvalidKeyException, InvalidAlgorithmParameterException {
        try {
            engineInit(mode, key, parameters == null ? null : parameters.getParameterSpec(GCMParameterSpec.class),
                    random);
        } catch (InvalidParameterSpecException e) {
            throw new InvalidAlgorithmParameterException(e);
        }
    }

    @Override protected void engineInit(int mode, Key key, AlgorithmParameterSpec parameters, SecureRandom random)
            throws InvalidKeyException, InvalidAlgorithmParameterException {
        if (mode != Cipher.ENCRYPT_MODE && mode != Cipher.DECRYPT_MODE) {
            throw new InvalidKeyException("AES-GCM requires encrypt or decrypt mode");
        }
        byte[] encoded = encodeKey(key);
        boolean encrypting = mode == Cipher.ENCRYPT_MODE;
        byte[] nonce;
        int tagBits;
        if (parameters == null && encrypting) {
            nonce = new byte[12];
            (random == null ? new SecureRandom() : random).nextBytes(nonce);
            tagBits = 128;
        } else if (parameters instanceof GCMParameterSpec spec) {
            nonce = spec.getIV();
            tagBits = spec.getTLen();
        } else {
            throw new InvalidAlgorithmParameterException("Expected GCM parameters");
        }
        if (nonce.length == 0 || tagBits < 96 || tagBits > 128 || (tagBits & 7) != 0) {
            throw new InvalidAlgorithmParameterException("Invalid AES-GCM IV or tag length");
        }
        if (encrypting && Arrays.equals(encoded, lastEncryptionKey) && Arrays.equals(nonce, lastEncryptionIv)) {
            throw new InvalidAlgorithmParameterException("AES-GCM encryption requires a fresh IV");
        }
        this.key = encoded.clone();
        iv = nonce;
        tagBytes = tagBits / 8;
        encrypt = encrypting;
        resetInput();
        initialized = true;
    }

    private void checkInitialized() {
        if (!initialized) throw new IllegalStateException("AES-GCM requires initialization");
    }

    private void resetInput() {
        input.reset();
        aad.reset();
        dataStarted = false;
    }

    @Override protected void engineUpdateAAD(byte[] bytes, int offset, int length) {
        checkInitialized();
        if (dataStarted) throw new IllegalStateException("AAD must precede input data");
        aad.write(bytes, offset, length);
    }

    @Override protected void engineUpdateAAD(java.nio.ByteBuffer buffer) {
        byte[] bytes = new byte[buffer.remaining()];
        buffer.get(bytes);
        engineUpdateAAD(bytes, 0, bytes.length);
    }

    @Override protected byte[] engineUpdate(byte[] bytes, int offset, int length) {
        checkInitialized();
        input.write(bytes, offset, length);
        dataStarted |= length != 0;
        return null;
    }

    @Override protected int engineUpdate(byte[] bytes, int offset, int length, byte[] output, int outputOffset)
            throws ShortBufferException {
        engineUpdate(bytes, offset, length);
        return 0;
    }

    @Override protected byte[] engineDoFinal(byte[] bytes, int offset, int length) throws AEADBadTagException {
        checkInitialized();
        if (length != 0) input.write(bytes, offset, length);
        try {
            if (encrypt) {
                lastEncryptionKey = key;
                lastEncryptionIv = iv;
                initialized = false;
            }
            return crypt(key, iv, aad.toByteArray(), input.toByteArray(), tagBytes, encrypt);
        } finally {
            resetInput();
        }
    }

    @Override protected int engineDoFinal(byte[] bytes, int offset, int length, byte[] output, int outputOffset)
            throws ShortBufferException, AEADBadTagException {
        if (outputOffset < 0 || outputOffset > output.length || output.length - outputOffset < engineGetOutputSize(length)) {
            throw new ShortBufferException("Insufficient AES-GCM output capacity");
        }
        byte[] result = engineDoFinal(bytes, offset, length);
        System.arraycopy(result, 0, output, outputOffset, result.length);
        return result.length;
    }

    private static native byte[] crypt(byte[] key, byte[] iv, byte[] aad, byte[] input, int tagBytes,
            boolean encrypt) throws AEADBadTagException;
}
