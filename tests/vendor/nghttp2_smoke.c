/* nghttp2 smoke (vendored-c.md step 5): in-process HTTP/2 round trip, no sockets.
   A client session submits SETTINGS + a GET; its bytes (client preface first) feed a server
   session, which must see the request headers. Plus an HPACK deflate -> inflate round trip.
   Built with -DNGHTTP2_STATICLIB -DNGHTTP2_NO_SSIZE_T against the installed (prefixed) headers. */
#include <stdio.h>
#include <string.h>
#include <nghttp2/nghttp2.h>

static uint8_t wire[8192];
static size_t wire_len;
static int saw_path, saw_method, headers_done;

static int on_header(nghttp2_session* session, const nghttp2_frame* frame, const uint8_t* name, size_t namelen,
                     const uint8_t* value, size_t valuelen, uint8_t flags, void* user) {
    (void)session; (void)frame; (void)flags; (void)user;
    if (namelen == 5 && memcmp(name, ":path", 5) == 0 && valuelen == 6 && memcmp(value, "/crux?", 6) == 0) {
        saw_path = 1;
    }
    if (namelen == 7 && memcmp(name, ":method", 7) == 0 && valuelen == 3 && memcmp(value, "GET", 3) == 0) {
        saw_method = 1;
    }
    return 0;
}

static int on_frame_recv(nghttp2_session* session, const nghttp2_frame* frame, void* user) {
    (void)session; (void)user;
    if (frame->hd.type == NGHTTP2_HEADERS && (frame->hd.flags & NGHTTP2_FLAG_END_HEADERS)) {
        headers_done = 1;
    }
    return 0;
}

#define NV(n, v) {(uint8_t*)(n), (uint8_t*)(v), sizeof(n) - 1, sizeof(v) - 1, NGHTTP2_NV_FLAG_NONE}

static int hpack_round_trip(void) {
    nghttp2_hd_deflater* deflater;
    nghttp2_hd_inflater* inflater;
    nghttp2_nv nva[] = {NV(":status", "200"), NV("content-type", "text/plain"), NV("x-crux", "vendored")};
    uint8_t buf[512];
    int found = 0;
    if (nghttp2_hd_deflate_new(&deflater, 4096) != 0 || nghttp2_hd_inflate_new(&inflater) != 0) return 0;
    nghttp2_ssize n = nghttp2_hd_deflate_hd2(deflater, buf, sizeof buf, nva, 3);
    const uint8_t* in = buf;
    size_t left = n > 0 ? (size_t)n : 0;
    while (left > 0) {
        nghttp2_nv nv;
        int flags = 0;
        nghttp2_ssize used = nghttp2_hd_inflate_hd3(inflater, &nv, &flags, in, left, 1);
        if (used < 0) break;
        in += used;
        left -= (size_t)used;
        if ((flags & NGHTTP2_HD_INFLATE_EMIT) && nv.valuelen == 8 && memcmp(nv.value, "vendored", 8) == 0) found++;
        if (flags & NGHTTP2_HD_INFLATE_FINAL) {
            nghttp2_hd_inflate_end_headers(inflater);
            break;
        }
    }
    nghttp2_hd_deflate_del(deflater);
    nghttp2_hd_inflate_del(inflater);
    return n > 0 && found == 1;
}

int main(void) {
    nghttp2_session_callbacks* callbacks;
    nghttp2_session *client, *server;
    if (nghttp2_session_callbacks_new(&callbacks) != 0) return 1;
    nghttp2_session_callbacks_set_on_header_callback(callbacks, on_header);
    nghttp2_session_callbacks_set_on_frame_recv_callback(callbacks, on_frame_recv);
    if (nghttp2_session_client_new(&client, callbacks, NULL) != 0) return 2;
    if (nghttp2_session_server_new(&server, callbacks, NULL) != 0) return 3;
    nghttp2_settings_entry settings[] = {{NGHTTP2_SETTINGS_MAX_CONCURRENT_STREAMS, 100}};
    if (nghttp2_submit_settings(client, NGHTTP2_FLAG_NONE, settings, 1) != 0) return 4;
    nghttp2_nv request[] = {NV(":method", "GET"), NV(":scheme", "http"), NV(":authority", "localhost"),
                            NV(":path", "/crux?")};
    if (nghttp2_submit_request2(client, NULL, request, 4, NULL, NULL) != 1) return 5;
    const uint8_t* data;
    nghttp2_ssize n;
    while ((n = nghttp2_session_mem_send2(client, &data)) > 0) {
        if (wire_len + (size_t)n > sizeof wire) return 6;
        memcpy(wire + wire_len, data, (size_t)n);
        wire_len += (size_t)n;
    }
    if (n < 0) return 7;
    if (wire_len < NGHTTP2_CLIENT_MAGIC_LEN || memcmp(wire, NGHTTP2_CLIENT_MAGIC, NGHTTP2_CLIENT_MAGIC_LEN) != 0)
        return 8;
    if (nghttp2_session_mem_recv2(server, wire, wire_len) != (nghttp2_ssize)wire_len) return 9;
    if (!saw_path || !saw_method || !headers_done) return 10;
    if (!hpack_round_trip()) return 11;
    nghttp2_session_del(client);
    nghttp2_session_del(server);
    nghttp2_session_callbacks_del(callbacks);
    printf("nghttp2 smoke ok %s\n", nghttp2_version(0)->version_str);
    return 0;
}
