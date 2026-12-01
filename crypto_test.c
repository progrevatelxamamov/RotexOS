/* Standalone verification of wn821n crypto against FIPS/RFC test vectors. */
#include <stdio.h>
#include <string.h>
#include <stdint.h>

static void wn_memset(void *s, int c, size_t n) { unsigned char *p = s; while (n--) *p++ = (unsigned char)c; }
static void wn_memcpy(void *d, const void *s, size_t n) { unsigned char *dp=d,*sp=(unsigned char*)s; while(n--) *dp++=*sp++; }
static int  wn_memcmp(const void *a, const void *b, size_t n) { const unsigned char *x=a,*y=b; while(n--){ if(*x!=*y) return *x-*y; x++; y++; } return 0; }

static uint32_t wn_rd32le(const uint8_t *p){ return (uint32_t)p[0]|((uint32_t)p[1]<<8)|((uint32_t)p[2]<<16)|((uint32_t)p[3]<<24); }
static void wn_wr32le(uint8_t *p, uint32_t v){ p[0]=(uint8_t)v; p[1]=(uint8_t)(v>>8); p[2]=(uint8_t)(v>>16); p[3]=(uint8_t)(v>>24); }
static uint32_t wn_rd32be(const uint8_t *p){ return ((uint32_t)p[0]<<24)|((uint32_t)p[1]<<16)|((uint32_t)p[2]<<8)|p[3]; }
static void wn_wr32be(uint8_t *p, uint32_t v){ p[0]=(uint8_t)(v>>24); p[1]=(uint8_t)(v>>16); p[2]=(uint8_t)(v>>8); p[3]=(uint8_t)v; }

/* ===== MD5 ===== */
struct wn_md5_ctx { uint32_t a,b,c,d; uint64_t len; uint8_t buf[64]; };
static const uint32_t wn_md5_k[64] = {
 0xd76aa478,0xe8c7b756,0x242070db,0xc1bdceee,0xf57c0faf,0x4787c62a,0xa8304613,0xfd469501,
 0x698098d8,0x8b44f7af,0xffff5bb1,0x895cd7be,0x6b901122,0xfd987193,0xa679438e,0x49b40821,
 0xf61e2562,0xc040b340,0x265e5a51,0xe9b6c7aa,0xd62f105d,0x02441453,0xd8a1e681,0xe7d3fbc8,
 0x21e1cde6,0xc33707d6,0xf4d50d87,0x455a14ed,0xa9e3e905,0xfcefa3f8,0x676f02d9,0x8d2a4c8a,
 0xfffa3942,0x8771f681,0x6d9d6122,0xfde5380c,0xa4beea44,0x4bdecfa9,0xf6bb4b60,0xbebfbc70,
 0x289b7ec6,0xeaa127fa,0xd4ef3085,0x04881d05,0xd9d4d039,0xe6db99e5,0x1fa27cf8,0xc4ac5665,
 0xf4292244,0x432aff97,0xab9423a7,0xfc93a039,0x655b59c3,0x8f0ccc92,0xffeff47d,0x85845dd1,
 0x6fa87e4f,0xfe2ce6e0,0xa3014314,0x4e0811a1,0xf7537e82,0xbd3af235,0x2ad7d2bb,0xeb86d391 };
static const uint8_t wn_md5_s[64] = {
 7,12,17,22, 7,12,17,22, 7,12,17,22, 7,12,17,22,
 5,9,14,20, 5,9,14,20, 5,9,14,20, 5,9,14,20,
 4,11,16,23, 4,11,16,23, 4,11,16,23, 4,11,16,23,
 6,10,15,21, 6,10,15,21, 6,10,15,21, 6,10,15,21 };
static void wn_md5_block(struct wn_md5_ctx *c, const uint8_t *p) {
    uint32_t M[16]; for (int i=0;i<16;i++) M[i]=wn_rd32le(p+i*4);
    uint32_t a=c->a,b=c->b,cc=c->c,d=c->d;
    for (int i=0;i<64;i++) {
        uint32_t f; int g;
        if (i<16){ f=(b&cc)|(~b&d); g=i; }
        else if (i<32){ f=(d&b)|(~d&cc); g=(5*i+1)&15; }
        else if (i<48){ f=b^cc^d; g=(3*i+5)&15; }
        else { f=cc^(b|~d); g=(7*i)&15; }
        uint32_t v = a+f+wn_md5_k[i]+M[g];
        int s = wn_md5_s[i];
        uint32_t tmp=d; d=cc; cc=b;
        b=b+((v<<s)|(v>>(32-s)));
        a=tmp;
    }
    c->a+=a; c->b+=b; c->c+=cc; c->d+=d;
}
static void wn_md5(const uint8_t *data, size_t len, uint8_t out[16]) {
    struct wn_md5_ctx c = {0x67452301,0xefcdab89,0x98badcfe,0x10325476,0,{0}};
    size_t full = len >> 6;
    for (size_t i=0;i<full;i++) wn_md5_block(&c, data+i*64);
    uint8_t tail[128]; size_t rem = len & 63;
    wn_memcpy(tail, data+full*64, rem);
    tail[rem]=0x80;
    size_t tail_len = (rem < 56) ? 64 : 128;
    wn_memset(tail+rem+1, 0, tail_len-rem-1);
    c.len = (uint64_t)len * 8;
    wn_wr32le(tail+tail_len-8, (uint32_t)(c.len & 0xFFFFFFFF));
    wn_wr32le(tail+tail_len-4, (uint32_t)(c.len >> 32));
    for (size_t i=0;i<tail_len;i+=64) wn_md5_block(&c, tail+i);
    wn_wr32le(out, c.a); wn_wr32le(out+4, c.b); wn_wr32le(out+8, c.c); wn_wr32le(out+12, c.d);
}

/* ===== SHA-1 ===== */
struct wn_sha1_ctx { uint32_t h[5]; uint64_t len; uint8_t buf[64]; size_t buflen; };
static void wn_sha1_block(struct wn_sha1_ctx *c, const uint8_t *p) {
    uint32_t w[80];
    for (int i=0;i<16;i++) w[i]=wn_rd32be(p+i*4);
    for (int i=16;i<80;i++) w[i]=(w[i-3]^w[i-8]^w[i-14]^w[i-16])<<1 | ((w[i-3]^w[i-8]^w[i-14]^w[i-16])>>31);
    uint32_t a=c->h[0],b=c->h[1],cc=c->h[2],d=c->h[3],e=c->h[4];
    for (int i=0;i<80;i++) {
        uint32_t f,k;
        if (i<20){ f=(b&cc)|(~b&d); k=0x5A827999; }
        else if (i<40){ f=b^cc^d; k=0x6ED9EBA1; }
        else if (i<60){ f=(b&cc)|(b&d)|(cc&d); k=0x8F1BBCDC; }
        else { f=b^cc^d; k=0xCA62C1D6; }
        uint32_t tmp=((a<<5)|(a>>27))+f+e+k+w[i];
        e=d; d=cc; cc=(b<<30)|(b>>2); b=a; a=tmp;
    }
    c->h[0]+=a; c->h[1]+=b; c->h[2]+=cc; c->h[3]+=d; c->h[4]+=e;
}
static void wn_sha1(const uint8_t *data, size_t len, uint8_t out[20]) {
    struct wn_sha1_ctx c = {{0x67452301,0xEFCDAB89,0x98BADCFE,0x10325476,0xC3D2E1F0},0,{0},0};
    size_t i=0;
    while (len-i >= 64) { wn_sha1_block(&c, data+i); i+=64; }
    uint8_t tail[128]; size_t rem = len-i;
    wn_memcpy(tail, data+i, rem);
    tail[rem]=0x80;
    size_t tlen = (rem < 56) ? 64 : 128;
    if (tlen==128) { wn_memset(tail+64,0,64); wn_sha1_block(&c, tail); wn_memset(tail,0,64); }
    else wn_memset(tail+rem+1,0,64-rem-1);
    c.len = (uint64_t)len*8;
    wn_wr32be(tail+56, (uint32_t)(c.len>>32));
    wn_wr32be(tail+60, (uint32_t)(c.len & 0xFFFFFFFF));
    wn_sha1_block(&c, tail);
    for (int k=0;k<5;k++) wn_wr32be(out+k*4, c.h[k]);
}

/* ===== SHA-256 ===== */
struct wn_sha256_ctx { uint32_t h[8]; uint64_t len; uint8_t buf[64]; size_t buflen; };
static const uint32_t wn_sha256_k[64] = {
0x428a2f98,0x71374491,0xb5c0fbcf,0xe9b5dba5,0x3956c25b,0x59f111f1,0x923f82a4,0xab1c5ed5,
0xd807aa98,0x12835b01,0x243185be,0x550c7dc3,0x72be5d74,0x80deb1fe,0x9bdc06a7,0xc19bf174,
0xe49b69c1,0xefbe4786,0x0fc19dc6,0x240ca1cc,0x2de92c6f,0x4a7484aa,0x5cb0a9dc,0x76f988da,
0x983e5152,0xa831c66d,0xb00327c8,0xbf597fc7,0xc6e00bf3,0xd5a79147,0x06ca6351,0x14292967,
0x27b70a85,0x2e1b2138,0x4d2c6dfc,0x53380d13,0x650a7354,0x766a0abb,0x81c2c92e,0x92722c85,
0xa2bfe8a1,0xa81a664b,0xc24b8b70,0xc76c51a3,0xd192e819,0xd6990624,0xf40e3585,0x106aa070,
0x19a4c116,0x1e376c08,0x2748774c,0x34b0bcb5,0x391c0cb3,0x4ed8aa4a,0x5b9cca4f,0x682e6ff3,
0x748f82ee,0x78a5636f,0x84c87814,0x8cc70208,0x90befffa,0xa4506ceb,0xbef9a3f7,0xc67178f2 };
static void wn_sha256_block(struct wn_sha256_ctx *c, const uint8_t *p) {
    uint32_t w[64];
    for (int i=0;i<16;i++) w[i]=wn_rd32be(p+i*4);
    for (int i=16;i<64;i++){ uint32_t s0=(w[i-15]>>7|w[i-15]<<25)^(w[i-15]>>18|w[i-15]<<14)^(w[i-15]>>3);
        uint32_t s1=(w[i-2]>>17|w[i-2]<<15)^(w[i-2]>>19|w[i-2]<<13)^(w[i-2]>>10);
        w[i]=w[i-16]+s0+w[i-7]+s1; }
    uint32_t a=c->h[0],b=c->h[1],cc=c->h[2],d=c->h[3],e=c->h[4],f=c->h[5],g=c->h[6],h=c->h[7],t1,t2;
    for (int i=0;i<64;i++) {
        uint32_t S1=(e>>6|e<<26)^(e>>11|e<<21)^(e>>25|e<<7);
        uint32_t ch=(e&f)^(~e&g);
        t1=h+S1+ch+wn_sha256_k[i]+w[i];
        uint32_t S0=(a>>2|a<<30)^(a>>13|a<<19)^(a>>22|a<<10);
        uint32_t maj=(a&b)^(a&cc)^(b&cc);
        t2=S0+maj;
        h=g; g=f; f=e; e=d+t1; d=cc; cc=b; b=a; a=t1+t2;
    }
    c->h[0]+=a;c->h[1]+=b;c->h[2]+=cc;c->h[3]+=d;c->h[4]+=e;c->h[5]+=f;c->h[6]+=g;c->h[7]+=h;
}
static void wn_sha256(const uint8_t *data, size_t len, uint8_t out[32]) {
    struct wn_sha256_ctx c = {{0x6a09e667,0xbb67ae85,0x3c6ef372,0xa54ff53a,0x510e527f,0x9b05688c,0x1f83d9ab,0x5be0cd19},0,{0},0};
    size_t i=0;
    while (len-i >= 64) { wn_sha256_block(&c, data+i); i+=64; }
    uint8_t tail[128]; size_t rem=len-i;
    wn_memcpy(tail, data+i, rem);
    tail[rem]=0x80;
    if (rem < 56) { wn_memset(tail+rem+1,0,64-rem-1); }
    else { wn_memset(tail+rem+1,0,128-rem-1); wn_sha256_block(&c, tail); wn_memset(tail,0,64); }
    uint64_t bits=(uint64_t)len*8;
    wn_wr32be(tail+56,(uint32_t)(bits>>32));
    wn_wr32be(tail+60,(uint32_t)(bits & 0xFFFFFFFF));
    wn_sha256_block(&c, tail);
    for (int k=0;k<8;k++) wn_wr32be(out+k*4, c.h[k]);
}

/* ===== HMAC / PBKDF2 ===== */
enum wn_hash { WN_H_MD5=0, WN_H_SHA1=1, WN_H_SHA256=2 };
static int wn_hash_len(enum wn_hash h){ return h==WN_H_MD5?16:(h==WN_H_SHA1?20:32); }
static void wn_hash_one(enum wn_hash h, const uint8_t *d, size_t n, uint8_t *out) {
    if (h==WN_H_MD5) wn_md5(d,n,out);
    else if (h==WN_H_SHA1) wn_sha1(d,n,out);
    else wn_sha256(d,n,out);
}
static void wn_hmac(enum wn_hash h, const uint8_t *key, size_t klen,
                    const uint8_t *data, size_t dlen, uint8_t *out) {
    uint8_t k[64]; uint8_t ipad[64], opad[64];
    wn_memset(k,0,sizeof(k));
    if (klen > 64) { uint8_t t[32]; wn_hash_one(h,key,klen,t); wn_memcpy(k,t,wn_hash_len(h)); }
    else wn_memcpy(k,key,klen);
    for (int i=0;i<64;i++){ ipad[i]=k[i]^0x36; opad[i]=k[i]^0x5c; }
    uint8_t inner[64+32];
    wn_memcpy(inner, ipad, 64);
    wn_memcpy(inner+64, data, dlen);
    uint8_t ih[32]; wn_hash_one(h, inner, 64+dlen, ih);
    uint8_t oh[64+32];
    wn_memcpy(oh, opad, 64);
    wn_memcpy(oh+64, ih, wn_hash_len(h));
    wn_hash_one(h, oh, 64+wn_hash_len(h), out);
}
static void wn_pbkdf2(enum wn_hash h, const uint8_t *pw, size_t pwlen,
                      const uint8_t *salt, size_t saltlen, uint32_t iters,
                      uint8_t *out, size_t outlen) {
    uint8_t U[32], T[32];
    size_t pos=0;
    for (uint32_t i=1; pos<outlen; i++) {
        uint8_t ctr[4];
        wn_wr32be(ctr, i);
        size_t saltctrlen = saltlen+4;
        uint8_t buf[64+4];
        wn_memcpy(buf, salt, saltlen);
        wn_memcpy(buf+saltlen, ctr, 4);
        wn_hmac(h, pw, pwlen, buf, saltctrlen, U);
        wn_memcpy(T, U, wn_hash_len(h));
        for (uint32_t j=1; j<iters; j++) {
            wn_hmac(h, pw, pwlen, U, wn_hash_len(h), U);
            for (size_t k=0;k<(size_t)wn_hash_len(h);k++) T[k]^=U[k];
        }
        size_t n = (outlen-pos < (size_t)wn_hash_len(h)) ? (outlen-pos) : (size_t)wn_hash_len(h);
        wn_memcpy(out+pos, T, n);
        pos += n;
    }
}

/* ===== AES-128 ===== */
static const uint8_t wn_aes_sbox[256] = {
0x63,0x7c,0x77,0x7b,0xf2,0x6b,0x6f,0xc5,0x30,0x01,0x67,0x2b,0xfe,0xd7,0xab,0x76,
0xca,0x82,0xc9,0x7d,0xfa,0x59,0x47,0xf0,0xad,0xd4,0xa2,0xaf,0x9c,0xa4,0x72,0xc0,
0xb7,0xfd,0x93,0x26,0x36,0x3f,0xf7,0xcc,0x34,0xa5,0xe5,0xf1,0x71,0xd8,0x31,0x15,
0x04,0xc7,0x23,0xc3,0x18,0x96,0x05,0x9a,0x07,0x12,0x80,0xe2,0xeb,0x27,0xb2,0x75,
0x09,0x83,0x2c,0x1a,0x1b,0x6e,0x5a,0xa0,0x52,0x3b,0xd6,0xb3,0x29,0xe3,0x2f,0x84,
0x53,0xd1,0x00,0xed,0x20,0xfc,0xb1,0x5b,0x6a,0xcb,0xbe,0x39,0x4a,0x4c,0x58,0xcf,
0xd0,0xef,0xaa,0xfb,0x43,0x4d,0x33,0x85,0x45,0xf9,0x02,0x7f,0x50,0x3c,0x9f,0xa8,
0x51,0xa3,0x40,0x8f,0x92,0x9d,0x38,0xf5,0xbc,0xb6,0xda,0x21,0x10,0xff,0xf3,0xd2,
0xcd,0x0c,0x13,0xec,0x5f,0x97,0x44,0x17,0xc4,0xa7,0x7e,0x3d,0x64,0x5d,0x19,0x73,
0x60,0x81,0x4f,0xdc,0x22,0x2a,0x90,0x88,0x46,0xee,0xb8,0x14,0xde,0x5e,0x0b,0xdb,
0xe0,0x32,0x3a,0x0a,0x49,0x06,0x24,0x5c,0xc2,0xd3,0xac,0x62,0x91,0x95,0xe4,0x79,
0xe7,0xc8,0x37,0x6d,0x8d,0xd5,0x4e,0xa9,0x6c,0x56,0xf4,0xea,0x65,0x7a,0xae,0x08,
0xba,0x78,0x25,0x2e,0x1c,0xa6,0xb4,0xc6,0xe8,0xdd,0x74,0x1f,0x4b,0xbd,0x8b,0x8a,
0x70,0x3e,0xb5,0x66,0x48,0x03,0xf6,0x0e,0x61,0x35,0x57,0xb9,0x86,0xc1,0x1d,0x9e,
0xe1,0xf8,0x98,0x11,0x69,0xd9,0x8e,0x94,0x9b,0x1e,0x87,0xe9,0xce,0x55,0x28,0xdf,
0x8c,0xa1,0x89,0x0d,0xbf,0xe6,0x42,0x68,0x41,0x99,0x2d,0x0f,0xb0,0x54,0xbb,0x16 };
static const uint8_t wn_aes_rsbox[256] = {
0x52,0x09,0x6a,0xd5,0x30,0x36,0xa5,0x38,0xbf,0x40,0xa3,0x9e,0x81,0xf3,0xd7,0xfb,
0x7c,0xe3,0x39,0x82,0x9b,0x2f,0xff,0x87,0x34,0x8e,0x43,0x44,0xc4,0xde,0xe9,0xcb,
0x54,0x7b,0x94,0x32,0xa6,0xc2,0x23,0x3d,0xee,0x4c,0x95,0x0b,0x42,0xfa,0xc3,0x4e,
0x08,0x2e,0xa1,0x66,0x28,0xd9,0x24,0xb2,0x76,0x5b,0xa2,0x49,0x6d,0x8b,0xd1,0x25,
0x72,0xf8,0xf6,0x64,0x86,0x68,0x98,0x16,0xd4,0xa4,0x5c,0xcc,0x5d,0x65,0xb6,0x92,
0x6c,0x70,0x48,0x50,0xfd,0xed,0xb9,0xda,0x5e,0x15,0x46,0x57,0xa7,0x8d,0x9d,0x84,
0x90,0xd8,0xab,0x00,0x8c,0xbc,0xd3,0x0a,0xf7,0xe4,0x58,0x05,0xb8,0xb3,0x45,0x06,
0xd0,0x2c,0x1e,0x8f,0xca,0x3f,0x0f,0x02,0xc1,0xaf,0xbd,0x03,0x01,0x13,0x8a,0x6b,
0x3a,0x91,0x11,0x41,0x4f,0x67,0xdc,0xea,0x97,0xf2,0xcf,0xce,0xf0,0xb4,0xe6,0x73,
0x96,0xac,0x74,0x22,0xe7,0xad,0x35,0x85,0xe2,0xf9,0x37,0xe8,0x1c,0x75,0xdf,0x6e,
0x47,0xf1,0x1a,0x71,0x1d,0x29,0xc5,0x89,0x6f,0xb7,0x62,0x0e,0xaa,0x18,0xbe,0x1b,
0xfc,0x56,0x3e,0x4b,0xc6,0xd2,0x79,0x20,0x9a,0xdb,0xc0,0xfe,0x78,0xcd,0x5a,0xf4,
0x1f,0xdd,0xa8,0x33,0x88,0x07,0xc7,0x31,0xb1,0x12,0x10,0x59,0x27,0x80,0xec,0x5f,
0x60,0x51,0x7f,0xa9,0x19,0xb5,0x4a,0x0d,0x2d,0xe5,0x7a,0x9f,0x93,0xc9,0x9c,0xef,
0xa0,0xe0,0x3b,0x4d,0xae,0x2a,0xf5,0xb0,0xc8,0xeb,0xbb,0x3c,0x83,0x53,0x99,0x61,
0x17,0x2b,0x04,0x7e,0xba,0x77,0xd6,0x26,0xe1,0x69,0x14,0x63,0x55,0x21,0x0c,0x7d };
struct wn_aes_ctx { uint8_t round_key[176]; };
static uint8_t wn_aes_xtime(uint8_t x){ return (uint8_t)((x<<1) ^ ((x>>7)*0x1b)); }
static void wn_aes_setkey(struct wn_aes_ctx *c, const uint8_t key[16]) {
    uint8_t *rk = c->round_key;
    wn_memcpy(rk, key, 16);
    static const uint8_t rcon[11] = {0x00,0x01,0x02,0x04,0x08,0x10,0x20,0x40,0x80,0x1b,0x36};
    for (int i = 4; i < 44; i++) {
        uint8_t t[4];
        wn_memcpy(t, rk + 4*(i-1), 4);
        if (i % 4 == 0) {
            uint8_t tmp = t[0];
            t[0] = wn_aes_sbox[t[1]];
            t[1] = wn_aes_sbox[t[2]];
            t[2] = wn_aes_sbox[t[3]];
            t[3] = wn_aes_sbox[tmp];
            t[0] ^= rcon[i/4];
        }
        for (int j = 0; j < 4; j++)
            rk[4*i + j] = rk[4*(i-4) + j] ^ t[j];
    }
}
static void wn_aes_encrypt_block(struct wn_aes_ctx *c, const uint8_t in[16], uint8_t out[16]) {
    uint8_t s[16]; wn_memcpy(s, in, 16);
    for (int i=0;i<16;i++) s[i]^=c->round_key[i];
    for (int r=1;r<10;r++) {
        for (int i=0;i<16;i++) s[i]=wn_aes_sbox[s[i]];
        uint8_t t;
        t=s[1];s[1]=s[5];s[5]=s[9];s[9]=s[13];s[13]=t;
        t=s[2];s[2]=s[10];s[10]=t; t=s[6];s[6]=s[14];s[14]=t;
        t=s[3];s[3]=s[15];s[15]=s[11];s[11]=s[7];s[7]=t;
        for (int c2=0;c2<16;c2+=4) {
            uint8_t a0=s[c2],a1=s[c2+1],a2=s[c2+2],a3=s[c2+3];
            s[c2]   = wn_aes_xtime(a0) ^ (wn_aes_xtime(a1)^a1) ^ a2 ^ a3;
            s[c2+1] = a0 ^ wn_aes_xtime(a1) ^ (wn_aes_xtime(a2)^a2) ^ a3;
            s[c2+2] = a0 ^ a1 ^ wn_aes_xtime(a2) ^ (wn_aes_xtime(a3)^a3);
            s[c2+3] = (wn_aes_xtime(a0)^a0) ^ a1 ^ a2 ^ wn_aes_xtime(a3);
        }
        for (int i=0;i<16;i++) s[i]^=c->round_key[4*r*4+i];
    }
    for (int i=0;i<16;i++) s[i]=wn_aes_sbox[s[i]];
    uint8_t t;
    t=s[1];s[1]=s[5];s[5]=s[9];s[9]=s[13];s[13]=t;
    t=s[2];s[2]=s[10];s[10]=t; t=s[6];s[6]=s[14];s[14]=t;
    t=s[3];s[3]=s[15];s[15]=s[11];s[11]=s[7];s[7]=t;
    for (int i=0;i<16;i++) s[i]^=c->round_key[40*4+i];
    wn_memcpy(out, s, 16);
}
static uint8_t wn_aes_imul(uint8_t x, uint8_t y) {
    uint8_t p = 0;
    for (int i = 0; i < 8; i++) {
        if (y & 1) p ^= x;
        uint8_t hi = x & 0x80;
        x = (uint8_t)(x << 1);
        if (hi) x ^= 0x1b;
        y >>= 1;
    }
    return p;
}
static void wn_aes_decrypt_block(struct wn_aes_ctx *c, const uint8_t in[16], uint8_t out[16]) {
    uint8_t s[16]; wn_memcpy(s, in, 16);
    for (int i=0;i<16;i++) s[i]^=c->round_key[40*4+i];
    for (int r=9;r>=1;r--) {
        uint8_t t;
        t=s[13];s[13]=s[9];s[9]=s[5];s[5]=s[1];s[1]=t;
        t=s[10];s[10]=s[2];s[2]=t; t=s[14];s[14]=s[6];s[6]=t;
        t=s[3];s[3]=s[7];s[7]=s[11];s[11]=s[15];s[15]=t;
        for (int i=0;i<16;i++) s[i]=wn_aes_rsbox[s[i]];
        for (int i=0;i<16;i++) s[i]^=c->round_key[4*r*4+i];
        for (int c2=0;c2<16;c2+=4) {
            uint8_t a0=s[c2],a1=s[c2+1],a2=s[c2+2],a3=s[c2+3];
            s[c2]   = wn_aes_imul(a0,14) ^ wn_aes_imul(a1,11) ^ wn_aes_imul(a2,13) ^ wn_aes_imul(a3,9);
            s[c2+1] = wn_aes_imul(a0,9)  ^ wn_aes_imul(a1,14) ^ wn_aes_imul(a2,11) ^ wn_aes_imul(a3,13);
            s[c2+2] = wn_aes_imul(a0,13) ^ wn_aes_imul(a1,9)  ^ wn_aes_imul(a2,14) ^ wn_aes_imul(a3,11);
            s[c2+3] = wn_aes_imul(a0,11) ^ wn_aes_imul(a1,13) ^ wn_aes_imul(a2,9)  ^ wn_aes_imul(a3,14);
        }
    }
    uint8_t t;
    t=s[13];s[13]=s[9];s[9]=s[5];s[5]=s[1];s[1]=t;
    t=s[10];s[10]=s[2];s[2]=t; t=s[14];s[14]=s[6];s[6]=t;
    t=s[3];s[3]=s[7];s[7]=s[11];s[11]=s[15];s[15]=t;
    for (int i=0;i<16;i++) s[i]=wn_aes_rsbox[s[i]];
    for (int i=0;i<16;i++) s[i]^=c->round_key[i];
    wn_memcpy(out, s, 16);
}

/* ===== CCM (CCMP) ===== */
#define FC_TYPE_DATA 0x08U
static void wn_ccm_build_aad(const uint8_t *wh, uint16_t hdr_len, uint8_t auth[32]) {
    uint8_t fc0 = wh[0], fc1 = wh[1];
    if ((fc0 & 0x0CU) == FC_TYPE_DATA) fc0 &= ~0xF0U;
    fc1 &= ~(0x08U | 0x04U | 0x02U);
    uint8_t *aad = auth + 2;
    *aad++ = fc0;
    *aad++ = fc1;
    wn_memcpy(aad, wh + 2, 18);
    aad += 18;
    *aad++ = wh[20] & ~0xF0U;
    *aad++ = 0;
    if (hdr_len >= 30) { wn_memcpy(aad, wh + 24, 6); aad += 6; }
    if (hdr_len >= 26 && (wh[0] & 0x80U)) { *aad++ = wh[22] & 0x0FU; *aad++ = 0; }
    size_t la = (size_t)(aad - (auth + 2));
    auth[0] = (uint8_t)(la >> 8);
    auth[1] = (uint8_t)(la & 0xFF);
    wn_memset(aad, 0, 30 - la);
}
static void wn_ccm_encrypt(struct wn_aes_ctx *aes, const uint8_t nonce[13],
                           const uint8_t *wh, uint16_t hdr_len,
                           const uint8_t *plain, size_t plain_len,
                           uint8_t *out_cipher, uint8_t out_mic[8]) {
    uint8_t auth[32], b[16], a[16], s0[16], s[16];
    wn_ccm_build_aad(wh, hdr_len, auth);
    b[0] = 0x59; wn_memcpy(b + 1, nonce, 13); b[14] = 0; b[15] = 8;
    wn_aes_encrypt_block(aes, b, b);
    for (int i = 0; i < 16; i++) b[i] ^= auth[i];
    wn_aes_encrypt_block(aes, b, b);
    for (int i = 0; i < 16; i++) b[i] ^= auth[16 + i];
    wn_aes_encrypt_block(aes, b, b);
    a[0] = 1; wn_memcpy(a + 1, nonce, 13); a[14] = 0; a[15] = 0;
    wn_aes_encrypt_block(aes, a, s0);
    uint16_t ctr = 1;
    a[14] = (uint8_t)(ctr >> 8); a[15] = (uint8_t)(ctr & 0xFF);
    wn_aes_encrypt_block(aes, a, s);
    size_t n = plain_len; const uint8_t *p = plain; uint8_t *o = out_cipher;
    int j = 0;
    while (n) {
        size_t c = (n > 16) ? 16 : n;
        for (size_t i = 0; i < c; i++) {
            b[j] ^= p[i];
            o[i] = (uint8_t)(p[i] ^ s[j]);
            if (++j < 16) continue;
            wn_aes_encrypt_block(aes, b, b);
            ctr++;
            a[14] = (uint8_t)(ctr >> 8); a[15] = (uint8_t)(ctr & 0xFF);
            wn_aes_encrypt_block(aes, a, s);
            j = 0;
        }
        p += c; o += c; n -= c;
    }
    if (j != 0) wn_aes_encrypt_block(aes, b, b);
    for (int i = 0; i < 8; i++) out_mic[i] = (uint8_t)(b[i] ^ s0[i]);
}
static int wn_ccm_decrypt(struct wn_aes_ctx *aes, const uint8_t nonce[13],
                          const uint8_t *wh, uint16_t hdr_len,
                          const uint8_t *cipher, size_t cipher_len,
                          const uint8_t in_mic[8], uint8_t *out_plain) {
    uint8_t auth[32], b[16], a[16], s0[16], s[16], calc_mic[8];
    wn_ccm_build_aad(wh, hdr_len, auth);
    b[0] = 0x59; wn_memcpy(b + 1, nonce, 13); b[14] = 0; b[15] = 8;
    wn_aes_encrypt_block(aes, b, b);
    for (int i = 0; i < 16; i++) b[i] ^= auth[i];
    wn_aes_encrypt_block(aes, b, b);
    for (int i = 0; i < 16; i++) b[i] ^= auth[16 + i];
    wn_aes_encrypt_block(aes, b, b);
    a[0] = 1; wn_memcpy(a + 1, nonce, 13); a[14] = 0; a[15] = 0;
    wn_aes_encrypt_block(aes, a, s0);
    uint16_t ctr = 1;
    a[14] = (uint8_t)(ctr >> 8); a[15] = (uint8_t)(ctr & 0xFF);
    wn_aes_encrypt_block(aes, a, s);
    size_t n = cipher_len; const uint8_t *p = cipher; uint8_t *o = out_plain;
    int j = 0;
    while (n) {
        size_t c = (n > 16) ? 16 : n;
        for (size_t i = 0; i < c; i++) {
            o[i] = (uint8_t)(p[i] ^ s[j]);      /* plaintext */
            b[j] ^= o[i];                       /* CBC-MAC over plaintext */
            if (++j < 16) continue;
            wn_aes_encrypt_block(aes, b, b);
            ctr++;
            a[14] = (uint8_t)(ctr >> 8); a[15] = (uint8_t)(ctr & 0xFF);
            wn_aes_encrypt_block(aes, a, s);
            j = 0;
        }
        p += c; o += c; n -= c;
    }
    if (j != 0) wn_aes_encrypt_block(aes, b, b);
    for (int i = 0; i < 8; i++) calc_mic[i] = (uint8_t)(b[i] ^ s0[i]);
    if (wn_memcmp(calc_mic, in_mic, 8) != 0) return -1;
    return 0;
}

/* ===== Michael MIC ===== */
static uint32_t wn_rotl32(uint32_t v, int b){ return (v<<b)|(v>>(32-b)); }
static uint32_t wn_rotr32(uint32_t v, int b){ return (v>>b)|(v<<(32-b)); }
static uint32_t wn_xswap(uint32_t v){ return ((v&0x00ff00ff)<<8)|((v&0xff00ff00)>>8); }
static void wn_michael_block(uint32_t *l, uint32_t *r) {
    *r ^= wn_rotl32(*l, 17);
    *l += *r;
    *r ^= wn_xswap(*l);
    *l += *r;
    *r ^= wn_rotl32(*l, 3);
    *l += *r;
    *r ^= wn_rotr32(*l, 2);
    *l += *r;
}
static void wn_michael(const uint8_t key[8], const uint8_t *data, size_t len, uint8_t mic[8]) {
    uint32_t l = wn_rd32le(key);
    uint32_t r = wn_rd32le(key + 4);
    size_t i = 0;
    while (len - i >= 4) {
        l ^= wn_rd32le(data + i);
        wn_michael_block(&l, &r);
        i += 4;
    }
    switch (len - i) {
    case 0: l ^= 0x5a; break;
    case 1: l ^= (uint32_t)data[i] | 0x5a00; break;
    case 2: l ^= (uint32_t)data[i] | ((uint32_t)data[i+1]<<8) | 0x5a0000; break;
    case 3: l ^= (uint32_t)data[i] | ((uint32_t)data[i+1]<<8) | ((uint32_t)data[i+2]<<16) | 0x5a000000; break;
    }
    wn_michael_block(&l, &r);
    wn_michael_block(&l, &r);
    wn_wr32le(mic, l);
    wn_wr32le(mic + 4, r);
}

/* ===== TKIP mixing ===== */
static const uint16_t wn_tkip_sbox[256] = {
0xC6A5,0xF884,0xEE99,0xF68D,0xFF0D,0xD6BD,0xDEB1,0x9154,
0x6050,0x0203,0xCEA9,0x567D,0xE719,0xB562,0x4DE6,0xEC9A,
0x8F45,0x1F9D,0x8940,0xFA87,0xEF15,0xB2EB,0x8EC9,0xFB0B,
0x41EC,0xB367,0x5FFD,0x45EA,0x23BF,0x53F7,0xE496,0x9B5B,
0x75C2,0xE11C,0x3DAE,0x4C6A,0x6C5A,0x7E41,0xF502,0x834F,
0x685C,0x51F4,0xD134,0xF908,0xE293,0xAB73,0x6253,0x2A3F,
0x080C,0x9552,0x4665,0x9D5E,0x3028,0x37A1,0x0A0F,0x2FB5,
0x0E09,0x2436,0x1B9B,0xDF3D,0xCD26,0x4E69,0x7FCD,0xEA9F,
0x121B,0x1D9E,0x5874,0x342E,0x362D,0xDCB2,0xB4EE,0x5BFB,
0xA4F6,0x764D,0xB761,0x7DCE,0x527B,0xDD3E,0x5E71,0x1397,
0xA6F5,0xB968,0x0000,0xC12C,0x4060,0xE31F,0x79C8,0xB6ED,
0xD4BE,0x8D46,0x67D9,0x724B,0x94DE,0x98D4,0xB0E8,0x854A,
0xBB6B,0xC52A,0x4FE5,0xED16,0x86C5,0x9AD7,0x6655,0x1194,
0x8ACF,0xE910,0x0406,0xFE81,0xA0F0,0x7844,0x25BA,0x4BE3,
0xA2F3,0x5DFE,0x80C0,0x058A,0x3FAD,0x21BC,0x7048,0xF104,
0x63DF,0x77C1,0xAF75,0x4263,0x2030,0xE51A,0xFD0E,0xBF6D,
0x814C,0x1814,0x2635,0xC32F,0xBEE1,0x35A2,0x88CC,0x2E39,
0x9357,0x55F2,0xFC82,0x7A47,0xC8AC,0xBAE7,0x322B,0xE695,
0xC0A0,0x1998,0x9ED1,0xA37F,0x4466,0x547E,0x3BAB,0x0B83,
0x8CCA,0xC729,0x6BD3,0x283C,0xA779,0xBCE2,0x161D,0xAD76,
0xDB3B,0x6456,0x744E,0x141E,0x92DB,0x0C0A,0x486C,0xB8E4,
0x9F5D,0xBD6E,0x43EF,0xC4A6,0x39A8,0x31A4,0xD337,0xF28B,
0xD532,0x8B43,0x6E59,0xDAB7,0x018C,0xB164,0x9CD2,0x49E0,
0xD8B4,0xACFA,0xF307,0xCF25,0xCAAF,0xF48E,0x47E9,0x1018,
0x6FD5,0xF088,0x4A6F,0x5C72,0x3824,0x57F1,0x73C7,0x9751,
0xCB23,0xA17C,0xE89C,0x3E21,0x96DD,0x61DC,0x0D86,0x0F85,
0xE090,0x7C42,0x71C4,0xCCAA,0x90D8,0x0605,0xF701,0x1C12,
0xC2A3,0x6A5F,0xAEF9,0x69D0,0x1791,0x9958,0x3A27,0x27B9,
0xD938,0xEB13,0x2BB3,0x2233,0xD2BB,0xA970,0x0789,0x33A7,
0x2DB6,0x3C22,0x1592,0xC920,0x8749,0xAAFF,0x5078,0xA57A,
0x038F,0x59F8,0x0980,0x1A17,0x65DA,0xD731,0x84C6,0xD0B8,
0x82C3,0x29B0,0x5A77,0x1E11,0x7BCB,0xA8FC,0x6DD6,0x2C3A };
static uint16_t wn_tkip_s(uint16_t v) {
    uint16_t t = wn_tkip_sbox[(v >> 8) & 0xFF];
    return wn_tkip_sbox[v & 0xFF] ^ ((t << 8) | (t >> 8));
}
static uint16_t wn_rotr1(uint16_t v){ return (uint16_t)((v >> 1) | (v << 15)); }
static uint16_t wn_mk16(uint8_t hi, uint8_t lo){ return (uint16_t)(lo | ((uint16_t)hi << 8)); }
static uint16_t wn_mk16le(const uint8_t *p){ return (uint16_t)(p[0] | (p[1] << 8)); }
static void wn_tkip_phase1(uint16_t TTAK[5], const uint8_t TK[16], const uint8_t TA[6], uint32_t IV32) {
    TTAK[0] = (uint16_t)(IV32 & 0xFFFF);
    TTAK[1] = (uint16_t)(IV32 >> 16);
    TTAK[2] = wn_mk16(TA[1], TA[0]);
    TTAK[3] = wn_mk16(TA[3], TA[2]);
    TTAK[4] = wn_mk16(TA[5], TA[4]);
    for (int i = 0; i < 8; i++) {
        int j = 2 * (i & 1);
        TTAK[0] += wn_tkip_s(TTAK[4] ^ wn_mk16(TK[1+j], TK[0+j]));
        TTAK[1] += wn_tkip_s(TTAK[0] ^ wn_mk16(TK[5+j], TK[4+j]));
        TTAK[2] += wn_tkip_s(TTAK[1] ^ wn_mk16(TK[9+j], TK[8+j]));
        TTAK[3] += wn_tkip_s(TTAK[2] ^ wn_mk16(TK[13+j], TK[12+j]));
        TTAK[4] += wn_tkip_s(TTAK[3] ^ wn_mk16(TK[1+j], TK[0+j])) + (uint16_t)i;
    }
}
static void wn_tkip_phase2(uint8_t WEPSeed[16], const uint8_t TK[16], const uint16_t TTAK[5], uint16_t IV16) {
    uint16_t PPK[6];
    PPK[0] = TTAK[0]; PPK[1] = TTAK[1]; PPK[2] = TTAK[2]; PPK[3] = TTAK[3]; PPK[4] = TTAK[4];
    PPK[5] = (uint16_t)(TTAK[4] + IV16);
    PPK[0] += wn_tkip_s(PPK[5] ^ wn_mk16le(TK + 0));
    PPK[1] += wn_tkip_s(PPK[0] ^ wn_mk16le(TK + 2));
    PPK[2] += wn_tkip_s(PPK[1] ^ wn_mk16le(TK + 4));
    PPK[3] += wn_tkip_s(PPK[2] ^ wn_mk16le(TK + 6));
    PPK[4] += wn_tkip_s(PPK[3] ^ wn_mk16le(TK + 8));
    PPK[5] += wn_tkip_s(PPK[4] ^ wn_mk16le(TK + 10));
    PPK[0] += wn_rotr1(PPK[5] ^ wn_mk16le(TK + 12));
    PPK[1] += wn_rotr1(PPK[0] ^ wn_mk16le(TK + 14));
    PPK[2] += wn_rotr1(PPK[1]);
    PPK[3] += wn_rotr1(PPK[2]);
    PPK[4] += wn_rotr1(PPK[3]);
    PPK[5] += wn_rotr1(PPK[4]);
    WEPSeed[0] = (uint8_t)(IV16 & 0xFF);
    WEPSeed[1] = (uint8_t)(((IV16 >> 8) | 0x20) & 0x7F);
    WEPSeed[2] = (uint8_t)(IV16 >> 8);
    WEPSeed[3] = (uint8_t)((PPK[5] ^ wn_mk16le(TK + 0)) >> 1);
    for (int i = 0; i < 6; i++) {
        WEPSeed[4 + i*2]     = (uint8_t)(PPK[i] & 0xFF);
        WEPSeed[4 + i*2 + 1] = (uint8_t)(PPK[i] >> 8);
    }
}

/* ===== RC4 ===== */
static void wn_rc4(const uint8_t key[16], const uint8_t *in, size_t len, uint8_t *out) {
    uint8_t S[256]; int i=0,j=0;
    for(i=0;i<256;i++) S[i]=(uint8_t)i;
    for(i=0;i<256;i++){ j=(j+S[i]+key[i&15])&0xFF; uint8_t t=S[i];S[i]=S[j];S[j]=t; }
    i=0;j=0;
    for(size_t k=0;k<len;k++){ i=(i+1)&0xFF; j=(j+S[i])&0xFF; uint8_t t=S[i];S[i]=S[j];S[j]=t;
        out[k]=(uint8_t)(in[k]^S[(S[i]+S[j])&0xFF]); }
}

static int fails = 0;
static void hex(const uint8_t *b, int n){ for(int i=0;i<n;i++) printf("%02x", b[i]); printf("\n"); }
static void check(const char *name, const uint8_t *got, const uint8_t *exp, int n){
    if (wn_memcmp(got, exp, n) == 0) printf("PASS  %s\n", name);
    else { printf("FAIL  %s\n  got: ", name); hex(got, n); printf("  exp: "); hex(exp, n); fails++; }
}

int main(void) {
    uint8_t out[64], exp[64];

    wn_md5((const uint8_t*)"abc", 3, out);
    { const uint8_t e[16]={0x90,0x01,0x50,0x98,0x3c,0xd2,0x4f,0xb0,0xd6,0x96,0x3f,0x7d,0x28,0xe1,0x7f,0x72};
      check("MD5(abc)", out, e, 16); }

    wn_sha1((const uint8_t*)"abc", 3, out);
    { const uint8_t e[20]={0xa9,0x99,0x3e,0x36,0x47,0x06,0x81,0x6a,0xba,0x3e,0x25,0x71,0x78,0x50,0xc2,0x6c,0x9c,0xd0,0xd8,0x9d};
      check("SHA1(abc)", out, e, 20); }

    wn_sha256((const uint8_t*)"abc", 3, out);
    { const uint8_t e[32]={0xba,0x78,0x16,0xbf,0x8f,0x01,0xcf,0xea,0x41,0x41,0x40,0xde,0x5d,0xae,0x22,0x23,
      0xb0,0x03,0x61,0xa3,0x96,0x17,0x7a,0x9c,0xb4,0x10,0xff,0x61,0xf2,0x00,0x15,0xad};
      check("SHA256(abc)", out, e, 32); }

    { uint8_t key[20]; wn_memset(key,0x0b,20);
      wn_hmac(WN_H_SHA1, key, 20, (const uint8_t*)"Hi There", 8, out);
      const uint8_t e[20]={0xb6,0x17,0x31,0x86,0x55,0x05,0x72,0x64,0xe2,0x8b,0xc0,0xb6,0xfb,0x37,0x8c,0x8e,0xf1,0x46,0xbe,0x00};
      check("HMAC-SHA1(Hi There)", out, e, 20); }

    { uint8_t dk[20];
      wn_pbkdf2(WN_H_SHA1, (const uint8_t*)"password", 8, (const uint8_t*)"salt", 4, 1, dk, 20);
      const uint8_t e[20]={0x0c,0x60,0xc8,0x0f,0x96,0x1f,0x0e,0x71,0xf3,0xa9,0xb5,0x24,0xaf,0x60,0x12,0x06,0x2f,0xe0,0x37,0xa6};
      check("PBKDF2-SHA1(pw,salt,1)", dk, e, 20); }

    { uint8_t key[16]={0x00,0x01,0x02,0x03,0x04,0x05,0x06,0x07,0x08,0x09,0x0a,0x0b,0x0c,0x0d,0x0e,0x0f};
      uint8_t pt[16]={0x00,0x11,0x22,0x33,0x44,0x55,0x66,0x77,0x88,0x99,0xaa,0xbb,0xcc,0xdd,0xee,0xff};
      const uint8_t e[16]={0x69,0xc4,0xe0,0xd8,0x6a,0x7b,0x04,0x30,0xd8,0xcd,0xb7,0x80,0x70,0xb4,0xc5,0x5a};
      struct wn_aes_ctx aes; wn_aes_setkey(&aes, key);
      wn_aes_encrypt_block(&aes, pt, out);
      check("AES-128-ENC", out, e, 16);
      wn_aes_decrypt_block(&aes, out, exp);
      check("AES-128-DEC", exp, pt, 16); }

    { uint8_t K[16]={0xc0,0xc1,0xc2,0xc3,0xc4,0xc5,0xc6,0xc7,0xc8,0xc9,0xca,0xcb,0xcc,0xcd,0xce,0xcf};
      uint8_t nonce[13]={0x00,0x00,0x00,0x03,0x02,0x01,0x00,0xa0,0xa1,0xa2,0xa3,0xa4,0xa5};
      uint8_t wh[24];
      wh[0]=0x08; wh[1]=0x01;
      wn_memcpy(wh+2,  (const uint8_t*)"\x00\x11\x22\x33\x44\x55", 6);
      wn_memcpy(wh+8,  (const uint8_t*)"\x66\x77\x88\x99\xaa\xbb", 6);
      wn_memcpy(wh+14, (const uint8_t*)"\xcc\xdd\xee\xff\x00\x11", 6);
      wh[20]=0x00; wh[21]=0x00; wh[22]=0; wh[23]=0;
      struct wn_aes_ctx aes; wn_aes_setkey(&aes, K);
      uint8_t plain[6]={0x00,0x01,0x02,0x03,0x04,0x05};
      uint8_t cipher[64], mic[8];
      wn_ccm_encrypt(&aes, nonce, wh, 24, plain, 6, cipher, mic);
      printf("INFO  enc mic: "); hex(mic, 8);
      printf("INFO  enc cit: "); hex(cipher, 6);
      uint8_t dec[64];
      int ok = wn_ccm_decrypt(&aes, nonce, wh, 24, cipher, 6, mic, dec);
      if (ok == 0 && wn_memcmp(dec, plain, 6) == 0) printf("PASS  CCM round-trip (encrypt+decrypt+MIC)\n");
      else { printf("FAIL  CCM round-trip (ok=%d)\n  dec: ", ok); hex(dec, 6); fails++; }
    }

    { uint8_t key[8]={0x00,0x01,0x02,0x03,0x04,0x05,0x06,0x07};
      const uint8_t *data=(const uint8_t*)"0123456789abcdef";
      uint8_t mic[8];
      wn_michael(key, data, 16, mic);
      printf("INFO  Michael MIC (key 00..07, 16B) = "); hex(mic, 8); }

    /* TKIP key mixing — deadhat reference vectors */
    { uint8_t TK[16]={0x00,0x01,0x02,0x03,0x04,0x05,0x06,0x07,0x08,0x09,0x0a,0x0b,0x0c,0x0d,0x0e,0x0f};
      uint8_t TA[6]={0x10,0x22,0x33,0x44,0x55,0x66};
      uint16_t TTAK[5]; uint8_t wep[16];
      wn_tkip_phase1(TTAK, TK, TA, 0x00000000);
      wn_tkip_phase2(wep, TK, TTAK, 0x0000);
      { const uint16_t eTTAK[5]={0x3DD2,0x016E,0x76F4,0x8697,0xB2E8};
        const uint8_t eWEP[16]={0x00,0x20,0x00,0x33,0xEA,0x8D,0x2F,0x60,0xCA,0x6D,0x13,0x74,0x23,0x4A,0x66,0x0B};
        int ok=1; for(int i=0;i<5;i++) if(TTAK[i]!=eTTAK[i]) ok=0;
        if(ok && wn_memcmp(wep,eWEP,16)==0) printf("PASS  TKIP TC1 (P1K+RC4KEY)\n");
        else { printf("FAIL  TKIP TC1\n  P1K: "); for(int i=0;i<5;i++)printf("%04x ",TTAK[i]);
               printf("\n  WEP: "); hex(wep,16); fails++; } }
    }
    { uint8_t TK[16]={0x98,0x3A,0x16,0xEF,0x4F,0xAC,0xB3,0x51,0xAA,0x9E,0xCC,0x27,0x1D,0x73,0x09,0xE2};
      uint8_t TA[6]={0x50,0x9C,0x4B,0x17,0x27,0xD9};
      uint16_t TTAK[5]; uint8_t wep[16];
      wn_tkip_phase1(TTAK, TK, TA, 0xf0a410fc);
      wn_tkip_phase2(wep, TK, TTAK, 0x058c);
      { const uint16_t eTTAK[5]={0xF2DF,0xEBB1,0x88D3,0x5923,0xA07C};
        const uint8_t eWEP[16]={0x8C,0x25,0x05,0xF4,0xD8,0x51,0x52,0xF4,0xD9,0xAF,0x1A,0x64,0xF1,0xD0,0x70,0x21};
        int ok=1; for(int i=0;i<5;i++) if(TTAK[i]!=eTTAK[i]) ok=0;
        if(ok && wn_memcmp(wep,eWEP,16)==0) printf("PASS  TKIP TC5 (P1K+RC4KEY)\n");
        else { printf("FAIL  TKIP TC5\n  P1K: "); for(int i=0;i<5;i++)printf("%04x ",TTAK[i]);
               printf("\n  WEP: "); hex(wep,16); fails++; } }
    }

    { uint8_t key[16]; wn_memcpy(key,"Key",3); wn_memset(key+3,0,13);
      const uint8_t *pt=(const uint8_t*)"Plaintext";
      wn_rc4(key, pt, 9, out);
      const uint8_t e[9]={0x25,0x28,0x47,0xe2,0xd8,0x44,0xd2,0xf1,0x0e};
      check("RC4(16B Key,Plaintext)", out, e, 9); }

    printf("\n%s (%d failures)\n", fails ? "SOME TESTS FAILED" : "ALL TESTS PASSED", fails);
    return fails ? 1 : 0;
}
