// SPDX-License-Identifier: MIT
//! Takes the applet out of COSMIC's panels and puts it back. COSMIC starts every applet in a
//! panel's list and restarts any that exits, so leaving the list is the only way to quit.
//! Quitting notes where the applet was; `lapcast-applet --show` puts it back there.

use cosmic::cosmic_config::{Config, ConfigGet, ConfigSet};
use std::{fs, path::PathBuf};

pub const ID: &str = "io.github.crash101g.LapCastClient.Applet";
const PANELS: &str = "com.system76.CosmicPanel";

/// A panel's applets: (start, end) beside the centre ones.
#[derive(Debug, Clone, Default, PartialEq, Eq)]
struct Lists {
    center: Vec<String>,
    start: Vec<String>,
    end: Vec<String>,
}

/// Where the applet was: a panel, a section of it, and its neighbours.
#[derive(Debug, Clone, PartialEq, Eq)]
struct Spot {
    panel: String,
    section: String,
    before: Option<String>,
    after: Option<String>,
}

impl Lists {
    fn section(&mut self, name: &str) -> Option<&mut Vec<String>> {
        match name {
            "center" => Some(&mut self.center),
            "start" => Some(&mut self.start),
            "end" => Some(&mut self.end),
            _ => None,
        }
    }

    fn contains(&self, id: &str) -> bool {
        [&self.center, &self.start, &self.end].iter().any(|l| l.iter().any(|a| a == id))
    }

    /// Removes the applet, returning where it was.
    fn remove(&mut self, panel: &str, id: &str) -> Option<Spot> {
        let mut spot = None;
        for name in ["end", "start", "center"] {
            let list = self.section(name)?;
            if let Some(i) = list.iter().position(|a| a == id) {
                spot.get_or_insert(Spot {
                    panel: panel.into(),
                    section: name.into(),
                    before: list.get(i + 1).cloned(),
                    after: i.checked_sub(1).map(|j| list[j].clone()),
                });
                list.retain(|a| a != id);
            }
        }
        spot
    }

    /// Puts the applet back beside its old neighbours, or at the end of the section.
    fn insert(&mut self, spot: &Spot, id: &str) {
        let Some(list) = self.section(&spot.section) else { return };
        let find = |n: &Option<String>| n.as_ref().and_then(|n| list.iter().position(|a| a == n));
        let i = find(&spot.before).or(find(&spot.after).map(|i| i + 1)).unwrap_or(list.len());
        list.insert(i, id.into());
    }
}

fn panel(name: &str) -> Option<(Config, Lists)> {
    let config = Config::new(&format!("{PANELS}.{name}"), 1).ok()?;
    let (start, end) = config.get::<Option<(Vec<String>, Vec<String>)>>("plugins_wings").ok().flatten().unwrap_or_default();
    let center = config.get::<Option<Vec<String>>>("plugins_center").ok().flatten().unwrap_or_default();
    Some((config, Lists { center, start, end }))
}

fn save(config: &Config, lists: Lists) -> Result<(), String> {
    config.set("plugins_wings", Some((lists.start, lists.end))).map_err(|e| e.to_string())?;
    config.set("plugins_center", Some(lists.center)).map_err(|e| e.to_string())
}

fn panels() -> Vec<String> {
    Config::new(PANELS, 1).ok().and_then(|c| c.get::<Vec<String>>("entries").ok()).unwrap_or_else(|| vec!["Panel".into()])
}

fn note() -> PathBuf {
    let state = std::env::var_os("XDG_STATE_HOME")
        .map(PathBuf::from)
        .unwrap_or_else(|| PathBuf::from(std::env::var_os("HOME").unwrap_or_default()).join(".local/state"));
    state.join("lapcast/quit-applet")
}

fn write_note(spot: &Spot) -> std::io::Result<()> {
    let path = note();
    fs::create_dir_all(path.parent().unwrap())?;
    let line = |o: &Option<String>| o.clone().unwrap_or_default();
    fs::write(path, format!("{}\n{}\n{}\n{}\n", spot.panel, spot.section, line(&spot.before), line(&spot.after)))
}

fn read_note() -> Option<Spot> {
    let text = fs::read_to_string(note()).ok()?;
    let mut lines = text.lines().map(str::to_owned);
    let mut next = || lines.next().filter(|l| !l.is_empty());
    Some(Spot { panel: next()?, section: next()?, before: next(), after: next() })
}

/// Takes the applet out of every panel. The panel then stops it.
pub fn quit() -> Result<(), String> {
    let mut first = None;
    for name in panels() {
        let Some((config, mut lists)) = panel(&name) else { continue };
        if let Some(spot) = lists.remove(&name, ID) {
            if first.is_none() {
                write_note(&spot).map_err(|e| format!("Couldn't note where LapCast was: {e}"))?;
                first = Some(spot);
            }
            save(&config, lists)?;
        }
    }
    first.map(|_| ()).ok_or_else(|| "LapCast isn't in a panel's list, so COSMIC can't be asked to close it.".into())
}

/// Puts the applet back where it was quit from. With `always`, also when it wasn't quit,
/// at the end of the top panel. Does nothing if it's already in a panel.
pub fn show(always: bool) -> Result<(), String> {
    let spot = read_note();
    let _ = fs::remove_file(note());
    let spot = match spot {
        Some(s) => s,
        None if always => Spot { panel: "Panel".into(), section: "end".into(), before: None, after: None },
        None => return Ok(()),
    };
    if panels().iter().any(|n| panel(n).is_some_and(|(_, l)| l.contains(ID))) {
        return Ok(());
    }
    let (config, mut lists) = panel(&spot.panel).ok_or_else(|| format!("COSMIC's {} panel isn't there.", spot.panel))?;
    lists.insert(&spot, ID);
    save(&config, lists)
}

#[cfg(test)]
mod tests {
    use super::*;

    fn lists(end: &[&str]) -> Lists {
        Lists { end: end.iter().map(|s| s.to_string()).collect(), start: vec!["w".into()], ..Default::default() }
    }

    #[test]
    fn goes_back_where_it_was() {
        let mut l = lists(&["audio", ID, "power"]);
        let spot = l.remove("Panel", ID).unwrap();
        assert_eq!(l, lists(&["audio", "power"]));
        l.insert(&spot, ID);
        assert_eq!(l, lists(&["audio", ID, "power"]));
    }

    #[test]
    fn copes_with_a_missing_neighbour() {
        let mut l = lists(&["audio", ID, "power"]);
        let spot = l.remove("Panel", ID).unwrap();
        l.end.retain(|a| a != "power");
        l.insert(&spot, ID);
        assert_eq!(l, lists(&["audio", ID]));
        let mut l = lists(&["bt"]);
        l.insert(&spot, ID);
        assert_eq!(l, lists(&["bt", ID]));
    }

    #[test]
    fn removes_every_copy() {
        let mut l = lists(&[ID, "power", ID]);
        l.start.push(ID.into());
        assert!(l.remove("Panel", ID).is_some());
        assert!(!l.contains(ID));
        assert_eq!(l.remove("Panel", ID), None);
    }
}
