/* Standalone PIC prototype: encoding + patching + state-machine logic.
 * Host-runnable (x86_64/aarch64); does NOT execute generated AArch64.
 * Validates: stub word encodings/offsets, rw-alias patch order model,
 * arm/replace/demote policy on fib-like and alternating traces. */
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <assert.h>

static uint32_t enc_b(int32_t off_words){ return 0x14000000u | ((uint32_t)off_words & 0x3FFFFFFu); }
static uint32_t enc_cbz64(int rt,int32_t off){ return 0xB4000000u | (((uint32_t)off & 0x7FFFFu)<<5) | (uint32_t)rt; }
static uint32_t enc_ldr_lit(int rt,int32_t off){ return 0x58000000u | (((uint32_t)off & 0x7FFFFu)<<5) | (uint32_t)rt; }
static uint32_t enc_eor_reg(int rd,int rn,int rm){ return 0xCA000000u | ((uint32_t)rm<<16) | ((uint32_t)rn<<5) | (uint32_t)rd; }
static uint32_t enc_sub_imm(int rd,int rn,int imm){ return 0xD1000000u | ((uint32_t)imm<<10) | ((uint32_t)rn<<5) | (uint32_t)rd; }

/* Stub layout (word indices), EL0, target in Rt (ret: x30):
 *  0 cbz x8, 3          ; infinite budget -> check
 *  1 sub x8,x8,#1
 *  2 cbnz x8, 3         ; encoded below as cbz with sf+op bits
 *  3 b budget_exit      ; cold, out of line in real layout
 *  4 ldr x15,[pc,#lit]  ; check entry (patchable: demote -> b icache)
 *  5 eor x15,x15,Rt
 *  6 cbz x15, 8         ; hit
 *  7 b miss_dispatcher  ; cold
 *  8 b target_block     ; hit branch (patchable)
 *  9 nop (align)
 * 10..11 .quad cached_target_pc (literal, never executed)
 * Hit path executed words: infinite 0,4,5,6,8 = 5; finite 0,1,2,4,5,6,8 = 7.
 * Optional msr nzcv,x17 before word0 when host NZCV invalid: +1. */
enum { W_BUDGET_CBZ=0,W_SUB=1,W_BUDGET_CBNZ=2,W_BUDGET_B=3,W_CHECK=4,
       W_EOR=5,W_CBZ_HIT=6,W_MISS_B=7,W_HIT_B=8,W_NOP=9,W_LIT=10 };
static void build_stub(uint32_t w[12], int rt){
    w[W_BUDGET_CBZ]=enc_cbz64(8,4);
    w[W_SUB]=enc_sub_imm(8,8,1);
    w[W_BUDGET_CBNZ]=0xB5000000u | (2u<<5) | 8u; /* cbnz x8,+2 -> check */
    w[W_BUDGET_B]=enc_b(100);      /* cold stub placeholder offset */
    w[W_CHECK]=enc_ldr_lit(15,W_LIT-W_CHECK);
    w[W_EOR]=enc_eor_reg(15,15,rt);
    w[W_CBZ_HIT]=enc_cbz64(15,W_HIT_B-W_CBZ_HIT);
    w[W_MISS_B]=enc_b(200);        /* cold miss placeholder offset */
    w[W_HIT_B]=enc_b(300);         /* unarmed: would be b miss in real code */
    w[W_NOP]=0xD503201Fu;
    w[W_LIT]=0xFFFFFFFFu; w[W_LIT+1]=0xFFFFFFFFu; /* sentinel ~0 */
}
/* Patch through a writable alias: rx[] is execute view, rw[] alias.
 * Order: hit-branch -> miss first, flush, literal, flush, hit-branch
 * -> target, flush. Modelled as memcpy sync points. */
static void patch_arm(uint32_t rx[12],uint32_t rw[12],uint64_t target_pc,int32_t hit_off){
    rw[W_HIT_B]=enc_b(200); memcpy(rx,rw,48);            /* safe state */
    rw[W_LIT]=(uint32_t)target_pc; rw[W_LIT+1]=(uint32_t)(target_pc>>32);
    memcpy(rx,rw,48);
    rw[W_HIT_B]=enc_b(hit_off); memcpy(rx,rw,48);
}
static void patch_disarm(uint32_t rx[12],uint32_t rw[12]){
    rw[W_HIT_B]=enc_b(200); memcpy(rx,rw,48);
    rw[W_LIT]=0xFFFFFFFFu; rw[W_LIT+1]=0xFFFFFFFFu; memcpy(rx,rw,48);
}
static void patch_demote(uint32_t rx[12],uint32_t rw[12]){
    /* check entry becomes b icache_check_only (budget already counted) */
    rw[W_CHECK]=enc_b(400); memcpy(rx,rw,48);
}

/* Policy state machine (recommended): mono + replace-on-rare-miss,
 * demote only on rapid alternating misses. Dispatcher sees misses
 * only; hits are invisible, so rarity is judged by miss timing /
 * dispatcher-entry delta supplied by caller. */
typedef enum { PIC_UNARMED, PIC_ARMED, PIC_DEMOTED } pic_state;
typedef struct { pic_state st; uint64_t target; unsigned rapid_misses;
                 uint64_t last_miss_ns; } pic;
typedef enum { ACT_ARM, ACT_REPLACE, ACT_DEMOTE, ACT_ICACHE } pic_action;
static pic_action pic_on_miss(pic*p,uint64_t target,uint64_t now_ns){
    if(p->st==PIC_DEMOTED) return ACT_ICACHE;
    if(p->st==PIC_UNARMED){p->st=PIC_ARMED;p->target=target;p->last_miss_ns=now_ns;return ACT_ARM;}
    if(target==p->target) return ACT_ARM; /* rearm after SMC invalidation */
    /* distinct target */
    uint64_t dt = now_ns - p->last_miss_ns;
    p->last_miss_ns = now_ns;
    if(dt < 50000){ /* <50us since last miss: alternating/polymorphic */
        if(++p->rapid_misses >= 4){p->st=PIC_DEMOTED;return ACT_DEMOTE;}
    } else p->rapid_misses = 0;
    p->target = target; return ACT_REPLACE;
}
static void pic_on_target_invalidated(pic*p){ if(p->st==PIC_ARMED) p->st=PIC_UNARMED; /* keep target for same-PC rearm check */ }

int main(void){
    uint32_t rx[12],rw[12]; build_stub(rw,30); memcpy(rx,rw,48);
    for(int i=0;i<12;i++) printf("w%-2d %08x\n",i,rx[i]);
    assert(rx[W_BUDGET_CBZ]==0xB4000088u); /* cbz x8,+4 */
    assert(rx[W_CHECK]==0x580000CFu);      /* ldr x15,[pc,#24] -> lit */
    assert(rx[W_EOR]==0xCA1E01EFu);        /* eor x15,x15,x30 */
    assert(rx[W_CBZ_HIT]==0xB400004Fu);    /* cbz x15,+2 */
    patch_arm(rx,rw,0x340,1234);
    uint64_t lit=(uint64_t)rx[W_LIT]|((uint64_t)rx[W_LIT+1]<<32);
    assert(lit==0x340); assert(rx[W_HIT_B]==enc_b(1234));
    patch_disarm(rx,rw); assert(rx[W_LIT]==0xFFFFFFFFu);
    patch_demote(rx,rw); assert(rx[W_CHECK]==enc_b(400));
    /* fib trace: 2,692,536 internal rets to A, 1 top ret to B, x24.
     * Hits invisible; misses: first A, then B each rep, then A again. */
    pic p={0}; uint64_t t=0; unsigned arms=0,repl=0,dem=0;
    for(int rep=0;rep<24;rep++){
        pic_action a=pic_on_miss(&p,0x340,t); arms+=a==ACT_ARM; repl+=a==ACT_REPLACE; dem+=a==ACT_DEMOTE;
        t+=6000000; /* ~6ms per fib(30) rep at build-6 speed */
        a=pic_on_miss(&p,0x2d0,t); repl+=a==ACT_REPLACE; dem+=a==ACT_DEMOTE;
        t+=1000;
    }
    printf("fib policy: arms=%u replaces=%u demotes=%u state=%d\n",arms,repl,dem,p.st);
    assert(dem==0 && p.st==PIC_ARMED);
    /* alternating A/B every 2us: must demote */
    pic q={0}; t=0; dem=0;
    for(int i=0;i<20;i++){ pic_action a=pic_on_miss(&q,(i&1)?0x200:0x100,t); dem+=a==ACT_DEMOTE; t+=2000; }
    printf("alternating policy: demotes=%u state=%d\n",dem,q.st);
    assert(dem==1 && q.st==PIC_DEMOTED);
    /* SMC: invalidate armed target, same PC rearms without demote */
    pic r={0}; pic_on_miss(&r,0x340,0); pic_on_target_invalidated(&r);
    assert(pic_on_miss(&r,0x340,1000)==ACT_ARM && r.st==PIC_ARMED);
    puts("PIC PROTO PASS");
    return 0;
}
