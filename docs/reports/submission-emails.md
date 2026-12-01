# Submission texts for nginx upstream

> **UPDATE (2026-12-01): nginx migrated off the mailing list.** The mailman listinfo pages now redirect to the pipermail archive; nginx development moved to GitHub. The email bodies below are kept for reference. Use instead:
>
> - **`github-issue-dimension-bug.md`** — ready-to-paste issue for the dimension parser bug, formatted for the official `bug_report.yml` template. Submit at: https://github.com/nginx/nginx/issues/new?template=bug_report.yml
> - **`github-discussion-resource-amplification.md`** — ready-to-paste text for the memory amplification hardening discussion. Submit at: https://github.com/nginx/nginx/discussions
>
> Per nginx's `SECURITY.md`, suspected **vulnerabilities** must instead be reported privately at https://www.f5.com/services/support/report-a-vulnerability. Note that nginx's availability criteria for security releases require resource exhaustion that is *not* mitigated by existing buffer/timeout/rate-limit configuration and that is highly asymmetric — the upstream should decide whether `image_filter` amplification qualifies; upstream response content is documented as a trusted input in their threat model. The dimension parser bug is a correctness defect, appropriate for a public issue.
>
> Pre-submission verification done on 2026-12-01:
> - the defect is still present in current master (`width = p[18] * 256 + p[19]` in `ngx_http_image_size()`);
> - no duplicate report exists on the tracker; the closest issue, [#1521](https://github.com/nginx/nginx/issues/1521) (stale heap bytes for truncated responses), is a different defect already fixed by PR #1564.

The full research artifacts, seeds, generators, and measurement scripts are public at:
https://github.com/paezraphael/php-security-research/tree/master/nginx-image-research

---

# Original email texts (reference only — mailing list deprecated)

## Submission 1 — dimension parser bug

**To:** nginx-devel@nginx.org
**Subject:** image_filter: PNG dimensions truncated to low 16 bits in preliminary size parser

```text
Hello,

While investigating the image filter module I found a correctness bug in the
preliminary PNG dimension parser in ngx_http_image_size()
(src/http/modules/ngx_http_image_filter_module.c):

    width = p[18] * 256 + p[19];
    height = p[22] * 256 + p[23];

PNG stores width and height as 32-bit big-endian integers in the IHDR chunk
(bytes 16-19 and 20-23 of the file). The parser uses only the low 16 bits of
each field, so any PNG with width or height >= 65536 has its dimensions
mis-reported, even though the image is perfectly valid.

This is observable in two ways:

1. "image_filter size" returns incorrect dimensions.
2. "image_filter resize" may return the image unchanged ("as-is") when the
   truncated dimensions happen to fit the configured bounds, because the
   as-is decision in ngx_http_image_process() is made using the truncated
   preliminary dimensions before GD decodes the real dimensions.

Observed behavior (nginx 1.31.11, libgd 2.3.3-14, libpng 1.6.59-1,
"image_filter resize 128 128"):

    real dims     reported by "size"    behavior under "resize 128 128"
    65536x64      0x64                  response byte-identical to original
    65600x64      64x64                 response byte-identical to original
    65664x64      128x64                response byte-identical to original
    65665x64      129x64                transformed to 128x1
    64x65536      64x0                  response byte-identical to original
    64x65600      64x64                 response byte-identical to original
    64x65664      64x128                response byte-identical to original
    64x65665      64x129                transformed to 1x128

So a 65600x64 image is parsed as 64x64 and returned byte-identical to the
original under "image_filter resize 128 128", defeating the operator
expectation that images larger than the configured bounds are always resized.

The impact is deployment-dependent. This is a correctness defect; whether it
has security relevance depends on how a deployment relies on the resize
behavior. I am not claiming memory corruption or a vulnerability.

Suggested fix - parse the full 32-bit big-endian fields:

    width = ((ngx_uint_t) p[16] << 24) | ((ngx_uint_t) p[17] << 16)
          | ((ngx_uint_t) p[18] << 8) | p[19];
    height = ((ngx_uint_t) p[20] << 24) | ((ngx_uint_t) p[21] << 16)
           | ((ngx_uint_t) p[22] << 8) | p[23];

The PNG specification constrains width/height to 1..2^31-1, so the values fit
in ngx_uint_t on both 32-bit and 64-bit platforms.

A full report with reproduction steps, a self-contained Python generator for
the test images, and the complete result table is available at:

    https://github.com/paezraphael/php-security-research/blob/master/nginx-image-research/docs/reports/png-dimension-parser-bug.md

Test images and the generator script are in the same repository.

Regards,
Raphael Paez
```

---

## Submission 2 — resource amplification hardening discussion

**To:** nginx-devel@nginx.org
**Subject:** image_filter: memory/CPU amplification from small valid PNGs (hardening discussion)

```text
Hello,

This is a hardening/resource-exhaustion discussion, not a vulnerability
report. I am not claiming a CVE, memory corruption, or a leak. Whether this
is security-relevant depends on the threat model the project applies to
image_filter processing untrusted images.

Summary: small, valid, highly compressible PNGs induce very large memory and
CPU consumption in image_filter transformations. There is currently no way to
bound decoded memory or pixel count; image_filter_buffer limits only the
compressed input size, which is ineffective because valid small inputs expand
to GiB-scale allocations.

Measured results (nginx 1.31.11, libgd 2.3.3-14, libpng 1.6.59-1, single
worker, sequential requests, peak RSS delta vs compressed input size):

    image_filter resize 128 128:
    RGB 8192x16384         391,451 B input -> 918,768 KiB peak  (~2,403x)
    gray1 16384x32768       65,327 B input -> 1,049,888 KiB peak (~16,457x)

    image_filter rotate 90:
    gray1 8192x16384        16,390 B input -> 919,256 KiB peak  (~57,432x)

Memory model confirmed by instrumentation:

  - decode RGB: GD truecolor (4 B/px) + scanline buffer (3 B/px) ~= 7 B/px
  - decode grayscale-1: palette image (1 B/px) + scanline buffer (1 B/px)
    ~= 2 B/px
  - rotate+encode grayscale: truecolor destination (4 B/px) coexists with a
    full RGB copy of all output rows built by the libgd PNG encoder
    (3 B/px) ~= 7 B/px at peak

CPU: gdImageCopyRotated() iterates over roughly 4x(srcWidth^2+srcHeight^2)
candidate positions even for 90-degree rotations (~10x the pixel count for
8192x16384); the measured rotate case took 11.5 s for a 16 KiB input.
Concurrent requests multiply this per worker.

A near-maximum grayscale-1 seed (32768x65535, 2,147,450,880 pixels) is only
261,039 bytes compressed - small enough to pass even the default 1 MiB
image_filter_buffer - and projects to ~4 GiB at decode and ~14 GiB at
rotate+encode peak. That case was not run unrestricted; under memory limits
the failure is handled gracefully (HTTP 415, worker survives, subsequent
requests served normally). These upper figures are arithmetic projections,
not measurements.

What this is not:
  - Not a leak: retained RSS after successful transforms is predominantly
    memory logically freed and held reusable by the glibc allocator
    (confirmed via mallinfo2, second-request reuse, malloc_trim).
  - Not memory corruption: no OOB access or sanitizer finding was observed.
  - Separate from the PNG dimension-parser bug reported in a companion
    message.

Possible hardening directions for discussion:
  1. Configurable pixel/dimension caps enforced before decoding.
  2. Configurable decoded-memory cap.
  3. Documentation clarifying that image_filter_buffer bounds only the
     compressed input.
  4. libgd-side encoder memory (full output-row copy) is architectural;
     streaming output would cut peak memory in the rotate path.
  5. Operational guidance: RLIMIT_AS/cgroup limits fail these requests
     gracefully but the cost up to the limit is still paid.

A detailed discussion document with full measurement tables, the arithmetic
bounds analysis, and reproduction notes is at:

    https://github.com/paezraphael/php-security-research/blob/master/nginx-image-research/docs/reports/image-filter-resource-amplification.md

Test image generators, seeds, and measurement scripts are in the same
repository. Reproduction needs only an nginx build with
--with-http_image_filter_module, a resize or rotate location, and a uniform
grayscale-1 PNG of large dimensions (e.g. 16384x32768, ~65 KiB compressed,
induces ~1 GiB peak RSS in a single resize request).

Happy to provide additional measurements or test patches.

Regards,
Raphael Paez
```

---

## How to send

No mail client is configured on the research machine. Options:

1. **Copy/paste** the two bodies above into your mail client and send to `nginx-devel@nginx.org` (subscribe first at https://mailman.nginx.org/mailman/listinfo/nginx-devel).
2. Alternatively configure `msmtp`/`mutt` locally and send from the shell.
3. The two submissions are deliberately separate threads: the first is a confirmed correctness bug with a suggested fix; the second is a hardening discussion. Keeping them separate avoids mixing a clear bug with a threat-model discussion.
