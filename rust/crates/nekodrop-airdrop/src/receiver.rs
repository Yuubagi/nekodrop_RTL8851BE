// SPDX-License-Identifier: GPL-2.0-only
//! AirDrop HTTPS receiver: binds on awdl0 (or ::1 in loopback mode), announces
//! `_airdrop._tcp.local` over mDNS, and streams `/Discover`, `/Ask`, `/Upload`
//! directly to the destination folder without temporary archive files.

use crate::beacon::Beacon;
use crate::engine::{Accepted, Announced, Events, Incoming, Settings, ASK_LONGEST};
use crate::extract::{Budget, Extractor, StoreError, MAX_ARCHIVE_MEMBERS};
use crate::http::{self, BodyError, Conn, Framing, Head, MAX_CHUNK_LINE_BYTES};
use crate::zip;
use crate::identity;
use crate::mdns;
use crate::common::{names, store};
use plist::Value as PlistValue;
use regex::Regex;
use socket2::{Domain, Protocol, SockRef, Socket, Type};
use std::collections::HashSet;
use std::io;
use std::net::{Ipv6Addr, SocketAddr};
use std::path::PathBuf;
use std::sync::atomic::Ordering;
use std::sync::{Arc, OnceLock};
use std::time::{Duration, Instant};
use tokio::net::{TcpListener, TcpStream};
use tokio::sync::{watch, Semaphore};
use tokio::task::JoinHandle;
use tokio_rustls::rustls::ServerConfig;
use tokio_rustls::TlsAcceptor;

pub const SERVICE_TYPE: &str = "_airdrop._tcp.local";
pub const DEFAULT_INTERFACE: &str = "awdl0";
pub const DEFAULT_PORT: u16 = 8771;
pub const DEFAULT_FLAGS: u32 = 0x3fb;
pub const DEFAULT_MODEL: &str = "MacBookPro18,3";
pub const DEFAULT_MAX_RECEIVE_PERCENT: u64 = 30;
pub const DECLINED_STATUS: u16 = 401;
pub const MAX_NAME_CHARS: usize = 63;
pub const MAX_CONCURRENT_UPLOADS: usize = 2;
pub const READ_IDLE_TIMEOUT: Duration = Duration::from_secs(120);
pub const INITIAL_READ: Duration = Duration::from_secs(60);
pub const MIN_READ_BYTES_PER_SECOND: f64 = 64.0 * 1024.0;
pub const COMPLETE_CHUNK_WAIT: Duration = Duration::from_millis(40);
pub const END_MARKER_WAIT: Duration = Duration::from_millis(500);
pub const MAX_METADATA_BYTES: u64 = 1024 * 1024;
const HANDSHAKE_TIMEOUT: Duration = Duration::from_secs(30);
const MAX_PREVIEW_BYTES: usize = 2 * 1024 * 1024;
const LINK_TRAILING_PUNCT: &[char] = &[
    '.', ',', ';', ':', '!', '?', ')', ']', '}', '）', '】', '》', '。', '，', '；', '：', '！', '？',
];

const MEDIA_CAPABILITIES: &[u8] = br#"{"Version":1}"#;
/// Apple PFMediaCapabilities v3, as a live iOS 26 iPhone and Apple Silicon Mac answer
/// /Discover (#444). iOS ignores the old Version 1 keys and transcodes HEIC to JPEG
/// and HEVC to H.264 before /Ask.
const MEDIA_CAPABILITIES_ORIGINAL: &[u8] =
    br#"{"SupportsAdjustmentBaseResources":true,"Version":3,"Codecs":{"hvc1":{"Profiles":{"VTIsHDRAllowedOnDevice":true,"VTSupportedProfiles":[1,2,3,4],"VTDoViIsHardwareAccelerated":true,"VTDoViSupportedLevels":["01","02","03","04","05","06","07","08","09"],"VTPerProfileSupport":{"1":{"VTMaxPlaybackLevel":186,"VTIsHardwareAccelerated":true,"VTMaxDecodeLevel":186},"2":{"VTMaxPlaybackLevel":186,"VTIsHardwareAccelerated":true,"VTMaxDecodeLevel":186},"3":{"VTMaxPlaybackLevel":186,"VTIsHardwareAccelerated":true,"VTMaxDecodeLevel":186},"4":{"VTMaxPlaybackLevel":186,"VTIsHardwareAccelerated":true,"VTMaxDecodeLevel":186}},"VTDoViSupportedProfiles":["05","08"]}},"CodecSupport":{"VTIsHDRAllowedOnDevice":true,"VTCodecSupportDict":{"hvc1":{"VTIsHDRAllowedOnDevice":true,"VTPerProfileSupport":{"1":{"VTMaxPlaybackLevel":186,"VTIsHardwareAccelerated":true,"VTMaxDecodeLevel":186},"2":{"VTMaxPlaybackLevel":186,"VTIsHardwareAccelerated":true,"VTMaxDecodeLevel":186},"3":{"VTMaxPlaybackLevel":186,"VTIsHardwareAccelerated":true,"VTMaxDecodeLevel":186},"4":{"VTMaxPlaybackLevel":186,"VTIsHardwareAccelerated":true,"VTMaxDecodeLevel":186}},"VTSupportedProfiles":[1,2,3,4]},"apcs":{"VTIsHardwareAccelerated":true},"apcn":{"VTIsHardwareAccelerated":true},"apch":{"VTIsHardwareAccelerated":true},"apco":{"VTIsHardwareAccelerated":true},"ap4x":{"VTIsHardwareAccelerated":true},"ap4h":{"VTIsHardwareAccelerated":true}}}},"ContainerFormats":{"public.heif-standard":{"HeifSubtypes":["public.avci","public.avif","public.heic","public.heics","public.heif"]}},"Vendor":{"com.apple":{"LivePhotoFormatVersion":"1","AssetBundleFormatVersion":"1"}}}"#;

static UPLOAD_SLOTS: OnceLock<Arc<Semaphore>> = OnceLock::new();

fn upload_slots() -> &'static Arc<Semaphore> {
    UPLOAD_SLOTS.get_or_init(|| Arc::new(Semaphore::new(MAX_CONCURRENT_UPLOADS)))
}

pub fn spare_ports() -> Vec<u16> {
    (8771..8780).chain(18771..18780).chain(28771..28780).collect()
}

pub fn valid_name(name: &str) -> Result<String, String> {
    if name.is_empty() || names::has_unsafe_char(name) || name.chars().count() > MAX_NAME_CHARS {
        return Err(format!("1-{MAX_NAME_CHARS} characters, no path separators or control characters"));
    }
    Ok(name.to_string())
}

pub fn valid_model(model: &str) -> Result<String, String> {
    static RE: OnceLock<Regex> = OnceLock::new();
    let re = RE.get_or_init(|| Regex::new(r"^[A-Za-z]+[0-9]+,[0-9]+$").unwrap());
    if !re.is_match(model) {
        return Err("an Apple model identifier such as MacBookPro18,3".into());
    }
    Ok(model.to_string())
}

pub fn valid_percent(v: u64) -> Result<u64, String> {
    if !(1..=90).contains(&v) {
        return Err("an integer from 1 to 90".into());
    }
    Ok(v)
}

pub fn expand_user(raw: &str) -> PathBuf {
    if raw == "~" || raw.starts_with("~/") || raw.starts_with("~\\") {
        let home = std::env::var_os("USERPROFILE")
            .or_else(|| std::env::var_os("HOME"))
            .map(PathBuf::from);
        if let Some(h) = home {
            return if raw.len() <= 2 { h } else { h.join(&raw[2..]) };
        }
    }
    PathBuf::from(raw)
}

pub fn valid_dir(raw: &str) -> Result<PathBuf, String> {
    let expanded = expand_user(raw);
    let dest = std::fs::canonicalize(&expanded).unwrap_or(expanded);
    #[cfg(windows)]
    let dest = {
        let s = dest.to_string_lossy();
        if let Some(unc) = s.strip_prefix(r"\\?\UNC\") {
            PathBuf::from(format!(r"\\{unc}"))
        } else if let Some(plain) = s.strip_prefix(r"\\?\") {
            PathBuf::from(plain)
        } else {
            dest
        }
    };
    if !dest.is_dir() {
        return Err(format!("{} is not an existing directory", dest.display()));
    }
    Ok(dest)
}

pub fn is_web_link(item: &str) -> bool {
    let lower = item.to_ascii_lowercase();
    if !(lower.starts_with("http://") || lower.starts_with("https://")) || store::link_breaking(item) {
        return false;
    }
    let rest = item.split_once("://").map(|x| x.1).unwrap_or("");
    let host = rest.split(['/', '?', '#']).next().unwrap_or("");
    !host.is_empty()
}

pub fn extract_web_links(ask: &plist::Dictionary) -> Vec<String> {
    static RE: OnceLock<Regex> = OnceLock::new();
    let re = RE.get_or_init(|| Regex::new(r#"https?://[^\s<>"'\x00-\x1f\x7f]+"#).unwrap());
    let Some(items) = ask.get("Items").and_then(|v| v.as_array()) else {
        return Vec::new();
    };
    let mut found = Vec::new();
    let mut seen = HashSet::new();
    let mut push = |url: &str| {
        if is_web_link(url) && seen.insert(url.to_string()) {
            found.push(url.to_string());
        }
    };
    for item in items {
        if let Some(s) = item.as_string() {
            if is_web_link(s) {
                push(s);
                continue;
            }
            for m in re.find_iter(s) {
                let cleaned = m.as_str().trim_end_matches(LINK_TRAILING_PUNCT);
                push(cleaned);
            }
        } else if let Some(dict) = item.as_dictionary() {
            for val in dict.values() {
                if let Some(s) = val.as_string() {
                    for m in re.find_iter(s) {
                        let cleaned = m.as_str().trim_end_matches(LINK_TRAILING_PUNCT);
                        push(cleaned);
                    }
                }
            }
        }
    }
    found
}

fn save_preview_icon(ask: &plist::Dictionary, key: &str) -> String {
    let Some(icon) = ask.get("FileIcon").and_then(|v| v.as_data()) else {
        return String::new();
    };
    if icon.len() < 16 || icon.len() > MAX_PREVIEW_BYTES {
        return String::new();
    }
    let ext = if icon.starts_with(&[0xff, 0xd8, 0xff]) {
        ".jpg"
    } else if icon.starts_with(b"\x89PNG\r\n\x1a\n") {
        ".png"
    } else if icon.starts_with(b"\x00\x00\x00\x0cjP  ") || icon.starts_with(&[0xff, 0x4f, 0xff, 0x51]) {
        ".jp2"
    } else {
        return String::new();
    };
    let root = std::env::temp_dir().join("nekodrop-previews");
    if std::fs::create_dir_all(&root).is_err() {
        return String::new();
    }
    if let Ok(entries) = std::fs::read_dir(&root) {
        let mut items: Vec<(std::time::SystemTime, PathBuf)> = entries
            .filter_map(|e| e.ok())
            .filter_map(|e| {
                let p = e.path();
                let m = e.metadata().ok()?.modified().ok()?;
                Some((m, p))
            })
            .collect();
        items.sort_by_key(|item| std::cmp::Reverse(item.0));
        for (_, stale) in items.into_iter().skip(24) {
            let _ = std::fs::remove_file(stale);
        }
    }
    let out = root.join(format!("ask-{}-{}{}", names::safe_name(key, "icon"), std::process::id(), ext));
    if std::fs::write(&out, icon).is_ok() {
        out.to_string_lossy().into_owned()
    } else {
        String::new()
    }
}

pub fn tune_socket(sock: &TcpStream) {
    let _ = sock.set_nodelay(true);
    let r = SockRef::from(sock);
    let _ = r.set_recv_buffer_size(4 * 1024 * 1024);
    let _ = r.set_send_buffer_size(4 * 1024 * 1024);
}

fn is_port_blocked(e: &io::Error) -> bool {
    matches!(e.kind(), io::ErrorKind::AddrInUse | io::ErrorKind::PermissionDenied)
        || matches!(e.raw_os_error(), Some(10013 | 10048))
}

fn bind_spare(preferred: u16) -> io::Result<(TcpListener, u16)> {
    let mut ports = vec![preferred];
    for p in spare_ports() {
        if p != preferred {
            ports.push(p);
        }
    }
    let last_idx = ports.len() - 1;
    for (i, port) in ports.into_iter().enumerate() {
        let sock = Socket::new(Domain::IPV6, Type::STREAM, Some(Protocol::TCP))?;
        sock.set_only_v6(true)?;
        // Leave SO_REUSEADDR off so a bound or Hyper-V excluded port is reported honestly.
        let _ = sock.set_reuse_address(false);
        match sock.bind(&SocketAddr::from((Ipv6Addr::UNSPECIFIED, port)).into()) {
            Ok(()) => {
                sock.listen(128)?;
                sock.set_nonblocking(true)?;
                let listener = TcpListener::from_std(sock.into())?;
                return Ok((listener, port));
            }
            Err(e) if is_port_blocked(&e) && i < last_idx => {
                log::warn!("port {port} unavailable ({e}), trying the next");
            }
            Err(e) => return Err(e),
        }
    }
    unreachable!()
}

pub struct Receiving {
    events: Arc<Events>,
    settings: Settings,
    incoming: Arc<Incoming>,
    tls: Arc<ServerConfig>,
    loopback: bool,
    stop_tx: Option<watch::Sender<bool>>,
    accept_task: Option<JoinHandle<()>>,
    announcer_task: Option<JoinHandle<()>>,
    address_tx: Option<watch::Sender<Ipv6Addr>>,
    index: u32,
    beacon: Option<Beacon>,
    said: Option<(bool, Option<String>)>,
}

impl Receiving {
    pub fn new(events: Arc<Events>, settings: Settings, incoming: Arc<Incoming>, tls: Arc<ServerConfig>, loopback: bool) -> Self {
        Receiving {
            events,
            settings,
            incoming,
            tls,
            loopback,
            stop_tx: None,
            accept_task: None,
            announcer_task: None,
            address_tx: None,
            index: 0,
            beacon: None,
            said: None,
        }
    }

    pub fn active(&self) -> bool {
        self.stop_tx.is_some()
    }

    /// The link-local address rotated on the same interface (a hot MAC
    /// rotation, #440). The listener is on [::] and connections in flight
    /// stay up: only the announced AAAA changes. False when not receiving
    /// here, and the caller restarts instead.
    pub fn update_address(&mut self, index: u32, address: Ipv6Addr) -> bool {
        if self.stop_tx.is_none() || index != self.index {
            return false;
        }
        let Some(tx) = &self.address_tx else { return false };
        if tx.send(address).is_err() {
            return false;
        }
        let port = self.settings.lock().unwrap_or_else(|e| e.into_inner()).port;
        log::info!("receiving address rotated on ifIndex {index} -> {address} (port {port} kept)");
        true
    }

    fn say(&mut self, on: bool, reason: Option<&str>, port: u16) {
        let key = (on, reason.map(str::to_string));
        if self.said.as_ref() != Some(&key) {
            self.said = Some(key);
            self.events.say("receiving", serde_json::json!({"on": on, "reason": reason, "port": port}));
        }
    }

    pub fn start(&mut self, index: u32, address: Ipv6Addr) -> bool {
        if self.stop_tx.is_some() {
            return true;
        }
        let (preferred_port, flags, name, dest) = {
            let mut s = self.settings.lock().unwrap_or_else(|e| e.into_inner());
            s.interface_index = index;
            (s.port, s.flags, s.name.clone(), s.dest.clone())
        };
        let (listener, port) = match bind_spare(preferred_port) {
            Ok(x) => x,
            Err(e) => {
                let held = e.kind() == io::ErrorKind::AddrInUse || e.raw_os_error() == Some(10048);
                let reason = if held { "port_held".to_string() } else { e.to_string() };
                self.say(false, Some(&reason), preferred_port);
                return false;
            }
        };
        self.settings.lock().unwrap_or_else(|e| e.into_inner()).port = port;
        self.index = index;
        let (stop_tx, stop_rx) = watch::channel(false);
        self.stop_tx = Some(stop_tx);

        let acceptor = TlsAcceptor::from(self.tls.clone());
        let settings = self.settings.clone();
        let incoming = self.incoming.clone();
        let loopback = self.loopback;
        let mut accept_stop = stop_rx.clone();
        self.accept_task = Some(tokio::spawn(async move {
            loop {
                let accepted = tokio::select! {
                    r = listener.accept() => r,
                    _ = accept_stop.changed() => break,
                };
                let (tcp, peer) = match accepted {
                    Ok(x) => x,
                    Err(e) => {
                        log::debug!("receiver accept error: {e}");
                        continue;
                    }
                };
                let SocketAddr::V6(v6) = peer else { continue };
                let ok_scope = if loopback { v6.ip().is_loopback() } else { v6.scope_id() == index };
                if !ok_scope {
                    continue;
                }
                let peer_ip = v6.ip().to_string();
                log::info!("connection from [{peer_ip}]:{}", v6.port());
                tune_socket(&tcp);
                let acc_clone = acceptor.clone();
                let st_clone = settings.clone();
                let inc_clone = incoming.clone();
                let conn_stop = accept_stop.clone();
                tokio::spawn(async move {
                    serve_tls(tcp, v6.port(), peer_ip, acc_clone, st_clone, inc_clone, conn_stop).await;
                });
            }
        }));

        if !self.loopback {
            let service_id = std::env::var("NEKODROP_SERVICE_ID")
                .ok()
                .filter(|v| !v.is_empty())
                .unwrap_or_else(|| hex::encode(rand::random::<[u8; 6]>()));
            let svc = mdns::Service::new(
                SERVICE_TYPE,
                &service_id,
                &format!("{service_id}.local"),
                address,
                port,
                &format!("flags={flags}"),
            );
            let rx = stop_rx;
            let (address_tx, address_rx) = watch::channel(address);
            self.address_tx = Some(address_tx);
            self.announcer_task = Some(tokio::spawn(mdns::announce(svc, index, rx, address_rx)));
        }

        log::info!("receiving as {name} on port {port} into {}", dest.display());
        if std::env::var("NEKODROP_BLE_STANDBY").as_deref() == Ok("1") {
            let b = tokio::task::block_in_place(|| Beacon::acquire(false));
            if b.on {
                self.beacon = Some(b);
            }
        }
        self.say(true, None, port);
        true
    }

    pub async fn stop(&mut self, reason: Option<&str>) {
        if let Some(b) = self.beacon.take() {
            tokio::task::block_in_place(|| drop(b));
        }
        if let Some(tx) = self.stop_tx.take() {
            let _ = tx.send(true);
            self.address_tx = None;
            if let Some(t) = self.announcer_task.take() {
                let _ = tokio::time::timeout(Duration::from_secs(2), t).await;
            }
            if let Some(t) = self.accept_task.take() {
                let _ = tokio::time::timeout(Duration::from_secs(2), t).await;
            }
            let port = self.settings.lock().unwrap_or_else(|e| e.into_inner()).port;
            self.say(false, reason, port);
        }
    }
}

async fn serve_tls(
    tcp: TcpStream,
    peer_port: u16,
    peer_ip: String,
    acceptor: TlsAcceptor,
    settings: Settings,
    incoming: Arc<Incoming>,
    mut stop_rx: watch::Receiver<bool>,
) {
    let connected_at = Instant::now();
    let tls = tokio::select! {
        r = tokio::time::timeout(HANDSHAKE_TIMEOUT, acceptor.accept(tcp)) => match r {
            Ok(Ok(s)) => s,
            Ok(Err(e)) => {
                log::info!("TLS handshake with [{peer_ip}]:{peer_port} failed: {e}");
                return;
            }
            Err(_) => {
                log::info!("TLS handshake with [{peer_ip}]:{peer_port} failed: timed out");
                return;
            }
        },
        _ = stop_rx.changed() => return,
    };
    log::debug!("TLS ready for [{peer_ip}]:{peer_port} after {} ms", connected_at.elapsed().as_millis());

    let mut conn = Conn::new(tls);
    let mut accepted: Option<Arc<Accepted>> = None;

    loop {
        let head = tokio::select! {
            r = conn.read_head(READ_IDLE_TIMEOUT) => match r {
                Ok(Some(h)) => h,
                Ok(None) | Err(_) => break,
            },
            _ = stop_rx.changed() => break,
        };
        let method = head.first.as_str();
        let path = head.second.as_str();
        match method {
            "HEAD" => {
                let _ = conn.respond(200, &[("Content-Length", "0".into())], &[]).await;
            }
            "GET" => {
                let _ = conn
                    .respond(
                        200,
                        &[("Content-Type", "application/octet-stream".into()), ("Content-Length", "1".into())],
                        b"\n",
                    )
                    .await;
            }
            "POST" if path == "/Upload" => {
                let keep = handle_upload(&mut conn, &head, &mut accepted, &peer_ip, &settings, &incoming, &mut stop_rx).await;
                if !keep {
                    break;
                }
            }
            "POST" if path == "/Discover" || path == "/Ask" => {
                let request_at = Instant::now();
                log::debug!("{path} headers from [{peer_ip}]:{peer_port} after {} ms", connected_at.elapsed().as_millis());
                if head.header("Expect").is_some_and(|v| v.eq_ignore_ascii_case("100-continue"))
                    && (conn.write_all(b"HTTP/1.1 100 Continue\r\n\r\n").await.is_err() || conn.flush().await.is_err())
                {
                    break;
                }
                let body = match conn.read_small_body(&head, MAX_METADATA_BYTES, READ_IDLE_TIMEOUT).await {
                    Ok(b) => b,
                    Err(e) => {
                        let _ = reject(&mut conn, path, e.status, &e.message).await;
                        break;
                    }
                };
                log::debug!("{path} body from [{peer_ip}]:{peer_port} after {} ms", connected_at.elapsed().as_millis());
                let dict = plist::from_bytes::<PlistValue>(&body)
                    .ok()
                    .and_then(|v| v.into_dictionary())
                    .unwrap_or_default();
                let sender_record = dict.get("SenderRecordData").and_then(|v| v.as_data());
                if !identity::allowed(sender_record) {
                    let _ = reject(&mut conn, path, 401, "not one of the contacts (Contacts Only)").await;
                    break;
                }
                if path == "/Discover" {
                    let sc = if identity::is_contact(sender_record) { 200 } else { 100 };
                    let reply = identity_plist(&settings, Some(sc));
                    match answer(&mut conn, &reply, false).await {
                        Ok(()) => log::debug!(
                            "/Discover response flushed for [{peer_ip}]:{peer_port} after {} ms ({} ms since headers)",
                            connected_at.elapsed().as_millis(), request_at.elapsed().as_millis()
                        ),
                        Err(e) => {
                            log::debug!("/Discover response failed for [{peer_ip}]:{peer_port}: {e}");
                            break;
                        }
                    }
                } else {
                    let keep = handle_ask(&mut conn, &dict, &peer_ip, &mut accepted, &settings, &incoming, &mut stop_rx).await;
                    if !keep {
                        break;
                    }
                }
            }
            "POST" => {
                let _ = reject(&mut conn, path, 400, "unknown endpoint").await;
                break;
            }
            _ => {
                let _ = reject(&mut conn, path, 400, "unsupported method").await;
                break;
            }
        }
    }
    // The sender closed or reset the connection after /Ask and before /Upload (#444).
    if let Some(acc) = accepted.take() {
        if !acc.links_stored.load(Ordering::Acquire) {
            incoming.ask_abandoned(&acc);
        }
    }
}

async fn reject<S: tokio::io::AsyncRead + tokio::io::AsyncWrite + Unpin>(
    conn: &mut Conn<S>,
    path: &str,
    status: u16,
    reason: &str,
) -> io::Result<()> {
    log::warn!("{path} rejected: {reason}");
    conn.respond(
        status,
        &[("Content-Length", "0".into()), ("Connection", "close".into())],
        &[],
    )
    .await
}

async fn answer<S: tokio::io::AsyncRead + tokio::io::AsyncWrite + Unpin>(
    conn: &mut Conn<S>,
    body: &[u8],
    close: bool,
) -> io::Result<()> {
    let mut headers = vec![
        ("Content-Type", "application/octet-stream".into()),
        ("Content-Length", body.len().to_string()),
    ];
    if close {
        headers.push(("Connection", "close".into()));
    }
    conn.respond(200, &headers, body).await
}

fn identity_plist(settings: &Settings, status_code: Option<i64>) -> Vec<u8> {
    let (name, model, original) = {
        let s = settings.lock().unwrap_or_else(|e| e.into_inner());
        (s.name.clone(), s.model.clone(), s.original_media)
    };
    let caps = if original { MEDIA_CAPABILITIES_ORIGINAL } else { MEDIA_CAPABILITIES };
    let mut dict = plist::Dictionary::new();
    dict.insert("ReceiverMediaCapabilities".into(), PlistValue::Data(caps.to_vec()));
    dict.insert("ReceiverComputerName".into(), PlistValue::String(name));
    dict.insert("ReceiverModelName".into(), PlistValue::String(model));
    if let Some(rec) = identity::record() {
        dict.insert("ReceiverRecordData".into(), PlistValue::Data(rec));
    }
    if let Some(sc) = status_code {
        dict.insert("StatusCode".into(), PlistValue::Integer(sc.into()));
    }
    let mut out = Vec::with_capacity(256);
    let _ = plist::to_writer_binary(&mut out, &PlistValue::Dictionary(dict));
    out
}

async fn handle_ask<S: tokio::io::AsyncRead + tokio::io::AsyncWrite + Unpin>(
    conn: &mut Conn<S>,
    ask: &plist::Dictionary,
    peer_ip: &str,
    accepted_slot: &mut Option<Arc<Accepted>>,
    settings: &Settings,
    incoming: &Arc<Incoming>,
    stop_rx: &mut watch::Receiver<bool>,
) -> bool {
    let items_len = ask.get("Items").and_then(|v| v.as_array()).map_or(0, |a| a.len());
    if items_len as u64 > MAX_ARCHIVE_MEMBERS {
        let _ = reject(conn, "/Ask", 413, &format!("Ask exceeds {MAX_ARCHIVE_MEMBERS}-item limit")).await;
        return false;
    }

    let files: Vec<Announced> = ask
        .get("Files")
        .and_then(|v| v.as_array())
        .map(|arr| {
            arr.iter()
                .filter_map(|e| e.as_dictionary())
                .map(|d| {
                    let raw_name = d.get("FileName").and_then(|v| v.as_string()).unwrap_or("");
                    let size = d
                        .get("FileSize")
                        .and_then(|v| v.as_signed_integer())
                        .and_then(|n| u64::try_from(n).ok());
                    let kind = d.get("FileType").and_then(|v| v.as_string()).unwrap_or("").to_string();
                    Announced {
                        name: names::safe_name(raw_name, "file"),
                        size,
                        kind,
                    }
                })
                .collect()
        })
        .unwrap_or_default();

    let urls = extract_web_links(ask);
    let has_links_kind = ask
        .get("TransferType")
        .and_then(|v| v.as_dictionary())
        .is_some_and(|d| d.contains_key("links"));
    let contact = identity::is_contact(ask.get("SenderRecordData").and_then(|v| v.as_data()));
    let tid = match ask.get("TransferID") {
        Some(PlistValue::Dictionary(d)) => d.get("id").and_then(|v| v.as_string()).map(str::to_string),
        Some(PlistValue::String(s)) => Some(s.clone()),
        _ => None,
    }
    .unwrap_or_else(|| hex::encode(rand::random::<[u8; 4]>()));
    let icon = save_preview_icon(ask, &tid);

    let sender_val = ask
        .get("SenderComputerName")
        .and_then(|v| v.as_string())
        .map(|s| serde_json::Value::String(s.to_string()))
        .unwrap_or(serde_json::Value::Null);
    let model_val = ask
        .get("SenderModelName")
        .and_then(|v| v.as_string())
        .map(|s| serde_json::Value::String(s.to_string()))
        .unwrap_or(serde_json::Value::Null);

    let waits = settings.lock().unwrap_or_else(|e| e.into_inner()).ask;
    let (acc, rx_opt) = incoming.open(
        sender_val,
        model_val,
        &files,
        &urls,
        waits,
        contact,
        icon,
        Some(peer_ip.to_string()),
    );

    if let Some(mut rx) = rx_opt {
        let deadline = tokio::time::sleep(ASK_LONGEST);
        tokio::pin!(deadline);
        let mut can_poll_eof = !conn.eof;
        let how = loop {
            tokio::select! {
                res = &mut rx => {
                    break match res {
                        Ok(true) => "accepted",
                        _ => "declined",
                    };
                }
                _ = &mut deadline => break "expired",
                _ = stop_rx.changed() => break "left",
                r = conn.fill(), if can_poll_eof => {
                    match r {
                        Ok(0) | Err(_) => break "left",
                        Ok(_) => {
                            // Unexpected pipelined bytes stay in conn.buffered(); stop polling fill.
                            can_poll_eof = false;
                        }
                    }
                }
            }
        };
        incoming.forget(&acc.key);
        incoming.answered(&acc, how);
        if how != "accepted" {
            let _ = reject(conn, "/Ask", DECLINED_STATUS, "declined here").await;
            return false;
        }
    } else {
        incoming.answered(&acc, "accepted");
    }

    let mut links_stored = false;
    if has_links_kind || !urls.is_empty() {
        let dest = settings.lock().unwrap_or_else(|e| e.into_inner()).dest.clone();
        let mut stored_links = Vec::new();
        for url in &urls {
            match store::store_link(url, &dest) {
                Ok(name) => {
                    log::info!("link stored as {name}");
                    stored_links.push(crate::extract::Stored {
                        name,
                        live_photo: None,
                        mtime: None,
                        ctime: None,
                        atime: None,
                    });
                }
                Err(e) => {
                    log::warn!("failed to store link {url}: {e}");
                }
            }
        }
        if !stored_links.is_empty() {
            incoming.stored(&acc, &stored_links);
            links_stored = true;
            acc.links_stored.store(true, Ordering::Release);
        }
    }

    let close_after = links_stored && files.is_empty();
    let reply = identity_plist(settings, None);
    if answer(conn, &reply, close_after).await.is_err() {
        return false;
    }
    if close_after {
        return false;
    }
    if urls.is_empty() {
        incoming.watch_overdue(acc.clone());
    }
    *accepted_slot = Some(acc);
    true
}

fn announced_bytes(head: &Head) -> Option<u64> {
    head.header("TotalBytes")
        .and_then(|v| v.trim().parse::<u64>().ok())
        .filter(|&n| n > 0)
}

enum UploadFail {
    Cancelled,
    Http(u16, String),
}

impl From<StoreError> for UploadFail {
    fn from(e: StoreError) -> Self {
        match &e {
            StoreError::Limit(s) => UploadFail::Http(413, s.clone()),
            StoreError::Invalid(_) => UploadFail::Http(422, e.to_string()),
            StoreError::Io(_) => UploadFail::Http(507, e.to_string()),
        }
    }
}

impl From<BodyError> for UploadFail {
    fn from(e: BodyError) -> Self {
        UploadFail::Http(e.status, e.message)
    }
}

fn check_rate(started: Instant, transferred: u64, expected: Option<u64>, awaiting: &str, chunks: u64) -> Result<(), UploadFail> {
    let allowed = INITIAL_READ + Duration::from_secs_f64(transferred as f64 / MIN_READ_BYTES_PER_SECOND);
    let elapsed = started.elapsed();
    if elapsed > allowed {
        let of = expected.map_or_else(String::new, |n| format!(" of {n}"));
        return Err(UploadFail::Http(
            408,
            format!(
                "request body read timed out, slower than {} bytes/s: {}{} bytes in {:.1} s, then waiting for {} after {} chunks",
                MIN_READ_BYTES_PER_SECOND as u64,
                transferred,
                of,
                elapsed.as_secs_f64(),
                awaiting,
                chunks
            ),
        ));
    }
    Ok(())
}

fn stall_report(
    started: Instant,
    idle: Duration,
    transferred: u64,
    expected: Option<u64>,
    awaiting: &str,
    chunks: u64,
) -> String {
    let of = expected.map_or_else(String::new, |n| format!(" of {n}"));
    format!(
        "request body read timed out, nothing arrived for {} s: {}{} bytes in {:.1} s, then waiting for {} after {} chunks",
        idle.as_secs(),
        transferred,
        of,
        started.elapsed().as_secs_f64(),
        awaiting,
        chunks
    )
}

async fn handle_upload<S: tokio::io::AsyncRead + tokio::io::AsyncWrite + Unpin>(
    conn: &mut Conn<S>,
    head: &Head,
    accepted_slot: &mut Option<Arc<Accepted>>,
    peer_ip: &str,
    settings: &Settings,
    incoming: &Arc<Incoming>,
    stop_rx: &mut watch::Receiver<bool>,
) -> bool {
    let ctype = head
        .header("Content-Type")
        .unwrap_or("")
        .split(';')
        .next()
        .unwrap_or("")
        .trim()
        .to_ascii_lowercase();
    let zipped = ctype == zip::CONTENT_TYPE;
    if !zipped && ctype != "application/x-dvzip" && ctype != "application/x-cpio" {
        let _ = reject(conn, "/Upload", 415, &format!("unsupported Content-Type {ctype:?}")).await;
        return false;
    }
    let Ok(_permit) = upload_slots().clone().try_acquire_owned() else {
        let _ = reject(conn, "/Upload", 503, "too many uploads in progress").await;
        return false;
    };
    let tid = names::safe_name(head.header("TransferID").unwrap_or(""), "upload");
    let Some(acc) = incoming.upload_started(accepted_slot.take(), announced_bytes(head), Some(peer_ip.to_string())) else {
        let _ = reject(conn, "/Upload", DECLINED_STATUS, &format!("upload {tid} follows no accepted ask")).await;
        return false;
    };

    let (dest, max_pct, preserve_ts) = {
        let s = settings.lock().unwrap_or_else(|e| e.into_inner());
        (s.dest.clone(), s.max_receive_percent, s.preserve_timestamps)
    };
    let budget = match Budget::new(&dest, max_pct) {
        Ok(b) => b,
        Err(e) => {
            let f: UploadFail = e.into();
            if let UploadFail::Http(st, msg) = f {
                incoming.failed(&acc, &msg);
                let _ = reject(conn, "/Upload", st, &msg).await;
            }
            return false;
        }
    };
    let framing = match http::framing(head, budget.byte_limit) {
        Ok(f) => f,
        Err(e) => {
            incoming.failed(&acc, &e.message);
            let _ = reject(conn, "/Upload", e.status, &e.message).await;
            return false;
        }
    };
    log::info!(
        "upload {tid}: sender announces {} bytes; {}% of {} free bytes allows {}",
        head.header("TotalBytes").unwrap_or("no number of"),
        budget.percent,
        budget.free_bytes,
        budget.byte_limit
    );
    if head.header("Expect").is_some_and(|v| v.eq_ignore_ascii_case("100-continue"))
        && (conn.write_all(b"HTTP/1.1 100 Continue\r\n\r\n").await.is_err() || conn.flush().await.is_err())
    {
        incoming.failed(&acc, "connection closed before upload");
        return false;
    }

    let mut extractor = if zipped {
        Extractor::new_zip(&dest, budget.byte_limit, preserve_ts)
    } else {
        Extractor::new(&dest, budget.byte_limit, preserve_ts)
    };
    let stream_res = stream_upload(conn, framing, budget.byte_limit, &tid, &acc, incoming, &mut extractor, stop_rx).await;

    let ended = match stream_res {
        Ok(e) => e,
        Err(UploadFail::Cancelled) => {
            drop(extractor);
            log::info!("upload {tid}: cancelled locally");
            incoming.failed(&acc, "cancelled");
            return false;
        }
        Err(UploadFail::Http(st, msg)) => {
            drop(extractor);
            incoming.failed(&acc, &msg);
            let _ = reject(conn, "/Upload", st, &msg).await;
            return false;
        }
    };

    let stored = match extractor.finish() {
        Ok(s) => s,
        Err(e) => {
            let UploadFail::Http(st, msg) = e.into() else {
                return false;
            };
            incoming.failed(&acc, &msg);
            let _ = reject(conn, "/Upload", st, &msg).await;
            return false;
        }
    };

    let mut headers = vec![("Content-Length", "0".into())];
    if !ended {
        headers.push(("Connection", "close".into()));
    }
    // A client reacting to the stored event may tear down the radio link.
    // Flush the final response before notifying it that the files are saved.
    let response_sent = match conn.respond(200, &headers, &[]).await {
        Ok(()) => {
            log::debug!("upload {tid}: final HTTP 200 flushed");
            true
        }
        Err(error) => {
            log::warn!("upload {tid}: could not flush final HTTP 200: {error}");
            false
        }
    };
    let names_list: Vec<&str> = stored.iter().map(|s| s.name.as_str()).collect();
    log::info!("upload {tid}: stored {}", names_list.join(", "));
    if !acc.links_stored.load(Ordering::Acquire) {
        incoming.stored(&acc, &stored);
    } else {
        log::info!("upload {tid}: sidecar file(s) accepted after mixed link ask: {}", names_list.join(", "));
    }

    ended && response_sent
}

async fn fill_or_abort<S: tokio::io::AsyncRead + tokio::io::AsyncWrite + Unpin>(
    conn: &mut Conn<S>,
    idle: Duration,
    acc: &Accepted,
    stop_rx: &mut watch::Receiver<bool>,
) -> Result<usize, io::Error> {
    if acc.cancelled.load(Ordering::Acquire) || *stop_rx.borrow() {
        return Err(io::Error::new(io::ErrorKind::Interrupted, "cancelled"));
    }
    tokio::select! {
        r = conn.fill_timeout(idle) => r,
        _ = acc.abort.notified() => Err(io::Error::new(io::ErrorKind::Interrupted, "cancelled")),
        _ = stop_rx.changed() => Err(io::Error::new(io::ErrorKind::Interrupted, "cancelled")),
    }
}

#[allow(clippy::too_many_arguments)]
async fn stream_upload<S: tokio::io::AsyncRead + tokio::io::AsyncWrite + Unpin>(
    conn: &mut Conn<S>,
    framing: Framing,
    limit: u64,
    tid: &str,
    acc: &Accepted,
    incoming: &Incoming,
    extractor: &mut Extractor,
    stop_rx: &mut watch::Receiver<bool>,
) -> Result<bool, UploadFail> {
    let started = Instant::now();
    let mut transferred: u64 = 0;

    match framing {
        Framing::Length(expected) => {
            let mut left = expected;
            while left > 0 {
                if conn.buffered().is_empty() {
                    let complete = extractor.complete();
                    let idle = if complete { END_MARKER_WAIT } else { READ_IDLE_TIMEOUT };
                    let awaiting = format!("the last {left} of {expected} bytes");
                    match fill_or_abort(conn, idle, acc, stop_rx).await {
                        Ok(0) => {
                            if complete {
                                log::info!("upload {tid}: {transferred} bytes received, a complete archive with no end marker");
                                return Ok(false);
                            }
                            return Err(UploadFail::Http(400, "truncated request body".into()));
                        }
                        Ok(_) => {}
                        Err(e) if e.kind() == io::ErrorKind::Interrupted => return Err(UploadFail::Cancelled),
                        Err(e) if e.kind() == io::ErrorKind::TimedOut => {
                            if complete {
                                log::info!("upload {tid}: {transferred} bytes received, a complete archive with no end marker");
                                return Ok(false);
                            }
                            return Err(UploadFail::Http(
                                408,
                                format!("upload {tid}: {}", stall_report(started, idle, transferred, Some(expected), &awaiting, 0)),
                            ));
                        }
                        Err(e) => return Err(UploadFail::Http(400, e.to_string())),
                    }
                }
                let take = (left as usize).min(conn.buffered().len());
                transferred += take as u64;
                check_rate(started, transferred, Some(expected), &format!("the last {left} of {expected} bytes"), 0)?;
                extractor.feed(&conn.buffered()[..take])?;
                conn.consume(take);
                left -= take as u64;
                incoming.progress(acc, extractor.decoded());
            }
            log::info!("upload {tid}: {transferred} bytes received");
            Ok(true)
        }
        Framing::Chunked => {
            let mut wire_total: u64 = 0;
            let mut chunks: u64 = 0;
            loop {
                let complete = chunks > 0 && extractor.complete();
                let hdr_idle = if complete { COMPLETE_CHUNK_WAIT } else { READ_IDLE_TIMEOUT };
                let line = loop {
                    if let Some(i) = conn.buffered().iter().position(|&b| b == b'\n') {
                        if i + 1 > MAX_CHUNK_LINE_BYTES {
                            return Err(UploadFail::Http(400, "invalid or overlong chunk-size line".into()));
                        }
                        let line = conn.buffered()[..=i].to_vec();
                        conn.consume(i + 1);
                        break line;
                    }
                    if conn.buffered().len() > MAX_CHUNK_LINE_BYTES {
                        return Err(UploadFail::Http(400, "invalid or overlong chunk-size line".into()));
                    }
                    match fill_or_abort(conn, hdr_idle, acc, stop_rx).await {
                        Ok(0) => {
                            if !conn.buffered().is_empty() {
                                return Err(UploadFail::Http(400, "invalid or overlong chunk-size line".into()));
                            }
                            if wire_total > 0 {
                                log::info!("chunked body ended without its closing chunk after {wire_total} bytes");
                                return Ok(false);
                            }
                            return Err(UploadFail::Http(400, "invalid or overlong chunk-size line".into()));
                        }
                        Ok(_) => {}
                        Err(e) if e.kind() == io::ErrorKind::Interrupted => return Err(UploadFail::Cancelled),
                        Err(e) if e.kind() == io::ErrorKind::TimedOut => {
                            if complete {
                                log::info!("upload {tid}: {transferred} bytes received, a complete archive with no end marker");
                                return Ok(false);
                            }
                            return Err(UploadFail::Http(
                                408,
                                format!("upload {tid}: {}", stall_report(started, hdr_idle, transferred, None, "a chunk header", chunks)),
                            ));
                        }
                        Err(e) => return Err(UploadFail::Http(400, e.to_string())),
                    }
                };
                transferred += line.len() as u64;
                check_rate(started, transferred, None, "a chunk header", chunks)?;
                let size = http::chunk_size(&line)?;
                if size == 0 {
                    tokio::select! {
                        r = conn.skip_trailers(READ_IDLE_TIMEOUT) => {
                            if let Err(e) = r {
                                let st = if e.kind() == io::ErrorKind::TimedOut { 408 } else { 400 };
                                return Err(UploadFail::Http(st, e.to_string()));
                            }
                        }
                        _ = acc.abort.notified() => return Err(UploadFail::Cancelled),
                        _ = stop_rx.changed() => return Err(UploadFail::Cancelled),
                    }
                    log::info!("upload {tid}: {wire_total} bytes received");
                    return Ok(true);
                }
                if wire_total + size > limit {
                    return Err(UploadFail::Http(413, format!("request body exceeds {limit}-byte limit")));
                }
                let mut left = size;
                while left > 0 {
                    let awaiting = format!("the last {left} of {size} bytes");
                    if conn.buffered().is_empty() {
                        match fill_or_abort(conn, READ_IDLE_TIMEOUT, acc, stop_rx).await {
                            Ok(0) => return Err(UploadFail::Http(400, "truncated chunk data".into())),
                            Ok(_) => {}
                            Err(e) if e.kind() == io::ErrorKind::Interrupted => return Err(UploadFail::Cancelled),
                            Err(e) if e.kind() == io::ErrorKind::TimedOut => {
                                return Err(UploadFail::Http(
                                    408,
                                    format!("upload {tid}: {}", stall_report(started, READ_IDLE_TIMEOUT, transferred, None, &awaiting, chunks)),
                                ));
                            }
                            Err(e) => return Err(UploadFail::Http(400, e.to_string())),
                        }
                    }
                    let take = (left as usize).min(conn.buffered().len());
                    transferred += take as u64;
                    wire_total += take as u64;
                    check_rate(started, transferred, None, &awaiting, chunks)?;
                    extractor.feed(&conn.buffered()[..take])?;
                    conn.consume(take);
                    left -= take as u64;
                    incoming.progress(acc, extractor.decoded());
                }
                tokio::select! {
                    r = conn.chunk_end(READ_IDLE_TIMEOUT) => r?,
                    _ = acc.abort.notified() => return Err(UploadFail::Cancelled),
                    _ = stop_rx.changed() => return Err(UploadFail::Cancelled),
                }
                chunks += 1;
            }
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn original_media_capabilities_are_version_3() {
        let v: serde_json::Value = serde_json::from_slice(MEDIA_CAPABILITIES_ORIGINAL).unwrap();
        assert_eq!(v["Version"], 3);
        assert!(v["Codecs"]["CodecSupport"]["VTCodecSupportDict"]["hvc1"].is_object());
        assert!(v["ContainerFormats"]["public.heif-standard"]["HeifSubtypes"]
            .as_array()
            .unwrap()
            .iter()
            .any(|s| s == "public.heic"));
        let plain: serde_json::Value = serde_json::from_slice(MEDIA_CAPABILITIES).unwrap();
        assert_eq!(plain, serde_json::json!({"Version": 1}));
    }
}
