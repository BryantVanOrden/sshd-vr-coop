//! texcomp: PNG replacement textures -> block-compressed files with mips (docs/texture-packs.md "Compressed sets").
//!
//!   texcomp enc --codec astc|bc7 --out DIR --index orig_index.tsv [--block auto|4|5|6] [--list names.txt] [--report r.tsv]
//!               [--threads 6] [--zstd]
//!               [--classes set.classes.tsv] [--no-coverage] PNG_DIR...
//!   texcomp dec FILE.sastc|FILE.sbc7 OUT.png [level]
//!
//! Only textures the index names with a game-file format (0x7d, 0x79 = ASTC, 0x42 = BC1) are compressed. The rest are built by the
//! game at run time (HUD, text, ramps): they get no file and stay on the PNG path. A texture that no allowed block size keeps within
//! the limits also gets no file.
//!
//! --classes is repair_set.py's list. A cut-out (class coverage) is 4x4 only, judged on its visible texels plus 2 around them, and its
//! mips keep the alpha-tested area (--no-coverage: plain mips, as the GPU blit makes them). Any other hard-edged alpha is 4x4 only too,
//! judged on every texel. Without --classes every texture with alpha is 4x4 only.
//! The output keeps the input's relative path and name, with the extension .sastc / .sbc7.
mod container;
mod encode;
mod image;

use std::collections::{HashMap, HashSet};
use std::io::Write;
use std::path::{Path, PathBuf};
use std::sync::atomic::{AtomicUsize, Ordering};
use std::sync::Mutex;

/// Limits a block size must meet: (PSNR rgb, PSNR alpha, detail kept, p99 tile RMSE).
const LIMIT_WIDE: (f64, f64, f64, f64) = (40.0, 42.0, 0.95, 6.0); // 5x5 / 6x6 have to be clearly invisible
const LIMIT_4X4: (f64, f64, f64, f64) = (34.0, 36.0, 0.92, 12.0); // else: stays uncompressed

fn fits(q: &image::Quality, l: (f64, f64, f64, f64)) -> bool {
    // on a nearly flat picture the detail ratio measures one-level noise: it only counts when the error itself is visible
    let flat = l == LIMIT_4X4 && q.psnr_rgb >= 45.0 && q.tile99 <= 4.0;
    q.psnr_rgb >= l.0 && q.psnr_a >= l.1 && (flat || (q.detail >= l.2 && q.detail <= 2.0 - l.2)) && q.tile99 <= l.3
}

fn walk(dir: &Path, rel: &Path, out: &mut Vec<(PathBuf, PathBuf)>) {
    let Ok(rd) = std::fs::read_dir(dir.join(rel)) else { return };
    let mut names: Vec<_> = rd.flatten().map(|e| e.file_name()).collect();
    names.sort();
    for n in names {
        let r = rel.join(&n);
        let p = dir.join(&r);
        if p.is_dir() {
            walk(dir, &r, out);
        } else if n.to_str().is_some_and(|s| s.starts_with("tex2d_") && s.ends_with("_0x0.png")) {
            out.push((p, r));
        }
    }
}

#[cfg(windows)]
fn low_priority() {
    #[link(name = "kernel32")]
    extern "system" {
        fn GetCurrentProcess() -> isize;
        fn SetPriorityClass(p: isize, c: u32) -> i32;
    }
    unsafe { SetPriorityClass(GetCurrentProcess(), 0x4000) }; // BELOW_NORMAL: the PC is shared
}
#[cfg(not(windows))]
fn low_priority() {}

fn die(m: &str) -> ! {
    eprintln!("texcomp: {m}");
    std::process::exit(2)
}

fn main() {
    low_priority();
    let mut a = std::env::args().skip(1);
    match a.next().as_deref() {
        Some("enc") => enc(a.collect()),
        Some("dec") => {
            let v: Vec<String> = a.collect();
            if v.len() < 2 { die("dec FILE OUT.png [level]") }
            let t = std::fs::read(&v[0]).ok().and_then(|d| container::Tex::read(&d)).unwrap_or_else(|| die("not a texcomp file"));
            let l: u32 = v.get(2).and_then(|s| s.parse().ok()).unwrap_or(0);
            if l as usize >= t.levels.len() { die("no such level") }
            let (w, h, _) = container::level_size(t.w, t.h, t.bw, t.bh, l);
            let (img, bad) = encode::decode(&t.levels[l as usize], w, h, t.codec, t.bw, t.bh, t.srgb);
            image::save_png(Path::new(&v[1]), &img).unwrap_or_else(|e| die(&e.to_string()));
            println!("{}x{} block {}x{} error blocks {}", w, h, t.bw, t.bh, bad);
        }
        _ => die("enc | dec"),
    }
}

fn enc(args: Vec<String>) {
    let (mut codec, mut out, mut index, mut block, mut list, mut report) = (container::ASTC, None, None, 0u32, None, None);
    let (mut threads, mut zstd_on, mut dirs, mut classes, mut keep) = (6usize, false, Vec::new(), None, true);
    let mut a = args.into_iter();
    while let Some(k) = a.next() {
        let mut val = || a.next().unwrap_or_else(|| die("missing value"));
        match k.as_str() {
            "--codec" => codec = match val().as_str() { "astc" => container::ASTC, "bc7" => container::BC7, _ => die("codec") },
            "--out" => out = Some(PathBuf::from(val())),
            "--index" => index = Some(val()),
            "--block" => block = match val().as_str() { "auto" => 0, "4" => 4, "5" => 5, "6" => 6, _ => die("block") },
            "--list" => list = Some(val()),
            "--report" => report = Some(val()),
            "--threads" => threads = val().parse().unwrap_or_else(|_| die("threads")),
            "--zstd" => zstd_on = true,
            "--classes" => classes = Some(val()),
            "--no-coverage" => keep = false,
            _ => dirs.push(PathBuf::from(k)),
        }
    }
    let (Some(out), Some(index)) = (out, index) else { die("--out and --index are needed") };
    if dirs.is_empty() { die("no input folder") }
    // name -> the game's NVN format
    let formats: HashMap<String, u32> = std::fs::read_to_string(&index)
        .unwrap_or_else(|e| die(&e.to_string()))
        .lines()
        .filter_map(|l| {
            let mut f = l.split('\t');
            Some((f.next()?.to_string(), u32::from_str_radix(f.next()?.trim_start_matches("0x"), 16).ok()?))
        })
        .collect();
    // name -> (class, note)
    let classes: HashMap<String, (String, String)> = classes
        .map(|p| std::fs::read_to_string(p).unwrap_or_else(|e| die(&e.to_string())))
        .unwrap_or_default()
        .lines()
        .filter_map(|l| {
            let f: Vec<&str> = l.split('\t').collect();
            (f.len() >= 4).then(|| (f[0].to_string(), (f[1].to_string(), f[3].to_string())))
        })
        .collect();
    let only: Option<HashSet<String>> = list.map(|p| std::fs::read_to_string(p).unwrap_or_else(|e| die(&e.to_string())).lines().map(str::to_string).collect());
    let mut files = Vec::new();
    for d in &dirs {
        std::fs::canonicalize(d).unwrap_or_else(|_| die("input folder missing"));
        std::fs::create_dir_all(&out).unwrap_or_else(|e| die(&e.to_string()));
        if std::fs::canonicalize(&out).unwrap().starts_with(std::fs::canonicalize(d).unwrap()) { die("--out is inside an input pack") }
        walk(d, Path::new(""), &mut files);
    }
    let mut seen = HashSet::new(); // the loader takes the first file of a name, so do the same
    files.retain(|(p, _)| {
        let n = p.file_name().unwrap().to_string_lossy().into_owned();
        only.as_ref().is_none_or(|o| o.contains(&n)) && seen.insert(n)
    });
    let sizes: &[u32] = if codec == container::BC7 { &[4] } else if block == 0 { &[6, 5, 4] } else { std::slice::from_ref(Box::leak(Box::new(block))) };
    let ext = if codec == container::ASTC { "sastc" } else { "sbc7" };
    let next = AtomicUsize::new(0);
    let rows = Mutex::new(Vec::new());
    std::thread::scope(|s| {
        for _ in 0..threads.clamp(1, 6) {
            s.spawn(|| loop {
                let i = next.fetch_add(1, Ordering::Relaxed);
                let Some((path, rel)) = files.get(i) else { break };
                let name = path.file_name().unwrap().to_string_lossy().into_owned();
                let row = one(path, &out.join(rel).with_extension(ext), &name, formats.get(&name).copied(), codec, sizes, zstd_on, classes.get(&name), keep, block != 0);
                if row.kind.starts_with("png") {
                    // the output is a whole set: what stays uncompressed comes along as its PNG
                    let d = out.join(rel);
                    let _ = std::fs::create_dir_all(d.parent().unwrap());
                    std::fs::copy(path, d).unwrap_or_else(|e| die(&e.to_string()));
                }
                rows.lock().unwrap().push(row);
            });
        }
    });
    let mut rows = rows.into_inner().unwrap();
    rows.sort_by(|a, b| a.name.cmp(&b.name));
    if let Some(r) = report {
        let mut f = std::fs::File::create(r).unwrap_or_else(|e| die(&e.to_string()));
        writeln!(f, "name\tw\th\talpha\tresult\tpsnr_rgb\tpsnr_a\tdetail\ttile99\terror_blocks\tpng_bytes\trgba_mips_bytes\tfile_bytes\tzstd_bytes").unwrap();
        for r in &rows { writeln!(f, "{}\t{}", r.name, r.line).unwrap() }
    }
    let mut kinds: std::collections::BTreeMap<&str, usize> = Default::default();
    let mut t = [0u64; 4];
    for r in &rows {
        *kinds.entry(&r.kind).or_default() += 1;
        for (s, v) in t.iter_mut().zip(r.bytes) { *s += v }
    }
    println!("{} textures: {:?}", rows.len(), kinds);
    println!("compressed ones: PNG {:.1} MB, RGBA8+mips {:.1} MB, files {:.1} MB{}", t[0] as f64 / 1e6, t[1] as f64 / 1e6, t[2] as f64 / 1e6,
        if zstd_on { format!(", with zstd -19 {:.1} MB", t[3] as f64 / 1e6) } else { String::new() });
}

struct Row { name: String, kind: String, line: String, bytes: [u64; 4] }

/// Alpha nearly all near 0 or 255 in the game's original (the class list's note).
fn hard_alpha(note: &str) -> bool {
    note.strip_prefix("near0or255=").and_then(|s| s.get(..4)).and_then(|s| s.parse::<f64>().ok()).is_some_and(|v| v >= 0.85)
}

#[allow(clippy::too_many_arguments)]
fn one(path: &Path, dst: &Path, name: &str, format: Option<u32>, codec: u8, sizes: &[u32], zstd_on: bool, class: Option<&(String, String)>, keep: bool, force: bool) -> Row {
    let skip = |why: &str| Row { name: name.into(), kind: why.into(), line: format!("\t\t\t{why}"), bytes: [0; 4] };
    // the loader's rule for which uploads are sRGB (vulkan/textures.c upload_custom_surface)
    let Some(f) = format else { return skip("png (run-time texture)") };
    if !matches!(f, 0x7d | 0x79 | 0x42) { return skip("png (other format)") }
    let srgb = false;
    let Some(src) = image::load_png(path) else { return skip("png (cannot read)") };
    if src.w < 16 || src.h < 16 { return skip("png (too small)") }
    let alpha = !encode::opaque(&src);
    let mut chosen = None;
    let mut last = None;
    let cutout = alpha && class.is_some_and(|c| c.0 == "coverage");
    let mask = cutout.then(|| image::visible_mask(&src));
    let narrow = alpha && (cutout || class.is_none_or(|c| hard_alpha(&c.1)));
    let sizes = if narrow { &[4u32][..] } else { sizes };
    for &b in sizes {
        let t = encode::texture(&src, codec, b, srgb, cutout && keep);
        let (dec, bad) = encode::decode(&t.levels[0], t.w, t.h, codec, b, b, srgb);
        let q = image::measure(&src, &dec, mask.as_deref());
        let ok = bad == 0 && fits(&q, if b == 4 { LIMIT_4X4 } else { LIMIT_WIDE });
        last = Some((q, bad, b));
        if ok || force {
            chosen = Some(t);
            break;
        }
    }
    let (q, bad, b) = last.unwrap();
    let kind = match &chosen {
        Some(_) => format!("{}{}x{}", if codec == container::ASTC { "astc" } else { "bc7" }, b, b),
        None => "png (quality)".into(),
    };
    let png = std::fs::metadata(path).map(|m| m.len()).unwrap_or(0);
    let rgba: u64 = (0..container::full_levels(src.w, src.h)).map(|l| ((src.w >> l).max(1) * (src.h >> l).max(1) * 4) as u64).sum();
    let mut bytes = [0u64; 4];
    if let Some(t) = chosen {
        let data = t.write();
        if let Some(p) = dst.parent() { let _ = std::fs::create_dir_all(p); }
        let tmp = dst.with_extension("tmp");
        std::fs::write(&tmp, &data).and_then(|_| std::fs::rename(&tmp, dst)).unwrap_or_else(|e| die(&e.to_string()));
        let z = if zstd_on { zstd::bulk::compress(&data, 19).map(|v| v.len() as u64).unwrap_or(0) } else { 0 };
        bytes = [png, rgba, data.len() as u64, z];
    }
    Row {
        name: name.into(),
        line: format!("{}\t{}\t{}\t{}\t{:.2}\t{:.2}\t{:.3}\t{:.2}\t{}\t{}\t{}\t{}\t{}", src.w, src.h, alpha as u8, kind, q.psnr_rgb, q.psnr_a, q.detail, q.tile99,
            bad, png, rgba, bytes[2], bytes[3]),
        kind,
        bytes,
    }
}
