/*
 * fqt - 小番茄图片混淆算法复刻 (Windows)
 *
 * 复刻自 Android 应用 io.github.fqt 的 libfqt.so:
 *   gilbert / b / c / c2 / pe1 / pe2 六种像素置换算法
 *
 * 关键实现细节均来自对 libfqt.so 的反编译:
 *   - perm_key   = 0x46038 (key + std::to_string(i) 做哈希/十六进制种子, 再走
 *                  bionic libc 的 srand/rand Fisher-Yates)
 *   - chaos_perm = 0x470dc (logistic 映射 + std::pair<double,size_t> 升序排序)
 *   - gilbert2d  = 0x45b24 (jakubcerveny/gilbert 递归曲线)
 *   - b/c/c2/pe1/pe2 见各自模式函数
 *   - bionic rand = NetBSD random.c (USE_BETTER_RANDOM, TYPE_3)
 *
 * GitHub作者:MadLife77
 */

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <commdlg.h>

#define APP_VERSION L"3.0.0"

#include <shellapi.h>
#include <shlobj.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <wchar.h>
#include <math.h>
#include <setjmp.h>

#define STB_IMAGE_IMPLEMENTATION
#include "stb_image.h"
#define STB_IMAGE_WRITE_IMPLEMENTATION
#include "stb_image_write.h"
#include "jpeglib.h"

/* 模式0(JPG)保存质量; 可通过编译参数 -DJPG_SAVE_QUALITY=n 覆盖 */
#ifndef JPG_SAVE_QUALITY
#define JPG_SAVE_QUALITY 95
#endif
/* 渐进式 JPEG 兼容开关: 0=渐进式(体积更小) 1=baseline(兼容旧解码器) */
/* 定义 FQT_JPEG_BASELINE 可让默认值变为 baseline, 界面仍可切换 */
#ifdef FQT_JPEG_BASELINE
static int g_jpeg_baseline = 1;
#else
static int g_jpeg_baseline = 0;
#endif

/* ======================= bionic libc rand (NetBSD random.c) ============== */
/* 多线程安全: 状态放在调用者提供的 RandState 里, 不用全局变量 */

typedef struct { int32_t state[31]; int fptr, rptr; } RandState;

static int32_t bionic_rand(RandState *rs)
{
    uint32_t sum = (uint32_t)rs->state[rs->fptr] + (uint32_t)rs->state[rs->rptr];
    int32_t v;
    rs->state[rs->fptr] = (int32_t)sum;
    v = (int32_t)((sum >> 1) & 0x7fffffffu);
    if (++rs->fptr >= 31) rs->fptr = 0;
    if (++rs->rptr >= 31) rs->rptr = 0;
    return v;
}

static void bionic_srand(RandState *rs, uint32_t seed)
{
    int i;
    rs->state[0] = (int32_t)seed;
    for (i = 1; i < 31; i++) {
        int32_t x1 = rs->state[i - 1];
        int32_t hi = x1 / 127773;
        int32_t lo = x1 % 127773;
        int32_t t = 16807 * lo - 2836 * hi;
        if (t <= 0) t += 0x7fffffff;
        rs->state[i] = t;
    }
    rs->fptr = 3;
    rs->rptr = 0;
    for (i = 0; i < 310; i++) (void)bionic_rand(rs);
}

/* ============================ perm_key (0x46038) ========================= */

static void perm_key(uint32_t n, const unsigned char *key, size_t keylen,
                     uint32_t *perm, RandState *rs)
{
    size_t i;
    char *buf;
    char digits[24];

    for (i = 0; i < n; i++) perm[i] = (uint32_t)i;
    if (n == 0) return;

    buf = (char *)malloc(keylen + 32);
    if (!buf) return;

    for (i = n - 1; i > 0; i--) {
        size_t v = i, dl = 0, len, k;
        char rev[24];
        uint32_t j;

        do { rev[dl++] = (char)('0' + (v % 10)); v /= 10; } while (v);
        {
            size_t t = 0;
            while (dl) digits[t++] = rev[--dl];
            dl = t;
        }
        memcpy(buf, key, keylen);
        memcpy(buf + keylen, digits, dl);
        len = keylen + dl;

        if (len < 7) {
            uint32_t seed = 0;
            for (k = 0; k < len; k++) seed = seed * 31 + (unsigned char)buf[k];
            bionic_srand(rs, seed);
            j = (uint32_t)(bionic_rand(rs) % (int32_t)(i + 1));
        } else {
            uint64_t hv = 0;
            int ok = 1;
            for (k = 0; k < 7; k++) {
                unsigned char c = (unsigned char)buf[k];
                int d;
                if (c >= '0' && c <= '9') d = c - '0';
                else if (c >= 'a' && c <= 'f') d = c - 'a' + 10;
                else if (c >= 'A' && c <= 'F') d = c - 'A' + 10;
                else { ok = 0; break; }
                hv = hv * 16 + (uint64_t)d;
            }
            if (ok) {
                j = (uint32_t)(hv % (uint64_t)(i + 1));
            } else {
                uint32_t seed = 0;
                for (k = 0; k < len; k++) seed = seed * 31 + (unsigned char)buf[k];
                bionic_srand(rs, seed);
                j = (uint32_t)(bionic_rand(rs) % (int32_t)(i + 1));
            }
        }
        {
            uint32_t t = perm[i];
            perm[i] = perm[j];
            perm[j] = t;
        }
    }
    free(buf);
}

/* ========================== chaos_perm (0x470dc) ========================= */

typedef struct { double v; uint64_t i; } PairD;

static int cmp_pair(const void *pa, const void *pb)
{
    const PairD *a = (const PairD *)pa;
    const PairD *b = (const PairD *)pb;
    if (a->v < b->v) return -1;
    if (a->v > b->v) return 1;
    if (a->i < b->i) return -1;
    if (a->i > b->i) return 1;
    return 0;
}

/* 返回 0 表示种子非法(原实现返回空 vector) */
static int chaos_perm(uint32_t n, double seed, double *next, uint32_t *out)
{
    PairD *a;
    double x;
    uint32_t i;

    if (n == 0 || seed <= 0.0 || seed >= 1.0) return 0;

    a = (PairD *)malloc((size_t)n * sizeof(PairD));
    if (!a) return 0;

    a[0].v = seed;
    a[0].i = 0;
    x = seed;
    for (i = 1; i < n; i++) {
        x = x * 3.9999999 * (1.0 - x);
        a[i].v = x;
        a[i].i = i;
    }
    if (next) {
        if (x > 0.0 && x < 1.0) *next = x;
        else if (x >= 1.0) *next = 0.999999999999999;
        else *next = 1e-15;
    }
    qsort(a, n, sizeof(PairD), cmp_pair);
    for (i = 0; i < n; i++) out[i] = (uint32_t)a[i].i;
    free(a);
    return 1;
}

/* ========================= gilbert2d (0x45b24) =========================== */

typedef struct { int x, y; } Pt;

typedef struct {
    Pt *pts;
    size_t n, cap;
    int overflow;
} PtVec;

static int isgn(int v) { return v > 0 ? 1 : (v < 0 ? -1 : 0); }

static void gilbert_emit(PtVec *v, int x, int y)
{
    if (v->n >= v->cap) { v->overflow = 1; return; }
    v->pts[v->n].x = x;
    v->pts[v->n].y = y;
    v->n++;
}

static void gilbert2d(int x, int y, int ax, int ay, int bx, int by, PtVec *v)
{
    int w, h;
    int dax, day, dbx, dby;
    int ax2, ay2, bx2, by2, w2, h2;

    if (v->overflow) return;

    w = abs(ax + ay);
    h = abs(bx + by);
    dax = isgn(ax); day = isgn(ay);
    dbx = isgn(bx); dby = isgn(by);

    if (h == 1) {
        int i;
        for (i = 0; i < w; i++) {
            gilbert_emit(v, x, y);
            x += dax; y += day;
        }
        return;
    }
    if (w == 0) return;
    if (w == 1) {
        int i;
        for (i = 0; i < h; i++) {
            gilbert_emit(v, x, y);
            x += dbx; y += dby;
        }
        return;
    }

    /* JS Math.floor(v/2): 负数向 -inf 取整, C 的 /2 向零截断;
       算术右移与 Math.floor 等价, 否则负奇数差 1 会改变曲线布局 */
    ax2 = ax >> 1; ay2 = ay >> 1;
    bx2 = bx >> 1; by2 = by >> 1;
    w2 = abs(ax2 + ay2);
    h2 = abs(bx2 + by2);

    if (2 * w > 3 * h) {
        if ((w2 % 2) && (w > 2)) { ax2 += dax; ay2 += day; }
        gilbert2d(x, y, ax2, ay2, bx, by, v);
        gilbert2d(x + ax2, y + ay2, ax - ax2, ay - ay2, bx, by, v);
    } else {
        if ((h2 % 2) && (h > 2)) { bx2 += dbx; by2 += dby; }
        gilbert2d(x, y, bx2, by2, ax2, ay2, v);
        gilbert2d(x + bx2, y + by2, ax, ay, bx - bx2, by - by2, v);
        gilbert2d(x + (ax - dax) + (bx2 - dbx),
                  y + (ay - day) + (by2 - dby),
                  -bx2, -by2, -(ax - ax2), -(ay - ay2), v);
    }
}

/* ============================== 六种模式 ================================ */

/* 0: gilbert  1: b  2: c  3: c2  4: pe1  5: pe2 */

static int mode_gilbert(uint32_t *src, uint32_t *dst, int w, int h, int stride,
                        int reverse)
{
    size_t N = (size_t)w * h;
    PtVec v;
    int64_t off;
    size_t m, i;

    if (w <= 0 || h <= 0) return 0;

    v.pts = (Pt *)malloc(N * sizeof(Pt));
    if (!v.pts) return 1;
    v.n = 0; v.cap = N; v.overflow = 0;

    if (w < h) gilbert2d(0, 0, 0, h, w, 0, &v);
    else       gilbert2d(0, 0, w, 0, 0, h, &v);

    if (v.overflow || v.n == 0) { free(v.pts); return 1; }

    /* 对齐 JS Math.round((Math.sqrt(5)-1)/2 * width * height):
       同样的运算顺序 (double 乘法不保证可交换结合), 四舍五入而非截断 */
    off = (int64_t)((sqrt(5.0) - 1.0) / 2.0 * (double)w * (double)h + 0.5);
    off %= (int64_t)N;
    if (off < 0) off += (int64_t)N;

    m = v.n < N ? v.n : N;
    for (i = 0; i < m; i++) {
        size_t k = (size_t)((off + (int64_t)i) % (int64_t)m);
        Pt a = v.pts[i];
        Pt b = v.pts[k];
        size_t si, di;
        if (a.x < 0 || a.x >= w || a.y < 0 || a.y >= h) continue;
        if (b.x < 0 || b.x >= w || b.y < 0 || b.y >= h) continue;
        si = (size_t)a.y * stride + a.x;
        di = (size_t)b.y * stride + b.x;
        if (!reverse) dst[di] = src[si];
        else          dst[si] = src[di];
    }
    free(v.pts);
    return 0;
}

static int mode_block(uint32_t *src, uint32_t *dst, int w, int h, int stride,
                      const unsigned char *key, size_t keylen, int bw, int bh,
                      int reverse, RandState *rs)
{
    int paddedW, paddedH, numCols, numRows;
    uint32_t *permA, *permB;
    int X, Y;

    if (w <= 0 || h <= 0) return 0;
    if (bw <= 0 || bh <= 0) return 1;

    paddedW = ((w + bw - 1) / bw) * bw;
    paddedH = ((h + bh - 1) / bh) * bh;
    if (paddedW == 0 || paddedH == 0) return 0;

    numCols = paddedW / bw;
    numRows = paddedH / bh;

    permA = (uint32_t *)malloc((size_t)bw * 4);
    permB = (uint32_t *)malloc((size_t)bh * 4);
    if (!permA || !permB) { free(permA); free(permB); return 1; }
    perm_key((uint32_t)bw, key, keylen, permA, rs);
    perm_key((uint32_t)bh, key, keylen, permB, rs);

    for (X = 0; X < paddedW; X++) {
        for (Y = 0; Y < paddedH; Y++) {
            int64_t a, b;
            int t;
            int ai, bi;
            size_t di, li;

            t = (Y / numRows) % bh;
            a = ((int64_t)numCols * permA[t] + X) % paddedW;

            t = (int)(a / numCols) % bw;
            a = (int64_t)numCols * permA[t] + (a % numCols);

            t = (int)(a / numCols) % bh;
            b = ((int64_t)numRows * permB[t] + Y) % paddedH;

            t = (int)(b / numRows) % bh;
            b = (int64_t)numRows * permB[t] + (b % numRows);

            ai = (int)(a % w);
            bi = (int)(b % h);
            di = (size_t)bi * stride + ai;
            li = (size_t)Y * stride + X;

            if (X < w && Y < h) {
                if (!reverse) dst[di] = src[li];
                else          dst[li] = src[di];
            }
        }
    }
    free(permA);
    free(permB);
    return 0;
}

static int mode_c(uint32_t *src, uint32_t *dst, int w, int h, int stride,
                  const unsigned char *key, size_t keylen, int reverse,
                  RandState *rs)
{
    uint32_t *px, *py;
    int x, y;

    if (w <= 0 || h <= 0) return 0;
    px = (uint32_t *)malloc((size_t)w * 4);
    py = (uint32_t *)malloc((size_t)h * 4);
    if (!px || !py) { free(px); free(py); return 1; }
    perm_key((uint32_t)w, key, keylen, px, rs);
    perm_key((uint32_t)h, key, keylen, py, rs);

    for (y = 0; y < h; y++) {
        for (x = 0; x < w; x++) {
            int X = (int)px[(px[y % w] + x) % w];
            int Y = (int)py[(py[X % h] + y) % h];
            size_t di = (size_t)Y * stride + X;
            size_t si = (size_t)y * stride + x;
            if (!reverse) dst[di] = src[si];
            else          dst[si] = src[di];
        }
    }
    free(px);
    free(py);
    return 0;
}

static int mode_c2(uint32_t *src, uint32_t *dst, int w, int h, int stride,
                   const unsigned char *key, size_t keylen, int reverse,
                   RandState *rs)
{
    uint32_t *px;
    int x, y;

    if (w <= 0 || h <= 0) return 0;
    px = (uint32_t *)malloc((size_t)w * 4);
    if (!px) return 1;
    perm_key((uint32_t)w, key, keylen, px, rs);

    for (y = 0; y < h; y++) {
        for (x = 0; x < w; x++) {
            int X = (int)px[(px[y % w] + x) % w];
            size_t di = (size_t)y * stride + X;
            size_t si = (size_t)y * stride + x;
            if (!reverse) dst[di] = src[si];
            else          dst[si] = src[di];
        }
    }
    free(px);
    return 0;
}

static int mode_pe1(uint32_t *src, uint32_t *dst, int w, int h, int stride,
                    double d, int reverse)
{
    uint32_t *perm;
    int x, y;

    if (w <= 0 || h <= 0) return 0;
    perm = (uint32_t *)malloc((size_t)w * 4);
    if (!perm) return 1;
    if (!chaos_perm((uint32_t)w, d, NULL, perm)) { free(perm); return 2; }

    for (y = 0; y < h; y++) {
        size_t base = (size_t)y * stride;
        for (x = 0; x < w; x++) {
            size_t di = base + perm[x];
            size_t si = base + x;
            if (!reverse) dst[di] = src[si];
            else          dst[si] = src[di];
        }
    }
    free(perm);
    return 0;
}

static int mode_pe2(uint32_t *src, uint32_t *dst, int w, int h, int stride,
                    double d, int reverse)
{
    uint32_t *temp;
    int col, row, x, y;
    double seed;
    uint32_t *perm;

    if (w <= 0 || h <= 0) return 0;
    temp = (uint32_t *)calloc((size_t)w * h, 4);
    if (!temp) return 1;

    if (!reverse) {
        perm = (uint32_t *)malloc((size_t)h * 4);
        if (!perm) { free(temp); return 1; }
        seed = d;
        for (col = 0; col < w; col++) {
            if (!chaos_perm((uint32_t)h, seed, &seed, perm)) { free(perm); free(temp); return 2; }
            for (y = 0; y < h; y++)
                temp[(size_t)col + (size_t)perm[y] * w] = src[(size_t)y * stride + col];
        }
        free(perm);

        perm = (uint32_t *)malloc((size_t)w * 4);
        if (!perm) { free(temp); return 1; }
        seed = d;
        for (row = 0; row < h; row++) {
            if (!chaos_perm((uint32_t)w, seed, &seed, perm)) { free(perm); free(temp); return 2; }
            for (x = 0; x < w; x++)
                dst[(size_t)row * stride + perm[x]] = temp[(size_t)row * w + x];
        }
        free(perm);
    } else {
        perm = (uint32_t *)malloc((size_t)w * 4);
        if (!perm) { free(temp); return 1; }
        seed = d;
        for (row = 0; row < h; row++) {
            if (!chaos_perm((uint32_t)w, seed, &seed, perm)) { free(perm); free(temp); return 2; }
            for (x = 0; x < w; x++)
                temp[(size_t)row * w + x] = src[(size_t)row * stride + perm[x]];
        }
        free(perm);

        perm = (uint32_t *)malloc((size_t)h * 4);
        if (!perm) { free(temp); return 1; }
        seed = d;
        for (col = 0; col < w; col++) {
            if (!chaos_perm((uint32_t)h, seed, &seed, perm)) { free(perm); free(temp); return 2; }
            for (y = 0; y < h; y++)
                dst[(size_t)y * stride + col] = temp[(size_t)col + (size_t)perm[y] * w];
        }
        free(perm);
    }
    free(temp);
    return 0;
}

/* 运行模式; 返回 0 成功, 2 参数非法, 1 其他错误 */
static int run_mode(uint32_t *src, uint32_t *dst, int w, int h,
                    int mode, const unsigned char *key, size_t keylen,
                    double param, int reverse, RandState *rs)
{
    int stride = w;
    switch (mode) {
    case 0: return mode_gilbert(src, dst, w, h, stride, reverse);
    case 1: return mode_block(src, dst, w, h, stride, key, keylen, 32, 32, reverse, rs);
    case 2: return mode_c(src, dst, w, h, stride, key, keylen, reverse, rs);
    case 3: return mode_c2(src, dst, w, h, stride, key, keylen, reverse, rs);
    case 4: return mode_pe1(src, dst, w, h, stride, param, reverse);
    case 5: return mode_pe2(src, dst, w, h, stride, param, reverse);
    default: return 1;
    }
}

/* ============================== 工具函数 ================================ */

/* 读取 JPEG 的 EXIF Orientation (1~8), 非 JPEG/无 EXIF 返回 1 */
static int jpeg_exif_orientation(const wchar_t *path)
{
    FILE *f = _wfopen(path, L"rb");
    unsigned char *buf;
    size_t n, pos;
    int result = 1;

    if (!f) return 1;
    buf = (unsigned char *)malloc(65536);
    if (!buf) { fclose(f); return 1; }
    n = fread(buf, 1, 65536, f);
    fclose(f);
    if (n < 4 || buf[0] != 0xFF || buf[1] != 0xD8) { free(buf); return 1; }

    pos = 2;
    while (pos + 4 <= n) {
        unsigned char marker;
        unsigned len;
        if (buf[pos] != 0xFF) { pos++; continue; }
        while (pos < n && buf[pos] == 0xFF) pos++;
        if (pos >= n) break;
        marker = buf[pos++];
        if (marker == 0x00) continue;
        if (marker == 0xD8 || marker == 0x01 ||
            (marker >= 0xD0 && marker <= 0xD7)) continue;
        if (marker == 0xDA || marker == 0xD9) break;
        if (pos + 2 > n) break;
        len = ((unsigned)buf[pos] << 8) | buf[pos + 1];
        if (len < 2 || pos + len > n) break;

        if (marker == 0xE1 && len >= 8 &&
            memcmp(buf + pos + 2, "Exif\0\0", 6) == 0) {
            size_t t = pos + 2 + 6;   /* TIFF 头 */
            size_t base, dir, e;
            int le;
            unsigned short cnt, k;
            uint32_t off;

            if (t + 8 > n) break;
            if (buf[t] == 'I' && buf[t + 1] == 'I') le = 1;
            else if (buf[t] == 'M' && buf[t + 1] == 'M') le = 0;
            else break;
            base = t;
            if (le)
                off = (uint32_t)buf[t + 4] | ((uint32_t)buf[t + 5] << 8) |
                      ((uint32_t)buf[t + 6] << 16) | ((uint32_t)buf[t + 7] << 24);
            else
                off = ((uint32_t)buf[t + 4] << 24) | ((uint32_t)buf[t + 5] << 16) |
                      ((uint32_t)buf[t + 6] << 8) | (uint32_t)buf[t + 7];
            dir = base + off;
            if (dir + 2 > n) break;
            cnt = le ? (unsigned short)(buf[dir] | (buf[dir + 1] << 8))
                     : (unsigned short)((buf[dir] << 8) | buf[dir + 1]);
            e = dir + 2;
            for (k = 0; k < cnt; k++, e += 12) {
                unsigned short tag, typ;
                uint32_t count;
                if (e + 12 > n) break;
                tag = le ? (unsigned short)(buf[e] | (buf[e + 1] << 8))
                         : (unsigned short)((buf[e] << 8) | buf[e + 1]);
                if (tag != 0x0112) continue;
                typ = le ? (unsigned short)(buf[e + 2] | (buf[e + 3] << 8))
                         : (unsigned short)((buf[e + 2] << 8) | buf[e + 3]);
                if (le)
                    count = (uint32_t)buf[e + 4] | ((uint32_t)buf[e + 5] << 8) |
                            ((uint32_t)buf[e + 6] << 16) | ((uint32_t)buf[e + 7] << 24);
                else
                    count = ((uint32_t)buf[e + 4] << 24) | ((uint32_t)buf[e + 5] << 16) |
                            ((uint32_t)buf[e + 6] << 8) | (uint32_t)buf[e + 7];
                if (typ == 3 && count == 1) {
                    unsigned short val = le
                        ? (unsigned short)(buf[e + 8] | (buf[e + 9] << 8))
                        : (unsigned short)((buf[e + 8] << 8) | buf[e + 9]);
                    if (val >= 1 && val <= 8) result = val;
                }
                break;
            }
            break;
        }
        pos += len;
    }
    free(buf);
    return result;
}

/* 按 EXIF Orientation 旋转/镜像 RGBA 像素 (返回新缓冲, 原缓冲已释放) */
static unsigned char *apply_exif_orientation(unsigned char *pix, int *w, int *h,
                                             int orient)
{
    int ow = *w, oh = *h, nw = ow, nh = oh, x, y;
    uint32_t *src = (uint32_t *)pix;
    uint32_t *dst;

    if (orient <= 1 || orient > 8) return pix;
    if (orient >= 5) { nw = oh; nh = ow; }
    dst = (uint32_t *)malloc((size_t)nw * nh * 4);
    if (!dst) return pix;
    for (y = 0; y < oh; y++) {
        for (x = 0; x < ow; x++) {
            int dx, dy;
            switch (orient) {
            case 2: dx = ow - 1 - x; dy = y; break;              /* 水平镜像 */
            case 3: dx = ow - 1 - x; dy = oh - 1 - y; break;     /* 旋转 180 */
            case 4: dx = x; dy = oh - 1 - y; break;              /* 垂直镜像 */
            case 5: dx = y; dy = x; break;                       /* 转置 */
            case 6: dx = oh - 1 - y; dy = x; break;              /* 顺时针 90 */
            case 7: dx = oh - 1 - y; dy = ow - 1 - x; break;     /* 反转置 */
            case 8: dx = y; dy = ow - 1 - x; break;              /* 逆时针 90 */
            default: dx = x; dy = y; break;
            }
            dst[(size_t)dy * nw + dx] = src[(size_t)y * ow + x];
        }
    }
    free(src);
    *w = nw;
    *h = nh;
    return (unsigned char *)dst;
}

/* stb_image 内部用 fopen (ANSI 代码页), 中文路径会打不开;
   这里统一用 _wfopen 打开, 再交给 stb 的 FILE* 接口 */
static unsigned char *load_image_w(const wchar_t *path, int *w, int *h)
{
    FILE *f = _wfopen(path, L"rb");
    unsigned char *d;
    int orient;
    if (!f) return NULL;
    d = stbi_load_from_file(f, w, h, NULL, 4);
    fclose(f);
    if (!d) return NULL;
    orient = jpeg_exif_orientation(path);
    if (orient > 1) d = apply_exif_orientation(d, w, h, orient);
    return d;
}

static void file_write_cb(void *ctx, void *data, int size)
{
    fwrite(data, 1, (size_t)size, (FILE *)ctx);
}

static int write_png_w(const wchar_t *path, int w, int h, const void *pix)
{
    FILE *f = _wfopen(path, L"wb");
    int ok;
    if (!f) return 0;
    ok = stbi_write_png_to_func(file_write_cb, f, w, h, 4, pix, w * 4);
    if (ok && ferror(f)) ok = 0;          /* 回调里的 fwrite 失败不会反馈给 stb */
    if (fclose(f) != 0) ok = 0;           /* 关闭时刷盘失败 (如磁盘满) */
    if (!ok) _wremove(path);              /* 删除可能被截断的残留文件 */
    return ok;
}

/* ---- JPEG 编码: libjpeg-turbo 优化哈夫曼 + 渐进式, 失败时回退 stb ---- */

typedef struct {
    struct jpeg_error_mgr pub;
    jmp_buf jb;
} JpgErr;

static void jpg_error_exit(j_common_ptr cinfo)
{
    JpgErr *e = (JpgErr *)cinfo->err;
    longjmp(e->jb, 1);
}

static int write_jpg_libjpeg(const wchar_t *path, int w, int h,
                             const unsigned char *rgb)
{
    struct jpeg_compress_struct cinfo;
    JpgErr jerr;
    unsigned char *mem = NULL;
    unsigned long memsz = 0;
    FILE *f;
    int ok;

    memset(&cinfo, 0, sizeof(cinfo));
    cinfo.err = jpeg_std_error(&jerr.pub);
    jerr.pub.error_exit = jpg_error_exit;
    if (setjmp(jerr.jb)) {
        jpeg_destroy_compress(&cinfo);
        free(mem);
        return 0;
    }
    jpeg_create_compress(&cinfo);
    jpeg_mem_dest(&cinfo, &mem, &memsz);

    cinfo.image_width = (JDIMENSION)w;
    cinfo.image_height = (JDIMENSION)h;
    cinfo.input_components = 3;
    cinfo.in_color_space = JCS_RGB;
    jpeg_set_defaults(&cinfo);
    jpeg_set_quality(&cinfo, JPG_SAVE_QUALITY, TRUE);
    /* 4:4:4: 不缩减色度, 与原先 stb q95 的行为保持一致 */
    cinfo.comp_info[0].h_samp_factor = 1;
    cinfo.comp_info[0].v_samp_factor = 1;
    cinfo.comp_info[1].h_samp_factor = 1;
    cinfo.comp_info[1].v_samp_factor = 1;
    cinfo.comp_info[2].h_samp_factor = 1;
    cinfo.comp_info[2].v_samp_factor = 1;
    /* 优化哈夫曼表只改变熵编码, 解码像素与标准表完全一致 */
    cinfo.optimize_coding = TRUE;
    if (!g_jpeg_baseline) {
        /* 渐进式同样只改变熵编码顺序, 解码像素与 baseline 完全一致;
           顶栏「兼容 JPEG」可切换为 baseline */
        jpeg_simple_progression(&cinfo);
    }
    jpeg_start_compress(&cinfo, TRUE);
    while (cinfo.next_scanline < cinfo.image_height) {
        JSAMPROW row = (JSAMPROW)(rgb + (size_t)cinfo.next_scanline * (size_t)w * 3);
        jpeg_write_scanlines(&cinfo, &row, 1);
    }
    jpeg_finish_compress(&cinfo);
    jpeg_destroy_compress(&cinfo);

    f = _wfopen(path, L"wb");
    if (!f) { free(mem); return 0; }
    ok = (fwrite(mem, 1, (size_t)memsz, f) == (size_t)memsz);
    if (ok && ferror(f)) ok = 0;
    if (fclose(f) != 0) ok = 0;
    free(mem);
    if (!ok) _wremove(path);
    return ok;
}

static int write_jpg_w(const wchar_t *path, int w, int h, const void *pix)
{
    FILE *f;
    int ok;
    unsigned char *rgb;
    const unsigned char *s = (const unsigned char *)pix;
    size_t n, i;

    if (w <= 0 || h <= 0) return 0;
    n = (size_t)w * h;
    rgb = (unsigned char *)malloc(n * 3);
    if (!rgb) return 0;
    /* JPEG 不支持 alpha: 先把 RGBA 合成到白底, 与界面预览一致, 避免透明区变黑 */
    for (i = 0; i < n; i++) {
        unsigned a = s[i * 4 + 3];
        if (a == 255) {
            rgb[i * 3]     = s[i * 4];
            rgb[i * 3 + 1] = s[i * 4 + 1];
            rgb[i * 3 + 2] = s[i * 4 + 2];
        } else {
            rgb[i * 3]     = (unsigned char)((s[i * 4]     * a + 255u * (255u - a)) / 255u);
            rgb[i * 3 + 1] = (unsigned char)((s[i * 4 + 1] * a + 255u * (255u - a)) / 255u);
            rgb[i * 3 + 2] = (unsigned char)((s[i * 4 + 2] * a + 255u * (255u - a)) / 255u);
        }
    }
    if (write_jpg_libjpeg(path, w, h, rgb)) {
        free(rgb);
        return 1;
    }
    /* libjpeg 编码失败时回退 stb, 保证仍能保存 */
    f = _wfopen(path, L"wb");
    if (!f) { free(rgb); return 0; }
    ok = stbi_write_jpg_to_func(file_write_cb, f, w, h, 3, rgb, JPG_SAVE_QUALITY);
    if (ok && ferror(f)) ok = 0;
    if (fclose(f) != 0) ok = 0;
    if (!ok) _wremove(path);
    free(rgb);
    return ok;
}

/* Java 的 GetStringUTFChars 采用 modified UTF-8 */
static int utf16_to_mutf8(const wchar_t *s, unsigned char *out, int cap)
{
    int n = 0;
    for (; *s; s++) {
        unsigned int c = (unsigned int)(unsigned short)*s;
        if (c < 0x80) {
            if (n + 1 > cap) break;
            out[n++] = (unsigned char)c;
        } else if (c < 0x800) {
            if (n + 2 > cap) break;
            out[n++] = (unsigned char)(0xC0 | (c >> 6));
            out[n++] = (unsigned char)(0x80 | (c & 0x3F));
        } else {
            if (n + 3 > cap) break;
            out[n++] = (unsigned char)(0xE0 | (c >> 12));
            out[n++] = (unsigned char)(0x80 | ((c >> 6) & 0x3F));
            out[n++] = (unsigned char)(0x80 | (c & 0x3F));
        }
    }
    return n;
}

/* 处理一张图片; out_png 为输出路径宽字符 */
static int process_file(const wchar_t *inpath, const wchar_t *outpath,
                        int mode, const unsigned char *key, size_t keylen,
                        double param, int reverse, int *ow, int *oh,
                        wchar_t *errbuf, int errcap)
{
    int w, h;
    unsigned char *data;
    uint32_t *src, *dst;
    size_t n;
    int rc;
    RandState rs;

    data = load_image_w(inpath, &w, &h);
    if (!data) {
        swprintf(errbuf, errcap, L"无法读取图片 (支持 PNG/JPG/BMP/GIF 等)\n%ls", inpath);
        return 1;
    }
    if (w <= 0 || h <= 0 || w > 30000 || h > 30000) {
        stbi_image_free(data);
        swprintf(errbuf, errcap, L"图片尺寸不支持: %dx%d", w, h);
        return 1;
    }

    n = (size_t)w * h;
    src = (uint32_t *)malloc(n * 4);
    dst = (uint32_t *)malloc(n * 4);
    if (!src || !dst) {
        free(src); free(dst); stbi_image_free(data);
        swprintf(errbuf, errcap, L"内存不足");
        return 1;
    }
    memcpy(src, data, n * 4);
    memcpy(dst, data, n * 4);   /* 与 App 一致: 目标 Bitmap 是源图的副本 */
    stbi_image_free(data);

    rc = run_mode(src, dst, w, h, mode, key, keylen, param, reverse, &rs);
    free(src);

    if (rc == 2) {
        free(dst);
        swprintf(errbuf, errcap, L"参数非法: 混沌模式要求参数在 0 与 1 之间 (不含 0/1)");
        return 1;
    }
    if (rc != 0) {
        free(dst);
        swprintf(errbuf, errcap, L"处理失败 (模式 %d)", mode);
        return 1;
    }

    if (!write_png_w(outpath, w, h, dst)) {
        free(dst);
        swprintf(errbuf, errcap, L"无法写入文件:\n%ls", outpath);
        return 1;
    }
    free(dst);
    *ow = w; *oh = h;
    return 0;
}

/* ================================ GUI =================================== */

#define MAX_IMGS 2048
#define CLIENT_W 720
#define CLIENT_H 900
#define MIN_CLIENT_W 480
#define MIN_CLIENT_H 600
#define THUMB 56
#define SLOT (THUMB + 8)        /* 缩略图槽位间距 */
#define STRIP_Y 704
#define STRIP_X 16
#define STRIP_W (CLIENT_W - 2 * STRIP_X)
#define SCROLL_Y (STRIP_Y + THUMB)   /* 紧贴缩略图下沿, 与按钮行之间不留空白 */
#define SCROLL_H 24
#define IDI_APPICON 101
#define WM_BATCHDONE (WM_APP + 1)
#define WM_LOADDONE  (WM_APP + 2)
#define WM_SAVEDONE  (WM_APP + 3)
#define TIMER_PROG 1
#define TIMER_TOAST 2

#define COL_TOPBAR  RGB(31, 31, 44)
#define COL_BG      RGB(240, 240, 245)
#define COL_TEXT    RGB(60, 60, 72)
#define COL_SUB     RGB(130, 130, 145)
#define COL_ACCENT  RGB(118, 94, 242)

#define CLR_HUNXIAO RGB(118, 94, 242)
#define CLR_JIE     RGB(66, 165, 245)
#define CLR_REMOVE  RGB(239, 83, 80)
#define CLR_RESTORE RGB(129, 199, 132)
#define CLR_SAVE    RGB(102, 187, 106)

/* ---- 窗口缩放: 设计尺寸 720x900, 实际窗口等比放大 (最小=设计尺寸) ---- */
static double g_sx = 1.0, g_sy = 1.0;
static UINT g_dpi = 96;   /* 系统/窗口 DPI, 用于初始窗口与最小尺寸 */
#define LX(x) ((int)((x) * g_sx + 0.5))
#define LY(y) ((int)((y) * g_sy + 0.5))
/* 物理坐标 -> 逻辑坐标 (命中测试用) */
#define PX2L(x) ((int)((x) / g_sx))
#define PY2L(y) ((int)((y) / g_sy))

/* 按钮 id: 110 混淆 111 解混淆 112 移除 113 还原 114 存本图
           120-124 对应的“全部”按钮  130 添加图片  131/132 缩略图翻页 */

typedef struct {
    wchar_t path[MAX_PATH];
    int w, h;
    uint32_t *pix;   /* 当前像素 (RGBA) */
    uint32_t *orig;  /* 最初载入的像素, 供“还原” */
    int fail;        /* 上一次批处理是否失败 (缩略图标红) */
    int last_op;     /* 最后一次操作: 0=未处理 1=混淆 2=解混淆 (保存命名用) */
    HBITMAP thumb;   /* 缓存的缩略图 DIB (THUMB x THUMB 预乘 alpha), NULL 需重建 */
} ImgItem;

static ImgItem g_imgs[MAX_IMGS];
static int g_count = 0, g_cur = -1;
static int g_scroll_px = 0;   /* 缩略图栏水平滚动偏移 (像素) */
static DWORD g_last_ms = 0;
static HWND g_hwnd, g_combo, g_key, g_btn_add, g_scroll;
static HFONT g_font, g_font_title, g_font_small;
/* 预览图 DIB 缓存 (当前图的预乘 alpha 全尺寸位图, 避免每次重绘都逐像素混合) */
static HBITMAP g_preview_bmp = NULL;
static int g_preview_k = -1;
static uint32_t *g_preview_pixptr = NULL;
/* 预览缩放: 鼠标滚轮以鼠标位置为锚点放大/缩小, 相对适配尺寸 20%~800% */
static double g_zoom = 1.0;
static int g_zoom_pan_x = 0, g_zoom_pan_y = 0;   /* 放大时相对预览区的偏移 */
static int g_zoom_img = -1;                       /* 缩放所属图片下标, 切图时重置 */
#define ZOOM_MIN 0.2
#define ZOOM_MAX 8.0
/* 双缓冲后备缓冲区 (按窗口大小复用) */
static HDC g_buf_dc = NULL;
static HBITMAP g_buf_bmp = NULL;
static HGDIOBJ g_buf_old = NULL;   /* 创建后备位图前 DC 中的原始位图, 删除前需换回 */
static int g_buf_w = 0, g_buf_h = 0;
static int g_cpu = 1;        /* 逻辑处理器数 */
static int g_tc = 1;         /* 线程选择: 0=全部 1=一半(默认) 2=单线程 */

/* 缩略图栏拖动状态 */
static int g_dragging = 0, g_drag_moved = 0;
static int g_drag_x0 = 0, g_drag_y0 = 0, g_drag_scroll0 = 0;

/* 批处理/载入/导出进度状态: 0 空闲 1 处理中 2 已完成 3 载入中 4 导出中 */
static int g_prog_state = 0;
static int g_prog_total = 0, g_prog_fail = 0;
static int g_prog_is_load = 0;      /* 状态 2 的完成提示用“载入完成” */
static int g_prog_is_save = 0;      /* 状态 2 的完成提示用“导出完成” */
static volatile LONG g_prog_done = 0;
static volatile LONG g_cancel = 0;          /* 用户按 Esc 请求取消 */
static volatile LONG g_prog_canceled = 0;   /* 本次操作已取消 */

/* 保存结果气泡: 显示在顶栏下方右侧空白区, 自动消失 (不弹窗、不响铃) */
static wchar_t g_toast_text[512];
static int g_toast_err = 0;

/* 处理中(1) / 载入中(3) / 导出中(4) 期间禁止交互操作 */
static int ui_busy(void) { return g_prog_state == 1 || g_prog_state == 3 ||
                                   g_prog_state == 4; }

/* “使用默认路径保存”开关: 状态缓存在注册表, 下次启动恢复 */
static int g_use_default_path = 0;
#define REG_APP_KEY L"Software\\MadLife77\\XiaoFanQie"

static void load_use_default_path(void)
{
    HKEY k;
    DWORD v = 0, sz = sizeof(v), type = 0;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, REG_APP_KEY, 0, KEY_READ, &k) == ERROR_SUCCESS) {
        if (RegQueryValueExW(k, L"DefaultSavePath", NULL, &type,
                             (BYTE *)&v, &sz) == ERROR_SUCCESS && type == REG_DWORD)
            g_use_default_path = v ? 1 : 0;
        RegCloseKey(k);
    }
}

static void save_use_default_path(void)
{
    HKEY k;
    DWORD v = (DWORD)g_use_default_path;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, REG_APP_KEY, 0, NULL, 0,
                        KEY_WRITE, NULL, &k, NULL) == ERROR_SUCCESS) {
        RegSetValueExW(k, L"DefaultSavePath", 0, REG_DWORD,
                       (const BYTE *)&v, sizeof(v));
        RegCloseKey(k);
    }
}

/* “线程”选择: 0=全部 1=一半(默认) 2=单线程, 记忆到注册表 */
static void load_thread_mode(void)
{
    HKEY k;
    DWORD v = 1, sz = sizeof(v), type = 0;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, REG_APP_KEY, 0, KEY_READ, &k) == ERROR_SUCCESS) {
        if (RegQueryValueExW(k, L"ThreadMode", NULL, &type,
                             (BYTE *)&v, &sz) == ERROR_SUCCESS &&
            type == REG_DWORD && v <= 2)
            g_tc = (int)v;
        RegCloseKey(k);
    }
}

static void save_thread_mode(void)
{
    HKEY k;
    DWORD v = (DWORD)g_tc;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, REG_APP_KEY, 0, NULL, 0,
                        KEY_WRITE, NULL, &k, NULL) == ERROR_SUCCESS) {
        RegSetValueExW(k, L"ThreadMode", 0, REG_DWORD,
                       (const BYTE *)&v, sizeof(v));
        RegCloseKey(k);
    }
}

/* “兼容 JPEG”(baseline) 开关: 状态缓存在注册表 */
static void load_jpeg_baseline(void)
{
    HKEY k;
    DWORD v = 0, sz = sizeof(v), type = 0;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, REG_APP_KEY, 0, KEY_READ, &k) == ERROR_SUCCESS) {
        if (RegQueryValueExW(k, L"JpegBaseline", NULL, &type,
                             (BYTE *)&v, &sz) == ERROR_SUCCESS && type == REG_DWORD)
            g_jpeg_baseline = v ? 1 : 0;
        RegCloseKey(k);
    }
}

static void save_jpeg_baseline(void)
{
    HKEY k;
    DWORD v = (DWORD)g_jpeg_baseline;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, REG_APP_KEY, 0, NULL, 0,
                        KEY_WRITE, NULL, &k, NULL) == ERROR_SUCCESS) {
        RegSetValueExW(k, L"JpegBaseline", 0, REG_DWORD,
                       (const BYTE *)&v, sizeof(v));
        RegCloseKey(k);
    }
}

/* ---- 保存结果气泡: 顶栏下方右侧空白区 (红框处), 自动消失 ---- */

static void toast_rect(HWND hwnd, RECT *r)
{
    RECT cr;
    GetClientRect(hwnd, &cr);
    r->right = cr.right - LX(16);
    r->left = r->right - LX(208);
    /* 避开模式下拉框子窗口, 否则气泡会被下拉框遮挡 */
    if (r->left < LX(498)) r->left = LX(498);
    if (r->left > r->right - LX(120)) r->left = r->right - LX(120);
    r->top = LY(104);
    r->bottom = r->top + LY(80);
}

static void show_toast(const wchar_t *text, int err)
{
    if (!g_hwnd || !text) return;
    wcsncpy(g_toast_text, text, 511);
    g_toast_text[511] = 0;
    g_toast_err = err;
    KillTimer(g_hwnd, TIMER_TOAST);
    /* 成功提示 3.6 秒, 失败提示 5.2 秒; 不使用系统提示音 */
    SetTimer(g_hwnd, TIMER_TOAST, err ? 5200 : 3600, NULL);
    InvalidateRect(g_hwnd, NULL, FALSE);
}

/* 单张保存成功: 只显示文件名, 过长截断, 避免撑破小气泡 */
static void toast_saved_file(const wchar_t *name)
{
    const wchar_t *leaf = wcsrchr(name, L'\\');
    wchar_t shown[28], msg[MAX_PATH + 32];
    size_t n, i;
    leaf = leaf ? leaf + 1 : name;
    n = wcslen(leaf);
    /* 新命名 【混淆】_YYYYMMDD_HHMMSS.jpg 共 24~25 个字符, 完整显示 */
    if (n > 25) {
        for (i = 0; i < 24; i++) shown[i] = leaf[i];
        shown[24] = L'…';
        shown[25] = 0;
    } else {
        wcsncpy(shown, leaf, 27);
        shown[27] = 0;
    }
    swprintf(msg, MAX_PATH + 32, L"已保存\n%ls", shown);
    show_toast(msg, 0);
}

static void refresh_ui(void);

static const wchar_t *kModeNames[] = {
    L"空间曲线混淆 (番茄图)",
    L"方块混淆 (B)",
    L"像素混淆 (C)",
    L"行像素混淆 (C2)",
    L"兼容PE: 行模式 (PE1)",
    L"兼容PE: 行+列 (PE2)"
};

static int get_mode(void)
{
    int m = (int)SendMessageW(g_combo, CB_GETCURSEL, 0, 0);
    return m < 0 ? 0 : m;
}

static size_t get_key(unsigned char *out, int cap)
{
    wchar_t w[512];
    GetWindowTextW(g_key, w, 512);
    return (size_t)utf16_to_mutf8(w, out, cap);
}

/* PE1/PE2 的种子直接从“密钥”框解析 (默认 0.666) */
static double get_param(void)
{
    wchar_t w[64], *e;
    double v;
    GetWindowTextW(g_key, w, 64);
    if (!w[0]) return 0.666;
    v = wcstod(w, &e);
    return (e && *e == 0) ? v : 0.666;
}

static void file_stem(const wchar_t *path, wchar_t *out, int cap)
{
    const wchar_t *s = wcsrchr(path, L'\\');
    const wchar_t *dot;
    size_t n;
    s = s ? s + 1 : path;
    dot = wcsrchr(s, L'.');
    n = dot ? (size_t)(dot - s) : wcslen(s);
    if (n >= (size_t)cap) n = (size_t)cap - 1;
    wcsncpy(out, s, n);
    out[n] = 0;
    if (!out[0]) wcscpy(out, L"image");
}

/* ---- 大批量图片异步载入 (后台线程 + 进度提示, 避免 UI 卡死) ---- */

typedef struct { int n; wchar_t (*paths)[MAX_PATH]; } PathList;

static int pathlist_add(PathList *pl, const wchar_t *path)
{
    wchar_t (*np)[MAX_PATH];
    if (pl->n >= MAX_IMGS - g_count) return -1;
    if (pl->n % 64 == 0) {
        np = (wchar_t (*)[MAX_PATH])realloc(pl->paths,
                 (size_t)(pl->n + 64) * MAX_PATH * sizeof(wchar_t));
        if (!np) return -1;
        pl->paths = np;
    }
    wcsncpy(pl->paths[pl->n], path, MAX_PATH - 1);
    pl->paths[pl->n][MAX_PATH - 1] = 0;
    pl->n++;
    return 0;
}

static int thread_count(void);

typedef struct {
    int n;
    wchar_t (*paths)[MAX_PATH];
    ImgItem *tmp;                 /* 后台线程填充, UI 线程一次性提交 */
    int fail;
    wchar_t first_fail[MAX_PATH];
    size_t budget;                /* 像素内存预算 (字节) */
    size_t used;                  /* 已占用 (含列表内已有图片) */
    int mem_skip;                 /* 因内存预算跳过的张数 */
    CRITICAL_SECTION cs;          /* 保护 used/mem_skip/fail/first_fail */
} LoadJob;

typedef struct {
    LoadJob *job;
    int i0, i1;
} LoadThreadArgs;

static DWORD WINAPI load_thread(LPVOID p)
{
    LoadThreadArgs *a = (LoadThreadArgs *)p;
    LoadJob *job = a->job;
    int i;
    for (i = a->i0; i < a->i1; i++) {
        ImgItem *it = &job->tmp[i];
        int w = 0, h = 0;
        unsigned char *d;
        size_t need;
        if (g_cancel) break;
        d = load_image_w(job->paths[i], &w, &h);
        if (!d) {
            InterlockedIncrement((LONG *)&job->fail);
            EnterCriticalSection(&job->cs);
            if (!job->first_fail[0]) {
                wcsncpy(job->first_fail, job->paths[i], MAX_PATH - 1);
                job->first_fail[MAX_PATH - 1] = 0;
            }
            LeaveCriticalSection(&job->cs);
            it->fail = 1;
        } else {
            need = (size_t)w * (size_t)h * 4;
            EnterCriticalSection(&job->cs);
            if (job->budget && (need > job->budget ||
                                job->used + need > job->budget)) {
                job->mem_skip++;
                LeaveCriticalSection(&job->cs);
                free(d);
                it->fail = 1;
            } else {
                job->used += need;
                LeaveCriticalSection(&job->cs);
                wcsncpy(it->path, job->paths[i], MAX_PATH - 1);
                it->path[MAX_PATH - 1] = 0;
                it->w = w; it->h = h;
                /* 写时复制: 未处理时 pix 直接指向 orig, 省掉每图一份全尺寸副本 */
                it->orig = (uint32_t *)d;
                it->pix = it->orig;
                it->thumb = NULL;
                it->fail = 0;
            }
        }
        InterlockedIncrement(&g_prog_done);
    }
    return 0;
}

static DWORD WINAPI load_worker(LPVOID p)
{
    LoadJob *job = (LoadJob *)p;
    HANDLE th[256];
    LoadThreadArgs args[256];
    int i, T, base, rem, pos;

    job->tmp = (ImgItem *)calloc((size_t)job->n, sizeof(ImgItem));
    if (!job->tmp) {
        job->fail = job->n;
        PostMessageW(g_hwnd, WM_LOADDONE, 0, (LPARAM)job);
        return 0;
    }
    InitializeCriticalSection(&job->cs);
    T = thread_count();
    if (T > job->n) T = job->n;
    if (T < 1) T = 1;
    if (T > 256) T = 256;
    base = job->n / T;
    rem = job->n % T;
    pos = 0;
    for (i = 0; i < T; i++) {
        int cnt = base + (i < rem ? 1 : 0);
        args[i].job = job;
        args[i].i0 = pos;
        args[i].i1 = pos + cnt;
        pos += cnt;
        th[i] = CreateThread(NULL, 0, load_thread, &args[i], 0, NULL);
        if (!th[i]) load_thread(&args[i]);
    }
    for (i = 0; i < T; i++) if (th[i]) WaitForSingleObject(th[i], INFINITE);
    for (i = 0; i < T; i++) if (th[i]) CloseHandle(th[i]);
    DeleteCriticalSection(&job->cs);
    if (g_cancel) InterlockedExchange(&g_prog_canceled, 1);
    /* 取消或被跳过而未解码的槽位标记失败, 避免提交空指针 */
    for (i = 0; i < job->n; i++)
        if (!job->tmp[i].pix) job->tmp[i].fail = 1;
    PostMessageW(g_hwnd, WM_LOADDONE, 0, (LPARAM)job);
    return 0;
}

/* 当前列表已占用的像素内存 (字节) */
static size_t pixel_mem_bytes_current(void)
{
    size_t total = 0;
    int i;
    for (i = 0; i < g_count; i++) {
        size_t n = (size_t)g_imgs[i].w * (size_t)g_imgs[i].h * 4;
        if (g_imgs[i].orig) total += n;
        if (g_imgs[i].pix && g_imgs[i].pix != g_imgs[i].orig) total += n;
    }
    return total;
}

/* 动态内存预算: 可用物理内存的一半, 上限 4GB, 下限 256MB */
static size_t memory_budget_bytes(void)
{
    MEMORYSTATUSEX ms;
    size_t b;
    ms.dwLength = sizeof(ms);
    if (!GlobalMemoryStatusEx(&ms)) return (size_t)1024 * 1024 * 1024;
    b = (size_t)(ms.ullAvailPhys / 2);
    if (b > (size_t)4 * 1024 * 1024 * 1024) b = (size_t)4 * 1024 * 1024 * 1024;
    if (b < (size_t)256 * 1024 * 1024) b = (size_t)256 * 1024 * 1024;
    return b;
}

/* 启动后台载入; 路径列表所有权移交 (收尾统一走 WM_LOADDONE) */
static void start_load(PathList *pl)
{
    LoadJob *job;
    HANDLE h;
    if (pl->n <= 0) { free(pl->paths); pl->paths = NULL; return; }
    job = (LoadJob *)calloc(1, sizeof(LoadJob));
    if (!job) { free(pl->paths); pl->paths = NULL; return; }
    job->paths = pl->paths;
    job->n = pl->n;
    job->budget = memory_budget_bytes();
    job->used = pixel_mem_bytes_current();
    pl->paths = NULL; pl->n = 0;

    g_prog_total = job->n;
    g_prog_fail = 0;
    g_prog_is_load = 1;
    g_prog_is_save = 0;
    InterlockedExchange(&g_cancel, 0);
    InterlockedExchange(&g_prog_canceled, 0);
    InterlockedExchange(&g_prog_done, 0);
    g_prog_state = 3;   /* 载入中 */
    SetTimer(g_hwnd, TIMER_PROG, 100, NULL);
    refresh_ui();

    h = CreateThread(NULL, 0, load_worker, job, 0, NULL);
    if (!h) load_worker(job);   /* 线程创建失败: 同步执行, 仍走 WM_LOADDONE 收尾 */
    else CloseHandle(h);
}

static void remove_item(int idx)
{
    if (idx < 0 || idx >= g_count) return;
    /* 未处理时 pix 与 orig 共用一块内存 (写时复制), 不能重复释放 */
    if (g_imgs[idx].pix != g_imgs[idx].orig) free(g_imgs[idx].pix);
    free(g_imgs[idx].orig);
    if (g_imgs[idx].thumb) DeleteObject(g_imgs[idx].thumb);
    if (g_preview_k == idx) {
        if (g_preview_bmp) { DeleteObject(g_preview_bmp); g_preview_bmp = NULL; }
        g_preview_k = -1;
    } else if (g_preview_k > idx) {
        g_preview_k--;
    }
    memmove(&g_imgs[idx], &g_imgs[idx + 1],
            (size_t)(g_count - idx - 1) * sizeof(ImgItem));
    g_count--;
    if (g_cur >= g_count) g_cur = g_count - 1;
    if (g_count == 0) g_cur = -1;
}

/* 像素内容原地变化后失效该图的缩略图与预览缓存 (还原用) */
static void invalidate_item_view(int idx)
{
    if (idx < 0 || idx >= g_count) return;
    if (g_imgs[idx].thumb) { DeleteObject(g_imgs[idx].thumb); g_imgs[idx].thumb = NULL; }
    if (g_preview_k == idx) {
        if (g_preview_bmp) { DeleteObject(g_preview_bmp); g_preview_bmp = NULL; }
        g_preview_k = -1;
        g_preview_pixptr = NULL;
    }
}

/* 就地处理一张图片 (src/dst 不同缓冲, 与原生实现一致) */
static int item_apply(ImgItem *it, int mode, const unsigned char *key,
                      size_t keylen, double param, int reverse, RandState *rs)
{
    uint32_t *dst;
    int rc;
    if (!it->pix) return -1;
    dst = (uint32_t *)malloc((size_t)it->w * it->h * 4);
    if (!dst) return -1;
    memcpy(dst, it->pix, (size_t)it->w * it->h * 4);
    rc = run_mode(it->pix, dst, it->w, it->h, mode, key, keylen, param, reverse, rs);
    if (rc == 0) {
        size_t bytes = (size_t)it->w * it->h * 4;
        it->last_op = reverse ? 2 : 1;   /* 0=未处理 1=混淆 2=解混淆 */
        if (it->pix != it->orig && it->orig &&
            memcmp(dst, it->orig, bytes) == 0) {
            /* 解混淆后与原图像素完全一致: 丢弃新缓冲并回指原图, 不额外占一份内存 */
            free(dst);
            it->pix = it->orig;
        } else {
            if (it->pix != it->orig) free(it->pix);   /* 像素与 orig 共用时保留原图 */
            it->pix = dst;
        }
        /* 处理后释放原始像素缓冲, 还原时按需重新解码, 避免每图常驻两份全尺寸内存 */
        if (it->orig && it->pix != it->orig) {
            free(it->orig);
            it->orig = NULL;
        }
        /* 像素改变: 缩略图缓存失效 (预览缓存由 pix 指针比较自动失效) */
        if (it->thumb) { DeleteObject(it->thumb); it->thumb = NULL; }
    } else free(dst);
    return rc;
}

static int path_has_ext(const wchar_t *path, const wchar_t *ext)
{
    const wchar_t *dot = wcsrchr(path, L'.');
    const wchar_t *bs = wcsrchr(path, L'\\');
    if (!dot || (bs && dot < bs)) return 0;
    dot++;
    if (_wcsicmp(dot, ext) == 0) return 1;
    if (_wcsicmp(ext, L"jpg") == 0 && _wcsicmp(dot, L"jpeg") == 0) return 1;
    return 0;
}

/* CopyFile 会保留源文件的创建/修改时间, 保存后改为当前时间 */
static void touch_file_now(const wchar_t *path)
{
    HANDLE h = CreateFileW(path, FILE_WRITE_ATTRIBUTES,
                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h != INVALID_HANDLE_VALUE) {
        FILETIME ft;
        SYSTEMTIME st;
        GetSystemTime(&st);
        if (SystemTimeToFileTime(&st, &ft))
            SetFileTime(h, &ft, NULL, &ft);
        CloseHandle(h);
    }
}

static int item_is_pristine(const ImgItem *it)
{
    if (!it->pix || !it->orig) return 0;
    if (it->pix == it->orig) return 1;
    if (it->w <= 0 || it->h <= 0) return 0;
    return memcmp(it->pix, it->orig, (size_t)it->w * it->h * 4) == 0;
}

/* 处理完成后 orig 会被释放; 还原时按需重新解码源文件 */
static int ensure_orig(ImgItem *it)
{
    int w = 0, h = 0;
    unsigned char *d;
    if (it->orig) return 1;
    d = load_image_w(it->path, &w, &h);
    if (!d || w != it->w || h != it->h) {
        if (d) free(d);
        return 0;
    }
    it->orig = (uint32_t *)d;
    return 1;
}

/* 在目标目录生成唯一临时文件名, 保存成功后原子替换目标, 避免失败时破坏已有文件 */
static int make_temp_path(const wchar_t *path, wchar_t *tmp, int cap)
{
    wchar_t dir[MAX_PATH];
    const wchar_t *bs = wcsrchr(path, L'\\');
    if (bs) {
        size_t n = (size_t)(bs - path);
        if (n >= (size_t)cap - 40) return 0;
        wcsncpy(dir, path, n);
        dir[n] = 0;
        if (!dir[0]) { dir[0] = L'\\'; dir[1] = 0; }
    } else {
        wcscpy(dir, L".");
    }
    return GetTempFileNameW(dir, L"fqt", 0, tmp) != 0;
}

static int save_image_file(const wchar_t *path, const ImgItem *it, int jpg)
{
    wchar_t tmp[MAX_PATH];
    int ok = 0;

    /* 未处理过(含已还原/解混淆回到原图)且目标格式与源文件一致: 直接复制原文件.
       避免 q95 重编码导致文件变大、画质损失和额外的全图编码内存. */
    if (make_temp_path(path, tmp, MAX_PATH)) {
        if (item_is_pristine(it) && path_has_ext(it->path, jpg ? L"jpg" : L"png"))
            ok = CopyFileW(it->path, tmp, FALSE) ? 1 : 0;
        if (!ok) {
            if (jpg) ok = write_jpg_w(tmp, it->w, it->h, it->pix);
            else ok = write_png_w(tmp, it->w, it->h, it->pix);
        }
        if (ok) {
            if (!MoveFileExW(tmp, path, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
                ok = 0;
        }
        if (!ok) DeleteFileW(tmp);
        if (ok) touch_file_now(path);
        return ok;
    }

    /* 临时文件都建不了时退回直接写 (例如目标目录权限异常) */
    if (item_is_pristine(it) && path_has_ext(it->path, jpg ? L"jpg" : L"png")) {
        if (CopyFileW(it->path, path, FALSE)) {
            touch_file_now(path);
            return 1;
        }
    }
    if (jpg) ok = write_jpg_w(path, it->w, it->h, it->pix);
    else ok = write_png_w(path, it->w, it->h, it->pix);
    return ok;
}

/* ---- 大批量导出异步化 (后台线程保存 + 进度提示, 避免 UI 卡死) ---- */

typedef struct {
    int n;                      /* 启动时 g_count 的快照 */
    int jpg;
    wchar_t folder[MAX_PATH];
    int ok, fail;
    int renamed;                /* 因同名而自动改名的文件数 */
    int canceled;               /* 用户取消 */
    wchar_t (*names)[MAX_PATH]; /* 预生成的输出路径 */
} SaveJob;

static int path_exists_w(const wchar_t *p)
{
    return GetFileAttributesW(p) != INVALID_FILE_ATTRIBUTES;
}

/* 取系统“下载”文件夹 (KnownFolder {374DE290-...}), 失败回退 %USERPROFILE%\Downloads */
static int get_downloads_dir(wchar_t *out, int cap)
{
    HKEY k;
    wchar_t raw[MAX_PATH * 2], expanded[MAX_PATH * 2];
    DWORD sz = (DWORD)sizeof(raw), type = 0;
    out[0] = 0;
    raw[0] = 0;
    if (RegOpenKeyExW(HKEY_CURRENT_USER,
            L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\User Shell Folders",
            0, KEY_READ, &k) == ERROR_SUCCESS) {
        if (RegQueryValueExW(k, L"{374DE290-123F-4565-9164-39C4925E467B}", NULL,
                             &type, (BYTE *)raw, &sz) == ERROR_SUCCESS) {
            const wchar_t *s = raw;
            raw[MAX_PATH * 2 - 1] = 0;
            if (type == REG_EXPAND_SZ &&
                ExpandEnvironmentStringsW(raw, expanded, MAX_PATH * 2))
                s = expanded;
            wcsncpy(out, s, (size_t)cap - 1);
            out[cap - 1] = 0;
        }
        RegCloseKey(k);
    }
    if (!out[0]) {
        wchar_t up[MAX_PATH];
        if (GetEnvironmentVariableW(L"USERPROFILE", up, MAX_PATH) > 0) {
            swprintf(out, (size_t)cap, L"%ls\\Downloads", up);
        }
    }
    if (!out[0]) return 0;
    if (!path_exists_w(out)) CreateDirectoryW(out, NULL);
    return path_exists_w(out);
}

/* 生成不冲突的文件名: 已存在时依次尝试 "名字 (2).ext" */
static void unique_path(wchar_t *name, int cap, const wchar_t *folder,
                        const wchar_t *base, const wchar_t *ext)
{
    int n = 2;
    swprintf(name, (size_t)cap, L"%ls\\%ls.%ls", folder, base, ext);
    while (path_exists_w(name) && n <= 9999) {
        swprintf(name, (size_t)cap, L"%ls\\%ls (%d).%ls", folder, base, n, ext);
        n++;
    }
}

static int name_in_used(const wchar_t *name, wchar_t (*used)[MAX_PATH], int n)
{
    int i;
    for (i = 0; i < n; i++)
        if (_wcsicmp(name, used[i]) == 0) return 1;
    return 0;
}

/* 批量预生成唯一文件名: 同时避开磁盘已有文件和本批已占用的名字 */
static void unique_path_among(wchar_t *name, int cap, const wchar_t *folder,
                              const wchar_t *base, const wchar_t *ext,
                              wchar_t (*used)[MAX_PATH], int nused,
                              int *renamed)
{
    int n = 1;
    for (;;) {
        if (n == 1)
            swprintf(name, (size_t)cap, L"%ls\\%ls.%ls", folder, base, ext);
        else
            swprintf(name, (size_t)cap, L"%ls\\%ls (%d).%ls",
                     folder, base, n, ext);
        if (!path_exists_w(name) && !name_in_used(name, used, nused)) break;
        n++;
        if (n > 9999) break;
    }
    if (n > 1) (*renamed)++;
}

/* 保存基名: 未处理/已还原沿用原文件名; 混淆/解混淆使用【操作】_年月日_时分秒 */
static void save_base_name(const ImgItem *it, wchar_t *out, int cap)
{
    if (it->last_op == 1 || it->last_op == 2) {
        SYSTEMTIME st;
        GetLocalTime(&st);
        swprintf(out, (size_t)cap, L"【%ls】_%04d%02d%02d_%02d%02d%02d",
                 it->last_op == 1 ? L"混淆" : L"解混淆",
                 (int)st.wYear, (int)st.wMonth, (int)st.wDay,
                 (int)st.wHour, (int)st.wMinute, (int)st.wSecond);
    } else {
        wchar_t stem[MAX_PATH];
        file_stem(it->path, stem, MAX_PATH);
        wcsncpy(out, stem, (size_t)cap - 1);
        out[cap - 1] = 0;
    }
}

/* 并行导出: 文件名先由主线程预生成, 各线程只负责编码/复制 */
typedef struct {
    SaveJob *job;
    int i0, i1;
} SaveThreadArgs;

static DWORD WINAPI save_thread(LPVOID p)
{
    SaveThreadArgs *a = (SaveThreadArgs *)p;
    SaveJob *job = a->job;
    int i;
    for (i = a->i0; i < a->i1; i++) {
        if (g_cancel) {
            InterlockedExchange((LONG *)&job->canceled, 1);
            break;
        }
        if (save_image_file(job->names[i], &g_imgs[i], job->jpg))
            InterlockedIncrement((LONG *)&job->ok);
        else
            InterlockedIncrement((LONG *)&job->fail);
        InterlockedIncrement(&g_prog_done);
    }
    return 0;
}

/* 后台线程只读 g_imgs[i].{path,w,h,pix}; 导出期间 ui_busy() 保证这些字段不变 */
static DWORD WINAPI save_worker(LPVOID p)
{
    SaveJob *job = (SaveJob *)p;
    const wchar_t *ext = job->jpg ? L"jpg" : L"png";
    HANDLE th[256];
    SaveThreadArgs args[256];
    int i, T, base, rem, pos, planned = 0;

    job->names = (wchar_t (*)[MAX_PATH])calloc((size_t)job->n,
                                               MAX_PATH * sizeof(wchar_t));
    if (!job->names) {
        job->fail = job->n;
        PostMessageW(g_hwnd, WM_SAVEDONE, 0, (LPARAM)job);
        return 0;
    }
    /* 先串行生成唯一文件名, 避免多线程同时抢同一个名字 */
    for (i = 0; i < job->n; i++) {
        wchar_t base[MAX_PATH], name[MAX_PATH];
        if (g_cancel) {
            InterlockedExchange((LONG *)&job->canceled, 1);
            break;
        }
        save_base_name(&g_imgs[i], base, MAX_PATH);
        unique_path_among(name, MAX_PATH, job->folder, base, ext,
                          job->names, planned, &job->renamed);
        wcscpy(job->names[i], name);
        planned++;
    }
    if (planned > 0) {
        T = thread_count();
        if (T > planned) T = planned;
        if (T < 1) T = 1;
        if (T > 256) T = 256;
        base = planned / T;
        rem = planned % T;
        pos = 0;
        for (i = 0; i < T; i++) {
            int cnt = base + (i < rem ? 1 : 0);
            args[i].job = job;
            args[i].i0 = pos;
            args[i].i1 = pos + cnt;
            pos += cnt;
            th[i] = CreateThread(NULL, 0, save_thread, &args[i], 0, NULL);
            if (!th[i]) save_thread(&args[i]);
        }
        for (i = 0; i < T; i++) if (th[i]) WaitForSingleObject(th[i], INFINITE);
        for (i = 0; i < T; i++) if (th[i]) CloseHandle(th[i]);
    }
    if (g_cancel) InterlockedExchange(&g_prog_canceled, 1);
    PostMessageW(g_hwnd, WM_SAVEDONE, 0, (LPARAM)job);
    return 0;
}

/* 启动后台导出; job 所有权移交 (收尾统一走 WM_SAVEDONE) */
static void start_save(SaveJob *job)
{
    HANDLE h;
    g_prog_total = job->n;
    g_prog_fail = 0;
    g_prog_is_load = 0;
    g_prog_is_save = 1;
    InterlockedExchange(&g_cancel, 0);
    InterlockedExchange(&g_prog_canceled, 0);
    InterlockedExchange(&g_prog_done, 0);
    g_prog_state = 4;   /* 导出中 */
    SetTimer(g_hwnd, TIMER_PROG, 100, NULL);
    refresh_ui();

    h = CreateThread(NULL, 0, save_worker, job, 0, NULL);
    if (!h) save_worker(job);   /* 线程创建失败: 同步执行, 仍走 WM_SAVEDONE 收尾 */
    else CloseHandle(h);
}

/* ---- 缩略图栏滚动 (像素级) ---- */

static int strip_content_w(void)
{
    /* 图片 + 末尾的“+”添加块 */
    return (g_count + 1) * SLOT;
}

static int strip_max_scroll(void)
{
    int m = strip_content_w() - STRIP_W;
    return m > 0 ? m : 0;
}

static void clamp_scroll(void)
{
    int m = strip_max_scroll();
    if (g_scroll_px < 0) g_scroll_px = 0;
    if (g_scroll_px > m) g_scroll_px = m;
}

static void sync_scroll(void)
{
    SCROLLINFO si;
    if (!g_scroll) return;
    ShowWindow(g_scroll, g_count > 1 ? SW_SHOW : SW_HIDE);
    ZeroMemory(&si, sizeof(si));
    si.cbSize = sizeof(si);
    si.fMask = SIF_RANGE | SIF_PAGE | SIF_POS;
    si.nMin = 0;
    si.nMax = strip_content_w();
    si.nPage = STRIP_W;
    si.nPos = g_scroll_px;
    SetScrollInfo(g_scroll, SB_CTL, &si, TRUE);
}

static void repaint_strip(void)
{
    RECT r;
    r.left = LX(STRIP_X); r.top = LY(STRIP_Y);
    r.right = LX(STRIP_X + STRIP_W); r.bottom = LY(STRIP_Y + THUMB);
    InvalidateRect(g_hwnd, &r, FALSE);
}

static void repaint_status(void)
{
    RECT r;
    RECT cr;
    GetClientRect(g_hwnd, &cr);
    r.left = 0; r.top = LY(52); r.right = cr.right; r.bottom = LY(100);
    InvalidateRect(g_hwnd, &r, FALSE);
}

/* 空间曲线混淆(模式0)不需要密钥, 隐藏密钥框 */
static void update_key_visibility(void)
{
    ShowWindow(g_key, get_mode() != 0 ? SW_SHOW : SW_HIDE);
    if (g_hwnd) InvalidateRect(g_hwnd, NULL, TRUE);
}

static void refresh_ui(void)
{
    int i;
    HWND b;
    /* 让当前图在缩略图可见范围内 */
    if (g_cur >= 0) {
        int tx = g_cur * SLOT;
        if (tx < g_scroll_px) g_scroll_px = tx;
        if (tx + SLOT > g_scroll_px + STRIP_W)
            g_scroll_px = tx + SLOT - STRIP_W;
    }
    clamp_scroll();
    ShowWindow(g_btn_add, g_count == 0 ? SW_SHOW : SW_HIDE);
    sync_scroll();
    for (i = 0; i < 5; i++) {
        b = GetDlgItem(g_hwnd, 110 + i);
        if (b) EnableWindow(b, g_count > 0 && !ui_busy());
        b = GetDlgItem(g_hwnd, 120 + i);
        if (b) EnableWindow(b, g_count > 0 && !ui_busy());
    }
    InvalidateRect(g_hwnd, NULL, TRUE);
    UpdateWindow(g_hwnd);
}

static void show_about(HWND hwnd)
{
    MessageBoxW(hwnd,
        L"关于\n"
        L"GitHub作者:MadLife77\n\n"
        L"本软件免费！\n"
        L"番茄图片混淆(C语言版)\n"
        L"版本: " APP_VERSION "\n\n"
        L"空间曲线混淆使用 jpg 为保存格式以大幅减小图片大小，其他混淆 png 格式不变。\n\n"
        L"使用帮助：\n"
        L"1. 有多张图片时可点击底部缩略图切换图片；缩略图较多时可按住缩略图栏左右滑动，"
        L"或拖动下方滚动条浏览（两端箭头可切换上一张/下一张），末尾的 + 块可继续添加图片\n"
        L"2. 上传图片：点击「添加图片」按钮上传图片，可多选；也可点缩略图栏的 + 按钮，"
        L"或直接把图片文件拖入窗口\n"
        L"3. 混淆/解混淆：点击对应按钮\n"
        L"4. 操作全部：点击带「全部」字样的按钮\n"
        L"5. 保存图片：点击「存本图」保存当前图片；保存全部图片就点其下方同色的「全部」按钮\n"
        L"6. 除空间曲线混淆外，其余模式共用「密钥」框（默认 0.666，须用相同密钥还原）；"
        L"PE1/PE2 模式的密钥须为 0~1 之间的小数\n"
        L"7. 右上角「线程」可选择处理图片时使用的线程数（全部/一半/单线程），"
        L"默认一半，选择重启后保持；处理/载入/导出中按 Esc 可取消\n"
        L"8. 效果预览：鼠标移到预览区，滚轮上下滚动可放大/缩小（20%~800%，状态行显示实际像素比例）；"
        L"顶栏「兼容 JPEG」可切换 baseline 编码，增强旧软件兼容性\n"
        L"9. 命令行用法: xiaofanqie.exe <输入> <输出> <模式> [密钥] [参数] [reverse 0/1]\n\n"
        L"算法来自于网络，仅限于技术学习使用",
        L"帮助", MB_ICONINFORMATION | MB_OK);
}

/* “线程”菜单: 显示 CPU 线程数并提供 全部/一半/单线程 选择 */
static void show_thread_menu(HWND hwnd)
{
    HMENU m = CreatePopupMenu();
    wchar_t t1[64], t2[64];
    POINT pt;
    int cmd;
    if (!m) return;
    swprintf(t1, 64, L"所有线程 (%d)", g_cpu);
    swprintf(t2, 64, L"一半线程 (%d)", g_cpu > 1 ? g_cpu / 2 : 1);
    AppendMenuW(m, MF_STRING | (g_tc == 0 ? MF_CHECKED : 0), 1, t1);
    AppendMenuW(m, MF_STRING | (g_tc == 1 ? MF_CHECKED : 0), 2, t2);
    AppendMenuW(m, MF_STRING | (g_tc == 2 ? MF_CHECKED : 0), 3, L"单线程 (1)");
    /* 锚定在“线程”按钮下方, 而不是跟随鼠标 */
    pt.x = LX(CLIENT_W - 190); pt.y = LY(48);
    ClientToScreen(hwnd, &pt);
    cmd = TrackPopupMenu(m, TPM_RETURNCMD | TPM_NONOTIFY,
                         pt.x, pt.y, 0, hwnd, NULL);
    if (cmd >= 1 && cmd <= 3) {
        g_tc = cmd - 1;
        save_thread_mode();
    }
    DestroyMenu(m);
}

/* 当前选择的线程数 */
static int thread_count(void)
{
    if (g_tc == 2) return 1;
    if (g_tc == 1) return g_cpu > 1 ? g_cpu / 2 : 1;
    return g_cpu;
}

static void add_images_dialog(void)
{
    OPENFILENAMEW ofn;
    wchar_t *buf, *p, dir[MAX_PATH], full[MAX_PATH];
    PathList pl = { 0, NULL };

    /* 多选缓冲随 MAX_IMGS 扩容, 2048 条路径约 1MB */
    buf = (wchar_t *)calloc((size_t)MAX_IMGS * MAX_PATH, sizeof(wchar_t));
    if (!buf) return;
    ZeroMemory(&ofn, sizeof(ofn));
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner = g_hwnd;
    ofn.lpstrFilter = L"图片文件\0*.png;*.jpg;*.jpeg;*.bmp;*.gif;*.tga\0所有文件\0*.*\0";
    ofn.lpstrFile = buf;
    ofn.nMaxFile = MAX_IMGS * MAX_PATH;
    ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST |
                OFN_ALLOWMULTISELECT | OFN_EXPLORER;
    ofn.lpstrTitle = L"添加图片（可选多张）";
    if (GetOpenFileNameW(&ofn)) {
        wcscpy(dir, buf);
        p = buf + wcslen(buf) + 1;
        if (*p == 0) {
            pathlist_add(&pl, dir);
        } else {
            while (*p) {
                swprintf(full, MAX_PATH, L"%ls\\%ls", dir, p);
                pathlist_add(&pl, full);
                p += wcslen(p) + 1;
            }
        }
    }
    free(buf);
    /* 后台线程载入, 状态行显示“载入中 k/N” */
    start_load(&pl);
}

/* ---- 多线程批处理 ---- */

typedef struct {
    int mode, reverse, i0, i1, fail;
    unsigned char key[2048];
    size_t keylen;
    double param;
} ProcArgs;

static DWORD WINAPI proc_worker(LPVOID p)
{
    ProcArgs *a = (ProcArgs *)p;
    RandState rs;
    int i, rc;
    for (i = a->i0; i < a->i1; i++) {
        if (g_cancel) break;
        rc = item_apply(&g_imgs[i], a->mode, a->key, a->keylen,
                        a->param, a->reverse, &rs);
        g_imgs[i].fail = (rc != 0);
        if (rc != 0) a->fail++;
        InterlockedIncrement(&g_prog_done);
    }
    return 0;
}

typedef struct { int i0, i1, fail; } RestoreArgs;

static DWORD WINAPI restore_worker(LPVOID p)
{
    RestoreArgs *a = (RestoreArgs *)p;
    int i;
    for (i = a->i0; i < a->i1; i++) {
        if (g_cancel) break;
        if (!ensure_orig(&g_imgs[i])) {
            /* 源文件已移动/删除, 无法重新解码原图 */
            g_imgs[i].fail = 1;
            a->fail++;
            InterlockedIncrement(&g_prog_done);
            continue;
        }
        /* 直接丢弃处理后的缓冲并回指原始像素, 无需 memcpy 且立即释放内存 */
        if (g_imgs[i].pix && g_imgs[i].pix != g_imgs[i].orig) {
            free(g_imgs[i].pix);
            g_imgs[i].pix = g_imgs[i].orig;
        }
        g_imgs[i].fail = 0;
        g_imgs[i].last_op = 0;   /* 已还原: 保存时沿用原文件名 */
        InterlockedIncrement(&g_prog_done);
    }
    return 0;
}

/* 把 [0, g_count) 均分成 T 段跑线程; T<=1 时在当前线程直接跑 */
static int run_threaded(int T, LPTHREAD_START_ROUTINE fn,
                        void *args, size_t argsz)
{
    HANDLE th[256];
    int i, base, rem, pos = 0;
    char *pa = (char *)args;

    if (T > g_count) T = g_count;
    if (T > 256) T = 256;
    if (T <= 1) {
        /* 单线程: 直接处理全部 */
        if (fn == proc_worker) {
            ProcArgs *a = (ProcArgs *)args;
            a->i0 = 0; a->i1 = g_count;
        } else {
            RestoreArgs *a = (RestoreArgs *)args;
            a->i0 = 0; a->i1 = g_count;
        }
        fn(args);
        return 1;
    }
    base = g_count / T;
    rem = g_count % T;
    for (i = 0; i < T; i++) {
        int cnt = base + (i < rem ? 1 : 0);
        void *a = pa + (size_t)i * argsz;
        if (fn == proc_worker) {
            ProcArgs *p = (ProcArgs *)a; p->i0 = pos; p->i1 = pos + cnt;
        } else {
            RestoreArgs *p = (RestoreArgs *)a; p->i0 = pos; p->i1 = pos + cnt;
        }
        pos += cnt;
        th[i] = CreateThread(NULL, 0, fn, a, 0, NULL);
        if (!th[i]) { fn(a); th[i] = NULL; }   /* 创建失败就在本线程跑 */
    }
    {
        /* 压缩句柄数组 (去掉 NULL), WaitForMultipleObjects 不允许 NULL */
        int m = 0;
        for (i = 0; i < T; i++) if (th[i]) th[m++] = th[i];
        if (m > 0) WaitForMultipleObjects((DWORD)m, th, TRUE, INFINITE);
        for (i = 0; i < m; i++) CloseHandle(th[i]);
    }
    return T;
}

/* 后台批处理: 跑完后 PostMessage(WM_BATCHDONE) 通知 UI */
typedef struct {
    int is_restore;
    int T;
    void *aa;        /* ProcArgs[] 或 RestoreArgs[] */
    size_t argsz;
    int fail;
    DWORD ms;
} BatchJob;

static DWORD WINAPI batch_supervisor(LPVOID p)
{
    BatchJob *j = (BatchJob *)p;
    DWORD t0 = GetTickCount();
    int i;
    run_threaded(j->T, j->is_restore ? restore_worker : proc_worker,
                 j->aa, j->argsz);
    if (g_cancel) InterlockedExchange(&g_prog_canceled, 1);
    j->ms = GetTickCount() - t0;
    if (j->is_restore) {
        RestoreArgs *aa = (RestoreArgs *)j->aa;
        for (i = 0; i < j->T; i++) j->fail += aa[i].fail;
    } else {
        ProcArgs *aa = (ProcArgs *)j->aa;
        for (i = 0; i < j->T; i++) j->fail += aa[i].fail;
    }
    PostMessage(g_hwnd, WM_BATCHDONE, 0, (LPARAM)j);
    return 0;
}

/* 启动后台批处理; 返回 0 成功启动 */
static int start_batch(int is_restore, int mode, int reverse,
                       const unsigned char *key, size_t keylen, double param)
{
    BatchJob *j = (BatchJob *)calloc(1, sizeof(BatchJob));
    HANDLE h;
    int i, T = thread_count();

    if (!j) return 1;
    j->is_restore = is_restore;
    j->T = T > g_count ? g_count : T;
    if (j->T < 1) j->T = 1;
    j->argsz = is_restore ? sizeof(RestoreArgs) : sizeof(ProcArgs);
    j->aa = calloc((size_t)j->T, j->argsz);
    if (!j->aa) { free(j); return 1; }

    if (is_restore) {
        /* RestoreArgs 的 i0/i1 由 run_threaded 填 */
    } else {
        ProcArgs *aa = (ProcArgs *)j->aa;
        for (i = 0; i < j->T; i++) {
            aa[i].mode = mode; aa[i].reverse = reverse;
            aa[i].keylen = keylen; aa[i].param = param;
            memcpy(aa[i].key, key, keylen);
        }
    }

    g_prog_total = g_count;
    g_prog_fail = 0;
    g_prog_is_load = 0;
    g_prog_is_save = 0;
    InterlockedExchange(&g_cancel, 0);
    InterlockedExchange(&g_prog_canceled, 0);
    InterlockedExchange(&g_prog_done, 0);
    g_prog_state = 1;
    SetTimer(g_hwnd, TIMER_PROG, 100, NULL);
    refresh_ui();   /* 禁用按钮, 状态行显示进度 */

    h = CreateThread(NULL, 0, batch_supervisor, j, 0, NULL);
    if (!h) {
        /* 线程创建失败: 退回同步执行 */
        KillTimer(g_hwnd, TIMER_PROG);
        g_prog_state = 0;
        run_threaded(j->T, is_restore ? restore_worker : proc_worker,
                     j->aa, j->argsz);
        if (!is_restore) {
            ProcArgs *aa = (ProcArgs *)j->aa;
            for (i = 0; i < j->T; i++) j->fail += aa[i].fail;
        }
        g_prog_fail = j->fail;
        g_prog_state = 2;
        free(j->aa);
        free(j);
        refresh_ui();
        return 0;
    }
    CloseHandle(h);
    return 0;
}

static void op_process(int reverse, int all)
{
    int mode;
    unsigned char key[2048];
    size_t keylen;
    double param;
    DWORD t0;

    if (g_count == 0 || ui_busy()) return;
    mode = get_mode();
    keylen = get_key(key, sizeof(key));
    param = get_param();
    if (mode >= 4 && !(param > 0.0 && param < 1.0)) {
        MessageBoxW(g_hwnd, L"PE1/PE2 模式的密钥必须是 0 与 1 之间的小数（不含 0/1），例如 0.666",
                    L"提示", MB_ICONWARNING | MB_OK);
        return;
    }
    if (all) {
        start_batch(0, mode, reverse, key, keylen, param);
    } else if (g_cur >= 0) {
        RandState rs;
        int rc;
        t0 = GetTickCount();
        g_prog_state = 1;
        g_prog_is_load = 0;
        g_prog_is_save = 0;
        g_prog_total = 1;
        InterlockedExchange(&g_cancel, 0);
    InterlockedExchange(&g_prog_canceled, 0);
    InterlockedExchange(&g_prog_done, 0);
        repaint_status();
        rc = item_apply(&g_imgs[g_cur], mode, key, keylen, param,
                        reverse, &rs);
        g_imgs[g_cur].fail = (rc != 0);
        InterlockedExchange(&g_prog_done, 1);
        g_prog_fail = rc != 0 ? 1 : 0;
        g_prog_state = 2;
        g_last_ms = GetTickCount() - t0;
        refresh_ui();
    }
}

static void op_remove(int all)
{
    if (g_count == 0 || ui_busy()) return;
    if (all) {
        while (g_count > 0) remove_item(g_count - 1);
        g_cur = -1;
    } else {
        remove_item(g_cur);
    }
    g_prog_state = 0;
    refresh_ui();
}

static void op_restore(int all)
{
    DWORD t0;
    if (g_count == 0 || ui_busy()) return;
    if (all) {
        start_batch(1, 0, 0, NULL, 0, 0.0);
    } else if (g_cur >= 0) {
        t0 = GetTickCount();
        g_prog_state = 1;
        g_prog_is_load = 0;
        g_prog_is_save = 0;
        g_prog_total = 1;
        InterlockedExchange(&g_cancel, 0);
    InterlockedExchange(&g_prog_canceled, 0);
    InterlockedExchange(&g_prog_done, 0);
        repaint_status();
        if (!ensure_orig(&g_imgs[g_cur])) {
            g_prog_state = 2;
            g_prog_fail = 1;
            refresh_ui();
            show_toast(L"无法读取原图，还原失败", 1);
            return;
        }
        if (g_imgs[g_cur].pix != g_imgs[g_cur].orig) {
            free(g_imgs[g_cur].pix);
            g_imgs[g_cur].pix = g_imgs[g_cur].orig;   /* 回指原图, 释放处理缓冲 */
        }
        invalidate_item_view(g_cur);
        g_imgs[g_cur].fail = 0;
        g_imgs[g_cur].last_op = 0;   /* 已还原: 保存时沿用原文件名 */
        InterlockedExchange(&g_prog_done, 1);
        g_prog_fail = 0;
        g_prog_state = 2;
        g_last_ms = GetTickCount() - t0;
        refresh_ui();
    }
}

static void op_save(int all)
{
    int jpg = (get_mode() == 0);
    wchar_t name[MAX_PATH];

    if (g_count == 0 || g_cur < 0 || ui_busy()) return;

    /* 默认路径模式: 不弹任何对话框, 直接存入系统“下载”文件夹;
       待保存超过 10 张时, 自动建 “下载\小番茄混淆” 子目录 */
    if (g_use_default_path) {
        wchar_t dl[MAX_PATH], folder[MAX_PATH];
        const wchar_t *ext = jpg ? L"jpg" : L"png";
        if (!get_downloads_dir(dl, MAX_PATH)) {
            show_toast(L"无法访问系统“下载”文件夹", 1);
            return;
        }
        if (all) {
            SaveJob *job;
            if (g_count > 10) {
                swprintf(folder, MAX_PATH, L"%ls\\小番茄混淆", dl);
                if (!path_exists_w(folder) && !CreateDirectoryW(folder, NULL)) {
                    show_toast(L"无法创建保存文件夹", 1);
                    return;
                }
            } else {
                wcsncpy(folder, dl, MAX_PATH - 1);
                folder[MAX_PATH - 1] = 0;
            }
            job = (SaveJob *)calloc(1, sizeof(SaveJob));
            if (!job) return;
            job->n = g_count;
            job->jpg = jpg;
            wcsncpy(job->folder, folder, MAX_PATH - 1);
            job->folder[MAX_PATH - 1] = 0;
            start_save(job);
        } else {
            wchar_t base[MAX_PATH];
            save_base_name(&g_imgs[g_cur], base, MAX_PATH);
            unique_path(name, MAX_PATH, dl, base, ext);
            if (save_image_file(name, &g_imgs[g_cur], jpg)) {
                toast_saved_file(name);
            } else {
                show_toast(L"保存失败", 1);
            }
        }
        return;
    }

    if (all) {
        BROWSEINFOW bi;
        LPITEMIDLIST pidl;
        SaveJob *job;
        wchar_t disp[MAX_PATH] = L"选择保存文件夹";

        ZeroMemory(&bi, sizeof(bi));
        bi.hwndOwner = g_hwnd;
        bi.lpszTitle = disp;
        bi.ulFlags = BIF_RETURNONLYFSDIRS | BIF_NEWDIALOGSTYLE;
        pidl = SHBrowseForFolderW(&bi);
        if (!pidl) return;
        job = (SaveJob *)calloc(1, sizeof(SaveJob));
        if (!job || !SHGetPathFromIDListW(pidl, job->folder)) {
            CoTaskMemFree(pidl);
            free(job);
            return;
        }
        CoTaskMemFree(pidl);
        job->n = g_count;
        job->jpg = jpg;
        start_save(job);   /* 完成提示在 WM_SAVEDONE 里弹出 */
    } else {
        OPENFILENAMEW ofn;
        wchar_t defbase[MAX_PATH];
        save_base_name(&g_imgs[g_cur], defbase, MAX_PATH);
        swprintf(name, MAX_PATH, L"%ls.%ls", defbase, jpg ? L"jpg" : L"png");
        ZeroMemory(&ofn, sizeof(ofn));
        ofn.lStructSize = sizeof(ofn);
        ofn.hwndOwner = g_hwnd;
        if (jpg)
            ofn.lpstrFilter = L"JPG 图片\0*.jpg\0所有文件\0*.*\0";
        else
            ofn.lpstrFilter = L"PNG 图片\0*.png\0所有文件\0*.*\0";
        ofn.lpstrFile = name;
        ofn.nMaxFile = MAX_PATH;
        ofn.lpstrTitle = L"存本图";
        ofn.lpstrDefExt = jpg ? L"jpg" : L"png";
        ofn.Flags = OFN_OVERWRITEPROMPT | OFN_PATHMUSTEXIST;
        if (!GetSaveFileNameW(&ofn)) return;
        {
            /* 保存格式跟随扩展名: .png 存 PNG, .jpg/.jpeg 存 JPG; 其他扩展名
               改用当前模式的默认格式并同步后缀, 避免"内容与后缀不一致" */
            int fmt_jpg = jpg;
            const wchar_t *dot = wcsrchr(name, L'.');
            const wchar_t *bs = wcsrchr(name, L'\\');
            wchar_t base[MAX_PATH];
            if (dot && (!bs || dot > bs)) {
                if (_wcsicmp(dot, L".png") == 0) fmt_jpg = 0;
                else if (_wcsicmp(dot, L".jpg") == 0 || _wcsicmp(dot, L".jpeg") == 0) fmt_jpg = 1;
                else {
                    size_t keep = (size_t)(dot - name);
                    if (keep >= MAX_PATH - 8) keep = MAX_PATH - 8;
                    wcsncpy(base, name, keep);
                    base[keep] = 0;
                    swprintf(name, MAX_PATH, L"%ls.%ls", base, fmt_jpg ? L"jpg" : L"png");
                }
            } else {
                wcsncpy(base, name, MAX_PATH - 1);
                base[MAX_PATH - 1] = 0;
                swprintf(name, MAX_PATH, L"%ls.%ls", base, fmt_jpg ? L"jpg" : L"png");
            }
            if (save_image_file(name, &g_imgs[g_cur], fmt_jpg)) {
                toast_saved_file(name);
            } else {
                show_toast(L"保存失败", 1);
            }
        }
    }
}

/* 为单张图片构建 THUMB x THUMB 的预乘 alpha DIB (供缩略图快速绘制) */
static HBITMAP make_thumb_dib(const ImgItem *it)
{
    BITMAPINFO bmi;
    HBITMAP hb;
    BYTE *bits, *drow;
    int x, y;
    const int tw = THUMB, th = THUMB;

    if (it->w <= 0 || it->h <= 0) return NULL;
    ZeroMemory(&bmi, sizeof(bmi));
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = tw;
    bmi.bmiHeader.biHeight = -th;
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;
    hb = CreateDIBSection(NULL, &bmi, DIB_RGB_COLORS, (void **)&bits, NULL, 0);
    if (!hb) return NULL;
    for (y = 0; y < th; y++) {
        int sy0 = (int)((long long)y * it->h / th);
        drow = bits + (size_t)y * tw * 4;
        for (x = 0; x < tw; x++) {
            int sx0 = (int)((long long)x * it->w / tw);
            uint32_t p = it->pix[(size_t)sy0 * it->w + sx0];
            unsigned r = p & 255, g = (p >> 8) & 255, b = (p >> 16) & 255,
                     a = (p >> 24) & 255;
            drow[0] = (BYTE)((b * a + 255 * (255 - a)) / 255);
            drow[1] = (BYTE)((g * a + 255 * (255 - a)) / 255);
            drow[2] = (BYTE)((r * a + 255 * (255 - a)) / 255);
            drow[3] = 255;
            drow += 4;
        }
    }
    return hb;
}

/* 获取当前预览图的预乘 alpha 全尺寸 DIB (缓存, pix 改变时自动重建) */
static HBITMAP get_preview_dib(int k)
{
    ImgItem *it = &g_imgs[k];
    BITMAPINFO bmi;
    BYTE *bits, *drow;
    int x, y;
    const uint32_t *srow;

    if (g_preview_bmp && g_preview_k == k && g_preview_pixptr == it->pix)
        return g_preview_bmp;
    if (g_preview_bmp) { DeleteObject(g_preview_bmp); g_preview_bmp = NULL; }
    g_preview_k = k;
    g_preview_pixptr = it->pix;

    ZeroMemory(&bmi, sizeof(bmi));
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = it->w;
    bmi.bmiHeader.biHeight = -it->h;
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;
    g_preview_bmp = CreateDIBSection(NULL, &bmi, DIB_RGB_COLORS,
                                     (void **)&bits, NULL, 0);
    if (!g_preview_bmp) return NULL;
    for (y = 0; y < it->h; y++) {
        srow = it->pix + (size_t)y * it->w;
        drow = bits + (size_t)y * it->w * 4;
        for (x = 0; x < it->w; x++) {
            uint32_t p = srow[x];
            unsigned r = p & 255, g = (p >> 8) & 255, b = (p >> 16) & 255,
                     a = (p >> 24) & 255;
            drow[0] = (BYTE)((b * a + 255 * (255 - a)) / 255);
            drow[1] = (BYTE)((g * a + 255 * (255 - a)) / 255);
            drow[2] = (BYTE)((r * a + 255 * (255 - a)) / 255);
            drow[3] = 255;
            drow += 4;
        }
    }
    return g_preview_bmp;
}

/* 预览外框与内部绘图区 (与 paint_all 保持一致) */
static void preview_rects(HWND hwnd, RECT *outer, RECT *inner)
{
    RECT cr;
    GetClientRect(hwnd, &cr);
    outer->left = LX(16); outer->top = LY(192);
    outer->right = cr.right - LX(16); outer->bottom = LY(696);
    *inner = *outer;
    InflateRect(inner, -2, -2);
    if (inner->right <= inner->left || inner->bottom <= inner->top)
        *inner = *outer;
}

/* 按适配比例 * g_zoom 计算预览显示尺寸与左上角 (客户区坐标) */
static void preview_layout(const ImgItem *it, const RECT *area,
                           int *ox, int *oy, int *dw, int *dh, double *scale)
{
    int aw = area->right - area->left;
    int ah = area->bottom - area->top;
    double s;

    if (it->w <= 0 || it->h <= 0 || aw <= 0 || ah <= 0) {
        *dw = *dh = 1;
        *ox = area->left;
        *oy = area->top;
        if (scale) *scale = 1.0;
        return;
    }
    s = (double)aw / it->w;
    if ((double)ah / it->h < s) s = (double)ah / it->h;
    if (s > 1.0) s = 1.0;          /* 适配时不超过原始像素 */
    s *= g_zoom;
    *dw = (int)(it->w * s); if (*dw < 1) *dw = 1;
    *dh = (int)(it->h * s); if (*dh < 1) *dh = 1;

    if (*dw <= aw) {
        if (g_zoom > 1.0) {
            int px = g_zoom_pan_x;
            if (px < 0) px = 0;
            if (px > aw - *dw) px = aw - *dw;
            *ox = area->left + px;
        } else {
            *ox = area->left + (aw - *dw) / 2;
        }
    } else {
        int px = g_zoom_pan_x;
        if (px > 0) px = 0;
        if (px < aw - *dw) px = aw - *dw;
        *ox = area->left + px;
    }
    if (*dh <= ah) {
        if (g_zoom > 1.0) {
            int py = g_zoom_pan_y;
            if (py < 0) py = 0;
            if (py > ah - *dh) py = ah - *dh;
            *oy = area->top + py;
        } else {
            *oy = area->top + (ah - *dh) / 2;
        }
    } else {
        int py = g_zoom_pan_y;
        if (py > 0) py = 0;
        if (py < ah - *dh) py = ah - *dh;
        *oy = area->top + py;
    }
    if (scale) *scale = s;
}

/* 预览区滚轮缩放; 返回 1 表示已处理 (光标在预览区内) */
static int preview_wheel(HWND hwnd, WPARAM wp, LPARAM lp)
{
    POINT pt;
    RECT outer, inner;
    int delta = (int)(short)HIWORD(wp);
    ImgItem *it;
    int aw, ah, dw, dh, ox, oy, ndw, ndh;
    double s, fit, nz, ns, ax, ay, ix, iy, nox, noy;

    pt.x = (int)(short)LOWORD(lp);
    pt.y = (int)(short)HIWORD(lp);
    ScreenToClient(hwnd, &pt);
    preview_rects(hwnd, &outer, &inner);
    if (!PtInRect(&outer, pt)) return 0;
    if (g_cur < 0 || ui_busy() || delta == 0) return 1;
    it = &g_imgs[g_cur];
    aw = inner.right - inner.left;
    ah = inner.bottom - inner.top;
    if (it->w <= 0 || it->h <= 0 || aw <= 0 || ah <= 0) return 1;
    if (g_zoom_img != g_cur) {
        g_zoom = 1.0;
        g_zoom_pan_x = g_zoom_pan_y = 0;
        g_zoom_img = g_cur;
    }
    preview_layout(it, &inner, &ox, &oy, &dw, &dh, &s);
    ax = pt.x - inner.left;
    ay = pt.y - inner.top;
    ix = (ax - (ox - inner.left)) / s;
    iy = (ay - (oy - inner.top)) / s;
    if (ix < 0) ix = 0;
    if (ix > it->w) ix = it->w;
    if (iy < 0) iy = 0;
    if (iy > it->h) iy = it->h;

    nz = g_zoom * pow(1.25, (double)delta / 120.0);
    if (nz < ZOOM_MIN) nz = ZOOM_MIN;
    if (nz > ZOOM_MAX) nz = ZOOM_MAX;
    if (fabs(nz - g_zoom) < 1e-9) return 1;

    fit = s / g_zoom;
    g_zoom = nz;
    ns = fit * nz;
    ndw = (int)(it->w * ns); if (ndw < 1) ndw = 1;
    ndh = (int)(it->h * ns); if (ndh < 1) ndh = 1;
    nox = ax - ix * ns;
    if (ndw <= aw) {
        if (nox < 0) nox = 0;
        if (nox > aw - ndw) nox = aw - ndw;
    } else {
        if (nox > 0) nox = 0;
        if (nox < aw - ndw) nox = aw - ndw;
    }
    g_zoom_pan_x = (int)nox;
    noy = ay - iy * ns;
    if (ndh <= ah) {
        if (noy < 0) noy = 0;
        if (noy > ah - ndh) noy = ah - ndh;
    } else {
        if (noy > 0) noy = 0;
        if (noy < ah - ndh) noy = ah - ndh;
    }
    g_zoom_pan_y = (int)noy;
    InvalidateRect(hwnd, NULL, FALSE);   /* 同时刷新状态行的缩放百分比 */
    return 1;
}

/* 把 it 的像素(与白色底混合 alpha)绘制到 area 内, 支持滚轮缩放 */
static void draw_image_fit(HDC hdc, const ImgItem *it, const RECT *area)
{
    HBITMAP hb;
    HDC mdc;
    HBITMAP old;
    int dw, dh, ox, oy;

    hb = get_preview_dib((int)(it - g_imgs));
    if (!hb) return;

    preview_layout(it, area, &ox, &oy, &dw, &dh, NULL);
    mdc = CreateCompatibleDC(hdc);
    old = (HBITMAP)SelectObject(mdc, hb);
    SetStretchBltMode(hdc, HALFTONE);
    SetBrushOrgEx(hdc, 0, 0, NULL);
    if (dw == it->w && dh == it->h)
        BitBlt(hdc, ox, oy, dw, dh, mdc, 0, 0, SRCCOPY);
    else
        StretchBlt(hdc, ox, oy, dw, dh, mdc, 0, 0, it->w, it->h, SRCCOPY);
    SelectObject(mdc, old);
    DeleteDC(mdc);
}

/* 滚动条两端的箭头按钮改为 上一张/下一张 切换 (见 WM_HSCROLL) */

static COLORREF btn_color(int id)
{
    switch (id) {
    case 110: case 120: return CLR_HUNXIAO;
    case 111: case 121: return CLR_JIE;
    case 112: case 122: return CLR_REMOVE;
    case 113: case 123: return CLR_RESTORE;
    case 114: case 124: return CLR_SAVE;
    case 130: return CLR_SAVE;
    }
    return RGB(150, 150, 150);
}

static void paint_all(HWND hwnd, HDC hdc, const RECT *rcPaint)
{
    RECT cr, rc;
    HFONT of;
    wchar_t line1[160], line2[160];
    int k;

    GetClientRect(hwnd, &cr);

    /* 切换图片时重置预览缩放, 使状态行与预览保持一致 */
    if (g_cur != g_zoom_img) {
        g_zoom = 1.0;
        g_zoom_pan_x = g_zoom_pan_y = 0;
        g_zoom_img = g_cur;
    }

    /* 复用后备缓冲区 (按窗口大小), 避免每帧 CreateCompatibleBitmap */
    if (!g_buf_dc) { g_buf_dc = CreateCompatibleDC(hdc); g_buf_old = NULL; }
    if (g_buf_w != cr.right || g_buf_h != cr.bottom) {
        if (g_buf_bmp) {
            /* 位图仍被选入 DC 时 DeleteObject 只会延迟释放, 先换回原始位图 */
            if (g_buf_old) SelectObject(g_buf_dc, g_buf_old);
            DeleteObject(g_buf_bmp);
            g_buf_bmp = NULL;
        }
        g_buf_bmp = CreateCompatibleBitmap(hdc, cr.right, cr.bottom);
        if (g_buf_bmp) {
            g_buf_old = SelectObject(g_buf_dc, g_buf_bmp);
            g_buf_w = cr.right; g_buf_h = cr.bottom;
        }
    }
    HDC mdc = g_buf_dc;

    /* 背景 */
    {
        HBRUSH br = CreateSolidBrush(COL_BG);
        FillRect(mdc, &cr, br);
        DeleteObject(br);
    }

    /* 顶栏 */
    rc = cr; rc.bottom = LY(48);
    if (rcPaint && IntersectRect(&rc, &rc, rcPaint)) {
        HBRUSH br = CreateSolidBrush(COL_TOPBAR);
        RECT tbr = cr; tbr.bottom = LY(48);
        FillRect(mdc, &tbr, br);
        DeleteObject(br);
        SetBkMode(mdc, TRANSPARENT);
        of = (HFONT)SelectObject(mdc, g_font_title);
        SetTextColor(mdc, RGB(255, 255, 255));
        rc.left = LX(16); rc.right = LX(400); rc.top = 0; rc.bottom = LY(48);
        DrawTextW(mdc, L"番茄图片混淆", -1, &rc, DT_LEFT | DT_VCENTER | DT_SINGLELINE);
        SelectObject(mdc, g_font);
        rc.left = cr.right - LX(190); rc.right = cr.right - LX(120);
        DrawTextW(mdc, L"线程", -1, &rc, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
        rc.left = cr.right - LX(110); rc.right = cr.right - LX(20);
        DrawTextW(mdc, L"帮助", -1, &rc, DT_RIGHT | DT_VCENTER | DT_SINGLELINE);
        /* “兼容 JPEG”开关 (默认路径左侧), baseline 模式显示绿色 ✓ */
        {
            const wchar_t *label = L"兼容 JPEG";
            RECT rb;
            rb.left = cr.right - LX(520); rb.right = cr.right - LX(380);
            rb.top = 0; rb.bottom = LY(48);
            SetTextColor(mdc, RGB(230, 230, 236));
            DrawTextW(mdc, label, -1, &rb, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
            if (g_jpeg_baseline) {
                SIZE sz;
                int cx, tx;
                GetTextExtentPoint32W(mdc, label, (int)wcslen(label), &sz);
                cx = (rb.left + rb.right) / 2;
                tx = cx + sz.cx / 2 + LX(6);
                {
                    RECT rk;
                    rk.left = tx; rk.right = tx + LX(20);
                    rk.top = 0; rk.bottom = LY(48);
                    SetTextColor(mdc, RGB(76, 175, 80));
                    DrawTextW(mdc, L"✓", -1, &rk,
                              DT_LEFT | DT_VCENTER | DT_SINGLELINE);
                }
            }
            SetTextColor(mdc, RGB(255, 255, 255));
        }
        /* “使用默认路径保存”开关 (线程左侧), 启用时右侧显示绿色 ✓ */
        {
            const wchar_t *label = L"使用默认路径保存";
            RECT rb;
            rb.left = cr.right - LX(380); rb.right = cr.right - LX(200);
            rb.top = 0; rb.bottom = LY(48);
            SetTextColor(mdc, RGB(230, 230, 236));
            DrawTextW(mdc, label, -1, &rb, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
            if (g_use_default_path) {
                SIZE sz;
                int cx, tx;
                GetTextExtentPoint32W(mdc, label, (int)wcslen(label), &sz);
                cx = (rb.left + rb.right) / 2;
                tx = cx + sz.cx / 2 + LX(6);
                {
                    RECT rk;
                    rk.left = tx; rk.right = tx + LX(20);
                    rk.top = 0; rk.bottom = LY(48);
                    SetTextColor(mdc, RGB(76, 175, 80));
                    DrawTextW(mdc, L"✓", -1, &rk,
                              DT_LEFT | DT_VCENTER | DT_SINGLELINE);
                }
            }
            SetTextColor(mdc, RGB(255, 255, 255));
        }
    } else {
        of = (HFONT)SelectObject(mdc, g_font);
    }

    /* 状态行: 处理中/完成时显示进度 */
    rc.left = 0; rc.right = cr.right; rc.top = LY(56); rc.bottom = LY(96);
    if (!rcPaint || IntersectRect(&rc, &rc, rcPaint)) {
        if (g_prog_state == 1) {
            if (g_cancel) swprintf(line1, 160, L"正在取消…");
            else swprintf(line1, 160, L"处理中 %ld/%d（按 Esc 取消）",
                          g_prog_done, g_prog_total);
        } else if (g_prog_state == 3) {
            if (g_cancel) swprintf(line1, 160, L"正在取消…");
            else swprintf(line1, 160, L"载入中 %ld/%d（按 Esc 取消）",
                          g_prog_done, g_prog_total);
        } else if (g_prog_state == 4) {
            if (g_cancel) swprintf(line1, 160, L"正在取消…");
            else swprintf(line1, 160, L"导出中 %ld/%d（按 Esc 取消）",
                          g_prog_done, g_prog_total);
        } else if (g_prog_state == 2 && g_prog_canceled)
            swprintf(line1, 160, L"已取消: %ld/%d", g_prog_done, g_prog_total);
        else if (g_prog_state == 2 && g_prog_is_save && g_prog_fail > 0)
            swprintf(line1, 160, L"导出完成: %d/%d, 导出失败 %d 张",
                     g_prog_total - g_prog_fail, g_prog_total, g_prog_fail);
        else if (g_prog_state == 2 && g_prog_is_save)
            swprintf(line1, 160, L"导出完成: %d/%d", g_prog_total, g_prog_total);
        else if (g_prog_state == 2 && g_prog_is_load && g_prog_fail > 0)
            swprintf(line1, 160, L"载入完成: %d/%d, 载入失败 %d 张",
                     g_prog_total - g_prog_fail, g_prog_total, g_prog_fail);
        else if (g_prog_state == 2 && g_prog_is_load)
            swprintf(line1, 160, L"载入完成: %d/%d", g_prog_total, g_prog_total);
        else if (g_prog_state == 2 && g_prog_fail > 0)
            swprintf(line1, 160, L"处理完成: %d/%d, 处理失败 %d 张",
                     g_prog_total - g_prog_fail, g_prog_total, g_prog_fail);
        else if (g_prog_state == 2)
            swprintf(line1, 160, L"处理完成: %d/%d", g_prog_total, g_prog_total);
        else if (g_count == 0)
            wcscpy(line1, L"建议先查看右上角帮助");
        else
            swprintf(line1, 160, L"已选择 %d 张图片", g_count);
        if (g_cur >= 0) {
            if (fabs(g_zoom - 1.0) > 0.005) {
                RECT po, pi;
                double actual = g_zoom;
                preview_rects(hwnd, &po, &pi);
                if (g_imgs[g_cur].w > 0 && g_imgs[g_cur].h > 0 &&
                    pi.right > pi.left && pi.bottom > pi.top) {
                    double fit = (double)(pi.right - pi.left) / g_imgs[g_cur].w;
                    double fy = (double)(pi.bottom - pi.top) / g_imgs[g_cur].h;
                    if (fy < fit) fit = fy;
                    if (fit > 1.0) fit = 1.0;
                    actual = fit * g_zoom;
                }
                if (fabs(actual - g_zoom) > 0.005)
                    swprintf(line2, 160,
                             L"分辨率: %d x %d | 耗时: %lu ms | 缩放: %d%%（实际 %d%%）",
                             g_imgs[g_cur].w, g_imgs[g_cur].h,
                             (unsigned long)g_last_ms,
                             (int)(g_zoom * 100.0 + 0.5),
                             (int)(actual * 100.0 + 0.5));
                else
                    swprintf(line2, 160,
                             L"分辨率: %d x %d | 耗时: %lu ms | 缩放: %d%%",
                             g_imgs[g_cur].w, g_imgs[g_cur].h,
                             (unsigned long)g_last_ms,
                             (int)(g_zoom * 100.0 + 0.5));
            } else
                swprintf(line2, 160, L"分辨率: %d x %d | 耗时: %lu ms",
                         g_imgs[g_cur].w, g_imgs[g_cur].h, (unsigned long)g_last_ms);
        } else
            wcscpy(line2, L"分辨率: --- x --- | 耗时: --- ms");
        SetBkMode(mdc, TRANSPARENT);
        SelectObject(mdc, g_font);
        SetTextColor(mdc, COL_TEXT);
        rc.left = 0; rc.right = cr.right; rc.top = LY(56); rc.bottom = LY(76);
        DrawTextW(mdc, line1, -1, &rc, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
        SetTextColor(mdc, COL_SUB);
        rc.top = LY(78); rc.bottom = LY(96);
        DrawTextW(mdc, line2, -1, &rc, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
    }

    /* 模式/密钥 标签: 空间曲线混淆(模式0)不显示密钥行 */
    rc.left = LX(16); rc.right = LX(64); rc.top = LY(112); rc.bottom = LY(136);
    if (!rcPaint || IntersectRect(&rc, &rc, rcPaint)) {
        SetBkMode(mdc, TRANSPARENT);
        SetTextColor(mdc, COL_TEXT);
        rc.left = LX(16); rc.right = LX(64); rc.top = LY(112); rc.bottom = LY(136);
        DrawTextW(mdc, L"模式:", -1, &rc, DT_LEFT | DT_VCENTER | DT_SINGLELINE);
        if (get_mode() != 0) {
            rc.top = LY(152); rc.bottom = LY(176);
            DrawTextW(mdc, L"密钥:", -1, &rc, DT_LEFT | DT_VCENTER | DT_SINGLELINE);
            SelectObject(mdc, g_font_small);
            SetTextColor(mdc, COL_SUB);
            rc.left = LX(300); rc.right = cr.right - LX(16);
            rc.top = LY(152); rc.bottom = LY(176);
            DrawTextW(mdc, L"除空间曲线混淆外共用; PE1/PE2 填 0~1 小数", -1, &rc,
                      DT_LEFT | DT_VCENTER | DT_SINGLELINE);
            SelectObject(mdc, g_font);
        }
    }

    /* 预览区 */
    rc.left = LX(16); rc.top = LY(192); rc.right = cr.right - LX(16); rc.bottom = LY(696);
    if (!rcPaint || IntersectRect(&rc, &rc, rcPaint)) {
        RECT pv;
        pv.left = LX(16); pv.top = LY(192); pv.right = cr.right - LX(16); pv.bottom = LY(696);
        {
            HBRUSH br = CreateSolidBrush(RGB(255, 255, 255));
            FillRect(mdc, &pv, br);
            DeleteObject(br);
            br = CreateSolidBrush(RGB(214, 214, 222));
            FrameRect(mdc, &pv, br);
            DeleteObject(br);
        }
        if (g_prog_state == 1) {
            SetTextColor(mdc, COL_SUB);
            DrawTextW(mdc, L"处理中…", -1, &pv, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
        } else if (g_cur >= 0) {
            RECT inner = pv;
            HRGN clip;
            InflateRect(&inner, -2, -2);
            clip = CreateRectRgn(inner.left, inner.top, inner.right, inner.bottom);
            SelectClipRgn(mdc, clip);
            draw_image_fit(mdc, &g_imgs[g_cur], &inner);
            SelectClipRgn(mdc, NULL);
            DeleteObject(clip);
        } else {
            SetTextColor(mdc, COL_SUB);
            DrawTextW(mdc, L"暂无图片", -1, &pv, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
        }
    }

    /* 缩略图栏: 像素级平滑滚动, 末尾固定一个“+”添加块 */
    {
        RECT srect;
        srect.left = LX(STRIP_X); srect.top = LY(STRIP_Y);
        srect.right = srect.left + LX(STRIP_W); srect.bottom = srect.top + LY(THUMB);
        if (!rcPaint || IntersectRect(&srect, &srect, rcPaint)) {
            int first = g_scroll_px / SLOT;
            int last = (g_scroll_px + STRIP_W) / SLOT;
            HRGN clip = CreateRectRgn(srect.left, srect.top, srect.right, srect.bottom + 1);
            SelectClipRgn(mdc, clip);
            DeleteObject(clip);
            for (k = first; k <= last; k++) {
                RECT tr;
                tr.left = LX(STRIP_X) + (int)(k * SLOT * g_sx) - (int)(g_scroll_px * g_sx);
                tr.top = LY(STRIP_Y);
                tr.right = tr.left + LX(THUMB);
                tr.bottom = tr.top + LY(THUMB);
                if (k < g_count) {
                    RECT inner = tr;
                    HBRUSH br = CreateSolidBrush(RGB(255, 255, 255));
                    FillRect(mdc, &tr, br);
                    DeleteObject(br);
                    InflateRect(&inner, -2, -2);
                    if (g_prog_state == 1) {
                        br = CreateSolidBrush(RGB(232, 232, 238));
                        FillRect(mdc, &inner, br);
                        DeleteObject(br);
                    } else {
                        if (!g_imgs[k].thumb) g_imgs[k].thumb = make_thumb_dib(&g_imgs[k]);
                        if (g_imgs[k].thumb) {
                            HDC tdc = CreateCompatibleDC(mdc);
                            HBITMAP ob = (HBITMAP)SelectObject(tdc, g_imgs[k].thumb);
                            SetStretchBltMode(mdc, HALFTONE);
                            StretchBlt(mdc, inner.left, inner.top,
                                       inner.right - inner.left,
                                       inner.bottom - inner.top,
                                       tdc, 0, 0, THUMB, THUMB, SRCCOPY);
                            SelectObject(tdc, ob);
                            DeleteDC(tdc);
                        }
                    }
                    if (g_imgs[k].fail) {
                        br = CreateSolidBrush(RGB(239, 83, 80));
                        FrameRect(mdc, &tr, br);
                        {
                            RECT t2 = tr;
                            InflateRect(&t2, -1, -1);
                            FrameRect(mdc, &t2, br);
                        }
                        DeleteObject(br);
                    } else {
                        br = CreateSolidBrush(k == g_cur ? COL_ACCENT
                                                         : RGB(190, 190, 200));
                        FrameRect(mdc, &tr, br);
                        if (k == g_cur) {
                            RECT t2 = tr;
                            InflateRect(&t2, -1, -1);
                            FrameRect(mdc, &t2, br);
                        }
                        DeleteObject(br);
                    }
                } else if (k == g_count) {
                    HBRUSH br = CreateSolidBrush(RGB(232, 232, 238));
                    FillRect(mdc, &tr, br);
                    DeleteObject(br);
                    br = CreateSolidBrush(RGB(190, 190, 200));
                    FrameRect(mdc, &tr, br);
                    DeleteObject(br);
                    SetBkMode(mdc, TRANSPARENT);
                    SetTextColor(mdc, COL_SUB);
                    DrawTextW(mdc, L"+", -1, &tr,
                              DT_CENTER | DT_VCENTER | DT_SINGLELINE);
                } else {
                    break;
                }
            }
            SelectClipRgn(mdc, NULL);
        }
    }


    /* 保存结果气泡: 画在最上层, 数秒后由 TIMER_TOAST 自动清除 */
    if (g_toast_text[0]) {
        RECT tr, tx;
        HBRUSH br;
        HPEN pn;
        HGDIOBJ ob, op;
        toast_rect(hwnd, &tr);
        br = CreateSolidBrush(g_toast_err ? RGB(253, 235, 236)
                                          : RGB(232, 245, 233));
        pn = CreatePen(PS_SOLID, 1, g_toast_err ? RGB(229, 57, 53)
                                                : RGB(76, 175, 80));
        ob = SelectObject(mdc, br);
        op = SelectObject(mdc, pn);
        RoundRect(mdc, tr.left, tr.top, tr.right, tr.bottom,
                  LX(12), LX(12));
        SelectObject(mdc, ob);
        SelectObject(mdc, op);
        DeleteObject(br);
        DeleteObject(pn);
        SetBkMode(mdc, TRANSPARENT);
        SelectObject(mdc, g_font_small);
        SetTextColor(mdc, g_toast_err ? RGB(150, 20, 20) : RGB(27, 94, 32));
        tx = tr;
        InflateRect(&tx, -LX(8), -LY(6));
        DrawTextW(mdc, g_toast_text, -1, &tx,
                  DT_CENTER | DT_VCENTER | DT_WORDBREAK);
    }

    SelectObject(mdc, of);
    BitBlt(hdc, 0, 0, cr.right, cr.bottom, mdc, 0, 0, SRCCOPY);
}

/* 按缩放比例重建字体, 并下发到所有子控件 */
static void recreate_fonts(void)
{
    HFONT f1, f2, f3;
    int h1 = (int)(-15.0 * g_sx);
    int h2 = (int)(-20.0 * g_sx);
    int h3 = (int)(-12.0 * g_sx);
    if (h1 >= 0) h1 = -15;
    if (h2 >= 0) h2 = -20;
    if (h3 >= 0) h3 = -12;
    f1 = CreateFontW(h1, 0, 0, 0, FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET,
                     OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                     CLEARTYPE_QUALITY, DEFAULT_PITCH, L"Microsoft YaHei UI");
    f2 = CreateFontW(h2, 0, 0, 0, FW_BOLD, 0, 0, 0, DEFAULT_CHARSET,
                     OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                     CLEARTYPE_QUALITY, DEFAULT_PITCH, L"Microsoft YaHei UI");
    f3 = CreateFontW(h3, 0, 0, 0, FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET,
                     OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                     CLEARTYPE_QUALITY, DEFAULT_PITCH, L"Microsoft YaHei UI");
    {
        /* 先替换子控件字体, 再删除旧字体, 避免删除仍被控件引用的 GDI 对象 */
        HFONT o1 = g_font, o2 = g_font_title, o3 = g_font_small;
        g_font = f1; g_font_title = f2; g_font_small = f3;
        if (g_hwnd) {
            HWND c = GetWindow(g_hwnd, GW_CHILD);
            while (c) {
                SendMessageW(c, WM_SETFONT, (WPARAM)g_font, TRUE);
                c = GetWindow(c, GW_HWNDNEXT);
            }
        }
        if (o1) DeleteObject(o1);
        if (o2) DeleteObject(o2);
        if (o3) DeleteObject(o3);
    }
}

/* 按缩放比例重排所有子控件 */
static void layout_children(HWND hwnd)
{
    int i;
    UINT swp = SWP_NOZORDER | SWP_NOACTIVATE;
    if (g_combo)
        SetWindowPos(g_combo, NULL, LX(70), LY(110), LX(420), LY(300), swp);
    if (g_key)
        SetWindowPos(g_key, NULL, LX(70), LY(152), LX(220), LY(26), swp);
    for (i = 0; i < 5; i++) {
        HWND b1 = GetDlgItem(hwnd, 110 + i);
        HWND b2 = GetDlgItem(hwnd, 120 + i);
        if (b1) SetWindowPos(b1, NULL, LX(16 + i * (131 + 8)), LY(784),
                             LX(131), LY(40), swp);
        if (b2) SetWindowPos(b2, NULL, LX(16 + i * (131 + 8)), LY(832),
                             LX(131), LY(40), swp);
    }
    if (g_btn_add)
        SetWindowPos(g_btn_add, NULL, LX(250), LY(430), LX(220), LY(56), swp);
    if (g_scroll)
        SetWindowPos(g_scroll, NULL, LX(STRIP_X), LY(SCROLL_Y),
                     LX(STRIP_W), LY(SCROLL_H), swp);
}

/* 返回图片下标; -1 = “+”添加块; -2 = 不在缩略图上 */
static int hit_thumb(int x, int y)
{
    int rx, k;
    if (y < STRIP_Y || y > STRIP_Y + THUMB) return -2;
    if (x < STRIP_X || x >= STRIP_X + STRIP_W) return -2;
    rx = x - STRIP_X + g_scroll_px;
    if (rx < 0 || rx >= strip_content_w()) return -2;
    k = rx / SLOT;
    if (rx % SLOT >= THUMB) return -2;   /* 槽位间隙 */
    if (k < g_count) return k;
    return -1;                           /* “+”添加块 */
}

/* 左/右按钮: 上一张 / 下一张 (每次只切换一张, 到边界停止) */
static void select_step(int d)
{
    int n;
    if (ui_busy() || g_count <= 0) return;
    n = g_cur + d;
    if (n < 0) n = 0;
    if (n >= g_count) n = g_count - 1;
    if (n != g_cur) { g_cur = n; refresh_ui(); }
}

static LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    switch (msg) {
    case WM_CREATE: {
        int i;
        static const wchar_t *kRow1[] = { L"混淆", L"解混淆", L"移除", L"还原", L"存本图" };
        static const wchar_t *kRow2[] = { L"全部", L"全部", L"全部", L"全部", L"全部" };

        g_hwnd = hwnd;
        load_use_default_path();   /* 恢复上次的“使用默认路径保存”开关 */
        load_jpeg_baseline();      /* 恢复“兼容 JPEG”(baseline) 开关 */
        load_thread_mode();        /* 恢复上次选择的线程数 (默认一半) */
        recreate_fonts();

        g_combo = CreateWindowW(L"COMBOBOX", L"",
                      WS_CHILD | WS_VISIBLE | CBS_DROPDOWNLIST | WS_VSCROLL,
                      LX(70), LY(110), LX(420), LY(300), hwnd, (HMENU)100, NULL, NULL);
        for (i = 0; i < 6; i++)
            SendMessageW(g_combo, CB_ADDSTRING, 0, (LPARAM)kModeNames[i]);
        SendMessageW(g_combo, CB_SETCURSEL, 0, 0);

        g_key = CreateWindowExW(WS_EX_CLIENTEDGE, L"EDIT", L"0.666",
                      WS_CHILD | ES_AUTOHSCROLL,
                      LX(70), LY(152), LX(220), LY(26), hwnd, (HMENU)101, NULL, NULL);

        for (i = 0; i < 5; i++) {
            CreateWindowW(L"BUTTON", kRow1[i],
                      WS_CHILD | WS_VISIBLE | BS_OWNERDRAW,
                      LX(16 + i * (131 + 8)), LY(784), LX(131), LY(40),
                      hwnd, (HMENU)(INT_PTR)(110 + i), NULL, NULL);
            CreateWindowW(L"BUTTON", kRow2[i],
                      WS_CHILD | WS_VISIBLE | BS_OWNERDRAW,
                      LX(16 + i * (131 + 8)), LY(832), LX(131), LY(40),
                      hwnd, (HMENU)(INT_PTR)(120 + i), NULL, NULL);
        }
        g_btn_add = CreateWindowW(L"BUTTON", L"添加图片（可选多张）",
                      WS_CHILD | BS_OWNERDRAW,
                      LX(250), LY(430), LX(220), LY(56), hwnd, (HMENU)130, NULL, NULL);
        /* 缩略图栏下方的水平滚动条 (替代原翻页箭头) */
        g_scroll = CreateWindowW(L"SCROLLBAR", L"",
                      WS_CHILD | SBS_HORZ,
                      LX(STRIP_X), LY(SCROLL_Y), LX(STRIP_W), LY(SCROLL_H),
                      hwnd, (HMENU)140, NULL, NULL);

        {
            SYSTEM_INFO si;
            GetSystemInfo(&si);
            g_cpu = (int)si.dwNumberOfProcessors;
            if (g_cpu < 1) g_cpu = 1;
        }

        layout_children(hwnd);
        {
            HWND c = GetWindow(hwnd, GW_CHILD);
            while (c) {
                SendMessageW(c, WM_SETFONT, (WPARAM)g_font, TRUE);
                c = GetWindow(c, GW_HWNDNEXT);
            }
        }
        DragAcceptFiles(hwnd, TRUE);
        update_key_visibility();   /* 默认空间曲线混淆, 隐藏密钥框 */
        refresh_ui();
        return 0;
    }
    case WM_DROPFILES: {
        HDROP hd = (HDROP)wp;
        UINT n = DragQueryFileW(hd, 0xFFFFFFFF, NULL, 0);
        UINT i;
        wchar_t buf[MAX_PATH];
        PathList pl = { 0, NULL };
        if (ui_busy()) { DragFinish(hd); return 0; }
        for (i = 0; i < n; i++) {
            if (DragQueryFileW(hd, i, buf, MAX_PATH) > 0)
                pathlist_add(&pl, buf);
        }
        DragFinish(hd);
        start_load(&pl);
        return 0;
    }
    case WM_LBUTTONDOWN: {
        int x = PX2L((short)LOWORD(lp)), y = PY2L((short)HIWORD(lp));
        if (y < 48 && x >= CLIENT_W - 190 && x < CLIENT_W - 110) {
            show_thread_menu(hwnd); return 0;
        }
        if (y < 48 && x >= CLIENT_W - 110) { show_about(hwnd); return 0; }
        /* “兼容 JPEG”开关 */
        if (y < 48 && x >= CLIENT_W - 520 && x < CLIENT_W - 380) {
            g_jpeg_baseline = !g_jpeg_baseline;
            save_jpeg_baseline();
            InvalidateRect(hwnd, NULL, FALSE);
            return 0;
        }
        /* “使用默认路径保存”开关 */
        if (y < 48 && x >= CLIENT_W - 380 && x < CLIENT_W - 200) {
            RECT tr;
            g_use_default_path = !g_use_default_path;
            save_use_default_path();
            tr.left = LX(CLIENT_W - 380); tr.right = LX(CLIENT_W - 200);
            tr.top = 0; tr.bottom = LY(48);
            InvalidateRect(hwnd, &tr, FALSE);
            return 0;
        }
        /* 点击预览区: 把焦点交回主窗口, 滚轮缩放才稳定 */
        if (g_cur >= 0 && x >= 16 && x < CLIENT_W - 16 &&
            y >= 192 && y < 696) {
            SetFocus(hwnd);
            return 0;
        }
        /* 缩略图栏: 按下先记起点, 移动阈值内视为点击, 超过则进入拖动滚动 */
        if (!ui_busy() && g_count > 0 &&
            y >= STRIP_Y && y <= STRIP_Y + THUMB &&
            x >= STRIP_X && x < STRIP_X + STRIP_W) {
            g_dragging = 1;
            g_drag_moved = 0;
            g_drag_x0 = x;
            g_drag_y0 = y;
            g_drag_scroll0 = g_scroll_px;
            SetCapture(hwnd);
        }
        return 0;
    }
    case WM_MOUSEMOVE:
        if (g_dragging) {
            int x = PX2L((short)LOWORD(lp));
            int dx = x - g_drag_x0;
            if (!g_drag_moved && (dx > 4 || dx < -4)) g_drag_moved = 1;
            if (g_drag_moved) {
                g_scroll_px = g_drag_scroll0 - dx;
                clamp_scroll();
                sync_scroll();      /* 滚动条滑块同步 (此时主窗口持有捕获) */
                repaint_strip();
            }
            return 0;
        }
        break;
    case WM_LBUTTONUP:
        if (g_dragging) {
            int moved = g_drag_moved;
            g_dragging = 0;
            ReleaseCapture();
            if (!moved) {
                /* 视为点击: 选中图片 / 点“+”添加 */
                int t = hit_thumb(g_drag_x0, g_drag_y0);
                if (t == -1) add_images_dialog();
                else if (t >= 0) { g_cur = t; refresh_ui(); }
            }
            return 0;
        }
        break;
    case WM_MOUSEWHEEL:
        if (preview_wheel(hwnd, wp, lp)) return 0;
        break;
    case WM_CAPTURECHANGED:
        g_dragging = 0;
        break;
    case WM_DPICHANGED: {
        RECT *prc = (RECT *)lp;
        g_dpi = HIWORD(wp);
        SetWindowPos(hwnd, NULL, prc->left, prc->top,
                     prc->right - prc->left, prc->bottom - prc->top,
                     SWP_NOZORDER | SWP_NOACTIVATE);
        return 0;
    }
    case WM_GETMINMAXINFO: {
        MINMAXINFO *m = (MINMAXINFO *)lp;
        RECT r = { 0, 0, MIN_CLIENT_W * (int)g_dpi / 96,
                        MIN_CLIENT_H * (int)g_dpi / 96 };
        AdjustWindowRect(&r, WS_OVERLAPPEDWINDOW, FALSE);
        m->ptMinTrackSize.x = r.right - r.left;
        m->ptMinTrackSize.y = r.bottom - r.top;
        return 0;
    }
    case WM_SIZE: {
        int cw = LOWORD(lp), ch = HIWORD(lp);
        if (cw <= 0 || ch <= 0) return 0;
        g_sx = (double)cw / CLIENT_W;
        g_sy = (double)ch / CLIENT_H;
        recreate_fonts();
        layout_children(hwnd);
        sync_scroll();
        InvalidateRect(hwnd, NULL, FALSE);
        return 0;
    }
    case WM_TIMER:
        if (wp == TIMER_PROG &&
            (g_prog_state == 1 || g_prog_state == 3 || g_prog_state == 4)) {
            repaint_status();
            return 0;
        }
        if (wp == TIMER_TOAST) {
            KillTimer(hwnd, TIMER_TOAST);
            g_toast_text[0] = 0;
            InvalidateRect(hwnd, NULL, FALSE);
            return 0;
        }
        break;
    case WM_LOADDONE: {
        LoadJob *job = (LoadJob *)lp;
        KillTimer(hwnd, TIMER_PROG);
        if (job) {
            int i;
            if (job->tmp) {
                /* 后台线程已把像素全部读入 tmp, 这里一次性提交到列表 */
                for (i = 0; i < job->n; i++) {
                    ImgItem *it = &job->tmp[i];
                    if (it->fail) continue;
                    if (g_count >= MAX_IMGS) {
                        if (it->pix != it->orig) free(it->pix);
                        free(it->orig);
                        g_prog_fail++;
                        continue;
                    }
                    g_imgs[g_count] = *it;   /* 结构体拷贝, 转移指针所有权 */
                    g_count++;
                }
                free(job->tmp);
            }
            g_prog_fail += job->fail + job->mem_skip;
            if (g_cur < 0 && g_count > 0) g_cur = 0;
            if (job->fail > 0) {
                wchar_t msg[MAX_PATH + 80];
                swprintf(msg, MAX_PATH + 80,
                         L"%d 张图片无法读取 (支持 PNG/JPG/BMP/GIF 等)\n%ls",
                         job->fail, job->first_fail);
                MessageBoxW(hwnd, msg, L"部分图片载入失败",
                            MB_ICONWARNING | MB_OK);
            }
            if (job->mem_skip > 0) {
                wchar_t msg[256];
                swprintf(msg, 256,
                         L"可用内存不足，已跳过 %d 张图片\n建议减少单次导入数量，或分多次处理",
                         job->mem_skip);
                MessageBoxW(hwnd, msg, L"内存不足", MB_ICONWARNING | MB_OK);
            }
            free(job->paths);
            free(job);
        }
        g_prog_state = 2;   /* 状态行显示“载入完成: n/N[, 载入失败 f 张]” */
        refresh_ui();
        return 0;
    }
    case WM_SAVEDONE: {
        SaveJob *job = (SaveJob *)lp;
        KillTimer(hwnd, TIMER_PROG);
        if (job) {
            wchar_t msg[256], leaf[MAX_PATH];
            const wchar_t *p;
            int canceled = job->canceled || g_cancel;
            g_prog_fail = job->fail;
            if (canceled) InterlockedExchange(&g_prog_canceled, 1);
            p = wcsrchr(job->folder, L'\\');
            wcsncpy(leaf, p ? p + 1 : job->folder, MAX_PATH - 1);
            leaf[MAX_PATH - 1] = 0;
            if (wcslen(leaf) > 16) { leaf[15] = L'…'; leaf[16] = 0; }
            if (canceled)
                swprintf(msg, 256, L"已取消: 已保存 %d/%d 张", job->ok, job->n);
            else if (job->fail > 0 && job->renamed > 0)
                swprintf(msg, 256, L"已保存 %d/%d 张\n%d 张失败 · %d 个重命名",
                         job->ok, job->n, job->fail, job->renamed);
            else if (job->fail > 0)
                swprintf(msg, 256, L"已保存 %d/%d 张\n%d 张失败",
                         job->ok, job->n, job->fail);
            else if (job->renamed > 0)
                swprintf(msg, 256, L"已保存 %d/%d 张\n%d 个同名已重命名",
                         job->ok, job->n, job->renamed);
            else
                swprintf(msg, 256, L"已保存 %d/%d 张", job->ok, job->n);
            if (leaf[0]) {
                size_t l = wcslen(msg);
                if (l + 2 + wcslen(leaf) < 256) {
                    msg[l] = L'\n';
                    wcscpy(msg + l + 1, leaf);
                }
            }
            show_toast(msg, canceled ? 1 : (job->fail > 0));
            free(job->names);
            free(job);
        }
        g_prog_state = 2;   /* 状态行显示“导出完成: n/N[, 导出失败 f 张]” */
        refresh_ui();
        return 0;
    }
    case WM_BATCHDONE: {
        BatchJob *j = (BatchJob *)lp;
        KillTimer(hwnd, TIMER_PROG);
        if (j) {
            g_prog_fail = j->fail;
            g_last_ms = j->ms;
            if (j->is_restore) {
                /* 像素被还原: 丢弃所有缩略图/预览缓存, 避免显示旧内容 */
                int i;
                for (i = 0; i < g_count; i++) {
                    if (g_imgs[i].thumb) {
                        DeleteObject(g_imgs[i].thumb);
                        g_imgs[i].thumb = NULL;
                    }
                }
                if (g_preview_bmp) { DeleteObject(g_preview_bmp); g_preview_bmp = NULL; }
                g_preview_k = -1;
                g_preview_pixptr = NULL;
            }
            free(j->aa);
            free(j);
        }
        if (g_prog_canceled) show_toast(L"已取消处理", 1);
        g_prog_state = 2;
        g_prog_is_load = 0;
        g_prog_is_save = 0;
        refresh_ui();
        return 0;
    }
    case WM_CLOSE:
        if (g_prog_state == 1) {
            MessageBoxW(hwnd, L"正在处理图片，请稍候…", L"提示",
                        MB_ICONINFORMATION | MB_OK);
            return 0;
        }
        if (g_prog_state == 3) {
            MessageBoxW(hwnd, L"正在载入图片，请稍候…", L"提示",
                        MB_ICONINFORMATION | MB_OK);
            return 0;
        }
        if (g_prog_state == 4) {
            MessageBoxW(hwnd, L"正在导出图片，请稍候…", L"提示",
                        MB_ICONINFORMATION | MB_OK);
            return 0;
        }
        DestroyWindow(hwnd);
        return 0;
    case WM_DRAWITEM: {
        DRAWITEMSTRUCT *dis = (DRAWITEMSTRUCT *)lp;
        HBRUSH br;
        COLORREF cl;
        wchar_t text[128];
        int id = (int)dis->CtlID;
        if (dis->CtlType != ODT_BUTTON) break;
        cl = btn_color(id);
        if (dis->itemState & ODS_DISABLED)
            cl = RGB(180, 180, 188);
        else if (dis->itemState & ODS_SELECTED)
            cl = RGB(GetRValue(cl) * 4 / 5, GetGValue(cl) * 4 / 5, GetBValue(cl) * 4 / 5);
        br = CreateSolidBrush(cl);
        FillRect(dis->hDC, &dis->rcItem, br);
        DeleteObject(br);
        SetBkMode(dis->hDC, TRANSPARENT);
        SetTextColor(dis->hDC, RGB(255, 255, 255));
        SelectObject(dis->hDC, g_font);
        GetWindowTextW(dis->hwndItem, text, 128);
        DrawTextW(dis->hDC, text, -1, &dis->rcItem,
                  DT_CENTER | DT_VCENTER | DT_SINGLELINE);
        return 0;
    }
    case WM_PAINT: {
        PAINTSTRUCT ps;
        HDC hdc = BeginPaint(hwnd, &ps);
        paint_all(hwnd, hdc, &ps.rcPaint);
        EndPaint(hwnd, &ps);
        return 0;
    }
    case WM_ERASEBKGND:
        return 1;
    case WM_COMMAND:
        switch (LOWORD(wp)) {
        case 100:
            /* 模式下拉框切换: 空间曲线混淆(0)隐藏密钥框 */
            if (HIWORD(wp) == CBN_SELCHANGE) {
                update_key_visibility();
                SetFocus(hwnd);   /* 焦点回到主窗口, 滚轮用于预览缩放 */
            }
            return 0;
        case 110: op_process(0, 0); return 0;
        case 111: op_process(1, 0); return 0;
        case 112: op_remove(0); return 0;
        case 113: op_restore(0); return 0;
        case 114: op_save(0); return 0;
        case 120: op_process(0, 1); return 0;
        case 121: op_process(1, 1); return 0;
        case 122: op_remove(1); return 0;
        case 123: op_restore(1); return 0;
        case 124: op_save(1); return 0;
        case 130: if (!ui_busy()) add_images_dialog(); return 0;
        }
        return 0;
    case WM_HSCROLL:
        if (g_scroll && (HWND)lp == g_scroll) {
            SCROLLINFO si;
            int old = g_scroll_px;
            switch (LOWORD(wp)) {
            case SB_LINELEFT:  select_step(-1); return 0;   /* 左箭头: 上一张 */
            case SB_LINERIGHT: select_step(1);  return 0;   /* 右箭头: 下一张 */
            case SB_PAGELEFT:  g_scroll_px -= STRIP_W; break;
            case SB_PAGERIGHT: g_scroll_px += STRIP_W; break;
            case SB_THUMBTRACK:
                /* 拖动中: 只更新缩略图, 不能 SetScrollInfo, 否则会中断拖动 */
                ZeroMemory(&si, sizeof(si));
                si.cbSize = sizeof(si);
                si.fMask = SIF_TRACKPOS;
                GetScrollInfo(g_scroll, SB_CTL, &si);
                g_scroll_px = si.nTrackPos;
                clamp_scroll();
                repaint_strip();
                return 0;
            case SB_THUMBPOSITION:
                ZeroMemory(&si, sizeof(si));
                si.cbSize = sizeof(si);
                si.fMask = SIF_TRACKPOS;
                GetScrollInfo(g_scroll, SB_CTL, &si);
                g_scroll_px = si.nTrackPos;
                clamp_scroll();
                sync_scroll();   /* 拖动结束后同步滑块位置 */
                repaint_strip();
                return 0;
            }
            clamp_scroll();
            if (g_scroll_px != old) { sync_scroll(); repaint_strip(); }
            return 0;
        }
        break;
    case WM_DESTROY: {
        int i;
        for (i = 0; i < g_count; i++) {
            if (g_imgs[i].pix != g_imgs[i].orig) free(g_imgs[i].pix);
            free(g_imgs[i].orig);
            if (g_imgs[i].thumb) DeleteObject(g_imgs[i].thumb);
        }
        if (g_preview_bmp) { DeleteObject(g_preview_bmp); g_preview_bmp = NULL; }
        if (g_buf_bmp) {
            if (g_buf_old) SelectObject(g_buf_dc, g_buf_old);
            DeleteObject(g_buf_bmp);
            g_buf_bmp = NULL;
        }
        if (g_buf_dc) { DeleteDC(g_buf_dc); g_buf_dc = NULL; }
        if (g_font) DeleteObject(g_font);
        if (g_font_title) DeleteObject(g_font_title);
        if (g_font_small) DeleteObject(g_font_small);
        PostQuitMessage(0);
        return 0;
    }
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

/* ============================== 入口 ==================================== */

/* 命令行模式下把信息输出到父进程控制台 (GUI 子系统的 exe 默认没有控制台) */
static int g_console;

static void attach_console(void)
{
    HANDLE h;
    g_console = AttachConsole(ATTACH_PARENT_PROCESS) != 0;
    h = GetStdHandle(STD_ERROR_HANDLE);
    if (h && h != INVALID_HANDLE_VALUE) g_console = 1;   /* 已重定向到文件/管道 */
}

static void con_write(const wchar_t *s)
{
    HANDLE h;
    DWORD n = 0;
    int len = (int)wcslen(s);
    char utf8[4096];

    if (!g_console || len <= 0) return;
    h = GetStdHandle(STD_ERROR_HANDLE);
    if (!h || h == INVALID_HANDLE_VALUE) return;
    if (WriteConsoleW(h, s, (DWORD)len, &n, NULL)) return;
    n = (DWORD)WideCharToMultiByte(CP_UTF8, 0, s, len, utf8, sizeof(utf8), NULL, NULL);
    if (n) WriteFile(h, utf8, n, &n, NULL);
}

static int cli_main(int argc, wchar_t **argv)
{
    /* xiaofanqie.exe <输入> <输出> <模式> [密钥] [参数] [reverse 0/1]
       与 GUI 一致: 密钥默认 0.666; 参数省略时若密钥是合法小数则用作参数 */
    int mode = -1, reverse = 0, i, ow = 0, oh = 0;
    unsigned char key[2048];
    int keylen = 0;
    double param = 0.666;
    wchar_t errbuf[1024] = L"";

    if (argc < 4) return 2;

    if (_wcsicmp(argv[3], L"gilbert") == 0) mode = 0;
    else if (_wcsicmp(argv[3], L"b") == 0) mode = 1;
    else if (_wcsicmp(argv[3], L"c") == 0) mode = 2;
    else if (_wcsicmp(argv[3], L"c2") == 0) mode = 3;
    else if (_wcsicmp(argv[3], L"pe1") == 0) mode = 4;
    else if (_wcsicmp(argv[3], L"pe2") == 0) mode = 5;
    if (mode < 0) {
        const wchar_t *u = L"模式必须是 gilbert | b | c | c2 | pe1 | pe2\n"
                           L"用法: xiaofanqie.exe <输入> <输出> <模式> [密钥] [参数] [reverse 0/1]";
        if (g_console) { con_write(u); con_write(L"\n"); }
        else MessageBoxW(NULL, u, L"小番茄图片混淆", MB_ICONWARNING | MB_OK);
        return 3;
    }

    if (argc >= 5 && argv[4][0]) keylen = utf16_to_mutf8(argv[4], key, sizeof(key));
    else keylen = utf16_to_mutf8(L"0.666", key, sizeof(key));
    if (argc >= 6 && argv[5][0]) param = wcstod(argv[5], NULL);
    else if (argc >= 5 && argv[4][0]) {
        double v = wcstod(argv[4], NULL);
        if (v > 0.0 && v < 1.0) param = v;
    }
    if (argc >= 7) reverse = _wtoi(argv[6]) != 0;

    i = process_file(argv[1], argv[2], mode, key, (size_t)keylen, param,
                     reverse, &ow, &oh, errbuf, 1024);
    if (i != 0) {
        if (g_console) {
            con_write(errbuf[0] ? errbuf : L"处理失败");
            con_write(L"\n");
        } else {
            MessageBoxW(NULL, errbuf[0] ? errbuf : L"处理失败",
                        L"小番茄图片混淆", MB_ICONERROR | MB_OK);
        }
        return 1;
    }
    if (g_console) {
        wchar_t ok[1024];
        swprintf(ok, 1024, L"完成: %ls -> %ls (%dx%d)\n", argv[1], argv[2], ow, oh);
        con_write(ok);
    }
    return 0;
}

/* 判断第 3 个参数是不是模式名: 是 → 命令行; 否 → 当作图片路径预载进 GUI */
static int is_mode_name(const wchar_t *s)
{
    return _wcsicmp(s, L"gilbert") == 0 || _wcsicmp(s, L"b") == 0 ||
           _wcsicmp(s, L"c") == 0 || _wcsicmp(s, L"c2") == 0 ||
           _wcsicmp(s, L"pe1") == 0 || _wcsicmp(s, L"pe2") == 0;
}

int WINAPI wWinMain(HINSTANCE hInst, HINSTANCE hPrev, LPWSTR cmdline, int show)
{
    int argc = 0;
    wchar_t **argv = CommandLineToArgvW(GetCommandLineW(), &argc);

    if (argv && argc >= 4 && is_mode_name(argv[3])) {
        int rc;
        attach_console();
        rc = cli_main(argc, argv);
        LocalFree(argv);
        return rc;
    }

    CoInitialize(NULL);
    {
        HMODULE u32 = GetModuleHandleW(L"user32.dll");
        typedef BOOL (WINAPI *SetDpiCtxFn)(HANDLE);
        typedef UINT (WINAPI *GetDpiFn)(void);
        SetDpiCtxFn setctx = (SetDpiCtxFn)(void *)GetProcAddress(
            u32, "SetProcessDpiAwarenessContext");
        GetDpiFn getdpi = (GetDpiFn)(void *)GetProcAddress(u32, "GetDpiForSystem");
        if (setctx) setctx((HANDLE)(LONG_PTR)-4);   /* PER_MONITOR_AWARE_V2 */
        else SetProcessDPIAware();
        if (getdpi) g_dpi = getdpi();
        else {
            HDC dc = GetDC(NULL);
            g_dpi = (UINT)GetDeviceCaps(dc, LOGPIXELSX);
            ReleaseDC(NULL, dc);
        }
        if (g_dpi < 72 || g_dpi > 480) g_dpi = 96;
    }
    {
        WNDCLASSEXW wc;
        HWND hwnd;
        MSG msg;
        RECT r;
        int basew = (int)((double)CLIENT_W * g_dpi / 96.0 + 0.5);
        int baseh = (int)((double)CLIENT_H * g_dpi / 96.0 + 0.5);
        int w = basew, h = baseh;

        /* 小屏幕/低分辨率: 按工作区等比缩小初始窗口, 避免底部按钮跑到屏幕外 */
        {
            RECT wa;
            if (SystemParametersInfoW(SPI_GETWORKAREA, 0, &wa, 0)) {
                int availw = wa.right - wa.left - 40;
                int availh = wa.bottom - wa.top - 40;
                double s = 1.0;
                if (availw > 0 && (double)w > availw) s = (double)availw / w;
                if (availh > 0 && (double)h * s > availh) s = (double)availh / h;
                if (s < (double)MIN_CLIENT_W / CLIENT_W)
                    s = (double)MIN_CLIENT_W / CLIENT_W;
                w = (int)(basew * s + 0.5);
                h = (int)(baseh * s + 0.5);
            }
        }

        ZeroMemory(&wc, sizeof(wc));
        wc.cbSize = sizeof(wc);
        wc.lpfnWndProc = WndProc;
        wc.hInstance = hInst;
        wc.hCursor = LoadCursor(NULL, IDC_ARROW);
        wc.hbrBackground = (HBRUSH)(COLOR_BTNFACE + 1);
        wc.lpszClassName = L"FqtWindow";
        wc.hIcon = (HICON)LoadImageW(hInst, MAKEINTRESOURCEW(IDI_APPICON),
                                     IMAGE_ICON, 32, 32, LR_DEFAULTCOLOR);
        wc.hIconSm = (HICON)LoadImageW(hInst, MAKEINTRESOURCEW(IDI_APPICON),
                                       IMAGE_ICON, 16, 16, LR_DEFAULTCOLOR);
        if (!wc.hIcon) wc.hIcon = LoadIcon(NULL, IDI_APPLICATION);
        RegisterClassExW(&wc);

        r.left = 0; r.top = 0; r.right = w; r.bottom = h;
        AdjustWindowRect(&r, WS_OVERLAPPEDWINDOW, FALSE);

        hwnd = CreateWindowExW(0, L"FqtWindow", L"番茄图片混淆(C语言版) v" APP_VERSION,
                   WS_OVERLAPPEDWINDOW,
                   CW_USEDEFAULT, CW_USEDEFAULT,
                   r.right - r.left, r.bottom - r.top,
                   NULL, NULL, hInst, NULL);
        if (!hwnd) { CoUninitialize(); return 1; }

        ShowWindow(hwnd, show);
        UpdateWindow(hwnd);

        /* 支持 "xiaofanqie.exe 图片1 图片2 ..." 直接带图打开 GUI */
        if (argv && argc >= 2) {
            PathList pl = { 0, NULL };
            int i;
            for (i = 1; i < argc; i++)
                pathlist_add(&pl, argv[i]);
            start_load(&pl);   /* 后台载入, 消息循环启动后收尾 */
        }
        if (argv) LocalFree(argv);

        while (GetMessageW(&msg, NULL, 0, 0) > 0) {
            /* 滚轮在预览区时直接缩放, 不受焦点控件影响 */
            if (msg.message == WM_MOUSEWHEEL &&
                preview_wheel(g_hwnd, msg.wParam, msg.lParam))
                continue;
            /* 处理/载入/导出中按 Esc 取消 */
            if (msg.message == WM_KEYDOWN && msg.wParam == VK_ESCAPE && ui_busy()) {
                InterlockedExchange(&g_cancel, 1);
                continue;
            }
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
    }
    CoUninitialize();
    return 0;
}
