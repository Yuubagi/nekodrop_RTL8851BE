// SPDX-License-Identifier: GPL-2.0-only
//! Multicast DNS on one interface: announcing this receiver with the records
//! Apple senders look for, and browsing for the receivers others announce.
use socket2::{Domain, Protocol, Socket, Type};
use std::collections::{HashMap, HashSet};
use std::net::{Ipv6Addr, SocketAddr, SocketAddrV6};
use std::time::{Duration, Instant};
use tokio::net::UdpSocket;

pub const GROUP: Ipv6Addr = Ipv6Addr::new(0xff02, 0, 0, 0, 0, 0, 0, 0xfb);
pub const PORT: u16 = 5353;
const MAX_PACKET: usize = 9000;
const TYPE_A: u16 = 1;
const TYPE_PTR: u16 = 12;
const TYPE_TXT: u16 = 16;
const TYPE_AAAA: u16 = 28;
const TYPE_SRV: u16 = 33;
const TYPE_NSEC: u16 = 47;
const CLASS_IN: u16 = 1;
const CACHE_FLUSH: u16 = 0x8000;
const FLAG_RESPONSE: u16 = 0x8000;
const RESPONSE_FLAGS: u16 = 0x8400;
const TTL_SERVICE: u32 = 4500;
const TTL_HOST: u32 = 120;
/// AWDL drops multicast sent outside the right slot, so one announcement is
/// not enough for a sender to notice us.
pub const ANNOUNCE_PERIOD: Duration = Duration::from_secs(2);
pub const MIN_REPLY_GAP: Duration = Duration::from_millis(100);
const MAX_RECENT_QU_REPLIES: usize = 64;
const MAX_NAME_STEPS: usize = 128;
/// Synthesized NSEC: window 0, only AAAA exists.
const HOST_TYPES: [u8; 6] = [0, 4, 0, 0, 0, 0x08];
pub const QUERY_PERIOD: Duration = Duration::from_millis(500);

pub fn encode_name(name: &str, out: &mut Vec<u8>) {
    for label in name.trim_end_matches('.').split('.') {
        let raw = label.as_bytes();
        let n = raw.len().clamp(1, 63);
        out.push(n as u8);
        out.extend_from_slice(&raw[..n.min(raw.len())]);
        if raw.is_empty() {
            out.push(b'_');
        }
    }
    out.push(0);
}

fn be16(p: &[u8], o: usize) -> Option<u16> {
    Some(u16::from_be_bytes([*p.get(o)?, *p.get(o + 1)?]))
}
fn be32(p: &[u8], o: usize) -> Option<u32> {
    Some(u32::from_be_bytes([*p.get(o)?, *p.get(o + 1)?, *p.get(o + 2)?, *p.get(o + 3)?]))
}

/// The name at `offset` and the offset just past it.
pub fn decode_name(p: &[u8], mut offset: usize) -> Option<(String, usize)> {
    let mut labels: Vec<String> = Vec::new();
    let mut end = None;
    for _ in 0..MAX_NAME_STEPS {
        let len = *p.get(offset)? as usize;
        if len & 0xC0 == 0xC0 {
            if end.is_none() {
                end = Some(offset + 2);
            }
            offset = ((len & 0x3F) << 8) | *p.get(offset + 1)? as usize;
        } else if len == 0 {
            return Some((labels.join("."), end.unwrap_or(offset + 1)));
        } else {
            offset += 1;
            labels.push(String::from_utf8_lossy(p.get(offset..offset + len)?).into_owned());
            offset += len;
        }
    }
    None
}

/// ((name, type) set, any QU) from the IN-class questions of a query.
pub fn questions(p: &[u8]) -> (HashSet<(String, u16)>, bool) {
    let parse = || -> Option<(HashSet<(String, u16)>, bool)> {
        let flags = be16(p, 2)?;
        if flags & FLAG_RESPONSE != 0 {
            return Some((HashSet::new(), false));
        }
        let count = be16(p, 4)?;
        let mut found = HashSet::new();
        let mut qu = false;
        let mut off = 12;
        for _ in 0..count {
            let (name, o) = decode_name(p, off)?;
            let rtype = be16(p, o)?;
            let rclass = be16(p, o + 2)?;
            off = o + 4;
            if rclass & !CACHE_FLUSH == CLASS_IN {
                found.insert((name.to_lowercase(), rtype));
                qu |= rclass & CACHE_FLUSH != 0;
            }
        }
        Some((found, qu))
    };
    parse().unwrap_or_default()
}

pub fn query(qs: &[(String, u16)]) -> Vec<u8> {
    let mut out = Vec::with_capacity(64);
    out.extend_from_slice(&[0, 0, 0, 0]);
    out.extend_from_slice(&(qs.len() as u16).to_be_bytes());
    out.extend_from_slice(&[0; 6]);
    for (name, rtype) in qs {
        encode_name(name, &mut out);
        out.extend_from_slice(&rtype.to_be_bytes());
        out.extend_from_slice(&CLASS_IN.to_be_bytes());
    }
    out
}

pub enum Value {
    Ptr(String),
    Srv(String, u16),
    Aaaa(Ipv6Addr),
}

/// (name, type, ttl, value) of the records of a response this module reads.
pub fn response_records(p: &[u8]) -> Vec<(String, u16, u32, Value)> {
    let parse = || -> Option<Vec<(String, u16, u32, Value)>> {
        let flags = be16(p, 2)?;
        if flags & FLAG_RESPONSE == 0 {
            return Some(Vec::new());
        }
        let qd = be16(p, 4)?;
        let rr = be16(p, 6)? as u32 + be16(p, 8)? as u32 + be16(p, 10)? as u32;
        let mut off = 12;
        for _ in 0..qd {
            off = decode_name(p, off)?.1 + 4;
        }
        let mut found = Vec::new();
        for _ in 0..rr {
            let (name, o) = decode_name(p, off)?;
            let rtype = be16(p, o)?;
            let ttl = be32(p, o + 4)?;
            let len = be16(p, o + 8)? as usize;
            let start = o + 10;
            if start + len > p.len() {
                return None;
            }
            let value = match rtype {
                TYPE_PTR => decode_name(p, start).map(|(n, _)| Value::Ptr(n.to_lowercase())),
                TYPE_SRV => {
                    let port = be16(p, start + 4)?;
                    decode_name(p, start + 6).map(|(n, _)| Value::Srv(n.to_lowercase(), port))
                }
                TYPE_AAAA if len == 16 => {
                    let mut b = [0u8; 16];
                    b.copy_from_slice(&p[start..start + 16]);
                    Some(Value::Aaaa(Ipv6Addr::from(b)))
                }
                _ => None,
            };
            if let Some(v) = value {
                found.push((name.to_lowercase(), rtype, ttl, v));
            }
            off = start + len;
        }
        Some(found)
    };
    parse().unwrap_or_default()
}

/// What responses have said about the instances of one service type.
pub struct Instances {
    type_name: String,
    names: HashSet<String>,
    services: HashMap<String, (String, u16, Ipv6Addr)>,
    addresses: HashMap<String, Ipv6Addr>,
    heard: HashMap<String, Instant>,
}

impl Instances {
    pub fn new(service_type: &str) -> Self {
        Instances {
            type_name: service_type.to_lowercase(),
            names: HashSet::new(),
            services: HashMap::new(),
            addresses: HashMap::new(),
            heard: HashMap::new(),
        }
    }

    pub fn feed(&mut self, p: &[u8], source: Ipv6Addr) -> bool {
        let records = response_records(p);
        let any = !records.is_empty();
        for (name, rtype, ttl, value) in records {
            match (rtype, value) {
                (TYPE_PTR, Value::Ptr(v)) if name == self.type_name => {
                    if ttl > 0 {
                        self.heard.insert(v.clone(), Instant::now());
                        self.names.insert(v);
                    } else {
                        self.names.remove(&v);
                    }
                }
                (TYPE_SRV, Value::Srv(host, port)) if name.ends_with(&format!(".{}", self.type_name)) => {
                    // A responder that leaves its address out is at the source.
                    self.services.insert(name, (host, port, source));
                }
                (TYPE_AAAA, Value::Aaaa(a)) if a.segments()[0] == 0xfe80 => {
                    self.addresses.insert(name, a);
                }
                _ => {}
            }
        }
        any
    }

    /// Forget whatever was learned from or points at this address: after the
    /// local address rotates, the old one is not a peer either (#440).
    pub fn drop_address(&mut self, target: Ipv6Addr) {
        let dead_hosts: HashSet<String> =
            self.addresses.iter().filter(|(_, a)| **a == target).map(|(h, _)| h.clone()).collect();
        for h in &dead_hosts {
            self.addresses.remove(h);
        }
        let dead_names: Vec<String> = self
            .services
            .iter()
            .filter(|(_, (host, _, source))| dead_hosts.contains(host) || *source == target)
            .map(|(n, _)| n.clone())
            .collect();
        for n in dead_names {
            self.names.remove(&n);
            self.services.remove(&n);
            self.heard.remove(&n);
        }
    }

    pub fn questions(&self) -> Vec<(String, u16)> {
        let mut missing: Vec<&String> = self.names.iter().filter(|n| !self.services.contains_key(*n)).collect();
        missing.sort();
        let mut q = vec![(self.type_name.clone(), TYPE_PTR)];
        q.extend(missing.into_iter().map(|n| (n.clone(), TYPE_SRV)));
        q
    }

    /// {address: port}, once per address, of those announced within `within`;
    /// the instance heard last stands for an address.
    pub fn devices(&self, within: Duration) -> HashMap<Ipv6Addr, u16> {
        let now = Instant::now();
        let mut latest: HashMap<Ipv6Addr, (Instant, u16)> = HashMap::new();
        for name in &self.names {
            let Some((host, port, source)) = self.services.get(name) else { continue };
            let heard = self.heard.get(name).copied().unwrap_or(now - within - Duration::from_secs(1));
            if now.duration_since(heard) > within {
                continue;
            }
            let address = self.addresses.get(host).copied().unwrap_or(*source);
            match latest.get(&address) {
                Some((h, _)) if *h >= heard => {}
                _ => {
                    latest.insert(address, (heard, *port));
                }
            }
        }
        latest.into_iter().map(|(a, (_, p))| (a, p)).collect()
    }
}

fn record(out: &mut Vec<u8>, name: &str, rtype: u16, rclass: u16, ttl: u32, rdata: &[u8]) {
    encode_name(name, out);
    out.extend_from_slice(&rtype.to_be_bytes());
    out.extend_from_slice(&rclass.to_be_bytes());
    out.extend_from_slice(&ttl.to_be_bytes());
    out.extend_from_slice(&(rdata.len() as u16).to_be_bytes());
    out.extend_from_slice(rdata);
}

fn header(out: &mut Vec<u8>, answers: u16, additional: u16) {
    out.extend_from_slice(&[0, 0]);
    out.extend_from_slice(&RESPONSE_FLAGS.to_be_bytes());
    out.extend_from_slice(&[0, 0]);
    out.extend_from_slice(&answers.to_be_bytes());
    out.extend_from_slice(&[0, 0]);
    out.extend_from_slice(&additional.to_be_bytes());
}

/// The records of one service instance at one address.
#[derive(Clone)]
pub struct Service {
    pub type_name: String,
    pub instance_name: String,
    pub host_name: String,
    pub address: Ipv6Addr,
    pub port: u16,
    pub text: String,
}

impl Service {
    pub fn new(service_type: &str, instance: &str, host: &str, address: Ipv6Addr, port: u16, text: &str) -> Self {
        Service {
            type_name: service_type.into(),
            instance_name: format!("{instance}.{service_type}"),
            host_name: host.into(),
            address,
            port,
            text: text.into(),
        }
    }

    fn names(&self) -> [String; 3] {
        [self.type_name.to_lowercase(), self.instance_name.to_lowercase(), self.host_name.to_lowercase()]
    }

    fn nsec(&self) -> Vec<u8> {
        let mut r = Vec::new();
        encode_name(&self.host_name, &mut r);
        r.extend_from_slice(&HOST_TYPES);
        r
    }

    pub fn address_response(&self, types: &HashSet<u16>) -> Vec<u8> {
        let unique = CLASS_IN | CACHE_FLUSH;
        let mut aaaa = Vec::new();
        record(&mut aaaa, &self.host_name, TYPE_AAAA, unique, TTL_HOST, &self.address.octets());
        let mut nsec = Vec::new();
        record(&mut nsec, &self.host_name, TYPE_NSEC, unique, TTL_HOST, &self.nsec());
        let mut answers = Vec::new();
        let mut additional = Vec::new();
        if types.contains(&TYPE_AAAA) { answers.push(aaaa) } else { additional.push(aaaa) }
        if types.contains(&TYPE_A) { answers.push(nsec) } else { additional.push(nsec) }
        let mut out = Vec::new();
        header(&mut out, answers.len() as u16, additional.len() as u16);
        for r in answers.into_iter().chain(additional) {
            out.extend(r);
        }
        out
    }

    /// One unsolicited response carrying every record; `alive=false` is the goodbye.
    pub fn response(&self, alive: bool) -> Vec<u8> {
        let st = if alive { TTL_SERVICE } else { 0 };
        let ht = if alive { TTL_HOST } else { 0 };
        let unique = CLASS_IN | CACHE_FLUSH;
        let mut out = Vec::with_capacity(256);
        header(&mut out, 5, 0);
        let mut inst = Vec::new();
        encode_name(&self.instance_name, &mut inst);
        record(&mut out, &self.type_name, TYPE_PTR, CLASS_IN, st, &inst);
        let mut srv = vec![0, 0, 0, 0];
        srv.extend_from_slice(&self.port.to_be_bytes());
        encode_name(&self.host_name, &mut srv);
        record(&mut out, &self.instance_name, TYPE_SRV, unique, ht, &srv);
        let mut txt = vec![self.text.len().min(255) as u8];
        txt.extend_from_slice(&self.text.as_bytes()[..self.text.len().min(255)]);
        record(&mut out, &self.instance_name, TYPE_TXT, unique, st, &txt);
        record(&mut out, &self.host_name, TYPE_AAAA, unique, ht, &self.address.octets());
        // Apple devices also ask for an A record; NSEC says there is none.
        record(&mut out, &self.host_name, TYPE_NSEC, unique, ht, &self.nsec());
        out
    }
}

pub fn open_socket(index: u32) -> std::io::Result<UdpSocket> {
    let s = Socket::new(Domain::IPV6, Type::DGRAM, Some(Protocol::UDP))?;
    // The operating system's own responder holds this port as well.
    s.set_reuse_address(true)?;
    #[cfg(unix)]
    let _ = s.set_reuse_port(true);
    s.set_only_v6(true)?;
    s.bind(&SocketAddr::from((Ipv6Addr::UNSPECIFIED, PORT)).into())?;
    s.join_multicast_v6(&GROUP, index)?;
    s.set_multicast_if_v6(index)?;
    s.set_multicast_hops_v6(255)?;
    s.set_unicast_hops_v6(255)?;
    s.set_multicast_loop_v6(false)?;
    s.set_nonblocking(true)?;
    UdpSocket::from_std(s.into())
}

fn group(index: u32) -> SocketAddr {
    SocketAddr::V6(SocketAddrV6::new(GROUP, PORT, 0, index))
}

/// Keeps a Service announced on one interface until the stop signal.
/// `address` carries the local address when it rotates on the same interface:
/// the new AAAA goes out at once, with the cache-flush bit, and the port and
/// instance stay as they are (#440).
pub async fn announce(
    mut service: Service,
    index: u32,
    mut stop: tokio::sync::watch::Receiver<bool>,
    address: tokio::sync::watch::Receiver<Ipv6Addr>,
) {
    let mut address = Some(address);
    let mut sock = match open_socket(index) {
        Ok(s) => s,
        Err(e) => {
            log::warn!("mdns: cannot open the socket on interface {index}: {e}");
            return;
        }
    };
    let mut announcement = service.response(true);
    let names = service.names();
    let host = service.host_name.to_lowercase();
    let mut last_announce: Option<Instant> = None;
    let mut last_reply: Option<Instant> = None;
    let mut recent: HashMap<(SocketAddr, bool), Instant> = HashMap::new();
    let mut link = LinkRetry::default();
    let mut buf = vec![0u8; MAX_PACKET];
    let started = Instant::now();
    let cross_band = std::env::var("NEKODROP_AWDL_SPARSE_PEERS").as_deref() == Ok("1");
    loop {
        if *stop.borrow() {
            break;
        }
        if let Some(wait) = link.retry_socket(&mut sock, index, ANNOUNCE_PERIOD) {
            tokio::select! {
                _ = tokio::time::sleep(wait) => {}
                _ = stop.changed() => break,
            }
            continue;
        }
        // The initial announcement can queue before the radio first reaches
        // the AWDL channel. Use the one-second startup cadence on this link.
        let announce_period = if cross_band && started.elapsed() < Duration::from_secs(8) {
            Duration::from_secs(1)
        } else {
            ANNOUNCE_PERIOD
        };
        if last_announce.is_none_or(|t| t.elapsed() >= announce_period) {
            send(&mut sock, &announcement, group(index), index, &mut link).await;
            last_announce = Some(Instant::now());
            if link.paused() {
                continue;
            }
        }
        let got = tokio::select! {
            r = tokio::time::timeout(announce_period, sock.recv_from(&mut buf)) => r,
            _ = stop.changed() => break,
            r = async {
                match address.as_mut() {
                    Some(a) => a.changed().await,
                    None => std::future::pending().await,
                }
            } => {
                let new = address.as_mut().map_or(service.address, |a| *a.borrow_and_update());
                if r.is_ok() && new != service.address {
                    log::info!("mdns: announcing the new address {new} (was {})", service.address);
                    service.address = new;
                    announcement = service.response(true);
                    send(&mut sock, &announcement, group(index), index, &mut link).await;
                    // A second copy, as for any announcement (RFC 6762 8.3).
                    tokio::time::sleep(Duration::from_millis(150)).await;
                    send(&mut sock, &announcement, group(index), index, &mut link).await;
                    last_announce = Some(Instant::now());
                }
                if r.is_err() {
                    // Nobody will tell of another address: keep this one.
                    address = None;
                }
                continue;
            }
        };
        let (n, from) = match got {
            Err(_) => continue,
            Ok(Err(e)) => {
                if !*stop.borrow() && !link.failure(&e, index, false) {
                    log::warn!("mdns: receive failed: {e}");
                    tokio::select! {
                        _ = tokio::time::sleep(MIN_REPLY_GAP) => {}
                        _ = stop.changed() => break,
                    }
                }
                continue;
            }
            Ok(Ok(x)) => x,
        };
        let SocketAddr::V6(src) = from else { continue };
        if src.scope_id() != index || *src.ip() == service.address {
            continue;
        }
        let (raw, any_qu) = questions(&buf[..n]);
        let asked: HashSet<(String, u16)> = raw.into_iter().filter(|(n, _)| names.contains(n)).collect();
        if asked.is_empty() {
            continue;
        }
        link.works(index);
        log::info!(
            "mdns: {} asked for {}{}",
            src.ip(),
            asked.iter().map(|(n, t)| format!("{n} (type {t})")).collect::<Vec<_>>().join(", "),
            if any_qu { " (QU)" } else { "" }
        );
        let address_only = asked.iter().all(|(n, t)| *n == host && (*t == TYPE_A || *t == TYPE_AAAA));
        let reply = if address_only {
            service.address_response(&asked.iter().map(|(_, t)| *t).collect())
        } else {
            announcement.clone()
        };
        let now = Instant::now();
        if any_qu {
            let target = SocketAddr::V6(SocketAddrV6::new(*src.ip(), src.port(), 0, index));
            let key = (target, address_only);
            if recent.get(&key).is_none_or(|t| now.duration_since(*t) >= MIN_REPLY_GAP) {
                if recent.len() >= MAX_RECENT_QU_REPLIES {
                    recent.retain(|_, t| now.duration_since(*t) < MIN_REPLY_GAP);
                }
                if recent.len() < MAX_RECENT_QU_REPLIES {
                    send(&mut sock, &reply, target, index, &mut link).await;
                    recent.insert(key, now);
                }
            }
        }
        if last_reply.is_none_or(|t| now.duration_since(t) >= MIN_REPLY_GAP) {
            send(&mut sock, &reply, group(index), index, &mut link).await;
            last_reply = Some(now);
            if !address_only {
                last_announce = Some(now);
            }
        }
    }
    let _ = sock.send_to(&service.response(false), group(index)).await;
}

async fn send(sock: &mut UdpSocket, packet: &[u8], to: SocketAddr, index: u32, link: &mut LinkRetry) {
    if link.paused() {
        return;
    }
    match sock.send_to(packet, to).await {
        Ok(_) => link.works(index),
        Err(e) => {
            if !link.failure(&e, index, false) {
                log::warn!("mdns: send failed: {e}");
            }
        }
    }
}

/// Errors that mean the interface itself is unusable (#431): its address went
/// away, the network is down or unreachable. They can come before any
/// link-down notification does.
fn link_error(e: &std::io::Error) -> bool {
    let code = e.raw_os_error().unwrap_or(0);
    matches!(code, 10049 | 10050 | 10051 | 10065)
        || (cfg!(unix) && matches!(code, libc::ENETUNREACH | libc::EADDRNOTAVAIL | libc::ENETDOWN))
}

const LINK_RETRY_MAX: Duration = Duration::from_secs(8);

/// Backs a socket off an interface that stopped working (patch-engine.py,
/// #431): sending, answering and asking all pause, the socket is reopened
/// after 1, 2, 4, then every 8 s, and the backoff only clears once the socket
/// sends or receives again; merely reopening it does not prove a route.
#[derive(Default)]
struct LinkRetry {
    delay: Option<Duration>,
    at: Option<Instant>,
}

impl LinkRetry {
    /// Starts or extends the backoff if `e` is a link error (or any error
    /// while already retrying). Returns whether it did.
    fn failure(&mut self, e: &std::io::Error, index: u32, already_retrying: bool) -> bool {
        if !already_retrying && !link_error(e) {
            return false;
        }
        let delay = self.delay.map_or(Duration::from_secs(1), |d| (d * 2).min(LINK_RETRY_MAX));
        if self.delay.is_none() {
            log::warn!("mdns: interface {index} unavailable; pausing discovery: {e}");
        }
        self.delay = Some(delay);
        self.at = Some(Instant::now() + delay);
        true
    }

    fn works(&mut self, index: u32) {
        if self.delay.take().is_some() {
            log::info!("mdns: interface {index} is responding again");
            self.at = None;
        }
    }

    /// The interface failed and has not answered since.
    fn faulted(&self) -> bool {
        self.delay.is_some()
    }

    /// Waiting to reopen the socket: nothing goes out until then.
    fn paused(&self) -> bool {
        self.at.is_some()
    }

    /// None once the socket may be used; otherwise how long to wait before
    /// asking again. Reopens the socket when the wait is over.
    fn retry_socket(&mut self, sock: &mut UdpSocket, index: u32, period: Duration) -> Option<Duration> {
        let at = self.at?;
        let now = Instant::now();
        if at > now {
            return Some((at - now).min(period));
        }
        match open_socket(index) {
            Ok(fresh) => {
                *sock = fresh;
                self.at = None;
                None
            }
            Err(e) => {
                self.failure(&e, index, true);
                Some(Duration::ZERO)
            }
        }
    }
}

/// Asks one interface for a service type and keeps what answers.
pub struct Browser {
    pub instances: Instances,
    index: u32,
    own: Option<Ipv6Addr>,
    sock: UdpSocket,
    last_asked: Option<Instant>,
    link: LinkRetry,
    buf: Vec<u8>,
    pub heard: u64,
}

impl Browser {
    pub fn new(service_type: &str, index: u32, own: Option<Ipv6Addr>) -> std::io::Result<Self> {
        Ok(Browser {
            instances: Instances::new(service_type),
            index,
            own,
            sock: open_socket(index)?,
            last_asked: None,
            link: LinkRetry::default(),
            buf: vec![0; MAX_PACKET],
            heard: 0,
        })
    }

    /// The local address rotated on this interface: filter the new one out and
    /// forget the old one.
    pub fn set_own(&mut self, own: Ipv6Addr, old: Option<Ipv6Addr>) {
        self.own = Some(own);
        self.instances.drop_address(own);
        if let Some(o) = old {
            self.instances.drop_address(o);
        }
    }

    pub fn own(&self) -> Option<Ipv6Addr> {
        self.own
    }

    /// Ask if it is time to, then wait up to a query period for one packet.
    /// The interface stopped working and has not answered since: what was
    /// heard before is stale.
    pub fn link_faulted(&self) -> bool {
        self.link.faulted()
    }

    pub async fn poll(&mut self) {
        if let Some(wait) = self.link.retry_socket(&mut self.sock, self.index, QUERY_PERIOD) {
            tokio::time::sleep(wait).await;
            return;
        }
        if self.last_asked.is_none_or(|t| t.elapsed() >= QUERY_PERIOD) {
            self.last_asked = Some(Instant::now());
            let q = query(&self.instances.questions());
            match self.sock.send_to(&q, group(self.index)).await {
                Ok(_) => self.link.works(self.index),
                Err(e) => {
                    if self.link.failure(&e, self.index, false) {
                        return;
                    }
                    log::warn!("mdns: query failed: {e}");
                }
            }
        }
        match tokio::time::timeout(QUERY_PERIOD, self.sock.recv_from(&mut self.buf)).await {
            Err(_) => {}
            Ok(Err(e)) => {
                if !self.link.failure(&e, self.index, false) {
                    log::warn!("mdns: receive failed: {e}");
                    tokio::time::sleep(MIN_REPLY_GAP).await;
                }
            }
            Ok(Ok((n, SocketAddr::V6(src)))) => {
                self.link.works(self.index);
                if src.scope_id() == self.index && Some(*src.ip()) != self.own {
                    let any = self.instances.feed(&self.buf[..n], *src.ip());
                    self.heard += any as u64;
                }
            }
            Ok(Ok(_)) => {}
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn drop_address_forgets_own_old_address() {
        let me: Ipv6Addr = "fe80::1".parse().unwrap();
        let other: Ipv6Addr = "fe80::2".parse().unwrap();
        let svc = |inst: &str, host: &str, a| Service::new("_airdrop._tcp.local", inst, host, a, 8770, "flags=1").response(true);
        let mut i = Instances::new("_airdrop._tcp.local");
        i.feed(&svc("aaa", "aaa.local", me), me);
        i.feed(&svc("bbb", "bbb.local", other), other);
        assert_eq!(i.devices(Duration::from_secs(60)).len(), 2);
        i.drop_address(me);
        let left = i.devices(Duration::from_secs(60));
        assert_eq!(left.len(), 1);
        assert!(left.contains_key(&other));
    }

    #[test]
    fn link_backoff() {
        let down = std::io::Error::from_raw_os_error(10065);
        let other = std::io::Error::from_raw_os_error(10054);
        let mut l = LinkRetry::default();
        assert!(!l.failure(&other, 1, false));
        assert!(!l.faulted());
        for want in [1, 2, 4, 8, 8] {
            assert!(l.failure(&down, 1, false));
            assert_eq!(l.delay, Some(Duration::from_secs(want)));
        }
        assert!(l.faulted() && l.paused());
        l.works(1);
        assert!(!l.faulted() && !l.paused());
    }
    #[test]
    fn service_round_trip() {
        let a: Ipv6Addr = "fe80::1234".parse().unwrap();
        let s = Service::new("_airdrop._tcp.local", "abcdef123456", "abcdef123456.local", a, 8771, "flags=1019");
        let mut inst = Instances::new("_airdrop._tcp.local");
        assert!(inst.feed(&s.response(true), "fe80::9".parse().unwrap()));
        let d = inst.devices(Duration::from_secs(20));
        assert_eq!(d.get(&a), Some(&8771));
        let q = query(&inst.questions());
        let (qs, qu) = questions(&q);
        assert!(!qu && qs.contains(&("_airdrop._tcp.local".to_string(), TYPE_PTR)));
    }
}
