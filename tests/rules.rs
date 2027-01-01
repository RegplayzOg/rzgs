mod support;

use rzgs::api::{Host, Problem};
use rzgs::catalog::{self, Kind};
use rzgs::config::{self, Step, line, read_steps, write_steps};
use rzgs::covers;
use rzgs::device::{ALL, Device, FILES, USB, UsbDriver};
use rzgs::http::{Address, Fault, read_reply};
use rzgs::program::Program;
use rzgs::worker::{News, Task, Worker};
use serde_json::{Value, json};
use std::collections::BTreeMap;
use std::time::{Duration, Instant};
use support::{Fake, parse};

fn signed(fake: &Fake) -> Host {
    let address = Address {
        host: "localhost".into(),
        port: fake.port,
    };
    let found = Host::new(address.clone(), None).identity().unwrap();
    let mut host = Host::new(address, Some(found));
    host.sign_in("owner", "p\"ass wörd").unwrap();
    host
}

fn changes(all: &[(&str, &str)]) -> BTreeMap<String, String> {
    all.iter()
        .map(|(key, value)| ((*key).to_owned(), (*value).to_owned()))
        .collect()
}

#[test]
fn every_setting_is_described_properly() {
    let mut keys = Vec::new();
    for platform in ["windows", "linux", "macos"] {
        for section in catalog::sections(platform) {
            for item in catalog::items(section, platform) {
                assert!(!item.label.is_empty() && !item.label.contains("{{"), "{}", item.key);
                assert!(!item.desc.contains("{{"), "{}", item.key);
                assert_eq!(item.problem(&item.default), None, "{}", item.key);
                match item.kind {
                    Kind::Choice => assert!(
                        item.choices(platform).any(|choice| choice.value == item.default),
                        "{}",
                        item.key
                    ),
                    Kind::Toggle => {
                        assert!(["enabled", "disabled"].contains(&item.default.as_str()))
                    }
                    _ => {}
                }
                for (key, _) in &item.when {
                    assert!(catalog::find(key).is_some());
                }
                if platform == "windows" {
                    assert!(!keys.contains(&item.key), "twice: {}", item.key);
                    keys.push(item.key.clone());
                }
            }
        }
    }
    assert!(keys.len() > 80, "{}", keys.len());
}

#[test]
fn saving_one_setting_keeps_every_other_one() {
    let fake = Fake::start();
    let mut host = signed(&fake);
    let before = fake.look(|state| parse(&state.file));
    host.save_config(&changes(&[("nvenc_preset", "5")])).unwrap();
    let mut expected = before.clone();
    expected.insert("nvenc_preset".into(), "5".into());
    assert_eq!(fake.look(|state| parse(&state.file)), expected);
    assert_eq!(expected["some_future_key"], "keep me");
    assert_eq!(expected["upnp"], "on");
    host.save_config(&changes(&[("nvenc_preset", "1"), ("sunshine_name", "  ")]))
        .unwrap();
    expected.remove("nvenc_preset");
    expected.remove("sunshine_name");
    assert_eq!(fake.look(|state| parse(&state.file)), expected);
}

#[test]
fn what_needs_a_restart_is_reported_and_never_saved() {
    let fake = Fake::start();
    let mut host = signed(&fake);
    assert_eq!(host.config().unwrap().restart_needed, Some(vec![]));
    let (saved, applied) = host
        .save_config(&changes(&[("address_family", "both"), ("controller", "disabled")]))
        .unwrap();
    let applied = applied.unwrap();
    assert_eq!(applied.live, ["controller"]);
    assert_eq!(applied.restart, ["address_family"]);
    assert_eq!(saved.restart_needed, Some(vec!["address_family".into()]));
    assert_eq!(saved.stored("restart_needed"), None);
    let (saved, applied) = host.save_config(&changes(&[("address_family", "ipv4")])).unwrap();
    assert!(applied.unwrap().restart.is_empty());
    assert_eq!(saved.restart_needed, Some(vec![]));
    fake.change(|state| state.old = true);
    let (saved, applied) = host.save_config(&changes(&[("controller", "enabled")])).unwrap();
    assert_eq!((saved.restart_needed, applied), (None, None));
    assert!(!fake.look(|state| state.file.contains("restart_needed")));
}

#[test]
fn a_setting_changed_elsewhere_is_not_overwritten() {
    let fake = Fake::start();
    let mut host = signed(&fake);
    host.config().unwrap();
    fake.change(|state| state.file.push_str("max_bitrate = 9000\n"));
    host.save_config(&changes(&[("controller", "disabled")])).unwrap();
    let now = fake.look(|state| parse(&state.file));
    assert_eq!(now["max_bitrate"], "9000");
    assert_eq!(now["controller"], "disabled");
}

#[test]
fn commands_with_odd_signs_survive() {
    let fake = Fake::start();
    let mut host = signed(&fake);
    let steps = vec![
        Step {
            first: r#""C:\My Games\a.exe" --tag #1 [x"#.into(),
            second: r"C:\end]\".into(),
            elevated: true,
        },
        Step {
            first: "écho ünï 日本".into(),
            second: String::new(),
            elevated: false,
        },
    ];
    let text = line(&write_steps(&steps, "do", "undo", false));
    let (saved, _) = host
        .save_config(&changes(&[("global_prep_cmd", &text)]))
        .unwrap();
    let back: Value = serde_json::from_str(saved.stored("global_prep_cmd").unwrap()).unwrap();
    assert_eq!(read_steps(Some(&back), "do", "undo"), steps);
    assert_eq!(saved.stored("some_future_key"), Some("keep me"));
    assert_eq!(saved.stored("gamepad"), Some("x360"));
}

#[test]
fn old_ways_of_writing_yes_and_no_are_understood() {
    let fake = Fake::start();
    let mut host = signed(&fake);
    let now = host.config().unwrap();
    let upnp = catalog::find("upnp").unwrap();
    assert_eq!(now.value(upnp), "enabled");
    let list: Value = serde_json::from_str(&now.value(catalog::find("global_prep_cmd").unwrap())).unwrap();
    assert_eq!(
        read_steps(Some(&list), "do", "undo"),
        [Step {
            first: "one.exe".into(),
            second: "two.exe".into(),
            elevated: true
        }]
    );
}

#[test]
fn bad_values_are_caught_before_saving() {
    let check = |key: &str, value: &str| catalog::find(key).unwrap().problem(value).is_some();
    assert!(check("port", "80"));
    assert!(check("port", "70000"));
    assert!(check("port", "abc"));
    assert!(!check("port", "47989"));
    assert!(check("fallback_mode", "1920x1080"));
    assert!(!check("fallback_mode", "1920x1080x59.94"));
    assert!(check("dd_manual_resolution", "2560x"));
    assert!(!check("dd_manual_resolution", "2560x1440"));
    assert!(check("sunshine_name", "PC #1"));
    assert!(check("sunshine_name", "a\nport = 1"));
    assert!(check("key_repeat_frequency", "NaN"));
    assert!(!check("back_button_timeout", "-1"));
}

#[test]
fn signing_in() {
    let fake = Fake::start();
    let address = Address {
        host: "127.0.0.1".into(),
        port: fake.port,
    };
    let found = Host::new(address.clone(), None).identity().unwrap();
    let mut host = Host::new(address.clone(), Some(found));
    assert_eq!(host.sign_in("owner", "nope"), Err(Problem::WrongLogin));
    assert_eq!(host.devices().unwrap_err(), Problem::SignedOut);
    host.sign_in("OWNER", "p\"ass wörd").unwrap();
    assert_eq!(host.devices().unwrap().len(), 3);
    let mut other = found;
    other[0] ^= 1;
    let mut stranger = Host::new(address.clone(), Some(other));
    assert_eq!(
        stranger.sign_in("owner", "p\"ass wörd"),
        Err(Problem::IdentityChanged(found))
    );
    assert_eq!(fake.look(|state| state.logins), 1);
    assert!(matches!(
        Host::new(address.clone(), None).sign_in("owner", "x"),
        Err(Problem::Odd(_))
    ));
    fake.change(|state| state.forbidden = true);
    assert_eq!(
        Host::new(address, Some(found)).sign_in("owner", "x"),
        Err(Problem::NotAllowed)
    );
    let nobody = Address {
        host: "127.0.0.1".into(),
        port: 1,
    };
    assert_eq!(
        Host::new(nobody, None).identity(),
        Err(Problem::Unreachable)
    );
}

#[test]
fn a_new_apollo_gets_its_first_login() {
    let fake = Fake::start();
    fake.change(|state| {
        state.user.clear();
        state.password.clear();
    });
    let address = Address {
        host: "localhost".into(),
        port: fake.port,
    };
    let found = Host::new(address.clone(), None).identity().unwrap();
    let mut host = Host::new(address, Some(found));
    assert!(host.needs_login().unwrap());
    assert_eq!(host.sign_in("me", "secret"), Err(Problem::NeedsLogin));
    host.create_login("me", "secret").unwrap();
    assert_eq!(fake.look(|state| state.user.clone()), "me");
    assert_eq!(host.devices().unwrap().len(), 3);
}

#[test]
fn a_lost_session_comes_back_by_itself_but_not_while_watching() {
    let fake = Fake::start();
    let mut host = signed(&fake);
    fake.change(|state| state.cookie = Some("someone else".into()));
    assert_eq!(host.watch().unwrap_err(), Problem::SignedOut);
    assert_eq!(fake.look(|state| state.logins), 1);
    assert_eq!(host.devices().unwrap().len(), 3);
    assert_eq!(fake.look(|state| state.logins), 2);
    assert!(host.watch().is_ok());
    fake.change(|state| {
        state.cookie = None;
        state.password = "changed".into();
    });
    assert_eq!(host.devices().unwrap_err(), Problem::SignedOut);
}

#[test]
fn changing_the_login() {
    let fake = Fake::start();
    let mut host = signed(&fake);
    assert!(matches!(
        host.change_login("owner", "wrong", "", "new"),
        Err(Problem::Refused(why)) if why.contains("current")
    ));
    host.change_login("owner", "p\"ass wörd", "", "new").unwrap();
    host.sign_in("owner", "new").unwrap();
    assert!(host.library().is_ok());
}

#[test]
fn saving_a_device_changes_only_what_was_touched() {
    let fake = Fake::start();
    fake.change(|state| {
        state.devices[0]["do"] = json!([{"cmd": "hello.exe", "elevated": true}]);
        state.devices[0]["display_mode"] = json!("1920x1080x59.94");
        state.devices[0]["always_use_virtual_display"] = json!(true);
        state.devices[0]["allow_client_commands"] = json!(false);
    });
    let mut host = signed(&fake);
    let before = fake.look(|state| state.devices.clone());
    let mut device = host.devices().unwrap().remove(0);
    assert_eq!(device.perm & FILES, 0);
    device.perm |= FILES;
    host.save_device(&device).unwrap();
    let after = fake.look(|state| state.devices.clone());
    let mut expected = before;
    expected[0]["perm"] = json!(0x071F_1F00);
    assert_eq!(after, expected);
    assert_eq!(device.perm, ALL ^ USB);
    device.uuid = "gone".into();
    assert!(matches!(host.save_device(&device), Err(Problem::Refused(_))));
}

#[test]
fn rights_cover_everything_apollo_knows() {
    let mut all = 0;
    for group in &rzgs::device::GROUPS {
        for right in group.rights {
            assert_eq!(all & right.bit, 0);
            all |= right.bit;
        }
    }
    assert_eq!(all, ALL);
    assert_eq!(ALL, 0x073F_1F00);
}

#[test]
fn plugging_in_usb_devices_is_its_own_right() {
    let fake = Fake::start();
    let mut host = signed(&fake);
    let mut phone = host.devices().unwrap().remove(0);
    assert_eq!(phone.perm & USB, 0);
    phone.perm |= FILES;
    assert_eq!(phone.summary(), "Can control and open files");
    phone.perm |= USB;
    assert_eq!(phone.summary(), "Can do everything");
    host.save_device(&phone).unwrap();
    assert_eq!(host.devices().unwrap()[0].perm, 0x073F_1F00);
}

#[test]
fn the_usb_driver_state_comes_with_the_devices() {
    let fake = Fake::start();
    let mut host = signed(&fake);
    for (sent, wanted, shown) in [
        (Some("ready"), UsbDriver::Ready, false),
        (Some("missing"), UsbDriver::Missing, true),
        (Some("broken"), UsbDriver::Broken, true),
        (Some("something new"), UsbDriver::Unknown, false),
        (None, UsbDriver::Unknown, false),
    ] {
        fake.change(|state| state.usb_driver = sent);
        host.devices().unwrap();
        assert_eq!(host.usb_driver, wanted);
        assert_eq!(wanted.problem().is_some(), shown);
    }
}

#[test]
fn saving_an_app_keeps_what_this_program_does_not_know() {
    let fake = Fake::start();
    let mut host = signed(&fake);
    let mut steam = host.library().unwrap().programs.remove(1);
    assert!(!steam.elevated);
    steam.name = "Steam".into();
    host.save_program(&steam).unwrap();
    let saved = fake.look(|state| state.apps[1].clone());
    assert_eq!(saved["some-future-key"], 7);
    assert_eq!(saved["uuid"], "app-2");
    assert_eq!(saved["name"], "Steam");
    assert_eq!(saved["cmd"], "steam://open/bigpicture");
    assert_eq!(saved["prep-cmd"][0]["undo"], "steam://close/bigpicture");
    assert_eq!(saved["exit-timeout"], 5);
    assert_eq!(saved["elevated"], false);
    let again = host.library().unwrap().programs.remove(1);
    assert_eq!(again.name, "Steam");

    let mut fresh = Program::new();
    assert!(fresh.problem().is_some());
    fresh.name = " New ".into();
    fresh.image = "\"C:\\a.png\"".into();
    fresh.background = vec!["".into(), "helper.exe".into()];
    host.save_program(&fresh).unwrap();
    let made = fake.look(|state| state.apps.last().unwrap().clone());
    assert_eq!(made["name"], "New");
    assert_eq!(made["image-path"], "C:\\a.png");
    assert_eq!(made["detached"], json!(["helper.exe"]));
    let uuid = made["uuid"].as_str().unwrap().to_owned();
    host.reorder(&[uuid.clone(), "app-3".into()]).unwrap();
    let order: Vec<String> = host
        .library()
        .unwrap()
        .programs
        .iter()
        .map(|program| program.uuid().to_owned())
        .collect();
    assert_eq!(order, [uuid.as_str(), "app-3", "app-1", "app-2"]);
    host.delete_program(&uuid).unwrap();
    assert_eq!(host.library().unwrap().programs.len(), 3);
    assert!(matches!(host.launch("nope"), Err(Problem::Refused(_))));
}

#[test]
fn pairing() {
    let fake = Fake::start();
    let mut host = signed(&fake);
    assert!(matches!(host.pair("0000", "x"), Err(Problem::Refused(_))));
    host.pair(" 1234 ", "Tablet").unwrap();
    assert_eq!(host.devices().unwrap()[3].name, "Tablet");
    let code = host.one_time_code("pass word&1", "Tablet").unwrap();
    assert_eq!(
        code.link(),
        format!(
            "art://192.168.1.20:{}?pin=4821&passphrase=pass%20word%261&name=Test%20PC",
            fake.port - 1
        )
    );
}

fn wait(worker: &mut Worker) -> Vec<News> {
    let end = Instant::now() + Duration::from_secs(20);
    let mut all = Vec::new();
    while worker.waiting > 0 {
        assert!(Instant::now() < end, "too slow: {all:?}");
        match worker.hear() {
            Some(news) => all.push(news),
            None => std::thread::sleep(Duration::from_millis(5)),
        }
    }
    all
}

fn worker(fake: &Fake) -> Worker {
    let address = Address {
        host: "localhost".into(),
        port: fake.port,
    };
    let mut worker = Worker::start(|| {});
    worker.ask(Task::Meet(address.clone(), None));
    let News::Met { found, .. } = wait(&mut worker).remove(0) else {
        panic!()
    };
    worker.ask(Task::SignIn {
        address,
        trusted: found,
        user: "owner".into(),
        password: "p\"ass wörd".into(),
        first: false,
    });
    assert!(matches!(wait(&mut worker).last(), Some(News::Done(_))));
    worker
}

#[test]
fn restarting_waits_until_apollo_is_back() {
    let fake = Fake::start();
    let mut worker = worker(&fake);
    worker.ask(Task::SaveConfig(changes(&[("qp", "30")])));
    let news = wait(&mut worker);
    assert!(news.iter().any(|one| matches!(
        one,
        News::Applied(Some(applied)) if applied.next == ["qp"] && applied.live.is_empty() && applied.restart.is_empty()
    )));
    worker.ask(Task::Restart(None));
    let news = wait(&mut worker);
    assert!(news.iter().any(|one| matches!(one, News::Restarting)));
    assert!(news.iter().any(|one| matches!(one, News::Back)));
    assert!(matches!(news.last(), Some(News::Done(_))));
    assert_eq!(fake.look(|state| state.restarts), 1);
    assert_eq!(fake.look(|state| parse(&state.file)["qp"].clone()), "30");
}

#[test]
fn a_new_port_is_followed_after_a_restart() {
    let fake = Fake::start();
    let mut worker = worker(&fake);
    let other = Fake::start();
    worker.ask(Task::SaveConfig(changes(&[(
        "port",
        &(other.port - 1).to_string(),
    )])));
    let news = wait(&mut worker);
    assert!(news.iter().any(|one| matches!(
        one,
        News::Applied(Some(applied)) if applied.restart == ["port"]
    )));
    worker.ask(Task::Restart(Some(other.port)));
    let news = wait(&mut worker);
    let moved = news.iter().find_map(|one| match one {
        News::Moved(address) => Some(address.port),
        _ => None,
    });
    assert_eq!(moved, Some(other.port));
}

#[test]
fn closing_apollo() {
    let fake = Fake::start();
    let mut worker = worker(&fake);
    worker.ask(Task::Quit);
    let news = wait(&mut worker);
    assert!(news.iter().any(|one| matches!(one, News::Stopped)));
    assert_eq!(fake.look(|state| state.quits), 1);
    worker.ask(Task::Watch);
    assert!(matches!(
        wait(&mut worker).last(),
        Some(News::Failed(_, Problem::Silent | Problem::Unreachable))
    ));
}

#[test]
fn addresses() {
    let read = |text: &str| Address::parse(text).map(|one| (one.host, one.port));
    assert_eq!(read("localhost"), Some(("localhost".into(), 47990)));
    assert_eq!(read(" https://pc.lan:1234/apps "), Some(("pc.lan".into(), 1234)));
    assert_eq!(read("[::1]:5"), Some(("::1".into(), 5)));
    assert_eq!(read("fe80::1"), Some(("fe80::1".into(), 47990)));
    for bad in ["", "   ", "a b", ":5", "pc:port", "pc:99999", "u@pc", "[::1", "[::1]x"] {
        assert_eq!(read(bad), None, "{bad}");
    }
    assert_eq!(
        Address::parse("[::1]:5").unwrap().url(),
        "https://[::1]:5"
    );
}

#[test]
fn replies() {
    let read = |text: &[u8]| read_reply(&mut std::io::Cursor::new(text.to_vec()));
    let ok = read(b"HTTP/1.1 200 OK\r\nContent-Length: 3\r\n\r\nabcdef").unwrap();
    assert_eq!((ok.status, ok.body), (200, b"abc".to_vec()));
    let parts =
        read(b"HTTP/1.1 200 OK\r\ntransfer-encoding: Chunked\r\n\r\n3\r\nabc\r\nA;x=1\r\n0123456789\r\n0\r\n\r\n")
            .unwrap();
    assert_eq!(parts.body, b"abc0123456789");
    assert_eq!(read(b"HTTP/1.1 204 X\r\n\r\n").unwrap().body, b"");
    assert_eq!(read(b"HTTP/1.1 200 OK\r\nContent-Length: 9\r\n\r\nabc").unwrap_err(), Fault::Silent);
    assert_eq!(read(b"").unwrap_err(), Fault::Silent);
    assert!(read(b"SSH-2.0-x\r\n\r\n").is_err());
    assert!(read(b"HTTP/1.1 200 OK\r\nContent-Length: 99999999999\r\n\r\n").is_err());
    assert!(read(b"HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\nffffffffffffffff\r\n").is_err());
    assert!(read(b"HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\nzz\r\n").is_err());
    let mut seed = 7u64;
    for _ in 0..200_000 {
        let mut data = b"HTTP/1.1 200 OK\r\n".to_vec();
        for _ in 0..40 {
            seed ^= seed << 13;
            seed ^= seed >> 7;
            seed ^= seed << 17;
            let words: [&[u8]; 8] = [
                b"\r\n",
                b"Content-Length: 5",
                b"Transfer-Encoding: chunked",
                b"\r\n\r\n",
                b"5",
                b"0",
                b";",
                &[(seed >> 40) as u8],
            ];
            data.extend_from_slice(words[(seed % 8) as usize]);
        }
        let _ = read(&data);
    }
}

#[test]
fn covers_are_read_safely() {
    assert_eq!(covers::bucket("Halo"), "ha");
    assert_eq!(covers::bucket("é!"), "@");
    let list = json!({
        "12": {"name": "Halo"}, "9": {"name": "Halo Infinite"}, "../x": {"name": "Halo 3"},
        "4": {"name": "Other"}, "5": {}
    });
    assert_eq!(covers::pick(&list, "halo"), ["12", "9"]);
    let game = json!({"id": 12, "name": "Halo", "cover": {"url": "//images.igdb.com/a/co1abc.jpg"}});
    assert_eq!(
        covers::read(&game),
        Some(("Halo".into(), "igdb_12".into(), "co1abc".into()))
    );
    let sly = json!({"id": 1, "name": "x", "cover": {"url": "//x/a b?.jpg"}});
    assert_eq!(covers::read(&sly), None);
}

#[test]
fn odd_answers_do_not_break_reading() {
    for value in [
        json!(null),
        json!([]),
        json!({}),
        json!({"uuid": 5, "perm": "x"}),
        json!({"uuid": "a", "perm": -1}),
        json!({"uuid": "a", "perm": 1e30}),
        json!({"uuid": "a", "perm": 5_000_000_000u64}),
    ] {
        assert_eq!(Device::read(&value), None);
        let _ = Program::read(&value);
        let _ = config::Config::read(&value);
    }
    let odd = Program::read(&json!({
        "uuid": "a", "name": 5, "prep-cmd": "x", "detached": [1, "b"], "scale-factor": "9999",
        "exit-timeout": "soon", "elevated": "yes"
    }))
    .unwrap();
    assert_eq!((odd.scale, odd.exit_timeout.as_str()), (200, "5"));
    assert!(odd.elevated);
    assert_eq!(odd.background, ["b"]);
}

#[test]
fn screen_swaps() {
    let entry = ["1920x1080", "60", "2560x1440", "120"].map(str::to_owned);
    let text = config::write_remaps("", "resolution_only", std::slice::from_ref(&entry));
    let value: Value = serde_json::from_str(&text).unwrap();
    assert_eq!(
        value["resolution_only"],
        json!([{"requested_resolution": "1920x1080", "final_resolution": "2560x1440"}])
    );
    let both = config::write_remaps(&text, "mixed", &[entry]);
    assert_eq!(config::read_remaps(&both, "mixed").len(), 1);
    assert_eq!(config::read_remaps(&both, "resolution_only").len(), 1);
    let less = config::write_remaps(&both, "mixed", &[]);
    assert_eq!(config::write_remaps(&less, "resolution_only", &[]), "");
}

#[test]
fn a_second_window_hands_over_to_the_first() {
    use rzgs::single::{Place, claim};
    let folder = std::env::temp_dir().join(format!("rzgs-window-{}", std::process::id()));
    let Place::First(seat) = claim(&folder, "show") else {
        panic!("the first one must get the window");
    };
    let (send, calls) = std::sync::mpsc::channel();
    seat.listen(send, || {});
    assert!(matches!(claim(&folder, "pair"), Place::Handed));
    assert!(calls.recv_timeout(std::time::Duration::from_secs(5)).unwrap());
    assert!(matches!(claim(&folder, "show"), Place::Handed));
    assert!(!calls.recv_timeout(std::time::Duration::from_secs(5)).unwrap());
    let _ = std::fs::remove_dir_all(&folder);
}
