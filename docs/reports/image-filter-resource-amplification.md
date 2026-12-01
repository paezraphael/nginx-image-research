# nginx image_filter: memory/CPU amplification from small valid PNGs — hardening discussion

**Type:** hardening / resource-exhaustion discussion
**Affected component:** `ngx_http_image_filter_module` in combination with libgd/libpng
**Version tested:** nginx 1.31.11, libgd 2.3.3-14, libpng 1.6.59-1, glibc 2.43 (Debian/Kali amd64)
**Status:** measurements and analysis are reproducible; **we do not claim a CVE, memory corruption, or a leak**. Whether this is treated as a security issue depends on the threat model the nginx project applies to `image_filter` processing untrusted images.

## Why this is a discussion, not a vulnerability report

The behavior described here results from **valid PNG files** with large dimensions being fully decoded, transformed, and re-encoded in memory. Nothing in the observed behavior violates memory safety. The resource consumption is large, but it follows from:

- PNG compression of uniform content reaching ratios on the order of 1000:1 for deflate;
- image_filter buffering only the *compressed input* (`image_filter_buffer`), not bounding decoded memory or pixel count;
- GD decoding images fully into memory (plus a full decompressed scanline buffer), transforming them fully in memory, and the PNG encoder buffering a full copy of the output rows;
- no configuration option to limit decoded pixels or decoded memory.

Operators currently cannot bound the decoded memory cost of image_filter except indirectly via input size limits, which are ineffective because valid small inputs can expand to GiB-scale allocations.

We present this as hardening input. The upstream project should decide whether processing large-but-valid images falls within the security model of `image_filter`.

## Measured results (single worker, sequential requests)

Peak measured via `VmHWM` of the nginx worker process; each case ran in a freshly started nginx. Ratios are peak RSS delta divided by compressed input size.

### `image_filter resize 128 128`

| input | compressed size | peak RSS delta | ratio | time |
|---|---|---|---|---|
| RGB 8192×8192 | 195,759 B | 459,404 KiB | ~2,403× | 1.431 s |
| RGB 8192×16384 | 391,451 B | 918,768 KiB | ~2,403× | 3.382 s |
| grayscale-1 8192×8192 | 8,229 B | 131,672 KiB | ~16,385× | 1.021 s |
| grayscale-1 8192×16384 | 16,390 B | 262,952 KiB | ~16,428× | 2.046 s |
| grayscale-1 16384×32768 | 65,327 B | 1,049,888 KiB | **~16,457×** | 8.622 s |

### `image_filter rotate 90`

| input | compressed size | peak RSS delta | ratio | time |
|---|---|---|---|---|
| RGB 8192×8192 | 195,759 B | 525,184 KiB | ~2,747× | 6.105 s |
| grayscale-1 8192×16384 | 16,390 B | 919,256 KiB | **~57,432×** | 11.498 s |

All inputs are valid PNGs of zeroed/uniform scanlines. The grayscale cases compress especially well because 1-bit packed uniform scanlines are nearly ideal deflate input.

## Memory model explaining the measurements

### Decode

- RGB 8-bit input: GD truecolor image (4 bytes/pixel) + full decompressed scanline buffer (3 bytes/pixel after `png_set_strip_16`/`png_set_packing` expansion) ≈ **7 bytes/pixel**. Measured: 918,768 KiB for 134,217,728 pixels ≈ 7.01 bytes/pixel.
- grayscale 1-bit input: GD palette image (1 byte/pixel) + scanline buffer expanded by `png_set_packing` (1 byte/pixel) ≈ **2 bytes/pixel**. Measured: 1,049,888 KiB for 536,870,912 pixels ≈ 2.003 bytes/pixel.

### Rotate + encode (grayscale without alpha)

Rotation of a palette/grayscale image produces a truecolor destination. Phases confirmed by harness instrumentation (`GD_PHASE_RSS`):

1. during rotation: source palette (~1 byte/pixel) + destination truecolor (~4 bytes/pixel) ≈ 5 bytes/pixel;
2. during PNG encode: the destination truecolor image (4 bytes/pixel) coexists with a full copy of output rows built by `_gdImagePngCtxEx()`. With `saveAlphaFlag` off — the nginx rotation path — that copy is RGB at 3 bytes/pixel, for a total of ≈ **7 bytes/pixel** at peak.

The encoder allocates a separate row buffer for every row before calling `png_write_image()`, so the copy scales with the whole image, not one scanline. (If `saveAlphaFlag` is on, the copy is RGBA at 4 bytes/pixel; that was not the measured path.)

### CPU in rotation

`gdImageCopyRotated()` iterates over a square of side roughly `2×sqrt(srcWidth²+srcHeight²)` — about `4×(srcWidth²+srcHeight²)` candidate positions — even for 90-degree rotations. For 8192×16384 this is roughly 10× the pixel count; the measured case took 11.5 s total.

One caveat applies to extreme dimensions: the implementation computes `srcWidth * srcWidth + srcHeight * srcHeight` in signed `int` before converting to `double`. For very large dimensions this arithmetic can exceed `INT_MAX` (undefined behavior in C), so exact CPU/output behavior near the dimensional maximum was not established and we do not extrapolate CPU cost to the maximum cases.

## Arithmetic (non-measured) upper region

These are arithmetic projections, not measurements:

- A grayscale 1-bit PNG near `INT_MAX` pixels fits in a very small input. The near-maximum measured seed `32768×65535` (2,147,450,880 pixels) is **261,039 bytes compressed** — it fits even the default `image_filter_buffer` of 1 MiB — and would project to roughly **4 GiB** at decode and roughly **14 GiB** at rotate+encode peak (7 bytes/pixel at encode). It was not decoded unrestricted because it exceeds the memory of the test machine. Under `RLIMIT_AS=768 MiB` this input fails gracefully with HTTP 415 (`cannot allocate gdImage struct`) and the worker survives and serves subsequent requests normally.
- RGB is bounded lower because the GD decoder rejects `rowbytes*height > INT_MAX`; the arithmetic maximum is about 715.8M pixels (~4.67 GiB decode peak), requiring roughly a 2 MiB compressed input for uniform content.

The exact dimensional maximum depends on libpng's per-axis user limit (1,000,000 px in the tested build) and integer-overflow guards in GD; under those limits the grayscale arithmetic maximum would be 2317×926838 = `INT_MAX-1` pixels — that exact case was not measured and is mentioned only to bound the arithmetic.

## What this is not

- **Not a memory leak.** After successful transforms, retained RSS in some grayscale/quantization paths is predominantly memory logically freed and held reusable by the glibc allocator (tcache/heap layout dependent). `mallinfo2`, second-request reuse, and `malloc_trim()` behavior confirm this. High RSS after success is an observability concern, not a leak.
- **Not memory corruption.** No out-of-bounds access, truncation-induced overwrite, or sanitizer finding was observed. A `rowbytes` truncation hypothesis for the libgd/libpng combination was specifically investigated and *not* confirmed for the tested versions.
- **Not the dimension-parser bug.** The incorrect low-16-bit PNG dimension parsing in `ngx_http_image_size()` is a separate, confirmed correctness bug reported separately.

## Failure handling observed (positive note)

Under memory limits, the failures observed were handled gracefully:

- decode failure under `RLIMIT_AS=768 MiB` on the near-maximum grayscale input: HTTP 415, worker alive, subsequent control request returns 200;
- rotation-allocation failure (`gdImageCreateTrueColor() failed`): HTTP 415, worker alive, RSS back near baseline;
- encoder row-allocation failure (`unable to allocate rows`): HTTP 415, worker alive, RSS back near baseline.

This note is limited to the tested paths and does not generalize to all libgd failure paths.

## Concurrency consideration

All measurements above are single sequential requests. `image_filter` transformation work happens inside worker processes, so N concurrent requests for large valid images can multiply memory pressure across workers (or within a worker handling multiple connections). The amplification is per-request and additive under concurrency, which is the operationally relevant exposure.

## Possible hardening directions (for discussion)

1. **Pixel/dimension caps**: enforce a configurable maximum width, height, or total pixel count before decoding (after reading real dimensions), independent of `image_filter_buffer`.
2. **Decoded-memory cap**: estimate decoded bytes (pixels × bytes-per-pixel for the decoded representation) and reject images exceeding a configured budget before decoding.
3. **Documentation**: clarify that `image_filter_buffer` bounds only the compressed input and does not bound decoded memory; document the amplification properties of valid highly-compressible images so operators can size worker memory limits.
4. **Encoder memory**: the PNG encoder's full output-row copy is a libgd architectural property; streaming row output would reduce peak memory by up to ~3–4 bytes/pixel in the rotate path. This is a libgd-side consideration, not something nginx controls directly.
5. **Operational guidance**: `RLIMIT_AS`/cgroup memory limits on workers are effective at failing these requests gracefully (as demonstrated), but the failure cost is still paid up to the limit.

## Reproduction assets

Test image generation, measurement scripts, and detailed per-phase evidence are available in the accompanying research artifacts:

- generator: `tools/gen_png_dimension_cases.py` (creates small uniform RGB and grayscale-1 PNGs at controlled dimensions);
- end-to-end measurement logs and harness instrumentation;
- the detailed analysis document `docs/png-memory-amplification.md` (Portuguese) contains the full measurement tables, allocator analysis, and rowbytes investigation.

The core reproduction needs only: an nginx build with `--with-http_image_filter_module`, a `resize` or `rotate` location, and a uniform-content grayscale 1-bit PNG of large dimensions (e.g. 16384×32768, ~65 KiB compressed), which induces a ~1 GiB peak RSS in a single resize request.
