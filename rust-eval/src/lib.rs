//! Rust prototype of LazyDBT's ARM64 host-instruction emitter.
//!
//! Mirrors the `enc_*` constructors and constant-materialisation helpers
//! in `src/dbt_emit.c` (lines 157-248 at evaluation time) bit-for-bit.
//! This is an evaluation prototype only: it does not replace any C code.
//! Correctness is checked against vectors generated from the actual C
//! source (see `c_ref.c` / `tests/vectors.rs`).
//!
//! Interface design notes for a future port:
//! - Pure functions `enc_* -> u32`, no allocation, no panics on valid
//!   input; invalid input is masked exactly as C masks it (parity first,
//!   validation later — see REPORT.md).
//! - `Emitter` owns a `Vec<u32>` word buffer; `emit_mov_imm64` /
//!   `emit_add_imm64` append, matching C `ew()` append semantics.
//! - `extern "C"` shims at the bottom show the FFI surface a hybrid
//!   C/Rust build would use; per-word FFI is measured in the bench to
//!   show why batching (translate whole blocks in Rust) is required.

/// Mirror of C `set_field`.
#[inline]
pub fn set_field(w: u32, hi: i32, lo: i32, val: i32) -> u32 {
    let mask = (((1u32 << (hi - lo + 1)) - 1) << lo) as u32;
    (w & !mask) | ((val as u32) << lo)
}

#[inline]
pub fn enc_mov_reg(rd: i32, rm: i32) -> u32 {
    0xAA00_03E0 | ((rm as u32) << 16) | (rd as u32)
}
#[inline]
pub fn enc_add_imm(rd: i32, rn: i32, imm12: i32, sh: i32) -> u32 {
    0x9100_0000 | ((sh as u32) << 22) | ((imm12 as u32) << 10) | ((rn as u32) << 5) | (rd as u32)
}
#[inline]
pub fn enc_sub_imm(rd: i32, rn: i32, imm12: i32, sh: i32) -> u32 {
    0xD100_0000 | ((sh as u32) << 22) | ((imm12 as u32) << 10) | ((rn as u32) << 5) | (rd as u32)
}
#[inline]
pub fn enc_add_reg(rd: i32, rn: i32, rm: i32) -> u32 {
    0x8B00_0000 | ((rm as u32) << 16) | ((rn as u32) << 5) | (rd as u32)
}
#[inline]
pub fn enc_sub_reg(rd: i32, rn: i32, rm: i32) -> u32 {
    0xCB00_0000 | ((rm as u32) << 16) | ((rn as u32) << 5) | (rd as u32)
}
#[inline]
pub fn enc_cmp_reg(rn: i32, rm: i32) -> u32 {
    0xEB00_001F | ((rm as u32) << 16) | ((rn as u32) << 5)
}
#[inline]
pub fn enc_ldr_x(rt: i32, rn: i32, off: i32) -> u32 {
    0xF940_0000 | (((off / 8) as u32) << 10) | ((rn as u32) << 5) | (rt as u32)
}
#[inline]
pub fn enc_str_x(rt: i32, rn: i32, off: i32) -> u32 {
    0xF900_0000 | (((off / 8) as u32) << 10) | ((rn as u32) << 5) | (rt as u32)
}
#[inline]
pub fn enc_ldur_x(rt: i32, rn: i32, off: i32) -> u32 {
    0xF840_0000 | (((off & 0x1FF) as u32) << 12) | ((rn as u32) << 5) | (rt as u32)
}
#[inline]
pub fn enc_stur_x(rt: i32, rn: i32, off: i32) -> u32 {
    0xF800_0000 | (((off & 0x1FF) as u32) << 12) | ((rn as u32) << 5) | (rt as u32)
}
#[inline]
pub fn enc_ldr_q(rt: i32, rn: i32, off: i32) -> u32 {
    0x3DC0_0000 | (((off / 16) as u32) << 10) | ((rn as u32) << 5) | (rt as u32)
}
#[inline]
pub fn enc_str_q(rt: i32, rn: i32, off: i32) -> u32 {
    0x3D80_0000 | (((off / 16) as u32) << 10) | ((rn as u32) << 5) | (rt as u32)
}
#[inline]
pub fn enc_ldp_x(rt: i32, rt2: i32, rn: i32, off: i32) -> u32 {
    0xA940_0000
        | ((((off / 8) & 0x7F) as u32) << 15)
        | ((rt2 as u32) << 10)
        | ((rn as u32) << 5)
        | (rt as u32)
}
#[inline]
pub fn enc_b(word_off: i64) -> u32 {
    0x1400_0000 | ((word_off as u32) & 0x3FF_FFFF)
}
#[inline]
pub fn enc_bcond(cond: i32, word_off: i64) -> u32 {
    0x5400_0000 | (((word_off as u32) & 0x7_FFFF) << 5) | (cond as u32)
}
#[inline]
pub fn enc_cbz(rt: i32, nz: bool, sf: bool, word_off: i64) -> u32 {
    (if sf { 0xB400_0000 } else { 0x3400_0000 })
        | (if nz { 0x0100_0000 } else { 0 })
        | (((word_off as u32) & 0x7_FFFF) << 5)
        | (rt as u32)
}
#[inline]
pub fn enc_tbz(rt: i32, bit: i32, nz: bool, word_off: i64) -> u32 {
    (if bit >= 32 { 0xB600_0000 } else { 0x3600_0000 })
        | (if nz { 0x0100_0000 } else { 0 })
        | (((bit & 31) as u32) << 19)
        | (((word_off as u32) & 0x3FFF) << 5)
        | (rt as u32)
}
#[inline]
pub fn enc_mrs_nzcv(rt: i32) -> u32 {
    0xD53B_4200 | (rt as u32)
}
#[inline]
pub fn enc_msr_nzcv(rt: i32) -> u32 {
    0xD51B_4200 | (rt as u32)
}

/// Pinned guest->host register map, mirror of C `pin_host`.
/// -1 = lives in dbt_state.
pub fn pin_host(g: i32) -> i32 {
    const TBL: [i8; 31] = [
        23, 24, 25, 26, 27, 28, // guest x0-x5  -> host x23-x28
        0, 1, 2, 3, 4, 5, 6, 7, // guest x6-x13 -> host x0-x7
        -1, -1, -1, -1, -1, // guest x14-x18: state
        -1, -1, -1, -1, -1, // guest x19-x23: state
        -1, -1, -1, -1, -1, // guest x24-x28: state
        29, 30, // guest x29/x30 -> host x29/x30
    ];
    if (0..31).contains(&g) {
        TBL[g as usize] as i32
    } else {
        -1
    }
}

/// Word-buffer emitter, mirror of C `emit` + `ew()`.
#[derive(Default)]
pub struct Emitter {
    pub buf: Vec<u32>,
}

impl Emitter {
    pub fn new() -> Self {
        Self { buf: Vec::new() }
    }
    pub fn with_capacity(words: usize) -> Self {
        Self {
            buf: Vec::with_capacity(words),
        }
    }
    #[inline]
    pub fn ew(&mut self, w: u32) {
        self.buf.push(w);
    }
    pub fn clear(&mut self) {
        self.buf.clear();
    }

    /// Mirror of C `emit_mov_imm64`: movz/movk or movn/movk,
    /// whichever needs fewer chunks.
    pub fn emit_mov_imm64(&mut self, rd: i32, val: u64) {
        let mut nz = 0;
        let mut no = 0;
        for i in 0..4 {
            let c = ((val >> (16 * i)) & 0xFFFF) as u16;
            if c != 0 {
                nz += 1;
            }
            if c != 0xFFFF {
                no += 1;
            }
        }
        if nz == 0 {
            self.ew(0xD280_0000 | (rd as u32)); // movz rd, #0
            return;
        }
        let use_movn = no < nz;
        let mut first = true;
        for i in 0..4 {
            let c = ((val >> (16 * i)) & 0xFFFF) as u16;
            if if use_movn { c == 0xFFFF } else { c == 0 } {
                continue;
            }
            if first {
                let imm = if use_movn { !c } else { c };
                self.ew(
                    (if use_movn { 0x9280_0000 } else { 0xD280_0000 })
                        | ((i as u32) << 21)
                        | ((imm as u32) << 5)
                        | (rd as u32),
                );
                first = false;
            } else {
                self.ew(0xF280_0000 | ((i as u32) << 21) | ((c as u32) << 5) | (rd as u32));
                // movk
            }
        }
    }

    /// Mirror of C `emit_add_imm64`: rd = rn + imm, x15 temp for
    /// large values. rd/rn are host regs, neither is x15.
    pub fn emit_add_imm64(&mut self, rd: i32, rn: i32, imm: i64) {
        if imm == 0 {
            if rd != rn {
                self.ew(enc_mov_reg(rd, rn));
            }
            return;
        }
        let mag: u64 = if imm > 0 {
            imm as u64
        } else {
            (-imm) as u64
        };
        if mag < 4096 {
            self.ew(if imm > 0 {
                enc_add_imm(rd, rn, mag as i32, 0)
            } else {
                enc_sub_imm(rd, rn, mag as i32, 0)
            });
        } else if (mag & 0xFFF) == 0 && mag < (4096u64 << 12) {
            self.ew(if imm > 0 {
                enc_add_imm(rd, rn, (mag >> 12) as i32, 1)
            } else {
                enc_sub_imm(rd, rn, (mag >> 12) as i32, 1)
            });
        } else {
            self.emit_mov_imm64(15, imm as u64);
            self.ew(enc_add_reg(rd, rn, 15));
        }
    }
}

// ---- FFI surface (what a hybrid build would export) ----
// Per-word FFI is intentionally shown to be the wrong granularity;
// see REPORT.md. Batch entry points (translate a whole block) are
// the recommended boundary.

#[no_mangle]
pub extern "C" fn lazydbt_rs_enc_add_imm(rd: i32, rn: i32, imm12: i32, sh: i32) -> u32 {
    enc_add_imm(rd, rn, imm12, sh)
}

#[no_mangle]
pub extern "C" fn lazydbt_rs_pin_host(g: i32) -> i32 {
    pin_host(g)
}

/// Batch: materialise imm64 into caller buffer, return word count.
/// This is the granularity FFI should use.
#[no_mangle]
pub extern "C" fn lazydbt_rs_emit_mov_imm64(
    out: *mut u32,
    cap: usize,
    rd: i32,
    val: u64,
) -> usize {
    let mut e = Emitter::with_capacity(4);
    e.emit_mov_imm64(rd, val);
    let n = e.buf.len().min(cap);
    if !out.is_null() {
        unsafe {
            std::ptr::copy_nonoverlapping(e.buf.as_ptr(), out, n);
        }
    }
    e.buf.len()
}
