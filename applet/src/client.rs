// SPDX-License-Identifier: MIT
//! Talks to the LapCast Linux Client, which does the real work inside its Flatpak:
//! its daemon lists displays over D-Bus, and its stream program casts to one.

use cosmic::iced::futures::{SinkExt, Stream, channel::mpsc};
use std::{collections::HashMap, process::Stdio, time::Duration};
use tokio::{
    io::{AsyncBufReadExt, BufReader},
    process::{Child, Command},
    sync::oneshot,
    time::{sleep, timeout},
};
use zbus::OwnedVariant;

pub const APP: &str = "io.github.crash101g.LapCastClient";
const MANAGER: &str = "io.github.crash101g.LapCastClient.Manager";
const MANAGER_PATH: &str = "/io/github/crash101g/LapCastClient/Manager";
/// From NdSinkProtocol in the client's source. Its D-Bus notes say 3, but that's Wi-Fi Direct.
const CHROMECAST: u32 = 5;

/// Runs the stream program until it ends or our end of stdin closes. Closing stdin asks it to
/// finish properly, which also removes its sound output. That happens even if the applet dies.
const STREAM_SCRIPT: &str = r#"
exec 3<&0
/app/libexec/gnome-network-displays-stream "$1" </dev/null 3<&- &
stream=$!
(read -r _ <&3; kill -TERM $stream) 2>/dev/null &
watcher=$!
wait $stream; result=$?
kill $watcher 2>/dev/null
exit $result
"#;

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct Display {
    pub name: String,
    pub uri: String,
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub enum Found {
    NotInstalled,
    Displays(Vec<Display>),
    Failed(String),
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum Phase {
    ChoosingScreen,
    Connecting,
    /// The first try failed; the client is trying again, keeping the screen that was picked.
    Retrying,
    Live,
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub enum Cast {
    Phase(Phase),
    /// Finished, with a message if it went wrong.
    Ended(Option<String>),
}

fn flatpak() -> Command {
    let mut c = Command::new("flatpak");
    c.stdin(Stdio::null()).stdout(Stdio::null()).stderr(Stdio::null()).kill_on_drop(true);
    c
}

async fn installed() -> bool {
    flatpak().args(["info", "--user", APP]).status().await.is_ok_and(|s| s.success())
}

/// Opens the client's own window.
pub async fn open_window() {
    let _ = flatpak().args(["run", "--user", APP]).kill_on_drop(false).status().await;
}

/// Lists displays for as long as the stream is held; dropping it stops the daemon.
pub fn discover() -> impl Stream<Item = Found> {
    cosmic::iced::stream::channel(4, async move |mut out: mpsc::Sender<Found>| {
        if !installed().await {
            let _ = out.send(Found::NotInstalled).await;
            return;
        }
        let run = ["run", "--user", "--die-with-parent", "--command=gnome-network-displays-daemon", APP];
        let mut daemon = match flatpak().args(run).spawn() {
            Ok(child) => child,
            Err(e) => {
                let _ = out.send(Found::Failed(e.to_string())).await;
                return;
            }
        };
        let bus = match zbus::Connection::session().await {
            Ok(bus) => bus,
            Err(e) => {
                let _ = out.send(Found::Failed(e.to_string())).await;
                return;
            }
        };
        let mut last = None;
        loop {
            // An error here means the daemon is still starting.
            if let Ok(displays) = displays(&bus).await
                && last.as_ref() != Some(&displays)
            {
                last = Some(displays.clone());
                if out.send(Found::Displays(displays)).await.is_err() {
                    return;
                }
            }
            if let Ok(Some(status)) = daemon.try_wait() {
                let _ = out.send(Found::Failed(format!("The search stopped ({status})."))).await;
                return;
            }
            sleep(Duration::from_secs(1)).await;
        }
    })
}

async fn displays(bus: &zbus::Connection) -> zbus::Result<Vec<Display>> {
    let reply = bus
        .call_method(
            Some(MANAGER),
            MANAGER_PATH,
            Some("org.freedesktop.DBus.Properties"),
            "Get",
            &(MANAGER, "Displays"),
        )
        .await?;
    let value: OwnedVariant = reply.body().deserialize()?;
    let raw: Vec<HashMap<String, OwnedVariant>> = value.try_into()?;
    Ok(tidy(raw.iter().filter_map(parse).collect()))
}

fn parse(d: &HashMap<String, OwnedVariant>) -> Option<Display> {
    let text = |k: &str| d.get(k).and_then(|v| <&str>::try_from(v).ok()).filter(|s| !s.is_empty());
    let protocol = d.get("protocol").and_then(|v| u32::try_from(v).ok());
    // LapCast receives Miracast, so leave Chromecasts out.
    if protocol == Some(CHROMECAST) {
        return None;
    }
    Some(Display { name: text("display-name")?.to_owned(), uri: text("uri")?.to_owned() })
}

fn tidy(mut list: Vec<Display>) -> Vec<Display> {
    list.sort_by_key(|d| (d.name.to_lowercase(), d.uri.clone()));
    list.dedup_by(|a, b| a.uri == b.uri);
    list
}

/// Casts to a display until it ends, or `stop` is used or dropped.
pub fn cast(display: Display, stop: oneshot::Receiver<()>) -> impl Stream<Item = Cast> {
    cosmic::iced::stream::channel(8, async move |mut out: mpsc::Sender<Cast>| {
        // Before the client starts connecting, so it sees the receiver's first answer.
        let helper = crate::host::start(&display.uri).await;
        let child = flatpak()
            .args(["run", "--user", "--die-with-parent", "--env=G_MESSAGES_DEBUG=Gnd", "--command=sh", APP])
            .args(["-c", STREAM_SCRIPT, "lapcast", &display.uri])
            .stdin(Stdio::piped())
            .stdout(Stdio::piped())
            .stderr(Stdio::piped())
            .spawn();
        let end = match child {
            Ok(child) => follow(child, stop, helper, &mut out).await,
            Err(e) => Some(format!("Couldn't start the client: {e}")),
        };
        let _ = out.send(Cast::Ended(end)).await;
    })
}

async fn follow(
    mut child: Child,
    stop: oneshot::Receiver<()>,
    mut helper: Option<crate::host::Helper>,
    out: &mut mpsc::Sender<Cast>,
) -> Option<String> {
    let mut stdin = child.stdin.take();
    let mut stdout = BufReader::new(child.stdout.take()?).lines();
    let mut stderr = BufReader::new(child.stderr.take()?).lines();
    let (mut out_open, mut err_open) = (true, true);
    let mut phase = Phase::ChoosingScreen;
    let mut cancelled = false;
    tokio::pin!(stop);
    let _ = out.send(Cast::Phase(phase)).await;

    while out_open || err_open {
        let line = tokio::select! {
            _ = &mut stop, if stdin.is_some() => {
                drop(stdin.take());
                // It normally ends within a second. If not, dropping the child kills it.
                let _ = timeout(Duration::from_secs(5), async {
                    // keep reading, so it can't block on a full pipe
                    while out_open || err_open {
                        tokio::select! {
                            l = stdout.next_line(), if out_open => out_open = matches!(l, Ok(Some(_))),
                            l = stderr.next_line(), if err_open => err_open = matches!(l, Ok(Some(_))),
                        }
                    }
                    child.wait().await
                }).await;
                return None;
            }
            l = stdout.next_line(), if out_open => match l { Ok(Some(l)) => l, _ => { out_open = false; continue } },
            l = stderr.next_line(), if err_open => match l { Ok(Some(l)) => l, _ => { err_open = false; continue } },
        };
        cancelled |= line.contains("Failed to start screencast session");
        if let Some(next) = phase_from(&line)
            && next != phase
        {
            phase = next;
            if phase == Phase::Live {
                drop(helper.take()); // connected: nothing left to help with
            }
            let _ = out.send(Cast::Phase(phase)).await;
        }
    }
    let ok = child.wait().await.is_ok_and(|s| s.success());
    match phase {
        _ if cancelled => None, // the screen picker was closed
        Phase::Live if ok => None,
        Phase::Live => Some("Casting stopped unexpectedly.".into()),
        _ => Some("Couldn't connect. Check that LapCast is running on the other PC, and that the LapCast window is closed here.".into()),
    }
}

fn phase_from(line: &str) -> Option<Phase> {
    if line.contains("NdStream: Created screencast session") {
        Some(Phase::Connecting)
    } else if line.contains("NdWfdP2PSink: Couldn't connect, trying again") {
        Some(Phase::Retrying)
    } else if line.trim_end().ends_with("NdStream: Streaming") {
        Some(Phase::Live)
    } else {
        None
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use zbus::Variant;

    fn entry(name: &str, uri: Option<&str>, protocol: u32) -> HashMap<String, OwnedVariant> {
        let own = |v: Variant<'_>| v.try_to_owned().unwrap();
        let mut m = HashMap::from([
            ("display-name".to_owned(), own(name.into())),
            ("protocol".to_owned(), own(protocol.into())),
        ]);
        if let Some(uri) = uri {
            m.insert("uri".to_owned(), own(uri.into()));
        }
        m
    }

    #[test]
    fn lists_only_usable_miracast_displays() {
        let raw = [
            entry("Zed", Some("x://z"), 4),
            entry("Speaker", Some("x://s"), CHROMECAST),
            entry("No address", None, 4),
            entry("", Some("x://e"), 3),
            entry("alpha", Some("x://a"), 3),
            entry("alpha", Some("x://a"), 3),
        ];
        let names: Vec<_> = tidy(raw.iter().filter_map(parse).collect()).into_iter().map(|d| d.name).collect();
        assert_eq!(names, ["alpha", "Zed"]);
    }

    #[test]
    fn reads_progress_from_the_log() {
        let p = |s| phase_from(&format!("(x:2): Gnd-DEBUG: 10:00:00.000: {s}"));
        assert_eq!(p("NdStream: Created screencast session"), Some(Phase::Connecting));
        assert_eq!(p("NdStream: Starting to stream"), None);
        assert_eq!(p("NdStream: Streaming"), Some(Phase::Live));
        let retry = "(x:2): Gnd-Message: 10:00:00.000: NdWfdP2PSink: Couldn't connect, trying again (1 more after this)";
        assert_eq!(phase_from(retry), Some(Phase::Retrying));
    }
}
