// SPDX-License-Identifier: MIT
//! LapCast's COSMIC panel applet: pick a screen, cast to it, stop.

mod app;
mod client;

fn main() -> cosmic::iced::Result {
    cosmic::applet::run::<app::Applet>(())
}
