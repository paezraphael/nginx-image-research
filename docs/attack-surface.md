# Superfície de ataque: nginx image_filter + libgd

Data: 2026-11-28

## Caminho de entrada

Arquivo analisado: `nginx/src/http/modules/ngx_http_image_filter_module.c`

Fluxo principal:

1. `ngx_http_image_test()` identifica o tipo pelos primeiros bytes:
   - JPEG
   - GIF
   - PNG
   - WebP
2. `ngx_http_image_read()` acumula a resposta inteira em memória até `image_filter_buffer` (default: 1 MiB).
3. `ngx_http_image_size()` faz uma leitura preliminar de dimensões.
4. `ngx_http_image_source()` decodifica usando libgd:
   - `gdImageCreateFromJpegPtr`
   - `gdImageCreateFromGifPtr`
   - `gdImageCreateFromPngPtr`
   - `gdImageCreateFromWebpPtr`
5. `ngx_http_image_resize()` executa transformações:
   - resize: `gdImageCopyResampled`
   - rotate: `gdImageCopyRotated`
   - crop: `gdImageCopy`
   - quantização: `gdImageTrueColorToPalette`
   - sharpen: `gdImageSharpen`
6. `ngx_http_image_out()` reencoda:
   - `gdImageJpegPtr`
   - `gdImageGifPtr`
   - `gdImagePngPtr`
   - `gdImageWebpPtrEx`

## Observações importantes

### 1. A leitura preliminar de dimensões não é authoritative

`ngx_http_image_size()` lê dimensões diretamente dos headers JPEG/GIF/PNG/WebP, mas o processamento real usa as dimensões da imagem decodificada:

```c
sx = gdImageSX(src);
sy = gdImageSY(src);
```

Portanto, divergências entre header e imagem decodificada podem alterar se a imagem é passada `asis` ou processada.

### 2. Conversões de tipo nas contas de resize/crop

`dx`, `dy`, `ox`, `oy` são `int`; `max_width` e `max_height` são `ngx_uint_t`.

Exemplos:

```c
dy = dy * ctx->max_width / dx;
dx = dx * ctx->max_height / dy;
ox = dx - ctx->max_width;
```

Em Linux x86_64, `ngx_uint_t` normalmente é 64-bit, então a multiplicação não é automaticamente UB. Ainda assim:

- o resultado é convertido de volta para `int`;
- em plataformas 32-bit o comportamento muda;
- dimensões muito grandes podem sofrer truncamento;
- valores truncados podem afetar alocação e geometria das cópias.

Isso é hipótese de investigação, não vulnerabilidade confirmada.

### 3. Diferença de palette/crop

Resize e rotate alocam usando `palette`:

```c
dst = ngx_http_image_new(r, dx, dy, palette);
```

Crop aloca usando `colors`:

```c
dst = ngx_http_image_new(r, dx - ox, dy - oy, colors);
```

Isso pode produzir um destino palette em situações nas quais resize/rotate produziriam truecolor. A consequência precisa ser validada em `gdImageCopy` e `gdImageTrueColorToPalette`. Por enquanto é uma inconsistência de modelo de cores, não evidência de bug de memória.

### 4. Ajustes odd/even em rotate

Para rotate, o nginx calcula:

```c
ax = (dx % 2 == 0) ? 1 : 0;
ay = (dy % 2 == 0) ? 1 : 0;
gdImageCopyRotated(dst, src, ox, oy, 0, 0,
                   dx + ax, dy + ay, ctx->angle);
```

Quando a dimensão é par, `srcWidth`/`srcHeight` podem ser um pixel maiores que a dimensão nominal. É necessário verificar se `gdImageCopyRotated`/libgd trata isso apenas como clipping seguro ou se existe caminho de leitura fora do buffer.

### 5. Tolerância dos parsers libgd

A investigação anterior do PHP mostrou que o parser GIF legacy aceita índices fora do color table e streams truncados/corrompidos. O nginx usa a **libgd do sistema**, não a libgd bundled do PHP, então os resultados precisam ser revalidados.

Host atual:

- libgd do sistema: `2.3.3`
- headers: `/usr/include/gd.h`

### 6. Limite de input

`image_filter_buffer` default é 1 MiB. Isso reduz o impacto de inputs enormes, mas não elimina decompression/resource amplification porque PNG/GIF/JPEG pequenos podem representar imagens grandes.

Medições posteriores confirmaram que esse limite controla apenas o input comprimido. Um PNG grayscale 1-bit de 261 KiB e 2.147.450.880 pixels pode projetar cerca de 4 GiB apenas durante decode. Detalhes em `docs/png-memory-amplification.md`.

## Hipóteses iniciais

| ID | Hipótese | Prioridade | Status |
|----|----------|------------|--------|
| NIMG-1 | Problemas em `gdImageCopyResampled` com dimensões extremas/aspect ratios | Alta | pendente |
| NIMG-2 | `gdImageCopyRotated` com `srcWidth/srcHeight` maiores por ajuste odd/even | Alta | pendente |
| NIMG-3 | Inconsistência palette/truecolor no crop | Média | pendente |
| NIMG-4 | Truncamento de dimensões PNG para 16 bits no parser preliminar | Média | confirmado como bug de correção; ver `docs/png-memory-amplification.md` |
| NIMG-5 | Resource amplification por imagem pequena com dimensões grandes | Média | confirmado como risco operacional; sem classificação de vulnerabilidade |
| NIMG-6 | Bugs em parsers JPEG/GIF/PNG/WebP da libgd do sistema | Alta, mas área já fuzzada | pendente |
| NIMG-7 | Encoder de saída com imagem palette/alpha inconsistente | Média | pendente |

## Resultados posteriores

A investigação PNG de 2026-11-29 confirmou:

- truncamento PNG para 16 bits em `ngx_http_image_size()`;
- amplificação de memória end-to-end de até aproximadamente 16.457× em `resize` grayscale 1-bit e 57.432× em `rotate` grayscale 1-bit nos casos medidos;
- falha graceful sob `RLIMIT_AS`, com HTTP 415, worker sobrevivente e RSS corrente retornando ao baseline;
- retenção de RSS após alguns `resize` grayscale bem-sucedidos, composta majoritariamente de memória logicamente livre/reutilizável, não leak demonstrado. A retenção recorrente foi validada como efeito das linhas palette de saída quando cacheáveis no tcache; separadamente, a primeira quantização pode criar pins persistentes de inicialização libimagequant/Rayon independentes do tcache;
- inicialização de threads libimagequant/Rayon durante a primeira quantização grayscale, com grandes reservas de espaço virtual em arenas glibc que reduzem a folga sob `RLIMIT_AS` sem representar RSS proporcional;
- não alcançabilidade confirmada da hipótese de heap overflow por truncamento de `rowbytes` na libgd 2.3.3-14 instalada.

Relatório completo: `docs/png-memory-amplification.md`.

## Critério de classificação

Só devem ser tratados como vulnerabilidade candidata:

- ASAN/UBSan confirmado;
- crash controlável/reproduzível;
- OOB read/write;
- use-after-free/double-free;
- integer overflow com consequência de memória;
- DoS remoto significativo além do consumo esperado de processamento de imagem.

Não classificar como vulnerabilidade apenas:

- diferença de cor/comportamento;
- rejeição/aceitação diferente entre parsers;
- imagem truncada renderizada parcialmente sem impacto de memória.
