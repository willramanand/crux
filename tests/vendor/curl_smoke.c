/* libcurl smoke (vendored-c.md step 5 slice 2): HTTP/1.1 GET against the local test server the
   ctest starts (never the internet); `localhost` goes through the c-ares resolver. Also checks the
   build's wiring: TLS = AWS-LC, HTTP/2 = nghttp2, async DNS = c-ares, protocols = http + https only
   (D-C26). Built with -DCURL_STATICLIB -DCURL_DISABLE_TYPECHECK against the installed (prefixed)
   headers. Usage: curl_smoke <url> <expected body> [<cainfo or -> <ok | refuse>]: the TLS form
   (D-C31) passes CURLOPT_CAINFO unless `-` and expects success or CURLE_PEER_FAILED_VERIFICATION;
   `refuse` also turns on CURLOPT_VERBOSE so the ctest sees curl consult the Windows root store. */
#include <stdio.h>
#include <string.h>
#include <curl/curl.h>

static char body[4096];
static size_t body_len;

static size_t on_data(char* data, size_t size, size_t count, void* user) {
    (void)user;
    size_t n = size * count;
    if (body_len + n >= sizeof body) return 0;
    memcpy(body + body_len, data, n);
    body_len += n;
    return n;
}

int main(int argc, char** argv) {
    if (argc != 3 && argc != 5) return 2;
    int tls = argc == 5, refuse = tls && strcmp(argv[4], "refuse") == 0;
    if (curl_global_init(CURL_GLOBAL_DEFAULT) != CURLE_OK) return 3;
    const curl_version_info_data* info = curl_version_info(CURLVERSION_NOW);
    int protocols = 0, other = 0;
    for (const char* const* p = info->protocols; *p; ++p) {
        if (strcmp(*p, "http") == 0 || strcmp(*p, "https") == 0) protocols++;
        else other++;
    }
    int wiring = info->ssl_version && strstr(info->ssl_version, "AWS-LC") && (info->features & CURL_VERSION_HTTP2) &&
                 (info->features & CURL_VERSION_ASYNCHDNS) && info->ares && protocols == 2 && other == 0;
    if (!wiring) {
        printf("wiring: ssl %s http2 %d ares %s protocols %d other %d\n", info->ssl_version ? info->ssl_version : "-",
               !!(info->features & CURL_VERSION_HTTP2), info->ares ? info->ares : "-", protocols, other);
        return 4;
    }
    CURL* easy = curl_easy_init();
    if (!easy) return 5;
    curl_easy_setopt(easy, CURLOPT_URL, argv[1]);
    curl_easy_setopt(easy, CURLOPT_IPRESOLVE, (long)CURL_IPRESOLVE_V4);
    curl_easy_setopt(easy, CURLOPT_WRITEFUNCTION, on_data);
    curl_easy_setopt(easy, CURLOPT_TIMEOUT, 30L);
    curl_easy_setopt(easy, CURLOPT_NOPROXY, "*");
    if (tls && strcmp(argv[3], "-") != 0) curl_easy_setopt(easy, CURLOPT_CAINFO, argv[3]);
    if (refuse) curl_easy_setopt(easy, CURLOPT_VERBOSE, 1L);
    CURLcode rc = curl_easy_perform(easy);
    if (refuse) {
        curl_easy_cleanup(easy);
        curl_global_cleanup();
        if (rc != CURLE_PEER_FAILED_VERIFICATION) {
            printf("expected verify refusal, got: %s\n", curl_easy_strerror(rc));
            return 7;
        }
        printf("curl tls verify refused\n");
        return 0;
    }
    long status = 0, version = 0;
    curl_easy_getinfo(easy, CURLINFO_RESPONSE_CODE, &status);
    curl_easy_getinfo(easy, CURLINFO_HTTP_VERSION, &version);
    curl_easy_cleanup(easy);
    curl_global_cleanup();
    body[body_len] = 0;
    if (rc != CURLE_OK || status != 200 || version != CURL_HTTP_VERSION_1_1 || strcmp(body, argv[2]) != 0) {
        printf("perform: %s status %ld version %ld body '%s'\n", curl_easy_strerror(rc), status, version, body);
        return 6;
    }
    printf("curl smoke ok %s %s %s\n", info->version, info->ssl_version, info->ares);
    return 0;
}
