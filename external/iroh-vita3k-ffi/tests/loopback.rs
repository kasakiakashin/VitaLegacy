// End-to-end check over the real iroh network: a host bridged to a loopback UDP/TCP echo
// "relay server", and a client that talks to it through its local port.
use std::{ffi::CString, io::{Read, Write}, net::{TcpListener, TcpStream, UdpSocket}, thread, time::{Duration, Instant}};
use iroh_vita3k_ffi::*;

fn wait_ready(what: &str) {
    let t = Instant::now();
    while ivf_state() != IVF_STATE_READY {
        if ivf_state() == IVF_STATE_ERROR {
            let mut b = [0i8; 512];
            unsafe { ivf_error(b.as_mut_ptr(), b.len()) };
            panic!("{what}: {}", unsafe { std::ffi::CStr::from_ptr(b.as_ptr()) }.to_string_lossy());
        }
        assert!(t.elapsed() < Duration::from_secs(60), "{what} timed out");
        thread::sleep(Duration::from_millis(100));
    }
}

#[test]
fn host_and_client() {
    // fake relay server: UDP echo + TCP echo on the same port
    let udp = UdpSocket::bind("127.0.0.1:0").unwrap();
    let port = udp.local_addr().unwrap().port();
    let tcp = TcpListener::bind(("127.0.0.1", port)).unwrap();
    thread::spawn(move || { let mut b = [0u8; 70000]; while let Ok((n, a)) = udp.recv_from(&mut b) { let _ = udp.send_to(&b[..n], a); } });
    thread::spawn(move || { for s in tcp.incoming() { let mut s = s.unwrap(); thread::spawn(move || { let mut b = [0u8; 4096]; while let Ok(n) = s.read(&mut b) { if n == 0 { break; } s.write_all(&b[..n]).unwrap(); } }); } });

    // Host and client in one process share the session, so the host runs in a child process.
    if std::env::var("IVF_ROLE").as_deref() == Ok("host") { return; }

    let nick = CString::new("Host").unwrap();
    unsafe { ivf_host_start(port, nick.as_ptr()) };
    wait_ready("host");
    let mut buf = [0i8; 4096];
    let n = unsafe { ivf_ticket(buf.as_mut_ptr(), buf.len()) };
    let ticket = unsafe { std::ffi::CStr::from_ptr(buf.as_ptr()) }.to_string_lossy().into_owned();
    println!("ticket ({n} chars): {ticket}");
    assert_eq!(unsafe { ivf_ticket_valid(CString::new(ticket.clone()).unwrap().as_ptr()) }, 1);
    std::fs::write(std::env::temp_dir().join("ivf_ticket.txt"), &ticket).unwrap();
    // keep hosting; the client test runs in another process (see client_side)
    let deadline = Instant::now() + Duration::from_secs(90);
    while Instant::now() < deadline && !std::env::temp_dir().join("ivf_done.txt").exists() {
        let mut peers: [IvfPeerInfo; 4] = unsafe { std::mem::zeroed() };
        let c = unsafe { ivf_peers(peers.as_mut_ptr(), 4) };
        if c > 1 { println!("host sees {} players, peer path {} rtt {}", c, peers[1].path, peers[1].rtt_ms); }
        thread::sleep(Duration::from_secs(2));
    }
    ivf_stop();
}

#[test]
#[ignore]
fn client_side() {
    let ticket = std::fs::read_to_string(std::env::temp_dir().join("ivf_ticket.txt")).unwrap();
    let t = CString::new(ticket).unwrap();
    let nick = CString::new("Client").unwrap();
    unsafe { ivf_join(t.as_ptr(), nick.as_ptr()) };
    wait_ready("client");
    let port = ivf_local_port();
    let s = UdpSocket::bind("127.0.0.1:0").unwrap();
    s.set_read_timeout(Some(Duration::from_secs(5))).unwrap();
    // a relay DATA packet (goes as QUIC datagram) and a control one (goes on the stream)
    for pkt in [b"VL\x05hello-datagram".to_vec(), b"VL\x01hello-control".to_vec(), [b"VL\x05".to_vec(), vec![7u8; 5000]].concat()] {
        s.send_to(&pkt, ("127.0.0.1", port)).unwrap();
        let mut b = [0u8; 70000];
        let (n, _) = s.recv_from(&mut b).expect("udp echo");
        assert_eq!(&b[..n], &pkt[..]);
    }
    let mut c = TcpStream::connect(("127.0.0.1", port)).unwrap();
    c.set_read_timeout(Some(Duration::from_secs(5))).unwrap();
    c.write_all(b"stream-data").unwrap();
    let mut b = [0u8; 11];
    c.read_exact(&mut b).unwrap();
    assert_eq!(&b, b"stream-data");
    let (mut path, mut rtt) = (0, 0);
    unsafe { ivf_connection_info(&mut path, &mut rtt) };
    let mut peers: [IvfPeerInfo; 4] = unsafe { std::mem::zeroed() };
    thread::sleep(Duration::from_secs(3));
    let n = unsafe { ivf_peers(peers.as_mut_ptr(), 4) };
    println!("client: path {path} (1=direct,2=relay) rtt {rtt} ms, {n} players");
    assert!(n >= 2);
    std::fs::write(std::env::temp_dir().join("ivf_done.txt"), "1").unwrap();
    ivf_stop();
}
