#include <gd.h>
#include <malloc.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void print_status(const char *phase)
{
    FILE *f = fopen("/proc/self/status", "r");
    char line[256];
    long rss = 0, hwm = 0, vmsize = 0, threads = 0;
    if (f) {
        while (fgets(line, sizeof line, f)) {
            sscanf(line, "VmRSS: %ld kB", &rss);
            sscanf(line, "VmHWM: %ld kB", &hwm);
            sscanf(line, "VmSize: %ld kB", &vmsize);
            sscanf(line, "Threads: %ld", &threads);
        }
        fclose(f);
    }
    printf("phase=%s rss_kb=%ld hwm_kb=%ld vmsize_kb=%ld threads=%ld\n",
           phase, rss, hwm, vmsize, threads);
    fflush(stdout);
}

static void print_mallinfo(const char *phase)
{
    struct mallinfo2 mi = mallinfo2();
    printf("mallinfo=%s uordblks=%zd fordblks=%zd hblkhd=%zd\n",
           phase, mi.uordblks, mi.fordblks, mi.hblkhd);
    fflush(stdout);
}

static void print_heap(const char *phase)
{
    FILE *f = fopen("/proc/self/smaps", "r");
    char line[512];
    int in_heap = 0;
    long heap_size = 0, heap_rss = 0;
    if (!f) return;
    while (fgets(line, sizeof line, f)) {
        if (line[0] >= '0' && line[0] <= '9') {
            unsigned long long start, end;
            char suffix[128] = "";
            in_heap = 0;
            if (sscanf(line, "%llx-%llx %*s %*s %*s %*s %127[^\n]", &start, &end, suffix) >= 2) {
                if (strstr(suffix, "[heap]")) {
                    in_heap = 1;
                    heap_size += (long)((end - start) / 1024);
                }
            }
        } else if (in_heap && strncmp(line, "Rss:", 4) == 0) {
            heap_rss += strtol(line + 4, NULL, 10);
        }
    }
    fclose(f);
    printf("heap=%s size_kb=%ld rss_kb=%ld\n", phase, heap_size, heap_rss);
    fflush(stdout);
}

static void **prefill_chunks;
static int prefill_count;
static int prefill_alloc_count;
static int prefill_released;
static int prefill_request = 2;
static int prefill_size;
static const char *prefill_release;

static void configure_prefill(void)
{
    const char *count_env = getenv("GD_PREFILL_COUNT");
    const char *size_env = getenv("GD_PREFILL_SIZE");
    const char *request_env = getenv("GD_PREFILL_REQUEST");
    prefill_release = getenv("GD_PREFILL_RELEASE");
    if (!count_env || !size_env || !prefill_release)
        return;
    prefill_count = atoi(count_env);
    prefill_size = atoi(size_env);
    if (request_env)
        prefill_request = atoi(request_env);
    if (prefill_count < 0 || prefill_size <= 0)
        return;
    {
        const char *alloc_env = getenv("GD_PREFILL_ALLOC_COUNT");
        prefill_alloc_count = alloc_env ? atoi(alloc_env) : prefill_count;
    }
    if (prefill_alloc_count < prefill_count)
        prefill_alloc_count = prefill_count;
    prefill_chunks = calloc((size_t)prefill_alloc_count, sizeof(*prefill_chunks));
}

static void allocate_prefill(int request_index)
{
    if (!prefill_chunks || request_index != prefill_request)
        return;
    prefill_released = 0;
    for (int i = 0; i < prefill_alloc_count; i++) {
        prefill_chunks[i] = calloc(1, (size_t)prefill_size);
        if (prefill_chunks[i])
            memset(prefill_chunks[i], 0xa5, (size_t)prefill_size);
    }
    if (getenv("GD_ALLOC_SIZE_DEBUG")) {
        for (int i = 0; i < prefill_alloc_count && i < 18; i++) {
            printf("prefill_usable request=%d index=%d ptr=%p usable=%zu\n",
                   request_index, i, prefill_chunks[i],
                   prefill_chunks[i] ? malloc_usable_size(prefill_chunks[i]) : 0);
        }
        fflush(stdout);
    }
}

static void print_palette_row_usable(gdImagePtr im, int request_index)
{
    if (!getenv("GD_ALLOC_SIZE_DEBUG") || !im || !im->pixels)
        return;
    int limit = gdImageSY(im) < 16 ? gdImageSY(im) : 16;
    for (int i = 0; i < limit; i++) {
        printf("palette_row_usable request=%d width=%d row=%d ptr=%p usable=%zu\n",
               request_index, gdImageSX(im), i, (void *)im->pixels[i],
               im->pixels[i] ? malloc_usable_size(im->pixels[i]) : 0);
    }
    fflush(stdout);
}

static void release_prefill(const char *when)
{
    int limit;
    if (!prefill_chunks || !prefill_release)
        return;
    if (strcmp(when, "after_destroy") == 0)
        limit = prefill_alloc_count;
    else if (strcmp(prefill_release, when) == 0)
        limit = prefill_count;
    else
        return;
    for (int i = prefill_released; i < limit; i++) {
        free(prefill_chunks[i]);
        prefill_chunks[i] = NULL;
    }
    prefill_released = limit;
}

static unsigned char *read_file(const char *path, int *len)
{
    FILE *f = fopen(path, "rb");
    long n;
    unsigned char *data;
    if (!f) return NULL;
    if (fseek(f, 0, SEEK_END) != 0 || (n = ftell(f)) < 0 || fseek(f, 0, SEEK_SET) != 0) {
        fclose(f);
        return NULL;
    }
    data = malloc((size_t)n);
    if (!data) {
        fclose(f);
        return NULL;
    }
    if (n && fread(data, 1, (size_t)n, f) != (size_t)n) {
        free(data);
        fclose(f);
        return NULL;
    }
    fclose(f);
    *len = (int)n;
    return data;
}

static int process_resize(const char *path, int maxw, int maxh, int request_index)
{
    int len = 0, out_size = 0;
    unsigned char *data = read_file(path, &len);
    gdImagePtr src, dst;
    int sx, sy, dx, dy, colors;

    if (!data) {
        fprintf(stderr, "%s: read failed\n", path);
        return 2;
    }
    allocate_prefill(request_index);
    src = gdImageCreateFromPngPtr(len, data);
    if (!src) {
        fprintf(stderr, "%s: decode failed\n", path);
        free(data);
        return 3;
    }

    sx = gdImageSX(src);
    sy = gdImageSY(src);
    dx = sx;
    dy = sy;
    if (dx > maxw) {
        dy = dy * maxw / dx;
        dy = dy ? dy : 1;
        dx = maxw;
    }
    if (dy > maxh) {
        dx = dx * maxh / dy;
        dx = dx ? dx : 1;
        dy = maxh;
    }

    colors = gdImageColorsTotal(src);
    gdImageColorTransparent(src, -1);
    dst = gdImageCreateTrueColor(dx, dy);
    if (!dst) {
        fprintf(stderr, "%s: destination allocation failed\n", path);
        gdImageDestroy(src);
        free(data);
        return 4;
    }
    gdImageSaveAlpha(dst, 1);
    gdImageAlphaBlending(dst, 0);
    gdImageCopyResampled(dst, src, 0, 0, 0, 0, dx, dy, sx, sy);
    if ((colors && !getenv("GD_SKIP_QUANTIZE")) || getenv("GD_FORCE_QUANTIZE")) {
        gdImageTrueColorToPalette(dst, 1, 256);
        print_palette_row_usable(dst, request_index);
    }
    release_prefill("after_quantize");
    gdImageDestroy(src);

    if (!getenv("GD_SKIP_SHARPEN"))
        gdImageSharpen(dst, 5);
    if (!getenv("GD_SKIP_ENCODE")) {
        void *out = gdImagePngPtr(dst, &out_size);
        if (!out) {
            fprintf(stderr, "%s: encode failed\n", path);
            gdImageDestroy(dst);
            free(data);
            return 5;
        }
        gdFree(out);
    }
    gdImageDestroy(dst);
    release_prefill("after_destroy");
    free(data);
    printf("done=%s input_bytes=%d output_bytes=%d\n", path, len, out_size);
    return 0;
}

int main(int argc, char **argv)
{
    int maxw = 128, maxh = 128;
    const char *env_maxw = getenv("GD_RESIZE_MAXW");
    const char *env_maxh = getenv("GD_RESIZE_MAXH");
    if (env_maxw)
        maxw = atoi(env_maxw);
    if (env_maxh)
        maxh = atoi(env_maxh);
    if (argc < 2 || maxw <= 0 || maxh <= 0) {
        fprintf(stderr, "uso: %s imagem [imagem...]\n", argv[0]);
        return 1;
    }

    configure_prefill();
    print_status("start");
    print_heap("start");
    for (int i = 1; i < argc; i++) {
        int rc = process_resize(argv[i], maxw, maxh, i);
        printf("request=%d rc=%d\n", i, rc);
        print_status("after_request");
        print_heap("after_request");
        print_mallinfo("after_request");
        if (getenv("GD_MALLOC_TRIM")) {
            int trimmed = malloc_trim(0);
            printf("malloc_trim=%d\n", trimmed);
            print_status("after_malloc_trim");
            print_heap("after_malloc_trim");
            print_mallinfo("after_malloc_trim");
        }
        if (rc != 0)
            return rc;
    }
    print_status("end");
    print_heap("end");
    print_mallinfo("end");
    return 0;
}
