#define _GNU_SOURCE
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
    size_t page = 4096;
    for (size_t i = 0; i < n; i += page)
        p[i] = 1;
    if (n)
        p[n - 1] = 1;
}

int main(int argc, char **argv)
{
    if (argc < 4) {
        fprintf(stderr, "uso: %s width height scenario [pin_bytes]\n", argv[0]);
        fprintf(stderr, "scenarios: no_pin pin_after pin_before temp_after free_pin_after_rows\n");
        return 1;
    }

    size_t width = strtoul(argv[1], NULL, 0);
    size_t height = strtoul(argv[2], NULL, 0);
    const char *scenario = argv[3];
    size_t pin_bytes = argc > 4 ? strtoul(argv[4], NULL, 0) : 4096;
    unsigned char **rows = calloc(height, sizeof(*rows));
    unsigned char *pin = NULL;
    unsigned char *image_data;
    size_t total = width * height;

    if (!rows) return 2;
    print_status("start");

    if (strcmp(scenario, "pin_before") == 0) {
        pin = malloc(pin_bytes);
        if (!pin) return 3;
        touch(pin, pin_bytes);
    }

    for (size_t y = 0; y < height; y++) {
        rows[y] = calloc(width, 1);
        if (!rows[y]) return 4;
        touch(rows[y], width);
    }
    print_status("after_rows");

    image_data = malloc(total);
    if (!image_data) return 5;
    touch(image_data, total);
    print_status("after_image_data");
    free(image_data);
    print_status("after_image_data_free");

    if (strcmp(scenario, "pin_after") == 0 || strcmp(scenario, "temp_after") == 0
        || strcmp(scenario, "free_pin_after_rows") == 0) {
        pin = malloc(pin_bytes);
        if (!pin) return 6;
        touch(pin, pin_bytes);
        print_status("after_pin");
    }

    for (size_t y = 0; y < height; y++)
        free(rows[y]);
    free(rows);
    print_status("after_rows_free");

    if (strcmp(scenario, "temp_after") == 0 || strcmp(scenario, "free_pin_after_rows") == 0) {
        free(pin);
        pin = NULL;
        print_status("after_pin_free");
    }

    if (pin)
        free(pin);
    print_status("end");
    return 0;
}
