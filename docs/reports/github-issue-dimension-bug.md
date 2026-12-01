# READY TO SUBMIT — paste into https://github.com/nginx/nginx/issues/new?template=bug_report.yml
#
# Title:
# image_filter: PNG dimensions truncated to low 16 bits in preliminary size parser
#
# The body below follows the official nginx bug_report.yml template sections.
# Paste each section into the corresponding form field (or the whole body as-is).

### Bug Overview

The preliminary PNG dimension parser in `ngx_http_image_size()` (`src/http/modules/ngx_http_image_filter_module.c`) reads only the low 16 bits of the width and height fields:

```c
width = p[18] * 256 + p[19];
height = p[22] * 256 + p[23];
```

PNG stores width and height as 32-bit big-endian integers in the IHDR chunk (bytes 16–19 and 20–23 of the file). Bytes 16–17 and 20–21 are never read, so any PNG with a width or height of 65536 or larger has its dimensions mis-reported by nginx, even though the image is perfectly valid.

This is observable in two ways:

1. `image_filter size` returns incorrect dimensions.
2. `image_filter resize` may return the image unchanged ("as-is") when the truncated dimensions happen to fit the configured bounds, because the as-is decision in `ngx_http_image_process()` is made using the truncated preliminary dimensions, before GD decodes the real dimensions.

### Expected Behavior

`image_filter size` should report the real 32-bit dimensions, and `image_filter resize W H` should not return as-is an image whose real dimensions exceed the configured bounds.

### Steps to Reproduce the Bug

Generate valid, highly compressible RGB PNGs with dimensions at or above 65536. Any PNG generator works; the essential property is the IHDR dimensions. For example with Python:

```python
import struct, zlib

def chunk(typ, data):
    return (struct.pack(">I", len(data)) + typ + data
            + struct.pack(">I", zlib.crc32(typ + data) & 0xffffffff))

def make_png(path, width, height):
    sig = b"\x89PNG\r\n\x1a\n"
    ihdr = chunk(b"IHDR", struct.pack(">IIBBBBB", width, height, 8, 2, 0, 0, 0))
    row = b"\x00" + b"\x00" * (width * 3)  # filter byte + zeroed RGB row
    comp = zlib.compressobj(9)
    parts = [comp.compress(row) for _ in range(height)]
    parts.append(comp.flush())
    idat = chunk(b"IDAT", b"".join(parts))
    iend = chunk(b"IEND", b"")
    open(path, "wb").write(sig + ihdr + idat + iend)

make_png("png_rgb_65536x64.png", 65536, 64)
make_png("png_rgb_65600x64.png", 65600, 64)
make_png("png_rgb_65664x64.png", 65664, 64)
make_png("png_rgb_65665x64.png", 65665, 64)
make_png("png_rgb_64x65536.png", 64, 65536)
```

These files are small (a few tens of KiB) because they are uniform and compress extremely well. Serve them through the configuration below and compare `image_filter size` output and `resize` behavior:

| real dimensions | dimensions reported by `image_filter size` | behavior under `resize 128 128` |
|---|---|---|
| 65536×64 | 0×64 | response byte-identical to original |
| 65600×64 | 64×64 | response byte-identical to original |
| 65664×64 | 128×64 | response byte-identical to original |
| 65665×64 | 129×64 | transformed to 128×1 |
| 64×65536 | 64×0 | response byte-identical to original |
| 64×65600 | 64×64 | response byte-identical to original |
| 64×65664 | 64×128 | response byte-identical to original |
| 64×65665 | 64×129 | transformed to 1×128 |

Only the low 16 bits of each dimension are used. When the truncated dimensions fit the configured bounds, the as-is path is taken and the original image is served untransformed — a 65600×64 image is parsed as 64×64 and returned byte-identical to the original under `image_filter resize 128 128`, despite its real width being far above the configured maximum.

### NGINX Configuration

```nginx
server {
    listen 127.0.0.1:18080;

    location /resize/img/ {
        alias /path/to/images/;
        image_filter resize 128 128;
        image_filter_buffer 8m;
    }

    location /size/img/ {
        alias /path/to/images/;
        image_filter size;
    }
}
```

### NGINX version and build configuration options

```text
nginx version: nginx/1.31.11
built by gcc 15.2.0 (Debian 15.2.0-16)
configure arguments: --with-http_image_filter_module --without-http_rewrite_module --without-http_gzip_module
```

The defect is still present in current master (`src/http/modules/ngx_http_image_filter_module.c`, the `width = p[18] * 256 + p[19];` / `height = p[22] * 256 + p[23];` lines in `ngx_http_image_size()`).

### Environment where NGINX is being built and/or deployed

- OS: Debian/Kali rolling, x86_64
- libgd: 2.3.3-14, libpng: 1.6.59-1 (the defect is independent of these versions; it is in nginx's own parser)

### Architecture where NGINX is being built and/or deployed

```text
x86_64
```

### Additional Context

Root cause: `ngx_http_image_size()` parses the PNG IHDR using only bytes 18–19 (width) and 22–23 (height), discarding the two high-order bytes of each 32-bit field. The as-is decision is then taken with those truncated values:

```c
if (rc == NGX_OK
    && ctx->width <= ctx->max_width
    && ctx->height <= ctx->max_height
    && ctx->angle == 0
    && !ctx->force)
{
    return ngx_http_image_asis(r, ctx);
}
```

Suggested fix — parse the full 32-bit big-endian fields:

```c
width = ((ngx_uint_t) p[16] << 24) | ((ngx_uint_t) p[17] << 16)
      | ((ngx_uint_t) p[18] << 8) | p[19];
height = ((ngx_uint_t) p[20] << 24) | ((ngx_uint_t) p[21] << 16)
       | ((ngx_uint_t) p[22] << 8) | p[23];
```

The PNG specification constrains width/height to the range 1..2^31-1, so the values fit in `ngx_uint_t` on both 32-bit and 64-bit platforms.

Note on impact framing: this is a correctness defect. Whether it has security relevance depends on how a deployment relies on the resize behavior (e.g. an operator expectation that large images are always downscaled before being served or cached); this report does not claim memory corruption or a vulnerability per se.

A detailed write-up with the complete test matrix is available at:
https://github.com/paezraphael/php-security-research/blob/master/nginx-image-research/docs/reports/png-dimension-parser-bug.md
