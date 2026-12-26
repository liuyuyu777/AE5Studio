package local.zynpg.android;

import android.content.Context;
import android.content.SharedPreferences;
import android.util.Base64;

import java.math.BigInteger;
import java.nio.charset.StandardCharsets;
import java.security.KeyFactory;
import java.security.KeyPair;
import java.security.KeyPairGenerator;
import java.security.PrivateKey;
import java.security.PublicKey;
import java.security.interfaces.RSAPrivateKey;
import java.security.interfaces.RSAPublicKey;
import java.security.spec.PKCS8EncodedKeySpec;
import java.security.spec.X509EncodedKeySpec;
import java.util.UUID;

/**
 * 本机 RSA2048 投屏身份（持久化在私有 SharedPreferences，只属于这台手机）。
 * 签名与 ZEENO 一致：原始 HUID + PKCS#1 v1.5 type 1 填充，不是摘要签名。
 */
final class ZeehoIdentity {
    private static final String PREF = "zeeho_identity_v1";
    private static final String K_PRIV = "priv_pkcs8";
    private static final String K_PUB = "pub_x509";
    private static final String K_ID = "phone_id";

    final String phoneId;
    private final PrivateKey privateKey;
    private final RSAPrivateKey rsaPriv;
    private final String publicKeyBase64;

    private ZeehoIdentity(String phoneId, PrivateKey privateKey, String publicKeyBase64) {
        this.phoneId = phoneId;
        this.privateKey = privateKey;
        this.rsaPriv = (RSAPrivateKey) privateKey;
        this.publicKeyBase64 = publicKeyBase64;
    }

    static ZeehoIdentity load(Context context) throws Exception {
        SharedPreferences sp = context.getSharedPreferences(PREF, Context.MODE_PRIVATE);
        String priv = sp.getString(K_PRIV, null);
        String pub = sp.getString(K_PUB, null);
        String id = sp.getString(K_ID, null);
        if (priv != null && pub != null && id != null) {
            try {
                KeyFactory kf = KeyFactory.getInstance("RSA");
                PrivateKey sk = kf.generatePrivate(new PKCS8EncodedKeySpec(Base64.decode(priv, Base64.NO_WRAP)));
                PublicKey pk = kf.generatePublic(new X509EncodedKeySpec(Base64.decode(pub, Base64.NO_WRAP)));
                if (pk instanceof RSAPublicKey && sk instanceof RSAPrivateKey) {
                    return new ZeehoIdentity(id, sk, pub);
                }
            } catch (Exception ignored) {
                // 旧数据损坏则重新生成
            }
        }
        KeyPairGenerator gen = KeyPairGenerator.getInstance("RSA");
        gen.initialize(2048);
        KeyPair pair = gen.generateKeyPair();
        String privB64 = Base64.encodeToString(pair.getPrivate().getEncoded(), Base64.NO_WRAP);
        String pubB64 = Base64.encodeToString(pair.getPublic().getEncoded(), Base64.NO_WRAP);
        String newId = UUID.randomUUID().toString();
        sp.edit().putString(K_PRIV, privB64).putString(K_PUB, pubB64).putString(K_ID, newId).apply();
        return new ZeehoIdentity(newId, pair.getPrivate(), pubB64);
    }

    String publicKeyBase64() {
        return publicKeyBase64;
    }

    /** 原始 HUID 的 RSA2048 PKCS#1 type 1 填充签名，返回 256 字节。 */
    byte[] signHuid(String huid) {
        byte[] message = huid.getBytes(StandardCharsets.UTF_8);
        int k = (rsaPriv.getModulus().bitLength() + 7) / 8;
        if (message.length == 0 || message.length > k - 11) {
            throw new IllegalArgumentException("HUID 长度异常");
        }
        byte[] em = new byte[k];
        em[0] = 0x00;
        em[1] = 0x01;
        int psEnd = k - message.length - 1;
        for (int i = 2; i < psEnd; i++) em[i] = (byte) 0xff;
        em[psEnd] = 0x00;
        System.arraycopy(message, 0, em, psEnd + 1, message.length);

        BigInteger m = new BigInteger(1, em);
        BigInteger s = m.modPow(rsaPriv.getPrivateExponent(), rsaPriv.getModulus());
        byte[] raw = s.toByteArray();
        byte[] out = new byte[k];
        if (raw.length >= k) {
            System.arraycopy(raw, raw.length - k, out, 0, k);
        } else {
            System.arraycopy(raw, 0, out, k - raw.length, raw.length);
        }
        return out;
    }
}