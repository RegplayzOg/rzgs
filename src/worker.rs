use crate::api::{Code, Host, Library, Problem};
use crate::config::{Applied, Config};
use crate::covers::{self, Cover};
use crate::device::{Device, UsbDriver};
use crate::http::{Address, Fingerprint};
use crate::program::Program;
use std::collections::BTreeMap;
use std::sync::mpsc::{Receiver, Sender, channel};
use std::time::{Duration, Instant};

#[derive(Clone, Debug, PartialEq)]
pub enum Task {
    Meet(Address, Option<Fingerprint>),
    SignIn {
        address: Address,
        trusted: Fingerprint,
        user: String,
        password: String,
        first: bool,
    },
    SignOut,
    Refresh,
    Watch,
    SaveConfig(BTreeMap<String, String>),
    SaveDevice(Device),
    Disconnect(String),
    Unpair(String),
    UnpairAll,
    Pair {
        pin: String,
        name: String,
    },
    OneTimeCode {
        passphrase: String,
        name: String,
    },
    SaveProgram(Program),
    DeleteProgram(String),
    Reorder(Vec<String>),
    Launch(String),
    CloseApp,
    ReadLog,
    ResetScreens,
    ChangeLogin {
        old_user: String,
        old_password: String,
        user: String,
        password: String,
    },
    FindCovers(String),
    UseCover {
        key: String,
        url: String,
    },
    Restart(Option<u16>),
    Quit,
}

#[derive(Debug)]
pub enum News {
    Met {
        address: Address,
        found: Fingerprint,
        first_login: bool,
    },
    SignedIn,
    Config(Config),
    Applied(Option<Applied>),
    Devices(Vec<Device>),
    UsbDriver(UsbDriver),
    Library(Library),
    Log(String),
    Code(Code),
    Covers(Vec<Cover>),
    CoverSaved(String),
    Moved(Address),
    Restarting,
    Back,
    Stopped,
    Done(Task),
    Failed(Task, Problem),
}

pub struct Worker {
    tasks: Sender<Task>,
    news: Receiver<News>,
    pub waiting: usize,
}

impl Worker {
    pub fn start(wake: impl Fn() + Send + Clone + 'static) -> Self {
        let (tasks, inbox) = channel::<Task>();
        let (outbox, news) = channel();
        std::thread::spawn(move || {
            let mut host = None;
            while let Ok(task) = inbox.recv() {
                let say = |one: News| {
                    let _ = outbox.send(one);
                    wake();
                };
                if let Task::FindCovers(name) = &task {
                    let (outbox, wake, task, name) =
                        (outbox.clone(), wake.clone(), task.clone(), name.clone());
                    std::thread::spawn(move || {
                        let _ = match covers::search(&name) {
                            Ok(found) => {
                                let _ = outbox.send(News::Covers(found));
                                outbox.send(News::Done(task))
                            }
                            Err(_) => outbox.send(News::Failed(
                                task,
                                Problem::Refused("Covers could not be loaded.".into()),
                            )),
                        };
                        wake();
                    });
                    continue;
                }
                match run(&mut host, &task, &say) {
                    Ok(()) => say(News::Done(task)),
                    Err(problem) => say(News::Failed(task, problem)),
                }
            }
        });
        Self {
            tasks,
            news,
            waiting: 0,
        }
    }

    pub fn ask(&mut self, task: Task) {
        if self.tasks.send(task).is_ok() {
            self.waiting += 1;
        }
    }

    pub fn hear(&mut self) -> Option<News> {
        let news = self.news.try_recv().ok()?;
        if matches!(news, News::Done(_) | News::Failed(..)) {
            self.waiting = self.waiting.saturating_sub(1);
        }
        Some(news)
    }
}

fn run(slot: &mut Option<Host>, task: &Task, say: &dyn Fn(News)) -> Result<(), Problem> {
    match task {
        Task::Meet(address, trusted) => {
            let host = Host::new(address.clone(), *trusted);
            let found = host.identity()?;
            let first_login = Host::new(address.clone(), Some(found)).needs_login()?;
            say(News::Met {
                address: address.clone(),
                found,
                first_login,
            });
            return Ok(());
        }
        Task::SignIn {
            address,
            trusted,
            user,
            password,
            first,
        } => {
            let mut host = Host::new(address.clone(), Some(*trusted));
            if *first {
                host.create_login(user, password)?;
            } else {
                host.sign_in(user, password)?;
            }
            say(News::SignedIn);
            let host = slot.insert(host);
            return everything(host, say);
        }
        Task::SignOut => {
            *slot = None;
            return Ok(());
        }
        _ => {}
    }
    let host = slot.as_mut().ok_or(Problem::SignedOut)?;
    match task {
        Task::Refresh => everything(host, say)?,
        Task::Watch => {
            let (devices, library) = host.watch()?;
            say(News::Devices(devices));
            say(News::UsbDriver(host.usb_driver));
            say(News::Library(library));
        }
        Task::SaveConfig(changes) => {
            let (saved, applied) = host.save_config(changes)?;
            say(News::Config(saved));
            say(News::Applied(applied));
        }
        Task::SaveDevice(device) => {
            host.save_device(device)?;
            say(News::Devices(host.devices()?));
        }
        Task::Disconnect(uuid) => {
            host.disconnect(uuid)?;
            say(News::Devices(host.devices()?));
        }
        Task::Unpair(uuid) => {
            host.unpair(uuid)?;
            say(News::Devices(host.devices()?));
        }
        Task::UnpairAll => {
            host.unpair_all()?;
            say(News::Devices(host.devices()?));
        }
        Task::Pair { pin, name } => {
            let before = host.devices()?.len();
            host.pair(pin, name)?;
            let end = Instant::now() + Duration::from_secs(5);
            loop {
                let devices = host.devices()?;
                let done = devices.len() > before || Instant::now() > end;
                if done {
                    say(News::Devices(devices));
                    break;
                }
                std::thread::sleep(Duration::from_millis(500));
            }
        }
        Task::OneTimeCode { passphrase, name } => {
            say(News::Code(host.one_time_code(passphrase, name)?));
        }
        Task::SaveProgram(program) => {
            host.save_program(program)?;
            say(News::Library(host.library()?));
        }
        Task::DeleteProgram(uuid) => {
            host.delete_program(uuid)?;
            say(News::Library(host.library()?));
        }
        Task::Reorder(order) => {
            host.reorder(order)?;
            say(News::Library(host.library()?));
        }
        Task::Launch(uuid) => {
            host.launch(uuid)?;
            say(News::Library(host.library()?));
        }
        Task::CloseApp => {
            host.close_app()?;
            say(News::Library(host.library()?));
            say(News::Devices(host.devices()?));
        }
        Task::ReadLog => say(News::Log(host.log()?)),
        Task::ResetScreens => host.reset_screens()?,
        Task::ChangeLogin {
            old_user,
            old_password,
            user,
            password,
        } => {
            host.change_login(old_user, old_password, user, password)?;
            let name = if user.is_empty() { old_user } else { user };
            host.sign_in(name, password)?;
        }
        Task::UseCover { key, url } => say(News::CoverSaved(host.save_cover(key, url)?)),
        Task::Restart(port) => come_back(host, *port, say)?,
        Task::Quit => {
            host.quit()?;
            say(News::Stopped);
        }
        Task::Meet(..) | Task::SignIn { .. } | Task::SignOut | Task::FindCovers(_) => {}
    }
    Ok(())
}

fn everything(host: &mut Host, say: &dyn Fn(News)) -> Result<(), Problem> {
    say(News::Config(host.config()?));
    say(News::Devices(host.devices()?));
    say(News::UsbDriver(host.usb_driver));
    say(News::Library(host.library()?));
    say(News::Log(host.log()?));
    Ok(())
}

fn come_back(host: &mut Host, port: Option<u16>, say: &dyn Fn(News)) -> Result<(), Problem> {
    say(News::Restarting);
    host.restart()?;
    if let Some(port) = port.filter(|port| *port != host.address.port) {
        host.address.port = port;
        say(News::Moved(host.address.clone()));
    }
    let end = Instant::now() + Duration::from_secs(40);
    std::thread::sleep(Duration::from_millis(1500));
    loop {
        match host.config() {
            Ok(_) => break,
            Err(Problem::Unreachable | Problem::Silent) if Instant::now() < end => {
                std::thread::sleep(Duration::from_millis(700));
            }
            Err(Problem::Unreachable | Problem::Silent) => {
                return Err(Problem::Refused(
                    "rzgs did not come back after restarting. Start it again on the PC.".into(),
                ));
            }
            Err(other) => return Err(other),
        }
    }
    say(News::Back);
    everything(host, say)
}
