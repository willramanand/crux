param(
    [Parameter(Mandatory=$true)][ValidateSet("client", "server")][string]$Mode,
    [int]$Port = 0,
    [string]$Alpn = "nc7-interop",
    [string]$Pin = "",
    [int]$Streams = 100,
    [long]$CloseCode = 42,
    [long]$ExpectedCloseCode = 77
)

$ErrorActionPreference = "Stop"

if (-not [System.Net.Quic.QuicConnection]::IsSupported -or -not [System.Net.Quic.QuicListener]::IsSupported) {
    Write-Error "System.Net.Quic is not supported on this host"
    exit 2
}

$refs = @(
    "System.Console",
    "System.Net.Quic",
    "System.Net.Security",
    "System.Security.Cryptography",
    "System.Net.Primitives",
    "System.Collections"
)

$csharp = @"
using System;
using System.Collections.Generic;
using System.IO;
using System.Net;
using System.Net.Quic;
using System.Net.Security;
using System.Security.Authentication;
using System.Security.Cryptography;
using System.Security.Cryptography.X509Certificates;
using System.Text;
using System.Threading;
using System.Threading.Tasks;

public static class MsQuicInteropPeer {
    public static int RunClient(int port, string alpn, string expectedPinHex, int streams, long closeCode) {
        string expected = expectedPinHex.Trim().ToLowerInvariant();
        bool pinMatched = false;
        using var cts = new CancellationTokenSource(TimeSpan.FromSeconds(25));

        var auth = new SslClientAuthenticationOptions {
            ApplicationProtocols = new List<SslApplicationProtocol> { new SslApplicationProtocol(alpn) },
            TargetHost = "127.0.0.1",
            RemoteCertificateValidationCallback = (sender, cert, chain, errors) => {
                if (cert == null) return false;
                string actual = Convert.ToHexString(SHA256.HashData(cert.GetRawCertData())).ToLowerInvariant();
                if (actual == expected) {
                    pinMatched = true;
                    return true;
                }
                return false;
            }
        };

        var opts = new QuicClientConnectionOptions {
            RemoteEndPoint = new IPEndPoint(IPAddress.Loopback, port),
            DefaultStreamErrorCode = 1,
            DefaultCloseErrorCode = 0,
            MaxInboundBidirectionalStreams = 128,
            IdleTimeout = TimeSpan.FromSeconds(15),
            ClientAuthenticationOptions = auth
        };

        QuicConnection conn = QuicConnection.ConnectAsync(opts, cts.Token).AsTask().GetAwaiter().GetResult();
        try {
            if (!pinMatched) {
                Console.Error.WriteLine("Pin callback was not verified");
                return 3;
            }
            for (int i = 0; i < streams; i++) {
                using var stream = conn.OpenOutboundStreamAsync(QuicStreamType.Bidirectional, cts.Token).AsTask().GetAwaiter().GetResult();
                string text = "msquic-c2s-stream-" + i + "-payload";
                byte[] payload = Encoding.UTF8.GetBytes(text);
                stream.WriteAsync(payload, true, cts.Token).AsTask().GetAwaiter().GetResult();

                using var ms = new MemoryStream();
                byte[] buf = new byte[4096];
                while (true) {
                    int n = stream.ReadAsync(buf, 0, buf.Length, cts.Token).GetAwaiter().GetResult();
                    if (n == 0) break;
                    ms.Write(buf, 0, n);
                }
                string got = Encoding.UTF8.GetString(ms.ToArray());
                if (got != text) {
                    Console.Error.WriteLine("Stream " + i + " mismatch: expected '" + text + "', got '" + got + "'");
                    return 4;
                }
            }
            conn.CloseAsync(closeCode, cts.Token).AsTask().GetAwaiter().GetResult();
            return 0;
        } finally {
            conn.DisposeAsync().AsTask().GetAwaiter().GetResult();
        }
    }

    public static int RunServer(string alpn, int streams, long expectedCloseCode) {
        using var cts = new CancellationTokenSource(TimeSpan.FromSeconds(25));
        using var ecdsa = ECDsa.Create(ECCurve.NamedCurves.nistP256);
        var req = new CertificateRequest("CN=localhost", ecdsa, HashAlgorithmName.SHA256);
        req.CertificateExtensions.Add(new X509BasicConstraintsExtension(false, false, 0, true));
        req.CertificateExtensions.Add(new X509KeyUsageExtension(X509KeyUsageFlags.DigitalSignature, true));
        req.CertificateExtensions.Add(new X509EnhancedKeyUsageExtension(
            new OidCollection { new Oid("1.3.6.1.5.5.7.3.1", "Server Authentication") }, false));
        var san = new SubjectAlternativeNameBuilder();
        san.AddIpAddress(IPAddress.Loopback);
        san.AddDnsName("localhost");
        req.CertificateExtensions.Add(san.Build());

        DateTimeOffset now = DateTimeOffset.UtcNow;
        using var ephem = req.CreateSelfSigned(now.AddMinutes(-5), now.AddHours(2));
        byte[] pfx = ephem.Export(X509ContentType.Pfx, "interoppfx");
        using var cert = X509CertificateLoader.LoadPkcs12(pfx, "interoppfx", X509KeyStorageFlags.Exportable);
        string certHash = Convert.ToHexString(SHA256.HashData(cert.RawData)).ToLowerInvariant();

        var srvAuth = new SslServerAuthenticationOptions {
            ApplicationProtocols = new List<SslApplicationProtocol> { new SslApplicationProtocol(alpn) },
            ServerCertificate = cert,
            ClientCertificateRequired = false,
            EnabledSslProtocols = SslProtocols.Tls13
        };

        var lOpts = new QuicListenerOptions {
            ListenEndPoint = new IPEndPoint(IPAddress.Loopback, 0),
            ApplicationProtocols = new List<SslApplicationProtocol> { new SslApplicationProtocol(alpn) },
            ConnectionOptionsCallback = (conn, hello, ct) => ValueTask.FromResult(new QuicServerConnectionOptions {
                DefaultStreamErrorCode = 1,
                DefaultCloseErrorCode = 0,
                MaxInboundBidirectionalStreams = 128,
                IdleTimeout = TimeSpan.FromSeconds(15),
                ServerAuthenticationOptions = srvAuth
            })
        };

        var listener = QuicListener.ListenAsync(lOpts, cts.Token).AsTask().GetAwaiter().GetResult();
        try {
            Console.WriteLine("READY " + listener.LocalEndPoint.Port + " " + certHash);
            Console.Out.Flush();

            var conn = listener.AcceptConnectionAsync(cts.Token).AsTask().GetAwaiter().GetResult();
            int handled = 0;
            bool sawClose = false;
            try {
                while (true) {
                    QuicStream stream;
                    try {
                        stream = conn.AcceptInboundStreamAsync(cts.Token).AsTask().GetAwaiter().GetResult();
                    } catch (QuicException qex) when (qex.QuicError == QuicError.ConnectionAborted) {
                        if (qex.ApplicationErrorCode.HasValue && qex.ApplicationErrorCode.Value == expectedCloseCode) {
                            sawClose = true;
                        } else {
                            Console.Error.WriteLine("Unexpected close code: " + qex.ApplicationErrorCode);
                            return 5;
                        }
                        break;
                    }
                    using (stream) {
                        using var ms = new MemoryStream();
                        byte[] buf = new byte[4096];
                        while (true) {
                            int n = stream.ReadAsync(buf, 0, buf.Length, cts.Token).GetAwaiter().GetResult();
                            if (n == 0) break;
                            ms.Write(buf, 0, n);
                        }
                        byte[] echo = ms.ToArray();
                        stream.WriteAsync(echo, true, cts.Token).AsTask().GetAwaiter().GetResult();
                    }
                    handled++;
                }
                if (handled != streams) {
                    Console.Error.WriteLine("Expected " + streams + " streams, got " + handled);
                    return 6;
                }
                if (!sawClose) {
                    Console.Error.WriteLine("Did not observe expected close code " + expectedCloseCode);
                    return 7;
                }
                return 0;
            } finally {
                conn.DisposeAsync().AsTask().GetAwaiter().GetResult();
            }
        } finally {
            listener.DisposeAsync().AsTask().GetAwaiter().GetResult();
        }
    }
}
"@

Add-Type -TypeDefinition $csharp -ReferencedAssemblies $refs

if ($Mode -eq "client") {
    $rc = [MsQuicInteropPeer]::RunClient($Port, $Alpn, $Pin, $Streams, $CloseCode)
} else {
    $rc = [MsQuicInteropPeer]::RunServer($Alpn, $Streams, $ExpectedCloseCode)
}
exit $rc
