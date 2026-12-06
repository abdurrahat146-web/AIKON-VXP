/* amr_extract.h - pull the AMR-NB audio track out of a .3gp and write it as a plain .amr file.
 * Portable: caller defines AX_RD(off,buf,n) (returns 1 on success), AX_WR(buf,n), AX_ALLOC(n), AX_FREE(p).
 * Returns bytes written (>0) or a negative code. */
#ifndef AMR_EXTRACT_H
#define AMR_EXTRACT_H

static unsigned ax_u32(const unsigned char* p) { return ((unsigned)p[0] << 24) | ((unsigned)p[1] << 16) | ((unsigned)p[2] << 8) | p[3]; }

/* find child box 'type' between [s,e) in b; payload range returned */
static int ax_find(const unsigned char* b, unsigned s, unsigned e, const char* type, unsigned* cs, unsigned* ce) {
    while (s + 8 <= e) {
        unsigned sz = ax_u32(b + s);
        if (sz < 8 || s + sz > e) return 0;
        if (b[s + 4] == (unsigned char)type[0] && b[s + 5] == (unsigned char)type[1] &&
            b[s + 6] == (unsigned char)type[2] && b[s + 7] == (unsigned char)type[3]) {
            *cs = s + 8; *ce = s + sz; return 1;
        }
        s += sz;
    }
    return 0;
}

static int amr_extract(unsigned fsize) {
    unsigned char hdr[16], *mv;
    unsigned off = 0, mvoff = 0, mvsz = 0;
    unsigned s, e, ts, te, a, b2, mdia_s, mdia_e, minf_s, minf_e, stbl_s, stbl_e, sd_s, sd_e;
    unsigned stsz_s, stsz_e, stsc_s, stsc_e, co_s, co_e, ncount, nsc, nco, fixed;
    int co64 = 0;
    unsigned ci, si = 0, wrote = 0, k;
    unsigned char out[512];
    unsigned outn = 0;
    int found = 0;

    /* 1. top-level scan for moov */
    while (off + 8 <= fsize) {
        unsigned sz;
        if (!AX_RD(off, hdr, 8)) return -1;
        sz = ax_u32(hdr);
        if (sz == 0) sz = fsize - off;
        if (sz == 1) { if (!AX_RD(off + 8, hdr + 8, 8)) return -1; sz = ax_u32(hdr + 12); }
        if (sz < 8) return -2;
        if (hdr[4] == 'm' && hdr[5] == 'o' && hdr[6] == 'o' && hdr[7] == 'v') { mvoff = off; mvsz = sz; found = 1; break; }
        off += sz;
    }
    if (!found) return -3;
    if (mvsz > 98304 || mvoff + mvsz > fsize) return -4;
    mv = (unsigned char*)AX_ALLOC(mvsz);
    if (!mv) return -5;
    if (!AX_RD(mvoff, mv, mvsz)) { AX_FREE(mv); return -6; }

    /* 2. find the sound trak */
    s = 8; e = mvsz; found = 0;
    while (s + 8 <= e) {
        unsigned sz = ax_u32(mv + s);
        if (sz < 8 || s + sz > e) break;
        if (mv[s + 4] == 't' && mv[s + 5] == 'r' && mv[s + 6] == 'a' && mv[s + 7] == 'k') {
            ts = s + 8; te = s + sz;
            if (ax_find(mv, ts, te, "mdia", &mdia_s, &mdia_e)) {
                unsigned hs, he;
                if (ax_find(mv, mdia_s, mdia_e, "hdlr", &hs, &he) && he - hs >= 12 &&
                    mv[hs + 8] == 's' && mv[hs + 9] == 'o' && mv[hs + 10] == 'u' && mv[hs + 11] == 'n') { found = 1; break; }
            }
        }
        s += sz;
    }
    if (!found) { AX_FREE(mv); return -7; }
    if (!ax_find(mv, mdia_s, mdia_e, "minf", &minf_s, &minf_e) ||
        !ax_find(mv, minf_s, minf_e, "stbl", &stbl_s, &stbl_e) ||
        !ax_find(mv, stbl_s, stbl_e, "stsd", &sd_s, &sd_e) ||
        !ax_find(mv, stbl_s, stbl_e, "stsz", &stsz_s, &stsz_e) ||
        !ax_find(mv, stbl_s, stbl_e, "stsc", &stsc_s, &stsc_e)) { AX_FREE(mv); return -8; }
    if (!ax_find(mv, stbl_s, stbl_e, "stco", &co_s, &co_e)) {
        if (!ax_find(mv, stbl_s, stbl_e, "co64", &co_s, &co_e)) { AX_FREE(mv); return -9; }
        co64 = 1;
    }
    /* codec must be samr (AMR-NB): stsd = ver/flags(4) count(4) then entry: size(4) fmt(4) */
    if (sd_e - sd_s < 16 || !(mv[sd_s + 12] == 's' && mv[sd_s + 13] == 'a' && mv[sd_s + 14] == 'm' && mv[sd_s + 15] == 'r')) { AX_FREE(mv); return -10; }

    fixed  = ax_u32(mv + stsz_s + 4);
    ncount = ax_u32(mv + stsz_s + 8);
    nsc    = ax_u32(mv + stsc_s + 4);
    nco    = ax_u32(mv + co_s + 4);
    if (!fixed && stsz_s + 12 + ncount * 4 > stsz_e) { AX_FREE(mv); return -11; }
    if (stsc_s + 8 + nsc * 12 > stsc_e || nsc == 0) { AX_FREE(mv); return -12; }
    if (co_s + 8 + nco * (co64 ? 8 : 4) > co_e) { AX_FREE(mv); return -13; }

    AX_WR((const unsigned char*)"#!AMR\n", 6); wrote = 6;

    /* 3. walk chunks -> samples */
    a = 0; /* current stsc run */
    for (ci = 1; ci <= nco; ci++) {
        unsigned spc, coff;
        while (a + 1 < nsc && ax_u32(mv + stsc_s + 8 + (a + 1) * 12) <= ci) a++;
        spc = ax_u32(mv + stsc_s + 8 + a * 12 + 4);
        coff = co64 ? ax_u32(mv + co_s + 8 + (ci - 1) * 8 + 4) : ax_u32(mv + co_s + 8 + (ci - 1) * 4);
        for (k = 0; k < spc && si < ncount; k++, si++) {
            unsigned sz = fixed ? fixed : ax_u32(mv + stsz_s + 12 + si * 4);
            unsigned char tmp[64];
            if (sz == 0 || sz > 64 || coff + sz > fsize) { AX_FREE(mv); return -14; }
            if (!AX_RD(coff, tmp, sz)) { AX_FREE(mv); return -15; }
            coff += sz;
            if (outn + sz > sizeof(out)) { AX_WR(out, outn); wrote += outn; outn = 0; }
            for (b2 = 0; b2 < sz; b2++) out[outn++] = tmp[b2];
        }
    }
    if (outn) { AX_WR(out, outn); wrote += outn; }
    AX_FREE(mv);
    return (int)wrote;
}
#endif
