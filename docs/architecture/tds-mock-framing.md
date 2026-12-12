# TDS mock server framing

The loopback servers read TLS handshake messages inside TDS PRELOGIN packets.
After the last packet, the next bytes on the same TCP connection belong to
the TLS stream. A single TCP read can return both. The old mock reader put
the start of the encrypted LOGIN7 record in its TDS buffer, then waited for
the TLS stream to deliver LOGIN7. The client waited for the login reply.

Use one reader for the four mock servers. Ask for only the missing header
bytes or the remaining bytes of the current packet, capped by the scratch
buffer size. Keep the existing packet parser responsible for validating
headers and reassembling messages. This leaves the next record in the
transport even when the last handshake packet and LOGIN7 arrive together.

Check the boundary deterministically with an in-memory stream containing a
fragmented PRELOGIN message and a TLS record prefix. Check that malformed
lengths and truncated headers or payloads still fail. Also run the loopback
fixtures together on one Linux CPU, where both original failures reproduce,
and under normal scheduling on Linux and Windows.

The original reader failed the in-memory check. With both executables running
concurrently under `taskset -c 1`, neither completed within eight seconds
in any of 20 trials. The bounded reader passed all 20 pairs. All four
loopback fixtures also passed on both operating systems. The stress run
used its own deadline and the suite keeps its original timeout.
