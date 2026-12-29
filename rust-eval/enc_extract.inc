static uint32_t set_field(uint32_t w, int hi, int lo, int val) {
    uint32_t mask = ((1u << (hi - lo + 1)) - 1) << lo;
    return (w & ~mask) | ((uint32_t)val << lo);
}

/* ---- host instruction constructors (verified vs assembler probes) ---- */
static uint32_t enc_mov_reg(int rd, int rm) { /* orr rd, xzr, rm */
    return 0xAA0003E0u | (rm << 16) | rd;
}
static uint32_t enc_add_imm(int rd, int rn, int imm12, int sh) {
    return 0x91000000u | (sh << 22) | (imm12 << 10) | (rn << 5) | rd;
}
static uint32_t enc_sub_imm(int rd, int rn, int imm12, int sh) {
    return 0xD1000000u | (sh << 22) | (imm12 << 10) | (rn << 5) | rd;
}
static uint32_t enc_add_reg(int rd, int rn, int rm) {
    return 0x8B000000u | (rm << 16) | (rn << 5) | rd;
}
static uint32_t enc_sub_reg(int rd, int rn, int rm) {
    return 0xCB000000u | (rm << 16) | (rn << 5) | rd;
}
static uint32_t enc_cmp_reg(int rn, int rm) { /* subs xzr, rn, rm */
    return 0xEB00001Fu | (rm << 16) | (rn << 5);
}
static uint32_t enc_ldr_x(int rt, int rn, int off) {
    return 0xF9400000u | ((off / 8) << 10) | (rn << 5) | rt;
}
static uint32_t enc_str_x(int rt, int rn, int off) {
    return 0xF9000000u | ((off / 8) << 10) | (rn << 5) | rt;
}
static uint32_t enc_ldur_x(int rt, int rn, int off) { /* imm9 signed */
    return 0xF8400000u | ((off & 0x1FF) << 12) | (rn << 5) | rt;
}
static uint32_t enc_stur_x(int rt, int rn, int off) {
    return 0xF8000000u | ((off & 0x1FF) << 12) | (rn << 5) | rt;
}
static uint32_t enc_ldr_q(int rt, int rn, int off) {
    return 0x3DC00000u | ((off / 16) << 10) | (rn << 5) | rt;
}
static uint32_t enc_str_q(int rt, int rn, int off) {
    return 0x3D800000u | ((off / 16) << 10) | (rn << 5) | rt;
}
static uint32_t enc_ldp_x(int rt, int rt2, int rn, int off) {
    return 0xA9400000u | (((off / 8) & 0x7F) << 15) | (rt2 << 10) |
           (rn << 5) | rt;
}
static uint32_t enc_b(int64_t word_off) {
    return 0x14000000u | ((uint32_t)word_off & 0x3FFFFFFu);
}
static uint32_t enc_bcond(int cond, int64_t word_off) {
    return 0x54000000u | (((uint32_t)word_off & 0x7FFFFu) << 5) | cond;
}
static uint32_t enc_cbz(int rt, bool nz, bool sf, int64_t word_off) {
    return (sf ? 0xB4000000u : 0x34000000u) | (nz ? 0x01000000u : 0) |
           (((uint32_t)word_off & 0x7FFFFu) << 5) | rt;
}
static uint32_t enc_tbz(int rt, int bit, bool nz, int64_t word_off) {
    return (bit >= 32 ? 0xB6000000u : 0x36000000u) | (nz ? 0x01000000u : 0) |
           ((bit & 31) << 19) | (((uint32_t)word_off & 0x3FFFu) << 5) | rt;
}
static uint32_t enc_mrs_nzcv(int rt) { return 0xD53B4200u | rt; }
static uint32_t enc_msr_nzcv(int rt) { return 0xD51B4200u | rt; }
