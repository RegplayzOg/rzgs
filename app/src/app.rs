use crate::api::{Code, Library, Problem};
use crate::config::{Applied, Config, Remap, Step};
use crate::covers::Cover;
use crate::device::{Device, UsbDriver};
use crate::http::{Address, Fingerprint};
use crate::pages;
use crate::program::Program;
use crate::store::{Saved, Vault, hex};
use crate::theme::*;
use crate::widgets::*;
use crate::worker::{News, Task, Worker};
use eframe::egui::{
    self, Align, Align2, Frame, Id, Key, Layout, Margin, Modal, Panel, ScrollArea, Ui, UiBuilder, vec2,
};
use std::collections::{BTreeMap, BTreeSet};
use std::sync::mpsc::Receiver;
use std::time::{Duration, Instant};

const PACE: Duration = Duration::from_secs(5);

#[derive(Clone, Copy, PartialEq, Debug)]
pub enum Page {
    Home,
    Devices,
    Pair,
    Device,
    Apps,
    Program,
    Settings,
    Log,
    Account,
}

impl Page {
    fn root(self) -> Self {
        match self {
            Self::Pair | Self::Device => Self::Devices,
            Self::Program => Self::Apps,
            other => other,
        }
    }
}

#[derive(Default)]
pub struct Door {
    pub address: String,
    pub user: String,
    pub password: String,
    pub again: String,
    pub remember: bool,
    pub first: bool,
    pub busy: bool,
    pub quiet: bool,
    pub other: bool,
    pub tall: f32,
    pub problem: Option<String>,
    pub unsure: Option<(Address, Fingerprint, bool)>,
    pub changed: Option<(Address, Fingerprint)>,
}

#[derive(Clone, PartialEq, Debug)]
pub enum Act {
    Run(Task),
    Leave(Page),
    Keep(&'static str),
}

pub struct Question {
    pub title: String,
    pub text: String,
    pub yes: &'static str,
    pub danger: bool,
    pub act: Act,
}

#[derive(Default)]
pub struct Pairing {
    pub by_code: bool,
    pub pin: String,
    pub name: String,
    pub passphrase: String,
    pub code: Option<(Code, Instant)>,
}

#[derive(Default)]
pub struct Account {
    pub old_user: String,
    pub old_password: String,
    pub user: String,
    pub password: String,
    pub again: String,
}

#[derive(Default)]
pub struct Covers {
    pub open: bool,
    pub busy: bool,
    pub found: Vec<(Cover, Option<egui::TextureHandle>)>,
    pub searched: bool,
}

pub struct App {
    pub worker: Worker,
    vault: Box<dyn Vault>,
    saved: Saved,
    pub inside: bool,
    pub door: Door,
    pub page: Page,
    pub config: Config,
    pub devices: Vec<Device>,
    pub usb_driver: UsbDriver,
    pub library: Library,
    pub log: String,
    pub log_find: String,
    pub log_problems: bool,
    pub draft: BTreeMap<String, String>,
    pub lists: BTreeMap<String, Vec<Step>>,
    pub remaps: BTreeMap<String, Vec<Remap>>,
    pub stirred: (BTreeMap<String, String>, f64),
    pub refused: Option<BTreeMap<String, String>>,
    pub sure: BTreeSet<&'static str>,
    pub hurry: bool,
    pub leaving: bool,
    applied: Option<Applied>,
    waits: BTreeSet<String>,
    pub tab: String,
    pub more: bool,
    pub search: String,
    pub device: Option<(Device, Device)>,
    pub program: Option<(Program, Program)>,
    pub order: Option<Vec<Program>>,
    pub covers: Covers,
    pub pairing: Pairing,
    pub account: Account,
    pub question: Option<Question>,
    pub toast: Option<(String, Instant, bool)>,
    pub offline: bool,
    pub elsewhere: bool,
    pub restarting: bool,
    pub stopped: bool,
    pub wants_pair: bool,
    calls: Option<Receiver<bool>>,
    looked: Instant,
}

impl App {
    pub fn new(ctx: &egui::Context, vault: Box<dyn Vault>) -> Self {
        apply(ctx);
        let wake = ctx.clone();
        let saved = vault.read();
        let mut app = Self {
            worker: Worker::start(move || wake.request_repaint()),
            door: Door {
                address: if saved.address.is_empty() {
                    "localhost".into()
                } else {
                    saved.address.clone()
                },
                user: saved.user.clone(),
                other: !saved.address.is_empty() && !saved.address.starts_with("localhost"),
                remember: saved.remember || saved.address.is_empty(),
                ..Door::default()
            },
            vault,
            saved,
            inside: false,
            page: Page::Home,
            config: Config::default(),
            devices: Vec::new(),
            usb_driver: UsbDriver::default(),
            library: Library::default(),
            log: String::new(),
            log_find: String::new(),
            log_problems: false,
            draft: BTreeMap::new(),
            lists: BTreeMap::new(),
            remaps: BTreeMap::new(),
            stirred: (BTreeMap::new(), 0.0),
            refused: None,
            sure: BTreeSet::new(),
            hurry: false,
            leaving: false,
            applied: None,
            waits: BTreeSet::new(),
            tab: "General".into(),
            more: false,
            search: String::new(),
            device: None,
            program: None,
            order: None,
            covers: Covers::default(),
            pairing: Pairing::default(),
            account: Account::default(),
            question: None,
            toast: None,
            offline: false,
            elsewhere: false,
            restarting: false,
            stopped: false,
            wants_pair: false,
            calls: None,
            looked: Instant::now(),
        };
        if app.saved.remember
            && let Some(password) = app
                .vault
                .password(&app.saved.address, &app.saved.user)
                .filter(|password| !password.is_empty())
        {
            app.door.password = password;
            app.door.quiet = true;
            app.knock();
        }
        app
    }

    pub fn hear(&mut self, calls: Receiver<bool>) {
        self.calls = Some(calls);
    }

    fn answer(&mut self, ctx: &egui::Context) {
        let Some(calls) = &self.calls else { return };
        let Some(pair) = calls.try_iter().reduce(|one, other| one || other) else {
            return;
        };
        ctx.send_viewport_cmd(egui::ViewportCommand::Minimized(false));
        ctx.send_viewport_cmd(egui::ViewportCommand::Focus);
        if !pair {
            return;
        }
        if self.inside {
            self.go(Page::Pair);
        } else {
            self.wants_pair = true;
        }
    }

    pub fn is_windows(&self) -> bool {
        self.config.platform == "windows"
    }

    pub fn host_name(&self) -> String {
        if self.library.host_name.is_empty() {
            self.door.address.clone()
        } else {
            self.library.host_name.clone()
        }
    }

    pub fn running(&self) -> Option<&Program> {
        self.library
            .programs
            .iter()
            .find(|program| program.uuid() == self.library.running)
    }

    pub fn restart_needed(&self) -> Vec<String> {
        match &self.config.restart_needed {
            Some(keys) => keys.clone(),
            None => self.waits.iter().cloned().collect(),
        }
    }

    pub fn far(&self) -> bool {
        Address::parse(&self.saved.address).is_some_and(|address| !address.is_local())
    }

    pub fn busy(&self) -> bool {
        self.worker.waiting > 0 || self.restarting
    }

    pub fn say(&mut self, text: impl Into<String>) {
        self.toast = Some((text.into(), Instant::now(), false));
    }

    fn complain(&mut self, text: String) {
        self.toast = Some((text, Instant::now(), true));
    }

    pub fn ask(&mut self, task: Task) {
        self.elsewhere = false;
        self.worker.ask(task);
    }

    pub fn confirm(
        &mut self,
        title: impl Into<String>,
        text: impl Into<String>,
        yes: &'static str,
        danger: bool,
        act: Act,
    ) {
        self.question = Some(Question {
            title: title.into(),
            text: text.into(),
            yes,
            danger,
            act,
        });
    }

    pub fn unsaved(&self) -> bool {
        match self.page {
            Page::Device => self.device.as_ref().is_some_and(|(now, was)| now != was),
            Page::Program => self.program.as_ref().is_some_and(|(now, was)| now != was),
            Page::Apps => self.order.is_some(),
            _ => false,
        }
    }

    pub fn go(&mut self, page: Page) {
        if self.unsaved() {
            self.confirm(
                "Throw away your changes?",
                "They are not saved yet.",
                "Throw away",
                true,
                Act::Leave(page),
            );
        } else {
            self.enter(page);
        }
    }

    pub fn enter(&mut self, page: Page) {
        self.device = None;
        self.program = None;
        self.order = None;
        self.covers = Covers::default();
        if page != Page::Pair {
            self.pairing = Pairing::default();
        }
        if page != Page::Account {
            self.account = Account::default();
        }
        if page == Page::Log && self.page != Page::Log {
            self.ask(Task::ReadLog);
        }
        self.page = page;
    }

    pub fn open_device(&mut self, device: Device) {
        self.enter(Page::Device);
        self.device = Some((device.clone(), device));
    }

    pub fn open_program(&mut self, program: Program) {
        self.enter(Page::Program);
        self.program = Some((program.clone(), program));
    }

    fn knock(&mut self) {
        let Some(address) = Address::parse(&self.door.address) else {
            self.door.problem = Some("That address does not look right.".into());
            return;
        };
        self.door.problem = None;
        self.door.changed = None;
        self.door.unsure = None;
        self.door.busy = true;
        let trusted = self.saved.trusted(&address);
        self.worker.ask(Task::Meet(address, trusted));
    }

    fn step_in(&mut self, address: Address, found: Fingerprint, first: bool) {
        self.saved.trust(&address, found);
        self.vault.write(&self.saved);
        self.door.unsure = None;
        if first != self.door.first {
            self.door.first = first;
            self.door.busy = false;
            self.door.quiet = false;
            self.door.problem = None;
            return;
        }
        self.door.busy = true;
        self.worker.ask(Task::SignIn {
            address,
            trusted: found,
            user: self.door.user.trim().to_owned(),
            password: self.door.password.clone(),
            first,
        });
    }

    fn keep(&mut self) {
        let Some(address) = Address::parse(&self.door.address) else {
            return;
        };
        let user = self.door.user.trim().to_owned();
        let address = address.to_string();
        if (&self.saved.address, &self.saved.user) != (&address, &user)
            && !self.saved.address.is_empty()
        {
            self.vault
                .keep_password(&self.saved.address, &self.saved.user, None);
        }
        let password = self.door.remember.then_some(self.door.password.as_str());
        let kept = self.vault.keep_password(&address, &user, password);
        self.saved.address = address;
        self.saved.user = user;
        self.saved.remember = self.door.remember && kept;
        self.vault.write(&self.saved);
        if self.door.remember && !kept {
            self.say("Signed in. This system could not store your password.");
        }
    }

    fn sign_out(&mut self, problem: Option<String>) {
        self.inside = false;
        self.enter(Page::Home);
        self.draft.clear();
        self.lists.clear();
        self.remaps.clear();
        self.refused = None;
        self.sure.clear();
        self.hurry = false;
        self.applied = None;
        self.waits.clear();
        self.door.busy = false;
        self.door.quiet = false;
        self.door.first = false;
        self.door.password.clear();
        self.door.again.clear();
        self.door.problem = problem;
        self.devices.clear();
        self.library = Library::default();
        self.config = Config::default();
        self.log.clear();
        self.restarting = false;
        self.stopped = false;
        self.offline = false;
        self.elsewhere = false;
    }

    pub fn forget(&mut self) {
        self.vault
            .keep_password(&self.saved.address, &self.saved.user, None);
        self.saved.remember = false;
        self.vault.write(&self.saved);
        self.worker.ask(Task::SignOut);
        self.sign_out(None);
    }

    fn listen(&mut self, ctx: &egui::Context) {
        while let Some(news) = self.worker.hear() {
            match news {
                News::Met {
                    address,
                    found,
                    first_login,
                } => {
                    if self.saved.trusted(&address).is_some() || address.is_local() {
                        self.step_in(address, found, first_login);
                    } else {
                        self.door.busy = false;
                        self.door.quiet = false;
                        self.door.unsure = Some((address, found, first_login));
                    }
                }
                News::SignedIn => {
                    self.keep();
                    self.inside = true;
                    self.door.busy = false;
                    self.door.quiet = false;
                    self.door.first = false;
                    self.door.password.clear();
                    self.door.again.clear();
                    self.page = if std::mem::take(&mut self.wants_pair) {
                        Page::Pair
                    } else {
                        Page::Home
                    };
                }
                News::Config(config) => {
                    self.config = config;
                    self.answered();
                    pages::settings::sync(self);
                }
                News::Applied(applied) => self.applied = applied,
                News::Devices(devices) => {
                    self.devices = devices;
                    self.answered();
                }
                News::UsbDriver(driver) => self.usb_driver = driver,
                News::Library(library) => self.library = library,
                News::Log(log) => self.log = log,
                News::Code(code) => self.pairing.code = Some((code, Instant::now())),
                News::Covers(found) => {
                    self.covers.searched = true;
                    self.covers.found = found
                        .into_iter()
                        .map(|cover| {
                            let picture = cover.picture.as_ref().map(|(w, h, data)| {
                                ctx.load_texture(
                                    &cover.key,
                                    egui::ColorImage::from_rgba_unmultiplied([*w, *h], data),
                                    egui::TextureOptions::LINEAR,
                                )
                            });
                            (cover, picture)
                        })
                        .collect();
                }
                News::CoverSaved(path) => {
                    if let Some((program, _)) = &mut self.program {
                        program.image = path;
                    }
                    self.covers = Covers::default();
                }
                News::Moved(address) => {
                    if let Some(found) =
                        Address::parse(&self.door.address).and_then(|old| self.saved.trusted(&old))
                    {
                        self.saved.trust(&address, found);
                    }
                    self.door.address = address.to_string();
                    if self.saved.remember
                        && let Some(password) = self
                            .vault
                            .password(&self.saved.address, &self.saved.user)
                    {
                        self.vault
                            .keep_password(&self.saved.address, &self.saved.user, None);
                        self.vault.keep_password(
                            &self.door.address,
                            &self.saved.user,
                            Some(&password),
                        );
                    }
                    self.saved.address = self.door.address.clone();
                    self.vault.write(&self.saved);
                }
                News::Restarting => self.restarting = true,
                News::Back => {
                    self.restarting = false;
                    self.waits.clear();
                    self.answered();
                    self.say("rzgs is back.");
                }
                News::Stopped => self.stopped = true,
                News::Done(task) => self.done(task),
                News::Failed(task, problem) => self.failed(task, problem),
            }
        }
    }

    fn answered(&mut self) {
        if std::mem::take(&mut self.offline) {
            self.refused = None;
        }
    }

    fn done(&mut self, task: Task) {
        match task {
            Task::SaveConfig(changes) => {
                self.draft
                    .retain(|key, value| changes.get(key) != Some(value));
                self.sure.clear();
                self.refused = None;
                pages::settings::sync(self);
                match self.applied.take() {
                    None => {
                        self.waits.extend(changes.into_keys());
                        self.say("Saved.");
                    }
                    Some(applied) if !applied.next.is_empty() => {
                        self.say("Saved. Works the next time you connect.");
                    }
                    Some(applied) if applied.restart.iter().any(|key| changes.contains_key(key)) => {
                        self.say("Saved.");
                    }
                    Some(_) => self.say("Saved. It works right away."),
                }
            }
            Task::SaveDevice(device) => {
                if let Some((now, was)) = &mut self.device
                    && now.uuid == device.uuid
                {
                    *was = device;
                }
                self.say("Saved. It works right away.");
            }
            Task::Disconnect(_) => self.say("Disconnected."),
            Task::Unpair(_) | Task::UnpairAll => {
                self.enter(Page::Devices);
                self.say("Unpaired.");
            }
            Task::Pair { .. } => {
                self.enter(Page::Devices);
                self.say("Paired. Open the device to choose what it can do.");
            }
            Task::SaveProgram(_) => {
                self.enter(Page::Apps);
                self.say("Saved.");
            }
            Task::DeleteProgram(_) => {
                self.enter(Page::Apps);
                self.say("Deleted.");
            }
            Task::Reorder(_) => {
                self.order = None;
                self.say("Saved.");
            }
            Task::CloseApp => self.say("Stopped."),
            Task::ResetScreens => self.say("Done. Set your screens the way you want them."),
            Task::ChangeLogin { user, password, .. } => {
                if !user.is_empty() {
                    self.door.user = user;
                }
                self.door.password = password;
                self.door.remember = self.saved.remember;
                self.keep();
                self.door.password.clear();
                self.account = Account::default();
                self.say("Login changed.");
            }
            Task::FindCovers(_) => self.covers.busy = false,
            _ => {}
        }
    }

    fn failed(&mut self, task: Task, problem: Problem) {
        match &task {
            Task::Meet(address, _) => {
                self.door.busy = false;
                self.door.quiet = false;
                if let Problem::IdentityChanged(found) = &problem {
                    self.door.changed = Some((address.clone(), *found));
                }
                self.door.problem = Some(problem.text());
                return;
            }
            Task::SignIn { .. } => {
                self.door.busy = false;
                self.door.quiet = false;
                if self.inside {
                    self.complain(problem.text());
                } else {
                    self.door.problem = Some(problem.text());
                }
                return;
            }
            Task::Watch => {
                match problem {
                    Problem::SignedOut => {
                        self.elsewhere = true;
                        self.offline = false;
                    }
                    Problem::Unreachable | Problem::Silent => self.offline = true,
                    other => self.complain(other.text()),
                }
                return;
            }
            Task::FindCovers(_) => self.covers.busy = false,
            Task::Restart(_) => self.restarting = false,
            Task::SaveConfig(changes) => {
                self.leaving = false;
                if matches!(problem, Problem::Unreachable | Problem::Silent) {
                    self.offline = true;
                    return;
                }
                self.refused = Some(changes.clone());
            }
            _ => {}
        }
        match problem {
            Problem::SignedOut | Problem::NeedsLogin => self.sign_out(Some(problem.text())),
            other => self.complain(other.text()),
        }
    }

    fn poll(&mut self, ctx: &egui::Context) {
        let awake = ctx.input(|input| input.viewport().focused.unwrap_or(true));
        if !awake || self.elsewhere || self.stopped {
            return;
        }
        let since = self.looked.elapsed();
        if since >= PACE {
            if !self.busy() {
                self.looked = Instant::now();
                self.worker.ask(Task::Watch);
                if self.page == Page::Log && !self.offline {
                    self.worker.ask(Task::ReadLog);
                }
            }
            ctx.request_repaint_after(PACE);
        } else {
            ctx.request_repaint_after(PACE - since);
        }
    }

    pub fn frame(&mut self, ui: &mut Ui) {
        let ctx = ui.ctx().clone();
        self.listen(&ctx);
        self.answer(&ctx);
        if self.inside {
            self.poll(&ctx);
            self.indoors(ui);
            pages::settings::keep(self, &ctx);
        } else {
            self.doorstep(ui);
        }
        self.dialog(&ctx);
        self.show_toast(&ctx);
    }

    fn doorstep(&mut self, ui: &mut Ui) {
        egui::CentralPanel::default()
            .frame(Frame::new().fill(BASE))
            .show(ui, |ui| {
                let room = ui.available_height();
                let tall = if self.door.tall > 0.0 {
                    self.door.tall
                } else {
                    360.0
                };
                ScrollArea::vertical().show(ui, |ui| {
                    ui.add_space(((room - tall) / 2.0).max(24.0));
                    ui.vertical_centered(|ui| {
                        ui.set_max_width(320.0);
                        let shown =
                            ui.with_layout(Layout::top_down(Align::Min), |ui| self.sign_in(ui));
                        self.door.tall = shown.response.rect.height();
                    });
                    ui.add_space(24.0);
                });
            });
    }

    fn sign_in(&mut self, ui: &mut Ui) {
        let width = 320.0;
        let (mark, _) = ui.allocate_exact_size(vec2(44.0, 44.0), egui::Sense::hover());
        crate::mark::paint(ui, mark);
        ui.add_space(8.0);
        if self.door.quiet && self.door.busy {
            title_text(ui, "Connecting");
            note(ui, &format!("Signing in to {}.", self.door.address));
            return;
        }
        if let Some((address, found, first)) = self.door.unsure.clone() {
            title_text(ui, "New PC");
            note(
                ui,
                &format!(
                    "You have not used {address} from here before. Only go on if this is your own PC on a network you trust."
                ),
            );
            ui.add_space(4.0);
            note(ui, &format!("Identity code: {}", &hex(&found)[..16]));
            ui.add_space(12.0);
            ui.horizontal(|ui| {
                if button(ui, "Go on", Tone::Main).clicked() {
                    self.step_in(address, found, first);
                }
                if button(ui, "Cancel", Tone::Quiet).clicked() {
                    self.door.unsure = None;
                }
            });
            return;
        }
        if self.door.first {
            title_text(ui, "Create a login");
            note(ui, "This rzgs is new. Choose the login for managing it.");
        } else {
            title_text(ui, "Sign in to rzgs");
            note(ui, "Use the login you chose when you set it up. It is the same one as on the web page.");
        }
        ui.add_space(12.0);
        let busy = self.door.busy;
        let mut send = false;
        ui.add_enabled_ui(!busy, |ui| {
            if !self.door.first && self.door.other {
                let place = field(
                    ui,
                    &mut self.door.address,
                    "Address of the PC",
                    "Address, for example 192.168.1.20",
                    width,
                );
                send |= entered(ui, &place);
            }
            let user = field(ui, &mut self.door.user, "Username", "Username", width);
            send |= entered(ui, &user);
            let word = secret(ui, &mut self.door.password, "Password", width);
            send |= entered(ui, &word);
            if self.door.first {
                let again = secret(ui, &mut self.door.again, "Password again", width);
                send |= entered(ui, &again);
            }
            ui.add_space(4.0);
            switch_row(ui, "Stay signed in", "", &mut self.door.remember);
        });
        let ask_place = !self.door.first && !self.door.other;
        let ready = !self.door.user.trim().is_empty()
            && !self.door.password.is_empty()
            && (!self.door.first || self.door.password == self.door.again);
        if self.door.first
            && !self.door.again.is_empty()
            && self.door.password != self.door.again
        {
            warn(ui, "The two passwords are different.");
        }
        if let Some(problem) = &self.door.problem {
            warn(ui, problem);
        }
        ui.add_space(4.0);
        let label = match (busy, self.door.first) {
            (true, _) => "Connecting",
            (_, true) => "Create login",
            _ => "Sign in",
        };
        let changed = self.door.changed.clone();
        ui.horizontal(|ui| {
            ui.add_enabled_ui(ready && !busy, |ui| {
                if button(ui, label, Tone::Main).clicked() || (send && ready && !busy) {
                    self.knock();
                }
            });
            if ask_place
                && changed.is_none()
                && !busy
                && button(ui, "Use another PC", Tone::Bare).clicked()
            {
                self.door.other = true;
            }
            if let Some((address, found)) = changed
                && button(ui, "It is my PC, go on", Tone::Quiet).clicked()
            {
                self.saved.trust(&address, found);
                self.vault.write(&self.saved);
                self.door.changed = None;
                self.door.problem = None;
                if ready {
                    self.knock();
                }
            }
        });
    }

    fn indoors(&mut self, ui: &mut Ui) {
        Panel::left("side")
            .exact_size(SIDE)
            .resizable(false)
            .show_separator_line(false)
            .frame(
                Frame::new()
                    .fill(BASE)
                    .inner_margin(Margin::symmetric(14, 20)),
            )
            .show(ui, |ui| self.side(ui));
        if self.unsaved() {
            Panel::bottom("save")
                .exact_size(64.0)
                .show_separator_line(false)
                .frame(
                    Frame::new()
                        .fill(BASE)
                        .inner_margin(Margin::symmetric(PAD.x as i8, 14)),
                )
                .show(ui, |ui| {
                    let mut area = ui.available_rect_before_wrap();
                    area.set_width(area.width().min(CONTENT));
                    ui.painter().hline(
                        area.x_range(),
                        area.top() - 14.0,
                        egui::Stroke::new(1.0, LINE),
                    );
                    pages::save_bar(self, &mut ui.new_child(UiBuilder::new().max_rect(area)));
                });
        }
        egui::CentralPanel::default()
            .frame(Frame::new().fill(BASE))
            .show(ui, |ui| {
                if self.page == Page::Log {
                    Frame::new()
                        .inner_margin(Margin::symmetric(PAD.x as i8, PAD.y as i8))
                        .show(ui, |ui| pages::log::show(self, ui));
                    return;
                }
                Frame::new()
                    .inner_margin(Margin::symmetric(PAD.x as i8, 0))
                    .show(ui, |ui| {
                        ui.set_width(ui.available_width().min(CONTENT));
                        self.banner(ui);
                    });
                let salt = (self.page as usize, self.tab.clone());
                ScrollArea::vertical()
                    .id_salt(salt)
                    .auto_shrink(false)
                    .show(ui, |ui| {
                        Frame::new()
                            .inner_margin(Margin::symmetric(PAD.x as i8, PAD.y as i8))
                            .show(ui, |ui| {
                                ui.set_width(ui.available_width().min(CONTENT));
                                pages::show(self, ui);
                            });
                    });
            });
        let (save, leave) = ui.input_mut(|input| {
            (
                input.consume_key(egui::Modifiers::COMMAND, Key::S),
                input.key_pressed(Key::Escape),
            )
        });
        if save && self.question.is_none() {
            if self.page == Page::Settings {
                self.hurry = true;
            } else {
                pages::save(self);
            }
        }
        if leave && self.question.is_none() && self.page != self.page.root() {
            let root = self.page.root();
            self.go(root);
        }
    }

    fn side(&mut self, ui: &mut Ui) {
        ui.horizontal(|ui| {
            let (rect, _) = ui.allocate_exact_size(vec2(26.0, 26.0), egui::Sense::hover());
            crate::mark::paint(ui, rect);
            ui.add(
                egui::Label::new(
                    egui::RichText::new(self.host_name())
                        .font(heading())
                        .color(TEXT),
                )
                .truncate(),
            );
        });
        ui.add_space(18.0);
        ui.spacing_mut().item_spacing.y = 4.0;
        let here = self.page.root();
        for (page, picture, text) in [
            (Page::Home, Icon::Home, "Home"),
            (Page::Devices, Icon::Devices, "Devices"),
            (Page::Apps, Icon::Apps, "Apps"),
            (Page::Settings, Icon::Settings, "Settings"),
            (Page::Log, Icon::Log, "Log"),
        ] {
            if nav(ui, picture, text, here == page) {
                self.go(page);
            }
        }
        ui.with_layout(Layout::bottom_up(Align::Min), |ui| {
            if nav(ui, Icon::Account, "Account", here == Page::Account) {
                self.go(Page::Account);
            }
        });
    }

    fn banner(&mut self, ui: &mut Ui) {
        let settings = self.page == Page::Settings;
        let waits = if settings || self.page == Page::Home {
            pages::settings::waiting(self)
        } else {
            None
        };
        let (text, action) = if self.stopped {
            ("rzgs is closed. Start it again on the PC.", Some("Look again"))
        } else if self.restarting {
            ("rzgs is restarting.", None)
        } else if self.offline {
            ("rzgs is not answering. Trying again.", None)
        } else if self.elsewhere {
            (
                "The web page is open somewhere, so this app is waiting.",
                Some("Resume"),
            )
        } else if settings && self.refused.is_some() {
            ("Your last change is not saved.", Some("Try again"))
        } else if let Some(waits) = &waits {
            (waits.as_str(), Some("Restart now"))
        } else {
            return;
        };
        ui.add_space(20.0);
        Frame::new()
            .fill(CARD)
            .corner_radius(10)
            .inner_margin(Margin::symmetric(16, 8))
            .show(ui, |ui| {
                ui.set_min_width(ui.available_width());
                row(ui, text, "", 110.0, |ui| {
                    if let Some(action) = action
                        && button(ui, action, Tone::Quiet).clicked()
                    {
                        match action {
                            "Restart now" => pages::restart(self),
                            "Try again" => self.refused = None,
                            _ => {
                                self.stopped = false;
                                self.ask(Task::Refresh);
                            }
                        }
                    }
                });
            });
        ui.add_space(6.0);
    }

    fn dialog(&mut self, ctx: &egui::Context) {
        let Some(question) = &self.question else {
            return;
        };
        let mut answer = None;
        let shown = Modal::new(Id::unique("question"))
            .frame(
                Frame::new()
                    .fill(CARD)
                    .corner_radius(14)
                    .inner_margin(Margin::same(24)),
            )
            .show(ctx, |ui| {
                ui.set_width(340.0);
                heading_text(ui, &question.title);
                if !question.text.is_empty() {
                    note(ui, &question.text);
                }
                ui.add_space(12.0);
                ui.with_layout(Layout::right_to_left(Align::Center), |ui| {
                    let tone = if question.danger {
                        Tone::Danger
                    } else {
                        Tone::Main
                    };
                    if button(ui, question.yes, tone).clicked() {
                        answer = Some(true);
                    }
                    if button(ui, "Cancel", Tone::Bare).clicked() {
                        answer = Some(false);
                    }
                });
            });
        if shown.should_close() {
            answer = answer.or(Some(false));
        }
        if let Some(yes) = answer
            && let Some(question) = self.question.take()
        {
            match question.act {
                Act::Run(task) if yes => self.ask(task),
                Act::Leave(page) if yes => self.enter(page),
                Act::Keep(key) if yes => {
                    self.sure.insert(key);
                }
                Act::Keep(key) => {
                    self.draft.remove(key);
                    self.leaving = false;
                }
                _ => {}
            }
        }
    }

    fn show_toast(&mut self, ctx: &egui::Context) {
        let Some((text, since, bad)) = &self.toast else {
            return;
        };
        let stay = Duration::from_secs(if *bad { 9 } else { 4 });
        let age = since.elapsed();
        if age >= stay {
            self.toast = None;
            return;
        }
        let area = egui::Area::new(Id::unique("toast"))
            .order(egui::Order::Foreground)
            .anchor(Align2::CENTER_BOTTOM, vec2(SIDE / 2.0, -28.0))
            .interactable(true)
            .show(ctx, |ui| {
                Frame::new()
                    .fill(LIGHT)
                    .corner_radius(10)
                    .inner_margin(Margin::symmetric(16, 10))
                    .show(ui, |ui| {
                        ui.set_max_width(440.0);
                        ui.add(
                            egui::Label::new(egui::RichText::new(text).font(body()).color(INK))
                                .wrap_mode(egui::TextWrapMode::Extend),
                        );
                    });
            });
        if area.response.contains_pointer() && ctx.input(|input| input.pointer.any_click()) {
            self.toast = None;
        }
        ctx.request_repaint_after(stay - age);
    }
}

impl eframe::App for App {
    fn ui(&mut self, ui: &mut Ui, _: &mut eframe::Frame) {
        self.frame(ui);
    }

    fn clear_color(&self, _: &egui::Visuals) -> [f32; 4] {
        BASE.to_normalized_gamma_f32()
    }
}
