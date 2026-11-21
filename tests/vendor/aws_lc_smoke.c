/* AWS-LC libcrypto smoke (vendored-c.md step 4): built against the installed headers, so every
 * OpenSSL API name below reaches the prefixed crux_aws_lc_<maj>_<min>_ symbol. Checks a SHA-256
 * known answer (FIPS 180-2 "abc"), RAND_bytes from OS entropy, and an AES-128-GCM seal/open round
 * trip with tamper refusal. */
#include <openssl/aead.h>
#include <openssl/crypto.h>
#include <openssl/rand.h>
#include <openssl/sha.h>
#include <stdio.h>
#include <string.h>

static const char* hex(const unsigned char* data, size_t n) {
    static char out[129];
    for (size_t i = 0; i < n && i < 64; i++) snprintf(out + 2 * i, 3, "%02x", data[i]);
    return out;
}

int main(void) {
    unsigned char digest[SHA256_DIGEST_LENGTH];
    SHA256((const unsigned char*)"abc", 3, digest);
    if (strcmp(hex(digest, sizeof digest),
               "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad") != 0) {
        printf("sha256 mismatch %s\n", hex(digest, sizeof digest));
        return 1;
    }
    unsigned char key[16], nonce[12], sealed[64], opened[64];
    if (!RAND_bytes(key, sizeof key) || !RAND_bytes(nonce, sizeof nonce)) {
        printf("RAND_bytes failed\n");
        return 2;
    }
    EVP_AEAD_CTX ctx;
    if (!EVP_AEAD_CTX_init(&ctx, EVP_aead_aes_128_gcm(), key, sizeof key, EVP_AEAD_DEFAULT_TAG_LENGTH, NULL)) {
        printf("aead init failed\n");
        return 3;
    }
    const char* msg = "crux vendored aws-lc";
    size_t sealed_len = 0, opened_len = 0;
    int ok = EVP_AEAD_CTX_seal(&ctx, sealed, &sealed_len, sizeof sealed, nonce, sizeof nonce,
                               (const unsigned char*)msg, strlen(msg), NULL, 0) &&
             EVP_AEAD_CTX_open(&ctx, opened, &opened_len, sizeof opened, nonce, sizeof nonce, sealed,
                               sealed_len, NULL, 0) &&
             opened_len == strlen(msg) && memcmp(opened, msg, opened_len) == 0;
    sealed[0] ^= 1;
    int tamper_refused = !EVP_AEAD_CTX_open(&ctx, opened, &opened_len, sizeof opened, nonce, sizeof nonce,
                                            sealed, sealed_len, NULL, 0);
    EVP_AEAD_CTX_cleanup(&ctx);
    if (!ok || !tamper_refused) {
        printf("aead round trip %d tamper refused %d\n", ok, tamper_refused);
        return 4;
    }
    printf("aws-lc smoke ok %s\n", OpenSSL_version(OPENSSL_VERSION));
    return 0;
}
