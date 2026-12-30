use std::fs::{File, OpenOptions, TryLockError};
use std::io::{Read, Write};
use std::net::{Ipv4Addr, SocketAddr, TcpListener, TcpStream};
use std::path::Path;
use std::sync::mpsc::Sender;
use std::time::Duration;

const PATIENCE: Duration = Duration::from_millis(800);
const LONGEST: u64 = 16;

pub struct Seat {
    _lock: File,
    door: TcpListener,
}

pub enum Place {
    First(Seat),
    Handed,
    Alone,
}

pub fn claim(folder: &Path, word: &str) -> Place {
    match take(folder) {
        Ok(Some(seat)) => Place::First(seat),
        Ok(None) if hand(folder, word).is_some() => Place::Handed,
        _ => Place::Alone,
    }
}

fn take(folder: &Path) -> std::io::Result<Option<Seat>> {
    std::fs::create_dir_all(folder)?;
    let lock = OpenOptions::new()
        .create(true)
        .truncate(false)
        .write(true)
        .open(folder.join("window.lock"))?;
    match lock.try_lock() {
        Ok(()) => {}
        Err(TryLockError::WouldBlock) => return Ok(None),
        Err(TryLockError::Error(error)) => return Err(error),
    }
    let door = TcpListener::bind((Ipv4Addr::LOCALHOST, 0))?;
    std::fs::write(folder.join("window.port"), door.local_addr()?.port().to_string())?;
    Ok(Some(Seat { _lock: lock, door }))
}

fn hand(folder: &Path, word: &str) -> Option<()> {
    let port: u16 = std::fs::read_to_string(folder.join("window.port"))
        .ok()?
        .trim()
        .parse()
        .ok()?;
    let place = SocketAddr::from((Ipv4Addr::LOCALHOST, port));
    let mut line = TcpStream::connect_timeout(&place, PATIENCE).ok()?;
    line.set_write_timeout(Some(PATIENCE)).ok()?;
    line.write_all(format!("rzgs {word}").as_bytes()).ok()
}

impl Seat {
    pub fn listen(self, calls: Sender<bool>, wake: impl Fn() + Send + 'static) {
        std::thread::spawn(move || {
            let seat = self;
            for line in seat.door.incoming().flatten() {
                let _ = line.set_read_timeout(Some(PATIENCE));
                let mut text = String::new();
                if line.take(LONGEST).read_to_string(&mut text).is_err() {
                    continue;
                }
                let Some(word) = text.strip_prefix("rzgs ") else {
                    continue;
                };
                if calls.send(word == "pair").is_err() {
                    return;
                }
                wake();
            }
        });
    }
}
