// Manual helper: `room host <relay_port> <ticket_file>` or `room join <ticket_file>` (prints the local port)
use iroh_vita3k_ffi::*;
use std::{ffi::{CStr, CString}, thread, time::Duration};
fn main() {
    let a: Vec<String> = std::env::args().collect();
    let nick = CString::new(a[1].clone()).unwrap();
    unsafe {
        if a[1] == "host" { ivf_host_start(a[2].parse().unwrap(), nick.as_ptr()); }
        else { let t = CString::new(std::fs::read_to_string(&a[2]).unwrap()).unwrap(); ivf_join(t.as_ptr(), nick.as_ptr()); }
    }
    while ivf_state() == IVF_STATE_STARTING { thread::sleep(Duration::from_millis(100)); }
    let mut b = [0i8; 1024];
    if ivf_state() != IVF_STATE_READY { unsafe { ivf_error(b.as_mut_ptr(), 1024) }; panic!("{:?}", unsafe { CStr::from_ptr(b.as_ptr()) }); }
    if a[1] == "host" { unsafe { ivf_ticket(b.as_mut_ptr(), 1024) }; std::fs::write(&a[3], unsafe { CStr::from_ptr(b.as_ptr()) }.to_bytes()).unwrap(); println!("READY"); }
    else { println!("PORT {}", ivf_local_port()); }
    loop { thread::sleep(Duration::from_secs(1)); }
}
