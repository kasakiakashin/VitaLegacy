// iroh-vita3k-ffi: zero-config P2P transport for the VitaLegacy / Vita3K ad-hoc tunnel.
//
// The emulator already has an ad-hoc tunnel that speaks the VitaLegacy relay protocol
// (UDP for datagrams and control, TCP for PTP streams) to a relay server. This crate carries
// that protocol over iroh (QUIC with hole punching and the public n0 relays as fallback):
//
// * Host: runs the relay server on the loopback (C++ side) and accepts iroh connections with
//   ALPN "vita3k-adhoc/1". Each peer gets its own loopback UDP socket towards the relay server,
//   and each of its QUIC bi-streams becomes a loopback TCP connection to it. The relay server
//   is the star hub: it replicates broadcasts (PDP to FF:FF:FF:FF:FF:FF, Adhocctl and Matching
//   discovery) to every member.
// * Client: connects with the ticket and exposes a loopback UDP + TCP port pair that looks like
//   a relay server to the local tunnel.
//
// Wire format on the control stream (the first bi-stream a client opens):
//   u32 big-endian length (of type + payload), u8 type, payload
// The relay datagrams (which carry PDP, PTP control, Adhocctl and Matching traffic) go as QUIC
// datagrams when they fit, otherwise as MSG_DATAGRAM frames. PTP data streams are separate
// bi-streams that start with the byte STREAM_MARKER.
//
// All the networking runs on a private tokio runtime; the C API never blocks for long.

use std::{
    collections::HashMap,
    ffi::{c_char, CStr},
    net::SocketAddr,
    str::FromStr,
    sync::{
        atomic::{AtomicU32, AtomicU64, Ordering},
        Arc, Mutex, OnceLock,
    },
    time::{Duration, Instant},
};

use anyhow::{anyhow, bail, Context, Result};
use bytes::Bytes;
use iroh::{
    endpoint::{presets, Connection, RecvStream, SendStream},
    Endpoint, EndpointId,
};
use iroh_tickets::endpoint::EndpointTicket;
use tokio::{
    io::AsyncWriteExt,
    net::{TcpListener, TcpStream, UdpSocket},
    runtime::Runtime,
    sync::mpsc,
    task::JoinHandle,
    time::timeout,
};

const ALPN: &[u8] = b"vita3k-adhoc/1";

const MSG_HELLO: u8 = 1; // nickname (UTF-8)
const MSG_PEER_SYNC: u8 = 2; // u8 count, count * (u8 is_host, u8 path, u16 rtt_ms, u8 len, nick, u8 len, id)
const MSG_DATAGRAM: u8 = 3; // one relay-protocol datagram (PDP / PTP control / Adhocctl / Matching)
const MSG_PING: u8 = 4; // u64 timestamp (ms)
const MSG_PONG: u8 = 5; // echo of the ping payload

const STREAM_MARKER: u8 = 0x53;
const MAX_FRAME: usize = 128 * 1024;
const MAX_PEERS: usize = 3; // 4 players including the host
const HEARTBEAT: Duration = Duration::from_secs(2);
const PEER_TIMEOUT: Duration = Duration::from_secs(12);
// The relay protocol's DATA packets ("VL" + type 5) are unreliable game datagrams
const RELAY_DATA_TYPE: u8 = 5;

pub const IVF_STATE_IDLE: i32 = 0;
pub const IVF_STATE_STARTING: i32 = 1;
pub const IVF_STATE_READY: i32 = 2;
pub const IVF_STATE_ERROR: i32 = 3;

pub const IVF_ROLE_NONE: i32 = 0;
pub const IVF_ROLE_HOST: i32 = 1;
pub const IVF_ROLE_CLIENT: i32 = 2;

pub const IVF_PATH_UNKNOWN: i32 = 0;
pub const IVF_PATH_DIRECT: i32 = 1;
pub const IVF_PATH_RELAY: i32 = 2;

#[repr(C)]
pub struct IvfPeerInfo {
    pub nickname: [c_char; 32],
    pub id: [c_char; 16],
    pub is_host: i32,
    pub is_self: i32,
    pub path: i32,
    pub rtt_ms: i32,
}

#[derive(Clone, Default)]
struct PeerView {
    nickname: String,
    id: String,
    is_host: bool,
    is_self: bool,
    path: i32,
    rtt_ms: i32,
}

struct HostPeer {
    nickname: String,
    conn: Connection,
    ping_rtt_ms: Arc<AtomicU32>,
}

#[derive(Default)]
struct Session {
    generation: u64,
    role: i32,
    state: i32,
    error: String,
    ticket: String,
    local_port: u16,
    nickname: String,
    endpoint: Option<Endpoint>,
    tasks: Vec<JoinHandle<()>>,
    // host
    host_peers: HashMap<EndpointId, HostPeer>,
    // client
    host_conn: Option<Connection>,
    host_ping_rtt: Option<Arc<AtomicU32>>,
    synced_peers: Vec<PeerView>,
}

static RUNTIME: OnceLock<Runtime> = OnceLock::new();
static SESSION: OnceLock<Mutex<Session>> = OnceLock::new();
static GENERATION: AtomicU64 = AtomicU64::new(0);

fn rt() -> &'static Runtime {
    RUNTIME.get_or_init(|| {
        tokio::runtime::Builder::new_multi_thread()
            .worker_threads(2)
            .thread_name("iroh-adhoc")
            .enable_all()
            .build()
            .expect("tokio runtime")
    })
}

fn session() -> std::sync::MutexGuard<'static, Session> {
    SESSION
        .get_or_init(|| Mutex::new(Session::default()))
        .lock()
        .unwrap_or_else(|e| e.into_inner())
}

/// Runs f on the session if it is still the given generation
fn with_gen<R>(generation: u64, f: impl FnOnce(&mut Session) -> R) -> Option<R> {
    let mut s = session();
    if s.generation != generation {
        return None;
    }
    Some(f(&mut s))
}

fn set_error(generation: u64, msg: String) {
    with_gen(generation, |s| {
        s.state = IVF_STATE_ERROR;
        s.error = msg;
    });
}

fn start_time() -> Instant {
    static T: OnceLock<Instant> = OnceLock::new();
    *T.get_or_init(Instant::now)
}

fn now_ms() -> u64 {
    start_time().elapsed().as_millis() as u64
}

fn short_id(id: &EndpointId) -> String {
    id.to_string().chars().take(10).collect()
}

fn clean_nick(s: &str) -> String {
    let mut out: String = s.chars().filter(|c| !c.is_control()).collect();
    while out.len() > 31 {
        out.pop();
    }
    if out.is_empty() {
        out = "Player".into();
    }
    out
}

fn path_info(conn: &Connection) -> (i32, i32) {
    let paths = conn.paths();
    for p in paths.iter() {
        if p.is_selected() {
            let kind = if p.is_relay() { IVF_PATH_RELAY } else { IVF_PATH_DIRECT };
            return (kind, p.rtt().as_millis().min(i32::MAX as u128) as i32);
        }
    }
    (IVF_PATH_UNKNOWN, -1)
}

// ---------------------------------------------------------------- framing

fn frame(kind: u8, payload: &[u8]) -> Vec<u8> {
    let mut f = Vec::with_capacity(5 + payload.len());
    f.extend_from_slice(&((payload.len() + 1) as u32).to_be_bytes());
    f.push(kind);
    f.extend_from_slice(payload);
    f
}

async fn read_frame(recv: &mut RecvStream) -> Result<(u8, Vec<u8>)> {
    let mut len = [0u8; 4];
    recv.read_exact(&mut len).await?;
    let len = u32::from_be_bytes(len) as usize;
    if len == 0 || len > MAX_FRAME {
        bail!("bad frame length {len}");
    }
    let mut buf = vec![0u8; len];
    recv.read_exact(&mut buf).await?;
    let kind = buf.remove(0);
    Ok((kind, buf))
}

/// Writes queued frames to the control stream
fn spawn_writer(mut send: SendStream, mut rx: mpsc::Receiver<Vec<u8>>) -> JoinHandle<()> {
    tokio::spawn(async move {
        while let Some(f) = rx.recv().await {
            if send.write_all(&f).await.is_err() {
                break;
            }
        }
        let _ = send.finish();
    })
}

/// Sends a relay-protocol packet to the other side: game data as a QUIC datagram when it fits,
/// everything else (and what does not fit) reliably on the control stream.
fn send_packet(conn: &Connection, tx: &mpsc::Sender<Vec<u8>>, pkt: &[u8]) {
    let is_data = pkt.len() >= 3 && pkt[0] == b'V' && pkt[1] == b'L' && pkt[2] == RELAY_DATA_TYPE;
    if is_data {
        if let Some(max) = conn.max_datagram_size() {
            if pkt.len() <= max && conn.send_datagram(Bytes::copy_from_slice(pkt)).is_ok() {
                return;
            }
        }
    }
    let _ = tx.try_send(frame(MSG_DATAGRAM, pkt));
}

/// Pipes a loopback TCP connection and a QUIC bi-stream into each other
async fn bridge(tcp: TcpStream, mut send: SendStream, mut recv: RecvStream) {
    let _ = tcp.set_nodelay(true);
    let (mut tr, mut tw) = tcp.into_split();
    let up = async {
        let _ = tokio::io::copy(&mut tr, &mut send).await;
        let _ = send.finish();
    };
    let down = async {
        let _ = tokio::io::copy(&mut recv, &mut tw).await;
        let _ = tw.shutdown().await;
    };
    tokio::join!(up, down);
}

fn encode_peer_sync(peers: &[PeerView]) -> Vec<u8> {
    let mut p = vec![peers.len().min(255) as u8];
    for v in peers.iter().take(255) {
        p.push(v.is_host as u8);
        p.push(v.path as u8);
        p.extend_from_slice(&(v.rtt_ms.clamp(0, 65535) as u16).to_be_bytes());
        let n = v.nickname.as_bytes();
        p.push(n.len().min(255) as u8);
        p.extend_from_slice(&n[..n.len().min(255)]);
        let i = v.id.as_bytes();
        p.push(i.len().min(255) as u8);
        p.extend_from_slice(&i[..i.len().min(255)]);
    }
    p
}

fn decode_peer_sync(mut p: &[u8]) -> Option<Vec<PeerView>> {
    fn take<'a>(p: &mut &'a [u8], n: usize) -> Option<&'a [u8]> {
        if p.len() < n {
            return None;
        }
        let (a, b) = p.split_at(n);
        *p = b;
        Some(a)
    }
    let count = take(&mut p, 1)?[0];
    let mut out = Vec::new();
    for _ in 0..count {
        let h = take(&mut p, 4)?;
        let nl = take(&mut p, 1)?[0] as usize;
        let nick = String::from_utf8_lossy(take(&mut p, nl)?).into_owned();
        let il = take(&mut p, 1)?[0] as usize;
        let id = String::from_utf8_lossy(take(&mut p, il)?).into_owned();
        out.push(PeerView {
            nickname: nick,
            id,
            is_host: h[0] != 0,
            is_self: false,
            path: h[1] as i32,
            rtt_ms: u16::from_be_bytes([h[2], h[3]]) as i32,
        });
    }
    Some(out)
}

/// The peer list as the host sees it
fn host_view(s: &Session) -> Vec<PeerView> {
    let mut v = vec![PeerView {
        nickname: s.nickname.clone(),
        id: s.endpoint.as_ref().map(|e| short_id(&e.id())).unwrap_or_default(),
        is_host: true,
        is_self: true,
        path: IVF_PATH_UNKNOWN,
        rtt_ms: 0,
    }];
    for (id, p) in &s.host_peers {
        let (path, mut rtt) = path_info(&p.conn);
        if rtt < 0 {
            rtt = p.ping_rtt_ms.load(Ordering::Relaxed) as i32;
        }
        v.push(PeerView {
            nickname: p.nickname.clone(),
            id: short_id(id),
            is_host: false,
            is_self: false,
            path,
            rtt_ms: rtt,
        });
    }
    v
}

// ---------------------------------------------------------------- host

async fn host_main(generation: u64, relay_port: u16) -> Result<()> {
    let ep = Endpoint::builder(presets::N0)
        .alpns(vec![ALPN.to_vec()])
        .bind()
        .await
        .context("could not open the iroh endpoint")?;
    with_gen(generation, |s| s.endpoint = Some(ep.clone())).ok_or_else(|| anyhow!("stopped"))?;

    // Wait for a home relay (needed for hole punching and as fallback); go on anyway after a while
    let _ = timeout(Duration::from_secs(10), ep.online()).await;
    let ticket = EndpointTicket::new(ep.addr()).to_string();
    with_gen(generation, |s| {
        s.ticket = ticket;
        s.state = IVF_STATE_READY;
    });

    while let Some(incoming) = ep.accept().await {
        tokio::spawn(async move {
            let conn = match timeout(Duration::from_secs(20), incoming).await {
                Ok(Ok(c)) => c,
                _ => return,
            };
            if conn.alpn() != ALPN {
                conn.close(1u32.into(), b"bad alpn");
                return;
            }
            let _ = host_serve_peer(generation, relay_port, conn).await;
        });
    }
    Ok(())
}

async fn host_serve_peer(generation: u64, relay_port: u16, conn: Connection) -> Result<()> {
    let remote = conn.remote_id();
    let (send, mut recv) = timeout(Duration::from_secs(15), conn.accept_bi()).await??;
    let (kind, payload) = timeout(Duration::from_secs(15), read_frame(&mut recv)).await??;
    if kind != MSG_HELLO {
        bail!("expected hello");
    }
    let nickname = clean_nick(&String::from_utf8_lossy(&payload));

    let ping_rtt = Arc::new(AtomicU32::new(0));
    let accepted = with_gen(generation, |s| {
        if s.host_peers.len() >= MAX_PEERS && !s.host_peers.contains_key(&remote) {
            return None;
        }
        s.host_peers.insert(
            remote,
            HostPeer {
                nickname: nickname.clone(),
                conn: conn.clone(),
                ping_rtt_ms: ping_rtt.clone(),
            },
        );
        Some(s.nickname.clone())
    })
    .flatten();
    let Some(host_nick) = accepted else {
        conn.close(2u32.into(), b"room full");
        bail!("room full");
    };

    let result = host_peer_loop(generation, relay_port, &conn, send, recv, &host_nick, ping_rtt).await;

    with_gen(generation, |s| {
        if s.host_peers.get(&remote).map(|p| p.conn.stable_id()) == Some(conn.stable_id()) {
            s.host_peers.remove(&remote);
        }
    });
    conn.close(0u32.into(), b"bye");
    result
}

async fn host_peer_loop(
    generation: u64,
    relay_port: u16,
    conn: &Connection,
    send: SendStream,
    mut recv: RecvStream,
    host_nick: &str,
    ping_rtt: Arc<AtomicU32>,
) -> Result<()> {
    let (tx, rx) = mpsc::channel::<Vec<u8>>(4096);
    let writer = spawn_writer(send, rx);
    let _ = tx.send(frame(MSG_HELLO, host_nick.as_bytes())).await;

    let udp = UdpSocket::bind("127.0.0.1:0").await?;
    udp.connect(("127.0.0.1", relay_port)).await?;
    let udp = Arc::new(udp);
    let last_seen = Arc::new(AtomicU64::new(now_ms()));

    let mut tasks: Vec<JoinHandle<()>> = vec![writer];

    // relay server -> peer
    {
        let (udp, conn, tx) = (udp.clone(), conn.clone(), tx.clone());
        tasks.push(tokio::spawn(async move {
            let mut buf = vec![0u8; 70_000];
            while let Ok(n) = udp.recv(&mut buf).await {
                send_packet(&conn, &tx, &buf[..n]);
            }
        }));
    }
    // peer datagrams -> relay server
    {
        let (udp, conn, seen) = (udp.clone(), conn.clone(), last_seen.clone());
        tasks.push(tokio::spawn(async move {
            while let Ok(d) = conn.read_datagram().await {
                seen.store(now_ms(), Ordering::Relaxed);
                let _ = udp.send(&d).await;
            }
        }));
    }
    // PTP streams -> loopback TCP connections to the relay server
    {
        let conn = conn.clone();
        tasks.push(tokio::spawn(async move {
            while let Ok((send, mut recv)) = conn.accept_bi().await {
                tokio::spawn(async move {
                    let mut marker = [0u8; 1];
                    if recv.read_exact(&mut marker).await.is_err() || marker[0] != STREAM_MARKER {
                        return;
                    }
                    if let Ok(tcp) = TcpStream::connect(("127.0.0.1", relay_port)).await {
                        bridge(tcp, send, recv).await;
                    }
                });
            }
        }));
    }
    // heartbeat + peer list sync
    {
        let tx = tx.clone();
        tasks.push(tokio::spawn(async move {
            loop {
                let _ = tx.try_send(frame(MSG_PING, &now_ms().to_be_bytes()));
                let view = {
                    let s = session();
                    if s.generation != generation {
                        break;
                    }
                    host_view(&s)
                };
                let _ = tx.try_send(frame(MSG_PEER_SYNC, &encode_peer_sync(&view)));
                tokio::time::sleep(HEARTBEAT).await;
            }
        }));
    }

    // control stream reader (this task), with the liveness check
    let result = loop {
        let next = timeout(Duration::from_secs(1), read_frame(&mut recv)).await;
        match next {
            Err(_) => {
                let idle = now_ms().saturating_sub(last_seen.load(Ordering::Relaxed));
                if idle > PEER_TIMEOUT.as_millis() as u64 {
                    break Err(anyhow!("peer timed out"));
                }
                continue;
            }
            Ok(Err(e)) => break Err(e),
            Ok(Ok((kind, payload))) => {
                last_seen.store(now_ms(), Ordering::Relaxed);
                match kind {
                    MSG_DATAGRAM => {
                        let _ = udp.send(&payload).await;
                    }
                    MSG_PING => {
                        let _ = tx.try_send(frame(MSG_PONG, &payload));
                    }
                    MSG_PONG if payload.len() == 8 => {
                        let sent = u64::from_be_bytes(payload[..8].try_into().unwrap());
                        ping_rtt.store(now_ms().saturating_sub(sent) as u32, Ordering::Relaxed);
                    }
                    _ => {}
                }
            }
        }
    };
    for t in tasks {
        t.abort();
    }
    result
}

// ---------------------------------------------------------------- client

async fn client_main(generation: u64, ticket: String, nickname: String) -> Result<()> {
    let ticket = EndpointTicket::from_str(ticket.trim()).map_err(|e| anyhow!("invalid ticket: {e}"))?;
    let ep = Endpoint::builder(presets::N0)
        .bind()
        .await
        .context("could not open the iroh endpoint")?;
    with_gen(generation, |s| s.endpoint = Some(ep.clone())).ok_or_else(|| anyhow!("stopped"))?;

    let conn = timeout(Duration::from_secs(40), ep.connect(ticket.endpoint_addr().clone(), ALPN))
        .await
        .map_err(|_| anyhow!("timed out connecting to the host"))?
        .context("could not connect to the host")?;

    let (mut send, mut recv) = conn.open_bi().await?;
    send.write_all(&frame(MSG_HELLO, nickname.as_bytes())).await?;
    let (kind, payload) = timeout(Duration::from_secs(15), read_frame(&mut recv))
        .await
        .map_err(|_| anyhow!("the host did not answer (room full?)"))??;
    if kind != MSG_HELLO {
        bail!("unexpected answer from the host");
    }
    let host_nick = clean_nick(&String::from_utf8_lossy(&payload));

    // Loopback "relay server" for the local tunnel: UDP and TCP on the same port
    let (udp, tcp, port) = {
        let mut found = None;
        for _ in 0..32 {
            let udp = UdpSocket::bind("127.0.0.1:0").await?;
            let port = udp.local_addr()?.port();
            if let Ok(tcp) = TcpListener::bind(("127.0.0.1", port)).await {
                found = Some((udp, tcp, port));
                break;
            }
        }
        found.ok_or_else(|| anyhow!("could not bind a loopback port"))?
    };
    let udp = Arc::new(udp);

    let ping_rtt = Arc::new(AtomicU32::new(0));
    let host_id = short_id(&conn.remote_id());
    with_gen(generation, |s| {
        s.host_conn = Some(conn.clone());
        s.host_ping_rtt = Some(ping_rtt.clone());
        s.local_port = port;
        s.synced_peers = vec![PeerView {
            nickname: host_nick.clone(),
            id: host_id.clone(),
            is_host: true,
            ..Default::default()
        }];
        s.state = IVF_STATE_READY;
    })
    .ok_or_else(|| anyhow!("stopped"))?;

    let (tx, rx) = mpsc::channel::<Vec<u8>>(4096);
    let mut tasks: Vec<JoinHandle<()>> = vec![spawn_writer(send, rx)];
    let tunnel_addr: Arc<Mutex<Option<SocketAddr>>> = Arc::new(Mutex::new(None));
    let last_seen = Arc::new(AtomicU64::new(now_ms()));

    // local tunnel -> host
    {
        let (udp, conn, tx, addr) = (udp.clone(), conn.clone(), tx.clone(), tunnel_addr.clone());
        tasks.push(tokio::spawn(async move {
            let mut buf = vec![0u8; 70_000];
            while let Ok((n, from)) = udp.recv_from(&mut buf).await {
                *addr.lock().unwrap() = Some(from);
                send_packet(&conn, &tx, &buf[..n]);
            }
        }));
    }
    // host datagrams -> local tunnel
    {
        let (udp, conn, addr, seen) = (udp.clone(), conn.clone(), tunnel_addr.clone(), last_seen.clone());
        tasks.push(tokio::spawn(async move {
            while let Ok(d) = conn.read_datagram().await {
                seen.store(now_ms(), Ordering::Relaxed);
                let to = *addr.lock().unwrap();
                if let Some(to) = to {
                    let _ = udp.send_to(&d, to).await;
                }
            }
        }));
    }
    // local PTP stream connections -> QUIC bi-streams
    {
        let conn = conn.clone();
        tasks.push(tokio::spawn(async move {
            while let Ok((tcp, _)) = tcp.accept().await {
                let conn = conn.clone();
                tokio::spawn(async move {
                    if let Ok((mut send, recv)) = conn.open_bi().await {
                        if send.write_all(&[STREAM_MARKER]).await.is_ok() {
                            bridge(tcp, send, recv).await;
                        }
                    }
                });
            }
        }));
    }
    // heartbeat
    {
        let tx = tx.clone();
        tasks.push(tokio::spawn(async move {
            loop {
                let _ = tx.try_send(frame(MSG_PING, &now_ms().to_be_bytes()));
                tokio::time::sleep(HEARTBEAT).await;
            }
        }));
    }

    let result = loop {
        let next = timeout(Duration::from_secs(1), read_frame(&mut recv)).await;
        match next {
            Err(_) => {
                let idle = now_ms().saturating_sub(last_seen.load(Ordering::Relaxed));
                if idle > PEER_TIMEOUT.as_millis() as u64 {
                    break Err(anyhow!("lost the connection to the host (timeout)"));
                }
                if with_gen(generation, |_| ()).is_none() {
                    break Ok(());
                }
            }
            Ok(Err(_)) => break Err(anyhow!("the host closed the room")),
            Ok(Ok((kind, payload))) => {
                last_seen.store(now_ms(), Ordering::Relaxed);
                match kind {
                    MSG_DATAGRAM => {
                        let to = *tunnel_addr.lock().unwrap();
                        if let Some(to) = to {
                            let _ = udp.send_to(&payload, to).await;
                        }
                    }
                    MSG_PING => {
                        let _ = tx.try_send(frame(MSG_PONG, &payload));
                    }
                    MSG_PONG if payload.len() == 8 => {
                        let sent = u64::from_be_bytes(payload[..8].try_into().unwrap());
                        ping_rtt.store(now_ms().saturating_sub(sent) as u32, Ordering::Relaxed);
                    }
                    MSG_PEER_SYNC => {
                        if let Some(list) = decode_peer_sync(&payload) {
                            with_gen(generation, |s| s.synced_peers = list);
                        }
                    }
                    _ => {}
                }
            }
        }
    };
    for t in tasks {
        t.abort();
    }
    conn.close(0u32.into(), b"bye");
    result
}

// ---------------------------------------------------------------- C API

unsafe fn cstr(p: *const c_char) -> String {
    if p.is_null() {
        return String::new();
    }
    CStr::from_ptr(p).to_string_lossy().into_owned()
}

fn copy_out(s: &str, buf: *mut c_char, len: usize) -> usize {
    if buf.is_null() || len == 0 {
        return s.len();
    }
    let bytes = s.as_bytes();
    let n = bytes.len().min(len - 1);
    unsafe {
        std::ptr::copy_nonoverlapping(bytes.as_ptr() as *const c_char, buf, n);
        *buf.add(n) = 0;
    }
    s.len()
}

fn fill_fixed<const N: usize>(dst: &mut [c_char; N], s: &str) {
    let b = s.as_bytes();
    let n = b.len().min(N - 1);
    for (i, c) in b[..n].iter().enumerate() {
        dst[i] = *c as c_char;
    }
    dst[n] = 0;
}

fn begin(role: i32, nickname: String) -> u64 {
    ivf_stop();
    let generation = GENERATION.fetch_add(1, Ordering::SeqCst) + 1;
    let mut s = session();
    *s = Session {
        generation,
        role,
        state: IVF_STATE_STARTING,
        nickname: clean_nick(&nickname),
        ..Default::default()
    };
    generation
}

/// Starts hosting a room. relay_port: loopback port of the VitaLegacy relay server the peers
/// are bridged to. Non-blocking: poll ivf_state() until IVF_STATE_READY, then read the ticket.
#[no_mangle]
pub unsafe extern "C" fn ivf_host_start(relay_port: u16, nickname: *const c_char) -> i32 {
    let generation = begin(IVF_ROLE_HOST, cstr(nickname));
    let handle = rt().spawn(async move {
        if let Err(e) = host_main(generation, relay_port).await {
            set_error(generation, format!("{e:#}"));
        }
    });
    session().tasks.push(handle);
    1
}

/// Joins the room of a ticket. Non-blocking: poll ivf_state(); when ready,
/// ivf_local_port() is the loopback relay port for the ad-hoc tunnel.
#[no_mangle]
pub unsafe extern "C" fn ivf_join(ticket: *const c_char, nickname: *const c_char) -> i32 {
    let ticket = cstr(ticket);
    if EndpointTicket::from_str(ticket.trim()).is_err() {
        let generation = begin(IVF_ROLE_CLIENT, cstr(nickname));
        set_error(generation, "invalid ticket".into());
        return 0;
    }
    let nickname = cstr(nickname);
    let generation = begin(IVF_ROLE_CLIENT, nickname.clone());
    let nick = clean_nick(&nickname);
    let handle = rt().spawn(async move {
        let r = client_main(generation, ticket, nick).await;
        let msg = match r {
            Ok(()) => "disconnected".to_string(),
            Err(e) => format!("{e:#}"),
        };
        set_error(generation, msg);
    });
    session().tasks.push(handle);
    1
}

/// Checks a ticket without joining. 1 = valid.
#[no_mangle]
pub unsafe extern "C" fn ivf_ticket_valid(ticket: *const c_char) -> i32 {
    EndpointTicket::from_str(cstr(ticket).trim()).is_ok() as i32
}

/// Leaves / closes the room. Returns quickly (closing the endpoint waits at most 1 s).
#[no_mangle]
pub extern "C" fn ivf_stop() {
    let (tasks, endpoint, conns) = {
        let mut s = session();
        s.generation = GENERATION.fetch_add(1, Ordering::SeqCst) + 1;
        let tasks = std::mem::take(&mut s.tasks);
        let endpoint = s.endpoint.take();
        let mut conns: Vec<Connection> = s.host_peers.drain().map(|(_, p)| p.conn).collect();
        conns.extend(s.host_conn.take());
        s.role = IVF_ROLE_NONE;
        s.state = IVF_STATE_IDLE;
        s.ticket.clear();
        s.error.clear();
        s.local_port = 0;
        s.synced_peers.clear();
        s.host_ping_rtt = None;
        (tasks, endpoint, conns)
    };
    for c in &conns {
        c.close(0u32.into(), b"room closed");
    }
    for t in tasks {
        t.abort();
    }
    if let Some(ep) = endpoint {
        let _ = rt().block_on(async move { timeout(Duration::from_secs(1), ep.close()).await });
    }
}

#[no_mangle]
pub extern "C" fn ivf_state() -> i32 {
    session().state
}

#[no_mangle]
pub extern "C" fn ivf_role() -> i32 {
    session().role
}

/// Copies the room ticket (host, when ready). Returns its full length.
#[no_mangle]
pub unsafe extern "C" fn ivf_ticket(buf: *mut c_char, len: usize) -> usize {
    let t = session().ticket.clone();
    copy_out(&t, buf, len)
}

/// Copies the last error message. Returns its full length.
#[no_mangle]
pub unsafe extern "C" fn ivf_error(buf: *mut c_char, len: usize) -> usize {
    let e = session().error.clone();
    copy_out(&e, buf, len)
}

/// Client: the loopback port (UDP and TCP) to use as relay server address. 0 if not ready.
#[no_mangle]
pub extern "C" fn ivf_local_port() -> u16 {
    session().local_port
}

/// Client: how the connection to the host goes (IVF_PATH_*) and its RTT in ms (-1 unknown).
#[no_mangle]
pub unsafe extern "C" fn ivf_connection_info(path: *mut i32, rtt_ms: *mut i32) -> i32 {
    let s = session();
    let (p, mut r) = match &s.host_conn {
        Some(c) => path_info(c),
        None => (IVF_PATH_UNKNOWN, -1),
    };
    if r < 0 {
        if let Some(pr) = &s.host_ping_rtt {
            let v = pr.load(Ordering::Relaxed);
            if v > 0 {
                r = v as i32;
            }
        }
    }
    if !path.is_null() {
        *path = p;
    }
    if !rtt_ms.is_null() {
        *rtt_ms = r;
    }
    s.host_conn.is_some() as i32
}

/// Copies up to max entries of the room's player list (host first). Returns the player count.
#[no_mangle]
pub unsafe extern "C" fn ivf_peers(out: *mut IvfPeerInfo, max: usize) -> usize {
    let list = {
        let s = session();
        match s.role {
            IVF_ROLE_HOST if s.state == IVF_STATE_READY => host_view(&s),
            IVF_ROLE_CLIENT if s.state == IVF_STATE_READY => {
                let (path, rtt) = s.host_conn.as_ref().map(path_info).unwrap_or((IVF_PATH_UNKNOWN, -1));
                let mut list = s.synced_peers.clone();
                let mut found_self = false;
                for p in list.iter_mut() {
                    if p.is_host {
                        p.path = path;
                        if rtt >= 0 {
                            p.rtt_ms = rtt;
                        }
                    } else if !found_self && p.nickname == s.nickname {
                        // the host lists us too
                        p.is_self = true;
                        found_self = true;
                    }
                }
                list
            }
            _ => Vec::new(),
        }
    };
    if !out.is_null() {
        for (i, p) in list.iter().take(max).enumerate() {
            let o = &mut *out.add(i);
            fill_fixed(&mut o.nickname, &p.nickname);
            fill_fixed(&mut o.id, &p.id);
            o.is_host = p.is_host as i32;
            o.is_self = p.is_self as i32;
            o.path = p.path;
            o.rtt_ms = p.rtt_ms;
        }
    }
    list.len()
}
