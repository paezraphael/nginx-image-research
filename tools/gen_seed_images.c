/*
 * gen_seed_images.c — gera imagens válidas de baseline usando a libgd do sistema.
 *
 * Uso: gen_seed_images <diretório-saída>
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <errno.h>

#include <gd.h>

static gdImagePtr make_truecolor(int w, int h)
{
    gdImagePtr im = gdImageCreateTrueColor(w, h);
    int x, y;

    if (im == NULL) {
        return NULL;
    }
    for (y = 0; y < h; y++) {
        for (x = 0; x < w; x++) {
            int r = (x * 255) / (w > 1 ? w - 1 : 1);
            int g = (y * 255) / (h > 1 ? h - 1 : 1);
            int b = ((x + y) * 255) / ((w + h) > 2 ? w + h - 2 : 1);
            gdImageSetPixel(im, x, y, gdTrueColor(r, g, b));
        }
    }
    return im;
}

static gdImagePtr make_palette(int w, int h, int transparent)
{
    gdImagePtr im = gdImageCreate(w, h);
    int x, y;
    int colors[16];
    int i;

    if (im == NULL) {
        return NULL;
    }
    for (i = 0; i < 16; i++) {
        colors[i] = gdImageColorAllocate(im, i * 16, 255 - i * 12, (i * 37) & 0xff);
    }
    for (y = 0; y < h; y++) {
        for (x = 0; x < w; x++) {
            gdImageSetPixel(im, x, y, colors[((x / 3) + (y / 2)) & 15]);
        }
    }
    if (transparent) {
        gdImageColorTransparent(im, colors[0]);
    }
    return im;
}

static int write_image(gdImagePtr im, const char *dir, const char *name, char format)
{
    char path[4096];
    FILE *fp;

    if (snprintf(path, sizeof(path), "%s/%s", dir, name) >= (int)sizeof(path)) {
        return 0;
    }
    fp = fopen(path, "wb");
    if (fp == NULL) {
        fprintf(stderr, "fopen %s: %s\n", path, strerror(errno));
        return 0;
    }

    switch (format) {
    case 'j': gdImageJpeg(im, fp, 85); break;
    case 'p': gdImagePng(im, fp); break;
    case 'g': gdImageGif(im, fp); break;
    case 'w': gdImageWebp(im, fp); break;
    default: fclose(fp); return 0;
    }

    fclose(fp);
    printf("wrote %s\n", path);
    return 1;
}

static void emit_truecolor_set(const char *dir, const char *base, int w, int h)
{
    char name[256];
    gdImagePtr im = make_truecolor(w, h);

    if (im == NULL) {
        fprintf(stderr, "failed truecolor %dx%d\n", w, h);
        return;
    }

    snprintf(name, sizeof(name), "%s.jpg", base);
    write_image(im, dir, name, 'j');
    snprintf(name, sizeof(name), "%s.png", base);
    write_image(im, dir, name, 'p');
    snprintf(name, sizeof(name), "%s.webp", base);
    write_image(im, dir, name, 'w');
    gdImageDestroy(im);
}

static void emit_palette_set(const char *dir, const char *base, int w, int h, int transparent)
{
    char name[256];
    gdImagePtr im = make_palette(w, h, transparent);

    if (im == NULL) {
        fprintf(stderr, "failed palette %dx%d\n", w, h);
        return;
    }

    snprintf(name, sizeof(name), "%s.gif", base);
    write_image(im, dir, name, 'g');
    snprintf(name, sizeof(name), "%s.png", base);
    write_image(im, dir, name, 'p');
    gdImageDestroy(im);
}

int main(int argc, char **argv)
{
    const char *dir;

    if (argc != 2) {
        fprintf(stderr, "Uso: %s <diretório-saída>\n", argv[0]);
        return 1;
    }
    dir = argv[1];
    if (mkdir(dir, 0777) != 0 && errno != EEXIST) {
        fprintf(stderr, "mkdir %s: %s\n", dir, strerror(errno));
        return 1;
    }

    emit_truecolor_set(dir, "tc_gradient_257x193", 257, 193);
    emit_truecolor_set(dir, "tc_small_16x16", 16, 16);
    emit_truecolor_set(dir, "tc_odd_31x17", 31, 17);
    emit_truecolor_set(dir, "tc_even_32x18", 32, 18);
    emit_truecolor_set(dir, "tc_wide_1024x2", 1024, 2);
    emit_truecolor_set(dir, "tc_tall_2x1024", 2, 1024);
    emit_truecolor_set(dir, "tc_large_2048x1536", 2048, 1536);

    emit_palette_set(dir, "pal_opaque_31x17", 31, 17, 0);
    emit_palette_set(dir, "pal_transparent_64x64", 64, 64, 1);
    emit_palette_set(dir, "pal_even_32x18", 32, 18, 0);

    return 0;
}
