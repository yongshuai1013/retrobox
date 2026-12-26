/*
 * RetroBox 軟體 keymaster HAL（keymaster 0.x 介面，Android 4.2–4.4 的
 * keystore 守護行程用），裝成客體的 system/lib/hw/keystore.retrobox.so。
 *
 * 為什麼需要它：原廠平台變體（如 Nexus 4 的 keystore.msm8960.so）是
 * TEE 模組，open 時開 /dev/qseecom 載 keymaster app，客體沒有 TEE，
 * 守護行程印「could not open keymaster device in keystore」後 exit 1，
 * init 每 5 秒重拉一次，android.security.keystore 永遠不註冊
 * （KeyStore.contains 還會 NPE）。keystore 守護行程沒有軟體回退：
 * 找不到模組一樣 exit，所以要給它一個真的能用的軟體模組，
 * 形狀照 AOSP 的 default keystore HAL 與 AE-Plus「keystore 只留
 * *.default.so、其餘變體停用」的編排（借形狀，不搬碼）。
 *
 * key blob 是 PKCS#8 DER 私鑰本身（standalone）：守護行程存進
 * /data/misc/keystore 前會用 master key 加密，blob 不落明文。
 * 密碼運算用客體韌體自己的 libcrypto.so（OpenSSL 1.0.1 世代）：
 * 這裡只宣告用到的符號，連結時對 stub 連、執行時由客體的
 * libcrypto 解析。sign/verify 的語意照 0.x 介面：digest 與 padding
 * 都是 NONE，呼叫端已做好 DigestInfo，RSA 直接 private-encrypt，
 * EC/DSA 直接對傳入的 digest 簽。
 *
 * 結構佈局照 hardware/libhardware 的 hardware.h 與 keymaster.h
 * （KEYMASTER_HEADER_VERSION 3、device API 0.3）。
 */
#include <errno.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

/* ---- hardware.h / keymaster.h 的佈局（只取用到的部分） ---- */

#define MAKE_TAG(A, B, C, D) (((A) << 24) | ((B) << 16) | ((C) << 8) | (D))
#define HARDWARE_MODULE_TAG MAKE_TAG('H', 'W', 'M', 'T')
#define HARDWARE_DEVICE_TAG MAKE_TAG('H', 'W', 'D', 'T')
#define HARDWARE_MAKE_API_VERSION(maj, min) ((((maj) & 0xff) << 8) | ((min) & 0xff))
#define HARDWARE_DEVICE_API_VERSION_2(maj, min, hdr) \
    ((((hdr) & 0xffff) << 16) | HARDWARE_MAKE_API_VERSION(maj, min))

struct hw_module_t;
struct hw_device_t;

typedef struct hw_module_methods_t {
    int (*open)(const struct hw_module_t *module, const char *id,
                struct hw_device_t **device);
} hw_module_methods_t;

typedef struct hw_module_t {
    uint32_t tag;
    uint16_t module_api_version;
    uint16_t hal_api_version;
    const char *id;
    const char *name;
    const char *author;
    hw_module_methods_t *methods;
    void *dso;
    uint32_t reserved[32 - 7];
} hw_module_t;

typedef struct hw_device_t {
    uint32_t tag;
    uint32_t version;
    struct hw_module_t *module;
    uint32_t reserved[12];
    int (*close)(struct hw_device_t *device);
} hw_device_t;

enum { TYPE_RSA = 1, TYPE_DSA = 2, TYPE_EC = 3 };

typedef struct {
    uint32_t modulus_size;
    uint64_t public_exponent;
} keymaster_rsa_keygen_params_t;

typedef struct {
    uint32_t field_size;
} keymaster_ec_keygen_params_t;

struct keymaster_device {
    hw_device_t common;
    uint32_t client_version;
    uint32_t flags;
    void *context;
    int (*generate_keypair)(const struct keymaster_device *dev, int key_type,
                            const void *key_params, uint8_t **key_blob,
                            size_t *key_blob_length);
    int (*import_keypair)(const struct keymaster_device *dev,
                          const uint8_t *key, size_t key_length,
                          uint8_t **key_blob, size_t *key_blob_length);
    int (*get_keypair_public)(const struct keymaster_device *dev,
                              const uint8_t *key_blob, size_t key_blob_length,
                              uint8_t **x509_data, size_t *x509_data_length);
    int (*delete_keypair)(const struct keymaster_device *dev,
                          const uint8_t *key_blob, size_t key_blob_length);
    int (*delete_all)(const struct keymaster_device *dev);
    int (*sign_data)(const struct keymaster_device *dev,
                     const void *signing_params, const uint8_t *key_blob,
                     size_t key_blob_length, const uint8_t *data,
                     size_t data_length, uint8_t **signed_data,
                     size_t *signed_data_length);
    int (*verify_data)(const struct keymaster_device *dev,
                       const void *signing_params, const uint8_t *key_blob,
                       size_t key_blob_length, const uint8_t *signed_data,
                       size_t signed_data_length, const uint8_t *signature,
                       size_t signature_length);
};

enum {
    KEYMASTER_SOFTWARE_ONLY = 1 << 0,
    KEYMASTER_BLOBS_ARE_STANDALONE = 1 << 1,
    KEYMASTER_SUPPORTS_EC = 1 << 3,
};

/* ---- 客體 libcrypto（OpenSSL 1.0.1）用到的符號 ---- */

typedef struct evp_pkey_st EVP_PKEY;
typedef struct rsa_st RSA;
typedef struct ec_key_st EC_KEY;
typedef struct dsa_st DSA;
typedef struct bignum_st BIGNUM;
typedef struct pkcs8_priv_key_info_st PKCS8_PRIV_KEY_INFO;
typedef struct x509_st X509;
typedef struct x509_name_st X509_NAME;
typedef struct asn1_integer_st ASN1_INTEGER;
typedef struct asn1_time_st ASN1_TIME;
typedef struct evp_md_st EVP_MD;

EVP_PKEY *EVP_PKEY_new(void);
void EVP_PKEY_free(EVP_PKEY *pkey);
int EVP_PKEY_set1_RSA(EVP_PKEY *pkey, RSA *rsa);
int EVP_PKEY_set1_EC_KEY(EVP_PKEY *pkey, EC_KEY *ec);
RSA *EVP_PKEY_get1_RSA(EVP_PKEY *pkey);
EC_KEY *EVP_PKEY_get1_EC_KEY(EVP_PKEY *pkey);
DSA *EVP_PKEY_get1_DSA(EVP_PKEY *pkey);
const EVP_MD *EVP_sha256(void);

PKCS8_PRIV_KEY_INFO *EVP_PKEY2PKCS8(EVP_PKEY *pkey);
EVP_PKEY *EVP_PKCS82PKEY(PKCS8_PRIV_KEY_INFO *p8);
void PKCS8_PRIV_KEY_INFO_free(PKCS8_PRIV_KEY_INFO *p8);
int i2d_PKCS8_PRIV_KEY_INFO(PKCS8_PRIV_KEY_INFO *p8, unsigned char **out);
PKCS8_PRIV_KEY_INFO *d2i_PKCS8_PRIV_KEY_INFO(PKCS8_PRIV_KEY_INFO **p8,
                                              const unsigned char **in, long len);
void CRYPTO_free(void *ptr);

RSA *RSA_new(void);
void RSA_free(RSA *rsa);
int RSA_generate_key_ex(RSA *rsa, int bits, BIGNUM *e, void *cb);
int RSA_size(const RSA *rsa);
int RSA_private_encrypt(int flen, const unsigned char *from, unsigned char *to,
                        RSA *rsa, int padding);
int RSA_public_decrypt(int flen, const unsigned char *from, unsigned char *to,
                       RSA *rsa, int padding);
BIGNUM *BN_bin2bn(const unsigned char *s, int len, BIGNUM *ret);
void BN_free(BIGNUM *bn);

EC_KEY *EC_KEY_new_by_curve_name(int nid);
void EC_KEY_free(EC_KEY *ec);
int EC_KEY_generate_key(EC_KEY *ec);
int ECDSA_size(const EC_KEY *ec);
int ECDSA_sign(int type, const unsigned char *dgst, int dgstlen,
               unsigned char *sig, unsigned int *siglen, EC_KEY *ec);
int ECDSA_verify(int type, const unsigned char *dgst, int dgstlen,
                 const unsigned char *sig, int siglen, EC_KEY *ec);

void DSA_free(DSA *dsa);
int DSA_size(const DSA *dsa);
int DSA_sign(int type, const unsigned char *dgst, int dgstlen,
             unsigned char *sig, unsigned int *siglen, DSA *dsa);
int DSA_verify(int type, const unsigned char *dgst, int dgstlen,
               const unsigned char *sig, int siglen, DSA *dsa);

X509 *X509_new(void);
void X509_free(X509 *x);
int X509_set_version(X509 *x, long version);
int X509_set_pubkey(X509 *x, EVP_PKEY *pkey);
int X509_set_subject_name(X509 *x, X509_NAME *name);
int X509_set_issuer_name(X509 *x, X509_NAME *name);
X509_NAME *X509_NAME_new(void);
void X509_NAME_free(X509_NAME *name);
int X509_sign(X509 *x, EVP_PKEY *pkey, const EVP_MD *md);
int i2d_X509(X509 *x, unsigned char **out);
int ASN1_INTEGER_set(ASN1_INTEGER *a, long v);
ASN1_TIME *X509_gmtime_adj(ASN1_TIME *s, long adj);

/*
 * 1.0.1 的 x509.h 把 X509_get_serialNumber／get_notBefore／get_notAfter
 * 做成直接摸結構的 macro，沒有可連結的符號；照 1.0.1 的 X509／
 * X509_CINF／X509_VAL 佈局取指標（開頭都是指標欄位，順序固定）。
 */
struct rb_x509_val {
    ASN1_TIME *notBefore;
    ASN1_TIME *notAfter;
};
struct rb_x509_cinf {
    void *version;
    ASN1_INTEGER *serialNumber;
    void *signature;
    void *issuer;
    struct rb_x509_val *validity;
};
struct rb_x509 {
    struct rb_x509_cinf *cert_info;
};

#define RSA_PKCS1_PADDING 1
/* obj_mac.h 的曲線 NID（P-192／224／256／384／521） */
#define NID_P192 409
#define NID_P224 713
#define NID_P256 415
#define NID_P384 715
#define NID_P521 716

/* ---- blob 編解碼：PKCS#8 DER ---- */

static int pkey_to_blob(EVP_PKEY *pkey, uint8_t **blob, size_t *blob_len) {
    PKCS8_PRIV_KEY_INFO *p8 = EVP_PKEY2PKCS8(pkey);
    if (!p8) return -EIO;
    unsigned char *der = NULL;
    int len = i2d_PKCS8_PRIV_KEY_INFO(p8, &der);
    PKCS8_PRIV_KEY_INFO_free(p8);
    if (len <= 0 || !der) return -EIO;
    uint8_t *out = malloc((size_t)len);
    if (!out) {
        CRYPTO_free(der);
        return -ENOMEM;
    }
    memcpy(out, der, (size_t)len);
    CRYPTO_free(der);
    *blob = out;
    *blob_len = (size_t)len;
    return 0;
}

static EVP_PKEY *blob_to_pkey(const uint8_t *blob, size_t blob_len) {
    const unsigned char *p = blob;
    PKCS8_PRIV_KEY_INFO *p8 =
        d2i_PKCS8_PRIV_KEY_INFO(NULL, &p, (long)blob_len);
    if (!p8) return NULL;
    EVP_PKEY *pkey = EVP_PKCS82PKEY(p8);
    PKCS8_PRIV_KEY_INFO_free(p8);
    return pkey;
}

/* ---- keymaster 操作 ---- */

static int rb_generate_keypair(const struct keymaster_device *dev, int key_type,
                               const void *key_params, uint8_t **key_blob,
                               size_t *key_blob_length) {
    (void)dev;
    EVP_PKEY *pkey = EVP_PKEY_new();
    if (!pkey) return -ENOMEM;
    int rc = -ENOTSUP;
    if (key_type == TYPE_RSA) {
        const keymaster_rsa_keygen_params_t *params = key_params;
        RSA *rsa = RSA_new();
        /* public_exponent 是 uint64，32 位元 BN_set_word 吃不下，經 BE 位元組轉 */
        uint8_t be[8];
        uint64_t e = params->public_exponent ? params->public_exponent : 65537;
        for (int i = 7; i >= 0; i--) {
            be[i] = (uint8_t)(e & 0xff);
            e >>= 8;
        }
        BIGNUM *bn = BN_bin2bn(be, 8, NULL);
        if (rsa && bn &&
            RSA_generate_key_ex(rsa, (int)params->modulus_size, bn, NULL) == 1 &&
            EVP_PKEY_set1_RSA(pkey, rsa) == 1)
            rc = 0;
        else
            rc = -EIO;
        if (bn) BN_free(bn);
        if (rsa) RSA_free(rsa);
    } else if (key_type == TYPE_EC) {
        const keymaster_ec_keygen_params_t *params = key_params;
        int nid = 0;
        switch (params->field_size) {
            case 192: nid = NID_P192; break;
            case 224: nid = NID_P224; break;
            case 256: nid = NID_P256; break;
            case 384: nid = NID_P384; break;
            case 521: nid = NID_P521; break;
            default: break;
        }
        EC_KEY *ec = nid ? EC_KEY_new_by_curve_name(nid) : NULL;
        if (ec && EC_KEY_generate_key(ec) == 1 &&
            EVP_PKEY_set1_EC_KEY(pkey, ec) == 1)
            rc = 0;
        else if (ec)
            rc = -EIO;
        if (ec) EC_KEY_free(ec);
    }
    if (rc == 0) rc = pkey_to_blob(pkey, key_blob, key_blob_length);
    EVP_PKEY_free(pkey);
    return rc;
}

static int rb_import_keypair(const struct keymaster_device *dev,
                             const uint8_t *key, size_t key_length,
                             uint8_t **key_blob, size_t *key_blob_length) {
    (void)dev;
    /* 匯入的就是 PKCS#8 DER：驗得過才收，blob 正規化後回傳 */
    EVP_PKEY *pkey = blob_to_pkey(key, key_length);
    if (!pkey) return -EINVAL;
    int rc = pkey_to_blob(pkey, key_blob, key_blob_length);
    EVP_PKEY_free(pkey);
    return rc;
}

static int rb_get_keypair_public(const struct keymaster_device *dev,
                                 const uint8_t *key_blob, size_t key_blob_length,
                                 uint8_t **x509_data, size_t *x509_data_length) {
    (void)dev;
    EVP_PKEY *pkey = blob_to_pkey(key_blob, key_blob_length);
    if (!pkey) return -EINVAL;
    /* 框架把回傳當 X.509 憑證解析（CertificateFactory），給自簽憑證 */
    X509 *cert = X509_new();
    X509_NAME *name = X509_NAME_new();
    int rc = -EIO;
    if (cert && name) {
        struct rb_x509 *raw = (struct rb_x509 *)cert;
        X509_set_version(cert, 2);
        ASN1_INTEGER_set(raw->cert_info->serialNumber, 1);
        X509_gmtime_adj(raw->cert_info->validity->notBefore, 0);
        X509_gmtime_adj(raw->cert_info->validity->notAfter,
                        60L * 60 * 24 * 365 * 30);
        X509_set_subject_name(cert, name);
        X509_set_issuer_name(cert, name);
        if (X509_set_pubkey(cert, pkey) == 1 &&
            X509_sign(cert, pkey, EVP_sha256()) > 0) {
            unsigned char *der = NULL;
            int len = i2d_X509(cert, &der);
            if (len > 0 && der) {
                uint8_t *out = malloc((size_t)len);
                if (out) {
                    memcpy(out, der, (size_t)len);
                    *x509_data = out;
                    *x509_data_length = (size_t)len;
                    rc = 0;
                } else {
                    rc = -ENOMEM;
                }
                CRYPTO_free(der);
            }
        }
    }
    if (name) X509_NAME_free(name);
    if (cert) X509_free(cert);
    EVP_PKEY_free(pkey);
    return rc;
}

/* blob 是 standalone 的，刪鑰匙只是守護行程刪檔，這裡無事可做 */
static int rb_delete_keypair(const struct keymaster_device *dev,
                             const uint8_t *key_blob, size_t key_blob_length) {
    (void)dev;
    (void)key_blob;
    (void)key_blob_length;
    return 0;
}

static int rb_delete_all(const struct keymaster_device *dev) {
    (void)dev;
    return 0;
}

static int rb_sign_data(const struct keymaster_device *dev,
                        const void *signing_params, const uint8_t *key_blob,
                        size_t key_blob_length, const uint8_t *data,
                        size_t data_length, uint8_t **signed_data,
                        size_t *signed_data_length) {
    (void)dev;
    (void)signing_params; /* digest／padding 都是 NONE，呼叫端已處理 */
    EVP_PKEY *pkey = blob_to_pkey(key_blob, key_blob_length);
    if (!pkey) return -EINVAL;
    int rc = -ENOTSUP;
    RSA *rsa = EVP_PKEY_get1_RSA(pkey);
    EC_KEY *ec = rsa ? NULL : EVP_PKEY_get1_EC_KEY(pkey);
    DSA *dsa = (rsa || ec) ? NULL : EVP_PKEY_get1_DSA(pkey);
    if (rsa) {
        int size = RSA_size(rsa);
        uint8_t *out = size > 0 ? malloc((size_t)size) : NULL;
        if (!out) {
            rc = -ENOMEM;
        } else {
            int len = RSA_private_encrypt((int)data_length, data, out, rsa,
                                          RSA_PKCS1_PADDING);
            if (len > 0) {
                *signed_data = out;
                *signed_data_length = (size_t)len;
                rc = 0;
            } else {
                free(out);
                rc = -EIO;
            }
        }
    } else if (ec || dsa) {
        int size = ec ? ECDSA_size(ec) : DSA_size(dsa);
        uint8_t *out = size > 0 ? malloc((size_t)size) : NULL;
        if (!out) {
            rc = -ENOMEM;
        } else {
            unsigned int len = 0;
            int ok = ec ? ECDSA_sign(0, data, (int)data_length, out, &len, ec)
                        : DSA_sign(0, data, (int)data_length, out, &len, dsa);
            if (ok == 1) {
                *signed_data = out;
                *signed_data_length = len;
                rc = 0;
            } else {
                free(out);
                rc = -EIO;
            }
        }
    }
    if (rsa) RSA_free(rsa);
    if (ec) EC_KEY_free(ec);
    if (dsa) DSA_free(dsa);
    EVP_PKEY_free(pkey);
    return rc;
}

static int rb_verify_data(const struct keymaster_device *dev,
                          const void *signing_params, const uint8_t *key_blob,
                          size_t key_blob_length, const uint8_t *signed_data,
                          size_t signed_data_length, const uint8_t *signature,
                          size_t signature_length) {
    (void)dev;
    (void)signing_params;
    EVP_PKEY *pkey = blob_to_pkey(key_blob, key_blob_length);
    if (!pkey) return -EINVAL;
    int rc = -ENOTSUP;
    RSA *rsa = EVP_PKEY_get1_RSA(pkey);
    EC_KEY *ec = rsa ? NULL : EVP_PKEY_get1_EC_KEY(pkey);
    DSA *dsa = (rsa || ec) ? NULL : EVP_PKEY_get1_DSA(pkey);
    if (rsa) {
        int size = RSA_size(rsa);
        uint8_t *out = size > 0 ? malloc((size_t)size) : NULL;
        if (!out) {
            rc = -ENOMEM;
        } else {
            int len = RSA_public_decrypt((int)signature_length, signature, out,
                                         rsa, RSA_PKCS1_PADDING);
            rc = (len == (int)signed_data_length &&
                  memcmp(out, signed_data, signed_data_length) == 0)
                     ? 0
                     : -EBADMSG;
            free(out);
        }
    } else if (ec || dsa) {
        int ok = ec ? ECDSA_verify(0, signed_data, (int)signed_data_length,
                                   signature, (int)signature_length, ec)
                    : DSA_verify(0, signed_data, (int)signed_data_length,
                                 signature, (int)signature_length, dsa);
        rc = ok == 1 ? 0 : -EBADMSG;
    }
    if (rsa) RSA_free(rsa);
    if (ec) EC_KEY_free(ec);
    if (dsa) DSA_free(dsa);
    EVP_PKEY_free(pkey);
    return rc;
}

static int rb_close(hw_device_t *device) {
    free(device);
    return 0;
}

static int rb_open(const hw_module_t *module, const char *id,
                   hw_device_t **device) {
    if (id && strcmp(id, "keymaster") != 0) return -EINVAL;
    struct keymaster_device *dev = calloc(1, sizeof(*dev));
    if (!dev) return -ENOMEM;
    dev->common.tag = HARDWARE_DEVICE_TAG;
    dev->common.version = HARDWARE_DEVICE_API_VERSION_2(0, 3, 3);
    dev->common.module = (hw_module_t *)module;
    dev->common.close = rb_close;
    dev->flags = KEYMASTER_SOFTWARE_ONLY | KEYMASTER_BLOBS_ARE_STANDALONE |
                 KEYMASTER_SUPPORTS_EC;
    dev->generate_keypair = rb_generate_keypair;
    dev->import_keypair = rb_import_keypair;
    dev->get_keypair_public = rb_get_keypair_public;
    dev->delete_keypair = rb_delete_keypair;
    dev->delete_all = rb_delete_all;
    dev->sign_data = rb_sign_data;
    dev->verify_data = rb_verify_data;
    *device = &dev->common;
    return 0;
}

static hw_module_methods_t rb_methods = {.open = rb_open};

/* libhardware 用 dlsym("HMI") 找這個符號，id 必須是 "keystore" */
__attribute__((visibility("default"))) hw_module_t HMI = {
    .tag = HARDWARE_MODULE_TAG,
    .module_api_version = HARDWARE_MAKE_API_VERSION(0, 3),
    .hal_api_version = HARDWARE_MAKE_API_VERSION(1, 0),
    .id = "keystore",
    .name = "RetroBox software keymaster",
    .author = "RetroBox",
    .methods = &rb_methods,
};
