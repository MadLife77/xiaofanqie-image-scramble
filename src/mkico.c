/* mkico - 把 JPG/PNG 转成 Windows ICO (内嵌 PNG 数据, Vista+ 支持)
 * 用法: mkico <输入图片> <输出.ico>
 *
 * GitHub作者:MadLife77
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define STB_IMAGE_IMPLEMENTATION
#include "stb_image.h"
#define STB_IMAGE_WRITE_IMPLEMENTATION
#include "stb_image_write.h"

typedef struct { unsigned char *data; size_t len, cap; } Buf;

static void buf_put(Buf *b, const void *p, size_t n)
{
    if (b->len + n > b->cap) {
        size_t nc = b->cap ? b->cap * 2 : 4096;
        while (nc < b->len + n) nc *= 2;
        b->data = (unsigned char *)realloc(b->data, nc);
        b->cap = nc;
    }
    memcpy(b->data + b->len, p, n);
    b->len += n;
}

static void png_cb(void *ctx, void *data, int size)
{
    buf_put((Buf *)ctx, data, (size_t)size);
}

/* 双线性缩放到 size x size (先做中心裁方) */
static unsigned char *resize_square(const unsigned char *img, int w, int h, int size)
{
    unsigned char *out = (unsigned char *)malloc((size_t)size * size * 4);
    int side = w < h ? w : h;
    int ox = (w - side) / 2, oy = (h - side) / 2;
    int x, y, c;
    for (y = 0; y < size; y++) {
        double sy = oy + (y + 0.5) * side / size - 0.5;
        int y0 = (int)sy; double fy = sy - y0;
        int y1 = y0 + 1;
        if (y0 < 0) y0 = 0; if (y1 >= h) y1 = h - 1;
        for (x = 0; x < size; x++) {
            double sx = ox + (x + 0.5) * side / size - 0.5;
            int x0 = (int)sx; double fx = sx - x0;
            int x1 = x0 + 1;
            if (x0 < 0) x0 = 0; if (x1 >= w) x1 = w - 1;
            for (c = 0; c < 4; c++) {
                double p00 = img[((size_t)y0 * w + x0) * 4 + c];
                double p01 = img[((size_t)y0 * w + x1) * 4 + c];
                double p10 = img[((size_t)y1 * w + x0) * 4 + c];
                double p11 = img[((size_t)y1 * w + x1) * 4 + c];
                double v = p00 * (1 - fx) * (1 - fy) + p01 * fx * (1 - fy)
                         + p10 * (1 - fx) * fy + p11 * fx * fy;
                int iv = (int)(v + 0.5);
                out[((size_t)y * size + x) * 4 + c] =
                    (unsigned char)(iv < 0 ? 0 : iv > 255 ? 255 : iv);
            }
        }
    }
    return out;
}

int main(int argc, char **argv)
{
    int w, h;
    unsigned char *img, *sq;
    Buf png = {0};
    FILE *f;
    unsigned char hdr[22];

    if (argc < 3) { fprintf(stderr, "usage: mkico <img> <out.ico>\n"); return 1; }
    img = stbi_load(argv[1], &w, &h, NULL, 4);
    if (!img) { fprintf(stderr, "cannot load %s\n", argv[1]); return 1; }

    sq = resize_square(img, w, h, 256);
    stbi_image_free(img);
    if (!stbi_write_png_to_func(png_cb, &png, 256, 256, 4, sq, 256 * 4)) {
        fprintf(stderr, "png encode failed\n"); return 1;
    }
    free(sq);

    /* ICONDIR: reserved=0 type=1 count=1 */
    memset(hdr, 0, sizeof(hdr));
    hdr[2] = 1; hdr[4] = 1;
    /* ICONDIRENTRY: 256x256 (写作0), 32bpp, PNG 数据跟在头部后 */
    hdr[6] = 0; hdr[7] = 0;           /* width/height: 0 表示 256 */
    hdr[10] = 1;                      /* planes */
    hdr[12] = 32;                     /* bitcount */
    hdr[14] = (unsigned char)(png.len & 0xff);
    hdr[15] = (unsigned char)((png.len >> 8) & 0xff);
    hdr[16] = (unsigned char)((png.len >> 16) & 0xff);
    hdr[17] = (unsigned char)((png.len >> 24) & 0xff);
    hdr[18] = 22;                     /* imageoffset = 6 + 16 */

    f = fopen(argv[2], "wb");
    if (!f) { fprintf(stderr, "cannot write %s\n", argv[2]); return 1; }
    fwrite(hdr, 1, sizeof(hdr), f);
    fwrite(png.data, 1, png.len, f);
    fclose(f);
    printf("ok: %s (%u bytes png)\n", argv[2], (unsigned)png.len);
    return 0;
}
