// SPDX-License-Identifier: MIT

use crate::{
    client::{self, Cast, Display, Found, Phase},
    panel,
};
use cosmic::{
    Element, Task, app,
    iced::{
        Length, Limits, Subscription,
        platform_specific::shell::wayland::commands::popup::{destroy_popup, get_popup},
        window,
    },
    widget::{self, icon},
};
use tokio::sync::oneshot;

const IDLE: &[u8] = include_bytes!("../icons/idle-symbolic.svg");
const CASTING: &[u8] = include_bytes!("../icons/casting-symbolic.svg");

struct Session {
    name: String,
    phase: Phase,
    /// Taken when stopping. Dropping it also stops the cast.
    stop: Option<oneshot::Sender<()>>,
}

pub struct Applet {
    core: app::Core,
    popup: Option<window::Id>,
    found: Option<Found>,
    session: Option<Session>,
    error: Option<String>,
}

#[derive(Debug, Clone)]
pub enum Message {
    TogglePopup,
    PopupClosed(window::Id),
    Found(Found),
    Start(Display),
    Cast(Cast),
    Stop,
    OpenWindow,
    Quit,
    Done,
}

impl cosmic::Application for Applet {
    type Executor = cosmic::executor::Default;
    type Flags = ();
    type Message = Message;
    const APP_ID: &'static str = panel::ID;

    fn core(&self) -> &app::Core {
        &self.core
    }

    fn core_mut(&mut self) -> &mut app::Core {
        &mut self.core
    }

    fn init(core: app::Core, _: ()) -> (Self, app::Task<Message>) {
        (Self { core, popup: None, found: None, session: None, error: None }, Task::none())
    }

    fn on_close_requested(&self, id: window::Id) -> Option<Message> {
        Some(Message::PopupClosed(id))
    }

    fn style(&self) -> Option<cosmic::iced::theme::Style> {
        Some(cosmic::applet::style())
    }

    /// Look for displays only while the list is on screen.
    fn subscription(&self) -> Subscription<Message> {
        if self.popup.is_some() && self.session.is_none() {
            Subscription::run(client::discover).map(Message::Found)
        } else {
            Subscription::none()
        }
    }

    fn update(&mut self, message: Message) -> app::Task<Message> {
        match message {
            Message::TogglePopup => {
                if let Some(id) = self.popup.take() {
                    return destroy_popup(id);
                }
                let Some(parent) = self.core.main_window_id() else {
                    return Task::none();
                };
                self.found = None;
                let id = window::Id::unique();
                self.popup = Some(id);
                let mut settings = self.core.applet.get_popup_settings(parent, id, None, None, None);
                settings.positioner.size_limits =
                    Limits::NONE.min_width(300.0).max_width(360.0).min_height(1.0).max_height(800.0);
                return get_popup(settings);
            }
            Message::PopupClosed(id) => {
                if self.popup == Some(id) {
                    self.popup = None;
                    self.error = None;
                }
            }
            Message::Found(found) => self.found = Some(found),
            Message::Start(display) => {
                if self.session.is_some() {
                    return Task::none();
                }
                let (stop, stopped) = oneshot::channel();
                self.error = None;
                self.session =
                    Some(Session { name: display.name.clone(), phase: Phase::ChoosingScreen, stop: Some(stop) });
                let cast = Task::run(client::cast(display, stopped), |e| cosmic::Action::App(Message::Cast(e)));
                // Get out of the way of COSMIC's screen picker.
                return match self.popup.take() {
                    Some(id) => Task::batch([destroy_popup(id), cast]),
                    None => cast,
                };
            }
            Message::Cast(Cast::Phase(phase)) => {
                if let Some(s) = &mut self.session {
                    s.phase = phase;
                }
            }
            Message::Cast(Cast::Ended(error)) => {
                self.session = None;
                self.found = None;
                self.error = error;
            }
            Message::Stop => {
                if let Some(stop) = self.session.as_mut().and_then(|s| s.stop.take()) {
                    let _ = stop.send(());
                }
            }
            Message::OpenWindow => {
                let open = Task::perform(client::open_window(), |()| cosmic::Action::App(Message::Done));
                return match self.popup.take() {
                    Some(id) => Task::batch([destroy_popup(id), open]),
                    None => open,
                };
            }
            Message::Quit => {
                // Leaving the panel's list makes COSMIC stop the applet, and any cast with it.
                if let Err(e) = panel::quit() {
                    self.error = Some(e);
                }
            }
            Message::Done => {}
        }
        Task::none()
    }

    fn view(&self) -> Element<'_, Message> {
        let svg = if self.session.is_some() { CASTING } else { IDLE };
        self.core
            .applet
            .icon_button_from_handle(icon::from_svg_bytes(svg).symbolic(true))
            .on_press(Message::TogglePopup)
            .into()
    }

    fn view_window(&self, _: window::Id) -> Element<'_, Message> {
        let space = cosmic::theme::spacing();
        let mut col = widget::column::with_capacity(8)
            .spacing(space.space_xs)
            .padding([space.space_xs, space.space_s])
            .width(Length::Fill)
            .push(widget::text::heading("LapCast"));

        if let Some(s) = &self.session {
            let state = match (s.stop.is_some(), s.phase) {
                (false, _) => "Stopping…",
                (_, Phase::ChoosingScreen) => "Choose what to share in the COSMIC window",
                (_, Phase::Connecting) => "Connecting. Choose Allow on the other PC if it asks",
                (_, Phase::Retrying) => "Didn't connect yet. Trying again…",
                (_, Phase::Live) => "Casting",
            };
            col = col.push(widget::text::body(s.name.as_str())).push(widget::text::caption(state));
            if s.phase == Phase::Live {
                col = col.push(widget::text::caption("For sound, choose LapCast as the sound output."));
            }
            col = col.push(
                widget::button::destructive("Stop casting").on_press_maybe(s.stop.is_some().then_some(Message::Stop)),
            );
            return self.core.applet.popup_container(col.push(quit())).into();
        }

        if let Some(error) = &self.error {
            col = col.push(widget::text::body(error.as_str()));
        }
        match &self.found {
            Some(Found::NotInstalled) => {
                col = col.push(widget::text::body(
                    "The LapCast Linux Client isn't installed. Run ./lapcast-linux-client build in LapCast's folder.",
                ));
                return self.core.applet.popup_container(col.push(quit())).into();
            }
            Some(Found::Failed(why)) => {
                col = col.push(widget::text::body("Couldn't look for screens.")).push(widget::text::caption(why.as_str()));
            }
            Some(Found::Displays(list)) if !list.is_empty() => {
                for d in list {
                    col = col.push(
                        cosmic::applet::menu_button(widget::text::body(d.name.as_str()))
                            .on_press(Message::Start(d.clone())),
                    );
                }
            }
            _ => {
                col = col
                    .push(widget::text::body("Looking for screens…"))
                    .push(widget::text::caption("Start LapCast on the other PC, on the same network."));
            }
        }
        col = col
            .push(widget::divider::horizontal::default())
            .push(cosmic::applet::menu_button(widget::text::body("Open LapCast window")).on_press(Message::OpenWindow))
            .push(quit());
        self.core.applet.popup_container(col).into()
    }
}

/// Takes LapCast out of the panel until the next login.
fn quit<'a>() -> Element<'a, Message> {
    cosmic::applet::menu_button(widget::text::body("Quit")).on_press(Message::Quit).into()
}
