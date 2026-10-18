//! Warm start of the JIT (dxcpu_warm_*): the guest block addresses each named
//! guest thread translated are kept in a cache file, keyed by a hash of the
//! game's code, and translated again when a thread of that name starts in a
//! later run, so that code running for the first time in a frame (level
//! streaming) does not pay for its translation there.
//!
//! Only blocks inside the code ranges given to init (the loaded images' code,
//! after the host's patches) are recorded: their contents are the same in
//! every run with the same hash. Translation is per engine as before: the
//! preload runs on the engine's own thread, in its dispatcher loop
//! (JitEngine::run), so no translation state is shared between threads.

use crate::mem;
use std::collections::{BTreeSet, HashMap};
use std::io::Write;
use std::path::PathBuf;
use std::sync::Mutex;

struct Warm {
    path: PathBuf,
    ranges: Vec<(u32, u32)>,
    sets: HashMap<String, BTreeSet<u32>>,
    dirty: bool,
}

static WARM: Mutex<Option<Warm>> = Mutex::new(None);
const MAGIC: &[u8; 8] = b"DXJBLK1\n";

/// FNV-1a over the mapped 4 KB pages of the guest bytes [lo, hi), 8 bytes at a time.
fn code_hash(lo: u32, hi: u32) -> u64 {
    let mut h: u64 = 0xcbf2_9ce4_8422_2325;
    let mut page = lo & !0xfff;
    while page < hi {
        let (a, b) = (page.max(lo), (page as u64 + 0x1000).min(hi as u64) as u32);
        if mem::readable(page, 0x1000) {
            let bytes = unsafe { std::slice::from_raw_parts(mem::ptr(a), (b - a) as usize) };
            for c in bytes.chunks(8) {
                let mut w = [0u8; 8];
                w[..c.len()].copy_from_slice(c);
                h ^= u64::from_le_bytes(w);
                h = h.wrapping_mul(0x0000_0100_0000_01b3);
            }
        } else {
            h ^= page as u64;
            h = h.wrapping_mul(0x0000_0100_0000_01b3);
        }
        page = match page.checked_add(0x1000) {
            Some(p) => p,
            None => break,
        };
    }
    h ^ ((hi as u64) << 32 | lo as u64)
}

fn in_ranges(ranges: &[(u32, u32)], e: u32) -> bool {
    ranges.iter().any(|&(lo, hi)| e >= lo && e < hi)
}

fn parse(data: &[u8]) -> Option<HashMap<String, BTreeSet<u32>>> {
    let mut sets = HashMap::new();
    let rest = data.strip_prefix(MAGIC.as_slice())?;
    let mut p = 0;
    let u32_at = |p: usize| -> Option<u32> { Some(u32::from_le_bytes(rest.get(p..p + 4)?.try_into().ok()?)) };
    while p < rest.len() {
        let n = u32_at(p)? as usize;
        let name = String::from_utf8(rest.get(p + 4..p + 4 + n)?.to_vec()).ok()?;
        p += 4 + n;
        let count = u32_at(p)? as usize;
        p += 4;
        let mut set = BTreeSet::new();
        for _ in 0..count {
            set.insert(u32_at(p)?);
            p += 4;
        }
        sets.insert(name, set);
    }
    Some(sets)
}

fn serialize(sets: &HashMap<String, BTreeSet<u32>>) -> Vec<u8> {
    let mut out = MAGIC.to_vec();
    for (name, set) in sets {
        out.extend_from_slice(&(name.len() as u32).to_le_bytes());
        out.extend_from_slice(name.as_bytes());
        out.extend_from_slice(&(set.len() as u32).to_le_bytes());
        for e in set {
            out.extend_from_slice(&e.to_le_bytes());
        }
    }
    out
}

/// Start (code ranges [lo, hi), cache directory): load the cache file of this code.
pub fn init(dir: &str, ranges: &[(u32, u32)]) -> usize {
    let hash = ranges.iter().fold(0u64, |h, &(lo, hi)| h.rotate_left(17) ^ code_hash(lo, hi));
    let path = PathBuf::from(dir).join(format!("jit-blocks-{:016x}.bin", hash));
    let sets = std::fs::read(&path).ok().and_then(|d| parse(&d)).unwrap_or_default();
    let n = sets.values().map(|s| s.len()).sum();
    *WARM.lock().unwrap() = Some(Warm { path, ranges: ranges.to_vec(), sets, dirty: false });
    n
}

pub fn on() -> bool {
    WARM.lock().unwrap().is_some()
}

/// Recorded blocks of thread `name` (in address order).
pub fn blocks(name: &str) -> Vec<u32> {
    let g = WARM.lock().unwrap();
    g.as_ref().and_then(|w| w.sets.get(name)).map(|s| s.iter().copied().collect()).unwrap_or_default()
}

/// Add translated block addresses of thread `name` (outside the code range: ignored).
pub fn record(name: &str, eips: &[u32]) {
    let mut g = WARM.lock().unwrap();
    let Some(w) = g.as_mut() else { return };
    let set = w.sets.entry(name.to_string()).or_default();
    for &e in eips {
        if in_ranges(&w.ranges, e) && set.insert(e) {
            w.dirty = true;
        }
    }
}

/// Write the cache file if something was added (atomically: temp file + rename).
pub fn save() -> bool {
    let mut g = WARM.lock().unwrap();
    let Some(w) = g.as_mut() else { return false };
    if !w.dirty {
        return true;
    }
    let out = serialize(&w.sets);
    let tmp = w.path.with_extension(format!("tmp{}", std::process::id()));
    let ok = std::fs::File::create(&tmp).and_then(|mut f| f.write_all(&out)).is_ok() && std::fs::rename(&tmp, &w.path).is_ok();
    if ok {
        w.dirty = false;
    } else {
        let _ = std::fs::remove_file(&tmp);
    }
    ok
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn file_format_round_trip() {
        let mut sets = HashMap::new();
        sets.insert("WinMain".to_string(), [0x1000u32, 0x2345, 0x10_0000].into_iter().collect::<BTreeSet<_>>());
        sets.insert("t".to_string(), BTreeSet::new());
        let out = serialize(&sets);
        assert_eq!(parse(&out), Some(sets));
        assert_eq!(parse(&out[..out.len() - 2]), None); // truncated
        assert_eq!(parse(b"garbage!"), None);
    }
}
