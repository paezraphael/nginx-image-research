# READY TO SUBMIT — paste into https://github.com/nginx/nginx/discussions/new?category=general
#
# Title:
# image_filter: memory/CPU amplification from small valid PNGs — hardening discussion
#
# Note: this is intentionally a Discussion, not an issue. Per nginx's SECURITY.md,
# upstream response content is a trusted input in nginx's threat model, and this
# document does not claim a vulnerability — it is hardening input for the project
# to evaluate. If the maintainers consider it security-relevant, it can be
# redirected to the private F5 disclosure channel.

## Summary

This is a hardening/resource-exhaustion discussion, not a vulnerability report. I am not claiming a CVE, memory corruption, or a leak. Whether this is security-relevant depends on the threat model the project applies to `image_filter` processing large-but-valid images.

Small, valid, highly compressible PNGs induce very large memory and CPU consumption in image_filter transformations. There is currently no way to bound decoded memory or pixel count: `image_filter_buffer` limits only the compressed input size, which is ineffective because valid small inputs expand to GiB-scale allocations.

## Measured results

nginx 1.31.11, libgd 2.3.3-14, libpng 1.6.59-1, glibc 2.43 (Debian/Kali amd64). Single worker, sequential requests; peak measured via `VmHWM` of the worker process; ratios are peak RSS delta divided by compressed input size. All inputs are valid PNGs of uniform scanlines.

`image_filter resize 128 128`:

| input | compressed size | peak RSS delta | ratio | time |
|---|---|---|---|---|
| RGB 8192×8192 | 195,759 B | 459,404 KiB | ~2,403× | 1.431 s |
| RGB 8192×16384 | 391,451 B | 918,768 KiB | ~2,403× | 3.382 s |
| grayscale-1 8192×8192 | 8,229 B | 131,672 KiB | ~16,385× | 1.021 s |
| grayscale-1 8192×16384 | 16,390 B | 262,952 KiB | ~16,428× | 2.046 s |
| grayscale-1 16384×32768 | 65,327 B | 1,049,888 KiB | **~16,457×** | 8.622 s |

`image_filter rotate 90`:

| input | compressed size | peak RSS delta | ratio | time |
|---|---|---|---|---|
| RGB 8192×8192 | 195,759 B | 525,184 KiB | ~2,747× | 6.105 s |
| grayscale-1 8192×16384 | 16,390 B | 919,256 KiB | **~57,432×** | 11.498 s |

## Memory model explaining the measurements

Confirmed by harness instrumentation of the GD call sequence:

- decode RGB: GD truecolor image (4 B/px) + full decompressed scanline buffer (3 B/px) ≈ **7 B/px** (measured 7.01 B/px);
- decode grayscale-1: GD palette image (1 B/px) + scanline buffer expanded by `png_set_packing` (1 B/px) ≈ **2 B/px** (measured 2.003 B/px);
- rotate+encode grayscale: rotation produces a truecolor destination (4 B/px), and the libgd PNG encoder additionally builds a full copy of all output rows before calling `png_write_image()` — RGB at 3 B/px when `saveAlphaFlag` is off (the nginx rotation path) — for ≈ **7 B/px** at encode peak.

## CPU in rotation

`gdImageCopyRotated()` iterates over a square of side roughly `2×sqrt(srcWidth²+srcHeight²)` — about `4×(srcWidth²+srcHeight²)` candidate positions — even for 90-degree rotations (~10× the pixel count for 8192×16384). The measured rotate case took 11.5 s for a 16 KiB input. Transformation work happens inside worker processes, so concurrent requests multiply both memory and CPU pressure per worker.

## Arithmetic upper region (projections, not measurements)

A near-maximum grayscale-1 seed (32768×65535, 2,147,450,880 pixels) is only **261,039 bytes compressed** — small enough to pass even the default 1 MiB `image_filter_buffer` — and projects arithmetically to roughly **4 GiB** at decode and roughly **14 GiB** at rotate+encode peak. That case was not run unrestricted; under `RLIMIT_AS` limits the failures are handled gracefully (HTTP 415, worker survives, subsequent requests served normally).

## What this is not

- **Not a memory leak.** Retained RSS after successful transforms in some grayscale/quantization paths is predominantly memory logically freed and held reusable by the glibc allocator (confirmed via `mallinfo2`, second-request reuse, and `malloc_trim`).
- **Not memory corruption.** No out-of-bounds access or sanitizer finding was observed.
- **Not the dimension-parser bug** reported separately at [link to the issue].

## Possible hardening directions

1. Configurable maximum width/height or total pixel count enforced before decoding, independent of `image_filter_buffer`.
2. Configurable decoded-memory budget estimated from real dimensions and color type.
3. Documentation clarifying that `image_filter_buffer` bounds only the compressed input, not decoded memory.
4. The PNG encoder's full output-row copy is a libgd architectural property; streaming output would cut peak memory by up to ~3–4 bytes/pixel in the rotate path (libgd-side, not directly actionable by nginx).
5. Operational guidance: `RLIMIT_AS`/cgroup memory limits on workers fail these requests gracefully, but the cost up to the limit is still paid.

## Questions for the maintainers

- Are large-but-valid images considered within the security model of `image_filter`, or explicitly an operator responsibility?
- Would configurable pixel/decoded-memory caps be acceptable as an enhancement?
- Should the amplification properties be documented in the `image_filter` documentation?

## Reproduction

Needs only an nginx build `--with-http_image_filter_module`, a `resize` or `rotate` location, and a uniform grayscale-1 PNG of large dimensions (e.g. 16384×32768, ~65 KiB compressed, inducing ~1 GiB peak RSS in a single resize request). Test image generators, seeds, measurement scripts, and the full analysis are public at:

https://github.com/paezraphael/php-security-research/tree/master/nginx-image-research

The detailed discussion document is at:
https://github.com/paezraphael/php-security-research/blob/master/nginx-image-research/docs/reports/image-filter-resource-amplification.md
