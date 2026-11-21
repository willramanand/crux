/* AWS-LC libssl smoke (vendored-c.md step 4 slice 2): a C caller drives the C++ libssl through its
   C API with the installed (prefixed) headers. Client TLS 1.3 context, memory BIOs, one handshake
   step: the ClientHello (X25519 key share = virtual SSLKeyShare, C++ code) lands in the write BIO as
   a handshake record and the client then wants to read. No network, no certificates. */
#include <openssl/bio.h>
#include <openssl/err.h>
#include <openssl/ssl.h>
#include <stdio.h>

int main(void) {
    SSL_CTX* ctx = SSL_CTX_new(TLS_method());
    if (ctx == NULL || !SSL_CTX_set_min_proto_version(ctx, TLS1_3_VERSION)) {
        printf("ctx failed\n");
        return 1;
    }
    SSL* ssl = SSL_new(ctx);
    BIO* rbio = BIO_new(BIO_s_mem());
    BIO* wbio = BIO_new(BIO_s_mem());
    if (ssl == NULL || rbio == NULL || wbio == NULL) {
        printf("ssl / bio failed\n");
        return 1;
    }
    SSL_set_bio(ssl, rbio, wbio);
    SSL_set_connect_state(ssl);
    if (!SSL_set_tlsext_host_name(ssl, "example.test")) {
        printf("sni failed\n");
        return 1;
    }
    int rc = SSL_do_handshake(ssl);
    int err = SSL_get_error(ssl, rc);
    const unsigned char* hello = NULL;
    size_t len = 0;
    BIO_mem_contents(wbio, &hello, &len);
    /* TLS record: type 22 (handshake), then handshake type 1 (ClientHello) at offset 5. */
    int ok = rc == -1 && err == SSL_ERROR_WANT_READ && len > 100 && hello[0] == 22 && hello[5] == 1;
    printf("%s rc %d err %d len %zu version %s\n", ok ? "aws-lc ssl smoke ok" : "aws-lc ssl smoke FAIL", rc,
           err, len, SSL_get_version(ssl));
    SSL_free(ssl);
    SSL_CTX_free(ctx);
    return ok ? 0 : 1;
}
