#include <malloc.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static long parse_status_kb(const char *buf, const char *key)
{
    const char *p = strstr(buf, key);
    if (!p)
        return 0;
    p += strlen(key);
    while (*p == ' ' || *p == '\t')
        p++;
    return strtol(p, NULL, 10);
}

static void print_status(const char *phase)
{
    char buf[8192];
    ssize_t n = 0;
    long rss, hwm, vmsize;
    int fd = open("/proc/self/status", O_RDONLY);
    if (fd >= 0) {
        n = read(fd, buf, sizeof(buf) - 1);
        close(fd);
    }
    if (n < 0)
        n = 0;
    buf[n] = '\0';
    rss = parse_status_kb(buf, "VmRSS:");
    hwm = parse_status_kb(buf, "VmHWM:");
    vmsize = parse_status_kb(buf, "VmSize:");
    printf("phase=%s rss_kb=%ld hwm_kb=%ld vmsize_kb=%ld\n", phase, rss, hwm, vmsize);
    fflush(stdout);
}

static void touch(unsigned char *p, size_t n)
{
    for (size_t i = 0; i < n; i += 4096)
        p[i] = 1;
    if (n)
        p[n - 1] = 1;
}

int main(int argc, char **argv)
{
    if (argc < 5) {
        fprintf(stderr, "uso: %s src_row_bytes src_rows dst_row_bytes dst_rows [reverse] [prefill_count]\n", argv[0]);
        fprintf(stderr, "reverse: qualquer valor ativa ordem reversa; prefill_count default 0\n");
        return 1;
    }

    size_t src_row_bytes = strtoul(argv[1], NULL, 0);
    size_t src_rows = strtoul(argv[2], NULL, 0);
    size_t dst_row_bytes = strtoul(argv[3], NULL, 0);
    size_t dst_rows = strtoul(argv[4], NULL, 0);
    int reverse = argc > 5;
    size_t prefill_count = argc > 6 ? strtoul(argv[6], NULL, 0) : 0;
    unsigned char **src = calloc(src_rows, sizeof(*src));
    unsigned char **dst = calloc(dst_rows, sizeof(*dst));
    unsigned char **prefill = calloc(prefill_count ? prefill_count : 1, sizeof(*prefill));
    unsigned char *image_data;
    size_t total = src_row_bytes * src_rows;

    if (!src || !dst || !prefill)
        return 2;

    /* glibc 2.43 inicializa o tcache lazy na primeira free elegível.
       Faça isso antes do layout medido para não inserir a estrutura
       do tcache entre as linhas ou consumir entradas do prefill. */
    {
        void *warmup = malloc(64);
        if (!warmup)
            return 7;
        free(warmup);
    }

    for (size_t i = 0; i < prefill_count; i++) {
        prefill[i] = calloc(dst_row_bytes, 1);
        if (!prefill[i])
            return 6;
        touch(prefill[i], dst_row_bytes);
    }
    print_status("start");

    for (size_t y = 0; y < src_rows; y++) {
        src[y] = calloc(src_row_bytes, 1);
        if (!src[y])
            return 3;
        touch(src[y], src_row_bytes);
    }
    print_status("after_src_rows");

    image_data = malloc(total);
    if (!image_data)
        return 4;
    touch(image_data, total);
    free(image_data);
    print_status("after_image_data_free");

    for (size_t y = 0; y < dst_rows; y++) {
        dst[y] = calloc(dst_row_bytes, 1);
        if (!dst[y])
            return 5;
        touch(dst[y], dst_row_bytes);
    }
    print_status("after_dst_rows");

    for (size_t i = 0; i < prefill_count; i++)
        free(prefill[i]);

    for (size_t y = 0; y < src_rows; y++)
        free(src[y]);
    print_status("after_src_rows_free");

    if (reverse) {
        for (size_t y = dst_rows; y > 0; y--)
            free(dst[y - 1]);
    } else {
        for (size_t y = 0; y < dst_rows; y++)
            free(dst[y]);
    }
    print_status("after_dst_rows_free");

    free(src);
    free(dst);
    free(prefill);
    print_status("end");
    return 0;
}
