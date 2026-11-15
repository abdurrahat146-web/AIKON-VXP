/* Software integer division for ARM (no libgcc/compiler-rt in this build). */
typedef unsigned int u32;
typedef unsigned long long u64;

static u64 udivmod(u32 n, u32 d) {
    u32 q = 0, r = 0;
    int i;
    if (d == 0) return 0;
    for (i = 31; i >= 0; i--) {
        r = (r << 1) | ((n >> i) & 1);
        if (r >= d) { r -= d; q |= (u32)1 << i; }
    }
    return ((u64)r << 32) | q;       /* r1 = remainder, r0 = quotient */
}
u32 __aeabi_uidiv(u32 n, u32 d) { return (u32)udivmod(n, d); }
u64 __aeabi_uidivmod(u32 n, u32 d) { return udivmod(n, d); }
int __aeabi_idiv(int n, int d) {
    int neg = 0; u32 un = (u32)n, ud = (u32)d;
    if (n < 0) { un = 0u - un; neg ^= 1; }
    if (d < 0) { ud = 0u - ud; neg ^= 1; }
    { u32 q = (u32)udivmod(un, ud); return neg ? (int)(0u - q) : (int)q; }
}
u64 __aeabi_idivmod(int n, int d) {
    int q = __aeabi_idiv(n, d);
    int r = n - q * d;
    return ((u64)(u32)r << 32) | (u32)q;
}
