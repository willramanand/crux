/* AWS-LC asm vs no-asm micro bench (vendored-c.md step 4 slice 3b, D-C25). Not a ctest: driven by
 * tests/vendor/aws_lc_bench.py, which links it against both archives and runs them interleaved.
 * Prints one line per metric: `<name> <ns per op> <sample CPU ms>` (process CPU time). Each metric runs a fixed op
 * count (argv[1] scales it) so a round is ~0.2-1 s per metric on an x86_64 desktop. */
#include <openssl/aead.h>
#include <openssl/curve25519.h>
#include <openssl/ec.h>
#include <openssl/ec_key.h>
#include <openssl/ecdsa.h>
#include <openssl/nid.h>
#include <openssl/sha.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(_WIN32)
#include <windows.h>
static double cpu_ns(void) {
  FILETIME create, exit_time, kernel, user;
  GetProcessTimes(GetCurrentProcess(), &create, &exit_time, &kernel, &user);
  ULARGE_INTEGER k, u;
  k.LowPart = kernel.dwLowDateTime;
  k.HighPart = kernel.dwHighDateTime;
  u.LowPart = user.dwLowDateTime;
  u.HighPart = user.dwHighDateTime;
  return (double)(k.QuadPart + u.QuadPart) * 100.0;
}
#else
#include <time.h>
static double cpu_ns(void) {
  struct timespec ts;
  clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &ts);
  return (double)ts.tv_sec * 1e9 + (double)ts.tv_nsec;
}
#endif

static volatile unsigned sink;

static void report(const char *name, double start, long ops) {
  double total = cpu_ns() - start;
  printf("%s %.1f %.1f\n", name, total / (double)ops, total / 1e6); /* ns/op, sample CPU ms */
}

int main(int argc, char **argv) {
  long scale = argc > 1 ? atol(argv[1]) : 1;
  static unsigned char buf[16384];
  unsigned char out[64], tag_buf[16384 + 16];
  memset(buf, 0x5a, sizeof(buf));

  /* SHA-256 over 16 KiB. */
  long ops = 4000 * scale;
  double start = cpu_ns();
  for (long i = 0; i < ops; i++) {
    SHA256(buf, sizeof(buf), out);
    sink += out[0];
  }
  report("sha256_16k", start, ops);

  /* AES-128-GCM seal 16 KiB. */
  EVP_AEAD_CTX aead;
  unsigned char key[16] = {1}, nonce[12] = {2};
  if (!EVP_AEAD_CTX_init(&aead, EVP_aead_aes_128_gcm(), key, sizeof(key), 16, NULL)) {
    return 1;
  }
  ops = 20000 * scale;
  start = cpu_ns();
  for (long i = 0; i < ops; i++) {
    size_t len = 0;
    if (!EVP_AEAD_CTX_seal(&aead, tag_buf, &len, sizeof(tag_buf), nonce, sizeof(nonce), buf, sizeof(buf),
                           NULL, 0)) {
      return 1;
    }
    sink += tag_buf[0];
  }
  report("aes128gcm_seal_16k", start, ops);
  EVP_AEAD_CTX_cleanup(&aead);

  /* X25519 shared secret. */
  uint8_t pub_a[32], priv_a[32], pub_b[32], priv_b[32], shared[32];
  X25519_keypair(pub_a, priv_a);
  X25519_keypair(pub_b, priv_b);
  ops = 4000 * scale;
  start = cpu_ns();
  for (long i = 0; i < ops; i++) {
    if (!X25519(shared, priv_a, pub_b)) {
      return 1;
    }
    sink += shared[0];
  }
  report("x25519", start, ops);

  /* ECDSA P-256 verify. */
  EC_KEY *ec = EC_KEY_new_by_curve_name(NID_X9_62_prime256v1);
  if (!ec || !EC_KEY_generate_key(ec)) {
    return 1;
  }
  unsigned char digest[32], sig[128];
  unsigned sig_len = 0;
  SHA256(buf, 64, digest);
  if (!ECDSA_sign(0, digest, sizeof(digest), sig, &sig_len, ec)) {
    return 1;
  }
  ops = 2000 * scale;
  start = cpu_ns();
  for (long i = 0; i < ops; i++) {
    if (ECDSA_verify(0, digest, sizeof(digest), sig, sig_len, ec) != 1) {
      return 1;
    }
  }
  report("ecdsa_p256_verify", start, ops);
  EC_KEY_free(ec);
  return (int)(sink & 0);
}
