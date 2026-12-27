//! The .sastc / .sbc7 file: a 24-byte little-endian header, then the mip levels back to back, largest first.
//!   0 "SSTC"  4 u16 version  6 u8 codec (1 ASTC, 2 BC7)  7 u8 flags (1 = mips were filtered in linear light, sRGB texture)
//!   8 u8 block width  9 u8 block height  10 u16 levels  12 u32 width  16 u32 height  20 u32 payload bytes
//! Level i is ceil(max(1, w >> i) / bw) * ceil(max(1, h >> i) / bh) blocks of 16 bytes.

pub const HEADER: usize = 24;
pub const ASTC: u8 = 1;
pub const BC7: u8 = 2;

pub fn level_size(w: u32, h: u32, bw: u32, bh: u32, level: u32) -> (u32, u32, usize) {
    let (lw, lh) = ((w >> level).max(1), (h >> level).max(1));
    (lw, lh, lw.div_ceil(bw) as usize * lh.div_ceil(bh) as usize * 16)
}

pub fn full_levels(w: u32, h: u32) -> u32 {
    32 - w.max(h).leading_zeros()
}

pub struct Tex {
    pub codec: u8,
    pub srgb: bool,
    pub bw: u32,
    pub bh: u32,
    pub w: u32,
    pub h: u32,
    pub levels: Vec<Vec<u8>>,
}

impl Tex {
    pub fn write(&self) -> Vec<u8> {
        let payload: usize = self.levels.iter().map(Vec::len).sum();
        let mut o = Vec::with_capacity(HEADER + payload);
        o.extend_from_slice(b"SSTC");
        o.extend_from_slice(&1u16.to_le_bytes());
        o.extend_from_slice(&[self.codec, self.srgb as u8, self.bw as u8, self.bh as u8]);
        o.extend_from_slice(&(self.levels.len() as u16).to_le_bytes());
        for v in [self.w, self.h, payload as u32] {
            o.extend_from_slice(&v.to_le_bytes());
        }
        for l in &self.levels {
            o.extend_from_slice(l);
        }
        o
    }

    pub fn read(d: &[u8]) -> Option<Tex> {
        if d.len() < HEADER || &d[..4] != b"SSTC" || u16::from_le_bytes([d[4], d[5]]) != 1 {
            return None;
        }
        let u32at = |i: usize| u32::from_le_bytes([d[i], d[i + 1], d[i + 2], d[i + 3]]);
        let (codec, bw, bh) = (d[6], d[8] as u32, d[9] as u32);
        let (n, w, h) = (u16::from_le_bytes([d[10], d[11]]) as u32, u32at(12), u32at(16));
        let block_ok = match codec {
            ASTC => matches!((bw, bh), (4, 4) | (5, 5) | (6, 6) | (8, 8)),
            BC7 => (bw, bh) == (4, 4),
            _ => false,
        };
        if !block_ok || w == 0 || h == 0 || w > 16384 || h > 16384 || n == 0 || n > full_levels(w, h) {
            return None;
        }
        let total: usize = (0..n).map(|i| level_size(w, h, bw, bh, i).2).sum();
        if total != u32at(20) as usize || d.len() != HEADER + total {
            return None;
        }
        let mut at = HEADER;
        let levels = (0..n)
            .map(|i| {
                let s = level_size(w, h, bw, bh, i).2;
                at += s;
                d[at - s..at].to_vec()
            })
            .collect();
        Some(Tex { codec, srgb: d[7] & 1 != 0, bw, bh, w, h, levels })
    }
}
