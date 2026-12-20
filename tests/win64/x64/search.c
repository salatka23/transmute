// Owned, freestanding x64 byte searches. Padded storage permits full-width
// reads in the final chunk. The answers must still respect the logical size.
typedef unsigned char byte;
typedef unsigned long long count;
typedef byte x16[16];
typedef byte x32[32];
static byte buf[352], copy[352];

static unsigned avx2(const byte* p, unsigned n, unsigned a, unsigned b) {
    for (unsigned i = 0; i < n; i += 32) {
        unsigned mask;
        __asm__ volatile("vmovd %2, %%xmm0; vmovd %3, %%xmm1;"
                         "vpbroadcastb %%xmm0, %%ymm0; vpbroadcastb %%xmm1, %%ymm1;"
                         "vmovdqu %1, %%ymm2;"
                         "vpcmpeqb %%ymm2, %%ymm0, %%ymm0; vpcmpeqb %%ymm2, %%ymm1, %%ymm1;"
                         "vpor %%ymm1, %%ymm0, %%ymm0; vpmovmskb %%ymm0, %0"
                         : "=r"(mask) : "m"(*(const x32*)(p+i)), "r"(a), "r"(b)
                         : "ymm0","ymm1","ymm2");
        if (mask) {
            unsigned found = i + __builtin_ctz(mask);
            return found < n ? found : n;
        }
    }
    return n;
}

static unsigned sse2(const byte* p, unsigned n, unsigned a) {
    for (unsigned i = 0; i < n; i += 16) {
        unsigned mask;
        __asm__ volatile("movd %2, %%xmm0; punpcklbw %%xmm0, %%xmm0;"
                         "pshuflw $0, %%xmm0, %%xmm0; pshufd $0, %%xmm0, %%xmm0;"
                         "movdqu %1, %%xmm1; pcmpeqb %%xmm1, %%xmm0; pmovmskb %%xmm0, %0"
                         : "=r"(mask) : "m"(*(const x16*)(p+i)), "r"(a) : "xmm0","xmm1");
        if (mask) {
            unsigned found = i + __builtin_ctz(mask);
            return found < n ? found : n;
        }
    }
    return n;
}

static unsigned explicit_search(const byte* p, unsigned n, const byte* pattern) {
    for (unsigned i = 0; i < n; i += 16) {
        unsigned index;
        __asm__ volatile("movdqu %1, %%xmm0; pcmpestri $0, %2, %%xmm0"
                         : "=c"(index) : "m"(*(const x16*)pattern), "m"(*(const x16*)(p+i)),
                           "a"(2), "d"(n-i) : "xmm0","cc");
        if (index != 16) return i+index;
    }
    return n;
}

static unsigned first_letter(const byte* p, unsigned n) {
    static const x16 ranges = "AZaz";
    for (unsigned i = 0; i < n; i += 16) {
        unsigned index;
        byte ended;
        __asm__ volatile("movdqu %2, %%xmm0; pcmpistri $4, %3, %%xmm0; setz %1"
                         : "=c"(index), "=qm"(ended) : "m"(ranges), "m"(*(const x16*)(p+i))
                         : "xmm0","cc");
        if (index != 16) return i+index;
        if (ended) break;
    }
    return n;
}

static unsigned scan(const byte* p, unsigned n, byte a) {
    count left = n;
    byte found;
    if (!n) return 0;
    __asm__ volatile("repne scasb; setz %2"
                     : "+D"(p), "+c"(left), "=qm"(found) : "a"(a) : "memory","cc");
    return found ? n-left-1 : n;
}

static unsigned compare(const byte* a, const byte* b, unsigned n) {
    count left = n;
    byte equal;
    if (!n) return 0;
    __asm__ volatile("repe cmpsb; setz %3"
                     : "+S"(a), "+D"(b), "+c"(left), "=qm"(equal) : : "memory","cc");
    return equal ? n : n-left-1;
}

static void overlap(const byte* input, unsigned n) {
    byte* dst = copy;
    count left = n;
    __asm__ volatile("rep movsb" : "+S"(input), "+D"(dst), "+c"(left) : : "memory","cc");
    if (!n) return;
    const byte* src = copy+n-1;
    dst = copy+n+2;
    left = n;
    __asm__ volatile("std; rep movsb; cld"
                     : "+S"(src), "+D"(dst), "+c"(left) : : "memory","cc");
}

unsigned entry(void) {
    static const unsigned sizes[] = {0,1,7,15,16,17,31,32,33,63,64,65,79,127,128,129,239,255,256};
    static const x16 needles[] = {{0,255},{128,128},{'z','A'},{254,1}};
    unsigned checksum = 0;
    for (unsigned test = 0; test < sizeof(sizes)/sizeof(sizes[0]); ++test) {
        unsigned n = sizes[test];
        byte* p = buf + (test*17 % 32);
        for (unsigned j = 0; j < n+32; ++j) p[j] = j*71 + test*39 + 5;
        p[n] = 0;
        if (n) p[n-1] = 128;
        unsigned letter = n;
        for (unsigned j = 0; j < n && p[j]; ++j) {
            byte lower = p[j] | 32;
            if (lower >= 'a' && lower <= 'z') { letter = j; break; }
        }
        if (first_letter(p,n) != letter) return 1;
        overlap(p,n);
        if (compare(copy+3,p,n) != n) return 2;
        if (n) {
            copy[3+n/2] ^= 0x80;
            if (compare(copy+3,p,n) != n/2) return 3;
        }
        for (unsigned k = 0; k < sizeof(needles)/sizeof(needles[0]); ++k) {
            byte a = needles[k][0], b = needles[k][1];
            unsigned one = n, either = n;
            for (unsigned j = 0; j < n; ++j) {
                if (one == n && p[j] == a) one = j;
                if (either == n && (p[j] == a || p[j] == b)) either = j;
            }
            if (sse2(p,n,a) != one) return 4;
            if (avx2(p,n,a,b) != either) return 5;
            if (explicit_search(p,n,needles[k]) != either) return 6;
            if (scan(p,n,a) != one) return 7;
            checksum = checksum*257 + one*17 + either*5 + letter;
        }
    }
    return checksum != 0x4d430a26u ? 8 : 0;
}
