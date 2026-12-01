# PNG no nginx image_filter: truncamento de dimensões, amplificação de memória e análise de `rowbytes`

Data: 2026-11-29

## Resumo executivo

Esta investigação validou quatro resultados distintos, que não devem ser confundidos:

1. **Bug confirmado de dimensões no nginx:** o parser preliminar PNG de `ngx_http_image_size()` usa apenas os 16 bits inferiores de width/height. Isso produz dimensões incorretas em `image_filter size` e pode fazer `resize` devolver a imagem original sem transformação.
2. **Amplificação de memória confirmada:** PNGs pequenos e altamente compressíveis induzem alocações de centenas de MiB a GiB durante decode/transformação. Em grayscale 1-bit, a razão observada chegou a aproximadamente **16.457×** em `resize` e **57.432×** em `rotate` para os casos medidos.
3. **Hipótese de truncamento de `rowbytes` não confirmada na libgd instalada:** a combinação exata `libgd3 2.3.3-14` + `libpng16 1.6.59-1` rejeita dimensões acima de 1.000.000 px por eixo antes do cálculo de `rowbytes`. Além disso, no decoder examinado, uma invariante estrutural limita `rowbytes` a no máximo `INT_MAX` para PNGs válidos que cheguem à alocação de `image_data`, mesmo independentemente desse limite de usuário. `overflow2(rowbytes,height)` também rejeita produtos acima de `INT_MAX` antes da multiplicação usada na alocação.
4. **RSS retido após sucesso não é, por si só, leak:** em `resize` com quantização, parte da memória de linhas decodificadas pode permanecer residente no heap depois de ser logicamente liberada. `mallinfo2`, reutilização em segunda requisição e `malloc_trim()` confirmam que essa memória é majoritariamente livre/reutilizável. Experimentos no harness isolaram a conversão para palette como condição necessária para a retenção estudada. End-to-end e no harness, a retenção tem dois componentes distintos: allocations persistentes de primeiro uso da libimagequant/Rayon, independentes do tcache, e chunks livres retidos no tcache em posições altas do heap. A fronteira exata 1032/1033 bytes do small tcache default e a reintrodução da retenção ao elevar `tcache_max` validaram a dependência da classe de tamanho/elegibilidade. Um experimento ordinal de prefill com geometria fixa validou a interação entre ocupação do tcache, ordem de free e posição das linhas: linhas palette podem atuar como pins, mas transientes da libimagequant com o mesmo tamanho também podem ocupar slots primeiro e reter heap. Portanto a evidência não identifica as linhas palette como únicos chunks responsáveis no nginx. Separadamente, a primeira quantização inicializa threads da libimagequant/Rayon e arenas glibc que aumentam muito `VmSize`; isso é reserva de espaço de endereçamento virtual relevante sob `RLIMIT_AS`, não consumo equivalente de RSS.

**Classificação:** há um problema confirmado de correção/semântica no parser de dimensões do nginx e um risco operacional confirmado de amplificação de recursos. **Não há vulnerabilidade de corrupção de memória confirmada** nesta investigação. A classificação como CVE ou vulnerabilidade de DoS depende do modelo de ameaça adotado pelo upstream: o consumo é grande, mas decorre principalmente de PNGs válidos com dimensões grandes e da ausência de limite de pixels/memória decodificada.

## Ambiente

- nginx: `1.31.11`, commit local `e76b674`, build plain sem sanitizers
- libgd: `libgd3`/`libgd-dev 2.3.3-14 amd64`
- libpng: `libpng16-16t64 1.6.59-1 amd64`
- zlib: `1:1.3.dfsg+really1.3.2-3 amd64`
- libimagequant: `4.4.1-1+b1`
- glibc: `2.43-7`
- kernel: `6.19.11+kali-amd64`
- endpoint de teste: `image_filter resize 128 128`, `image_filter rotate 90`, ambos com `image_filter_buffer 8m` salvo indicação contrária
- binário nginx vinculado a `/usr/lib/x86_64-linux-gnu/libgd.so.3`

A fonte Debian/Kali exata `libgd2_2.3.3-14` foi baixada e inspecionada. Os patches Debian presentes não alteram o decoder PNG; o patch CVE da revisão `-14` é específico de GIF/LZW.

## 1. Truncamento de dimensões PNG no parser preliminar do nginx

Em `ngx_http_image_size()`:

```c
width = p[18] * 256 + p[19];
height = p[22] * 256 + p[23];
```

O formato PNG armazena width e height em 32 bits big-endian. O nginx usa apenas os dois bytes inferiores de cada dimensão.

### Evidência end-to-end

| dimensões reais | dimensões reportadas por `size` | comportamento em `resize 128 128` |
|---|---:|---|
| 65536×64 | 0×64 | resposta idêntica à original |
| 65600×64 | 64×64 | resposta idêntica à original |
| 65664×64 | 128×64 | resposta idêntica à original |
| 65665×64 | 129×64 | transformada para 128×1 |
| 64×65536 | 64×0 | resposta idêntica à original |
| 64×65600 | 64×64 | resposta idêntica à original |
| 64×65664 | 64×128 | resposta idêntica à original |
| 64×65665 | 64×129 | transformada para 1×128 |

Interpretação:

- quando os 16 bits inferiores são menores ou iguais ao limite configurado e não há rotação/força, `ngx_http_image_process()` escolhe `ngx_http_image_asis()`;
- quando um valor truncado excede o limite, o nginx decodifica e transforma usando as dimensões reais obtidas pela libgd;
- portanto, o truncamento pode contornar a expectativa operacional de que `resize` sempre transforme imagens grandes.

Esse é um **bug de correção confirmado**. Seu impacto de segurança é dependente de deployment: ele não é, por si só, corrupção de memória nem prova de vulnerabilidade.

## 2. Amplificação de memória medida

### Metodologia

- cada caso executou em um processo nginx recém-iniciado;
- o pico foi medido por `VmHWM` em `/proc/<pid>/status`;
- os seeds são PNGs válidos de pixels zero/scanlines uniformes gerados por `tools/gen_png_dimension_cases.py`;
- `VmHWM` mede pico de RSS, não somente memória logicamente viva. Retenção temporária pelo alocador e layout de heap podem influenciar o valor;
- os testes foram sequenciais, com um worker, sem concorrência.

### `resize 128 128` com PNG RGB 8-bit

| seed | input | delta RSS pico | razão memória/input | tempo |
|---|---:|---:|---:|---:|
| 1024×1024 | 3.129 B | 7.528 KiB | 2.464× | 0,022 s |
| 8192×8192 | 195.759 B | 459.404 KiB | 2.403× | 1,431 s |
| 8192×16384 | 391.451 B | 918.768 KiB | 2.403× | 3,382 s |

O modelo de memória durante decode é aproximadamente:

- imagem GD truecolor: 4 bytes/pixel;
- buffer PNG expandido `image_data`: 3 bytes/pixel;
- total lógico: cerca de 7 bytes/pixel.

As medições confirmam esse modelo: `918.768 KiB` para 134.217.728 pixels equivale a aproximadamente 7,01 bytes/pixel.

### `resize 128 128` com PNG grayscale 1-bit

| seed | input | delta RSS pico | razão memória/input | tempo |
|---|---:|---:|---:|---:|
| 1024×1024 | 207 B | 2.584 KiB | 12.783× | 0,018 s |
| 8192×8192 | 8.229 B | 131.672 KiB | 16.385× | 1,021 s |
| 8192×16384 | 16.390 B | 262.952 KiB | 16.428× | 2,046 s |
| 16384×32768 | 65.327 B | 1.049.888 KiB | 16.457× | 8,622 s |

O modelo de memória durante decode é aproximadamente:

- imagem GD palettizada/grayscale: 1 byte/pixel;
- buffer PNG expandido por `png_set_packing()`: 1 byte/pixel;
- total lógico: cerca de 2 bytes/pixel.

A medição de 1.049.888 KiB para 536.870.912 pixels equivale a aproximadamente 2,003 bytes/pixel.

### `rotate 90`

| seed | input | delta RSS pico | razão memória/input | tempo |
|---|---:|---:|---:|---:|
| RGB 8192×8192 | 195.759 B | 525.184 KiB | 2.747× | 6,105 s |
| grayscale 8192×16384 | 16.390 B | 919.256 KiB | 57.432× | 11,498 s |

Interpretação confirmada por instrumentação do harness com `GD_PHASE_RSS=1` e pela inspeção de `gd_png.c`:

- em RGB, o pico observado foi aproximadamente **8 bytes/pixel**. Durante a rotação, a imagem truecolor de origem (4 bytes/pixel) e a imagem truecolor de destino (4 bytes/pixel) coexistem. Esse pico supera o pico de decode RGB (~7 bytes/pixel);
- em grayscale sem transparência, a rotação produz destino **truecolor**. Durante a rotação coexistem a origem palettizada/grayscale (~1 byte/pixel) e o destino truecolor (~4 bytes/pixel), totalizando cerca de 5 bytes/pixel. O harness confirmou `hwm_kb=665136` nessa fase para o caso medido;
- o pico final de aproximadamente **7 bytes/pixel** ocorre no **encoder PNG**. Para imagens truecolor com `saveAlphaFlag` desligado — como o destino de rotação criado pelo nginx — `_gdImagePngCtxEx()` aluga uma linha RGB separada para cada linha antes de chamar `png_write_image()`, criando uma cópia completa de 3 bytes/pixel que coexiste com a imagem truecolor de 4 bytes/pixel. Se `saveAlphaFlag` estiver ligado, a cópia é RGBA de 4 bytes/pixel; esse não foi o caminho medido. O harness confirmou salto para `hwm_kb=927928` na fase de encode;
- portanto, o pico de grayscale em `rotate` não é evidência de leak nem depende primariamente de retenção do alocador: é o resultado estrutural de `4 bytes/pixel` da imagem truecolor final + `3 bytes/pixel` da cópia temporária RGB do encoder;
- a saída grayscale rotacionada foi PNG RGB de 16384×8192, confirmando conversão/expansão para truecolor no caminho de transformação.

### Projeções máximas, sem execução irrestrita

Para grayscale 1-bit, o seed quase máximo medido `32768×65535` contém 2.147.450.880 pixels, pouco abaixo de `INT_MAX`, e ocupa apenas **261.039 bytes**. O pico lógico estimado apenas no decode é cerca de **4 GiB**. Esse input cabe inclusive no `image_filter_buffer` default de 1 MiB. Sob os limites de 1.000.000 px por eixo e `width×height <= INT_MAX`, o máximo inteiro exato seria `2317×926838 = INT_MAX-1` pixels, mas esse caso não foi medido; a diferença para o seed medido é inferior a 0,002% dos pixels e não altera as projeções aproximadas.

Para RGB 8-bit, o decoder rejeita `rowbytes*height > INT_MAX`. Como `rowbytes ≈ 3×width`, o máximo teórico de pixels decodificados com sucesso é aproximadamente:

```text
floor(INT_MAX / 3) = 715.827.882 pixels
```

Esse máximo aritmético continua compatível com o limite de 1.000.000 px por eixo da libpng instalada: `906×790.097 = 715.827.882` pixels, e `3×906×790.097 = INT_MAX-1`. Trata-se apenas de uma prova de alcançabilidade dimensional da cota, não de um caso executado.

Nesse ponto:

- imagem GD truecolor: cerca de 4×pixels;
- buffer PNG: cerca de 3×pixels;
- pico lógico total: cerca de 7×pixels ≈ **4,67 GiB**.

A compressão deflate de scanlines uniformes tem razão máxima da ordem de 1000:1. Para conteúdo uniforme, um input RGB próximo desse máximo tenderia a ficar na casa de **2 MiB comprimidos**. Portanto, esse máximo RGB cabe no `image_filter_buffer 8m` usado nos testes, mas não no default de 1 MiB. O caso grayscale quase máximo medido é mais importante para o default porque seu input medido é de apenas 261.039 bytes (cerca de 255 KiB).

Para rotação grayscale sem transparência, o pico estrutural máximo não ocorre no decode nem na rotação, mas no encode PNG:

```text
imagem truecolor final:       4 bytes/pixel
cópia RGB completa do encoder: 3 bytes/pixel
total:                         7 bytes/pixel
```

Assim, um PNG grayscale 1-bit próximo de `INT_MAX` pixels pode projetar aproximadamente **14 GiB** no caminho `rotate` + encode PNG. No caso quase máximo medido, o input comprimido tinha apenas **261.039 bytes (cerca de 255 KiB)**. Essa projeção usa o modelo observado no caso moderado; fatores de alocador, formato exato, alpha e compressão de saída podem alterar o resultado. Nenhum teste irrestrito foi executado próximo do máximo porque excederia a memória segura da máquina.

Há também um custo de CPU relevante antes desse pico final. No caminho usado pelo nginx mesmo para rotação de 90°, `gdImageCopyRotated()` itera sobre um quadrado de lado aproximadamente `2×sqrt(srcWidth²+srcHeight²)`, ou cerca de `4×(srcWidth²+srcHeight²)` posições. Para 8192×16384 isso corresponde a cerca de 10× o número de pixels; o caso medido levou 11,498 s no total. Essa complexidade explica a amplificação de CPU nesse caso moderado, mas não extrapolamos o custo de CPU para dimensões próximas do máximo. Em particular, a implementação examinada calcula `srcWidth * srcWidth + srcHeight * srcHeight` em `int` antes da conversão para `double`; para dimensões grandes essa aritmética signed pode exceder `INT_MAX`, o que em C é comportamento indefinido. Isso reforça que o comportamento exato de CPU/saída próximo do máximo não foi estabelecido nesta investigação. A projeção de memória máxima em `rotate` pressupõe que a requisição alcance o encode e sobreviva ao custo de CPU e a eventuais timeouts do deployment.

Em RGB, a rotação tem pico estrutural de 8 bytes/pixel porque origem e destino truecolor coexistem; como o decoder rejeita `rowbytes*height > INT_MAX`, o máximo teórico para RGB 8-bit é aproximadamente `8×floor(INT_MAX/3)` bytes, ou **5,33 GiB**, antes de considerar limites adicionais de largura/altura e overhead.

## 3. Falha sob limite de memória e liberação

### Caso grayscale quase máximo sob `RLIMIT_AS=768 MiB`

Seed: `png_gray1_32768x65535.png`, 261.039 bytes.

End-to-end:

```text
HTTP 415
baseline_hwm_kb=10040
peak_hwm_kb=645220
delta_hwm_kb=635180
tempo=0.401s
erro: gd-png error: cannot allocate gdImage struct
erro nginx: gdImageCreateFromPngPtr() failed
```

O harness reproduziu falha semelhante:

```text
rc=3
maxrss≈629,8 MiB
result=decode_failed
erro: cannot allocate gdImage struct
```

### Sobrevivência do worker

Sequência end-to-end sob `RLIMIT_AS=768 MiB`:

1. controle pequeno: HTTP 200;
2. imagem quase máxima: HTTP 415 por falha de alocação;
3. worker permaneceu vivo;
4. controle pequeno seguinte: HTTP 200.

RSS aproximado:

```text
antes da imagem grande: 12.492 KiB
após falha da imagem grande: 13.000 KiB
após controle posterior: 13.264 KiB
```

### Falhas nas fases de rotação e encode

Dois testes adicionais usaram `png_gray1_8192x16384.png` no endpoint `rotate` com limites escolhidos para falhar em fases distintas.

Com `RLIMIT_AS=450 MiB` (`471859200` bytes), a imagem foi decodificada, mas a criação da imagem truecolor de destino falhou:

```text
large_alloc_failure http=415 hwm_kb=346488 rss_kb=10792 alive=yes
control_after http=200 rss_kb=10632 alive=yes
log: gdImageCreateTrueColor() failed
```

Com `RLIMIT_AS=800 MiB` (`838860800` bytes), a rotação foi concluída, mas a cópia completa de linhas RGB do encoder PNG falhou:

```text
large_alloc_failure http=415 hwm_kb=788728 rss_kb=10676 alive=yes
control_after http=200 rss_kb=10644 alive=yes
log: gd-png error: unable to allocate rows
log: gdImagePngPtr() failed
```

Em ambos os casos o worker permaneceu vivo, o RSS corrente retornou aproximadamente ao baseline e um controle posterior retornou HTTP 200. Isso confirma tratamento graceful desses dois caminhos de falha, sem generalizar para todos os caminhos de libgd/nginx.

### Liberação, retenção reutilizável e ordem de alocação após sucesso

Os resultados dependem da ordem de alocação e do layout do heap. Eles não devem ser resumidos como "sempre libera" nem como "leak". Também é necessário separar três contextos que tiveram resultados diferentes:

- **nginx end-to-end:** evidência mais relevante operacionalmente;
- **harness libgd sequencial:** usado para isolar quantização e ordem de chamadas, sem pool/nginx;
- **modelos e traces de malloc:** usados apenas para testar mecanismos ou gerar hipóteses diagnósticas.

#### Comportamento end-to-end e reutilização

Quando um controle grayscale pequeno inicializou a quantização antes do caso `png_gray1_16384x32768.png`, o RSS corrente no nginx retornou quase ao baseline apesar do pico acima de 1 GiB:

```text
large_success_immediate http=200 hwm_kb=1060604 rss_kb=12432 vmsize_kb=582512 threads=9
large_success_after_2s  http=200 hwm_kb=1060604 rss_kb=12432
```

Quando a mesma imagem grande foi a primeira quantização grayscale do processo — ou foi precedida apenas por controle RGB — o RSS corrente permaneceu alto depois do sucesso:

```text
after_first_large  hwm_kb=1059972 rss_kb=536608 vmsize_kb=1106780 threads=9
after_second_large hwm_kb=1060844 rss_kb=536744 vmsize_kb=1106956 threads=9
hwm_delta_segunda_requisicao_kb=872
```

O heap `[heap]` ficou com cerca de 525–526 mil KiB (aproximadamente 513–514 MiB) nesses casos. A segunda requisição equivalente aumentou `VmHWM` em apenas cerca de 872 KiB e o RSS em cerca de 136 KiB. Isso é evidência direta de reutilização da memória retida pelo alocador, não de crescimento linear ou leak a cada requisição.

Para `png_gray1_8192x8192.png`, as repetições end-to-end mostraram dependência tanto da primeira quantização quanto do tcache:

```text
controle RGB -> grayscale grande, tcache_count=0:
rss_kb=77240–77360 em três execuções

controle grayscale -> grayscale grande, default:
rss_kb=77352

controle grayscale -> grayscale grande, tcache_count=0:
rss_kb=12652–12724 em três execuções
```

O controle RGB não inicializa a quantização; portanto a imagem grayscale grande é a primeira quantização e cria pins persistentes de primeiro uso. O controle grayscale pré-inicializa essas estruturas antes das linhas grandes. Nesse segundo caso, desabilitar o tcache eliminou a maior parte da retenção recorrente.

#### Evidência de que o RSS retido está logicamente livre

O harness sequencial `harness/gd_memory_sequence.c` reproduziu a retenção sem nginx. Após grayscale 8192×8192:

```text
rss_kb=75932 heap_size_kb=66100 heap_rss_kb=65908
mallinfo uordblks=186496 bytes fordblks=68581248 bytes
```

`uordblks` é a memória em uso e `fordblks` a memória livre dentro do alocador. Ou seja, quase toda a região retida já estava logicamente livre. Uma chamada explícita de diagnóstico a `malloc_trim(0)` reduziu o RSS de 75.932 KiB para 10.116 KiB:

```text
malloc_trim=1
rss_kb=10116 heap_size_kb=65976 heap_rss_kb=88
```

O tamanho virtual do heap permaneceu grande mesmo após o trim, enquanto seu RSS caiu quase a zero. Na glibc 2.43, `malloc_trim()` também percorre chunks livres em bins e pode desfazer páginas com `MADV_DONTNEED`; portanto essa redução não exige desfazer todo o intervalo virtual do heap nem prova ausência de pequenos pins em tcache. Ela demonstra operacionalmente que a maior parte das páginas residentes retidas estava livre e recuperável. Para o caso 16384×32768 no harness, `malloc_trim(0)` reduziu o RSS de cerca de 535 mil KiB para menos de 10 mil KiB, com `[heap]` virtual ainda em torno de 525 mil KiB.

#### A conversão para palette é necessária, mas não suficiente isoladamente

O harness isolou a etapa `gdImageTrueColorToPalette()` com controles `GD_SKIP_QUANTIZE` e `GD_FORCE_QUANTIZE`. Em três repetições:

```text
grayscale 8192×8192, quantização normal:
VmRSS≈75.908–75.948 KiB; heap RSS≈64,4 MiB; threads=9

grayscale 8192×8192, GD_SKIP_QUANTIZE=1:
VmRSS≈9.344–9.496 KiB; heap RSS≈168 KiB; threads=1

RGB 8192×8192, sem quantização:
VmRSS≈9.420 KiB; threads=1

RGB 8192×8192, GD_FORCE_QUANTIZE=1:
VmRSS≈272.564–272.576 KiB; heap RSS≈256,4 MiB; threads=9
```

Assim, no harness, remover a conversão eliminou a retenção mesmo após o decode grayscale completo, enquanto adicionar a conversão a RGB produziu retenção proporcional às linhas truecolor maiores. Isso é evidência causal de que a retenção estudada está associada ao caminho de quantização/conversão, não simplesmente ao decode grayscale ou ao formato palette da entrada.

#### Primeiro uso versus retenção recorrente

O harness separou primeiro uso de quantização pré-inicializada:

```text
primeira quantização grayscale grande:
default:          VmRSS≈75.996 KiB
tcache_count=0:   VmRSS≈76.000 KiB
tcache_max=120:   VmRSS≈75.904 KiB

controle grayscale pequeno, depois grayscale grande:
default:          VmRSS≈76.280 KiB
tcache_count=0:   VmRSS≈11.676 KiB
tcache_max=120:   VmRSS≈11.392 KiB
```

Interpretação validada:

- **primeiro uso:** allocations persistentes criadas durante a inicialização da libimagequant/Rayon podem ficar depois das linhas decodificadas. Como permanecem vivas, desabilitar tcache não as remove e a retenção permanece;
- **quantização já inicializada:** essas estruturas persistentes já foram criadas antes das linhas grandes. A retenção recorrente restante depende de chunks cacheáveis da classe de largura serem elegíveis ao tcache quando forem destruídos; desabilitar tcache ou reduzir `tcache_max` elimina a maior parte dela. Essa dependência de classe não significa que somente as linhas palette sejam os pins: transientes da libimagequant podem compartilhar a mesma classe e ocupar slots antes delas.

Essa separação também foi reproduzida end-to-end no nginx: controle RGB seguido de grayscale grande manteve RSS alto mesmo com `tcache_count=0`, enquanto controle grayscale seguido de grayscale grande ficou perto do baseline com o mesmo tunável.

Um controle adicional fortaleceu essa separação. Em primeira quantização com largura de saída 1033 — cujas linhas palette não são cacheáveis no small tcache default — a retenção permaneceu alta mesmo com tcache desabilitado ou limitado:

```text
primeiro uso, resize 1033, default:        VmRSS≈81.184–81.200 KiB
primeiro uso, resize 1033, tcache_count=0: VmRSS≈81.164–81.196 KiB
primeiro uso, resize 1033, tcache_max=120: VmRSS≈81.068–81.168 KiB
```

Portanto, a retenção de primeiro uso não depende da cacheabilidade das linhas palette. Ela é consistente com allocations persistentes de inicialização da libimagequant/Rayon posicionadas depois das linhas grandes; o símbolo exato dessas allocations persistentes ainda não foi identificado. Já a retenção recorrente após pré-inicialização depende, no harness, de chunks cacheáveis da classe de largura ocuparem posições altas do heap; a fronteira de largura end-to-end é consistente com esse mecanismo, mas não identifica os chunks no nginx.

#### Classe das linhas palette, transientes e pins recorrentes

A ordem de alocação na libgd explica por que chunks da classe das linhas palette estão em posição favorável para virarem pins. No caminho in-place de `gdImageTrueColorToPaletteBody()`:

1. o decode já alocou as linhas da imagem grayscale de entrada;
2. o resize aloca as linhas truecolor de destino depois delas;
3. a conversão in-place aloca uma linha palette de `sx` bytes por linha de saída antes de invocar a libimagequant;
4. após a quantização bem-sucedida, a conversão libera as linhas truecolor de destino;
5. somente depois o código de resize destrói a imagem de origem e libera as linhas decodificadas;
6. sharpen/encode executam e o `gdImageDestroy(dst)` final libera as linhas palette.

Assim, as linhas palette estão vivas enquanto as linhas-fonte são liberadas. Além disso, transientes da libimagequant podem ter exatamente a largura de saída ou outro tamanho que normalize para a mesma classe e ser liberados antes das linhas palette. Se esses chunks forem grandes demais para o tcache, seus frees podem coalescer com buracos vizinhos e permitir devolução/trim. Se forem elegíveis, os primeiros chunks liberados ocupam slots do tcache e não coalescem. Chunks cacheados em posições altas podem impedir trim/devolução mesmo que a maior parte da memória vizinha esteja logicamente livre. A identidade exata desses chunks depende da ordem de free, da capacidade restante do bin e do layout do heap.

A fronteira prática do small tcache default validou essa dependência de classe no harness pré-inicializado. Como as linhas palette e alguns transientes relevantes têm tamanhos que acompanham a largura de saída:

```text
largura 1032, default: VmRSS≈81.368–81.432 KiB; heap RSS≈69,7 MiB
largura 1033, default: VmRSS≈16.556–16.564 KiB; heap RSS≈6,3 MiB
largura 1536, default: VmRSS≈16.496–16.544 KiB
largura 2048, default: VmRSS≈16.468–16.572 KiB
```

A transição 1032/1033 é reproduzível e coincide com o limite small default. Além disso, elevar `glibc.malloc.tcache_max` reintroduziu a retenção precisamente quando o limite passou a cobrir a largura da linha:

```text
largura 1033, tcache_max=1032: sem retenção
largura 1033, tcache_max=1200: VmRSS≈81.340–81.532 KiB

largura 1536, tcache_max=1200: sem retenção
largura 1536, tcache_max=1536: VmRSS≈91.960–92.084 KiB

largura 2048, tcache_max=1536: sem retenção
largura 2048, tcache_max=2048: VmRSS≈97.500–97.516 KiB

largura 4096, tcache_max=2048: sem retenção
largura 4096, tcache_max=4096: VmRSS≈161.732–162.632 KiB
```

Esses resultados são uma validação causal forte de que chunks da classe de largura precisam ser elegíveis ao tcache para a retenção recorrente no harness: mudar a elegibilidade dessa classe liga e desliga a retenção, inclusive reintroduzindo-a em larguras grandes quando large tcache é habilitado. Por si só, porém, a fronteira de largura não distingue linhas palette de transientes da libimagequant que compartilham a mesma classe de tamanho.

O mesmo mecanismo foi reproduzido end-to-end no nginx em duas repetições por caso, usando controle grayscale 2048×2048 para pré-inicializar a quantização e `png_gray1_8192x8192.png` como imagem grande:

```text
resize 1032×1032, default:
VmRSS≈98.848–98.988 KiB após a imagem grande

resize 1033×1033, default:
VmRSS≈20.828–20.848 KiB após a imagem grande

resize 1033×1033, tcache_max=1200:
VmRSS≈98.976–99.016 KiB após a imagem grande
```

A diferença entre o baseline end-to-end e o harness é esperada porque nginx, pool e controle têm layouts diferentes; a fronteira e a reintrodução são consistentes nos dois contextos.

Para resize 128×128, a linha palette tem 128 bytes. Como os chunks são arredondados por classe, `tcache_max=120` exclui essa classe, enquanto `tcache_max=121` a inclui. O modelo isolado confirmou que `max=121` cobre requisições de usuário de 121–136 bytes nessa arquitetura. Isso explica a fronteira estreita observada antes:

```text
harness preinit, resize 128:
tcache_max=120: VmRSS≈11.232–11.420 KiB
tcache_max=121: VmRSS≈76.180–76.212 KiB

nginx preinit, resize 128:
tcache_max=120: VmRSS≈12.728–12.772 KiB
tcache_max=121: VmRSS≈77.308–77.388 KiB
```

Um teste inicial de largura sugeriu que as linhas palette não fossem necessárias, mas estava invalidado porque o harness ainda não tinha sido recompilado com os controles `GD_RESIZE_MAXW/H`; todas as larguras produziam o mesmo pico. Os artefatos corretos são `quantize-width-boundary-valid.txt` e `quantize-large-tcache-reintroduction.txt`. Esse teste demonstra dependência da classe de largura, mas não identifica qual allocation dentro dela é causal. Em particular, ele **não** descarta transientes da libimagequant com tamanho exatamente igual à largura ou com o mesmo tamanho normalizado das linhas; traces posteriores mostraram que esses transientes existem e podem ocupar slots antes das linhas.

Por fim, pular sharpen e/ou encode no harness não alterou materialmente a retenção em resize 128 nem a fronteira de `tcache_max`; portanto allocations tardios de sharpen/libpng não são necessários para o efeito recorrente principal.

#### Modelo isolado e comportamento da glibc 2.43

O host usa glibc `2.43-7`. A fonte upstream release-2.43 examinada foi o snapshot `f762ccf84f122d1354f103a151cba8bde797d521`. Nela, a infraestrutura de fastbins foi removida. A lista `dl-tunables.list` ainda contém o nome `glibc.malloc.mxfast` para compatibilidade, mas `arena.c` não consome esse tunável na inicialização do malloc e `mallopt(M_MXFAST)` retorna sucesso sem alterar estado efetivo. Essa interpretação é consistente com o teste empírico local: no modelo de pin, `mxfast=0` produziu o mesmo RSS retido que o default, enquanto `tcache_count=0` eliminou a retenção. Por isso, explicações baseadas em fastbin ou no valor efetivo de `mxfast` não se aplicam a este host.

A semântica relevante da fonte upstream 2.43 é:

- há 64 small tcache bins e 12 large tcache bins; quando a estrutura real é inicializada, `tcache_init()` atribui `mp_.tcache_count` a `num_slots` em **todos** os bins, sendo 16 o default por thread. Antes dessa inicialização lazy, a estrutura dummy tem `num_slots` zero, mas o primeiro free elegível não é simplesmente descartado: `free()` chama `tcache_init()` e tenta novamente, podendo inserir o chunk. Caminhos internos de allocation por smallbin/unsorted também podem inicializar o tcache. Assim, depois de inicializado, um large bin não tem capacidade estrutural zero; sua exclusão no default vem de `tcache_max_bytes`, não da ausência permanente de slots;
- no x86-64 examinado, o maior small chunk default tem 1040 bytes e `tcache_max_bytes` default é 1041; requisições de 1032 bytes normalizam para 1040 e requisições de 1033/1048 normalizam para 1056;
- `free()` usa o tamanho do chunk, não o tamanho pedido pelo usuário, e exige `chunk_size < mp_.tcache_max_bytes`;
- o tunável `glibc.malloc.tcache_max` é informado como tamanho de usuário, normalizado para `nb=request2size(value)`, e armazenado como `tcache_max_bytes=nb+1`; por isso `tcache_max=120` normaliza para chunk 128 e exclui chunks de 144 bytes, enquanto `tcache_max=121` normaliza para 144 e os inclui. Se o índice resultante for small, o setter também reduz `mp_.tcache_small_bins` para `tc_idx+1`, afetando o prefill interno small; isso não altera o teste direto de elegibilidade por chunk size. Na geometria width-1033, `tcache_max=1200` normaliza para chunk 1216 e `tcache_max_bytes=1217`;
- `malloc()` e `calloc()` consultam o tcache antes do caminho geral do arena. A inserção e a remoção diretas em small tcache bins são LIFO, mas isso não é uma ordem global estrita de reutilização do alocador: prefill interno a partir de smallbins/unsorted pode transferir grupos de chunks em ordem determinada por essas estruturas. Large tcache bins são mantidos ordenados por chunk size, com inserção antes de entradas iguais, mas a recuperação exige igualdade exata de tamanho; entradas vizinhas de outros tamanhos no mesmo bin não satisfazem a allocation. `calloc()` pode, portanto, reutilizar linhas palette cacheadas e zera o conteúdo antes de devolvê-las;
- large bins são indexados por faixas logarítmicas de tamanho. Na geometria examinada, chunks de 1056 e 1088 bytes caem no mesmo large bin e compartilham os mesmos 16 slots, embora não sejam intercambiáveis na recuperação. Chunks de 1248/1536 bytes também caem nesse índice logarítmico, mas bypassam o tcache nessa configuração porque seu chunk size não é menor que `tcache_max_bytes=1217`;
- tcache é por thread e pode ser inicializado lazily. Ao sair, uma thread devolve suas entradas ao arena para coalescing;
- na fonte 2.43 examinada, o preenchimento interno invisível é limitado a classes small (`tc_idx < mp_.tcache_small_bins`): ao atender uma smallbin allocation, chunks adicionais do mesmo smallbin podem ser transferidos ao tcache; ao varrer o unsorted bin, exact fits da classe pedida também podem ser cacheados antes de um deles ser devolvido. Large chunks não recebem esse prefill automático por esses caminhos. Mesmo assim, um trace de `malloc/free` não reconstrói sozinho toda a ocupação do tcache, porque não observa esse prefill small nem todo o estado interno do alocador;
- a release 2.43 inspecionada não contém mecanismo de retirement de large tcache bins; essa análise não deve importar semântica de fontes posteriormente modificadas.

Um modelo mínimo em `harness/malloc_order_model.c` validou o mecanismo geral:

- linhas grandes são muitas allocations contíguas no heap;
- uma pequena allocation posterior viva impede devolução/trim do topo;
- uma pequena allocation posterior liberada pode continuar impedindo coalescing porque o chunk fica no tcache;
- pins de 64–1024 bytes mantiveram cerca de 64 MiB residentes no modelo; pins de 2048/4096 bytes permitiram liberação com os defaults;
- com `glibc.malloc.tcache_count=0`, o pin pequeno liberado não impediu a devolução.

A matriz `tcache_max`/pin confirmou a fronteira prática de elegibilidade: `max=120` excluiu pins de requisição 121–136 bytes, enquanto `max=121` os incluiu; requisições 137 bytes ou maiores ficaram fora dessa classe. Esse modelo valida o mecanismo de pinning e o arredondamento por classe, mas não reproduz sozinho a sequência completa da libgd/nginx.

Um experimento inicial de prefill sem neutralizar transientes foi inconclusivo. A versão causal posterior alocou sempre 18 chunks de controle antes da imagem grande, segurou-os durante todo o processamento e variou apenas quantos eram liberados logo após a quantização; o restante foi liberado depois da destruição da imagem. Assim, a geometria de allocation até esse ponto era constante. A variável intencional era quantos chunks baixos de prefill eram inseridos no tcache antes da destruição das linhas, sujeito à capacidade restante do bin; chunks vivos e chunks cacheados ambos impedem coalescing local, mas somente os cacheados ocupam slots. Os transientes `malloc` observados na classe foram deslocados seletivamente para fora dessa classe; nos traces inspecionados, não apareceram outros tamanhos de `malloc` que normalizassem para a mesma chunk.

O resultado reproduziu fronteiras ordinais exatas:

```text
largura 512, malloc(512) deslocado:
prefixos 0–7 liberados após quantização: VmRSS≈77.240–77.420 KiB
prefixos 8–16:                            VmRSS≈13.292–13.480 KiB

largura 1033, malloc(1033,1048) deslocado, tcache_max=1200:
prefixos 0–4: VmRSS≈81.476–81.640 KiB
prefixos 5–16: VmRSS≈16.540–16.684 KiB
```

As posições das linhas foram observadas em traces com a mesma geometria fixa de allocation, 18 chunks de prefill e os mesmos shifts, mas sem liberar prefill após a quantização (`prefixo 0`). Isso é suficiente para observar as posições porque as linhas palette são alocadas no início da conversão para palette e já existem quando `gdImageTrueColorToPalette()` retorna; o prefixo de prefill é liberado somente depois desse retorno e, portanto, não pode alterar retroativamente essas posições. Nas regiões altas contíguas, a distância entre linhas adjacentes foi 528 bytes em largura 512 e 1056 bytes em largura 1033, corroborando que essas linhas tinham chunk físico igual ao tamanho normalizado inferido. Em largura 512, após aplicar os shifts aos tamanhos reais alocados, não houve nenhum free direto elegível na classe de 528 bytes antes das linhas; contudo, como o small tcache pode receber prefill interno invisível de smallbins/unsorted, a ocupação inicial zero é uma inferência sustentada pela fronteira ordinal reproduzível, não uma observação direta do trace. Em largura 1033 a inferência é mais direta: large chunks não recebem esse prefill interno pelo caminho examinado, e dois chunks `libpng` de 1088 bytes foram liberados antes das linhas sem que nenhuma allocation posterior de mesmo tamanho normalizado os consumisse. A ocupação adicional em prefixos maiores é controlada pelo número de chunks de prefill liberados antes das linhas, até a saturação dos slots restantes. Os traces instrumentados perturbam o heap, portanto essa correspondência é diagnóstica; a validação independente vem da fronteira reproduzível de RSS nas execuções sem tracer:

- **largura 512:** as oito primeiras linhas liberadas estão em posições baixas do heap e a nona inicia a região alta contígua. Com o transiente deslocado, capacidade 16 e ocupação baseline inferida como zero, prefixo 7 ainda deixa 9 slots para linhas, admitindo a nona linha alta; prefixo 8 deixa apenas 8 slots, fazendo todas as linhas altas bypassarem o tcache;
- **largura 1033:** dois chunks de `libpng` normalizados para 1088 bytes são a explicação observada no trace para uma ocupação baseline de 2 no mesmo large bin dos chunks de 1056 bytes. As nove primeiras linhas ficam baixas e a décima fica alta. Prefixo 4 mais uma ocupação baseline de 2 deixa 10 slots para linhas, admitindo a décima linha alta; prefixo 5 deixa apenas 9 slots, fazendo as linhas altas bypassarem o bin.

Uma instrumentação opcional do harness (`GD_ALLOC_SIZE_DEBUG=1`) confirmou a premissa de tamanho físico nessa geometria diagnóstica: os 18 chunks de prefill e as primeiras 16 linhas palette da imagem grande tiveram `malloc_usable_size()` de 520 bytes em largura 512 e 1048 bytes em largura 1033. Nessas condições x86-64/glibc, isso corresponde aos chunks físicos de 528 e 1056 bytes esperados. O artefato `prefill-row-usable-validation.txt` cobre todos os chunks de prefill e todas as linhas relevantes até depois das fronteiras ordinais 9 e 10.

A algebra ordinal abaixo é uma inversão de modelo dentro da geometria controlada, não uma prova formal a partir de RSS. Suas premissas são: a primeira linha alta atua como pin que impede a devolução da região alta; RSS alto indica admissão dessa linha no cache e RSS baixo indica bypass; e a ocupação/cacheabilidade observadas são estáveis entre repetições. Seja `x` a ocupação efetiva baseline do bin imediatamente antes da sequência de frees das linhas quando nenhum prefill é liberado. Como a geometria de allocation é fixa e apenas o prefixo varia, `x` é tratado como independente do prefixo. O prefixo `p` adiciona `p` entradas da classe correta antes das linhas, então restam `16-x-p` slots para linhas enquanto o bin não satura. Em largura 512, a nona linha é a primeira alta; sob essas premissas, RSS alto no prefixo 7 implica `16-x-7 >= 9`, logo `x=0`. Em largura 1033, a décima linha é a primeira alta; RSS alto no prefixo 4 implica `x<=2`, enquanto RSS baixo no prefixo 5 implica `16-x-5 < 10`, logo `x>=2`. Portanto o modelo inferi `x=2`; esse valor líquido é consistente com os dois chunks `libpng` observados no trace, mas a identidade exata desses ocupantes permanece uma inferência do harness, não uma prova aplicável ao nginx.

A destruição da imagem-fonte ocorre entre a liberação do prefill e a destruição das linhas de destino, portanto foi necessário verificar se ela introduzia frees ou consumo na mesma classe. Nos traces de geometria fixa, após aplicar os shifts e agrupar por tamanho normalizado, não houve nenhum free elegível não-linha nem nenhuma allocation elegível no bin entre o fim das allocations das linhas e o primeiro free de linha; esse intervalo inclui o processamento residual da quantização e a destruição da imagem-fonte. Também não houve `realloc` nesses traces. Assim, na evidência de eventos disponível, não há consumo interspersado das entradas nem inserção direta adicional antes da sequência ordinal. A ordenação LIFO das inserções diretas small ou a ordenação por tamanho large afeta a ordem de reuso futuro, mas não altera a contagem ordinal de linhas admitidas antes da saturação. Essa verificação é reproduzível por `tools/validate_ordinal_trace_intervals.py` e está registrada em `ordinal-trace-interval-validation.txt`. Ela não elimina a incerteza sobre tamanhos físicos de chunks derivados apenas de tamanhos pedidos nem sobre prefill interno small invisível ao tracer; por isso o valor de `x` em largura 512 permanece uma inferência ordinal, embora a fronteira reproduzível seja evidência causal forte no harness.

A correspondência valida, no harness, a interação entre capacidade do bin, ordem de free e posição dos chunks; ela não prova identidade de chunks fora desse ambiente controlado. Ela também é consistente com a não redução observada quando o prefill foi testado sem deslocar transientes: transientes liberados antes do prefill já podiam ocupar slots e não podiam ser expulsos, de modo que um transiente alto cacheado poderia continuar retendo parte alta do heap mesmo se as linhas passassem a bypassar o bin. Essa é uma interpretação apoiada pelos traces, não uma exclusão de outras contribuições. O experimento não prova que as linhas palette sejam os únicos pins no nginx nem preserva exatamente a geometria do nginx, porque prefill e interposers perturbam o heap.

O parser de lifetimes do trace foi validado com casos sintéticos de reutilização de endereço, `realloc` movido, `realloc` in-place, falha de `realloc` e free sem allocation correspondente; o tracer foi corrigido para não registrar `realloc` falho como free+alloc. Um simulador diagnóstico em `tools/simulate_tcache_trace.py` aproxima inserção direta e reuso observado por thread, incluindo LIFO apenas para entradas small diretamente observadas e large-bin ordenado/exato. Na glibc 2.43, o caminho interno de `realloc` movido usa `_int_malloc`/`_int_free_chunk` e contorna o fast path público de consumo/inserção direta no tcache; `_int_malloc` ainda pode alterar o tcache por prefill interno small em caminhos smallbin/unsorted, e `_int_free_chunk` não insere diretamente no tcache. O fallback de `__libc_realloc` pode alocar pelo caminho público e consumir tcache pelo fast path, mas o trace não distingue esses casos. Além disso, `realloc` in-place pode preservar um chunk físico maior que o request normalizado quando o restante de um shrink/expansão é pequeno demais para dividir; expansion in-place e split têm resultados físicos diferentes que o trace não revela. Como o interposer registra tamanhos pedidos, não tamanhos físicos de chunk, o simulador trata `realloc` apenas conservadoramente. Nos dois traces usados na correspondência ordinal não houve nenhum evento de `realloc`, portanto essa incerteza não afeta aquela inferência específica. A glibc real devolve entradas do tcache ao arena no shutdown da thread; o simulador intencionalmente não modela esse flush, nem preenchimento interno small a partir de smallbins/unsorted ou coalescing de arena. Ainda assim, o interposer não cobre todas as interfaces de alocação, pode perder eventos de inicialização antes do construtor e atribui módulos aproximadamente por return address. Por isso traces e a simulação são evidência diagnóstica, não prova causal nem representação exata do nginx.

Duas verificações end-to-end separam heap físico de reservas virtuais:

```text
MALLOC_MMAP_THRESHOLD_=4096:
large_success hwm_kb=174044 rss_kb=11484 vmsize_kb=581552

MALLOC_ARENA_MAX=1:
large_success hwm_kb=141556 rss_kb=77164 vmsize_kb=123176 threads=9
```

Com threshold de mmap de 4096 bytes, as linhas de 8192 bytes passam a ser mmaps individuais e o RSS pós-sucesso cai para perto do baseline; isso confirma que a porção retida está associada às linhas em heap. O pico aumentou, portanto isso é evidência experimental, não recomendação operacional. Com apenas uma arena, o RSS retido permaneceu praticamente igual, enquanto `VmSize` caiu de cerca de 647 mil KiB para 123 mil KiB; isso separa a retenção física do heap principal das reservas virtuais das arenas.

### Threads da libimagequant/Rayon, arenas glibc e `RLIMIT_AS`

Em `resize`, nginx cria o destino truecolor e chama `gdImageTrueColorToPalette(dst, 1, 256)` quando a origem é palettizada/grayscale. Na instalação testada, essa quantização inicializa o pool global da libimagequant/Rayon. O comportamento não foi observado em resize RGB nem em rotação grayscale pequena:

```text
resize_gray:  threads 1 -> 9, vmsize_kb 40532 -> 582768
resize_rgb:   threads 1 -> 1, vmsize_kb aproximadamente constante
rotate_gray:  threads 1 -> 1
```

No host com 8 CPUs, o pool tem 8 workers; `Threads=9` inclui a thread principal. No harness:

| `RAYON_NUM_THREADS` | threads após resize gray | `VmSize` após transformação |
|---:|---:|---:|
| 1 | 2 | 108.500 KiB |
| 2 | 3 | 176.088 KiB |
| 8 | 9 | 581.616 KiB |

A maior parte desse `VmSize` não é RSS nem stack efetivamente usada. Os mapas mostram oito regiões de aproximadamente 64 MiB associadas às arenas, cada uma com apenas cerca de 132 KiB inicialmente `rw` e o restante `PROT_NONE`. A comparação com `MALLOC_ARENA_MAX` confirma que a maior parte dessas reservas é de arenas glibc:

```text
VmSize após quantização, threads=9:
default arenas:       581.616 KiB
MALLOC_ARENA_MAX=1:    57.328 KiB
MALLOC_ARENA_MAX=2:   122.864 KiB
```

A diferença default−1 arena é exatamente 524.288 KiB = 8×64 MiB; a diferença entre 2 e 1 arenas é 65.536 KiB = 64 MiB. O restante é consistente com stacks de threads e overhead, mas a composição exata de cada mapeamento não foi provada além dessa evidência.

`RLIMIT_AS` limita espaço de endereçamento virtual, não RSS. Por isso essas reservas majoritariamente `PROT_NONE` reduzem a folga efetiva sob `RLIMIT_AS`. Comparação com `RLIMIT_AS=768 MiB` no caso grayscale quase máximo:

```text
sem controle grayscale prévio:
baseline vmsize_kb=40532
falha http=415 hwm_kb=644864

após controle grayscale pequeno:
após controle vmsize_kb=582768 threads=9
falha http=415 hwm_kb=185756
```

Assim, inicializar a quantização antes do teste reduz drasticamente a memória residente que pode ser alcançada antes da falha virtual. Isso é um artefato de medição importante: testes de pico físico sob `RLIMIT_AS` devem usar controle RGB quando não quiserem pré-inicializar a libimagequant. Também significa que, em deployments que imponham `RLIMIT_AS` baixo, a primeira quantização grayscale pode reduzir a folga de endereçamento virtual em centenas de MiB por worker sem consumir RSS proporcional.

`MALLOC_ARENA_MAX` e `RAYON_NUM_THREADS` são apenas instrumentos de diagnóstico nestes testes, não recomendações de configuração. Além disso, variáveis de ambiente comuns nem sempre permanecem disponíveis ao código executado depois da inicialização do nginx porque ele filtra o ambiente; `MALLOC_*` foi aplicado no teste porque é interpretado pelo loader/alocador durante a inicialização do processo, enquanto uma variável consultada mais tarde, como `RAYON_NUM_THREADS`, exigiria configuração específica `env` do nginx para teste controlado end-to-end.

## 4. Análise da hipótese de truncamento de `rowbytes`

Na libgd 2.3.3-14 instalada, `gd_png.c` declara:

```c
png_uint_32 width, height, rowbytes, w, h;
```

e depois executa:

```c
rowbytes = png_get_rowbytes(png_ptr, info_ptr);
if (overflow2(rowbytes, height))
    goto error;
image_data = gdMalloc(rowbytes * height);
```

Na libpng 1.6.59 instalada, `png_get_rowbytes()` retorna `size_t`. Existe, portanto, uma conversão potencialmente redutora para `png_uint_32` **se** uma linha puder exceder 4 GiB.

Entretanto há duas barreiras independentes na combinação examinada: o limite de usuário da libpng instalada e uma invariante estrutural do decoder libgd.

### Limite de usuário observado

Na instalação efetivamente usada:

1. a libgd 2.3.3-14 **não chama** `png_set_user_limits()` no decoder PNG;
2. a libpng compilada usa limites default `PNG_USER_WIDTH_MAX=1000000` e `PNG_USER_HEIGHT_MAX=1000000`;
3. um PNG grayscale de 1.000.000×1 foi aceito pelo harness;
4. um PNG de 1.000.001×1 foi rejeitado com `Image width exceeds user limit in IHDR`.

Com width limitado a 1.000.000 px e no máximo 4 bytes/pixel após as transformações PNG, `rowbytes` fica na ordem de no máximo alguns MiB, muito abaixo de 4 GiB. Logo, a redução `size_t` → `png_uint_32` não é alcançável na combinação exata instalada.

### Invariante estrutural independente do limite de 1.000.000 px

A conclusão não depende apenas desse limite empírico. Para um PNG válido que chegue à alocação de `image_data`:

- width e height são positivos e não excedem `0x7fffffff`; a libpng rejeita dimensões zero e dimensões acima de `PNG_UINT_31_MAX` no IHDR. Em x86-64 com `int` de 32 bits, ambos são representáveis exatamente como `int` positivo;
- o decoder escolhe a representação GD antes das transformações: grayscale/palette usam imagem palette de 1 byte/pixel; RGB, RGBA e gray-alpha usam imagem truecolor de 4 bytes/pixel;
- as únicas transformações de layout chamadas são `png_set_strip_16()`, `png_set_packing()` e, somente para gray-alpha, `png_set_gray_to_rgb()`; na instalação verificada, `pnglibconf.h` habilita `PNG_READ_STRIP_16_TO_8_SUPPORTED`, `PNG_READ_PACK_SUPPORTED` e `PNG_READ_GRAY_TO_RGB_SUPPORTED`, portanto essas chamadas não são no-ops por ausência de suporte compile-time;
- o decoder **não** chama `png_set_palette_to_rgb()`, `png_set_tRNS_to_alpha()`, `png_set_expand*()`, `png_set_filler()` nem `png_set_add_alpha()`; tRNS é apenas lido como metadado;
- `png_set_strip_16()` reduz amostras de 16 para 8 bits e `png_set_packing()` expande amostras grayscale/palette de 1/2/4 bits para 1 byte/pixel;
- gray-alpha vira RGBA de 8 bits/canal após strip/expansão, portanto 4 bytes/pixel, igual à representação truecolor GD.

Isso esgota os formatos PNG válidos relevantes e produz a invariante:

| tipo PNG após transformações | bytes PNG/pixel | representação GD | consequência |
|---|---:|---|---|
| grayscale/palette | 1 | 1 byte/pixel | `rowbytes = width <= INT_MAX` |
| RGB | 3 | 4 bytes/pixel | aceitação no construtor implica `4×width <= INT_MAX`, logo `rowbytes = 3×width < INT_MAX` |
| RGBA/gray-alpha expandido | 4 | 4 bytes/pixel | aceitação no construtor implica `rowbytes = 4×width <= INT_MAX` |

A implicação truecolor vem de `gdImageCreateTrueColor()`, que rejeita `sizeof(int) * sx > INT_MAX`; como `sizeof(int)=4`, uma imagem truecolor que existe satisfaz `4×width <= INT_MAX`. A imagem palette rejeita `sizeof(unsigned char) * sx > INT_MAX`, o que também preserva `width <= INT_MAX`. Ambas rejeitam dimensões não positivas e `sx * sy > INT_MAX` antes de alocar linhas.

Portanto, mesmo que o limite de usuário da libpng fosse elevado até o máximo PNG de 31 bits, qualquer imagem que passasse pela criação da representação GD examinada teria `rowbytes <= INT_MAX`. A redução `size_t` → `png_uint_32` não seria redutora nesse caminho. Como height também é positivo e `<= INT_MAX`, as conversões de `rowbytes` e `height` para os parâmetros `int` de `overflow2()` são exatas. `overflow2()` rejeita produtos acima de `INT_MAX`; consequentemente, a multiplicação posterior em `png_uint_32` só é executada quando o produto é menor que `2^31`, portanto sem wrap de 32 bits.

### Conclusão sobre `rowbytes`

- O upstream PR de hardening que altera `rowbytes` para `size_t` é defensivo e pode ser razoável.
- **Não foi confirmada alcançabilidade de heap overflow por truncamento de `rowbytes` na libgd efetivamente instalada.**
- Na libgd 2.3.3 inspecionada, a combinação das verificações de criação de imagem com os formatos pós-transformação impede estruturalmente, para PNGs válidos nesse caminho, a premissa de linhas acima de 4 GiB mesmo antes de considerar o limite de 1.000.000 px da libpng.
- A cópia bundled da libgd no PHP não é evidência para o sistema nginx porque ela chama `png_set_user_limits(png_ptr, 0x7fffffffL, 0x7fffffffL)`, ao contrário da libgd do sistema inspecionada.
- Esta conclusão é específica para `libgd3 2.3.3-14` + `libpng16 1.6.59-1`, x86_64 com `int` de 32 bits, e para as transformações usadas pelo decoder PNG examinado.

## 5. Por que `image_filter_buffer` não controla esse consumo

`image_filter_buffer` limita os bytes comprimidos lidos para memória. Ele não limita:

- pixels decodificados;
- bytes por pixel após expansão;
- memória das estruturas GD;
- memória das imagens de destino de resize/rotate/crop;
- memória de encoders.

O caso grayscale quase máximo medido tem apenas 261.039 bytes comprimidos (cerca de 255 KiB) e portanto passa até pelo default de 1 MiB, apesar de projetar aproximadamente 4 GiB apenas no decode.

## 6. Impacto operacional

Quando `image_filter` processa imagens controladas por terceiros, um cliente pode induzir consumo transientemente alto de memória e CPU usando PNGs válidos, pequenos e altamente compressíveis.

Fatores atenuantes:

- o consumo máximo durante decode/transformação é transitório;
- o RSS retido após sucesso em alguns caminhos grayscale é majoritariamente memória logicamente livre/reutilizável, não leak demonstrado;
- falhas sob `RLIMIT_AS` foram tratadas graciosamente nos caminhos testados;
- o comportamento decorre de dimensões PNG válidas e de processamento de imagem, não de corrupção de memória;
- exposição depende de o deployment permitir que conteúdo não confiável alcance o filtro.

Fatores agravantes:

- o limite de input comprimido não representa limite de memória decodificada;
- não há limite nginx de pixels ou memória por imagem;
- picos multi-giB são possíveis com inputs abaixo de 1 MiB;
- múltiplos workers podem processar requisições grandes simultaneamente, multiplicando o consumo agregado;
- a transformação bloqueia o worker durante decode/resize/rotate, criando também amplificação de CPU/latência;
- após sucesso, o RSS de um worker pode permanecer elevado por retenção reutilizável de heap, afetando observabilidade e estimativas de consumo mesmo sem leak;
- a primeira quantização grayscale pode reservar centenas de MiB de espaço virtual por worker em threads/arenas, reduzindo a folga sob `RLIMIT_AS`.

## 7. Reprodução resumida

Medição resize:

```sh
scripts/measure_nginx_memory.sh \
  png_rgb_1024x1024.png \
  png_rgb_8192x8192.png \
  png_rgb_8192x16384.png

scripts/measure_nginx_memory.sh \
  png_gray1_1024x1024.png \
  png_gray1_8192x8192.png \
  png_gray1_8192x16384.png \
  png_gray1_16384x32768.png
```

Medição rotate:

```sh
NGINX_IMAGE_ENDPOINT=rotate scripts/measure_nginx_memory.sh \
  png_rgb_8192x8192.png \
  png_gray1_8192x16384.png
```

Falha limitada:

```sh
NGINX_RLIMIT_AS_BYTES=805306368 \
  scripts/measure_nginx_memory.sh png_gray1_32768x65535.png
```

Sobrevivência/liberação:

```sh
scripts/test_alloc_failure_survival.sh
scripts/test_memory_release.sh

NGINX_IMAGE_ENDPOINT=rotate \
NGINX_LARGE_IMAGE=png_gray1_8192x16384.png \
NGINX_RLIMIT_AS_BYTES=471859200 \
  scripts/test_alloc_failure_survival.sh

NGINX_IMAGE_ENDPOINT=rotate \
NGINX_LARGE_IMAGE=png_gray1_8192x16384.png \
NGINX_RLIMIT_AS_BYTES=838860800 \
  scripts/test_alloc_failure_survival.sh
```

Instrumentação de fases do harness:

```sh
GD_PHASE_RSS=1 ./build/harness-bins/gd_image_filter_model_plain \
  seeds-dimension/png_gray1_8192x16384.png rotate 128 128 90 0 1
```

Sequência/retenção no harness:

```sh
./build/harness-bins/gd_memory_sequence \
  seeds-dimension/png_rgb_1024x1024.png \
  seeds-dimension/png_gray1_16384x32768.png

GD_MALLOC_TRIM=1 ./build/harness-bins/gd_memory_sequence \
  seeds-dimension/png_gray1_8192x8192.png
```

Fronteiras de quantização/largura no harness pré-inicializado:

```sh
scripts/build_plain_harness.sh

# resize 128: fronteira arredondada 120/121
env GD_RESIZE_MAXW=128 GD_RESIZE_MAXH=128 \
  GLIBC_TUNABLES=glibc.malloc.tcache_max=120 \
  ./build/harness-bins/gd_memory_sequence \
  seeds-dimension/png_gray1_1024x1024.png \
  seeds-dimension/png_gray1_8192x8192.png

# small tcache default: 1032 retém, 1033 não retém
env GD_RESIZE_MAXW=1032 GD_RESIZE_MAXH=1032 \
  ./build/harness-bins/gd_memory_sequence \
  seeds-dimension/png_gray1_1024x1024.png \
  seeds-dimension/png_gray1_8192x8192.png

env GD_RESIZE_MAXW=1033 GD_RESIZE_MAXH=1033 \
  ./build/harness-bins/gd_memory_sequence \
  seeds-dimension/png_gray1_1024x1024.png \
  seeds-dimension/png_gray1_8192x8192.png

# large tcache reintroduz a retenção quando cobre a linha palette
env GD_RESIZE_MAXW=1033 GD_RESIZE_MAXH=1033 \
  GLIBC_TUNABLES=glibc.malloc.tcache_max=1200 \
  ./build/harness-bins/gd_memory_sequence \
  seeds-dimension/png_gray1_1024x1024.png \
  seeds-dimension/png_gray1_8192x8192.png
```

Fronteira end-to-end de largura no nginx:

```sh
NGINX_RESIZE_WIDTH=1032 NGINX_RESIZE_HEIGHT=1032 \
NGINX_CONTROL_IMAGE=png_gray1_2048x2048.png \
NGINX_LARGE_IMAGE=png_gray1_8192x8192.png \
NGINX_TEST_LABEL=width1032-default \
  scripts/test_memory_release.sh

NGINX_RESIZE_WIDTH=1033 NGINX_RESIZE_HEIGHT=1033 \
NGINX_CONTROL_IMAGE=png_gray1_2048x2048.png \
NGINX_LARGE_IMAGE=png_gray1_8192x8192.png \
NGINX_TEST_LABEL=width1033-default \
  scripts/test_memory_release.sh

GLIBC_TUNABLES=glibc.malloc.tcache_max=1200 \
NGINX_RESIZE_WIDTH=1033 NGINX_RESIZE_HEIGHT=1033 \
NGINX_CONTROL_IMAGE=png_gray1_2048x2048.png \
NGINX_LARGE_IMAGE=png_gray1_8192x8192.png \
NGINX_TEST_LABEL=width1033-tcachemax1200 \
  scripts/test_memory_release.sh
```

Modelo isolado de ordenação do malloc:

```sh
./build/harness-bins/malloc_order_model 8192 8192 temp_after 64
GLIBC_TUNABLES='glibc.malloc.tcache_count=0' \
  ./build/harness-bins/malloc_order_model 8192 8192 temp_after 64
```

Matriz ordinal de prefill com geometria fixa no harness:

```sh
python3 build/run_prefill_ordinal_fixed_geometry.py
```

O runner usa 18 allocations de controle em todas as execuções, desloca os transientes `malloc` observados na classe e varia apenas o prefixo liberado após a quantização. A matriz ampla é gravada em `quantize-prefill-ordinal-fixed-geometry-valid.txt`; as repetições focadas nas fronteiras 7/8 e 4/5 estão em `quantize-prefill-ordinal-boundary-valid.txt`.

Validação dos traces ordinais já coletados:

```sh
python3 tools/validate_ordinal_trace_intervals.py \
  build/nginx-memory-measurements/malloc-trace-w512-fixedprefill-geom.bin \
  build/nginx-memory-measurements/malloc-trace-w512-fixedprefill-geom.maps \
  512 --malloc-exact 512 --tcache-max-bytes 1041

python3 tools/validate_ordinal_trace_intervals.py \
  build/nginx-memory-measurements/malloc-trace-w1033-fixedprefill-geom.bin \
  build/nginx-memory-measurements/malloc-trace-w1033-fixedprefill-geom.maps \
  1033 --malloc-exact 1033,1048 --tcache-max-bytes 1217
```

Tunáveis end-to-end de diagnóstico:

```sh
MALLOC_MMAP_THRESHOLD_=4096 \
NGINX_TEST_LABEL=mmap4k \
NGINX_CONTROL_IMAGE=png_rgb_1024x1024.png \
NGINX_LARGE_IMAGE=png_gray1_8192x8192.png \
  scripts/test_memory_release.sh

MALLOC_ARENA_MAX=1 \
NGINX_TEST_LABEL=arena1 \
NGINX_CONTROL_IMAGE=png_rgb_1024x1024.png \
NGINX_LARGE_IMAGE=png_gray1_8192x8192.png \
  scripts/test_memory_release.sh
```

Artefatos:

- `build/nginx-memory-measurements/run.log`
- `build/nginx-memory-measurements/run-gray1.log`
- `build/nginx-memory-measurements/run-rotate.log`
- `build/nginx-memory-measurements/run-limited.log`
- `build/nginx-memory-measurements/run-max-limited.log`
- `build/nginx-memory-measurements/alloc-failure-survival.txt`
- `build/nginx-memory-measurements/alloc-failure-survival-rotate-471859200.txt`
- `build/nginx-memory-measurements/alloc-failure-survival-rotate-838860800.txt`
- `build/nginx-memory-measurements/alloc-failure-rotate-471859200-error.log`
- `build/nginx-memory-measurements/alloc-failure-encode-838860800-error.log`
- `build/nginx-memory-measurements/harness-phase-rss.txt`
- `build/nginx-memory-measurements/memory-release.txt`
- `build/nginx-memory-measurements/thread-isolation.txt`
- `build/nginx-memory-measurements/harness-rayon-threads.txt`
- `build/nginx-memory-measurements/harness-malloc-tunables.txt`
- `build/nginx-memory-measurements/vmsize-failure-comparison.txt`
- `build/nginx-memory-measurements/reuse-after-first-large.txt`
- `build/nginx-memory-measurements/retention-layout-cases.txt`
- `build/nginx-memory-measurements/harness-memory-sequence.txt`
- `build/nginx-memory-measurements/harness-memory-free-and-trim.txt`
- `build/nginx-memory-measurements/nginx-malloc-tunables.txt`
- `build/nginx-memory-measurements/memory-release-resize-png_rgb_1024x1024-png_gray1_8192x8192.txt`
- `build/nginx-memory-measurements/memory-release-resize-png_rgb_1024x1024-png_gray1_8192x8192-mmap4k.txt`
- `build/nginx-memory-measurements/memory-release-resize-png_rgb_1024x1024-png_gray1_8192x8192-arena1.txt`
- `build/nginx-memory-measurements/malloc-order-model.txt`
- `build/nginx-memory-measurements/malloc-pin-size-model.txt`
- `build/nginx-memory-measurements/malloc-pin-glibc-tunables.txt`
- `build/nginx-memory-measurements/malloc-pin-tcache-vs-mxfast-glibc243.txt`
- `build/nginx-memory-measurements/tcache-max-pin-matrix.txt`
- `build/nginx-memory-measurements/tcache-max-pin-extended.txt`
- `build/nginx-memory-measurements/quantize-isolation-repeats.txt`
- `build/nginx-memory-measurements/quantize-first-use-vs-preinit-final.txt`
- `build/nginx-memory-measurements/quantize-first-use-width1033.txt`
- `build/nginx-memory-measurements/tcache-boundary-validation.txt`
- `build/nginx-memory-measurements/quantize-width-boundary-valid.txt`
- `build/nginx-memory-measurements/quantize-large-tcache-reintroduction.txt`
- `build/nginx-memory-measurements/quantize-encode-sharpen-isolation.txt`
- `build/nginx-memory-measurements/nginx-width-boundary-validation.txt`
- `build/nginx-memory-measurements/quantize-prefill-ordinal-fixed-geometry-valid.txt`
- `build/nginx-memory-measurements/quantize-prefill-ordinal-boundary-valid.txt`
- `build/nginx-memory-measurements/prefill-row-usable-validation.txt`
- `build/nginx-memory-measurements/ordinal-trace-interval-validation.txt`
- `build/nginx-memory-measurements/malloc-trace-w512-fixedprefill-geom.{bin,maps,stdout}`
- `build/nginx-memory-measurements/malloc-trace-w1033-fixedprefill-geom.{bin,maps,stdout}`
- `build/pngdim-run.log`

## 8. Limitações

- Medições são específicas deste host, glibc/alocador, kernel, nginx, libgd, libpng e conteúdo uniforme dos seeds.
- `VmHWM` é pico histórico de RSS e não distingue memória logicamente viva de memória liberada mas ainda residente/retida pelo alocador.
- `VmRSS` instantâneo também não distingue memória viva de memória livre retida pelo alocador; nesta investigação essa distinção exigiu `mallinfo2`, segunda requisição e `malloc_trim()`.
- `VmSize` inclui espaço de endereçamento reservado, inclusive regiões `PROT_NONE` de arenas/stacks, e não representa consumo físico.
- Não foram feitos testes de concorrência, múltiplos workers, JPEG/GIF/WebP ou conteúdo fotográfico pouco compressível.
- Não foi executado decode irrestrito dos casos máximos por risco de OOM.
- As projeções máximas são aritméticas e informadas como estimativas, não como medições.
- A identidade única dos pins recorrentes não foi estabelecida. Linhas palette podem atuar como pins em geometrias controladas do harness, mas transientes da libimagequant de tamanho igual/normalizado equivalente também podem ocupar slots primeiro e reter heap. As allocations persistentes de primeiro uso da libimagequant/Rayon não foram atribuídas a símbolos específicos. A ordem de inicialização da quantização é um fator confirmado; o layout/histórico do heap também influencia a magnitude exata da retenção.
- Os traces `LD_PRELOAD` permanecem apenas diagnósticos: o interposer não cobre todas as interfaces, pode perder eventos de inicialização e atribui módulos aproximadamente por return address. As conclusões causais principais vêm das fronteiras de largura/tcache e do prefill ordinal com geometria fixa no harness; a correspondência end-to-end é de comportamento de largura/tcache, não de identidade exata dos chunks.
- A análise empírica da glibc é específica da instalação Debian `2.43-7`; a fonte upstream 2.43 foi consultada, mas todos os patches da fonte Debian não foram auditados linha a linha.
- O harness sequencial reproduz retenção e liberação controlada, mas não reproduz todos os detalhes de layout do pool/alocações do nginx.
- A análise de `rowbytes` não é uma afirmação sobre todas as versões/patches downstream da libgd; ela vale para a versão exata inspecionada e instalada.

## 9. Recomendações defensivas

Até que haja diretriz upstream específica:

- não expor `image_filter` a imagens totalmente não confiáveis sem isolamento;
- impor limites externos de memória/CPU por worker ou por container;
- reduzir `worker_processes` ou isolar locations de transformação em serviço separado;
- usar proxy/cache para evitar reprocessamento repetido;
- considerar validação prévia de dimensões/pixels em camada de aplicação;
- monitorar RSS e latência de workers, interpretando RSS alto persistente após transformações como possível retenção de alocador antes de classificar como leak;
- ao usar `RLIMIT_AS`, considerar espaço de endereçamento virtual de threads/arenas além do RSS;
- tratar `image_filter_buffer` apenas como limite de input comprimido, nunca como limite de memória.

## 10. Conclusão e encaminhamento

A investigação está concluída no escopo proposto. Os achados devem ser encaminhados separadamente:

1. **Reportável como bug de correção no nginx:** o truncamento de width/height PNG para 16 bits em `ngx_http_image_size()`. Esse é o achado mais objetivo, reproduzível e diretamente atribuível ao código do nginx.
2. **Reportável como questão de hardening/resource exhaustion, sem presumir CVE:** a amplificação de memória de PNGs pequenos e válidos. O upstream deve decidir se entradas grandes porém válidas estão dentro do modelo de segurança de `image_filter`; a evidência medida justifica discutir limites configuráveis de pixels/dimensões/memória decodificada.
3. **Não reportar como vulnerabilidade neste momento:** a retenção recorrente de RSS ligada ao tcache. Ela é memória majoritariamente livre/reutilizável, recuperável por `malloc_trim()`, dependente de layout e não prova leak nem corrupção. O experimento ordinal valida o mecanismo no harness, mas não identifica chunks exatos no nginx.
4. **Não reportar a hipótese de truncamento de `rowbytes`:** ela não se confirmou na combinação exata `libgd3 2.3.3-14` + `libpng16 1.6.59-1` inspecionada.

Se houver continuação, os próximos passos úteis são preparar o reporte do parser de dimensões com PoCs mínimos, perguntar ao upstream sobre o modelo de segurança da amplificação e, se desejado, propor hardening configurável em `image_filter`.
