/* c-ares smoke (vendored-c.md step 5): resolve a name from a local hosts file only (lookups "f",
   ARES_OPT_HOSTS_FILE = the test's file), never the network. Built with -DCARES_STATICLIB against
   the installed (prefixed) headers. Usage: c_ares_smoke <hosts file> <name> <expected IPv4>. */
#include <stdio.h>
#include <string.h>
#include <ares.h>

static int status_seen = -1;
static char address[64];

static void on_addrinfo(void* arg, int status, int timeouts, struct ares_addrinfo* result) {
    (void)arg; (void)timeouts;
    status_seen = status;
    if (status == ARES_SUCCESS && result && result->nodes && result->nodes->ai_family == AF_INET) {
        const struct sockaddr_in* in = (const struct sockaddr_in*)(const void*)result->nodes->ai_addr;
        ares_inet_ntop(AF_INET, &in->sin_addr, address, sizeof address);
    }
    ares_freeaddrinfo(result);
}

int main(int argc, char** argv) {
    if (argc != 4) return 2;
    if (!ares_threadsafety()) return 6;
    if (ares_library_init(ARES_LIB_INIT_ALL) != ARES_SUCCESS) return 3;
    struct ares_options options;
    memset(&options, 0, sizeof options);
    options.lookups = (char*)"f";
    options.hosts_path = argv[1];
    ares_channel_t* channel;
    int rc = ares_init_options(&channel, &options, ARES_OPT_LOOKUPS | ARES_OPT_HOSTS_FILE);
    if (rc != ARES_SUCCESS) {
        printf("ares_init_options: %s\n", ares_strerror(rc));
        return 4;
    }
    struct ares_addrinfo_hints hints;
    memset(&hints, 0, sizeof hints);
    hints.ai_family = AF_INET;
    ares_getaddrinfo(channel, argv[2], NULL, &hints, on_addrinfo, NULL);
    for (int spin = 0; status_seen < 0 && spin < 100; ++spin) {
        ares_process_fd(channel, ARES_SOCKET_BAD, ARES_SOCKET_BAD);
    }
    ares_destroy(channel);
    ares_library_cleanup();
    if (status_seen != ARES_SUCCESS || strcmp(address, argv[3]) != 0) {
        printf("c-ares lookup: status %d address '%s'\n", status_seen, address);
        return 5;
    }
    printf("c-ares smoke ok %s %s\n", address, ares_version(NULL));
    return 0;
}
