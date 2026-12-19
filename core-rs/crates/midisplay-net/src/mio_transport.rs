//! Production `TransportIo` on `mio::Poll` + `socket2` sockets.
//!
//! * TCP: non-blocking, `TCP_NODELAY`, `SO_KEEPALIVE`, 4 MiB buffers on the bulk port 49529,
//!   `AF41` marking on the control port 49528; IPv4 and IPv6 (dual-stack listeners).
//! * UDP: non-blocking, `SO_BROADCAST`, `SO_REUSEADDR`, 1 MiB receive buffer on media port
//!   49530, per-send best-effort DSCP (permission / unsupported errors are ignored).
//! * Reads are buffered internally (edge-triggered `mio` events are fully drained), so a
//!   `TcpReadable` event always corresponds to bytes retrievable through
//!   [`TransportIoExt::recv_tcp`].
//! * `UdpReadable` is edge-triggered: callers must drain [`TransportIoExt::recv_udp`] until it
//!   returns `WouldBlock`.
//!
//! The `TransportIo` trait itself has no receive methods; [`TransportIoExt`] adds them (plus
//! `close_tcp` and address introspection) and is implemented by both [`MioTransport`] and the
//! in-memory [`crate::loopback::LoopbackTransport`].

use crate::{ConnId, Dscp, IoEvent, ListenerId, NicId, NicInfo, NicTier, TransportIo, UdpId};
use midisplay_proto::{PORT_BULK_TCP, PORT_CONTROL_TCP, PORT_MEDIA_UDP};
use mio::net::{TcpListener, TcpStream, UdpSocket};
use mio::{Events, Interest, Poll, Token};
use socket2::{Domain, Protocol, SockRef, Socket, Type};
use std::collections::HashMap;
use std::io::{self, Read, Write};
use std::net::{IpAddr, Ipv4Addr, Ipv6Addr, SocketAddr};
use std::time::Duration;

/// Receive-side companion of [`TransportIo`].
pub trait TransportIoExt: TransportIo {
    /// Copies buffered bytes of `c` into `buf`. `Ok(0)` = orderly EOF after the buffer drained
    /// (a `TcpClosed` event follows); `WouldBlock` = nothing buffered right now.
    fn recv_tcp(&mut self, c: ConnId, buf: &mut [u8]) -> io::Result<usize>;
    /// Receives one datagram; `WouldBlock` when the socket queue is empty. IPv4-mapped
    /// IPv6 peers are reported as plain IPv4.
    fn recv_udp(&mut self, u: UdpId, buf: &mut [u8]) -> io::Result<(usize, SocketAddr)>;
    /// Closes a connection locally (no `TcpClosed` event is generated for local closes).
    fn close_tcp(&mut self, c: ConnId);
    /// Local address of a listener.
    fn listener_addr(&self, l: ListenerId) -> io::Result<SocketAddr>;
    /// Local address of a UDP socket.
    fn udp_local_addr(&self, u: UdpId) -> io::Result<SocketAddr>;
    /// Remote address of a connection.
    fn tcp_peer_addr(&self, c: ConnId) -> io::Result<SocketAddr>;
}

const KIND_SHIFT: u32 = 28;
const ID_MASK: usize = (1 << KIND_SHIFT) - 1;
const KIND_LISTENER: usize = 1;
const KIND_CONN: usize = 2;
const KIND_UDP: usize = 3;

/// Per-connection receive buffer cap (backpressure on the kernel socket beyond it).
pub const RX_BUFFER_CAP: usize = 8 * 1024 * 1024;
/// Per-connection pending-transmit cap (`send_tcp` returns `WouldBlock` beyond it).
pub const TX_BUFFER_CAP: usize = 32 * 1024 * 1024;
const BULK_SOCKET_BUF: usize = 4 * 1024 * 1024;
const MEDIA_RCVBUF: usize = 1024 * 1024;

fn token(kind: usize, id: u32) -> Token {
    Token((kind << KIND_SHIFT) | id as usize)
}

fn in_progress(e: &io::Error) -> bool {
    const EINPROGRESS: i32 = if cfg!(windows) {
        10036
    } else if cfg!(any(
        target_os = "macos",
        target_os = "ios",
        target_os = "freebsd",
        target_os = "netbsd",
        target_os = "openbsd"
    )) {
        36
    } else {
        115
    };
    e.kind() == io::ErrorKind::WouldBlock
        || matches!(e.raw_os_error(), Some(c) if c == EINPROGRESS || c == 10035)
}

/// Best-effort DSCP marking; unsupported / permission errors are ignored.
fn mark_dscp(sock: &SockRef<'_>, ipv6: bool, dscp: Dscp) -> bool {
    let tos = u32::from(dscp as u8) << 2;
    if ipv6 {
        #[cfg(any(
            target_os = "linux",
            target_os = "macos",
            target_os = "android",
            target_os = "freebsd"
        ))]
        {
            return sock.set_tclass_v6(tos).is_ok();
        }
        #[cfg(not(any(
            target_os = "linux",
            target_os = "macos",
            target_os = "android",
            target_os = "freebsd"
        )))]
        {
            return false;
        }
    }
    sock.set_tos(tos).is_ok()
}

struct Listener {
    sock: TcpListener,
    port: u16,
}

struct Conn {
    stream: TcpStream,
    rx: Vec<u8>,
    rx_off: usize,
    tx: Vec<u8>,
    tx_off: usize,
    connecting: bool,
    eof: bool,
    failed: bool,
    v6: bool,
}

impl Conn {
    fn new(stream: TcpStream, connecting: bool, v6: bool) -> Self {
        Self {
            stream,
            rx: Vec::new(),
            rx_off: 0,
            tx: Vec::new(),
            tx_off: 0,
            connecting,
            eof: false,
            failed: false,
            v6,
        }
    }

    fn rx_len(&self) -> usize {
        self.rx.len() - self.rx_off
    }

    fn fill(&mut self) {
        if self.rx_off > 0 && self.rx_off == self.rx.len() {
            self.rx.clear();
            self.rx_off = 0;
        }
        let mut tmp = [0u8; 16 * 1024];
        while self.rx_len() < RX_BUFFER_CAP && !self.eof {
            match self.stream.read(&mut tmp) {
                Ok(0) => self.eof = true,
                Ok(n) => self.rx.extend_from_slice(&tmp[..n]),
                Err(e) if e.kind() == io::ErrorKind::WouldBlock => break,
                Err(e) if e.kind() == io::ErrorKind::Interrupted => {}
                Err(_) => {
                    self.eof = true;
                    self.failed = true;
                }
            }
        }
    }

    fn flush(&mut self) {
        while self.tx_off < self.tx.len() && !self.failed {
            match self.stream.write(&self.tx[self.tx_off..]) {
                Ok(0) => break,
                Ok(n) => self.tx_off += n,
                Err(e) if e.kind() == io::ErrorKind::WouldBlock => break,
                Err(e) if e.kind() == io::ErrorKind::Interrupted => {}
                Err(_) => {
                    self.failed = true;
                    self.eof = true;
                }
            }
        }
        if self.tx_off == self.tx.len() {
            self.tx.clear();
            self.tx_off = 0;
        }
    }

    /// Resolves a pending non-blocking connect.
    fn check_connected(&mut self) {
        match self.stream.take_error() {
            Ok(None) => match self.stream.peer_addr() {
                Ok(_) => self.connecting = false,
                Err(e) if e.kind() == io::ErrorKind::NotConnected => {}
                Err(_) => {
                    self.failed = true;
                    self.eof = true;
                }
            },
            Ok(Some(_)) | Err(_) => {
                self.failed = true;
                self.eof = true;
            }
        }
    }
}

struct Udp {
    sock: UdpSocket,
    v6: bool,
    dscp: Dscp,
}

/// Production transport: one `mio::Poll` multiplexing all listeners, connections and sockets.
pub struct MioTransport {
    poll: Poll,
    events: Events,
    listeners: HashMap<u32, Listener>,
    conns: HashMap<u32, Conn>,
    udps: HashMap<u32, Udp>,
    next_id: u32,
    nics: Vec<(NicInfo, Option<IpAddr>)>,
}

impl MioTransport {
    /// Creates the transport with a single default NIC (`NicId(0)`, tier `WiredLan`,
    /// unbound). Shells should replace it via [`Self::set_nics`] with the real, classified
    /// interface list (see `nic::classify_nic_tier`).
    pub fn new() -> io::Result<Self> {
        Ok(Self {
            poll: Poll::new()?,
            events: Events::with_capacity(256),
            listeners: HashMap::new(),
            conns: HashMap::new(),
            udps: HashMap::new(),
            next_id: 1,
            nics: vec![(
                NicInfo {
                    id: NicId(0),
                    name: "default".to_string(),
                    tier: NicTier::WiredLan,
                    link_speed_mbps: 0,
                    is_wired: true,
                },
                None,
            )],
        })
    }

    /// Replaces the NIC table. Each entry optionally carries the local IP used to bind
    /// outbound sockets when the NIC is chosen via `tcp_connect(.., via)` / `udp_bind(.., Some)`.
    pub fn set_nics(&mut self, nics: Vec<(NicInfo, Option<IpAddr>)>) {
        self.nics = nics;
    }

    fn alloc_id(&mut self) -> u32 {
        let id = self.next_id;
        self.next_id = (self.next_id + 1) & (ID_MASK as u32);
        if self.next_id == 0 {
            self.next_id = 1;
        }
        id
    }

    fn nic_ip(&self, via: NicId) -> io::Result<Option<IpAddr>> {
        self.nics
            .iter()
            .find(|(n, _)| n.id == via)
            .map(|(_, ip)| *ip)
            .ok_or_else(|| io::Error::new(io::ErrorKind::NotFound, "unknown NIC"))
    }

    fn tune_tcp(sock: &Socket, local_port: u16) {
        let _ = sock.set_nodelay(true);
        let _ = sock.set_keepalive(true);
        if local_port == PORT_BULK_TCP {
            let _ = sock.set_send_buffer_size(BULK_SOCKET_BUF);
            let _ = sock.set_recv_buffer_size(BULK_SOCKET_BUF);
        }
    }

    /// Binds a TCP listener on an explicit address (`port 0` allowed).
    pub fn tcp_listen_on(&mut self, addr: SocketAddr) -> io::Result<ListenerId> {
        let sock = Socket::new(Domain::for_address(addr), Type::STREAM, Some(Protocol::TCP))?;
        sock.set_reuse_address(true)?;
        if addr.is_ipv6() && addr.ip().is_unspecified() {
            let _ = sock.set_only_v6(false);
        }
        sock.set_nonblocking(true)?;
        sock.bind(&addr.into())?;
        sock.listen(1024)?;
        let port = sock
            .local_addr()?
            .as_socket()
            .map_or(addr.port(), |a| a.port());
        let mut l = TcpListener::from_std(sock.into());
        let id = self.alloc_id();
        self.poll
            .registry()
            .register(&mut l, token(KIND_LISTENER, id), Interest::READABLE)?;
        self.listeners.insert(id, Listener { sock: l, port });
        Ok(ListenerId(id))
    }

    /// Binds a UDP socket on an explicit address (`port 0` allowed).
    pub fn udp_bind_on(&mut self, addr: SocketAddr) -> io::Result<UdpId> {
        let sock = Socket::new(Domain::for_address(addr), Type::DGRAM, Some(Protocol::UDP))?;
        sock.set_reuse_address(true)?;
        let _ = sock.set_broadcast(true);
        if addr.is_ipv6() && addr.ip().is_unspecified() {
            let _ = sock.set_only_v6(false);
        }
        if addr.port() == PORT_MEDIA_UDP {
            let _ = sock.set_recv_buffer_size(MEDIA_RCVBUF);
        }
        sock.set_nonblocking(true)?;
        sock.bind(&addr.into())?;
        let mut u = UdpSocket::from_std(sock.into());
        let id = self.alloc_id();
        self.poll
            .registry()
            .register(&mut u, token(KIND_UDP, id), Interest::READABLE)?;
        self.udps.insert(
            id,
            Udp {
                sock: u,
                v6: addr.is_ipv6(),
                dscp: Dscp::Cs0,
            },
        );
        Ok(UdpId(id))
    }

    /// Sets the DSCP class of an established TCP connection (best effort).
    pub fn set_tcp_dscp(&mut self, c: ConnId, dscp: Dscp) -> bool {
        self.conns
            .get(&c.0)
            .is_some_and(|conn| mark_dscp(&SockRef::from(&conn.stream), conn.v6, dscp))
    }

    /// Closes a listener.
    pub fn close_listener(&mut self, l: ListenerId) {
        if let Some(mut lis) = self.listeners.remove(&l.0) {
            let _ = self.poll.registry().deregister(&mut lis.sock);
        }
    }

    /// Closes a UDP socket.
    pub fn close_udp(&mut self, u: UdpId) {
        if let Some(mut s) = self.udps.remove(&u.0) {
            let _ = self.poll.registry().deregister(&mut s.sock);
        }
    }

    /// Number of open TCP connections (diagnostics / tests).
    pub fn connection_count(&self) -> usize {
        self.conns.len()
    }

    fn register_conn(&mut self, stream: TcpStream, connecting: bool, v6: bool) -> io::Result<u32> {
        let id = self.alloc_id();
        let mut stream = stream;
        self.poll.registry().register(
            &mut stream,
            token(KIND_CONN, id),
            Interest::READABLE | Interest::WRITABLE,
        )?;
        self.conns.insert(id, Conn::new(stream, connecting, v6));
        Ok(id)
    }

    fn accept_all(&mut self, lid: u32, out: &mut Vec<IoEvent>) {
        loop {
            let Some(l) = self.listeners.get(&lid) else {
                return;
            };
            let port = l.port;
            let (stream, peer) = match l.sock.accept() {
                Ok(x) => x,
                Err(e) if e.kind() == io::ErrorKind::Interrupted => continue,
                Err(_) => return,
            };
            let sref = SockRef::from(&stream);
            let _ = sref.set_nodelay(true);
            let _ = sref.set_keepalive(true);
            if port == PORT_BULK_TCP {
                let _ = sref.set_send_buffer_size(BULK_SOCKET_BUF);
                let _ = sref.set_recv_buffer_size(BULK_SOCKET_BUF);
            }
            let v6 = peer.is_ipv6();
            if port == PORT_CONTROL_TCP {
                mark_dscp(&sref, v6, Dscp::Af41);
            }
            let peer = SocketAddr::new(peer.ip().to_canonical(), peer.port());
            if let Ok(id) = self.register_conn(stream, false, v6) {
                // Data may already be queued: edge-triggered readiness fires on registration
                // for non-empty sockets, so no extra work is needed here.
                out.push(IoEvent::TcpAccepted {
                    listener: ListenerId(lid),
                    conn: ConnId(id),
                    peer,
                });
            }
        }
    }

    fn report_closed(&mut self, id: u32, out: &mut Vec<IoEvent>) {
        if let Some(mut c) = self.conns.remove(&id) {
            let _ = self.poll.registry().deregister(&mut c.stream);
            out.push(IoEvent::TcpClosed { conn: ConnId(id) });
        }
    }
}

impl TransportIo for MioTransport {
    fn nics(&self) -> Vec<NicInfo> {
        self.nics.iter().map(|(n, _)| n.clone()).collect()
    }

    fn tcp_listen(&mut self, port: u16) -> io::Result<ListenerId> {
        self.tcp_listen_on(SocketAddr::new(IpAddr::V6(Ipv6Addr::UNSPECIFIED), port))
            .or_else(|_| {
                self.tcp_listen_on(SocketAddr::new(IpAddr::V4(Ipv4Addr::UNSPECIFIED), port))
            })
    }

    fn tcp_connect(&mut self, to: SocketAddr, via: NicId) -> io::Result<ConnId> {
        let bind_ip = self.nic_ip(via)?;
        let sock = Socket::new(Domain::for_address(to), Type::STREAM, Some(Protocol::TCP))?;
        sock.set_nonblocking(true)?;
        Self::tune_tcp(&sock, to.port());
        if let Some(ip) = bind_ip {
            if ip.is_ipv4() == to.is_ipv4() {
                sock.bind(&SocketAddr::new(ip, 0).into())?;
            }
        }
        if to.port() == PORT_CONTROL_TCP {
            mark_dscp(&SockRef::from(&sock), to.is_ipv6(), Dscp::Af41);
        }
        match sock.connect(&to.into()) {
            Ok(()) => {}
            Err(e) if in_progress(&e) => {}
            Err(e) => return Err(e),
        }
        let stream = TcpStream::from_std(sock.into());
        let id = self.register_conn(stream, true, to.is_ipv6())?;
        Ok(ConnId(id))
    }

    fn udp_bind(&mut self, port: u16, via: Option<NicId>) -> io::Result<UdpId> {
        let ip = match via {
            Some(n) => self.nic_ip(n)?,
            None => None,
        };
        let ip = ip.unwrap_or(IpAddr::V4(Ipv4Addr::UNSPECIFIED));
        self.udp_bind_on(SocketAddr::new(ip, port))
    }

    fn send_tcp(&mut self, c: ConnId, frame: &[u8]) -> io::Result<usize> {
        let conn = self
            .conns
            .get_mut(&c.0)
            .ok_or_else(|| io::Error::from(io::ErrorKind::NotConnected))?;
        if conn.failed || conn.eof {
            return Err(io::Error::from(io::ErrorKind::BrokenPipe));
        }
        if conn.tx.len() - conn.tx_off + frame.len() > TX_BUFFER_CAP {
            return Err(io::Error::from(io::ErrorKind::WouldBlock));
        }
        conn.tx.extend_from_slice(frame);
        if !conn.connecting {
            conn.flush();
            if conn.failed {
                return Err(io::Error::from(io::ErrorKind::BrokenPipe));
            }
        }
        Ok(frame.len())
    }

    fn send_udp(
        &mut self,
        u: UdpId,
        to: SocketAddr,
        dgram: &[u8],
        dscp: Dscp,
    ) -> io::Result<usize> {
        let s = self
            .udps
            .get_mut(&u.0)
            .ok_or_else(|| io::Error::from(io::ErrorKind::NotConnected))?;
        if s.dscp != dscp {
            s.dscp = dscp;
            mark_dscp(&SockRef::from(&s.sock), s.v6, dscp);
        }
        let to = match (s.v6, to.ip()) {
            (true, IpAddr::V4(v4)) => SocketAddr::new(IpAddr::V6(v4.to_ipv6_mapped()), to.port()),
            _ => to,
        };
        s.sock.send_to(dgram, to)
    }

    fn poll(&mut self, timeout: Duration, out: &mut Vec<IoEvent>) -> io::Result<()> {
        // Deferred close notifications (EOF seen while unread bytes were buffered).
        let drained: Vec<u32> = self
            .conns
            .iter()
            .filter(|(_, c)| c.eof && c.rx_len() == 0)
            .map(|(id, _)| *id)
            .collect();
        for id in drained {
            self.report_closed(id, out);
        }
        let timeout = if out.is_empty() {
            timeout
        } else {
            Duration::ZERO
        };

        match self.poll.poll(&mut self.events, Some(timeout)) {
            Ok(()) => {}
            Err(e) if e.kind() == io::ErrorKind::Interrupted => return Ok(()),
            Err(e) => return Err(e),
        }
        let evs: Vec<(usize, u32, bool, bool, bool)> = self
            .events
            .iter()
            .map(|e| {
                let t = e.token().0;
                (
                    t >> KIND_SHIFT,
                    (t & ID_MASK) as u32,
                    e.is_readable() || e.is_read_closed(),
                    e.is_writable(),
                    e.is_error() || e.is_write_closed(),
                )
            })
            .collect();
        for (kind, id, readable, writable, errored) in evs {
            match kind {
                KIND_LISTENER => self.accept_all(id, out),
                KIND_UDP => {
                    if readable && self.udps.contains_key(&id) {
                        out.push(IoEvent::UdpReadable { socket: UdpId(id) });
                    }
                }
                KIND_CONN => {
                    let Some(c) = self.conns.get_mut(&id) else {
                        continue;
                    };
                    if c.connecting && (writable || errored) {
                        c.check_connected();
                    }
                    if !c.connecting && !c.failed && (writable || errored) {
                        c.flush();
                    }
                    if readable || errored || c.failed {
                        c.fill();
                    }
                    let has_data = c.rx_len() > 0;
                    let dead = c.eof && !has_data;
                    if has_data {
                        out.push(IoEvent::TcpReadable { conn: ConnId(id) });
                    }
                    if dead {
                        self.report_closed(id, out);
                    }
                }
                _ => {}
            }
        }
        Ok(())
    }
}

impl TransportIoExt for MioTransport {
    fn recv_tcp(&mut self, c: ConnId, buf: &mut [u8]) -> io::Result<usize> {
        let conn = self
            .conns
            .get_mut(&c.0)
            .ok_or_else(|| io::Error::from(io::ErrorKind::NotConnected))?;
        if conn.rx_len() == 0 && !conn.eof {
            conn.fill();
        }
        let n = conn.rx_len().min(buf.len());
        if n > 0 {
            buf[..n].copy_from_slice(&conn.rx[conn.rx_off..conn.rx_off + n]);
            conn.rx_off += n;
            if conn.rx_off == conn.rx.len() {
                conn.rx.clear();
                conn.rx_off = 0;
                if !conn.eof {
                    conn.fill();
                }
            } else if conn.rx_off > RX_BUFFER_CAP / 2 {
                conn.rx.drain(..conn.rx_off);
                conn.rx_off = 0;
            }
            return Ok(n);
        }
        if conn.eof {
            return Ok(0);
        }
        Err(io::Error::from(io::ErrorKind::WouldBlock))
    }

    fn recv_udp(&mut self, u: UdpId, buf: &mut [u8]) -> io::Result<(usize, SocketAddr)> {
        let s = self
            .udps
            .get(&u.0)
            .ok_or_else(|| io::Error::from(io::ErrorKind::NotConnected))?;
        loop {
            match s.sock.recv_from(buf) {
                Ok((n, from)) => {
                    return Ok((n, SocketAddr::new(from.ip().to_canonical(), from.port())))
                }
                Err(e) if e.kind() == io::ErrorKind::Interrupted => {}
                Err(e) => return Err(e),
            }
        }
    }

    fn close_tcp(&mut self, c: ConnId) {
        if let Some(mut conn) = self.conns.remove(&c.0) {
            let _ = self.poll.registry().deregister(&mut conn.stream);
        }
    }

    fn listener_addr(&self, l: ListenerId) -> io::Result<SocketAddr> {
        self.listeners
            .get(&l.0)
            .ok_or_else(|| io::Error::from(io::ErrorKind::NotFound))?
            .sock
            .local_addr()
    }

    fn udp_local_addr(&self, u: UdpId) -> io::Result<SocketAddr> {
        self.udps
            .get(&u.0)
            .ok_or_else(|| io::Error::from(io::ErrorKind::NotFound))?
            .sock
            .local_addr()
    }

    fn tcp_peer_addr(&self, c: ConnId) -> io::Result<SocketAddr> {
        self.conns
            .get(&c.0)
            .ok_or_else(|| io::Error::from(io::ErrorKind::NotFound))?
            .stream
            .peer_addr()
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::drr::{BulkPriority, DrrScheduler};
    use crate::framer::{seal_early_frame, seal_mdf3_frame, TcpStreamFramer};
    use crate::mdh2::{
        negotiate_as_initiator, negotiate_as_responder, ClientHello, HandshakePolicy,
        PeerVersionMemory, ProtoVersion, ServerHello,
    };
    use crate::mdp1::{decode_mdc1_verified, demux_discovery, encode_mdc1, DiscoveryDatagram};
    use crate::media::{demux_media, MediaDatagram};
    use midisplay_clock::Mdc1ProbeBody;
    use midisplay_crypto::{AeadSession, CipherSuiteId};
    use midisplay_proto::Mda2FrameHeader;
    use std::time::Instant;

    fn lo(port: u16) -> SocketAddr {
        SocketAddr::new(IpAddr::V4(Ipv4Addr::LOCALHOST), port)
    }

    /// Polls `t` until `pred` is satisfied by collected events or 5 s elapse.
    fn pump<T: TransportIo>(
        t: &mut T,
        evs: &mut Vec<IoEvent>,
        mut pred: impl FnMut(&[IoEvent]) -> bool,
    ) {
        let deadline = Instant::now() + Duration::from_secs(5);
        while !pred(evs) {
            assert!(Instant::now() < deadline, "timeout; events: {evs:?}");
            t.poll(Duration::from_millis(20), evs).unwrap();
        }
    }

    fn read_all(
        t: &mut MioTransport,
        peer: &mut MioTransport,
        c: ConnId,
        want: usize,
        evs: &mut Vec<IoEvent>,
    ) -> Vec<u8> {
        let mut peer_ev = Vec::new();
        let mut got = Vec::new();
        let deadline = Instant::now() + Duration::from_secs(5);
        let mut buf = [0u8; 4096];
        while got.len() < want {
            assert!(
                Instant::now() < deadline,
                "read timeout {}/{}",
                got.len(),
                want
            );
            match t.recv_tcp(c, &mut buf) {
                Ok(0) => break,
                Ok(n) => got.extend_from_slice(&buf[..n]),
                Err(e) if e.kind() == io::ErrorKind::WouldBlock => {
                    peer.poll(Duration::from_millis(1), &mut peer_ev).unwrap();
                    t.poll(Duration::from_millis(5), evs).unwrap();
                }
                Err(e) => panic!("{e}"),
            }
        }
        got
    }

    #[test]
    fn default_nic_and_unknown_nic_rejected() {
        let mut t = MioTransport::new().unwrap();
        assert_eq!(t.nics().len(), 1);
        let err = t.tcp_connect(lo(1), NicId(42)).unwrap_err();
        assert_eq!(err.kind(), io::ErrorKind::NotFound);
        assert!(t.udp_bind(0, Some(NicId(42))).is_err());
    }

    #[test]
    fn tcp_end_to_end_sticky_handshake_and_encrypted_frames_over_real_sockets() {
        let mut srv = MioTransport::new().unwrap();
        let mut cli = MioTransport::new().unwrap();
        let l = srv.tcp_listen_on(lo(0)).unwrap();
        let addr = srv.listener_addr(l).unwrap();
        let c = cli.tcp_connect(addr, NicId(0)).unwrap();

        // Client sends MDH2 client_hello, then immediately the first EARLY packet and a
        // second frame in the same flight (sticky TCP segment).
        let ch =
            ClientHello::v2("control", "h-client", "cli", "macos", 1).with_v3(0xFF, &[5u8; 32]);
        let k1 = [0x11u8; 32];
        let k2 = [0x22u8; 32];
        let mut cs = AeadSession::from_raw_keys(CipherSuiteId::ChaCha20Poly1305, k1, k2);
        let mut ss = AeadSession::from_raw_keys(CipherSuiteId::ChaCha20Poly1305, k2, k1);
        let mut flight = ch.encode_frame().unwrap();
        flight.extend(seal_early_frame(&mut cs, 0x01, 0, b"{\"tsMs\":7}").unwrap());
        flight.extend(seal_mdf3_frame(&mut cs, 0x10, 0, 0, &[7u8; 5000]).unwrap());
        assert_eq!(cli.send_tcp(c, &flight).unwrap(), flight.len());

        let mut sev = Vec::new();
        pump(&mut srv, &mut sev, |e| {
            e.iter().any(|x| matches!(x, IoEvent::TcpAccepted { .. }))
        });
        let (sconn, peer) = sev
            .iter()
            .find_map(|e| match e {
                IoEvent::TcpAccepted { conn, peer, .. } => Some((*conn, *peer)),
                _ => None,
            })
            .unwrap();
        assert!(peer.ip().is_loopback());
        assert_eq!(srv.tcp_peer_addr(sconn).unwrap().ip(), peer.ip());

        // Server drains with the framer: no byte of the first packet may be lost.
        let mut cev0 = Vec::new();
        let mut framer = TcpStreamFramer::new();
        let mut hello = None;
        let mut msgs = Vec::new();
        let deadline = Instant::now() + Duration::from_secs(5);
        let mut buf = [0u8; 1024];
        while msgs.len() < 2 {
            assert!(Instant::now() < deadline);
            match srv.recv_tcp(sconn, &mut buf) {
                Ok(n) if n > 0 => framer.push(&buf[..n]),
                Ok(_) => break,
                Err(e) if e.kind() == io::ErrorKind::WouldBlock => {
                    cli.poll(Duration::from_millis(1), &mut cev0).unwrap();
                    srv.poll(Duration::from_millis(10), &mut sev).unwrap();
                }
                Err(e) => panic!("{e}"),
            }
            if hello.is_none() {
                if let Some(h) = framer.next_handshake_frame().unwrap() {
                    hello = Some(h);
                    framer.begin_encrypted();
                }
            }
            if hello.is_some() {
                while let Some(m) = framer.next_message(&mut ss).unwrap() {
                    msgs.push(m);
                }
            }
        }
        let got = ClientHello::from_json(&hello.unwrap().json).unwrap();
        let n =
            negotiate_as_responder(&got, &HandshakePolicy::default(), &PeerVersionMemory::new())
                .unwrap();
        assert_eq!(n.version, ProtoVersion::V3);
        assert_eq!(msgs[0].msg_type, 0x01);
        assert_eq!(msgs[0].payload, b"{\"tsMs\":7}");
        assert_eq!(msgs[1].payload.len(), 5000);

        // Reply path: server_hello back to the client.
        let sh = ServerHello::accepted(&n, "h-srv", "srv", "windows", 1, 2, 0xFF, &[6u8; 32]);
        srv.send_tcp(sconn, &sh.encode_frame().unwrap()).unwrap();
        let mut cev = Vec::new();
        pump(&mut cli, &mut cev, |e| {
            e.iter().any(|x| matches!(x, IoEvent::TcpReadable { .. }))
        });
        let raw = read_all(&mut cli, &mut srv, c, 8, &mut cev);
        let mut f2 = TcpStreamFramer::new();
        f2.push(&raw);
        let mut more = vec![0u8; 4096];
        while let Ok(k) = cli.recv_tcp(c, &mut more) {
            if k == 0 {
                break;
            }
            f2.push(&more[..k]);
        }
        let sh_frame = f2.next_handshake_frame().unwrap().unwrap();
        let sh2 = ServerHello::from_json(&sh_frame.json).unwrap();
        let out = negotiate_as_initiator(
            3,
            &sh2,
            &HandshakePolicy::default(),
            &PeerVersionMemory::new(),
        )
        .unwrap();
        assert_eq!(out.peer_noise_pub, Some([6u8; 32]));
    }

    #[test]
    fn large_transfer_backpressure_and_eof_close_events() {
        let mut srv = MioTransport::new().unwrap();
        let mut cli = MioTransport::new().unwrap();
        let l = srv.tcp_listen_on(lo(0)).unwrap();
        let c = cli
            .tcp_connect(srv.listener_addr(l).unwrap(), NicId(0))
            .unwrap();
        let payload: Vec<u8> = (0..3_000_000u32).map(|i| (i % 251) as u8).collect();
        cli.send_tcp(c, &payload).unwrap();

        let mut sev = Vec::new();
        pump(&mut srv, &mut sev, |e| {
            e.iter().any(|x| matches!(x, IoEvent::TcpAccepted { .. }))
        });
        let sconn = sev
            .iter()
            .find_map(|e| match e {
                IoEvent::TcpAccepted { conn, .. } => Some(*conn),
                _ => None,
            })
            .unwrap();
        // Drive both sides so the client's queued bytes flush while the server drains.
        let mut got = Vec::new();
        let mut cev = Vec::new();
        let deadline = Instant::now() + Duration::from_secs(10);
        let mut buf = vec![0u8; 65536];
        while got.len() < payload.len() {
            assert!(Instant::now() < deadline, "got {}", got.len());
            cli.poll(Duration::from_millis(1), &mut cev).unwrap();
            srv.poll(Duration::from_millis(1), &mut sev).unwrap();
            match srv.recv_tcp(sconn, &mut buf) {
                Ok(0) => break,
                Ok(n) => got.extend_from_slice(&buf[..n]),
                Err(e) if e.kind() == io::ErrorKind::WouldBlock => {}
                Err(e) => panic!("{e}"),
            }
        }
        assert_eq!(got, payload);

        // Client closes: server sees EOF (Ok(0)) and a TcpClosed event.
        sev.clear();
        cli.close_tcp(c);
        pump(&mut srv, &mut sev, |e| {
            e.iter().any(|x| matches!(x, IoEvent::TcpClosed { .. }))
        });
        assert!(sev.contains(&IoEvent::TcpClosed { conn: sconn }));
        assert_eq!(srv.connection_count(), 0);
    }

    #[test]
    fn connect_refused_reports_closed() {
        // grab a free port then release it so nobody listens there
        let port = {
            let s = std::net::TcpListener::bind("127.0.0.1:0").unwrap();
            s.local_addr().unwrap().port()
        };
        let mut cli = MioTransport::new().unwrap();
        let c = match cli.tcp_connect(lo(port), NicId(0)) {
            Ok(c) => c,
            // some kernels refuse a loopback connect synchronously
            Err(e) => {
                assert_eq!(e.kind(), io::ErrorKind::ConnectionRefused);
                return;
            }
        };
        let _ = cli.send_tcp(c, b"hello");
        let mut ev = Vec::new();
        pump(&mut cli, &mut ev, |e| {
            e.iter().any(|x| matches!(x, IoEvent::TcpClosed { .. }))
        });
        assert!(ev.contains(&IoEvent::TcpClosed { conn: c }));
    }

    #[test]
    fn udp_end_to_end_mdc1_mdp1_and_mda_demux_over_real_sockets() {
        let mut a = MioTransport::new().unwrap();
        let mut b = MioTransport::new().unwrap();
        let ua = a.udp_bind_on(lo(0)).unwrap();
        let ub = b.udp_bind_on(lo(0)).unwrap();
        let addr_a = a.udp_local_addr(ua).unwrap();
        let addr_b = b.udp_local_addr(ub).unwrap();

        // MDC1 ping a -> b, authenticated; b answers with a pong.
        let key = [0x5au8; 32];
        let ping = encode_mdc1(&key, &Mdc1ProbeBody::ping(1234), 0xA, 0xB);
        assert_eq!(a.send_udp(ua, addr_b, &ping, Dscp::Ef).unwrap(), 37);
        let mut bev = Vec::new();
        pump(&mut b, &mut bev, |e| {
            e.iter().any(|x| matches!(x, IoEvent::UdpReadable { .. }))
        });
        let mut buf = [0u8; 2048];
        let (n, from) = b.recv_udp(ub, &mut buf).unwrap();
        assert_eq!(from, addr_a);
        let DiscoveryDatagram::Mdc1 { body, .. } = demux_discovery(&buf[..n]).unwrap() else {
            panic!("expected MDC1");
        };
        assert_eq!(body, Mdc1ProbeBody::ping(1234));
        decode_mdc1_verified(&key, &buf[..n], 0xA, 0xB).unwrap();
        assert_eq!(
            b.recv_udp(ub, &mut buf).unwrap_err().kind(),
            io::ErrorKind::WouldBlock
        );
        let pong = encode_mdc1(&key, &Mdc1ProbeBody::pong(1234, 1300, 1310), 0xB, 0xA);
        b.send_udp(ub, from, &pong, Dscp::Ef).unwrap();
        let mut aev = Vec::new();
        pump(&mut a, &mut aev, |e| !e.is_empty());
        let (n, _) = a.recv_udp(ua, &mut buf).unwrap();
        let back = decode_mdc1_verified(&key, &buf[..n], 0xB, 0xA).unwrap();
        assert_eq!(back, Mdc1ProbeBody::pong(1234, 1300, 1310));

        // MDA2 media datagram demux on the same style of socket.
        let hdr = Mda2FrameHeader {
            ver_flags_codec: 0x98,
            stream_kind: 1,
            frame_samples: 240,
            source_host_short_id: 0x4679_AD09,
            seq_num: 9,
            unified_capture_ts_us: 1,
            group_playout_delay_us: 0,
            sync_epoch: 1,
            sync_flags: 0x10,
            clk_epoch_low8: 0,
            auth_tag64: [0; 8],
        };
        let mut dg = hdr.encode_to_array().to_vec();
        dg.extend_from_slice(&[0u8; 960]);
        a.send_udp(ua, addr_b, &dg, Dscp::Cs1).unwrap();
        bev.clear();
        pump(&mut b, &mut bev, |e| !e.is_empty());
        let (n, _) = b.recv_udp(ub, &mut buf).unwrap();
        assert!(matches!(
            demux_media(&buf[..n]).unwrap(),
            MediaDatagram::Mda2 { header, .. } if header.seq_num == 9
        ));
    }

    #[test]
    fn udp_ipv4_destination_through_dual_stack_v6_socket_is_mapped() {
        let mut a = MioTransport::new().unwrap();
        let mut b = MioTransport::new().unwrap();
        let Ok(ua) = a.udp_bind_on(SocketAddr::new(IpAddr::V6(Ipv6Addr::UNSPECIFIED), 0)) else {
            return; // IPv6 unavailable in this environment
        };
        let ub = b.udp_bind_on(lo(0)).unwrap();
        let port_b = b.udp_local_addr(ub).unwrap().port();
        a.send_udp(ua, lo(port_b), b"MDK1....", Dscp::Ef).unwrap();
        let mut ev = Vec::new();
        pump(&mut b, &mut ev, |e| !e.is_empty());
        let mut buf = [0u8; 64];
        let (n, from) = b.recv_udp(ub, &mut buf).unwrap();
        assert_eq!(&buf[..n], b"MDK1....");
        assert!(from.ip().is_loopback());
    }

    #[test]
    fn ipv6_tcp_loopback_when_available() {
        let mut srv = MioTransport::new().unwrap();
        let Ok(l) = srv.tcp_listen_on(SocketAddr::new(IpAddr::V6(Ipv6Addr::LOCALHOST), 0)) else {
            return;
        };
        let addr = srv.listener_addr(l).unwrap();
        let mut cli = MioTransport::new().unwrap();
        let c = cli.tcp_connect(addr, NicId(0)).unwrap();
        cli.send_tcp(c, b"v6!").unwrap();
        let mut ev = Vec::new();
        pump(&mut srv, &mut ev, |e| {
            e.iter().any(|x| matches!(x, IoEvent::TcpAccepted { .. }))
        });
        let sconn = ev
            .iter()
            .find_map(|e| match e {
                IoEvent::TcpAccepted { conn, .. } => Some(*conn),
                _ => None,
            })
            .unwrap();
        assert_eq!(read_all(&mut srv, &mut cli, sconn, 3, &mut ev), b"v6!");
    }

    #[test]
    fn default_listen_is_reachable_on_ipv4_loopback_and_dscp_hooks_never_fail() {
        let mut srv = MioTransport::new().unwrap();
        let l = srv.tcp_listen(0).unwrap();
        let port = srv.listener_addr(l).unwrap().port();
        let mut cli = MioTransport::new().unwrap();
        let c = cli.tcp_connect(lo(port), NicId(0)).unwrap();
        cli.send_tcp(c, b"x").unwrap();
        let mut ev = Vec::new();
        pump(&mut srv, &mut ev, |e| {
            e.iter().any(|x| matches!(x, IoEvent::TcpAccepted { .. }))
        });
        // best-effort calls must not panic / error out the caller
        let _ = cli.set_tcp_dscp(c, Dscp::Af41);
        let u = srv.udp_bind(0, None).unwrap();
        let tgt = SocketAddr::new(
            IpAddr::V4(Ipv4Addr::LOCALHOST),
            srv.udp_local_addr(u).unwrap().port(),
        );
        for d in [Dscp::Ef, Dscp::Af41, Dscp::Cs1, Dscp::Cs0] {
            srv.send_udp(u, tgt, b"p", d).unwrap();
        }
        srv.close_udp(u);
        srv.close_listener(l);
        assert!(srv.listener_addr(l).is_err());
    }

    #[test]
    fn drr_scheduler_drives_bulk_connection() {
        let mut srv = MioTransport::new().unwrap();
        let mut cli = MioTransport::new().unwrap();
        let l = srv.tcp_listen_on(lo(0)).unwrap();
        let c = cli
            .tcp_connect(srv.listener_addr(l).unwrap(), NicId(0))
            .unwrap();
        let mut drr = DrrScheduler::new();
        drr.enqueue(BulkPriority::P2, 3, vec![2u8; 100]);
        drr.enqueue(BulkPriority::P0, 1, vec![0u8; 100]);
        drr.enqueue(BulkPriority::P1, 2, vec![1u8; 100]);
        let mut wire = Vec::new();
        while let Some(f) = drr.dequeue() {
            cli.send_tcp(c, &f.data).unwrap();
            wire.push(f.data[0]);
        }
        assert_eq!(wire[0], 0);
        let mut sev = Vec::new();
        pump(&mut srv, &mut sev, |e| {
            e.iter().any(|x| matches!(x, IoEvent::TcpAccepted { .. }))
        });
        let sconn = sev
            .iter()
            .find_map(|e| match e {
                IoEvent::TcpAccepted { conn, .. } => Some(*conn),
                _ => None,
            })
            .unwrap();
        assert_eq!(
            read_all(&mut srv, &mut cli, sconn, 300, &mut sev).len(),
            300
        );
    }

    #[test]
    fn operations_on_unknown_handles_error_cleanly() {
        let mut t = MioTransport::new().unwrap();
        let mut b = [0u8; 4];
        assert!(t.send_tcp(ConnId(9), b"x").is_err());
        assert!(t.recv_tcp(ConnId(9), &mut b).is_err());
        assert!(t.recv_udp(UdpId(9), &mut b).is_err());
        assert!(t.send_udp(UdpId(9), lo(1), b"x", Dscp::Cs0).is_err());
        assert!(t.listener_addr(ListenerId(9)).is_err());
        assert!(t.udp_local_addr(UdpId(9)).is_err());
        assert!(t.tcp_peer_addr(ConnId(9)).is_err());
        t.close_tcp(ConnId(9));
        let mut ev = Vec::new();
        t.poll(Duration::from_millis(1), &mut ev).unwrap();
        assert!(ev.is_empty());
    }
}
