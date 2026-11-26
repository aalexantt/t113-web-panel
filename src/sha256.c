/* 精简 SHA-256 / HMAC-SHA256 / base64url / hex
 * 与 Go 版 gopanel/auth.go 算法完全一致：
 *   pass_hash = hex(sha256("gopanel:" + password))
 *   secret    = sha256("sesskey:" + pass_hash)
 *   token     = base64url("admin|<expire>") + "." + hex(hmac_sha256(secret, payload))
 */
#include "cpanel.h"
#include <string.h>

typedef struct { uint32_t h[8]; uint64_t len; unsigned char buf[64]; size_t buflen; } SHA;

static const uint32_t K[64] = {
0x428a2f98,0x71374491,0xb5c0fbcf,0xe9b5dba5,0x3956c25b,0x59f111f1,0x923f82a4,0xab1c5ed5,
0xd807aa98,0x12835b01,0x243185be,0x550c7dc3,0x72be5d74,0x80deb1fe,0x9bdc06a7,0xc19bf174,
0xe49b69c1,0xefbe4786,0x0fc19dc6,0x240ca1cc,0x2de92c6f,0x4a7484aa,0x5cb0a9dc,0x76f988da,
0x983e5152,0xa831c66d,0xb00327c8,0xbf597fc7,0xc6e00bf3,0xd5a79147,0x06ca6351,0x14292967,
0x27b70a85,0x2e1b2138,0x4d2c6dfc,0x53380d13,0x650a7354,0x766a0abb,0x81c2c92e,0x92722c85,
0xa2bfe8a1,0xa81a664b,0xc24b8b70,0xc76c51a3,0xd192e819,0xd6990624,0xf40e3585,0x106aa070,
0x19a4c116,0x1e376c08,0x2748774c,0x34b0bcb5,0x391c0cb3,0x4ed8aa4a,0x5b9cca4f,0x682e6ff3,
0x748f82ee,0x78a5636f,0x84c87814,0x8cc70208,0x90befffa,0xa4506ceb,0xbef9a3f7,0xc67178f2};
#define ROR(x,n) (((x)>>(n))|((x)<<(32-(n))))
#define CH(x,y,z)  (((x)&(y))^((~(x))&(z)))
#define MAJ(x,y,z) (((x)&(y))^((x)&(z))^((y)&(z)))

static void sha_transform(SHA *s, const unsigned char *p) {
    uint32_t w[64], a,b,c,d,e,f,g,h,t1,t2;
    for (int i=0;i<16;i++) w[i] = ((uint32_t)p[i*4]<<24)|((uint32_t)p[i*4+1]<<16)|((uint32_t)p[i*4+2]<<8)|p[i*4+3];
    for (int i=16;i<64;i++) {
        uint32_t s0=ROR(w[i-15],7)^ROR(w[i-15],18)^(w[i-15]>>3);
        uint32_t s1=ROR(w[i-2],17)^ROR(w[i-2],19)^(w[i-2]>>10);
        w[i]=w[i-16]+s0+w[i-7]+s1;
    }
    a=s->h[0];b=s->h[1];c=s->h[2];d=s->h[3];e=s->h[4];f=s->h[5];g=s->h[6];h=s->h[7];
    for (int i=0;i<64;i++) {
        t1 = h + (ROR(e,6)^ROR(e,11)^ROR(e,25)) + CH(e,f,g) + K[i] + w[i];
        t2 = (ROR(a,2)^ROR(a,13)^ROR(a,22)) + MAJ(a,b,c);
        h=g;g=f;f=e;e=d+t1;d=c;c=b;b=a;a=t1+t2;
    }
    s->h[0]+=a;s->h[1]+=b;s->h[2]+=c;s->h[3]+=d;s->h[4]+=e;s->h[5]+=f;s->h[6]+=g;s->h[7]+=h;
}
static void sha_init(SHA *s) {
    s->h[0]=0x6a09e667;s->h[1]=0xbb67ae85;s->h[2]=0x3c6ef372;s->h[3]=0xa54ff53a;
    s->h[4]=0x510e527f;s->h[5]=0x9b05688c;s->h[6]=0x1f83d9ab;s->h[7]=0x5be0cd19;
    s->len=0; s->buflen=0;
}
static void sha_update(SHA *s, const void *data, size_t n) {
    const unsigned char *p=data;
    s->len += n;
    while (n) {
        size_t take = 64 - s->buflen;
        if (take > n) take = n;
        memcpy(s->buf+s->buflen, p, take);
        s->buflen += take; p += take; n -= take;
        if (s->buflen==64) { sha_transform(s, s->buf); s->buflen=0; }
    }
}
static void sha_final(SHA *s, unsigned char out[32]) {
    uint64_t bits = s->len * 8;
    unsigned char pad = 0x80;
    sha_update(s, &pad, 1);
    unsigned char zero = 0;
    while (s->buflen != 56) sha_update(s, &zero, 1);
    unsigned char tail[8];
    for (int i=0;i<8;i++) tail[i] = (unsigned char)(bits >> (56-8*i));
    /* 直接追加长度，避免 sha_update 再次改 len */
    memcpy(s->buf+s->buflen, tail, 8); s->buflen += 8;
    sha_transform(s, s->buf);
    for (int i=0;i<8;i++) { out[i*4]=(s->h[i]>>24)&0xff; out[i*4+1]=(s->h[i]>>16)&0xff;
                            out[i*4+2]=(s->h[i]>>8)&0xff; out[i*4+3]=s->h[i]&0xff; }
}
void sha256(const void *data, size_t n, unsigned char out[32]) {
    SHA s; sha_init(&s); sha_update(&s, data, n); sha_final(&s, out);
}

void hmac_sha256(const unsigned char *key, size_t klen, const char *msg, size_t mlen, unsigned char out[32]) {
    unsigned char k[64]; memset(k,0,sizeof(k));
    if (klen > 64) sha256(key, klen, k);
    else memcpy(k, key, klen);
    unsigned char ipad[64], opad[64], inner[32];
    for (int i=0;i<64;i++) { ipad[i]=k[i]^0x36; opad[i]=k[i]^0x5c; }
    SHA s; sha_init(&s);
    sha_update(&s, ipad, 64); sha_update(&s, msg, mlen); sha_final(&s, inner);
    sha_init(&s); sha_update(&s, opad, 64); sha_update(&s, inner, 32); sha_final(&s, out);
}

static const char *B64 = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
void b64url_encode(const unsigned char *in, size_t n, char *out, size_t cap) {
    size_t o=0;
    for (size_t i=0;i<n;i+=3) {
        uint32_t v = (uint32_t)in[i]<<16;
        if (i+1<n) v |= (uint32_t)in[i+1]<<8;
        if (i+2<n) v |= in[i+2];
        if (o+4>=cap) break;
        out[o++]=B64[(v>>18)&63]; out[o++]=B64[(v>>12)&63];
        if (i+1<n) out[o++]=B64[(v>>6)&63];
        if (i+2<n) out[o++]=B64[v&63];
    }
    out[o]=0;
}
int b64url_decode(const char *in, unsigned char *out, size_t cap) {
    size_t n=strlen(in), o=0;
    int val[256]; memset(val,-1,sizeof(val));
    for (int i=0;i<64;i++) val[(unsigned char)B64[i]]=i;
    uint32_t acc=0; int bits=0;
    for (size_t i=0;i<n;i++) {
        int v=val[(unsigned char)in[i]];
        if (v<0) return -1;
        acc=(acc<<6)|(uint32_t)v; bits+=6;
        if (bits>=8) { bits-=8; if (o>=cap) return -1; out[o++]=(unsigned char)((acc>>bits)&0xff); }
    }
    return (int)o;
}
void hex_encode(const unsigned char *in, size_t n, char *out) {
    static const char *H="0123456789abcdef";
    for (size_t i=0;i<n;i++) { out[i*2]=H[in[i]>>4]; out[i*2+1]=H[in[i]&15]; }
    out[n*2]=0;
}
int hex_decode(const char *in, unsigned char *out, size_t cap) {
    size_t n=strlen(in);
    if (n%2) return -1;
    for (size_t i=0;i<n;i+=2) {
        if (i/2>=cap) return -1;
        int hi=isxdigit((unsigned char)in[i])? (isdigit((unsigned char)in[i])?in[i]-'0':tolower(in[i])-'a'+10):-1;
        int lo=isxdigit((unsigned char)in[i+1])? (isdigit((unsigned char)in[i+1])?in[i+1]-'0':tolower(in[i+1])-'a'+10):-1;
        if (hi<0||lo<0) return -1;
        out[i/2]=(unsigned char)((hi<<4)|lo);
    }
    return (int)(n/2);
}
