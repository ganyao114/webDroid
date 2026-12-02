package java.security;

import java.io.IOException;
import java.math.BigInteger;
import java.security.interfaces.RSAPrivateCrtKey;
import java.security.interfaces.RSAPrivateKey;
import java.security.interfaces.RSAPublicKey;
import java.security.spec.InvalidKeySpecException;
import java.security.spec.KeySpec;
import java.security.spec.PKCS8EncodedKeySpec;
import java.security.spec.RSAPrivateCrtKeySpec;
import java.security.spec.RSAPrivateKeySpec;
import java.security.spec.RSAPublicKeySpec;
import java.security.spec.X509EncodedKeySpec;
import sun.security.util.DerInputStream;
import sun.security.util.DerOutputStream;
import sun.security.util.DerValue;

/** Imports and exports RSA key material for the embedded provider. */
final class EmbeddedRsaKeyFactory extends KeyFactorySpi {
    private static final byte[] RSA_ENCRYPTION = {
            0x2a, (byte) 0x86, 0x48, (byte) 0x86, (byte) 0xf7, 0x0d, 0x01, 0x01, 0x01
    };

    @Override protected PublicKey engineGeneratePublic(KeySpec spec) throws InvalidKeySpecException {
        try {
            if (spec instanceof RSAPublicKeySpec rsa) {
                return new RsaPublic(rsa.getModulus(), rsa.getPublicExponent());
            }
            if (spec instanceof X509EncodedKeySpec encoded) {
                DerInputStream outer = sequence(encoded.getEncoded());
                readAlgorithm(outer.getDerValue());
                byte[] pkcs1 = outer.getBitString();
                requireEnd(outer);
                DerInputStream key = sequence(pkcs1);
                RsaPublic result = new RsaPublic(key.getBigInteger(), key.getBigInteger());
                requireEnd(key);
                return result;
            }
        } catch (IOException | InvalidKeyException e) {
            throw new InvalidKeySpecException("Invalid RSA public key", e);
        }
        throw new InvalidKeySpecException("Expected RSAPublicKeySpec or X509EncodedKeySpec");
    }

    @Override protected PrivateKey engineGeneratePrivate(KeySpec spec) throws InvalidKeySpecException {
        try {
            if (spec instanceof RSAPrivateCrtKeySpec crt) {
                return new RsaPrivateCrt(crt);
            }
            if (spec instanceof RSAPrivateKeySpec rsa) {
                return new RsaPrivate(rsa.getModulus(), rsa.getPrivateExponent());
            }
            if (spec instanceof PKCS8EncodedKeySpec encoded) {
                DerInputStream outer = sequence(encoded.getEncoded());
                if (outer.getInteger() != 0) throw new IOException("Unsupported PrivateKeyInfo version");
                readAlgorithm(outer.getDerValue());
                byte[] pkcs1 = outer.getOctetString();
                if (outer.available() != 0) {
                    // PrivateKeyInfo can carry optional attributes after the key.
                    if (!outer.getDerValue().isContextSpecific((byte) 0)) {
                        throw new IOException("Unexpected PrivateKeyInfo field");
                    }
                }
                requireEnd(outer);
                DerInputStream key = sequence(pkcs1);
                if (key.getInteger() != 0) throw new IOException("Unsupported RSA private key version");
                BigInteger n = key.getBigInteger();
                BigInteger e = key.getBigInteger();
                BigInteger d = key.getBigInteger();
                BigInteger p = key.getBigInteger();
                BigInteger q = key.getBigInteger();
                BigInteger dp = key.getBigInteger();
                BigInteger dq = key.getBigInteger();
                BigInteger inverse = key.getBigInteger();
                requireEnd(key);
                if (e.signum() == 0 && p.signum() == 0 && q.signum() == 0
                        && dp.signum() == 0 && dq.signum() == 0 && inverse.signum() == 0) {
                    return new RsaPrivate(n, d);
                }
                return new RsaPrivateCrt(new RSAPrivateCrtKeySpec(n, e, d, p, q, dp, dq, inverse));
            }
        } catch (IOException | InvalidKeyException e) {
            throw new InvalidKeySpecException("Invalid RSA private key", e);
        }
        throw new InvalidKeySpecException("Expected RSAPrivateKeySpec or PKCS8EncodedKeySpec");
    }

    @Override protected <T extends KeySpec> T engineGetKeySpec(Key key, Class<T> type)
            throws InvalidKeySpecException {
        try {
            key = engineTranslateKey(key);
        } catch (InvalidKeyException e) {
            throw new InvalidKeySpecException(e);
        }
        if (key instanceof RSAPublicKey rsa) {
            if (type.isAssignableFrom(RSAPublicKeySpec.class)) {
                return type.cast(new RSAPublicKeySpec(rsa.getModulus(), rsa.getPublicExponent()));
            }
            if (type.isAssignableFrom(X509EncodedKeySpec.class)) {
                return type.cast(new X509EncodedKeySpec(rsa.getEncoded()));
            }
        }
        if (key instanceof RSAPrivateKey rsa) {
            if (rsa instanceof RSAPrivateCrtKey crt && type.isAssignableFrom(RSAPrivateCrtKeySpec.class)) {
                return type.cast(new RSAPrivateCrtKeySpec(rsa.getModulus(), crt.getPublicExponent(),
                        rsa.getPrivateExponent(), crt.getPrimeP(), crt.getPrimeQ(), crt.getPrimeExponentP(),
                        crt.getPrimeExponentQ(), crt.getCrtCoefficient()));
            }
            if (type.isAssignableFrom(RSAPrivateKeySpec.class)) {
                return type.cast(new RSAPrivateKeySpec(rsa.getModulus(), rsa.getPrivateExponent()));
            }
            if (type.isAssignableFrom(PKCS8EncodedKeySpec.class)) {
                return type.cast(new PKCS8EncodedKeySpec(rsa.getEncoded()));
            }
        }
        throw new InvalidKeySpecException("Unsupported RSA key specification: " + type.getName());
    }

    @Override protected Key engineTranslateKey(Key key) throws InvalidKeyException {
        if (key instanceof RsaPublic || key instanceof RsaPrivate) return key;
        if (key == null || !"RSA".equalsIgnoreCase(key.getAlgorithm())) {
            throw new InvalidKeyException("Expected an RSA key");
        }
        try {
            if (key instanceof RSAPublicKey rsa) {
                return new RsaPublic(rsa.getModulus(), rsa.getPublicExponent());
            }
            if (key instanceof RSAPrivateCrtKey crt) {
                return new RsaPrivateCrt(new RSAPrivateCrtKeySpec(crt.getModulus(), crt.getPublicExponent(),
                        crt.getPrivateExponent(), crt.getPrimeP(), crt.getPrimeQ(), crt.getPrimeExponentP(),
                        crt.getPrimeExponentQ(), crt.getCrtCoefficient()));
            }
            if (key instanceof RSAPrivateKey rsa) {
                return new RsaPrivate(rsa.getModulus(), rsa.getPrivateExponent());
            }
            byte[] encoded = key.getEncoded();
            if (encoded != null && key instanceof PublicKey && "X.509".equalsIgnoreCase(key.getFormat())) {
                return engineGeneratePublic(new X509EncodedKeySpec(encoded));
            }
            if (encoded != null && key instanceof PrivateKey && "PKCS#8".equalsIgnoreCase(key.getFormat())) {
                return engineGeneratePrivate(new PKCS8EncodedKeySpec(encoded));
            }
        } catch (InvalidKeySpecException e) {
            throw new InvalidKeyException(e);
        }
        throw new InvalidKeyException("Unsupported RSA key format");
    }

    private static DerInputStream sequence(byte[] encoded) throws IOException {
        return sequence(new DerValue(encoded));
    }

    private static DerInputStream sequence(DerValue value) throws IOException {
        if (value.tag != DerValue.tag_Sequence) throw new IOException("Expected a DER sequence");
        return value.data;
    }

    private static void requireEnd(DerInputStream input) throws IOException {
        if (input.available() != 0) throw new IOException("Unexpected trailing key data");
    }

    private static void readAlgorithm(DerValue value) throws IOException {
        DerInputStream algorithm = sequence(value);
        DerValue oid = algorithm.getDerValue();
        if (!oid.getOID().toString().equals("1.2.840.113549.1.1.1")) {
            throw new IOException("Expected the rsaEncryption algorithm identifier");
        }
        if (algorithm.available() > 0) algorithm.getNull();
        requireEnd(algorithm);
    }

    private static void writeAlgorithm(DerOutputStream output) throws IOException {
        DerOutputStream algorithm = new DerOutputStream();
        algorithm.write(DerValue.tag_ObjectId, RSA_ENCRYPTION);
        algorithm.putNull();
        output.write(DerValue.tag_Sequence, algorithm);
    }

    private static byte[] wrap(DerOutputStream data) throws IOException {
        DerOutputStream output = new DerOutputStream();
        output.write(DerValue.tag_Sequence, data);
        return output.toByteArray();
    }

    private static void validate(BigInteger modulus, BigInteger exponent) throws InvalidKeyException {
        if (modulus == null || exponent == null || modulus.signum() <= 0 || !modulus.testBit(0)
                || modulus.bitLength() < 512 || modulus.bitLength() > 16384
                || exponent.compareTo(BigInteger.ONE) <= 0 || exponent.compareTo(modulus) >= 0) {
            throw new InvalidKeyException("Invalid RSA modulus or exponent");
        }
    }

    private static final class RsaPublic implements RSAPublicKey {
        private static final long serialVersionUID = 1L;
        private final BigInteger n;
        private final BigInteger e;

        RsaPublic(BigInteger n, BigInteger e) throws InvalidKeyException {
            validate(n, e);
            if (!e.testBit(0)) throw new InvalidKeyException("RSA public exponent must be odd");
            this.n = n;
            this.e = e;
        }

        @Override public String getAlgorithm() { return "RSA"; }
        @Override public String getFormat() { return "X.509"; }
        @Override public BigInteger getModulus() { return n; }
        @Override public BigInteger getPublicExponent() { return e; }

        @Override public byte[] getEncoded() {
            try {
                DerOutputStream key = new DerOutputStream();
                key.putInteger(n);
                key.putInteger(e);
                DerOutputStream info = new DerOutputStream();
                writeAlgorithm(info);
                info.putBitString(wrap(key));
                return wrap(info);
            } catch (IOException e) {
                throw new ProviderException("Could not encode RSA public key", e);
            }
        }
    }

    private static class RsaPrivate implements RSAPrivateKey {
        private static final long serialVersionUID = 1L;
        private final BigInteger n;
        private final BigInteger d;

        RsaPrivate(BigInteger n, BigInteger d) throws InvalidKeyException {
            validate(n, d);
            this.n = n;
            this.d = d;
        }

        @Override public String getAlgorithm() { return "RSA"; }
        @Override public String getFormat() { return "PKCS#8"; }
        @Override public BigInteger getModulus() { return n; }
        @Override public BigInteger getPrivateExponent() { return d; }

        @Override public byte[] getEncoded() {
            try {
                DerOutputStream key = new DerOutputStream();
                key.putInteger(0);
                key.putInteger(n);
                if (this instanceof RSAPrivateCrtKey crt) {
                    key.putInteger(crt.getPublicExponent());
                    key.putInteger(d);
                    key.putInteger(crt.getPrimeP());
                    key.putInteger(crt.getPrimeQ());
                    key.putInteger(crt.getPrimeExponentP());
                    key.putInteger(crt.getPrimeExponentQ());
                    key.putInteger(crt.getCrtCoefficient());
                } else {
                    key.putInteger(0);
                    key.putInteger(d);
                    for (int i = 0; i < 5; i++) key.putInteger(0);
                }
                DerOutputStream info = new DerOutputStream();
                info.putInteger(0);
                writeAlgorithm(info);
                info.putOctetString(wrap(key));
                return wrap(info);
            } catch (IOException e) {
                throw new ProviderException("Could not encode RSA private key", e);
            }
        }
    }

    private static final class RsaPrivateCrt extends RsaPrivate implements RSAPrivateCrtKey {
        private static final long serialVersionUID = 1L;
        private final BigInteger e;
        private final BigInteger p;
        private final BigInteger q;
        private final BigInteger dp;
        private final BigInteger dq;
        private final BigInteger inverse;

        RsaPrivateCrt(RSAPrivateCrtKeySpec spec) throws InvalidKeyException {
            super(spec.getModulus(), spec.getPrivateExponent());
            e = spec.getPublicExponent();
            p = spec.getPrimeP();
            q = spec.getPrimeQ();
            dp = spec.getPrimeExponentP();
            dq = spec.getPrimeExponentQ();
            inverse = spec.getCrtCoefficient();
            validate(getModulus(), e);
            if (!e.testBit(0) || p == null || q == null || dp == null || dq == null || inverse == null
                    || p.compareTo(BigInteger.ONE) <= 0 || q.compareTo(BigInteger.ONE) <= 0
                    || !p.multiply(q).equals(getModulus())
                    || dp.signum() <= 0 || dq.signum() <= 0 || inverse.signum() <= 0) {
                throw new InvalidKeyException("Invalid RSA CRT parameters");
            }
        }

        @Override public BigInteger getPublicExponent() { return e; }
        @Override public BigInteger getPrimeP() { return p; }
        @Override public BigInteger getPrimeQ() { return q; }
        @Override public BigInteger getPrimeExponentP() { return dp; }
        @Override public BigInteger getPrimeExponentQ() { return dq; }
        @Override public BigInteger getCrtCoefficient() { return inverse; }
    }
}
