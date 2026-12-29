//! Parity tests vs C reference vectors.
//! Generate vectors first:  make vectors   (writes tests/vectors.txt
//! from the actual C enc_* source extracted from ../src/dbt_emit.c)

use lazydbt_emit::*;

fn check(line: &str) {
    let p: Vec<&str> = line.split_whitespace().collect();
    let word = |s: &str| u32::from_str_radix(s, 16).unwrap();
    let i = |s: &str| s.parse::<i32>().unwrap();
    match p[0] {
        "mov_reg" => assert_eq!(enc_mov_reg(i(p[1]), i(p[2])), word(p[3]), "{line}"),
        "add_reg" => assert_eq!(enc_add_reg(i(p[1]), i(p[2]), i(p[3])), word(p[4]), "{line}"),
        "sub_reg" => assert_eq!(enc_sub_reg(i(p[1]), i(p[2]), i(p[3])), word(p[4]), "{line}"),
        "cmp_reg" => assert_eq!(enc_cmp_reg(i(p[1]), i(p[2])), word(p[3]), "{line}"),
        "add_imm" => assert_eq!(enc_add_imm(i(p[1]), i(p[2]), i(p[3]), i(p[4])), word(p[5]), "{line}"),
        "sub_imm" => assert_eq!(enc_sub_imm(i(p[1]), i(p[2]), i(p[3]), i(p[4])), word(p[5]), "{line}"),
        "ldr_x" => assert_eq!(enc_ldr_x(i(p[1]), i(p[2]), i(p[3])), word(p[4]), "{line}"),
        "str_x" => assert_eq!(enc_str_x(i(p[1]), i(p[2]), i(p[3])), word(p[4]), "{line}"),
        "ldr_q" => assert_eq!(enc_ldr_q(i(p[1]), i(p[2]), i(p[3])), word(p[4]), "{line}"),
        "str_q" => assert_eq!(enc_str_q(i(p[1]), i(p[2]), i(p[3])), word(p[4]), "{line}"),
        "ldur_x" => assert_eq!(enc_ldur_x(i(p[1]), i(p[2]), i(p[3])), word(p[4]), "{line}"),
        "stur_x" => assert_eq!(enc_stur_x(i(p[1]), i(p[2]), i(p[3])), word(p[4]), "{line}"),
        "ldp_x" => assert_eq!(enc_ldp_x(i(p[1]), i(p[2]), i(p[3]), i(p[4])), word(p[5]), "{line}"),
        "b" => assert_eq!(enc_b(p[1].parse().unwrap()), word(p[2]), "{line}"),
        "bcond" => assert_eq!(enc_bcond(i(p[1]), p[2].parse().unwrap()), word(p[3]), "{line}"),
        "cbz" => assert_eq!(
            enc_cbz(i(p[1]), i(p[2]) != 0, i(p[3]) != 0, p[4].parse().unwrap()),
            word(p[5]),
            "{line}"
        ),
        "tbz" => assert_eq!(
            enc_tbz(i(p[1]), i(p[2]), i(p[3]) != 0, p[4].parse().unwrap()),
            word(p[5]),
            "{line}"
        ),
        "mrs_nzcv" => assert_eq!(enc_mrs_nzcv(i(p[1])), word(p[2]), "{line}"),
        "msr_nzcv" => assert_eq!(enc_msr_nzcv(i(p[1])), word(p[2]), "{line}"),
        "pin_host" => assert_eq!(pin_host(i(p[1])), i(p[2]), "{line}"),
        "set_field" => assert_eq!(
            set_field(word(p[1]), i(p[2]), i(p[3]), i(p[4])),
            word(p[5]),
            "{line}"
        ),
        "mov_imm64" => {
            let mut e = Emitter::new();
            e.emit_mov_imm64(i(p[1]), p[2].parse().unwrap());
            let want: Vec<u32> = p[3..].iter().map(|s| word(s)).collect();
            assert_eq!(e.buf, want, "{line}");
        }
        "add_imm64" => {
            let mut e = Emitter::new();
            e.emit_add_imm64(i(p[1]), i(p[2]), p[3].parse().unwrap());
            let want: Vec<u32> = p[4..].iter().map(|s| word(s)).collect();
            assert_eq!(e.buf, want, "{line}");
        }
        other => panic!("unknown vector kind {other}: {line}"),
    }
}

#[test]
fn parity_with_c_reference() {
    let text = std::fs::read_to_string(concat!(env!("CARGO_MANIFEST_DIR"), "/tests/vectors.txt"))
        .expect("run `make vectors` first");
    let mut n = 0;
    for line in text.lines() {
        if line.trim().is_empty() {
            continue;
        }
        check(line);
        n += 1;
    }
    assert!(n > 900, "suspiciously few vectors: {n}");
    println!("parity vectors checked: {n}");
}
