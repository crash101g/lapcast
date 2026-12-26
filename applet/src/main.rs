// SPDX-License-Identifier: MIT
//! LapCast's COSMIC panel applet: pick a screen, cast to it, stop.

mod app;
mod client;
mod host;
mod panel;

fn main() -> cosmic::iced::Result {
    let show = match std::env::args().nth(1).as_deref() {
        // At login: put the applet back if it was quit.
        Some("--show-if-quit") => Some(false),
        // From the app list: put it in the panel either way.
        Some("--show") => Some(true),
        _ => None,
    };
    if let Some(always) = show {
        if let Err(e) = panel::show(always) {
            eprintln!("lapcast-applet: {e}");
            std::process::exit(1);
        }
        return Ok(());
    }
    cosmic::applet::run::<app::Applet>(())
}
