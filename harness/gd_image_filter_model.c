/*
 * gd_image_filter_model.c
 *
 * Modelo standalone das transformações que ngx_http_image_filter_module faz
 * via libgd. Não executa código interno do nginx; reproduz a sequência de
 * chamadas para facilitar reprodução com ASAN/UBSan.
 *
 * Uso:
 *   gd_image_filter_model <imagem> [resize|crop|rotate] [maxw] [maxh]
 *                         [angle] [sharpen] [force]
 */
#include <errno.h>
#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <gd.h>

#define INPUT_LIMIT (32u * 1024u * 1024u)

static void print_phase_rss(const char *phase)
{
    FILE *fp;
    char line[256];
    long rss = -1;
    long hwm = -1;
    long vmsize = -1;
    long threads = -1;

    if (getenv("GD_PHASE_RSS") == NULL) {
        return;
    }

    fp = fopen("/proc/self/status", "r");
    if (fp == NULL) {
        return;
    }
    while (fgets(line, sizeof(line), fp) != NULL) {
        if (sscanf(line, "VmRSS: %ld kB", &rss) == 1) {
            continue;
        }
        if (sscanf(line, "VmHWM: %ld kB", &hwm) == 1) {
            continue;
        }
        if (sscanf(line, "VmSize: %ld kB", &vmsize) == 1) {
            continue;
        }
        if (sscanf(line, "Threads: %ld", &threads) == 1) {
            continue;
        }
    }
    fclose(fp);
    printf("phase=%s rss_kb=%ld hwm_kb=%ld vmsize_kb=%ld threads=%ld\n",
           phase, rss, hwm, vmsize, threads);
}

enum image_type {
    IMAGE_NONE = 0,
    IMAGE_JPEG = 1,
    IMAGE_GIF = 2,
    IMAGE_PNG = 3,
    IMAGE_WEBP = 4
};

typedef struct {
    const char *mode;
    uintptr_t max_width;
    uintptr_t max_height;
    int angle;
    int sharpen;
    int force;
    int transparency;
    int interlace;
} options_t;

static void usage(const char *argv0)
{
    fprintf(stderr,
            "Uso: %s <imagem> [resize|crop|rotate] [maxw] [maxh] [angle] [sharpen] [force]\n"
            "Defaults: resize 128 128 0 0 0\n",
            argv0);
}

static uintptr_t parse_uint(const char *s, uintptr_t fallback)
{
    char *end = NULL;
    unsigned long long v;

    if (s == NULL) {
        return fallback;
    }
    errno = 0;
    v = strtoull(s, &end, 0);
    if (errno != 0 || end == s || *end != '\0') {
        return fallback;
    }
    return (uintptr_t)v;
}

static int parse_int(const char *s, int fallback)
{
    char *end = NULL;
    long v;

    if (s == NULL) {
        return fallback;
    }
    errno = 0;
    v = strtol(s, &end, 0);
    if (errno != 0 || end == s || *end != '\0') {
        return fallback;
    }
    return (int)v;
}

static unsigned char *read_file(const char *path, size_t *out_len)
{
    FILE *fp;
    unsigned char *buf;
    long len;

    fp = fopen(path, "rb");
    if (fp == NULL) {
        return NULL;
    }
    if (fseek(fp, 0, SEEK_END) != 0) {
        fclose(fp);
        return NULL;
    }
    len = ftell(fp);
    if (len <= 0 || (unsigned long)len > INPUT_LIMIT) {
        fclose(fp);
        return NULL;
    }
    rewind(fp);

    buf = (unsigned char *)malloc((size_t)len);
    if (buf == NULL) {
        fclose(fp);
        return NULL;
    }
    if (fread(buf, 1, (size_t)len, fp) != (size_t)len) {
        free(buf);
        fclose(fp);
        return NULL;
    }
    fclose(fp);
    *out_len = (size_t)len;
    return buf;
}

/* Mesma detecção superficial de ngx_http_image_test(). */
static enum image_type detect_type(const unsigned char *p, size_t len)
{
    if (len < 16) {
        return IMAGE_NONE;
    }
    if (p[0] == 0xff && p[1] == 0xd8) {
        return IMAGE_JPEG;
    }
    if (p[0] == 'G' && p[1] == 'I' && p[2] == 'F' && p[3] == '8' && p[5] == 'a'
        && (p[4] == '9' || p[4] == '7')) {
        return IMAGE_GIF;
    }
    if (p[0] == 0x89 && p[1] == 'P' && p[2] == 'N' && p[3] == 'G'
        && p[4] == 0x0d && p[5] == 0x0a && p[6] == 0x1a && p[7] == 0x0a) {
        return IMAGE_PNG;
    }
    if (p[0] == 'R' && p[1] == 'I' && p[2] == 'F' && p[3] == 'F'
        && p[8] == 'W' && p[9] == 'E' && p[10] == 'B' && p[11] == 'P') {
        return IMAGE_WEBP;
    }
    return IMAGE_NONE;
}

static const char *type_name(enum image_type type)
{
    switch (type) {
    case IMAGE_JPEG: return "jpeg";
    case IMAGE_GIF: return "gif";
    case IMAGE_PNG: return "png";
    case IMAGE_WEBP: return "webp";
    default: return "none";
    }
}

static gdImagePtr decode_image(enum image_type type, int size, void *data)
{
    switch (type) {
    case IMAGE_JPEG:
        return gdImageCreateFromJpegPtr(size, data);
    case IMAGE_GIF:
        return gdImageCreateFromGifPtr(size, data);
    case IMAGE_PNG:
        return gdImageCreateFromPngPtr(size, data);
    case IMAGE_WEBP:
        return gdImageCreateFromWebpPtr(size, data);
    default:
        return NULL;
    }
}

static gdImagePtr new_image(int w, int h, int colors)
{
    if (colors == 0) {
        return gdImageCreateTrueColor(w, h);
    }
    return gdImageCreate(w, h);
}

/*
 * Reproduz a lógica central de ngx_http_image_resize(). A função consome src
 * em todos os caminhos e retorna dst ou NULL.
 */
static gdImagePtr transform_like_nginx(gdImagePtr src, const options_t *opt)
{
    int sx, sy, dx, dy, ox, oy, ax, ay;
    int colors, palette, transparent, red, green, blue, t;
    unsigned int resize;
    gdImagePtr dst;

    sx = gdImageSX(src);
    sy = gdImageSY(src);
    colors = gdImageColorsTotal(src);

    if (colors && opt->transparency) {
        transparent = gdImageGetTransparent(src);
        if (transparent != -1) {
            palette = colors;
            red = gdImageRed(src, transparent);
            green = gdImageGreen(src, transparent);
            blue = gdImageBlue(src, transparent);
            goto transparent;
        }
    }

    palette = 0;
    transparent = -1;
    red = 0;
    green = 0;
    blue = 0;

transparent:
    gdImageColorTransparent(src, -1);

    dx = sx;
    dy = sy;
    resize = 0;

    if (strcmp(opt->mode, "resize") == 0) {
        if ((uintptr_t)dx > opt->max_width) {
            dy = dy * opt->max_width / dx;
            dy = dy ? dy : 1;
            dx = (int)opt->max_width;
        }
        if ((uintptr_t)dy > opt->max_height) {
            dx = dx * opt->max_height / dy;
            dx = dx ? dx : 1;
            dy = (int)opt->max_height;
        }
        resize = 1;
    } else if (strcmp(opt->mode, "rotate") == 0) {
        resize = 0;
    } else { /* crop */
        resize = 0;
        if ((double)dx / dy < (double)opt->max_width / opt->max_height) {
            if ((uintptr_t)dx > opt->max_width) {
                dy = dy * opt->max_width / dx;
                dy = dy ? dy : 1;
                dx = (int)opt->max_width;
                resize = 1;
            }
        } else {
            if ((uintptr_t)dy > opt->max_height) {
                dx = dx * opt->max_height / dy;
                dx = dx ? dx : 1;
                dy = (int)opt->max_height;
                resize = 1;
            }
        }
    }

    if (resize) {
        dst = new_image(dx, dy, palette);
        if (dst == NULL) {
            fprintf(stderr, "dest-create-resize failed: %dx%d palette=%d\n", dx, dy, palette);
            gdImageDestroy(src);
            return NULL;
        }
        if (colors == 0) {
            gdImageSaveAlpha(dst, 1);
            gdImageAlphaBlending(dst, 0);
        }
        gdImageCopyResampled(dst, src, 0, 0, 0, 0, dx, dy, sx, sy);
        if (colors) {
            (void)gdImageTrueColorToPalette(dst, 1, 256);
        }
        gdImageDestroy(src);
    } else {
        dst = src;
    }

    if (opt->angle) {
        src = dst;
        ax = (dx % 2 == 0) ? 1 : 0;
        ay = (dy % 2 == 0) ? 1 : 0;

        switch (opt->angle) {
        case 90:
        case 270:
            dst = new_image(dy, dx, palette);
            if (dst == NULL) {
                fprintf(stderr, "dest-create-rotate failed: %dx%d palette=%d\n", dy, dx, palette);
                gdImageDestroy(src);
                return NULL;
            }
            if (opt->angle == 90) {
                ox = dy / 2 + ay;
                oy = dx / 2 - ax;
            } else {
                ox = dy / 2 - ay;
                oy = dx / 2 + ax;
            }
            gdImageCopyRotated(dst, src, ox, oy, 0, 0, dx + ax, dy + ay, opt->angle);
            gdImageDestroy(src);
            t = dx;
            dx = dy;
            dy = t;
            break;

        case 180:
            dst = new_image(dx, dy, palette);
            if (dst == NULL) {
                fprintf(stderr, "dest-create-rotate180 failed: %dx%d palette=%d\n", dx, dy, palette);
                gdImageDestroy(src);
                return NULL;
            }
            gdImageCopyRotated(dst, src, dx / 2 - ax, dy / 2 - ay, 0, 0,
                               dx + ax, dy + ay, opt->angle);
            gdImageDestroy(src);
            break;
        default:
            fprintf(stderr, "unsupported angle: %d\n", opt->angle);
            gdImageDestroy(src);
            return NULL;
        }
    }

    if (strcmp(opt->mode, "crop") == 0) {
        src = dst;

        if ((uintptr_t)dx > opt->max_width) {
            ox = dx - (int)opt->max_width;
        } else {
            ox = 0;
        }
        if ((uintptr_t)dy > opt->max_height) {
            oy = dy - (int)opt->max_height;
        } else {
            oy = 0;
        }

        if (ox || oy) {
            dst = new_image(dx - ox, dy - oy, colors);
            if (dst == NULL) {
                fprintf(stderr, "dest-create-crop failed: %dx%d colors=%d\n",
                        dx - ox, dy - oy, colors);
                gdImageDestroy(src);
                return NULL;
            }

            ox /= 2;
            oy /= 2;

            if (colors == 0) {
                gdImageSaveAlpha(dst, 1);
                gdImageAlphaBlending(dst, 0);
            }
            gdImageCopy(dst, src, 0, 0, ox, oy, dx - ox, dy - oy);
            if (colors) {
                (void)gdImageTrueColorToPalette(dst, 1, 256);
            }
            gdImageDestroy(src);
        }
    }

    if (transparent != -1 && colors) {
        gdImageColorTransparent(dst, gdImageColorExact(dst, red, green, blue));
    }

    if (opt->sharpen > 0) {
        gdImageSharpen(dst, opt->sharpen);
    }
    gdImageInterlace(dst, opt->interlace);

    return dst;
}

static void *encode_output(enum image_type type, gdImagePtr img, int *size)
{
    switch (type) {
    case IMAGE_JPEG:
        return gdImageJpegPtr(img, size, 75);
    case IMAGE_GIF:
        return gdImageGifPtr(img, size);
    case IMAGE_PNG:
        return gdImagePngPtr(img, size);
    case IMAGE_WEBP:
        return gdImageWebpPtrEx(img, size, 80);
    default:
        return NULL;
    }
}

int main(int argc, char **argv)
{
    options_t opt;
    unsigned char *data;
    size_t len = 0;
    enum image_type type;
    gdImagePtr src;
    gdImagePtr dst;
    void *out;
    int out_size = 0;
    int sx, sy;

    if (argc < 2) {
        usage(argv[0]);
        return 1;
    }

    opt.mode = argc > 2 ? argv[2] : "resize";
    opt.max_width = parse_uint(argc > 3 ? argv[3] : NULL, 128);
    opt.max_height = parse_uint(argc > 4 ? argv[4] : NULL, 128);
    opt.angle = parse_int(argc > 5 ? argv[5] : NULL, 0);
    opt.sharpen = parse_int(argc > 6 ? argv[6] : NULL, 0);
    opt.force = parse_int(argc > 7 ? argv[7] : NULL, 0);
    opt.transparency = 1;
    opt.interlace = 0;

    if (strcmp(opt.mode, "resize") != 0 && strcmp(opt.mode, "crop") != 0
        && strcmp(opt.mode, "rotate") != 0) {
        usage(argv[0]);
        return 1;
    }
    if (opt.max_width == 0 || opt.max_height == 0) {
        fprintf(stderr, "maxw/maxh devem ser positivos\n");
        return 1;
    }

    data = read_file(argv[1], &len);
    if (data == NULL) {
        fprintf(stderr, "%s: falha de leitura ou tamanho inválido\n", argv[1]);
        return 1;
    }

    type = detect_type(data, len);
    printf("input=%s type=%s bytes=%zu\n", argv[1], type_name(type), len);
    if (type == IMAGE_NONE) {
        printf("result=unsupported\n");
        free(data);
        return 2;
    }

    src = decode_image(type, (int)len, data);
    if (src == NULL) {
        printf("result=decode_failed\n");
        free(data);
        return 3;
    }
    print_phase_rss("after_decode_return");

    sx = gdImageSX(src);
    sy = gdImageSY(src);
    printf("decoded=%dx%d colors=%d transparent=%d\n",
           sx, sy, gdImageColorsTotal(src), gdImageGetTransparent(src));

    if (!opt.force && opt.angle == 0 && (uintptr_t)sx <= opt.max_width
        && (uintptr_t)sy <= opt.max_height) {
        printf("result=asis\n");
        gdImageDestroy(src);
        free(data);
        return 0;
    }

    dst = transform_like_nginx(src, &opt);
    if (dst == NULL) {
        printf("result=transform_failed\n");
        free(data);
        return 4;
    }
    print_phase_rss("after_transform_return");

    printf("transformed=%dx%d colors=%d\n",
           gdImageSX(dst), gdImageSY(dst), gdImageColorsTotal(dst));

    out = encode_output(type, dst, &out_size);
    if (out == NULL) {
        printf("result=encode_failed\n");
        gdImageDestroy(dst);
        free(data);
        return 5;
    }
    print_phase_rss("after_encode_return");

    printf("result=ok output_bytes=%d\n", out_size);
    gdFree(out);
    gdImageDestroy(dst);
    free(data);
    return 0;
}
