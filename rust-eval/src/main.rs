//! Emission throughput bench — identical workload to c_ref bench.
//! Host x86_64 numbers only; see REPORT.md for interpretation.

use lazydbt_emit::*;
use std::time::Instant;

fn main() {
    let iters: i32 = 20_000_000;
    let mut ring = vec![0u32; 1 << 16];
    let mut sum: u64 = 0;
    let mut e = Emitter::with_capacity(8);
    let t0 = Instant::now();
    for i in 0..iters {
        e.clear();
        e.emit_mov_imm64(9, 0x1_1640_0000u64 + i as u64);
        e.ew(enc_add_imm(10, 20, i & 0xFFF, 0));
        e.ew(enc_ldr_x(11, 19, (i & 0x3F) * 8));
        e.ew(enc_str_x(11, 19, (i & 0x3F) * 8));
        e.ew(enc_bcond(1, -3));
        for (j, &w) in e.buf.iter().enumerate() {
            ring[((i as usize) * 8 + j) & 0xFFFF] = w;
            sum += w as u64;
        }
    }
    let dt = t0.elapsed().as_secs_f64();
    println!(
        "rust bench: {} iters, {:.3} s, {:.1} Mblock/s, checksum {} ring0 {:08x}",
        iters,
        dt,
        iters as f64 / dt / 1e6,
        sum,
        ring[0]
    );

    // FFI granularity check: per-word extern "C" call cost vs direct.
    let t0 = Instant::now();
    let mut s: u64 = 0;
    for i in 0..iters {
        s += lazydbt_rs_enc_add_imm(10, 20, i & 0xFFF, 0) as u64;
    }
    let dt = t0.elapsed().as_secs_f64();
    println!(
        "rust ffi-per-word: {} calls, {:.3} s, {:.2} ns/call, sum {}",
        iters,
        dt,
        dt * 1e9 / iters as f64,
        s
    );
}
