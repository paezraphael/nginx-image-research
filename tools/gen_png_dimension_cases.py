#!/usr/bin/env python3
"""
Gera PNGs RGB 8-bit e grayscale 1-bit com dimensões grandes e conteúdo uniforme.
Os arquivos são pequenos porque as scanlines comprimem muito bem; servem para
medir amplificação de descompressão/alocação localmente, com limites de memória.

Uso:
  gen_png_dimension_cases.py <diretório-saída>
"""
import os
import struct
import sys
import zlib


def chunk(kind: bytes, payload: bytes) -> bytes:
    return (
        struct.pack(">I", len(payload))
        + kind
        + payload
        + struct.pack(">I", zlib.crc32(kind + payload) & 0xFFFFFFFF)
    )


def write_png_rgb(path: str, width: int, height: int) -> None:
    row_len = 1 + width * 3  # filter byte + RGB
    row = b"\x00" * row_len

    compressor = zlib.compressobj(level=9)
    compressed = bytearray()

    # Alimenta o zlib em blocos de linhas para não materializar a imagem.
    lines_per_block = max(1, min(256, (1 << 20) // row_len))
    block = row * lines_per_block
    remaining = height
    while remaining >= lines_per_block:
        compressed.extend(compressor.compress(block))
        remaining -= lines_per_block
    if remaining:
        compressed.extend(compressor.compress(row * remaining))
    compressed.extend(compressor.flush())

    ihdr = struct.pack(">IIBBBBB", width, height, 8, 2, 0, 0, 0)
    data = (
        b"\x89PNG\r\n\x1a\n"
        + chunk(b"IHDR", ihdr)
        + chunk(b"IDAT", bytes(compressed))
        + chunk(b"IEND", b"")
    )

    with open(path, "wb") as fp:
        fp.write(data)


def write_png_gray1(path: str, width: int, height: int) -> None:
    # color type 0 (grayscale), bit depth 1. Pixels zero são representados como
    # bits zero empacotados; png_set_packing() expande isso para 1 byte/pixel.
    row_len = 1 + (width + 7) // 8
    row = b"\x00" * row_len

    compressor = zlib.compressobj(level=9)
    compressed = bytearray()
    lines_per_block = max(1, min(256, (1 << 20) // row_len))
    block = row * lines_per_block
    remaining = height
    while remaining >= lines_per_block:
        compressed.extend(compressor.compress(block))
        remaining -= lines_per_block
    if remaining:
        compressed.extend(compressor.compress(row * remaining))
    compressed.extend(compressor.flush())

    ihdr = struct.pack(">IIBBBBB", width, height, 1, 0, 0, 0, 0)
    data = (
        b"\x89PNG\r\n\x1a\n"
        + chunk(b"IHDR", ihdr)
        + chunk(b"IDAT", bytes(compressed))
        + chunk(b"IEND", b"")
    )

    with open(path, "wb") as fp:
        fp.write(data)


def main() -> int:
    if len(sys.argv) != 2:
        print(f"Uso: {sys.argv[0]} <diretório-saída>", file=sys.stderr)
        return 1

    outdir = sys.argv[1]
    os.makedirs(outdir, exist_ok=True)

    cases = [
        # nome, width, height, estimativa residente aproximada durante decode
        ("png_rgb_1024x1024", 1024, 1024),       # controle pequeno
        ("png_rgb_8192x8192", 8192, 8192),       # ~470 MiB residente
        ("png_rgb_8192x16384", 8192, 16384),     # ~940 MiB residente
        ("png_rgb_16384x8192", 16384, 8192),     # ~940 MiB residente
        # Casos acima de 16 bits: os 16 bits baixos ficam pequenos e testam
        # o parser preliminar de dimensões do nginx sem grande consumo de RAM.
        ("png_rgb_65536x64", 65536, 64),         # width low16 = 0
        ("png_rgb_65600x64", 65600, 64),         # width low16 = 64
        ("png_rgb_65664x64", 65664, 64),         # width low16 = 128
        ("png_rgb_65665x64", 65665, 64),         # width low16 = 129
        ("png_rgb_64x65536", 64, 65536),         # height low16 = 0
        ("png_rgb_64x65600", 64, 65600),         # height low16 = 64
        ("png_rgb_64x65664", 64, 65664),         # height low16 = 128
        ("png_rgb_64x65665", 64, 65665),         # height low16 = 129
        # Os casos abaixo são gerados, mas só devem ser executados com prlimit.
        ("png_rgb_8192x32768", 8192, 32768),     # ~1.9 GiB residente
        ("png_rgb_16384x32768", 16384, 32768),   # ~3.7 GiB residente
    ]

    gray1_cases = [
        # A memória decodificada é ~2 bytes/pixel, mas o input comprimido é
        # muito menor que RGB porque o formato bruto inicial usa 1 bit/pixel.
        ("png_gray1_1024x1024", 1024, 1024),
        # Controles intermediários para testes de resize com largura de saída
        # acima de 1024 px; ainda precisam ser reduzidos para acionar decode/quantize.
        ("png_gray1_2048x2048", 2048, 2048),
        ("png_gray1_4096x4096", 4096, 4096),
        # Limites empíricos da libpng instalada: aceita 1_000_000 e rejeita 1_000_001.
        ("png_gray1_1000000x1", 1000000, 1),
        ("png_gray1_1000001x1", 1000001, 1),
        ("png_gray1_8192x8192", 8192, 8192),
        ("png_gray1_8192x16384", 8192, 16384),
        ("png_gray1_16384x32768", 16384, 32768),
        # 32768*65535 = 2147450880 pixels, pouco abaixo de INT_MAX.
        # Não executar sem RLIMIT_AS: o pico estimado é ~4 GiB.
        ("png_gray1_32768x65535", 32768, 65535),
    ]

    for name, width, height in cases:
        path = os.path.join(outdir, name + ".png")
        if os.path.exists(path) and os.path.getsize(path) > 0:
            print(f"kept {path} bytes={os.path.getsize(path)} pixels={width * height}")
            continue
        write_png_rgb(path, width, height)
        print(f"wrote {path} bytes={os.path.getsize(path)} pixels={width * height}")

    for name, width, height in gray1_cases:
        path = os.path.join(outdir, name + ".png")
        if os.path.exists(path) and os.path.getsize(path) > 0:
            print(f"kept {path} bytes={os.path.getsize(path)} pixels={width * height}")
            continue
        write_png_gray1(path, width, height)
        print(f"wrote {path} bytes={os.path.getsize(path)} pixels={width * height}")

    return 0


if __name__ == "__main__":
    raise SystemExit(main())
