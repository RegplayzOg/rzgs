mod support;

use rzgs::app::{App, Page};
use rzgs::device::UsbDriver;
use rzgs::store::{Saved, Vault};
use eframe::egui::{self, Role, accesskit};
use egui_kittest::Harness;
use egui_kittest::kittest::{NodeT, Queryable};
use serde_json::json;
use std::sync::{Arc, Mutex};
use std::time::{Duration, Instant};
use support::{Fake, parse};

type Kept = Arc<Mutex<(Saved, Vec<(String, String, String)>)>>;

struct Memory(Kept);

impl Vault for Memory {
    fn read(&self) -> Saved {
        self.0.lock().unwrap().0.clone()
    }
    fn write(&self, saved: &Saved) {
        self.0.lock().unwrap().0 = saved.clone();
    }
    fn password(&self, address: &str, user: &str) -> Option<String> {
        let kept = self.0.lock().unwrap();
        kept.1
            .iter()
            .find(|(a, u, _)| a == address && u == user)
            .map(|(_, _, password)| password.clone())
    }
    fn keep_password(&self, address: &str, user: &str, password: Option<&str>) -> bool {
        let mut kept = self.0.lock().unwrap();
        kept.1.retain(|(a, u, _)| !(a == address && u == user));
        if let Some(password) = password {
            kept.1.push((address.into(), user.into(), password.into()));
        }
        true
    }
}

struct Screen {
    harness: Harness<'static, Option<App>>,
    fake: Fake,
    kept: Kept,
}

impl Screen {
    fn open(fake: Fake, kept: Kept) -> Self {
        let memory = kept.clone();
        let harness = Harness::builder()
            .with_size(egui::vec2(1020.0, 720.0))
            .with_pixels_per_point(
                std::env::var("SCALE").map_or(1.0, |scale| scale.parse().unwrap()),
            )
            .with_max_steps(60)
            .wgpu()
            .build_ui_state(
                move |ui, app: &mut Option<App>| {
                    let app = app.get_or_insert_with(|| {
                        App::new(ui.ctx(), Box::new(Memory(memory.clone())))
                    });
                    app.frame(ui);
                },
                None,
            );
        let mut screen = Self {
            harness,
            fake,
            kept,
        };
        screen.settle();
        screen
    }

    fn fresh() -> Self {
        let fake = Fake::start();
        let kept = Kept::default();
        let address = format!("localhost:{}", fake.port);
        kept.lock().unwrap().0.address = address;
        Self::open(fake, kept)
    }

    fn inside() -> Self {
        let mut screen = Self::fresh();
        screen.write("Username", "owner");
        screen.write("Password", "p\"ass wörd");
        screen.press("Sign in");
        assert!(screen.app().inside);
        screen
    }

    fn app(&mut self) -> &mut App {
        self.harness.state_mut().as_mut().unwrap()
    }

    fn settle(&mut self) {
        let end = Instant::now() + Duration::from_secs(20);
        let mut calm = 0;
        while calm < 2 {
            self.harness.run_steps(if calm == 0 { 3 } else { 12 });
            let app = self.harness.state_mut().as_mut().unwrap();
            if !app.busy() && !app.door.busy {
                calm += 1;
                continue;
            }
            calm = 0;
            assert!(Instant::now() < end, "still busy");
            std::thread::sleep(Duration::from_millis(8));
        }
    }

    fn press(&mut self, name: &str) {
        self.press_nth(name, 0);
    }

    fn press_nth(&mut self, name: &str, index: usize) {
        let point = {
            let found: Vec<_> = self
                .harness
                .query_all(egui_kittest::kittest::By::new().predicate({
                    let name = name.to_owned();
                    move |node| {
                        node.label().as_deref() == Some(name.as_str())
                            && matches!(
                                node.role(),
                                Role::Button
                                    | Role::Tab
                                    | Role::Switch
                                    | Role::ComboBox
                                    | Role::ListBoxOption
                                    | accesskit::Role::RadioButton
                            )
                    }
                }))
                .collect();
            assert!(!found.is_empty(), "no button called {name}: {}", self.words());
            found[index].scroll_to_me();
            index
        };
        self.harness.run_steps(8);
        {
            let found: Vec<_> = self
                .harness
                .query_all(egui_kittest::kittest::By::new().predicate({
                    let name = name.to_owned();
                    move |node| {
                        node.label().as_deref() == Some(name.as_str())
                            && !matches!(
                                node.role(),
                                Role::Label | Role::TextInput | Role::PasswordInput
                            )
                    }
                }))
                .collect();
            found[point].click();
        }
        self.harness.run_steps(2);
        self.settle();
    }

    fn write(&mut self, name: &str, text: &str) {
        {
            let box_ = self.input(name);
            box_.scroll_to_me();
        }
        self.harness.run_steps(6);
        self.input(name).click();
        self.harness.run_steps(2);
        self.harness
            .key_press_modifiers(egui::Modifiers::COMMAND, egui::Key::A);
        self.harness.run_steps(1);
        if text.is_empty() {
            self.harness.key_press(egui::Key::Backspace);
        } else {
            self.harness.event(egui::Event::Text(text.into()));
        }
        self.harness.run_steps(3);
    }

    fn stored(&self, key: &str) -> Option<String> {
        self.fake.look(|state| parse(&state.file).get(key).cloned())
    }

    fn input(&self, name: &str) -> egui_kittest::Node<'_> {
        let name = name.to_owned();
        let shown = name.clone();
        self.harness
            .query_all(egui_kittest::kittest::By::new().predicate(move |node| {
                node.label().as_deref() == Some(name.as_str())
                    && matches!(
                        node.role(),
                        Role::TextInput | Role::PasswordInput
                    )
            }))
            .next()
            .unwrap_or_else(|| panic!("no box called {shown}"))
    }

    fn words(&self) -> String {
        let mut all = Vec::new();
        for node in self
            .harness
            .query_all(egui_kittest::kittest::By::new().predicate(|_| true))
        {
            let node = node.accesskit_node();
            if let Some(text) = node.label().or_else(|| node.value()) {
                all.push(text);
            }
        }
        all.join(" | ")
    }

    fn has(&self, text: &str) -> bool {
        self.words().contains(text)
    }

    fn picture(&mut self, name: &str) {
        let Ok(folder) = std::env::var("SHOTS") else {
            return;
        };
        self.harness.remove_cursor();
        self.harness.run_steps(12);
        let picture = self.harness.render().unwrap();
        picture
            .save(std::path::Path::new(&folder).join(format!("{name}.png")))
            .unwrap();
    }
}

#[test]
fn signing_in_and_staying_signed_in() {
    let mut screen = Screen::fresh();
    screen.picture("01-sign-in");
    screen.write("Username", "owner");
    screen.write("Password", "wrong");
    screen.press("Sign in");
    assert!(screen.has("Wrong username or password."));
    screen.write("Password", "p\"ass wörd");
    screen.press("Stay signed in");
    screen.press("Sign in");
    assert!(screen.has("My Phone is connected"), "{}", screen.words());
    screen.picture("02-home");
    let (fake, kept) = (screen.fake.clone(), screen.kept.clone());
    {
        let kept = kept.lock().unwrap();
        assert!(kept.0.remember);
        assert_eq!(kept.1.len(), 1);
        assert!(!serde_json::to_string(&kept.0).unwrap().contains("wörd"));
    }
    drop(screen);
    let mut again = Screen::open(fake.clone(), kept.clone());
    assert!(again.app().inside);
    again.press("Account");
    again.picture("14-account");
    again.press("Sign out");
    assert!(!again.app().inside);
    assert!(kept.lock().unwrap().1.is_empty());
    drop(again);
    let mut last = Screen::open(fake, kept);
    assert!(!last.app().inside);
}

#[test]
fn a_new_apollo() {
    let fake = Fake::start();
    fake.change(|state| {
        state.user.clear();
        state.password.clear();
    });
    let kept = Kept::default();
    kept.lock().unwrap().0.address = format!("localhost:{}", fake.port);
    let mut screen = Screen::open(fake, kept);
    screen.write("Username", "me");
    screen.write("Password", "secret");
    screen.press("Sign in");
    assert!(screen.has("Create a login"));
    screen.write("Password again", "secre");
    assert!(screen.has("The two passwords are different."));
    screen.picture("03-first-login");
    screen.write("Password again", "secret");
    screen.press("Create login");
    assert!(screen.app().inside);
    assert_eq!(screen.fake.look(|state| state.user.clone()), "me");
}

#[test]
fn a_pc_whose_identity_changed() {
    let fake = Fake::start();
    let kept = Kept::default();
    let address = format!("localhost:{}", fake.port);
    {
        let mut kept = kept.lock().unwrap();
        kept.0.address = address.clone();
        kept.0.known.push((address, "ab".repeat(32)));
    }
    let mut screen = Screen::open(fake, kept);
    screen.write("Username", "owner");
    screen.write("Password", "p\"ass wörd");
    screen.press("Sign in");
    assert!(screen.has("identity changed"));
    assert_eq!(screen.fake.look(|state| state.logins), 0);
    assert!(!screen.fake.look(|state| state.calls.iter().any(|(path, _)| path == "/api/login")));
    screen.picture("04-identity");
    screen.press("It is my PC, go on");
    assert!(screen.app().inside);
}

#[test]
fn turning_on_files_for_a_phone() {
    let mut screen = Screen::inside();
    screen.press("Devices");
    screen.picture("05-devices");
    assert!(screen.has("Unnamed device"));
    screen.press("My Phone");
    screen.picture("06-device");
    screen.press("Open and download files from this PC");
    screen.press("Send files to this PC");
    assert!(screen.has("Not saved yet"));
    screen.picture("07-device-changed");
    screen.press("Save");
    assert_eq!(screen.fake.look(|state| state.devices[0]["perm"].clone()), json!(0x071F_1F00));
    assert!(screen.has("Saved. It works right away."));
    assert!(!screen.has("Not saved yet"));
    screen.press("Watch only");
    screen.press("Back to Devices");
    assert!(screen.has("Throw away your changes?"));
    screen.picture("08-question");
    screen.press("Cancel");
    assert_eq!(screen.app().page, Page::Device);
    screen.press("Back to Devices");
    screen.press("Throw away");
    assert_eq!(screen.app().page, Page::Devices);
    assert_eq!(screen.fake.look(|state| state.devices[0]["perm"].clone()), json!(0x071F_1F00));
}

#[test]
fn letting_a_laptop_plug_in_usb_devices() {
    let mut screen = Screen::fresh();
    screen.fake.change(|state| {
        state.devices[1]["perm"] = json!(0x071F_1F00);
        state.usb_driver = Some("missing");
    });
    screen.write("Username", "owner");
    screen.write("Password", "p\"ass wörd");
    screen.press("Sign in");
    screen.press("Devices");
    screen.press("Laptop");
    assert!(screen.has("USB devices need the free USB driver on this PC."));
    assert!(screen.has("even a keyboard"));
    screen.press("Plug its USB devices into this PC");
    screen.picture("20-usb-no-driver");
    screen.press("Save");
    assert_eq!(screen.fake.look(|state| state.devices[1]["perm"].clone()), json!(0x073F_1F00));
    let opened = Arc::new(Mutex::new(Vec::new()));
    let seen = opened.clone();
    screen.harness.ctx.on_end_pass("opened", Arc::new(move |ui: &mut egui::Ui| {
        ui.ctx().output(|output| {
            for command in &output.commands {
                if let egui::OutputCommand::OpenUrl(open) = command {
                    seen.lock().unwrap().push(open.url.clone());
                }
            }
        });
    }));
    screen.press("Get the driver");
    assert_eq!(*opened.lock().unwrap(), [UsbDriver::PAGE]);
}

#[test]
fn a_ready_usb_driver_is_not_mentioned() {
    let mut screen = Screen::inside();
    screen.press("Devices");
    screen.press("Laptop");
    assert!(screen.has("Plug its USB devices into this PC"));
    assert!(!screen.has("USB driver"));
    assert!(!screen.has("Get the driver"));
}

#[test]
fn unpairing_and_disconnecting() {
    let mut screen = Screen::inside();
    screen.press("Disconnect");
    assert!(screen.has("Nobody is connected"));
    screen.press("Devices");
    screen.press("Laptop");
    screen.press("Unpair");
    screen.press("Cancel");
    assert_eq!(screen.fake.look(|state| state.devices.len()), 3);
    screen.press("Unpair");
    screen.press_nth("Unpair", 1);
    assert_eq!(screen.fake.look(|state| state.devices.len()), 2);
    assert_eq!(screen.app().page, Page::Devices);
}

#[test]
fn pairing_a_phone() {
    let mut screen = Screen::inside();
    screen.press("Pair");
    screen.write("PIN", "99 99");
    screen.write("Device name", "Tablet");
    screen.press("Pair");
    assert!(screen.has("That did not work."), "{}", screen.words());
    screen.write("PIN", "1234");
    screen.picture("09-pair");
    screen.press("Pair");
    assert!(screen.has("Tablet"));
    assert!(screen.has("Paired. Open the device"));
    screen.press("Pair a device");
    screen.press("With a QR code");
    screen.write("Password for this code", "hello1");
    screen.press("Make a code");
    assert!(screen.has("4821"));
    screen.picture("10-code");
}

#[test]
fn apps() {
    let mut screen = Screen::inside();
    screen.press("Apps");
    screen.picture("11-apps");
    screen.press("Steam Big Picture");
    screen.picture("12-app");
    screen.write("Name", "Steam");
    screen.press("Run as administrator");
    screen.press("Save");
    assert!(screen.has("Save this app?"));
    screen.press_nth("Save", 1);
    let saved = screen.fake.look(|state| state.apps[1].clone());
    assert_eq!(saved["name"], "Steam");
    assert_eq!(saved["elevated"], true);
    assert_eq!(saved["some-future-key"], 7);
    screen.press("Add an app");
    screen.write("Program", "notepad.exe");
    assert!(screen.has("Give the app a name."));
    screen.write("Name", "Notepad");
    screen.press("Save");
    assert_eq!(screen.fake.look(|state| state.apps.len()), 4);
    screen.press("Change order");
    screen.press_nth("Down", 0);
    screen.press("Save");
    assert_eq!(screen.fake.look(|state| state.apps[1]["uuid"].clone()), "app-1");
    screen.press("Notepad");
    screen.press("Delete");
    screen.press_nth("Delete", 1);
    assert_eq!(screen.fake.look(|state| state.apps.len()), 3);
    screen.press_nth("Start", 0);
    screen.press_nth("Start", 3);
    assert_eq!(screen.fake.look(|state| state.running.clone()), "app-2");
}

#[test]
fn settings() {
    let mut screen = Screen::inside();
    let before = screen.fake.look(|state| parse(&state.file));
    screen.press("Settings");
    screen.picture("13-settings");
    screen.press("Icon next to the clock");
    assert!(screen.has("Saved. It works right away."));
    assert_eq!(screen.stored("system_tray").as_deref(), Some("disabled"));
    screen.press("Icon next to the clock");
    assert_eq!(screen.stored("system_tray"), None);
    screen.press("Icon next to the clock");
    screen.press("Network");
    screen.picture("13-settings-network");
    assert!(!screen.has("Address type"));
    screen.press("More options");
    assert!(screen.has("Address type"));
    screen.write("Port", "80");
    assert!(screen.has("The lowest is 1029."));
    screen.picture("13-settings-problem");
    screen.press("Controls");
    screen.press("Network");
    screen.press("More options");
    assert!(screen.has("The lowest is 1029."));
    assert_eq!(screen.stored("port"), None);
    screen.write("Port", "47989");
    assert!(!screen.has("The lowest is"));
    screen.write("Search settings", "hevc");
    screen.picture("13-settings-search");
    assert!(screen.has("HEVC on older Intel graphics"));
    screen.write("Search settings", "");
    screen.press("General");
    screen.write("Commands before and after every app 1 Before", "first.exe");
    screen.settle();
    assert!(!screen.stored("global_prep_cmd").unwrap().contains("first.exe"));
    screen.picture("13-settings-commands");
    screen.press("Controls");
    assert!(screen.has("Saved. It works right away."));
    let after = screen.fake.look(|state| parse(&state.file));
    let mut expected = before;
    expected.insert("system_tray".into(), "disabled".into());
    expected.insert(
        "global_prep_cmd".into(),
        r#"[{"do":"first.exe","undo":"two.exe","elevated":true}]"#.into(),
    );
    assert_eq!(after, expected);
    assert!(!screen.has("Restart rzgs to use"));
    screen.app().toast = None;
    screen.picture("13-settings-controls");
    screen.press("Screen and sound");
    screen.picture("13-settings-screen");
    screen.press("More options");
    screen.picture("13-settings-screen-more");
    screen.press("Picture quality");
    screen.picture("13-settings-quality");
    screen.press("Expert");
    screen.picture("13-settings-expert");
}

#[test]
fn choosing_from_a_list_waits_for_the_next_stream() {
    let mut screen = Screen::inside();
    screen.press("Settings");
    screen.press_nth("Picture quality", 0);
    screen.press_nth("Picture quality", 1);
    screen.picture("15-list");
    screen.press("7, best picture");
    assert!(screen.has("Saved. Works the next time you connect."));
    assert_eq!(screen.stored("nvenc_preset").as_deref(), Some("7"));
    assert_eq!(screen.fake.look(|state| state.restarts), 0);
    assert!(!screen.has("Restart rzgs to use"));
}

#[test]
fn a_setting_that_needs_a_restart() {
    let mut screen = Screen::inside();
    screen.press("Settings");
    screen.press("Network");
    screen.press("More options");
    screen.write("Port", "50000");
    screen.harness.key_press(egui::Key::Enter);
    screen.settle();
    assert_eq!(screen.stored("port").as_deref(), Some("50000"));
    assert!(screen.has("Restart rzgs to use: Port."));
    screen.picture("20-restart-needed");
    screen.write("Port", "47989");
    screen.harness.key_press(egui::Key::Enter);
    screen.settle();
    assert!(!screen.has("Restart rzgs to use"));
    screen.press("Address type");
    screen.press("IPv4 and IPv6");
    assert!(screen.has("Restart rzgs to use: Address type."));
    screen.press("Home");
    assert!(screen.has("Restart rzgs to use: Address type."));
    screen.picture("20-restart-needed-home");
    screen.press("Restart now");
    assert!(screen.has("Restart rzgs?"));
    screen.press_nth("Restart", 1);
    assert_eq!(screen.fake.look(|state| state.restarts), 1);
    assert!(screen.has("rzgs is back."));
    assert!(!screen.has("Restart rzgs to use"));
}

#[test]
fn an_older_server_still_needs_a_restart_for_everything() {
    let mut screen = Screen::fresh();
    screen.fake.change(|state| {
        state.old = true;
        state.running.clear();
        for device in &mut state.devices {
            device["connected"] = json!(false);
        }
    });
    screen.write("Username", "owner");
    screen.write("Password", "p\"ass wörd");
    screen.press("Sign in");
    screen.press("Settings");
    screen.press("Icon next to the clock");
    assert!(screen.has("Restart rzgs to use: Icon next to the clock."));
    screen.press("Restart now");
    assert_eq!(screen.fake.look(|state| state.restarts), 1);
    assert!(!screen.has("Restart rzgs to use"));
}

#[test]
fn turning_off_the_mouse_while_someone_is_connected() {
    let mut screen = Screen::inside();
    screen.press("Settings");
    screen.press("Controls");
    screen.press("Mouse");
    assert!(screen.has("Turn off the mouse?"));
    assert_eq!(screen.stored("mouse"), None);
    screen.picture("21-mouse");
    screen.press("Cancel");
    assert!(!screen.has("Turn off the mouse?"));
    assert!(screen.app().draft.is_empty());
    screen.press("Mouse");
    screen.press("Turn off");
    assert_eq!(screen.stored("mouse").as_deref(), Some("disabled"));
    screen.press("Mouse");
    assert_eq!(screen.stored("mouse"), None);
    assert!(!screen.has("Turn off the mouse?"));
}

#[test]
fn a_change_that_could_not_be_saved() {
    let mut screen = Screen::inside();
    screen.press("Settings");
    screen.fake.change(|state| state.stubborn = true);
    screen.press("Icon next to the clock");
    assert!(screen.has("Your last change is not saved."));
    screen.picture("22-not-saved");
    let asked = |screen: &Screen| {
        screen.fake.look(|state| state.calls.iter().filter(|(path, body)| path == "/api/config" && !body.is_null()).count())
    };
    let before = asked(&screen);
    screen.harness.run_steps(40);
    screen.settle();
    assert_eq!(asked(&screen), before);
    screen.fake.change(|state| state.stubborn = false);
    screen.press("Try again");
    assert_eq!(screen.stored("system_tray").as_deref(), Some("disabled"));
    assert!(!screen.has("Your last change is not saved."));
}

#[test]
fn a_change_made_while_the_pc_is_away_is_saved_later() {
    let mut screen = Screen::inside();
    screen.press("Settings");
    screen.fake.change(|state| state.silent = true);
    screen.press("Icon next to the clock");
    assert!(screen.has("rzgs is not answering."));
    screen.fake.change(|state| state.silent = false);
    screen.app().ask(rzgs::worker::Task::Watch);
    screen.settle();
    assert!(!screen.has("rzgs is not answering."));
    assert_eq!(screen.stored("system_tray").as_deref(), Some("disabled"));
}

#[test]
fn closing_the_window_saves_what_was_typed() {
    let mut screen = Screen::inside();
    screen.press("Settings");
    screen.write("PC name", "Living room");
    screen.settle();
    assert_eq!(screen.stored("sunshine_name").as_deref(), Some("Test PC"));
    let window = |screen: &mut Screen, close: bool| {
        let info = screen
            .harness
            .input_mut()
            .viewports
            .entry(egui::ViewportId::ROOT)
            .or_default();
        info.events.clear();
        if close {
            info.events.push(egui::ViewportEvent::Close);
        }
        screen.harness.step();
        screen.harness.output().viewport_output[&egui::ViewportId::ROOT]
            .commands
            .clone()
    };
    let end = Instant::now() + Duration::from_secs(10);
    assert!(window(&mut screen, true).contains(&egui::ViewportCommand::CancelClose));
    while !window(&mut screen, false).contains(&egui::ViewportCommand::Close) {
        assert!(Instant::now() < end);
        std::thread::sleep(Duration::from_millis(8));
    }
    assert_eq!(screen.stored("sunshine_name").as_deref(), Some("Living room"));
    assert!(!window(&mut screen, true).contains(&egui::ViewportCommand::CancelClose));
}

#[test]
fn the_log() {
    let mut screen = Screen::inside();
    screen.press("Log");
    screen.picture("16-log");
    assert!(screen.has("CLIENT CONNECTED"));
    screen.press("Only problems");
    assert!(!screen.has("CLIENT CONNECTED"));
    assert!(screen.has("Timed out waiting"));
    screen.write("Find in the log", "zzz");
    assert!(screen.has("Nothing matches."));
}

#[test]
fn problems_show_on_the_first_page() {
    let mut screen = Screen::fresh();
    screen.fake.change(|state| {
        state.log.push_str("[2026-12-30 20:45:00.000]: Fatal: Unable to find display or encoder during startup.\n");
        state.running.clear();
        for device in &mut state.devices {
            device["connected"] = json!(false);
        }
    });
    screen.write("Username", "owner");
    screen.write("Password", "p\"ass wörd");
    screen.press("Sign in");
    assert!(screen.has("Unable to find display"));
    screen.picture("17-problems");
}

#[test]
fn apollo_goes_away() {
    let mut screen = Screen::inside();
    screen.fake.change(|state| state.silent = true);
    screen.app().ask(rzgs::worker::Task::Watch);
    screen.settle();
    assert!(screen.has("rzgs is not answering."));
    screen.picture("18-offline");
    screen.fake.change(|state| {
        state.silent = false;
        state.cookie = Some("web page".into());
    });
    screen.app().ask(rzgs::worker::Task::Watch);
    screen.settle();
    assert!(screen.has("so this app is waiting"));
    screen.press("Resume");
    assert!(!screen.has("so this app is waiting"));
}

#[test]
fn a_small_window_and_long_names() {
    let mut screen = Screen::fresh();
    screen.fake.change(|state| {
        let long = "A very long device name that keeps going and going until it cannot fit anywhere at all";
        state.devices[0]["name"] = json!(long);
        state.apps[0]["name"] = json!(long);
        state.apps[1]["cmd"] = json!("\"C:\\Program Files\\".to_owned() + &"deep\\".repeat(30) + "x.exe\"");
    });
    screen.write("Username", "owner");
    screen.write("Password", "p\"ass wörd");
    screen.press("Sign in");
    screen.harness.set_size(egui::vec2(760.0, 520.0));
    screen.picture("19-small-home");
    screen.press("Apps");
    screen.picture("19-small-apps");
    screen.press("Settings");
    screen.picture("19-small-settings");
    screen.press("Devices");
    screen.picture("19-small-devices");
}

#[test]
fn asked_to_pair_from_outside() {
    let mut screen = Screen::fresh();
    let (send, calls) = std::sync::mpsc::channel();
    screen.app().hear(calls);
    send.send(true).unwrap();
    screen.settle();
    assert!(!screen.app().inside);
    screen.write("Username", "owner");
    screen.write("Password", "p\"ass wörd");
    screen.press("Sign in");
    assert_eq!(screen.app().page, Page::Pair);
    screen.press("Devices");
    screen.press("My Phone");
    screen.press("Send files to this PC");
    send.send(true).unwrap();
    screen.settle();
    assert!(screen.has("Throw away your changes?"));
    screen.press("Throw away");
    assert_eq!(screen.app().page, Page::Pair);
    send.send(false).unwrap();
    screen.settle();
    assert_eq!(screen.app().page, Page::Pair);
}
