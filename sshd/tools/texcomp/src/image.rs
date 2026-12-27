//! RGBA8 pictures: PNG in / out, the mip chain exactly as the loader's GPU blit makes it, and the error measures.
use std::fs::File;
use std::io::{BufReader, BufWriter};
use std::path::Path;

#[derive(Clone)]
pub struct Img {
    pub w: u32,
    pub h: u32,
    pub px: Vec<u8>,
}

pub fn load_png(p: &Path) -> Option<Img> {
    let mut d = png::Decoder::new(BufReader::new(File::open(p).ok()?));
    d.set_transformations(png::Transformations::EXPAND | png::Transformations::STRIP_16);
    let mut r = d.read_info().ok()?;
    let (w, h) = (r.info().width, r.info().height);
    if w == 0 || h == 0 || w > 16384 || h > 16384 {
        return None;
    }
    let mut buf = vec![0u8; r.output_buffer_size()?];
    let info = r.next_frame(&mut buf).ok()?;
    let n = (w * h) as usize;
    let mut px = Vec::with_capacity(n * 4);
    for i in 0..n {
        let c = match info.color_type {
            png::ColorType::Rgba => [buf[i * 4], buf[i * 4 + 1], buf[i * 4 + 2], buf[i * 4 + 3]],
            png::ColorType::Rgb => [buf[i * 3], buf[i * 3 + 1], buf[i * 3 + 2], 255],
            png::ColorType::GrayscaleAlpha => [buf[i * 2], buf[i * 2], buf[i * 2], buf[i * 2 + 1]],
            png::ColorType::Grayscale => [buf[i], buf[i], buf[i], 255],
            png::ColorType::Indexed => return None,
        };
        px.extend_from_slice(&c);
    }
    Some(Img { w, h, px })
}

pub fn save_png(p: &Path, i: &Img) -> std::io::Result<()> {
    let mut e = png::Encoder::new(BufWriter::new(File::create(p)?), i.w, i.h);
    e.set_color(png::ColorType::Rgba);
    e.set_depth(png::BitDepth::Eight);
    e.write_header()?.write_image_data(&i.px)?;
    Ok(())
}

fn to_linear(v: u8) -> f32 {
    let c = v as f32 / 255.0;
    if c <= 0.04045 { c / 12.92 } else { ((c + 0.055) / 1.055).powf(2.4) }
}
fn to_srgb(c: f32) -> u8 {
    let v = if c <= 0.0031308 { c * 12.92 } else { 1.055 * c.powf(1.0 / 2.4) - 0.055 };
    (v.clamp(0.0, 1.0) * 255.0 + 0.5) as u8
}

/// The next level as vkCmdBlitImage(VK_FILTER_LINEAR) makes it: straight (not alpha-weighted) bilinear at the texel centre,
/// colour in linear light only for sRGB textures.
pub fn half(s: &Img, srgb: bool) -> Img {
    let (w, h) = ((s.w / 2).max(1), (s.h / 2).max(1));
    let lut: Vec<f32> = (0..=255u8).map(|v| if srgb { to_linear(v) } else { v as f32 }).collect();
    let mut px = vec![0u8; (w * h * 4) as usize];
    let at = |d: u32, sn: u32, dn: u32| {
        let p = ((d as f32 + 0.5) * sn as f32 / dn as f32 - 0.5).max(0.0);
        let a = p as u32;
        (a.min(sn - 1), (a + 1).min(sn - 1), p - a as f32)
    };
    for y in 0..h {
        let (y0, y1, fy) = at(y, s.h, h);
        for x in 0..w {
            let (x0, x1, fx) = at(x, s.w, w);
            for c in 0..4 {
                let get = |x: u32, y: u32| {
                    let v = s.px[((y * s.w + x) * 4) as usize + c];
                    if c < 3 { lut[v as usize] } else { v as f32 }
                };
                let v = (get(x0, y0) * (1.0 - fx) + get(x1, y0) * fx) * (1.0 - fy) + (get(x0, y1) * (1.0 - fx) + get(x1, y1) * fx) * fy;
                px[((y * w + x) * 4) as usize + c] = if srgb && c < 3 { to_srgb(v) } else { (v + 0.5) as u8 };
            }
        }
    }
    Img { w, h, px }
}

/// Edge-replicated to a multiple of the block size (the encoders take whole blocks only).
pub fn pad(s: &Img, bw: u32, bh: u32) -> Img {
    let (w, h) = (s.w.next_multiple_of(bw), s.h.next_multiple_of(bh));
    if (w, h) == (s.w, s.h) {
        return s.clone();
    }
    let mut px = Vec::with_capacity((w * h * 4) as usize);
    for y in 0..h {
        for x in 0..w {
            let i = ((y.min(s.h - 1) * s.w + x.min(s.w - 1)) * 4) as usize;
            px.extend_from_slice(&s.px[i..i + 4]);
        }
    }
    Img { w, h, px }
}

#[derive(Clone, Copy)]
pub struct Quality {
    pub psnr_rgb: f64,
    pub psnr_a: f64,
    /// Neighbour-to-neighbour differences kept: decoded / source (1 = as sharp; lower = blurred; higher = noise or block edges).
    pub detail: f64,
    /// RMSE of the worst 8x8 tile but one percent (p99), all four channels: finds one bad patch in a good picture.
    pub tile99: f64,
}

fn psnr(se: f64, n: f64) -> f64 {
    if se == 0.0 { 99.0 } else { (10.0 * (255.0 * 255.0 * n / se).log10()).min(99.0) }
}

/// The texels a cut-out's quality is judged on: the visible ones (alpha >= 16) and a border of 2 around them, which is as far
/// as bilinear filtering and the first mips reach.
pub fn visible_mask(a: &Img) -> Vec<bool> {
    let (w, h) = (a.w as usize, a.h as usize);
    let mut m: Vec<bool> = a.px.chunks_exact(4).map(|p| p[3] >= 16).collect();
    for _ in 0..2 {
        let p = m.clone();
        for y in 0..h {
            for x in 0..w {
                if !p[y * w + x] {
                    m[y * w + x] = (y.saturating_sub(1)..(y + 2).min(h)).any(|j| (x.saturating_sub(1)..(x + 2).min(w)).any(|i| p[j * w + i]));
                }
            }
        }
    }
    m
}

/// Share of texels an alpha test at one half keeps.
pub fn coverage(i: &Img) -> f64 {
    i.px.chunks_exact(4).filter(|p| p[3] >= 128).count() as f64 / (i.w * i.h) as f64
}

/// Scale a mip level's alpha so that the alpha test keeps the same share as on level 0 (leaves do not thin out far away).
pub fn keep_coverage(level: &Img, want: f64) -> Img {
    let mut al: Vec<u8> = level.px.chunks_exact(4).map(|p| p[3]).collect();
    al.sort_unstable_by(|a, b| b.cmp(a));
    let k = (want * al.len() as f64).round() as usize;
    let mut out = level.clone();
    if k == 0 || al[k - 1] == 0 {
        return out;
    }
    let s = (128.0 / al[k - 1] as f32).clamp(0.5, 4.0);
    for p in out.px.chunks_exact_mut(4) {
        p[3] = (p[3] as f32 * s + 0.5).min(255.0) as u8;
    }
    out
}

/// `mask`: judge colour only there (cut-outs). Alpha is always judged everywhere.
pub fn measure(a: &Img, b: &Img, mask: Option<&[bool]>) -> Quality {
    let (w, h) = (a.w as usize, a.h as usize);
    let used = |i: usize| mask.is_none_or(|m| m[i]);
    let (mut se, mut sea, mut n) = (0f64, 0f64, 0usize);
    let mut tiles = vec![(0f64, 0u32); w.div_ceil(8) * h.div_ceil(8)];
    for y in 0..h {
        for x in 0..w {
            let i = (y * w + x) * 4;
            let da = a.px[i + 3] as f64 - b.px[i + 3] as f64;
            sea += da * da;
            if !used(y * w + x) {
                continue;
            }
            n += 1;
            let mut t = da * da;
            for c in 0..3 {
                let d = a.px[i + c] as f64 - b.px[i + c] as f64;
                se += d * d;
                t += d * d;
            }
            let tile = &mut tiles[(y / 8) * w.div_ceil(8) + x / 8];
            tile.0 += t;
            tile.1 += 4;
        }
    }
    let grad = |p: &Img| {
        let luma = |x: usize, y: usize| {
            let i = (y * w + x) * 4;
            0.299 * p.px[i] as f64 + 0.587 * p.px[i + 1] as f64 + 0.114 * p.px[i + 2] as f64
        };
        let mut g = 0f64;
        for y in 0..h {
            for x in 0..w {
                if !used(y * w + x) {
                    continue;
                }
                if x + 1 < w && used(y * w + x + 1) { g += (luma(x + 1, y) - luma(x, y)).abs() }
                if y + 1 < h && used((y + 1) * w + x) { g += (luma(x, y + 1) - luma(x, y)).abs() }
            }
        }
        g
    };
    let (ga, gb) = (grad(a), grad(b));
    let mut t: Vec<f64> = tiles.iter().filter(|t| t.1 > 0).map(|t| (t.0 / t.1 as f64).sqrt()).collect();
    t.sort_by(f64::total_cmp);
    Quality {
        psnr_rgb: psnr(se, n.max(1) as f64 * 3.0),
        psnr_a: psnr(sea, (w * h) as f64),
        detail: if ga < 1.0 { 1.0 } else { gb / ga },
        tile99: if t.is_empty() { 0.0 } else { t[(t.len() - 1) * 99 / 100] },
    }
}
