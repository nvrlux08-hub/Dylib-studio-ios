#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include <stdio.h>
#include <arm_neon.h>
#include <arm_acle.h>
static uint64_t rng=0x123456789abcdefULL;
static uint64_t rnd(void){rng^=rng<<13;rng^=rng>>7;rng^=rng<<17;return rng;}
/* copy 64B/iter ld1/st1 4 regs, scalar tail */
static void copy_neon(uint8_t*d,const uint8_t*s,size_t n){
  size_t i=0;
  for(;i+64<=n;i+=64){uint8x16x4_t v=vld1q_u8_x4(s+i);vst1q_u8_x4(d+i,v);}
  for(;i<n;i++)d[i]=s[i];
}
static void fill_neon(uint8_t*d,uint64_t pat,size_t n){
  uint8x16_t v=vreinterpretq_u8_u64(vdupq_n_u64(pat));size_t i=0;
  for(;i+64<=n;i+=64){vst1q_u8(d+i,v);vst1q_u8(d+i+16,v);vst1q_u8(d+i+32,v);vst1q_u8(d+i+48,v);}
  for(;i<n;i++)d[i]=((uint8_t*)&pat)[i&7];
}
static void matmul_neon(int32_t*c,const int32_t*b,int32_t a,size_t n){
  int32x4_t va=vdupq_n_s32(a);size_t j=0;
  for(;j+8<=n;j+=8){
    int32x4_t c0=vld1q_s32(c+j),c1=vld1q_s32(c+j+4);
    c0=vmlaq_s32(c0,va,vld1q_s32(b+j));c1=vmlaq_s32(c1,va,vld1q_s32(b+j+4));
    vst1q_s32(c+j,c0);vst1q_s32(c+j+4,c1);}
  for(;j<n;j++)c[j]+=a*b[j];
}
static uint32_t table[256];
static uint32_t crc_table(uint32_t crc,const uint8_t*p,size_t n){
  for(size_t i=0;i<n;i++)crc=table[(crc^p[i])&0xff]^(crc>>8);return crc;}
static uint32_t crc_hw_b(uint32_t crc,const uint8_t*p,size_t n){
  for(size_t i=0;i<n;i++)crc=__crc32b(crc,p[i]);return crc;}
static uint32_t crc_hw_x(uint32_t crc,const uint8_t*p,size_t n){
  size_t i=0;for(;i+8<=n;i+=8){uint64_t v;memcpy(&v,p+i,8);crc=__crc32d(crc,v);}
  for(;i<n;i++)crc=__crc32b(crc,p[i]);return crc;}
/* bench-shaped: crc32b + FNV serial, unrolled x4 load */
static void crc_fnv(uint32_t*crcp,uint64_t*fnvp,const uint8_t*p,size_t n){
  uint32_t crc=*crcp;uint64_t fnv=*fnvp;size_t i=0;
  for(;i+4<=n;i+=4){uint32_t w;memcpy(&w,p+i,4);
    for(int k=0;k<4;k++){uint8_t byte=w>>(8*k);crc=__crc32b(crc,byte);fnv=(fnv^byte)*0x100000001b3ULL;}}
  for(;i<n;i++){crc=__crc32b(crc,p[i]);fnv=(fnv^p[i])*0x100000001b3ULL;}
  *crcp=crc;*fnvp=fnv;}
int main(void){
  static uint8_t src[8192],d1[8192],d2[8192];
  for(int i=0;i<8192;i++)src[i]=rnd();
  int fails=0;
  for(size_t n=0;n<=1024;n+=1){ /* all tails */
    memset(d1,0xEE,sizeof d1);memset(d2,0xEE,sizeof d2);
    memcpy(d1,src,n);copy_neon(d2,src,n);
    if(memcmp(d1,d2,sizeof d1)){printf("copy fail n=%zu\n",n);fails++;break;}
    uint64_t pat=rnd();memset(d1,0xEE,sizeof d1);memset(d2,0xEE,sizeof d2);
    for(size_t i=0;i<n;i++)d1[i]=((uint8_t*)&pat)[i&7];
    fill_neon(d2,pat,n);
    if(memcmp(d1,d2,sizeof d1)){printf("fill fail n=%zu\n",n);fails++;break;}
  }
  /* unaligned offsets */
  for(int off=0;off<16;off++)for(size_t n=0;n<=300;n+=7){
    memset(d1,0xEE,sizeof d1);memset(d2,0xEE,sizeof d2);
    memcpy(d1+off,src+((off*3)&15),n);copy_neon(d2+off,src+((off*3)&15),n);
    if(memcmp(d1,d2,sizeof d1)){printf("copy unaligned fail off=%d n=%zu\n",off,n);fails++;}
  }
  static int32_t B[512],C1[512],C2[512];
  for(int t=0;t<200;t++){
    for(int i=0;i<512;i++){B[i]=(int32_t)rnd();C1[i]=C2[i]=(int32_t)rnd();}
    int32_t a=(int32_t)rnd();size_t n=rnd()%513;
    for(size_t j=0;j<n;j++)C1[j]+=a*B[j];
    matmul_neon(C2,B,a,n);
    if(memcmp(C1,C2,sizeof C1)){printf("matmul fail t=%d n=%zu\n",t,n);fails++;break;}
  }
  for(uint32_t i=0;i<256;i++){uint32_t c=i;for(int k=0;k<8;k++)c=(c&1)?0xEDB88320u^(c>>1):c>>1;table[i]=c;}
  for(int t=0;t<200;t++){
    size_t n=rnd()%4097;uint32_t init=(uint32_t)rnd();
    uint32_t a=crc_table(init,src,n),b=crc_hw_b(init,src,n),c=crc_hw_x(init,src,n);
    if(a!=b||a!=c){printf("crc fail t=%d n=%zu %08x %08x %08x\n",t,n,a,b,c);fails++;break;}
    uint32_t crc1=init,crc2=init;uint64_t f1=0xcbf29ce484222325ULL,f2=f1;
    for(size_t i=0;i<n;i++){crc1=table[(crc1^src[i])&0xff]^(crc1>>8);f1=(f1^src[i])*0x100000001b3ULL;}
    crc_fnv(&crc2,&f2,src,n);
    if(crc1!=crc2||f1!=f2){printf("crc+fnv fail t=%d n=%zu\n",t,n);fails++;break;}
  }
  printf(fails?"FAIL %d\n":"ALL PASS copy/fill tails 0..1024, unaligned, matmul 200, crc table=crc32b=crc32x 200, crc+fnv 200\n",fails);
  return fails!=0;
}
