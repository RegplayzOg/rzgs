use crate::http::{self, Fault};
use serde_json::Value;

const HOST: &str = "raw.githubusercontent.com";
const ROOT: &str = "/LizardByte/GameDB/gh-pages";
const MOST: usize = 8;

#[derive(Clone, Debug)]
pub struct Cover {
    pub name: String,
    pub key: String,
    pub url: String,
    pub picture: Option<(usize, usize, Vec<u8>)>,
}

pub fn bucket(name: &str) -> String {
    let start: String = name
        .chars()
        .take(2)
        .flat_map(char::to_lowercase)
        .filter(|letter| letter.is_ascii_lowercase() || letter.is_ascii_digit())
        .collect();
    if start.is_empty() { "@".into() } else { start }
}

fn squash(name: &str) -> String {
    name.split_whitespace()
        .collect::<Vec<_>>()
        .join(".")
        .to_lowercase()
}

pub fn pick(all: &Value, name: &str) -> Vec<String> {
    let wanted = squash(name);
    let mut found: Vec<(usize, String)> = all
        .as_object()
        .map(|all| {
            all.iter()
                .filter_map(|(id, item)| {
                    let title = squash(item.get("name")?.as_str()?);
                    let safe = !id.is_empty() && id.bytes().all(|b| b.is_ascii_alphanumeric());
                    (safe && title.starts_with(&wanted)).then(|| (title.len(), id.clone()))
                })
                .collect()
        })
        .unwrap_or_default();
    found.sort();
    found.truncate(MOST);
    found.into_iter().map(|(_, id)| id).collect()
}

pub fn read(game: &Value) -> Option<(String, String, String)> {
    let thumb = game.get("cover")?.get("url")?.as_str()?;
    let slug = thumb.rsplit('/').next()?.rsplit_once('.')?.0;
    if slug.is_empty() || !slug.bytes().all(|b| b.is_ascii_alphanumeric() || b == b'_') {
        return None;
    }
    let id = game.get("id")?;
    Some((
        game.get("name")?.as_str()?.to_owned(),
        format!("igdb_{id}"),
        slug.to_owned(),
    ))
}

fn json(path: &str) -> Result<Value, Fault> {
    serde_json::from_slice(&http::fetch(HOST, path)?)
        .map_err(|_| Fault::Broken("cover list".into()))
}

fn picture(slug: &str) -> Option<(usize, usize, Vec<u8>)> {
    let data = http::fetch(
        "images.igdb.com",
        &format!("/igdb/image/upload/t_cover_small/{slug}.jpg"),
    )
    .ok()?;
    let picture = image::load_from_memory(&data).ok()?.to_rgba8();
    Some((
        picture.width() as usize,
        picture.height() as usize,
        picture.into_raw(),
    ))
}

pub fn search(name: &str) -> Result<Vec<Cover>, Fault> {
    if name.trim().is_empty() {
        return Ok(Vec::new());
    }
    let list = match json(&format!("{ROOT}/buckets/{}.json", bucket(name.trim()))) {
        Ok(list) => list,
        Err(Fault::Broken(why)) if why == "404" => return Ok(Vec::new()),
        Err(other) => return Err(other),
    };
    let ids = pick(&list, name);
    Ok(std::thread::scope(|scope| {
        let jobs: Vec<_> = ids
            .iter()
            .map(|id| {
                scope.spawn(move || {
                    let game = json(&format!("{ROOT}/games/{id}.json")).ok()?;
                    let (name, key, slug) = read(&game)?;
                    Some(Cover {
                        name,
                        key,
                        url: format!(
                            "https://images.igdb.com/igdb/image/upload/t_cover_big_2x/{slug}.png"
                        ),
                        picture: picture(&slug),
                    })
                })
            })
            .collect();
        jobs.into_iter()
            .filter_map(|job| job.join().ok().flatten())
            .collect()
    }))
}
