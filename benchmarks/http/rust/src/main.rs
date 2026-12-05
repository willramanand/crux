//! HTTP bench server twin (Rust): same routes as ../../crux/server.cx and ../../go/server.go.
//!   http_bench_rust <h1|h2|h3> <cert.pem> <key.pem> [threads]
//! h1 = plaintext HTTP/1.1 (hyper), h2 = HTTP/2 over TLS ALPN "h2" (hyper + tokio-rustls),
//! h3 = HTTP/3 over QUIC (quinn + h3). Binds 127.0.0.1:0, prints "READY <port>", serves until killed.
//! `threads` pins the tokio worker count (run.py passes the same number as Go's GOMAXPROCS).

use std::convert::Infallible;
use std::io::Write;
use std::net::SocketAddr;
use std::sync::Arc;

use bytes::{Buf, Bytes, BytesMut};
use http::{Method, Request, Response, StatusCode};
use http_body_util::{BodyExt, Full};
use hyper::body::Incoming;
use hyper::service::service_fn;
use hyper_util::rt::{TokioExecutor, TokioIo};
use serde::Serialize;
use tokio::net::TcpListener;

#[derive(Serialize)]
struct Message {
    message: &'static str,
}

/// One routing table for every protocol: (status, content type, body).
fn route(method: &Method, path: &str, body: Bytes) -> (StatusCode, &'static str, Bytes) {
    match (method, path) {
        (&Method::GET, "/plaintext") | (&Method::GET, "/slow") => {
            (StatusCode::OK, "text/plain; charset=utf-8", Bytes::from_static(b"Hello, World!"))
        }
        (&Method::GET, "/json") => {
            let v = serde_json::to_vec(&Message { message: "Hello, World!" }).unwrap();
            (StatusCode::OK, "application/json; charset=utf-8", Bytes::from(v))
        }
        (&Method::POST, "/echo") => (StatusCode::OK, "application/octet-stream", body),
        _ => (StatusCode::NOT_FOUND, "text/plain; charset=utf-8", Bytes::from_static(b"not found")),
    }
}

/// `GET /slow`: waits 50 ms before answering (blocking-handler row, run.py `slow50ms`).
async fn slow_wait(path: &str) {
    if path == "/slow" {
        tokio::time::sleep(std::time::Duration::from_millis(50)).await;
    }
}

async fn hyper_handle(req: Request<Incoming>) -> Result<Response<Full<Bytes>>, Infallible> {
    let (parts, body) = req.into_parts();
    let body = match body.collect().await {
        Ok(c) => c.to_bytes(),
        Err(_) => Bytes::new(),
    };
    slow_wait(parts.uri.path()).await;
    let (status, ctype, out) = route(&parts.method, parts.uri.path(), body);
    let resp = Response::builder()
        .status(status)
        .header("content-type", ctype)
        .body(Full::new(out))
        .unwrap();
    Ok(resp)
}

fn load_pem(cert: &str, key: &str) -> (Vec<rustls::pki_types::CertificateDer<'static>>, rustls::pki_types::PrivateKeyDer<'static>) {
    let certs = rustls_pemfile::certs(&mut std::io::BufReader::new(std::fs::File::open(cert).expect("cert")))
        .collect::<Result<Vec<_>, _>>()
        .expect("cert pem");
    let key = rustls_pemfile::private_key(&mut std::io::BufReader::new(std::fs::File::open(key).expect("key")))
        .expect("key pem")
        .expect("no key");
    (certs, key)
}

// ring provider (no PQ hybrid KEX): avoids building aws-lc-sys; handshake cost is amortised by keep-alive.
#[allow(deprecated)]
fn tls_config(cert: &str, key: &str, alpn: &[u8]) -> rustls::ServerConfig {
    let (certs, key) = load_pem(cert, key);
    let mut cfg = rustls::ServerConfig::builder_with_provider(Arc::new(rustls::crypto::ring::default_provider()))
        .with_safe_default_protocol_versions()
        .unwrap()
        .with_no_client_auth()
        .with_single_cert(certs, key)
        .expect("tls config");
    cfg.alpn_protocols = vec![alpn.to_vec()];
    cfg
}

fn ready(port: u16) {
    let mut out = std::io::stdout();
    writeln!(out, "READY {port}").unwrap();
    out.flush().unwrap();
}

async fn serve_h1() {
    let listener = TcpListener::bind("127.0.0.1:0").await.unwrap();
    ready(listener.local_addr().unwrap().port());
    loop {
        let Ok((stream, _)) = listener.accept().await else { continue };
        let _ = stream.set_nodelay(true);
        tokio::spawn(async move {
            let _ = hyper::server::conn::http1::Builder::new()
                .keep_alive(true)
                .serve_connection(TokioIo::new(stream), service_fn(hyper_handle))
                .await;
        });
    }
}

async fn serve_h2(cert: String, key: String) {
    let acceptor = tokio_rustls::TlsAcceptor::from(Arc::new(tls_config(&cert, &key, b"h2")));
    let listener = TcpListener::bind("127.0.0.1:0").await.unwrap();
    ready(listener.local_addr().unwrap().port());
    loop {
        let Ok((stream, _)) = listener.accept().await else { continue };
        let _ = stream.set_nodelay(true);
        let acceptor = acceptor.clone();
        tokio::spawn(async move {
            let Ok(tls) = acceptor.accept(stream).await else { return };
            // Receive windows pinned to the RFC 9113 default (65535), the value nghttp2 uses in
            // the Crux server (not configurable there) and Go is set to as well; see README.
            let _ = hyper::server::conn::http2::Builder::new(TokioExecutor::new())
                .initial_stream_window_size(65535)
                .initial_connection_window_size(65535)
                .serve_connection(TokioIo::new(tls), service_fn(hyper_handle))
                .await;
        });
    }
}

async fn h3_request<S>(req: Request<()>, mut stream: h3::server::RequestStream<S, Bytes>)
where
    S: h3::quic::BidiStream<Bytes>,
{
    let mut body = BytesMut::new();
    loop {
        match stream.recv_data().await {
            Ok(Some(mut chunk)) => {
                while chunk.has_remaining() {
                    let c = chunk.chunk();
                    body.extend_from_slice(c);
                    let n = c.len();
                    chunk.advance(n);
                }
            }
            Ok(None) => break,
            Err(_) => return,
        }
    }
    slow_wait(req.uri().path()).await;
    let (status, ctype, out) = route(req.method(), req.uri().path(), body.freeze());
    let resp = Response::builder()
        .status(status)
        .header("content-type", ctype)
        .header("content-length", out.len())
        .body(())
        .unwrap();
    if stream.send_response(resp).await.is_err() {
        return;
    }
    if !out.is_empty() && stream.send_data(out).await.is_err() {
        return;
    }
    let _ = stream.finish().await;
}

async fn serve_h3(cert: String, key: String) {
    let tls = tls_config(&cert, &key, b"h3");
    let qcfg = quinn::crypto::rustls::QuicServerConfig::try_from(tls).expect("quic tls");
    let mut scfg = quinn::ServerConfig::with_crypto(Arc::new(qcfg));
    let mut transport = quinn::TransportConfig::default();
    transport.max_concurrent_bidi_streams(1024u32.into());
    transport.max_idle_timeout(Some(std::time::Duration::from_secs(60).try_into().unwrap()));
    scfg.transport_config(Arc::new(transport));
    let addr: SocketAddr = "127.0.0.1:0".parse().unwrap();
    let endpoint = quinn::Endpoint::server(scfg, addr).expect("quic bind");
    ready(endpoint.local_addr().unwrap().port());
    while let Some(incoming) = endpoint.accept().await {
        tokio::spawn(async move {
            let Ok(conn) = incoming.await else { return };
            let Ok(mut h3c) = h3::server::Connection::<_, Bytes>::new(h3_quinn::Connection::new(conn)).await else {
                return;
            };
            loop {
                match h3c.accept().await {
                    Ok(Some(resolver)) => {
                        tokio::spawn(async move {
                            if let Ok((req, stream)) = resolver.resolve_request().await {
                                h3_request(req, stream).await;
                            }
                        });
                    }
                    _ => break,
                }
            }
        });
    }
}

fn main() {
    let args: Vec<String> = std::env::args().collect();
    if args.len() < 4 {
        eprintln!("usage: http_bench_rust <h1|h2|h3> <cert.pem> <key.pem> [threads]");
        std::process::exit(2);
    }
    let threads: usize = args.get(4).and_then(|s| s.parse().ok()).unwrap_or(4);
    let rt = tokio::runtime::Builder::new_multi_thread()
        .worker_threads(threads)
        .enable_all()
        .build()
        .unwrap();
    let (cert, key) = (args[2].clone(), args[3].clone());
    rt.block_on(async move {
        match args[1].as_str() {
            "h1" => serve_h1().await,
            "h2" => serve_h2(cert, key).await,
            "h3" => serve_h3(cert, key).await,
            _ => std::process::exit(6),
        }
    });
}
