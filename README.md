# nginx-image-research

Pesquisa de segurança focada no módulo **`ngx_http_image_filter_module`** do nginx e na sua integração com **libgd**.

Este alvo é interessante porque combina:

- nginx, software amplamente deployado;
- processamento de imagens controladas pelo atacante;
- parsers JPEG/GIF/PNG/WebP via libgd;
- transformações de imagem (`resize`, `crop`, `rotate`, `sharpen`, palette/alpha);
- potencial impacto remoto quando `image_filter` está habilitado.

## Escopo

O foco inicial é encontrar **problemas de memória ou de segurança com impacto claro**, não divergências puramente semânticas.

Superfícies prioritárias:

- decodificação com `gdImageCreateFrom{Jpeg,Gif,Png,Webp}Ptr`;
- `gdImageCopyResampled` durante resize;
- `gdImageCopyRotated` durante rotate;
- `gdImageCopy` durante crop;
- conversões palette/truecolor/alpha;
- `gdImageSharpen`;
- encoders de saída JPEG/GIF/PNG/WebP;
- cálculo de dimensões e conversões `ngx_uint_t` ↔ `int`.

## Estrutura

```text
nginx/                 código-fonte oficial do nginx (clone shallow)
docs/                  análise de superfície e hipóteses
harness/               harness modelo das transformações libgd usadas pelo nginx
tools/                 ferramentas auxiliares, incluindo gerador de seeds
scripts/               scripts de build/configuração/execução
build/                 artefatos locais de compilação
seeds/                 imagens válidas e malformadas para testes direcionados
```

## Build inicial

```sh
scripts/build_harness.sh
```

Build completo do nginx com ASAN/UBSan:

```sh
scripts/build_nginx_asan.sh
```

O harness é um **modelo da sequência de transformações** usada pelo nginx. Ele não executa código interno do nginx diretamente; serve para encontrar rapidamente crashes em libgd. Qualquer crash deve depois ser validado end-to-end no nginx ASAN.

## Política de investigação

- Não testar contra servidores de terceiros.
- Trabalhar apenas localmente.
- Não reportar como vulnerabilidade divergências sem impacto de memória/segurança.
- Se houver achado real, preparar reprodutor mínimo, análise de impacto e patch candidato antes de contato privado com o upstream.
