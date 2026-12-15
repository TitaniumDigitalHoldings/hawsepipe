// SPDX-License-Identifier: Apache-2.0
//! vsockhost: the Linux host side of the QNX OS 8.0 virtio-vsock driver.
//!
//!   vsockhost run   --cid 50 'COMMAND'        run a command in the VM (vsock-agent, port 5001)
//!   vsockhost put   --cid 50 LOCAL REMOTE     copy a file into the VM
//!   vsockhost get   --cid 50 REMOTE LOCAL     copy a file out of the VM
//!   vsockhost wait  --cid 50 [--timeout S]    wait until the VM's agent answers
//!   vsockhost shell --cid 50                  an interactive QNX shell, over vsock
//!   vsockhost listen [--port 5000] [--store FILE] [--plain] [--seconds S]
//!                                             receive the VM's telemetry (SEQPACKET),
//!                                             acknowledge it, show it live
//!   vsockhost bench --cid 50 [--tcp IP:PORT] [--count N] [--size B] [--bytes B]
//!                                             latency and throughput, vsock against TCP
//!   vsockhost serve [--port 5200]            the bench protocol on the host, for
//!                                             guest-initiated runs
//!
//! Only the Rust standard library: the AF_VSOCK calls are declared below.

use std::ffi::c_void;
use std::fs::{File, OpenOptions};
use std::io::{self, BufRead, BufReader, Read, Write};
use std::net::TcpStream;
use std::os::fd::{AsRawFd, FromRawFd};
use std::time::{Duration, Instant};

const AF_VSOCK: i32 = 40;
const SOCK_STREAM: i32 = 1;
const SOCK_SEQPACKET: i32 = 5;
const SOL_SOCKET: i32 = 1;
const SO_RCVTIMEO: i32 = 20;
const SO_REUSEADDR: i32 = 2;
const VMADDR_CID_ANY: u32 = 0xFFFF_FFFF;

#[repr(C)]
struct SockaddrVm {
    svm_family: u16,
    svm_reserved1: u16,
    svm_port: u32,
    svm_cid: u32,
    svm_flags: u8,
    svm_zero: [u8; 3],
}

#[repr(C)]
struct Timeval {
    tv_sec: i64,
    tv_usec: i64,
}

extern "C" {
    fn socket(domain: i32, ty: i32, proto: i32) -> i32;
    fn connect(fd: i32, addr: *const SockaddrVm, len: u32) -> i32;
    fn bind(fd: i32, addr: *const SockaddrVm, len: u32) -> i32;
    fn listen(fd: i32, backlog: i32) -> i32;
    fn accept(fd: i32, addr: *mut SockaddrVm, len: *mut u32) -> i32;
    fn setsockopt(fd: i32, level: i32, name: i32, val: *const c_void, len: u32) -> i32;
    fn shutdown(fd: i32, how: i32) -> i32;
}

fn addr(cid: u32, port: u32) -> SockaddrVm {
    SockaddrVm { svm_family: AF_VSOCK as u16, svm_reserved1: 0, svm_port: port, svm_cid: cid, svm_flags: 0, svm_zero: [0; 3] }
}

/// A vsock socket as a File (read/write work on sockets).
fn vs_connect(cid: u32, port: u32, ty: i32) -> io::Result<File> {
    unsafe {
        let fd = socket(AF_VSOCK, ty, 0);
        if fd < 0 {
            return Err(io::Error::last_os_error());
        }
        let f = File::from_raw_fd(fd);
        let a = addr(cid, port);
        if connect(fd, &a, std::mem::size_of::<SockaddrVm>() as u32) != 0 {
            return Err(io::Error::last_os_error());
        }
        Ok(f)
    }
}

fn vs_listen(port: u32, ty: i32) -> io::Result<File> {
    unsafe {
        let fd = socket(AF_VSOCK, ty, 0);
        if fd < 0 {
            return Err(io::Error::last_os_error());
        }
        let f = File::from_raw_fd(fd);
        let one: i32 = 1;
        setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one as *const i32 as *const c_void, 4);
        let a = addr(VMADDR_CID_ANY, port);
        if bind(fd, &a, std::mem::size_of::<SockaddrVm>() as u32) != 0 || listen(fd, 8) != 0 {
            return Err(io::Error::last_os_error());
        }
        Ok(f)
    }
}

fn vs_accept(l: &File) -> io::Result<(File, u32, u32)> {
    unsafe {
        let mut a = addr(0, 0);
        let mut len = std::mem::size_of::<SockaddrVm>() as u32;
        let fd = accept(l.as_raw_fd(), &mut a, &mut len);
        if fd < 0 {
            return Err(io::Error::last_os_error());
        }
        Ok((File::from_raw_fd(fd), a.svm_cid, a.svm_port))
    }
}

fn set_rcv_timeout(f: &File, d: Duration) {
    let tv = Timeval { tv_sec: d.as_secs() as i64, tv_usec: d.subsec_micros() as i64 };
    unsafe {
        setsockopt(f.as_raw_fd(), SOL_SOCKET, SO_RCVTIMEO, &tv as *const Timeval as *const c_void, std::mem::size_of::<Timeval>() as u32);
    }
}

fn half_close(f: &File) {
    unsafe {
        shutdown(f.as_raw_fd(), 1);
    }
}

// ---------------------------------------------------------------- arguments

struct Args {
    pos: Vec<String>,
    opts: Vec<(String, String)>,
    flags: Vec<String>,
}

fn parse_args(v: &[String], with_value: &[&str]) -> Args {
    let mut a = Args { pos: vec![], opts: vec![], flags: vec![] };
    let mut i = 0;
    while i < v.len() {
        let s = &v[i];
        if let Some(name) = s.strip_prefix("--") {
            if with_value.contains(&name) && i + 1 < v.len() {
                a.opts.push((name.to_string(), v[i + 1].clone()));
                i += 2;
                continue;
            }
            a.flags.push(name.to_string());
        } else {
            a.pos.push(s.clone());
        }
        i += 1;
    }
    a
}

impl Args {
    fn get(&self, k: &str) -> Option<&str> {
        self.opts.iter().rev().find(|(n, _)| n == k).map(|(_, v)| v.as_str())
    }
    fn num(&self, k: &str, d: u64) -> u64 {
        self.get(k).and_then(|v| v.parse().ok()).unwrap_or(d)
    }
    fn flag(&self, k: &str) -> bool {
        self.flags.iter().any(|f| f == k)
    }
}

// ---------------------------------------------------------------- agent

const AGENT_PORT: u32 = 5001;

fn agent_request(cid: u32, line: &str) -> io::Result<File> {
    let mut s = vs_connect(cid, AGENT_PORT, SOCK_STREAM)?;
    s.write_all(line.as_bytes())?;
    Ok(s)
}

fn cmd_run(cid: u32, command: &str, timeout: u64) -> io::Result<i32> {
    let mut s = agent_request(cid, &format!("RUN {}\n", command))?;
    if timeout > 0 {
        // A command that stops the driver itself never answers: give up after this long.
        set_rcv_timeout(&s, Duration::from_secs(timeout));
    }
    let mut buf = [0u8; 65536];
    let mut tail: Vec<u8> = Vec::new();
    let out = io::stdout();
    let mut out = out.lock();
    loop {
        let n = match s.read(&mut buf) {
            Ok(n) => n,
            Err(e) if timeout > 0 && (e.kind() == io::ErrorKind::WouldBlock || e.kind() == io::ErrorKind::TimedOut) => {
                out.flush()?;
                eprintln!("vsockhost: no answer within {} s (expected if the command stopped the driver)", timeout);
                return Ok(124);
            }
            Err(e) => return Err(e),
        };
        if n == 0 {
            break;
        }
        tail.extend_from_slice(&buf[..n]);
        // keep a little for the trailer; print the rest
        if let Some(p) = find_trailer(&tail) {
            out.write_all(&tail[..p])?;
            tail.drain(..p);
        } else if tail.len() > 64 {
            let keep = tail.len() - 64;
            out.write_all(&tail[..keep])?;
            tail.drain(..keep);
        }
    }
    out.flush()?;
    if let Some(p) = find_trailer(&tail) {
        out.write_all(&tail[..p])?;
        let t = String::from_utf8_lossy(&tail[p + 1..]).to_string();
        if let Some(code) = t.trim().strip_prefix("exit=") {
            return Ok(code.parse().unwrap_or(1));
        }
    } else {
        out.write_all(&tail)?;
    }
    Err(io::Error::new(io::ErrorKind::UnexpectedEof, "the agent's answer ended without an exit status"))
}

fn find_trailer(b: &[u8]) -> Option<usize> {
    b.iter().rposition(|&c| c == 0x1e).filter(|&p| b[p + 1..].starts_with(b"exit="))
}

fn cmd_put(cid: u32, local: &str, remote: &str) -> io::Result<()> {
    let data = std::fs::read(local)?;
    let mode = {
        use std::os::unix::fs::PermissionsExt;
        std::fs::metadata(local)?.permissions().mode() & 0o777
    };
    let mut s = agent_request(cid, &format!("PUT {} {} {:o}\n", remote, data.len(), mode))?;
    s.write_all(&data)?;
    let mut r = String::new();
    BufReader::new(s).read_line(&mut r)?;
    if r.trim() == "OK" {
        Ok(())
    } else {
        Err(io::Error::new(io::ErrorKind::Other, r.trim().to_string()))
    }
}

fn cmd_get(cid: u32, remote: &str, local: &str) -> io::Result<()> {
    let s = agent_request(cid, &format!("GET {}\n", remote))?;
    let mut r = BufReader::new(s);
    let mut line = String::new();
    r.read_line(&mut line)?;
    let size: u64 = line.trim().parse().map_err(|_| io::Error::new(io::ErrorKind::Other, line.trim().to_string()))?;
    let mut data = Vec::with_capacity(size as usize);
    r.take(size).read_to_end(&mut data)?;
    std::fs::write(local, &data)
}

/// An interactive QNX shell over vsock: our terminal does the echo and line
/// editing; each line goes to the VM's sh, its output comes back.
fn cmd_shell(cid: u32) -> io::Result<i32> {
    let s = agent_request(cid, "SHELL\n")?;
    let mut from_vm = s.try_clone()?;
    let to_vm = s;
    let reader = std::thread::spawn(move || {
        let mut buf = [0u8; 8192];
        let out = io::stdout();
        loop {
            match from_vm.read(&mut buf) {
                Ok(0) | Err(_) => break,
                Ok(n) => {
                    let mut o = out.lock();
                    let _ = o.write_all(&buf[..n]);
                    let _ = o.flush();
                }
            }
        }
    });
    let mut line = String::new();
    let stdin = io::stdin();
    let mut w = &to_vm;
    loop {
        line.clear();
        if stdin.lock().read_line(&mut line)? == 0 {
            break;
        }
        if w.write_all(line.as_bytes()).is_err() {
            break;
        }
    }
    half_close(&to_vm);
    let _ = reader.join();
    Ok(0)
}

fn cmd_wait(cid: u32, timeout: u64) -> io::Result<()> {
    let t0 = Instant::now();
    loop {
        if let Ok(s) = agent_request(cid, "PING\n") {
            let mut line = String::new();
            if BufReader::new(s).read_line(&mut line).is_ok() && line.starts_with("PONG") {
                println!("vsockhost: agent answers: {}", line.trim());
                return Ok(());
            }
        }
        if t0.elapsed().as_secs() >= timeout {
            return Err(io::Error::new(io::ErrorKind::TimedOut, "the agent did not answer"));
        }
        std::thread::sleep(Duration::from_millis(250));
    }
}

// ---------------------------------------------------------------- telemetry

struct Sample {
    seq: u64,
    late_us: i64,
    rpm: f64,
    temp_c: f64,
    vib_g: f64,
}

fn field<'a>(s: &'a str, key: &str) -> Option<&'a str> {
    let k = format!("\"{}\":", key);
    let p = s.find(&k)? + k.len();
    let rest = &s[p..];
    let end = rest.find(|c| c == ',' || c == '}').unwrap_or(rest.len());
    Some(&rest[..end])
}

fn parse_sample(s: &str) -> Option<Sample> {
    Some(Sample {
        seq: field(s, "seq")?.parse().ok()?,
        late_us: field(s, "late_us")?.parse().ok()?,
        rpm: field(s, "rpm")?.parse().ok()?,
        temp_c: field(s, "temp_c")?.parse().ok()?,
        vib_g: field(s, "vib_g")?.parse().ok()?,
    })
}

fn last_seq_in(store: &str) -> u64 {
    let f = match File::open(store) {
        Ok(f) => f,
        Err(_) => return 0,
    };
    let mut last = 0;
    for line in BufReader::new(f).lines().map_while(Result::ok) {
        if let Some(v) = field(&line, "seq").and_then(|v| v.parse::<u64>().ok()) {
            last = v;
        }
    }
    last
}

fn bar(v: f64, lo: f64, hi: f64, w: usize) -> String {
    let n = (((v - lo) / (hi - lo)).clamp(0.0, 1.0) * w as f64).round() as usize;
    format!("{}{}", "\u{2588}".repeat(n), "\u{2591}".repeat(w - n))
}

fn cmd_listen(a: &Args) -> io::Result<()> {
    let port = a.num("port", 5000) as u32;
    let store = a.get("store").unwrap_or("telemetry.jsonl").to_string();
    let plain = a.flag("plain");
    let seconds = a.num("seconds", 0);
    let started = Instant::now();
    let mut stored = last_seq_in(&store);
    let resumed_from = stored;
    let mut out = OpenOptions::new().create(true).append(true).open(&store)?;
    let l = vs_listen(port, SOCK_SEQPACKET)?;
    let (mut got, mut dups, mut gaps, mut conns) = (0u64, 0u64, 0u64, 0u64);
    let mut late_max: i64 = 0;
    let mut last: Option<Sample> = None;
    let mut rate_t = Instant::now();
    let mut rate_n = 0u64;
    let mut rate = 0.0f64;
    eprintln!(
        "vsockhost: listening for telemetry on vsock port {} (SEQPACKET); store {} (last stored sample {})",
        port, store, stored
    );
    loop {
        if seconds > 0 && started.elapsed().as_secs() >= seconds {
            break;
        }
        set_rcv_timeout(&l, Duration::from_millis(500));
        let (mut c, cid, cport) = match vs_accept(&l) {
            Ok(x) => x,
            Err(e) if e.kind() == io::ErrorKind::WouldBlock || e.kind() == io::ErrorKind::TimedOut || e.kind() == io::ErrorKind::Interrupted => continue,
            Err(e) => return Err(e),
        };
        conns += 1;
        eprintln!("vsockhost: telemetry connection from CID {} port {} (connection {})", cid, cport, conns);
        if let Some(b) = a.get("buffer").and_then(|v| v.parse::<u64>().ok()) {
            // A small receive buffer: the VM runs out of credit sooner (credit drill).
            unsafe {
                setsockopt(c.as_raw_fd(), AF_VSOCK, 0, &b as *const u64 as *const c_void, 8);
            }
            eprintln!("vsockhost: receive buffer set to {} bytes", b);
        }
        set_rcv_timeout(&c, Duration::from_millis(100));
        let mut buf = vec![0u8; 4096];
        let mut last_ack = Instant::now();
        let mut last_draw = Instant::now() - Duration::from_secs(1);
        let mut acked = 0u64;
        loop {
            if seconds > 0 && started.elapsed().as_secs() >= seconds {
                break;
            }
            match c.read(&mut buf) {
                Ok(0) => {
                    eprintln!("vsockhost: telemetry connection closed by the VM");
                    break;
                }
                Ok(n) => {
                    let s = String::from_utf8_lossy(&buf[..n]).to_string();
                    if let Some(smp) = parse_sample(&s) {
                        if smp.seq <= stored {
                            dups += 1; // sent again after a reconnect; already stored
                        } else {
                            // A fresh store starts wherever the VM's unacknowledged
                            // samples start; after that, every number must follow.
                            if !(stored == 0 && got == 0) && smp.seq != stored + 1 {
                                gaps += smp.seq - stored - 1;
                            }
                            writeln!(out, "{}", s)?;
                            stored = smp.seq;
                            got += 1;
                            rate_n += 1;
                            late_max = late_max.max(smp.late_us);
                            last = Some(smp);
                        }
                    }
                }
                Err(e) if e.kind() == io::ErrorKind::WouldBlock || e.kind() == io::ErrorKind::TimedOut || e.kind() == io::ErrorKind::Interrupted => {}
                Err(e) => {
                    eprintln!("vsockhost: telemetry connection lost: {}", e);
                    break;
                }
            }
            if last_ack.elapsed() >= Duration::from_millis(100) && stored > acked {
                out.flush()?;
                if c.write_all(format!("ACK {}", stored).as_bytes()).is_err() {
                    break;
                }
                acked = stored;
                last_ack = Instant::now();
            }
            if rate_t.elapsed() >= Duration::from_secs(1) {
                rate = rate_n as f64 / rate_t.elapsed().as_secs_f64();
                rate_n = 0;
                rate_t = Instant::now();
            }
            if last_draw.elapsed() >= Duration::from_millis(if plain { 1000 } else { 200 }) {
                last_draw = Instant::now();
                draw(plain, cid, port, &last, got, stored, resumed_from, dups, gaps, conns, rate, late_max);
            }
        }
        out.flush()?;
    }
    out.flush()?;
    println!(
        "vsockhost: summary: received {} new samples, last stored {}, resumed after {}, duplicates dropped {}, gaps {}, connections {}, wake-up late max {} us",
        got, stored, resumed_from, dups, gaps, conns, late_max
    );
    Ok(())
}

#[allow(clippy::too_many_arguments)]
fn draw(plain: bool, cid: u32, port: u32, last: &Option<Sample>, got: u64, stored: u64, resumed: u64, dups: u64, gaps: u64, conns: u64, rate: f64, late_max: i64) {
    if plain {
        if let Some(s) = last {
            println!(
                "seq {} | {:.0} samples/s | rpm {:.0} temp {:.1} C vib {:.3} g | late {} us (max {}) | gaps {} dups {} conns {}",
                s.seq, rate, s.rpm, s.temp_c, s.vib_g, s.late_us, late_max, gaps, dups, conns
            );
        }
        return;
    }
    let mut o = String::new();
    o.push_str("\x1b[H\x1b[2J");
    // At most about 60 columns, so it reads in half a screen too.
    o.push_str("\x1b[1m QNX OS 8.0 guest -> Linux host, over vsock\x1b[0m\n");
    o.push_str(&format!(" CID {} -> host port {}, no IP network\n", cid, port));
    o.push_str(" SEQPACKET: one sample per message\n\n");
    if let Some(s) = last {
        o.push_str(&format!("  sample  {:>9}     rate {:>5.0} /s\n\n", s.seq, rate));
        o.push_str(&format!("  rpm     {:>9.0}  {}\n", s.rpm, bar(s.rpm, 1000.0, 2000.0, 26)));
        o.push_str(&format!("  temp C  {:>9.1}  {}\n", s.temp_c, bar(s.temp_c, 70.0, 95.0, 26)));
        o.push_str(&format!("  vib g   {:>9.3}  {}\n\n", s.vib_g, bar(s.vib_g, 0.0, 0.4, 26)));
        o.push_str(&format!("  QNX sampler woke late by {} us\n\n", s.late_us));
    }
    o.push_str(&format!("  stored this run {:>9}\n", got));
    o.push_str(&format!("  gaps            \x1b[1m{:>9}\x1b[0m\n", gaps));
    o.push_str(&format!("  resent, dropped {:>9}\n", dups));
    o.push_str(&format!("  connections     {:>9}\n", conns));
    let _ = (stored, resumed, late_max);
    print!("{}", o);
    let _ = io::stdout().flush();
}

// ---------------------------------------------------------------- bench

fn pct(v: &[u64], p: f64) -> f64 {
    let i = (((v.len() as f64) * p) as usize).min(v.len() - 1);
    v[i] as f64 / 1000.0
}

fn histogram(v: &[u64]) -> String {
    let edges_us = [25u64, 50, 100, 200, 400, 800, 1600, 3200, u64::MAX];
    let mut counts = [0u64; 9];
    for &ns in v {
        let us = ns / 1000;
        let i = edges_us.iter().position(|&e| us < e).unwrap_or(8);
        counts[i] += 1;
    }
    let max = *counts.iter().max().unwrap_or(&1).max(&1);
    let labels = ["<25us", "25-50us", "50-100us", "100-200us", "200-400us", "400-800us", "0.8-1.6ms", "1.6-3.2ms", ">3.2ms"];
    let mut s = String::new();
    for i in 0..9 {
        let w = ((counts[i] as f64 / max as f64) * 40.0).ceil() as usize;
        s.push_str(&format!("    {:>10} {:>8}  {}\n", labels[i], counts[i], "#".repeat(w)));
    }
    s
}

trait Duplex: Read + Write {}
impl Duplex for File {}
impl Duplex for TcpStream {}

fn rtt(mut s: Box<dyn Duplex>, count: usize, size: usize) -> io::Result<Vec<u64>> {
    s.write_all(b"E")?;
    let buf = vec![0x42u8; size];
    let mut back = vec![0u8; size];
    let mut lat = Vec::with_capacity(count);
    for _ in 0..(count / 20).max(10) {
        s.write_all(&buf)?;
        s.read_exact(&mut back)?;
    }
    for _ in 0..count {
        let t0 = Instant::now();
        s.write_all(&buf)?;
        s.read_exact(&mut back)?;
        lat.push(t0.elapsed().as_nanos() as u64);
    }
    lat.sort_unstable();
    Ok(lat)
}

fn seq_rtt(cid: u32, port: u32, count: usize, size: usize) -> io::Result<Vec<u64>> {
    let mut s = vs_connect(cid, port, SOCK_SEQPACKET)?;
    let buf = vec![0x42u8; size];
    let mut back = vec![0u8; size + 16];
    let mut lat = Vec::with_capacity(count);
    for _ in 0..(count / 20).max(10) {
        s.write_all(&buf)?;
        s.read(&mut back)?;
    }
    for _ in 0..count {
        let t0 = Instant::now();
        s.write_all(&buf)?;
        let n = s.read(&mut back)?;
        if n != size {
            return Err(io::Error::new(io::ErrorKind::InvalidData, "seqpacket message size changed"));
        }
        lat.push(t0.elapsed().as_nanos() as u64);
    }
    lat.sort_unstable();
    Ok(lat)
}

/// Sink mode: send 'S' and the bytes; the caller half-closes and reads the count.
fn to_guest(mut s: Box<dyn Duplex>, bytes: u64) -> io::Result<()> {
    let buf = vec![0x5au8; 65536];
    s.write_all(b"S")?;
    let mut left = bytes;
    while left > 0 {
        let n = left.min(buf.len() as u64) as usize;
        s.write_all(&buf[..n])?;
        left -= n as u64;
    }
    Ok(())
}

fn from_guest(mut s: Box<dyn Duplex>, bytes: u64) -> io::Result<f64> {
    let t0 = Instant::now();
    s.write_all(b"G")?;
    s.write_all(&bytes.to_le_bytes())?;
    let mut buf = vec![0u8; 65536];
    let mut got = 0u64;
    while got < bytes {
        let n = s.read(&mut buf)?;
        if n == 0 {
            break;
        }
        got += n as u64;
    }
    if got != bytes {
        return Err(io::Error::new(io::ErrorKind::UnexpectedEof, format!("got {} of {} bytes", got, bytes)));
    }
    Ok(bytes as f64 / t0.elapsed().as_secs_f64())
}

fn sink_vsock(cid: u32, port: u32, bytes: u64) -> io::Result<f64> {
    let s = vs_connect(cid, port, SOCK_STREAM)?;
    let probe = s.try_clone()?;
    let t0 = Instant::now();
    to_guest(Box::new(s.try_clone()?), bytes)?;
    half_close(&probe);
    let mut cnt = [0u8; 8];
    (&probe).read_exact(&mut cnt)?;
    let el = t0.elapsed().as_secs_f64();
    if u64::from_le_bytes(cnt) != bytes {
        return Err(io::Error::new(io::ErrorKind::InvalidData, "the guest counted a different number of bytes"));
    }
    Ok(bytes as f64 / el)
}

fn sink_tcp(target: &str, bytes: u64) -> io::Result<f64> {
    let s = TcpStream::connect(target)?;
    s.set_nodelay(true)?;
    let t0 = Instant::now();
    to_guest(Box::new(s.try_clone()?), bytes)?;
    s.shutdown(std::net::Shutdown::Write)?;
    let mut cnt = [0u8; 8];
    (&s).read_exact(&mut cnt)?;
    let el = t0.elapsed().as_secs_f64();
    if u64::from_le_bytes(cnt) != bytes {
        return Err(io::Error::new(io::ErrorKind::InvalidData, "the guest counted a different number of bytes"));
    }
    Ok(bytes as f64 / el)
}

fn report(name: &str, lat: &[u64], hist: bool) {
    println!(
        "  {:<22} p50 {:>8.1} us   p99 {:>8.1} us   p99.9 {:>8.1} us   max {:>9.1} us   ({} round trips)",
        name,
        pct(lat, 0.50),
        pct(lat, 0.99),
        pct(lat, 0.999),
        *lat.last().unwrap() as f64 / 1000.0,
        lat.len()
    );
    if hist {
        print!("{}", histogram(lat));
    }
}

fn cmd_bench(a: &Args) -> io::Result<()> {
    let cid = a.num("cid", 50) as u32;
    let vport = a.num("vport", 5100) as u32;
    let count = a.num("count", 10000) as usize;
    let size = a.num("size", 64) as usize;
    let bytes = a.num("bytes", 256 * 1024 * 1024);
    let tcp = a.get("tcp").map(|s| s.to_string());
    let hist = a.flag("histogram");
    println!("bench: guest CID {}, vsock port {} (stream) / {} (seqpacket){}", cid, vport, vport + 1,
             tcp.as_ref().map(|t| format!(", TCP {}", t)).unwrap_or_default());
    println!("round trip, {} bytes each way:", size);
    let l = rtt(Box::new(vs_connect(cid, vport, SOCK_STREAM)?), count, size)?;
    report("vsock stream", &l, hist);
    if !a.flag("no-seqpacket") {
        let l = seq_rtt(cid, vport + 1, count, size)?;
        report("vsock seqpacket", &l, hist);
    }
    if let Some(t) = &tcp {
        let s = TcpStream::connect(t)?;
        s.set_nodelay(true)?;
        let l = rtt(Box::new(s), count, size)?;
        report("TCP over virtio-net", &l, hist);
    }
    if bytes > 0 {
        println!("throughput, {} MiB:", bytes / (1024 * 1024));
        let m = 1024.0 * 1024.0;
        let v1 = sink_vsock(cid, vport, bytes)?;
        let v2 = from_guest(Box::new(vs_connect(cid, vport, SOCK_STREAM)?), bytes)?;
        println!("  {:<22} host->guest {:>8.1} MiB/s   guest->host {:>8.1} MiB/s", "vsock stream", v1 / m, v2 / m);
        if let Some(t) = &tcp {
            let t1 = sink_tcp(t, bytes)?;
            let s = TcpStream::connect(t)?;
            let t2 = from_guest(Box::new(s), bytes)?;
            println!("  {:<22} host->guest {:>8.1} MiB/s   guest->host {:>8.1} MiB/s", "TCP over virtio-net", t1 / m, t2 / m);
        }
    }
    Ok(())
}

/// The bench protocol on the host side ('E' echo, 'S' sink), for runs the guest starts.
fn cmd_serve(a: &Args) -> io::Result<()> {
    let port = a.num("port", 5200) as u32;
    let l = vs_listen(port, SOCK_STREAM)?;
    eprintln!("vsockhost: bench server on vsock port {}", port);
    loop {
        let (mut c, cid, cport) = vs_accept(&l)?;
        std::thread::spawn(move || {
            let mut mode = [0u8; 1];
            if c.read_exact(&mut mode).is_err() {
                return;
            }
            let mut buf = vec![0u8; 65536];
            let mut total = 0u64;
            loop {
                match c.read(&mut buf) {
                    Ok(0) | Err(_) => break,
                    Ok(n) => {
                        total += n as u64;
                        if mode[0] == b'E' && c.write_all(&buf[..n]).is_err() {
                            break;
                        }
                    }
                }
            }
            if mode[0] == b'S' {
                let _ = c.write_all(&total.to_le_bytes());
            }
            eprintln!("vsockhost: bench connection from CID {} port {}: mode {}, {} bytes", cid, cport, mode[0] as char, total);
        });
    }
}

fn usage() -> ! {
    eprintln!(
        "usage: vsockhost run --cid N 'COMMAND' | put --cid N LOCAL REMOTE | get --cid N REMOTE LOCAL\n\
         \x20      vsockhost wait --cid N [--timeout S]\n\
         \x20      vsockhost listen [--port 5000] [--store FILE] [--plain] [--seconds S]\n\
         \x20      vsockhost bench --cid N [--vport 5100] [--tcp IP:PORT] [--count N] [--size B] [--bytes B] [--histogram]\n\
         \x20      vsockhost serve [--port 5200]"
    );
    std::process::exit(2)
}

fn main() {
    let argv: Vec<String> = std::env::args().skip(1).collect();
    if argv.is_empty() {
        usage();
    }
    let a = parse_args(&argv[1..], &["cid", "port", "store", "seconds", "timeout", "vport", "tcp", "count", "size", "bytes", "buffer"]);
    let cid = a.num("cid", 50) as u32;
    let r: io::Result<i32> = match argv[0].as_str() {
        "run" => {
            if a.pos.is_empty() {
                usage();
            }
            if a.pos.len() == 1 && a.pos[0] == "-" {
                // the command on standard input (scripts pass it this way)
                let mut c = String::new();
                if io::stdin().read_to_string(&mut c).is_err() {
                    usage();
                }
                cmd_run(cid, c.trim_end_matches('\n').replace('\n', "; ").as_str(), a.num("timeout", 0))
            } else {
                cmd_run(cid, &a.pos.join(" "), a.num("timeout", 0))
            }
        }
        "put" if a.pos.len() == 2 => cmd_put(cid, &a.pos[0], &a.pos[1]).map(|_| 0),
        "get" if a.pos.len() == 2 => cmd_get(cid, &a.pos[0], &a.pos[1]).map(|_| 0),
        "wait" => cmd_wait(cid, a.num("timeout", 120)).map(|_| 0),
        "shell" => cmd_shell(cid),
        "listen" => cmd_listen(&a).map(|_| 0),
        "bench" => cmd_bench(&a).map(|_| 0),
        "serve" => cmd_serve(&a).map(|_| 0),
        _ => usage(),
    };
    match r {
        Ok(code) => std::process::exit(code),
        Err(e) => {
            eprintln!("vsockhost: {}", e);
            std::process::exit(1)
        }
    }
}
