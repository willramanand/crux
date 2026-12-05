//! Closed-loop HTTP load generator shared by every server in ../run.py (client cost constant).
//!
//!   http_loadgen gencert <dir>
//!       writes <dir>/cert.pem + <dir>/key.pem (self-signed P-256, SAN localhost + 127.0.0.1)
//!   http_loadgen run --proto h1|h2|h3 --port P [--method GET|POST] [--path /plaintext]
//!       [--body BYTES] [--expect-len BYTES] [--conns N] [--streams M] [--threads T]
//!       [--warmup SECS] [--duration SECS] [--pipeline D] [--idle-conns K]
//!
//! `run` opens N connections; each carries M concurrent request loops (h1: M must be 1, no
//! pipelining). Every loop sends one request, reads the whole response, checks status 200 and
//! body length, records latency, repeats. Prints `MEASURE_START` / `MEASURE_END` lines (run.py
//! samples server CPU between them) and then one `RESULT k=v ...` line.
//! `--pipeline D` (h1, GET only): each connection writes D requests back to back, then reads the D
//! responses (raw HTTP/1.1, Content-Length framing); each request's latency = batch send to its
//! response. `--idle-conns K` (h1): before the load starts, opens K extra connections, completes
//! one request on each and keeps them open and silent until the end (idle keep-alive cost; run.py
//! reads the server's peak RSS). Prints `IDLE_READY ok=N` once they are up.
//! TLS certificate verification is disabled: loopback benchmark only.

use std::io::Write;
use std::net::SocketAddr;
use std::sync::atomic::{AtomicU64, AtomicU8, Ordering};
use std::sync::{Arc, Mutex};
use std::time::{Duration, Instant};

use bytes::{Buf, Bytes};
use http::{Method, Request};
use http_body_util::{BodyExt, Full};
use hyper_util::rt::{TokioExecutor, TokioIo};
use rustls::client::danger::{HandshakeSignatureValid, ServerCertVerified, ServerCertVerifier};
use rustls::pki_types::{CertificateDer, ServerName, UnixTime};
use rustls::DigitallySignedStruct;

const WARMUP: u8 = 0;
const MEASURE: u8 = 1;
const STOP: u8 = 2;

#[derive(Clone)]
struct Cfg {
    proto: String,
    port: u16,
    method: Method,
    path: String,
    body: Bytes,
    expect_len: Option<usize>,
    conns: usize,
    streams: usize,
    threads: usize,
    warmup: f64,
    duration: f64,
    pipeline: usize,
    idle_conns: usize,
}

struct Shared {
    phase: AtomicU8,
    errors: AtomicU64,
    reconnects: AtomicU64,
    bytes: AtomicU64,
    lats: Mutex<Vec<Vec<u64>>>,
}

type BoxErr = Box<dyn std::error::Error + Send + Sync>;

// ---------------------------------------------------------------- TLS (insecure, loopback only)

#[derive(Debug)]
struct NoVerify(Arc<rustls::crypto::CryptoProvider>);

impl ServerCertVerifier for NoVerify {
    fn verify_server_cert(
        &self,
        _end_entity: &CertificateDer<'_>,
        _intermediates: &[CertificateDer<'_>],
        _server_name: &ServerName<'_>,
        _ocsp: &[u8],
        _now: UnixTime,
    ) -> Result<ServerCertVerified, rustls::Error> {
        Ok(ServerCertVerified::assertion())
    }
    fn verify_tls12_signature(
        &self,
        message: &[u8],
        cert: &CertificateDer<'_>,
        dss: &DigitallySignedStruct,
    ) -> Result<HandshakeSignatureValid, rustls::Error> {
        rustls::crypto::verify_tls12_signature(message, cert, dss, &self.0.signature_verification_algorithms)
    }
    fn verify_tls13_signature(
        &self,
        message: &[u8],
        cert: &CertificateDer<'_>,
        dss: &DigitallySignedStruct,
    ) -> Result<HandshakeSignatureValid, rustls::Error> {
        rustls::crypto::verify_tls13_signature(message, cert, dss, &self.0.signature_verification_algorithms)
    }
    fn supported_verify_schemes(&self) -> Vec<rustls::SignatureScheme> {
        self.0.signature_verification_algorithms.supported_schemes()
    }
}

#[allow(deprecated)]
fn client_tls(alpn: &[u8]) -> rustls::ClientConfig {
    let provider = Arc::new(rustls::crypto::ring::default_provider());
    let mut cfg = rustls::ClientConfig::builder_with_provider(provider.clone())
        .with_protocol_versions(&[&rustls::version::TLS13])
        .unwrap()
        .dangerous()
        .with_custom_certificate_verifier(Arc::new(NoVerify(provider)))
        .with_no_client_auth();
    cfg.alpn_protocols = vec![alpn.to_vec()];
    cfg
}

// ---------------------------------------------------------------- request loop helpers

fn build_req(cfg: &Cfg, absolute: bool) -> Request<Full<Bytes>> {
    let uri = if absolute {
        format!("https://localhost:{}{}", cfg.port, cfg.path)
    } else {
        cfg.path.clone()
    };
    let mut b = Request::builder().method(cfg.method.clone()).uri(uri);
    if !absolute {
        b = b.header("host", format!("127.0.0.1:{}", cfg.port));
    }
    b.body(Full::new(cfg.body.clone())).unwrap()
}

/// Records one completed request; returns false when the loop should stop.
fn record(sh: &Shared, lats: &mut Vec<u64>, start: Instant, status: u16, len: usize, cfg: &Cfg) -> bool {
    let phase = sh.phase.load(Ordering::Relaxed);
    if phase == STOP {
        return false;
    }
    let ok = status == 200 && cfg.expect_len.map_or(true, |e| e == len);
    if phase == MEASURE {
        if ok {
            lats.push(start.elapsed().as_nanos() as u64);
            sh.bytes.fetch_add(len as u64, Ordering::Relaxed);
        } else {
            sh.errors.fetch_add(1, Ordering::Relaxed);
        }
    }
    true
}

fn note_error(sh: &Shared) {
    if sh.phase.load(Ordering::Relaxed) == MEASURE {
        sh.errors.fetch_add(1, Ordering::Relaxed);
    }
}

fn stopped(sh: &Shared) -> bool {
    sh.phase.load(Ordering::Relaxed) == STOP
}

fn finish_loop(sh: &Shared, lats: Vec<u64>) {
    sh.lats.lock().unwrap().push(lats);
}

// ---------------------------------------------------------------- HTTP/1.1

async fn h1_conn(cfg: Arc<Cfg>, sh: Arc<Shared>) {
    let addr = SocketAddr::from(([127, 0, 0, 1], cfg.port));
    let mut lats = Vec::with_capacity(1 << 16);
    let mut first = true;
    'outer: while !stopped(&sh) {
        if !first {
            sh.reconnects.fetch_add(1, Ordering::Relaxed);
        }
        first = false;
        let stream = match tokio::net::TcpStream::connect(addr).await {
            Ok(s) => s,
            Err(_) => {
                note_error(&sh);
                tokio::time::sleep(Duration::from_millis(5)).await;
                continue;
            }
        };
        let _ = stream.set_nodelay(true);
        let (mut sender, conn) = match hyper::client::conn::http1::handshake(TokioIo::new(stream)).await {
            Ok(p) => p,
            Err(_) => {
                note_error(&sh);
                continue;
            }
        };
        tokio::spawn(async move {
            let _ = conn.await;
        });
        loop {
            if stopped(&sh) {
                break 'outer;
            }
            if sender.ready().await.is_err() {
                continue 'outer;
            }
            let start = Instant::now();
            let resp = match sender.send_request(build_req(&cfg, false)).await {
                Ok(r) => r,
                Err(_) => {
                    note_error(&sh);
                    continue 'outer;
                }
            };
            let status = resp.status().as_u16();
            let len = match resp.into_body().collect().await {
                Ok(b) => b.to_bytes().len(),
                Err(_) => {
                    note_error(&sh);
                    continue 'outer;
                }
            };
            if !record(&sh, &mut lats, start, status, len, &cfg) {
                break 'outer;
            }
        }
    }
    finish_loop(&sh, lats);
}

// ---------------------------------------------------------------- HTTP/1.1 raw (pipelined, idle)

/// Parses one `HTTP/1.1` response head + Content-Length body at the front of `buf`.
/// Returns (status, body len, total bytes) or None when more bytes are needed.
fn parse_h1_response(buf: &[u8]) -> Result<Option<(u16, usize, usize)>, BoxErr> {
    let end = match buf.windows(4).position(|w| w == b"\r\n\r\n") {
        Some(e) => e,
        None => return Ok(None),
    };
    let head = std::str::from_utf8(&buf[..end])?;
    let mut lines = head.split("\r\n");
    let status_line = lines.next().ok_or("empty response")?;
    let status: u16 = status_line.split(' ').nth(1).ok_or("bad status line")?.parse()?;
    let mut clen: Option<usize> = None;
    for l in lines {
        if let Some((k, v)) = l.split_once(':') {
            if k.trim().eq_ignore_ascii_case("content-length") {
                clen = Some(v.trim().parse()?);
            } else if k.trim().eq_ignore_ascii_case("transfer-encoding") {
                return Err("pipelined row needs Content-Length responses".into());
            }
        }
    }
    let clen = clen.ok_or("response without Content-Length")?;
    let total = end + 4 + clen;
    if buf.len() < total {
        return Ok(None);
    }
    Ok(Some((status, clen, total)))
}

fn raw_request(cfg: &Cfg) -> Vec<u8> {
    format!(
        "{} {} HTTP/1.1\r\nhost: 127.0.0.1:{}\r\n\r\n",
        cfg.method, cfg.path, cfg.port
    )
    .into_bytes()
}

async fn h1_pipe_conn(cfg: Arc<Cfg>, sh: Arc<Shared>) {
    use tokio::io::{AsyncReadExt, AsyncWriteExt};
    let addr = SocketAddr::from(([127, 0, 0, 1], cfg.port));
    let one = raw_request(&cfg);
    let batch: Vec<u8> = one.iter().copied().cycle().take(one.len() * cfg.pipeline).collect();
    let mut lats = Vec::with_capacity(1 << 16);
    let mut first = true;
    let mut buf: Vec<u8> = Vec::with_capacity(64 * 1024);
    let mut rd = vec![0u8; 64 * 1024];
    'outer: while !stopped(&sh) {
        if !first {
            sh.reconnects.fetch_add(1, Ordering::Relaxed);
        }
        first = false;
        let mut stream = match tokio::net::TcpStream::connect(addr).await {
            Ok(s) => s,
            Err(_) => {
                note_error(&sh);
                tokio::time::sleep(Duration::from_millis(5)).await;
                continue;
            }
        };
        let _ = stream.set_nodelay(true);
        buf.clear();
        loop {
            if stopped(&sh) {
                break 'outer;
            }
            let start = Instant::now();
            if stream.write_all(&batch).await.is_err() {
                note_error(&sh);
                continue 'outer;
            }
            let mut done = 0usize;
            while done < cfg.pipeline {
                match parse_h1_response(&buf) {
                    Ok(Some((status, len, total))) => {
                        buf.drain(..total);
                        done += 1;
                        if !record(&sh, &mut lats, start, status, len, &cfg) {
                            break 'outer;
                        }
                        continue;
                    }
                    Ok(None) => {}
                    Err(_) => {
                        note_error(&sh);
                        continue 'outer;
                    }
                }
                match stream.read(&mut rd).await {
                    Ok(0) | Err(_) => {
                        note_error(&sh);
                        continue 'outer;
                    }
                    Ok(n) => buf.extend_from_slice(&rd[..n]),
                }
            }
        }
    }
    finish_loop(&sh, lats);
}

/// Opens one connection, completes one GET, returns the open (now idle) stream.
async fn idle_conn(cfg: Arc<Cfg>) -> Result<tokio::net::TcpStream, BoxErr> {
    use tokio::io::{AsyncReadExt, AsyncWriteExt};
    let addr = SocketAddr::from(([127, 0, 0, 1], cfg.port));
    let mut stream = tokio::net::TcpStream::connect(addr).await?;
    stream.set_nodelay(true)?;
    let req = format!("GET /plaintext HTTP/1.1\r\nhost: 127.0.0.1:{}\r\n\r\n", cfg.port);
    stream.write_all(req.as_bytes()).await?;
    let mut buf = Vec::new();
    let mut rd = [0u8; 4096];
    loop {
        if let Some((status, _, _)) = parse_h1_response(&buf)? {
            if status != 200 {
                return Err(format!("idle conn status {status}").into());
            }
            return Ok(stream);
        }
        let n = tokio::time::timeout(Duration::from_secs(10), stream.read(&mut rd)).await??;
        if n == 0 {
            return Err("idle conn closed".into());
        }
        buf.extend_from_slice(&rd[..n]);
    }
}

// ---------------------------------------------------------------- HTTP/2

async fn h2_stream_loop(
    cfg: Arc<Cfg>,
    sh: Arc<Shared>,
    mut sender: hyper::client::conn::http2::SendRequest<Full<Bytes>>,
) {
    let mut lats = Vec::with_capacity(1 << 16);
    while !stopped(&sh) {
        if sender.ready().await.is_err() {
            note_error(&sh);
            break;
        }
        let start = Instant::now();
        let resp = match sender.send_request(build_req(&cfg, true)).await {
            Ok(r) => r,
            Err(_) => {
                note_error(&sh);
                tokio::time::sleep(Duration::from_millis(1)).await;
                continue;
            }
        };
        let status = resp.status().as_u16();
        let len = match resp.into_body().collect().await {
            Ok(b) => b.to_bytes().len(),
            Err(_) => {
                note_error(&sh);
                continue;
            }
        };
        if !record(&sh, &mut lats, start, status, len, &cfg) {
            break;
        }
    }
    finish_loop(&sh, lats);
}

async fn h2_conn(cfg: Arc<Cfg>, sh: Arc<Shared>) -> Result<Vec<tokio::task::JoinHandle<()>>, BoxErr> {
    let addr = SocketAddr::from(([127, 0, 0, 1], cfg.port));
    let tcp = tokio::net::TcpStream::connect(addr).await?;
    tcp.set_nodelay(true)?;
    let connector = tokio_rustls::TlsConnector::from(Arc::new(client_tls(b"h2")));
    let tls = connector.connect(ServerName::try_from("localhost")?, tcp).await?;
    if tls.get_ref().1.alpn_protocol() != Some(b"h2") {
        return Err("server did not negotiate h2".into());
    }
    let (sender, conn) = hyper::client::conn::http2::Builder::new(TokioExecutor::new())
        .initial_stream_window_size(1 << 20)
        .initial_connection_window_size(1 << 22)
        .handshake(TokioIo::new(tls))
        .await?;
    tokio::spawn(async move {
        let _ = conn.await;
    });
    let mut tasks = Vec::new();
    for _ in 0..cfg.streams {
        tasks.push(tokio::spawn(h2_stream_loop(cfg.clone(), sh.clone(), sender.clone())));
    }
    Ok(tasks)
}

// ---------------------------------------------------------------- HTTP/3

type H3Send = h3::client::SendRequest<h3_quinn::OpenStreams, Bytes>;

async fn h3_once(cfg: &Cfg, send: &mut H3Send) -> Result<(u16, usize), BoxErr> {
    let req = Request::builder()
        .method(cfg.method.clone())
        .uri(format!("https://localhost:{}{}", cfg.port, cfg.path))
        .header("content-length", cfg.body.len())
        .body(())?;
    let mut stream = send.send_request(req).await?;
    if !cfg.body.is_empty() {
        stream.send_data(cfg.body.clone()).await?;
    }
    stream.finish().await?;
    let resp = stream.recv_response().await?;
    let mut len = 0usize;
    while let Some(chunk) = stream.recv_data().await? {
        len += chunk.remaining();
    }
    Ok((resp.status().as_u16(), len))
}

async fn h3_stream_loop(cfg: Arc<Cfg>, sh: Arc<Shared>, mut send: H3Send) {
    let mut lats = Vec::with_capacity(1 << 16);
    let mut consecutive_err = 0u32;
    while !stopped(&sh) {
        let start = Instant::now();
        match h3_once(&cfg, &mut send).await {
            Ok((status, len)) => {
                consecutive_err = 0;
                if !record(&sh, &mut lats, start, status, len, &cfg) {
                    break;
                }
            }
            Err(_) => {
                note_error(&sh);
                consecutive_err += 1;
                if consecutive_err > 1000 {
                    break;
                }
                tokio::time::sleep(Duration::from_millis(1)).await;
            }
        }
    }
    finish_loop(&sh, lats);
}

async fn h3_conn(cfg: Arc<Cfg>, sh: Arc<Shared>) -> Result<Vec<tokio::task::JoinHandle<()>>, BoxErr> {
    let qcfg = quinn::crypto::rustls::QuicClientConfig::try_from(client_tls(b"h3"))?;
    let mut ccfg = quinn::ClientConfig::new(Arc::new(qcfg));
    let mut transport = quinn::TransportConfig::default();
    transport.max_idle_timeout(Some(Duration::from_secs(60).try_into()?));
    ccfg.transport_config(Arc::new(transport));
    let mut endpoint = quinn::Endpoint::client("127.0.0.1:0".parse()?)?;
    endpoint.set_default_client_config(ccfg);
    let addr = SocketAddr::from(([127, 0, 0, 1], cfg.port));
    let conn = endpoint.connect(addr, "localhost")?.await?;
    let (mut driver, send) = h3::client::new(h3_quinn::Connection::new(conn)).await?;
    tokio::spawn(async move {
        let _keep = endpoint;
        let _ = std::future::poll_fn(|cx| driver.poll_close(cx)).await;
    });
    let mut tasks = Vec::new();
    for _ in 0..cfg.streams {
        tasks.push(tokio::spawn(h3_stream_loop(cfg.clone(), sh.clone(), send.clone())));
    }
    Ok(tasks)
}

// ---------------------------------------------------------------- driver

fn percentile(sorted: &[u64], q: f64) -> u64 {
    if sorted.is_empty() {
        return 0;
    }
    let idx = ((q * sorted.len() as f64).ceil() as usize).saturating_sub(1).min(sorted.len() - 1);
    sorted[idx]
}

fn say(line: &str) {
    let mut out = std::io::stdout();
    let _ = writeln!(out, "{line}");
    let _ = out.flush();
}

async fn run(cfg: Cfg) -> Result<(), BoxErr> {
    let cfg = Arc::new(cfg);
    let sh = Arc::new(Shared {
        phase: AtomicU8::new(WARMUP),
        errors: AtomicU64::new(0),
        reconnects: AtomicU64::new(0),
        bytes: AtomicU64::new(0),
        lats: Mutex::new(Vec::new()),
    });
    let mut tasks = Vec::new();
    // Idle keep-alive connections first (opened in waves of 256 so the server's accept backlog keeps up).
    let mut idle: Vec<tokio::net::TcpStream> = Vec::new();
    if cfg.idle_conns > 0 {
        if cfg.proto != "h1" {
            return Err("--idle-conns is h1 only".into());
        }
        let mut left = cfg.idle_conns;
        while left > 0 {
            let wave = left.min(256);
            left -= wave;
            let hs: Vec<_> = (0..wave).map(|_| tokio::spawn(idle_conn(cfg.clone()))).collect();
            for h in hs {
                if let Ok(Ok(s)) = h.await {
                    idle.push(s);
                }
            }
        }
        say(&format!("IDLE_READY ok={}", idle.len()));
    }
    match cfg.proto.as_str() {
        "h1" => {
            if cfg.streams != 1 {
                return Err("h1 has no multiplexing: use --streams 1 (scale --conns instead)".into());
            }
            for _ in 0..cfg.conns {
                if cfg.pipeline > 1 {
                    tasks.push(tokio::spawn(h1_pipe_conn(cfg.clone(), sh.clone())));
                } else {
                    tasks.push(tokio::spawn(h1_conn(cfg.clone(), sh.clone())));
                }
            }
        }
        "h2" => {
            for _ in 0..cfg.conns {
                tasks.extend(h2_conn(cfg.clone(), sh.clone()).await?);
            }
        }
        "h3" => {
            for _ in 0..cfg.conns {
                tasks.extend(h3_conn(cfg.clone(), sh.clone()).await?);
            }
        }
        other => return Err(format!("unknown proto {other}").into()),
    }
    tokio::time::sleep(Duration::from_secs_f64(cfg.warmup)).await;
    say("MEASURE_START");
    let t0 = Instant::now();
    sh.phase.store(MEASURE, Ordering::SeqCst);
    tokio::time::sleep(Duration::from_secs_f64(cfg.duration)).await;
    sh.phase.store(STOP, Ordering::SeqCst);
    let wall = t0.elapsed();
    say("MEASURE_END");
    // Bounded drain: in-flight requests finish or are abandoned after 5 s.
    let drain = async {
        for t in tasks {
            let _ = t.await;
        }
    };
    let drained = tokio::time::timeout(Duration::from_secs(5), drain).await.is_ok();
    let mut all: Vec<u64> = Vec::new();
    for v in sh.lats.lock().unwrap().drain(..) {
        all.extend(v);
    }
    all.sort_unstable();
    let reqs = all.len() as u64;
    let secs = wall.as_secs_f64();
    say(&format!(
        "RESULT reqs={} errors={} reconnects={} rps={:.1} p50_us={:.1} p99_us={:.1} p999_us={:.1} max_us={:.1} mib_s={:.2} wall_s={:.3} drained={} idle_ok={}",
        reqs,
        sh.errors.load(Ordering::Relaxed),
        sh.reconnects.load(Ordering::Relaxed),
        reqs as f64 / secs,
        percentile(&all, 0.50) as f64 / 1000.0,
        percentile(&all, 0.99) as f64 / 1000.0,
        percentile(&all, 0.999) as f64 / 1000.0,
        all.last().copied().unwrap_or(0) as f64 / 1000.0,
        sh.bytes.load(Ordering::Relaxed) as f64 / 1048576.0 / secs,
        secs,
        drained as u8,
        idle.len(),
    ));
    drop(idle);
    Ok(())
}

fn gencert(dir: &str) -> Result<(), BoxErr> {
    let key = rcgen::KeyPair::generate_for(&rcgen::PKCS_ECDSA_P256_SHA256)?;
    let params = rcgen::CertificateParams::new(vec!["localhost".to_string(), "127.0.0.1".to_string()])?;
    let cert = params.self_signed(&key)?;
    std::fs::create_dir_all(dir)?;
    std::fs::write(format!("{dir}/cert.pem"), cert.pem())?;
    std::fs::write(format!("{dir}/key.pem"), key.serialize_pem())?;
    Ok(())
}

fn parse_args(args: &[String]) -> Result<Cfg, BoxErr> {
    let mut cfg = Cfg {
        proto: "h1".into(),
        port: 0,
        method: Method::GET,
        path: "/plaintext".into(),
        body: Bytes::new(),
        expect_len: None,
        conns: 16,
        streams: 1,
        threads: 4,
        warmup: 1.0,
        duration: 10.0,
        pipeline: 1,
        idle_conns: 0,
    };
    let mut i = 0;
    while i < args.len() {
        let v = args.get(i + 1).ok_or_else(|| format!("missing value for {}", args[i]))?;
        match args[i].as_str() {
            "--proto" => cfg.proto = v.clone(),
            "--port" => cfg.port = v.parse()?,
            "--method" => cfg.method = Method::from_bytes(v.as_bytes())?,
            "--path" => cfg.path = v.clone(),
            "--body" => {
                let n: usize = v.parse()?;
                cfg.body = Bytes::from((0..n).map(|k| (k * 31 + 7) as u8).collect::<Vec<u8>>());
            }
            "--expect-len" => cfg.expect_len = Some(v.parse()?),
            "--conns" => cfg.conns = v.parse()?,
            "--streams" => cfg.streams = v.parse()?,
            "--threads" => cfg.threads = v.parse()?,
            "--warmup" => cfg.warmup = v.parse()?,
            "--duration" => cfg.duration = v.parse()?,
            "--pipeline" => cfg.pipeline = v.parse::<usize>()?.max(1),
            "--idle-conns" => cfg.idle_conns = v.parse()?,
            other => return Err(format!("unknown flag {other}").into()),
        }
        i += 2;
    }
    if cfg.port == 0 {
        return Err("--port required".into());
    }
    if cfg.pipeline > 1 && (cfg.proto != "h1" || !cfg.body.is_empty()) {
        return Err("--pipeline is h1 GET only".into());
    }
    Ok(cfg)
}

fn main() {
    let args: Vec<String> = std::env::args().collect();
    let res = match args.get(1).map(String::as_str) {
        Some("gencert") => gencert(args.get(2).map(String::as_str).unwrap_or(".")),
        Some("run") => parse_args(&args[2..]).and_then(|cfg| {
            let rt = tokio::runtime::Builder::new_multi_thread()
                .worker_threads(cfg.threads.max(1))
                .enable_all()
                .build()?;
            rt.block_on(run(cfg))
        }),
        _ => Err("usage: http_loadgen gencert <dir> | run --proto h1|h2|h3 --port P ...".into()),
    };
    if let Err(e) = res {
        eprintln!("http_loadgen: {e}");
        std::process::exit(1);
    }
}
