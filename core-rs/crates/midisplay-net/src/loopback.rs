//! In-memory switch implementing [`TransportIo`] / [`TransportIoExt`] without real sockets
//! (deterministic multi-node tests; the `midisplay-sim` crate can wrap the same shape).
//!
//! Delivery is immediate and lossless: a `send_*` on one endpoint makes the data (and the
//! corresponding [`IoEvent`]) visible to the peer endpoint at its next `poll`.

use crate::mio_transport::TransportIoExt;
use crate::{ConnId, Dscp, IoEvent, ListenerId, NicId, NicInfo, NicTier, TransportIo, UdpId};
use std::collections::{HashMap, VecDeque};
use std::io;
use std::net::{IpAddr, Ipv4Addr, SocketAddr};
use std::sync::{Arc, Mutex, MutexGuard};
use std::time::Duration;

const EPHEMERAL_BASE: u16 = 40_000;

struct LConn {
    peer: Option<(usize, u32)>,
    rx: VecDeque<u8>,
    eof: bool,
    close_reported: bool,
    local: SocketAddr,
    remote: SocketAddr,
}

struct Ep {
    ip: IpAddr,
    nic: NicInfo,
    events: Vec<IoEvent>,
    conns: HashMap<u32, LConn>,
    listener_ports: HashMap<u32, u16>,
    udp_ports: HashMap<u32, u16>,
    udp_rx: HashMap<u32, VecDeque<(SocketAddr, Vec<u8>)>>,
    udp_dscp: HashMap<u32, Dscp>,
    next_id: u32,
}

#[derive(Default)]
struct Net {
    eps: Vec<Ep>,
    listeners: HashMap<(IpAddr, u16), (usize, u32)>,
    udps: HashMap<(IpAddr, u16), (usize, u32)>,
    next_port: u16,
}

impl Net {
    fn ephemeral(&mut self) -> u16 {
        let p = EPHEMERAL_BASE + self.next_port;
        self.next_port += 1;
        p
    }
}

/// Shared in-memory network; create endpoints with [`LoopbackNetwork::endpoint`].
#[derive(Clone, Default)]
pub struct LoopbackNetwork {
    inner: Arc<Mutex<Net>>,
}

impl LoopbackNetwork {
    pub fn new() -> Self {
        Self::default()
    }

    fn lock(&self) -> MutexGuard<'_, Net> {
        self.inner.lock().unwrap_or_else(|p| p.into_inner())
    }

    /// Adds a node with virtual address `ip` and a `WiredLan` NIC `NicId(0)`.
    pub fn endpoint(&self, ip: IpAddr) -> LoopbackTransport {
        self.endpoint_with_tier(ip, NicTier::WiredLan)
    }

    /// Adds a node whose single NIC reports `tier`.
    pub fn endpoint_with_tier(&self, ip: IpAddr, tier: NicTier) -> LoopbackTransport {
        let mut net = self.lock();
        let idx = net.eps.len();
        net.eps.push(Ep {
            ip,
            nic: NicInfo {
                id: NicId(0),
                name: format!("lo-{ip}"),
                tier,
                link_speed_mbps: 1000,
                is_wired: tier != NicTier::Wifi,
            },
            events: Vec::new(),
            conns: HashMap::new(),
            listener_ports: HashMap::new(),
            udp_ports: HashMap::new(),
            udp_rx: HashMap::new(),
            udp_dscp: HashMap::new(),
            next_id: 1,
        });
        LoopbackTransport {
            net: self.clone(),
            idx,
        }
    }

    /// Convenience: node `10.0.0.<last_octet>`.
    pub fn endpoint_v4(&self, last_octet: u8) -> LoopbackTransport {
        self.endpoint(IpAddr::V4(Ipv4Addr::new(10, 0, 0, last_octet)))
    }
}

/// One node attached to a [`LoopbackNetwork`].
pub struct LoopbackTransport {
    net: LoopbackNetwork,
    idx: usize,
}

fn err(k: io::ErrorKind) -> io::Error {
    io::Error::from(k)
}

impl LoopbackTransport {
    /// Virtual IP of this node.
    pub fn ip(&self) -> IpAddr {
        self.net.lock().eps[self.idx].ip
    }

    /// DSCP last used when sending from `u` (test visibility of the QoS hook).
    pub fn last_udp_dscp(&self, u: UdpId) -> Option<Dscp> {
        self.net.lock().eps[self.idx].udp_dscp.get(&u.0).copied()
    }

    /// Binds a UDP socket on an explicit port (`0` = ephemeral); alias of `udp_bind(port, None)`.
    pub fn bind_udp_port(&mut self, port: u16) -> io::Result<UdpId> {
        self.udp_bind(port, None)
    }
}

fn alloc(ep: &mut Ep) -> u32 {
    let id = ep.next_id;
    ep.next_id += 1;
    id
}

impl TransportIo for LoopbackTransport {
    fn nics(&self) -> Vec<NicInfo> {
        vec![self.net.lock().eps[self.idx].nic.clone()]
    }

    fn tcp_listen(&mut self, port: u16) -> io::Result<ListenerId> {
        let mut net = self.net.lock();
        let ip = net.eps[self.idx].ip;
        let port = if port == 0 { net.ephemeral() } else { port };
        if net.listeners.contains_key(&(ip, port)) {
            return Err(err(io::ErrorKind::AddrInUse));
        }
        let id = alloc(&mut net.eps[self.idx]);
        net.eps[self.idx].listener_ports.insert(id, port);
        net.listeners.insert((ip, port), (self.idx, id));
        Ok(ListenerId(id))
    }

    fn tcp_connect(&mut self, to: SocketAddr, via: NicId) -> io::Result<ConnId> {
        if via != NicId(0) {
            return Err(err(io::ErrorKind::NotFound));
        }
        let mut net = self.net.lock();
        let (sidx, lid) = *net
            .listeners
            .get(&(to.ip(), to.port()))
            .ok_or_else(|| err(io::ErrorKind::ConnectionRefused))?;
        let cport = net.ephemeral();
        let cip = net.eps[self.idx].ip;
        let client = SocketAddr::new(cip, cport);
        let cid = alloc(&mut net.eps[self.idx]);
        let sid = alloc(&mut net.eps[sidx]);
        net.eps[self.idx].conns.insert(
            cid,
            LConn {
                peer: Some((sidx, sid)),
                rx: VecDeque::new(),
                eof: false,
                close_reported: false,
                local: client,
                remote: to,
            },
        );
        net.eps[sidx].conns.insert(
            sid,
            LConn {
                peer: Some((self.idx, cid)),
                rx: VecDeque::new(),
                eof: false,
                close_reported: false,
                local: to,
                remote: client,
            },
        );
        net.eps[sidx].events.push(IoEvent::TcpAccepted {
            listener: ListenerId(lid),
            conn: ConnId(sid),
            peer: client,
        });
        Ok(ConnId(cid))
    }

    fn udp_bind(&mut self, port: u16, via: Option<NicId>) -> io::Result<UdpId> {
        if matches!(via, Some(n) if n != NicId(0)) {
            return Err(err(io::ErrorKind::NotFound));
        }
        let mut net = self.net.lock();
        let ip = net.eps[self.idx].ip;
        let port = if port == 0 { net.ephemeral() } else { port };
        if net.udps.contains_key(&(ip, port)) {
            return Err(err(io::ErrorKind::AddrInUse));
        }
        let id = alloc(&mut net.eps[self.idx]);
        let ep = &mut net.eps[self.idx];
        ep.udp_ports.insert(id, port);
        ep.udp_rx.insert(id, VecDeque::new());
        net.udps.insert((ip, port), (self.idx, id));
        Ok(UdpId(id))
    }

    fn send_tcp(&mut self, c: ConnId, frame: &[u8]) -> io::Result<usize> {
        let mut net = self.net.lock();
        let conn = net.eps[self.idx]
            .conns
            .get(&c.0)
            .ok_or_else(|| err(io::ErrorKind::NotConnected))?;
        if conn.eof {
            return Err(err(io::ErrorKind::BrokenPipe));
        }
        let (pidx, pid) = conn.peer.ok_or_else(|| err(io::ErrorKind::BrokenPipe))?;
        let peer = net.eps[pidx]
            .conns
            .get_mut(&pid)
            .ok_or_else(|| err(io::ErrorKind::BrokenPipe))?;
        peer.rx.extend(frame.iter().copied());
        net.eps[pidx]
            .events
            .push(IoEvent::TcpReadable { conn: ConnId(pid) });
        Ok(frame.len())
    }

    fn send_udp(
        &mut self,
        u: UdpId,
        to: SocketAddr,
        dgram: &[u8],
        dscp: Dscp,
    ) -> io::Result<usize> {
        let mut net = self.net.lock();
        let ep = &mut net.eps[self.idx];
        let port = *ep
            .udp_ports
            .get(&u.0)
            .ok_or_else(|| err(io::ErrorKind::NotConnected))?;
        let src = SocketAddr::new(ep.ip, port);
        ep.udp_dscp.insert(u.0, dscp);
        if let Some(&(didx, did)) = net.udps.get(&(to.ip(), to.port())) {
            let dst = &mut net.eps[didx];
            if let Some(q) = dst.udp_rx.get_mut(&did) {
                q.push_back((src, dgram.to_vec()));
                dst.events.push(IoEvent::UdpReadable { socket: UdpId(did) });
            }
        }
        Ok(dgram.len())
    }

    fn poll(&mut self, _timeout: Duration, out: &mut Vec<IoEvent>) -> io::Result<()> {
        let mut net = self.net.lock();
        out.append(&mut net.eps[self.idx].events);
        Ok(())
    }
}

impl TransportIoExt for LoopbackTransport {
    fn recv_tcp(&mut self, c: ConnId, buf: &mut [u8]) -> io::Result<usize> {
        let mut net = self.net.lock();
        let ep = &mut net.eps[self.idx];
        let conn = ep
            .conns
            .get_mut(&c.0)
            .ok_or_else(|| err(io::ErrorKind::NotConnected))?;
        let n = conn.rx.len().min(buf.len());
        for slot in buf.iter_mut().take(n) {
            *slot = conn.rx.pop_front().unwrap_or(0);
        }
        if n > 0 {
            if conn.rx.is_empty() && conn.eof && !conn.close_reported {
                conn.close_reported = true;
                ep.events.push(IoEvent::TcpClosed { conn: c });
            }
            return Ok(n);
        }
        if conn.eof {
            return Ok(0);
        }
        Err(err(io::ErrorKind::WouldBlock))
    }

    fn recv_udp(&mut self, u: UdpId, buf: &mut [u8]) -> io::Result<(usize, SocketAddr)> {
        let mut net = self.net.lock();
        let q = net.eps[self.idx]
            .udp_rx
            .get_mut(&u.0)
            .ok_or_else(|| err(io::ErrorKind::NotConnected))?;
        let (from, data) = q
            .pop_front()
            .ok_or_else(|| err(io::ErrorKind::WouldBlock))?;
        let n = data.len().min(buf.len());
        buf[..n].copy_from_slice(&data[..n]);
        Ok((n, from))
    }

    fn close_tcp(&mut self, c: ConnId) {
        let mut net = self.net.lock();
        let Some(conn) = net.eps[self.idx].conns.remove(&c.0) else {
            return;
        };
        if let Some((pidx, pid)) = conn.peer {
            let pep = &mut net.eps[pidx];
            if let Some(p) = pep.conns.get_mut(&pid) {
                p.eof = true;
                p.peer = None;
                if p.rx.is_empty() && !p.close_reported {
                    p.close_reported = true;
                    pep.events.push(IoEvent::TcpClosed { conn: ConnId(pid) });
                } else {
                    pep.events.push(IoEvent::TcpReadable { conn: ConnId(pid) });
                }
            }
        }
    }

    fn listener_addr(&self, l: ListenerId) -> io::Result<SocketAddr> {
        let net = self.net.lock();
        let ep = &net.eps[self.idx];
        let p = ep
            .listener_ports
            .get(&l.0)
            .ok_or_else(|| err(io::ErrorKind::NotFound))?;
        Ok(SocketAddr::new(ep.ip, *p))
    }

    fn udp_local_addr(&self, u: UdpId) -> io::Result<SocketAddr> {
        let net = self.net.lock();
        let ep = &net.eps[self.idx];
        let p = ep
            .udp_ports
            .get(&u.0)
            .ok_or_else(|| err(io::ErrorKind::NotFound))?;
        Ok(SocketAddr::new(ep.ip, *p))
    }

    fn tcp_peer_addr(&self, c: ConnId) -> io::Result<SocketAddr> {
        let net = self.net.lock();
        net.eps[self.idx]
            .conns
            .get(&c.0)
            .map(|c| c.remote)
            .ok_or_else(|| err(io::ErrorKind::NotFound))
    }
}

impl LoopbackTransport {
    /// Local address of a connection (diagnostics).
    pub fn tcp_local_addr(&self, c: ConnId) -> io::Result<SocketAddr> {
        self.net.lock().eps[self.idx]
            .conns
            .get(&c.0)
            .map(|c| c.local)
            .ok_or_else(|| err(io::ErrorKind::NotFound))
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::framer::{seal_mdf3_frame, TcpStreamFramer};
    use crate::mdh2::{
        negotiate_as_initiator, negotiate_as_responder, ClientHello, HandshakePolicy,
        PeerVersionMemory, ProtoVersion, ServerHello,
    };
    use crate::nic::{HeartbeatTracker, NicSelector};
    use midisplay_crypto::{AeadSession, CipherSuiteId};

    fn drain(t: &mut LoopbackTransport) -> Vec<IoEvent> {
        let mut v = Vec::new();
        t.poll(Duration::ZERO, &mut v).unwrap();
        v
    }

    #[test]
    fn two_node_v3_handshake_and_traffic_over_in_memory_switch() {
        let net = LoopbackNetwork::new();
        let mut a = net.endpoint_v4(1);
        let mut b = net.endpoint_v4(2);
        let l = b.tcp_listen(49528).unwrap();
        assert_eq!(b.listener_addr(l).unwrap().port(), 49528);
        let ca = a
            .tcp_connect(SocketAddr::new(b.ip(), 49528), NicId(0))
            .unwrap();
        let ev_b = drain(&mut b);
        let IoEvent::TcpAccepted { conn: cb, peer, .. } = ev_b[0].clone() else {
            panic!("{ev_b:?}")
        };
        assert_eq!(peer.ip(), a.ip());
        assert_eq!(a.tcp_peer_addr(ca).unwrap(), SocketAddr::new(b.ip(), 49528));
        assert_eq!(a.tcp_local_addr(ca).unwrap(), peer);

        let hello = ClientHello::v2("control", "id-a", "A", "macos", 1).with_v3(1, &[1u8; 32]);
        a.send_tcp(ca, &hello.encode_frame().unwrap()).unwrap();
        let mut fb = TcpStreamFramer::new();
        let mut buf = [0u8; 256];
        let ev = drain(&mut b);
        assert!(matches!(ev[0], IoEvent::TcpReadable { .. }));
        let n = b.recv_tcp(cb, &mut buf).unwrap();
        fb.push(&buf[..n]);
        let got = fb.next_handshake_frame().unwrap().unwrap();
        let neg = negotiate_as_responder(
            &ClientHello::from_json(&got.json).unwrap(),
            &HandshakePolicy::default(),
            &PeerVersionMemory::new(),
        )
        .unwrap();
        assert_eq!(neg.version, ProtoVersion::V3);
        let sh = ServerHello::accepted(&neg, "id-b", "B", "windows", 1, 2, 1, &[2u8; 32]);
        b.send_tcp(cb, &sh.encode_frame().unwrap()).unwrap();
        let mut fa = TcpStreamFramer::new();
        drain(&mut a);
        let n = a.recv_tcp(ca, &mut buf).unwrap();
        fa.push(&buf[..n]);
        let shf = fa.next_handshake_frame().unwrap().unwrap();
        let out = negotiate_as_initiator(
            3,
            &ServerHello::from_json(&shf.json).unwrap(),
            &HandshakePolicy::default(),
            &PeerVersionMemory::new(),
        )
        .unwrap();
        assert_eq!(out.version, ProtoVersion::V3);

        // encrypted traffic both ways
        let (k1, k2) = ([1u8; 32], [2u8; 32]);
        let mut sa = AeadSession::from_raw_keys(CipherSuiteId::ChaCha20Poly1305, k1, k2);
        let mut sb = AeadSession::from_raw_keys(CipherSuiteId::ChaCha20Poly1305, k2, k1);
        fa.begin_encrypted();
        fb.begin_encrypted();
        a.send_tcp(ca, &seal_mdf3_frame(&mut sa, 0x01, 0, 0, b"ping").unwrap())
            .unwrap();
        drain(&mut b);
        let n = b.recv_tcp(cb, &mut buf).unwrap();
        fb.push(&buf[..n]);
        assert_eq!(fb.next_message(&mut sb).unwrap().unwrap().payload, b"ping");
        b.send_tcp(cb, &seal_mdf3_frame(&mut sb, 0x02, 0, 0, b"pong").unwrap())
            .unwrap();
        drain(&mut a);
        let n = a.recv_tcp(ca, &mut buf).unwrap();
        fa.push(&buf[..n]);
        assert_eq!(fa.next_message(&mut sa).unwrap().unwrap().payload, b"pong");
        assert_eq!(
            a.recv_tcp(ca, &mut buf).unwrap_err().kind(),
            io::ErrorKind::WouldBlock
        );
    }

    #[test]
    fn close_notifies_peer_after_data_is_drained() {
        let net = LoopbackNetwork::new();
        let mut a = net.endpoint_v4(1);
        let mut b = net.endpoint_v4(2);
        b.tcp_listen(5000).unwrap();
        let ca = a
            .tcp_connect(SocketAddr::new(b.ip(), 5000), NicId(0))
            .unwrap();
        let IoEvent::TcpAccepted { conn: cb, .. } = drain(&mut b)[0].clone() else {
            panic!()
        };
        a.send_tcp(ca, b"bye").unwrap();
        a.close_tcp(ca);
        assert!(a.send_tcp(ca, b"x").is_err());
        let ev = drain(&mut b);
        assert!(!ev.iter().any(|e| matches!(e, IoEvent::TcpClosed { .. })));
        let mut buf = [0u8; 8];
        assert_eq!(b.recv_tcp(cb, &mut buf).unwrap(), 3);
        assert!(drain(&mut b).contains(&IoEvent::TcpClosed { conn: cb }));
        assert_eq!(b.recv_tcp(cb, &mut buf).unwrap(), 0);
        assert!(b.send_tcp(cb, b"x").is_err());
    }

    #[test]
    fn refused_inuse_unknown_nic_and_udp_semantics() {
        let net = LoopbackNetwork::new();
        let mut a = net.endpoint_v4(1);
        let mut b = net.endpoint_with_tier(IpAddr::V4(Ipv4Addr::new(10, 0, 0, 2)), NicTier::Wifi);
        assert_eq!(b.nics()[0].tier, NicTier::Wifi);
        assert_eq!(
            a.tcp_connect(SocketAddr::new(b.ip(), 1), NicId(0))
                .unwrap_err()
                .kind(),
            io::ErrorKind::ConnectionRefused
        );
        assert!(a.tcp_connect(SocketAddr::new(b.ip(), 1), NicId(3)).is_err());
        a.tcp_listen(7).unwrap();
        assert_eq!(
            a.tcp_listen(7).unwrap_err().kind(),
            io::ErrorKind::AddrInUse
        );

        let ua = a.bind_udp_port(49530).unwrap();
        let ub = b.udp_bind(0, Some(NicId(0))).unwrap();
        assert!(b.udp_bind(0, Some(NicId(5))).is_err());
        assert_eq!(
            a.bind_udp_port(49530).unwrap_err().kind(),
            io::ErrorKind::AddrInUse
        );
        let to_a = a.udp_local_addr(ua).unwrap();
        assert_eq!(b.send_udp(ub, to_a, b"MDA1....", Dscp::Ef).unwrap(), 8);
        assert_eq!(b.last_udp_dscp(ub), Some(Dscp::Ef));
        assert!(matches!(drain(&mut a)[0], IoEvent::UdpReadable { .. }));
        let mut buf = [0u8; 16];
        let (n, from) = a.recv_udp(ua, &mut buf).unwrap();
        assert_eq!(
            (&buf[..n], from),
            (&b"MDA1...."[..], b.udp_local_addr(ub).unwrap())
        );
        assert_eq!(
            a.recv_udp(ua, &mut buf).unwrap_err().kind(),
            io::ErrorKind::WouldBlock
        );
        // datagram to nobody is silently dropped (UDP semantics)
        assert!(b
            .send_udp(ub, SocketAddr::new(a.ip(), 9), b"x", Dscp::Cs0)
            .is_ok());
    }

    #[test]
    fn selector_and_heartbeat_work_with_loopback_nics() {
        let net = LoopbackNetwork::new();
        let a = net.endpoint_with_tier(
            IpAddr::V4(Ipv4Addr::new(169, 254, 1, 1)),
            NicTier::DirectWired,
        );
        let mut sel = NicSelector::new();
        for n in a.nics() {
            sel.upsert_nic(n);
        }
        sel.record_rtt(NicId(0), 300);
        assert_eq!(sel.select(0), Some(NicId(0)));
        let mut hb = HeartbeatTracker::v3(0);
        assert!(hb.poll(500_000).send_ping);
    }
}
