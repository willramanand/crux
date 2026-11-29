param(
    [Parameter(Mandatory=$true)][ValidateSet("bulk-server", "bulk-client", "mixed-server", "mixed-client")][string]$Mode,
    [int]$Port = 0,
    [string]$Pin = "",
    [long]$Mib = 1024,
    [int]$Clients = 32,
    [long]$ChunkMib = 16
)

$ErrorActionPreference = "Stop"

$refs = @(
    "System.Console",
    "System.ComponentModel.Primitives",
    "System.Diagnostics.Process",
    "System.Net.Quic",
    "System.Net.Security",
    "System.Security.Cryptography",
    "System.Net.Primitives",
    "System.Collections",
    "System.Threading"
)

$csharp = @"
using System;
using System.Collections.Generic;
using System.Diagnostics;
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

public static class MsQuicBench {
    private static X509Certificate2 MakeCert(out string certHash) {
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
        var now = DateTimeOffset.UtcNow;
        using var ephem = req.CreateSelfSigned(now.AddMinutes(-5), now.AddHours(2));
        byte[] pfx = ephem.Export(X509ContentType.Pfx, "benchpfx");
        var cert = X509CertificateLoader.LoadPkcs12(pfx, "benchpfx", X509KeyStorageFlags.Exportable);
        certHash = Convert.ToHexString(SHA256.HashData(cert.RawData)).ToLowerInvariant();
        return cert;
    }

    public static int RunBulkServer(long mib) {
        using var cts = new CancellationTokenSource(TimeSpan.FromSeconds(120));
        using var cert = MakeCert(out string certHash);
        var srvAuth = new SslServerAuthenticationOptions {
            ApplicationProtocols = new List<SslApplicationProtocol> { new SslApplicationProtocol("mbench-bulk") },
            ServerCertificate = cert,
            ClientCertificateRequired = false,
            EnabledSslProtocols = SslProtocols.Tls13
        };
        var lOpts = new QuicListenerOptions {
            ListenEndPoint = new IPEndPoint(IPAddress.Loopback, 0),
            ApplicationProtocols = new List<SslApplicationProtocol> { new SslApplicationProtocol("mbench-bulk") },
            ConnectionOptionsCallback = (c, h, ct) => ValueTask.FromResult(new QuicServerConnectionOptions {
                DefaultStreamErrorCode = 1,
                DefaultCloseErrorCode = 0,
                MaxInboundBidirectionalStreams = 16,
                IdleTimeout = TimeSpan.FromSeconds(30),
                ServerAuthenticationOptions = srvAuth
            })
        };
        var listener = QuicListener.ListenAsync(lOpts, cts.Token).AsTask().GetAwaiter().GetResult();
        try {
            Console.WriteLine("READY " + listener.LocalEndPoint.Port + " " + certHash);
            Console.Out.Flush();
            var conn = listener.AcceptConnectionAsync(cts.Token).AsTask().GetAwaiter().GetResult();
            var sw = Stopwatch.StartNew();
            var startCpu = Process.GetCurrentProcess().TotalProcessorTime;
            long total = 0;
            try {
                using var stream = conn.AcceptInboundStreamAsync(cts.Token).AsTask().GetAwaiter().GetResult();
                byte[] buf = new byte[65536];
                while (true) {
                    int n = stream.ReadAsync(buf, 0, buf.Length, cts.Token).GetAwaiter().GetResult();
                    if (n == 0) break;
                    total += n;
                }
                stream.WriteAsync(Encoding.ASCII.GetBytes("DONE"), true, cts.Token).AsTask().GetAwaiter().GetResult();
                try { conn.AcceptInboundStreamAsync(cts.Token).AsTask().GetAwaiter().GetResult(); }
                catch (QuicException qex) when (qex.QuicError == QuicError.ConnectionAborted) { }
            } finally {
                conn.DisposeAsync().AsTask().GetAwaiter().GetResult();
            }
            var endCpu = Process.GetCurrentProcess().TotalProcessorTime;
            sw.Stop();
            long wallNs = (long)(sw.Elapsed.TotalSeconds * 1e9);
            long cpuNs = (long)((endCpu - startCpu).TotalSeconds * 1e9);
            Console.WriteLine($"RESULT bytes={total} wall_ns={wallNs} cpu_ns={cpuNs}");
            return total >= mib * 1048576L ? 0 : 12;
        } finally {
            listener.DisposeAsync().AsTask().GetAwaiter().GetResult();
        }
    }

    public static int RunBulkClient(int port, string pinHex, long mib) {
        using var cts = new CancellationTokenSource(TimeSpan.FromSeconds(120));
        string expected = pinHex.Trim().ToLowerInvariant();
        var auth = new SslClientAuthenticationOptions {
            ApplicationProtocols = new List<SslApplicationProtocol> { new SslApplicationProtocol("mbench-bulk") },
            TargetHost = "127.0.0.1",
            RemoteCertificateValidationCallback = (s, c, ch, err) =>
                c != null && Convert.ToHexString(SHA256.HashData(c.GetRawCertData())).ToLowerInvariant() == expected
        };
        var opts = new QuicClientConnectionOptions {
            RemoteEndPoint = new IPEndPoint(IPAddress.Loopback, port),
            DefaultStreamErrorCode = 1,
            DefaultCloseErrorCode = 0,
            IdleTimeout = TimeSpan.FromSeconds(30),
            ClientAuthenticationOptions = auth
        };
        var conn = QuicConnection.ConnectAsync(opts, cts.Token).AsTask().GetAwaiter().GetResult();
        try {
            var sw = Stopwatch.StartNew();
            using var stream = conn.OpenOutboundStreamAsync(QuicStreamType.Bidirectional, cts.Token).AsTask().GetAwaiter().GetResult();
            byte[] payload = new byte[1048576];
            for (int i = 0; i < payload.Length; i++) payload[i] = (byte)(i * 13 + 7);
            for (long c = 0; c < mib; c++) {
                stream.WriteAsync(payload, c + 1 == mib, cts.Token).AsTask().GetAwaiter().GetResult();
            }
            byte[] done = new byte[16];
            while (stream.ReadAsync(done, 0, done.Length, cts.Token).GetAwaiter().GetResult() > 0) { }
            sw.Stop();
            conn.CloseAsync(0, cts.Token).AsTask().GetAwaiter().GetResult();
            Console.WriteLine($"CLIENT bytes={mib * 1048576L} wall_ns={(long)(sw.Elapsed.TotalSeconds * 1e9)} p99_us=0 dgrams=0");
            return 0;
        } finally {
            conn.DisposeAsync().AsTask().GetAwaiter().GetResult();
        }
    }

    public static int RunMixedServer(int clients, long chunkMib) {
        using var cts = new CancellationTokenSource(TimeSpan.FromSeconds(120));
        using var cert = MakeCert(out string certHash);
        var srvAuth = new SslServerAuthenticationOptions {
            ApplicationProtocols = new List<SslApplicationProtocol> { new SslApplicationProtocol("mbench-mix") },
            ServerCertificate = cert,
            ClientCertificateRequired = false,
            EnabledSslProtocols = SslProtocols.Tls13
        };
        var lOpts = new QuicListenerOptions {
            ListenEndPoint = new IPEndPoint(IPAddress.Loopback, 0),
            ApplicationProtocols = new List<SslApplicationProtocol> { new SslApplicationProtocol("mbench-mix") },
            ConnectionOptionsCallback = (c, h, ct) => ValueTask.FromResult(new QuicServerConnectionOptions {
                DefaultStreamErrorCode = 1,
                DefaultCloseErrorCode = 0,
                MaxInboundBidirectionalStreams = 16,
                IdleTimeout = TimeSpan.FromSeconds(30),
                ServerAuthenticationOptions = srvAuth
            })
        };
        var listener = QuicListener.ListenAsync(lOpts, cts.Token).AsTask().GetAwaiter().GetResult();
        try {
            Console.WriteLine("READY " + listener.LocalEndPoint.Port + " " + certHash);
            Console.Out.Flush();
            Stopwatch sw = null;
            TimeSpan startCpu = TimeSpan.Zero;
            long totalBytes = 0;
            var tasks = new List<Task>(clients);
            for (int i = 0; i < clients; i++) {
                var conn = listener.AcceptConnectionAsync(cts.Token).AsTask().GetAwaiter().GetResult();
                if (sw == null) {
                    sw = Stopwatch.StartNew();
                    startCpu = Process.GetCurrentProcess().TotalProcessorTime;
                }
                tasks.Add(Task.Run(async () => {
                    try {
                        using var stream = await conn.AcceptInboundStreamAsync(cts.Token);
                        byte[] buf = new byte[65536];
                        long localTotal = 0;
                        while (true) {
                            int n = await stream.ReadAsync(buf, 0, buf.Length, cts.Token);
                            if (n == 0) break;
                            localTotal += n;
                        }
                        Interlocked.Add(ref totalBytes, localTotal);
                        await stream.WriteAsync(Encoding.ASCII.GetBytes("DONE"), true, cts.Token);
                        try { await conn.AcceptInboundStreamAsync(cts.Token); }
                        catch (QuicException qex) when (qex.QuicError == QuicError.ConnectionAborted) { }
                    } finally {
                        await conn.DisposeAsync();
                    }
                }));
            }
            Task.WaitAll(tasks.ToArray(), cts.Token);
            var endCpu = Process.GetCurrentProcess().TotalProcessorTime;
            sw.Stop();
            long wallNs = (long)(sw.Elapsed.TotalSeconds * 1e9);
            long cpuNs = (long)((endCpu - startCpu).TotalSeconds * 1e9);
            Console.WriteLine($"RESULT bytes={totalBytes} wall_ns={wallNs} cpu_ns={cpuNs}");
            return totalBytes >= clients * chunkMib * 1048576L ? 0 : 13;
        } finally {
            listener.DisposeAsync().AsTask().GetAwaiter().GetResult();
        }
    }

    public static int RunMixedClient(int port, string pinHex, int clients, long chunkMib) {
        using var cts = new CancellationTokenSource(TimeSpan.FromSeconds(120));
        string expected = pinHex.Trim().ToLowerInvariant();
        var sw = Stopwatch.StartNew();
        var tasks = new List<Task>(clients);
        for (int i = 0; i < clients; i++) {
            tasks.Add(Task.Run(async () => {
                var auth = new SslClientAuthenticationOptions {
                    ApplicationProtocols = new List<SslApplicationProtocol> { new SslApplicationProtocol("mbench-mix") },
                    TargetHost = "127.0.0.1",
                    RemoteCertificateValidationCallback = (s, c, ch, err) =>
                        c != null && Convert.ToHexString(SHA256.HashData(c.GetRawCertData())).ToLowerInvariant() == expected
                };
                var opts = new QuicClientConnectionOptions {
                    RemoteEndPoint = new IPEndPoint(IPAddress.Loopback, port),
                    DefaultStreamErrorCode = 1,
                    DefaultCloseErrorCode = 0,
                    IdleTimeout = TimeSpan.FromSeconds(30),
                    ClientAuthenticationOptions = auth
                };
                var conn = await QuicConnection.ConnectAsync(opts, cts.Token);
                try {
                    using var stream = await conn.OpenOutboundStreamAsync(QuicStreamType.Bidirectional, cts.Token);
                    byte[] payload = new byte[1048576];
                    for (long c = 0; c < chunkMib; c++) {
                        await stream.WriteAsync(payload, c + 1 == chunkMib, cts.Token);
                    }
                    byte[] done = new byte[16];
                    while (await stream.ReadAsync(done, 0, done.Length, cts.Token) > 0) { }
                    await conn.CloseAsync(0, cts.Token);
                } finally {
                    await conn.DisposeAsync();
                }
            }));
        }
        Task.WaitAll(tasks.ToArray(), cts.Token);
        sw.Stop();
        Console.WriteLine($"CLIENT bytes={clients * chunkMib * 1048576L} wall_ns={(long)(sw.Elapsed.TotalSeconds * 1e9)} p99_us=0 dgrams=0");
        return 0;
    }
}
"@

Add-Type -TypeDefinition $csharp -ReferencedAssemblies $refs

switch ($Mode) {
    "bulk-server"  { exit ([MsQuicBench]::RunBulkServer($Mib)) }
    "bulk-client"  { exit ([MsQuicBench]::RunBulkClient($Port, $Pin, $Mib)) }
    "mixed-server" { exit ([MsQuicBench]::RunMixedServer($Clients, $ChunkMib)) }
    "mixed-client" { exit ([MsQuicBench]::RunMixedClient($Port, $Pin, $Clients, $ChunkMib)) }
}
