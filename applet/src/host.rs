// SPDX-License-Identifier: MIT
//! Makes the laptop host the Wi-Fi Direct link when casting to an Android receiver.
//!
//! NetworkManager always asks to be the client (GO intent 7). An Android receiver first
//! answers "not ready yet" while it approves the request, then calls back. When the receiver
//! then hosts the link, as it does on Wi-Fi (it asks for GO intent 8), some receivers stop
//! transmitting, and the laptop's join never gets through. So while NetworkManager connects,
//! this listens to wpa_supplicant, and on "not ready" re-authorizes the same peer with GO
//! intent 15 without sending anything. The callback then makes the laptop the host, and
//! NetworkManager, which is still connecting, adopts the group and runs DHCP for it.
//!
//! The laptop may host only where its Wi-Fi chip allows it. After a hosted session, Intel
//! chips sometimes forget their country and lock 5 GHz until they next join the router,
//! so a quick re-association comes first when the current channel is locked.

use std::{
    io,
    os::unix::net::UnixDatagram,
    path::{Path, PathBuf},
    process::Command,
    sync::{
        Arc,
        atomic::{AtomicBool, Ordering},
    },
    thread,
    time::{Duration, Instant},
};

const CTRL_DIR: &str = "/run/wpa_supplicant";
const NOT_READY: &str = "GO Negotiation rejected: status 1";
const RESPONSE_FROM: &str = "Received GO Negotiation Response from ";

/// Runs until dropped.
pub struct Helper {
    stop: Arc<AtomicBool>,
}

impl Drop for Helper {
    fn drop(&mut self) {
        self.stop.store(true, Ordering::Relaxed);
    }
}

/// The NetworkManager object paths in a Wi-Fi Direct sink's URI.
fn paths(uri: &str) -> Option<(String, String)> {
    let query = uri.split_once('?')?.1;
    let get = |key: &str| {
        query.split('&').find_map(|kv| kv.strip_prefix(key)?.strip_prefix('=')).map(str::to_owned)
    };
    if get("protocol").as_deref() != Some("3") {
        return None;
    }
    Some((get("peer")?, get("device")?))
}

async fn property(bus: &zbus::Connection, path: &str, iface: &str, name: &str) -> Option<String> {
    let reply = bus
        .call_method(
            Some("org.freedesktop.NetworkManager"),
            path,
            Some("org.freedesktop.DBus.Properties"),
            "Get",
            &(iface, name),
        )
        .await
        .ok()?;
    let value: zbus::zvariant::OwnedValue = reply.body().deserialize().ok()?;
    String::try_from(value).ok().filter(|s| !s.is_empty())
}

/// Starts helping for a Wi-Fi Direct cast; `None` for anything else, or if it can't.
pub async fn start(uri: &str) -> Option<Helper> {
    let (peer_path, device_path) = paths(uri)?;
    let bus = zbus::Connection::system().await.ok()?;
    let peer = property(&bus, &peer_path, "org.freedesktop.NetworkManager.WifiP2PPeer", "HwAddress").await?;
    let p2p = property(&bus, &device_path, "org.freedesktop.NetworkManager.Device", "Interface").await?;
    let wifi = p2p.strip_prefix("p2p-dev-")?.to_owned();
    let dir = PathBuf::from(CTRL_DIR);
    if !dir.join(&p2p).exists() {
        return None;
    }

    let stop = Arc::new(AtomicBool::new(false));
    let flag = stop.clone();
    // Attach before returning, so we can't miss the first answer.
    let (ready_tx, ready_rx) = tokio::sync::oneshot::channel();
    thread::spawn(move || {
        unlock_channel(&dir, &wifi);
        match Ctrl::open(&dir.join(&p2p)) {
            Ok(ctrl) if ctrl.attach().is_ok() => {
                let _ = ready_tx.send(());
                watch(ctrl, &peer.to_lowercase(), &flag);
            }
            _ => {
                let _ = ready_tx.send(());
            }
        }
    });
    let _ = tokio::time::timeout(Duration::from_secs(20), ready_rx).await;
    Some(Helper { stop })
}

/// If the chip may not start a network on the channel it's using, re-join the router so it
/// relearns its country. Best effort: needs `iw`, and gives up after 15 s.
fn unlock_channel(dir: &Path, wifi: &str) {
    let locked = || {
        let link = run("iw", &["dev", wifi, "link"])?;
        let freq = link.lines().find_map(|l| l.trim().strip_prefix("freq:"))?.trim();
        let freq = freq.split('.').next()?.to_owned();
        let info = run("iw", &["dev", wifi, "info"])?;
        let phy = info.lines().find_map(|l| l.trim().strip_prefix("wiphy "))?.trim().to_owned();
        Some(no_ir(&run("iw", &["phy", &format!("phy{phy}"), "channels"])?, &freq))
    };
    if locked() != Some(true) {
        return;
    }
    if let Ok(ctrl) = Ctrl::open(&dir.join(wifi)) {
        let _ = ctrl.command("REASSOCIATE");
    }
    let until = Instant::now() + Duration::from_secs(15);
    while Instant::now() < until && locked() == Some(true) {
        thread::sleep(Duration::from_millis(500));
    }
}

fn run(cmd: &str, args: &[&str]) -> Option<String> {
    let out = Command::new(cmd).args(args).output().ok()?;
    out.status.success().then(|| String::from_utf8_lossy(&out.stdout).into_owned())
}

/// Whether `iw phy … channels` marks the channel at `freq` MHz "No IR".
fn no_ir(channels: &str, freq: &str) -> bool {
    let head = format!("* {freq} MHz");
    let mut lines = channels.lines().skip_while(|l| !l.trim_start().starts_with(&head));
    lines.next().is_some() && lines.take_while(|l| !l.trim_start().starts_with('*')).any(|l| l.contains("No IR"))
}

fn watch(ctrl: Ctrl, peer: &str, stop: &AtomicBool) {
    let mut from = String::new();
    let mut last = None::<Instant>;
    while !stop.load(Ordering::Relaxed) {
        let Some(msg) = ctrl.event() else { continue };
        if let Some(rest) = msg.split_once(RESPONSE_FROM).map(|(_, r)| r) {
            from = rest.split(' ').next().unwrap_or_default().to_lowercase();
        } else if msg.contains(NOT_READY)
            && from == peer
            && last.is_none_or(|t| t.elapsed() > Duration::from_secs(3))
        {
            last = Some(Instant::now());
            let _ = ctrl.command(&format!("P2P_CONNECT {peer} pbc go_intent=15 auth"));
            let _ = ctrl.command("P2P_LISTEN 30");
        }
    }
}

/// A wpa_supplicant control socket, attached for debug-level messages.
struct Ctrl {
    sock: UnixDatagram,
    local: PathBuf,
}

impl Ctrl {
    fn open(remote: &Path) -> io::Result<Self> {
        static COUNT: std::sync::atomic::AtomicU32 = std::sync::atomic::AtomicU32::new(0);
        let runtime = std::env::var_os("XDG_RUNTIME_DIR").map_or_else(std::env::temp_dir, PathBuf::from);
        let n = COUNT.fetch_add(1, Ordering::Relaxed);
        let local = runtime.join(format!("lapcast-wpa-{}-{n}", std::process::id()));
        let _ = std::fs::remove_file(&local);
        let sock = UnixDatagram::bind(&local)?;
        let ctrl = Ctrl { sock, local };
        ctrl.sock.connect(remote)?;
        ctrl.sock.set_read_timeout(Some(Duration::from_millis(500)))?;
        Ok(ctrl)
    }

    /// Asks for every message, including debug ones: the "not ready" answer is only logged.
    fn attach(&self) -> io::Result<()> {
        for cmd in ["ATTACH", "LEVEL 2"] {
            if self.command(cmd)? != "OK" {
                return Err(io::ErrorKind::Other.into());
            }
        }
        Ok(())
    }

    /// Sends a command and returns its reply, skipping any events in between.
    fn command(&self, cmd: &str) -> io::Result<String> {
        self.sock.send(cmd.as_bytes())?;
        let until = Instant::now() + Duration::from_secs(3);
        let mut buf = vec![0; 16384];
        while Instant::now() < until {
            match self.sock.recv(&mut buf) {
                Ok(n) if !buf[..n].starts_with(b"<") => {
                    return Ok(String::from_utf8_lossy(&buf[..n]).trim().to_owned());
                }
                Ok(_) => {}
                Err(e) if e.kind() == io::ErrorKind::WouldBlock || e.kind() == io::ErrorKind::TimedOut => {}
                Err(e) => return Err(e),
            }
        }
        Err(io::ErrorKind::TimedOut.into())
    }

    fn event(&self) -> Option<String> {
        let mut buf = vec![0; 16384];
        let n = self.sock.recv(&mut buf).ok()?;
        buf[..n].starts_with(b"<").then(|| String::from_utf8_lossy(&buf[..n]).into_owned())
    }
}

impl Drop for Ctrl {
    fn drop(&mut self) {
        let _ = self.sock.send(b"DETACH"); // harmless if never attached
        let _ = std::fs::remove_file(&self.local);
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn reads_wifi_direct_uris_only() {
        let uri = "gnome-network-displays://sink?peer=/org/freedesktop/NetworkManager/WifiP2PPeer/86&protocol=3&device=/org/freedesktop/NetworkManager/Devices/3";
        assert_eq!(
            paths(uri),
            Some((
                "/org/freedesktop/NetworkManager/WifiP2PPeer/86".into(),
                "/org/freedesktop/NetworkManager/Devices/3".into()
            ))
        );
        assert_eq!(paths("gnome-network-displays://sink?protocol=4&ip=1.2.3.4"), None);
        assert_eq!(paths("nonsense"), None);
    }

    #[test]
    fn spots_a_locked_channel() {
        let channels = "\
Band 2:
\t* 5720 MHz [144]
\t  Maximum TX power: 22.0 dBm
\t  No IR
\t* 5745 MHz [149]
\t  Maximum TX power: 22.0 dBm
\t  Channel widths: 20MHz HT40+ VHT80
\t* 5765 MHz [153]
\t  No IR
";
        assert!(!no_ir(channels, "5745"));
        assert!(no_ir(channels, "5720"));
        assert!(no_ir(channels, "5765"));
        assert!(!no_ir(channels, "2412"));
    }
}
