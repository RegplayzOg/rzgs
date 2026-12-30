use rustls::client::danger::{HandshakeSignatureValid, ServerCertVerified, ServerCertVerifier};
use rustls::crypto::{CryptoProvider, verify_tls12_signature, verify_tls13_signature};
use rustls::pki_types::{CertificateDer, IpAddr, ServerName, UnixTime};
use rustls::{ClientConfig, ClientConnection, DigitallySignedStruct, SignatureScheme, StreamOwned};
use sha2::{Digest, Sha256};
use std::io::{ErrorKind, Read, Write};
use std::net::{SocketAddr, TcpStream, ToSocketAddrs};
use std::sync::{Arc, Mutex};
use std::time::Duration;

pub type Fingerprint = [u8; 32];

const LARGEST_REPLY: usize = 64 * 1024 * 1024;

#[derive(Clone, Debug, PartialEq)]
pub enum Fault {
    Unreachable,
    IdentityChanged(Fingerprint),
    Silent,
    Broken(String),
}

#[derive(Debug)]
pub struct Reply {
    pub status: u16,
    pub headers: Vec<(String, String)>,
    pub body: Vec<u8>,
}

impl Reply {
    pub fn header(&self, name: &str) -> Option<&str> {
        self.headers
            .iter()
            .find(|(key, _)| key.eq_ignore_ascii_case(name))
            .map(|(_, value)| value.as_str())
    }
}

#[derive(Debug)]
struct Pinned {
    expected: Option<Fingerprint>,
    seen: Mutex<Option<Fingerprint>>,
    provider: Arc<CryptoProvider>,
}

impl ServerCertVerifier for Pinned {
    fn verify_server_cert(
        &self,
        certificate: &CertificateDer<'_>,
        _: &[CertificateDer<'_>],
        _: &ServerName<'_>,
        _: &[u8],
        _: UnixTime,
    ) -> Result<ServerCertVerified, rustls::Error> {
        let found: Fingerprint = Sha256::digest(certificate.as_ref()).into();
        *self.seen.lock().unwrap() = Some(found);
        match self.expected {
            Some(expected) if expected != found => Err(rustls::Error::General("identity".into())),
            _ => Ok(ServerCertVerified::assertion()),
        }
    }

    fn verify_tls12_signature(
        &self,
        message: &[u8],
        certificate: &CertificateDer<'_>,
        signature: &DigitallySignedStruct,
    ) -> Result<HandshakeSignatureValid, rustls::Error> {
        verify_tls12_signature(
            message,
            certificate,
            signature,
            &self.provider.signature_verification_algorithms,
        )
    }

    fn verify_tls13_signature(
        &self,
        message: &[u8],
        certificate: &CertificateDer<'_>,
        signature: &DigitallySignedStruct,
    ) -> Result<HandshakeSignatureValid, rustls::Error> {
        verify_tls13_signature(
            message,
            certificate,
            signature,
            &self.provider.signature_verification_algorithms,
        )
    }

    fn supported_verify_schemes(&self) -> Vec<SignatureScheme> {
        self.provider
            .signature_verification_algorithms
            .supported_schemes()
    }
}

#[derive(Clone, Debug, PartialEq)]
pub struct Address {
    pub host: String,
    pub port: u16,
}

impl Address {
    pub fn parse(text: &str) -> Option<Self> {
        let text = text.trim();
        let text = text
            .strip_prefix("https://")
            .or_else(|| text.strip_prefix("http://"))
            .unwrap_or(text);
        let text = text.split('/').next().unwrap_or_default();
        if text.is_empty() || text.contains(char::is_whitespace) || text.contains('@') {
            return None;
        }
        if let Some(rest) = text.strip_prefix('[') {
            let (host, tail) = rest.split_once(']')?;
            let port = match tail.strip_prefix(':') {
                Some(port) => port.parse().ok()?,
                None if tail.is_empty() => 47990,
                None => return None,
            };
            return Some(Self {
                host: host.to_owned(),
                port,
            });
        }
        if text.matches(':').count() > 1 {
            return Some(Self {
                host: text.to_owned(),
                port: 47990,
            });
        }
        match text.split_once(':') {
            Some((host, port)) if !host.is_empty() => Some(Self {
                host: host.to_owned(),
                port: port.parse().ok()?,
            }),
            Some(_) => None,
            None => Some(Self {
                host: text.to_owned(),
                port: 47990,
            }),
        }
    }

    pub fn is_local(&self) -> bool {
        matches!(self.host.as_str(), "localhost" | "127.0.0.1" | "::1")
    }

    fn sockets(&self) -> Vec<SocketAddr> {
        let mut found: Vec<SocketAddr> = (self.host.as_str(), self.port)
            .to_socket_addrs()
            .map(|all| all.collect())
            .unwrap_or_default();
        found.sort_by_key(|address| address.is_ipv6());
        found
    }

    pub fn url(&self) -> String {
        format!("https://{}", self.authority())
    }

    fn authority(&self) -> String {
        if self.host.contains(':') {
            format!("[{}]:{}", self.host, self.port)
        } else {
            format!("{}:{}", self.host, self.port)
        }
    }
}

impl std::fmt::Display for Address {
    fn fmt(&self, out: &mut std::fmt::Formatter<'_>) -> std::fmt::Result {
        if self.port == 47990 {
            out.write_str(&self.host)
        } else {
            out.write_str(&self.authority())
        }
    }
}

pub struct Request<'a> {
    pub method: &'a str,
    pub path: &'a str,
    pub cookie: Option<&'a str>,
    pub body: Option<&'a [u8]>,
    pub patience: Duration,
}

#[allow(deprecated)]
fn provider() -> Arc<CryptoProvider> {
    Arc::new(rustls::crypto::ring::default_provider())
}

pub fn send(
    address: &Address,
    expected: Option<Fingerprint>,
    request: &Request<'_>,
) -> Result<(Reply, Fingerprint), Fault> {
    let provider = provider();
    let verifier = Arc::new(Pinned {
        expected,
        seen: Mutex::new(None),
        provider: provider.clone(),
    });
    let config = ClientConfig::builder_with_provider(provider)
        .with_safe_default_protocol_versions()
        .map_err(|error| Fault::Broken(error.to_string()))?
        .dangerous()
        .with_custom_certificate_verifier(verifier.clone())
        .with_no_client_auth();
    let name = match address.host.parse::<std::net::IpAddr>() {
        Ok(ip) => ServerName::IpAddress(IpAddr::from(ip)),
        Err(_) => ServerName::try_from(address.host.clone()).map_err(|_| Fault::Unreachable)?,
    };
    let socket = open(address, request.patience)?;
    let connection = ClientConnection::new(Arc::new(config), name)
        .map_err(|error| Fault::Broken(error.to_string()))?;
    let mut stream = StreamOwned::new(connection, socket);
    let outcome = exchange(&mut stream, &address.authority(), request);
    let seen = *verifier.seen.lock().unwrap();
    match (outcome, seen, expected) {
        (Err(_), Some(found), Some(expected)) if found != expected => {
            Err(Fault::IdentityChanged(found))
        }
        (Ok(reply), Some(found), _) => Ok((reply, found)),
        (Ok(_), None, _) => Err(Fault::Broken("no certificate".into())),
        (Err(fault), _, _) => Err(fault),
    }
}

pub fn fetch(host: &str, path: &str) -> Result<Vec<u8>, Fault> {
    let provider = provider();
    let roots = rustls::RootCertStore {
        roots: webpki_roots::TLS_SERVER_ROOTS.to_vec(),
    };
    let config = ClientConfig::builder_with_provider(provider)
        .with_safe_default_protocol_versions()
        .map_err(|error| Fault::Broken(error.to_string()))?
        .with_root_certificates(roots)
        .with_no_client_auth();
    let name = ServerName::try_from(host.to_owned()).map_err(|_| Fault::Unreachable)?;
    let address = Address {
        host: host.to_owned(),
        port: 443,
    };
    let patience = Duration::from_secs(12);
    let socket = open(&address, patience)?;
    let connection = ClientConnection::new(Arc::new(config), name)
        .map_err(|error| Fault::Broken(error.to_string()))?;
    let mut stream = StreamOwned::new(connection, socket);
    let reply = exchange(
        &mut stream,
        host,
        &Request {
            method: "GET",
            path,
            cookie: None,
            body: None,
            patience,
        },
    )?;
    if reply.status == 200 {
        Ok(reply.body)
    } else {
        Err(Fault::Broken(reply.status.to_string()))
    }
}

fn open(address: &Address, patience: Duration) -> Result<TcpStream, Fault> {
    for socket in address.sockets() {
        if let Ok(stream) = TcpStream::connect_timeout(&socket, Duration::from_secs(4)) {
            let _ = stream.set_read_timeout(Some(patience));
            let _ = stream.set_write_timeout(Some(patience));
            let _ = stream.set_nodelay(true);
            return Ok(stream);
        }
    }
    Err(Fault::Unreachable)
}

fn exchange<S: Read + Write>(
    stream: &mut S,
    authority: &str,
    request: &Request<'_>,
) -> Result<Reply, Fault> {
    let mut head = format!(
        "{} {} HTTP/1.1\r\nHost: {}\r\nUser-Agent: rzgs\r\nAccept: */*\r\nConnection: close\r\n",
        request.method, request.path, authority
    );
    if let Some(cookie) = request.cookie {
        head.push_str(&format!("Cookie: auth={cookie}\r\n"));
    }
    if let Some(body) = request.body {
        head.push_str(&format!(
            "Content-Type: application/json\r\nContent-Length: {}\r\n",
            body.len()
        ));
    }
    head.push_str("\r\n");
    let mut message = head.into_bytes();
    message.extend_from_slice(request.body.unwrap_or_default());
    stream.write_all(&message).map_err(io)?;
    stream.flush().map_err(io)?;
    read_reply(stream)
}

fn io(error: std::io::Error) -> Fault {
    match error.kind() {
        ErrorKind::TimedOut | ErrorKind::WouldBlock => Fault::Silent,
        ErrorKind::UnexpectedEof
        | ErrorKind::ConnectionReset
        | ErrorKind::ConnectionAborted
        | ErrorKind::BrokenPipe => Fault::Silent,
        _ => Fault::Broken(error.to_string()),
    }
}

pub fn read_reply<R: Read>(stream: &mut R) -> Result<Reply, Fault> {
    let mut data = Vec::new();
    let split = loop {
        if let Some(position) = find(&data, b"\r\n\r\n") {
            break position;
        }
        if data.len() > 64 * 1024 {
            return Err(Fault::Broken("the reply has no end to its headers".into()));
        }
        if fill(stream, &mut data)? == 0 {
            return Err(Fault::Silent);
        }
    };
    let head = String::from_utf8_lossy(&data[..split]).into_owned();
    let mut body = data.split_off(split + 4);
    let mut lines = head.split("\r\n");
    let status = lines
        .next()
        .filter(|line| line.starts_with("HTTP/1."))
        .and_then(|line| line.split(' ').nth(1))
        .and_then(|code| code.parse().ok())
        .ok_or_else(|| Fault::Broken("the reply is not from a web server".into()))?;
    let headers: Vec<(String, String)> = lines
        .filter_map(|line| line.split_once(':'))
        .map(|(key, value)| (key.trim().to_owned(), value.trim().to_owned()))
        .collect();
    let mut reply = Reply {
        status,
        headers,
        body: Vec::new(),
    };
    let chunked = reply
        .header("transfer-encoding")
        .is_some_and(|value| value.to_ascii_lowercase().contains("chunked"));
    if chunked {
        reply.body = unchunk(stream, body)?;
        return Ok(reply);
    }
    match reply
        .header("content-length")
        .and_then(|value| value.parse::<usize>().ok())
    {
        Some(length) if length > LARGEST_REPLY => {
            return Err(Fault::Broken("the reply is too large".into()));
        }
        Some(length) => {
            while body.len() < length {
                if fill(stream, &mut body)? == 0 {
                    return Err(Fault::Silent);
                }
            }
            body.truncate(length);
        }
        None => while fill(stream, &mut body)? > 0 {},
    }
    reply.body = body;
    Ok(reply)
}

fn fill<R: Read>(stream: &mut R, data: &mut Vec<u8>) -> Result<usize, Fault> {
    if data.len() > LARGEST_REPLY {
        return Err(Fault::Broken("the reply is too large".into()));
    }
    let mut block = [0u8; 16 * 1024];
    match stream.read(&mut block) {
        Ok(count) => {
            data.extend_from_slice(&block[..count]);
            Ok(count)
        }
        Err(error) if error.kind() == ErrorKind::UnexpectedEof => Ok(0),
        Err(error) if error.kind() == ErrorKind::Interrupted => fill(stream, data),
        Err(error) => Err(io(error)),
    }
}

fn unchunk<R: Read>(stream: &mut R, mut data: Vec<u8>) -> Result<Vec<u8>, Fault> {
    let mut body = Vec::new();
    loop {
        let end = loop {
            if let Some(position) = find(&data, b"\r\n") {
                break position;
            }
            if fill(stream, &mut data)? == 0 {
                return Err(Fault::Silent);
            }
        };
        let size = std::str::from_utf8(&data[..end])
            .ok()
            .and_then(|line| line.split(';').next())
            .and_then(|size| usize::from_str_radix(size.trim(), 16).ok())
            .filter(|size| *size <= LARGEST_REPLY && body.len() + size <= LARGEST_REPLY)
            .ok_or_else(|| Fault::Broken("the reply is damaged".into()))?;
        data.drain(..end + 2);
        if size == 0 {
            return Ok(body);
        }
        while data.len() < size + 2 {
            if fill(stream, &mut data)? == 0 {
                return Err(Fault::Silent);
            }
        }
        body.extend_from_slice(&data[..size]);
        data.drain(..size + 2);
    }
}

fn find(data: &[u8], needle: &[u8]) -> Option<usize> {
    data.windows(needle.len()).position(|part| part == needle)
}
