# SDCC: mapa do controlador de cartao no firmware APPS 1.1.2

Derivado de analise estatica do binario `nand/1.1.2_APPS.bin` (Ghidra 12.1 +
capstone, sem re-analise). Complementa `notes/EFS_APPMGR_ZWHEEL.md`.

Mapeamento usado em todo o documento: segmento ELF 11
`vaddr 0x1013a000` / `file_off 0x76000`, entao

```
file_off = vaddr - 0x1013a000 + 0x76000
```

O firmware e' ARMv5T/Thumb **pre-Thumb-2**: nao existe `movw`/`movt`. Enderecos
sao materializados por **literal pools** (`ldr rN,[pc,#imm]`). Qualquer hunt que
procure `movw/movt` nao acha nada — foi o que matou a primeira hipotese de varredura.

## 1. Onde o SDCC esta

| Item | Valor | Como foi obtido |
|---|---|---|
| Janela dos 4 slots | `0xC1400000` .. `0xC17000FF` | ponteiros numa tabela do binario |
| Slot 0 | `0xC1700000` | idem |
| Slot 1 | `0xC1600000` | idem |
| Slot 2 | `0xC1500000` | declarado **nao suportado** ("GPIOs shared with other modules") |
| Slot 3 | `0xC1400000` | idem |

Nao colide com nada que o `zeebo_lle` ja mapeie (VIC `0xC0000000`+64 KiB,
GPT `0xC5000000`+5 MiB). `0xA0A00000` e' o **NAND/EBI2** (154 referencias no
APPS.bin), nao o SDCC.

**Qual dos 4 slots e' o cartao do usuario: NAO DETERMINADO.** O probe
(`tools/cpp/test_sdcc_probe.cpp`) testa os 4 com a mesma logica.

## 2. Tabela de ponteiros de registro (T1)

O driver **nao** endereca registrador por constante: le ponteiros de uma tabela.

```
T1 = *(*0x10a6ed0c) = 0x10e1a89c        4 slots, stride 0x6c
```

`0x10a6ed0c` esta' dentro do segmento 11 (file-backed), entao o valor ja vem
pronto do dump. Os 4 slots conferem `base + offset` exatamente:

| Campo T1 | Aponta para | Uso |
|---|---|---|
| `+0x00` | `base + 0x00` | (sem xref) |
| `+0x04` | `base + 0x04` | seletor de slot + largura de bus |
| `+0x08` | `base + 0x08` | argumento do comando |
| `+0x0c` | `base + 0x0c` | registro de comando (GO / resp / data) |
| `+0x14` | `base + 0x14` | RSP0 (RSP1..3 sao `*(+0x14) + i*4`, por aritmetica) |
| `+0x18` | `base + 0x24` | DTCLK — **ponteiro**, escrito pelo driver |
| `+0x1c` | `base + 0x28` | DTEL — contagem de bytes |
| `+0x28` | `base + 0x34` | STATUS (somente leitura, sofre poll) |
| `+0x2c` | `base + 0x38` | RCVD (clear-on-write-1) |
| `+0x3c` | `base + 0x80` | **FIFO de dados PIO** |
| `+0x38` | `base + 0x44` | (6 xrefs, nao caracterizado) |
| `+0x40` | `0xA0X00080` | destino de DMA (nao caracterizado) |
| `+0x44`..`+0x60` | `base + 0xE0`..`+0xFC` | bloco SDIO |

**Cuidado:** o *indice do campo* nao e' o *offset do registro*. O campo `+0x38`
aponta para `base+0x44`, e o FIFO e' o campo `+0x3c` (nao `+0x80`). Confundir os
dois custou uma iteracao do probe.

### A tabela stride-`0xc8` (T2) e' de RUNTIME, e o caminho de comando nao a usa

Duas coisas distintas, que uma versao anterior deste doc confundiu numa so:

**(a) No caminho de comando, o argumento em `r1` e' descartado.**
`FUN_10ec7ca0` faz `T2 + drvno*0xc8 + slot*0xc0 + 8` e passa em `r1`.
`FUN_10ec7c1e` **ignora `r1`** e recalcula
`r5 = *(*0x10a6ed0c) + drvno*0x6c` — a tabela T1, estatica. E' isso que torna o
probe de comando barato: nenhuma estrutura de runtime precisa existir.

**(b) A T2 existe e e' consumida de verdade, pelo block layer.**
`FUN_10b1afa0` e `FUN_10b1b0c4` (leitura de bloco) indexam a T2 do mesmo jeito
e usam o resultado. Estrutura:

```
T2 = *(0x143e5008)        stride 0xc8 por drive
   +0x03  u8  indice do slot (0..3)
   +0x08  4 sub-entradas de 0xc0 bytes, uma por slot
          sub[slot] = T2 + drvno*0xc8 + 8 + slot*0xc0
          sub[slot]+0x02  u8  guarda de montagem (==4 => "ja montado", recusa)
```

`0x143e5008` esta' em **BSS** (segmento 13, `filesz 0x14`): vale zero no load e
so ganha conteudo em runtime, pela via de registro de device
(`dev_ops->+0x28` no probe do hotplug) — a mesma via que passa por GPIO. Logo
qualquer degrau do block layer depende de sintetizar essa tabela, ou de rodar o
attach. Ver §8.

## 3. Caminho de comando (E0, verificado em execucao)

`FUN_10ec7c1e` = 8 acessos a registro. Desmontado e confirmado pelo probe:

```
r6 = r0 (descritor do drive)
r5 = *(*0x10a6ed0c) + *(i16*)r6[0] * 0x6c        ; bloco do slot

; drain: sai so quando TODOS os bits da mascara estao limpos
poll  *(r5+0x28)                                  ; STATUS
mask  0x018007FF                                  ; literal em 0x10ec7e8c
clear *(r5+0x2c) = mask                           ; RCVD

; monta o registro de comando
cmdreg = 0x400 (GO)
       | 0x40  se resp_type(r6+0x0c) != 0
       | 0x80  se resp_type(r6+0x0c) == 4         ; resposta de 136 bits
       | 0x800 se multiblock(r6+0x20) != 0
       | 0x1000 se cmd in {0x35,0x11,0x12,0x18,0x19}

*(r5+0x08) = *(u32*)(r6+0x08)                      ; argumento
*(r5+0x0c) = cmdreg                               ; dispara
```

Layout do descritor do drive: `+0x00` i16 drvno, `+0x04` u32 cmd,
`+0x08` u32 arg, `+0x0c` u8 resp_type, `+0x20` u32 multiblock,
`+0x68` u16 blocklen, `+0x74` u32 blocklen.

Medido: CMD13 com resp_type 1 -> `0x44d`. CMD17 -> `0x1451`.

## 4. Caminho de dados PIO (E1, verificado em execucao)

`FUN_10ec889c(drvno, dest, len)`:

```
*(r5+0x2c) = 0x018007FF                            ; drain inicial em RCVD
loop:
  status = *(r5+0x28)                              ; STATUS
  if (status & 0x22A) -> erro                     ; mascara literal 0x10ec8938
  lsls status,#0xa ; bpl                          ; TESTA O BIT 21, nao o bit 10
  dword = *(r5+0x3c)                               ; FIFO
  *dest++ = dword ; len -= 4
```

**O `lsls r3,#0xa` seguido de `bpl` testa o bit 21** (vira bit 31, o sinal), e
nao o bit 10. Isso importa porque o bit 10 *esta* dentro de `0x018007FF`; se
alguem modelar "RX disponivel" no bit 10, o drain de comando trava.

Medido: 512 bytes, 128 dwords, byte-exatos.

## 5. Resposta a uma pergunta que ficou em aberto

**O firmware nao le card-detect.** Zero strings de "card detect" / "CARDIN" /
"hotswap" no binario inteiro; os unicos hits de hotplug sao de USB
(`fs_hotplug_usb.c`). O status do device e' **derivado de transacao**: se o
`ioctl`/identify no cartao falha, o driver reinicia o SDCC e o status vira
"ausente". Os GPIO tocados (9, 10, 13) sao o barramento DAT/DCLK, nao deteccao.
O unico interrupt e o **SDCC IRQ 18** (transfer-complete/error).

O caminho de boot existe e e' real:

```
0x10763f40  init do hotplug: 14 slots, probe, cria "FS Hotplug Task"
0x10763e90  laco de eventos, espera em 0x14672634 (mascara 0x0600000d)
0x10763c2c  mount de um slot: dev_ops->+0x20 (status), +0x28 (probe)
0x10b1afa0 -> 0x10ec8744  sdcc_start: CMD7 -> CMD16(512) -> CMD2/CMD3/CMD9 -> CMD13
```

O probe do slot SD e' **sem IO de barramento** (so compara `driveno < 4`), ou
seja, o slot e' sempre "presente" no probe e o cartao e' identificado no open,
por CMD.

Leitura do codigo (confirmado, nao inferido):

- **CMD7** em `0x10ec8448`: `movs r0,#7 ; str r0,[sp,#8]`, e com `r1=1` o
  argumento vira `*(u16*)(drv+4) << 16` (o RCA).
- **CMD16 com bloco 512** em `0x10ec86e0`: `movs r0,#0x10` e
  `r6 = 1<<9 = 0x200` em `[sp,#8]`.
- `0x10ec7610(drvno)` **nao e' chamada externa**: e' funcao pura que devolve
  `0x40/0x41/0x42/0x43` conforme o slot.

**CMD0 e CMD8 continuam nao determinados** — nao aparecem no modulo HAL
`0x10ec7000..0x10ec9200`; o reset deve estar num plank nao alcancado. O probe
de `sdcc_start` (§8) deve **observar** os indices que o firmware emite, o que
resolve os dois por medicao em vez de leitura.

## 6. Correcao ao `zeebo-61u.key-crack/re/notes.md` §25

O §25 afirma:

> *"fixed shortname buffers guarded by `Assertion pos + FS_SHORTNAME_PREFIX_LEN <
> sizeof(static_name_key)` (assertions compile out in release -> the guarded
> overflow goes live)"*

**Isto esta errado para o build 1.1.2.** Os `assert()` estao **presentes e
alcancaveis**: `FUN_10ce8db0` / `0x10ce8e08` / `0x10ce8e3c` chamam
`thunk_FUN_1033126a(linha, "fs_hotplug_sd.c", "Assertion ... failed")`, e
`Assertion hdev->driveno < max_sd_slots failed` tem **9 xrefs de codigo**.

Consequencias:

1. O overflow de `FS_SHORTNAME_PREFIX_LEN` nao esta "live" por omissao de assert —
   esta protegido por um assert **vivo**.
2. Num emulador sem handler de assert, um assert que dispara e
   `thunk_FUN_1014e744` (panic/abort): o pior caso no LLE e' **abort**, nao
   exploracao silenciosa.
3. O candidato do §20 (`strcpy(auStack_148[128], param_2)` com nome de 200 chars)
   provavelmente **toca o assert antes de estourar a stack**. Isso nao fecha o
   candidato, mas muda o flavor: o gate `prove_overflow.py` prova a *primitiva*,
   nao o caminho real.

O padrao de bug (CVE-2026-6688, downstream-caller de LFN) continua sendo a
melhor analogia; o que muda e o modo de falha observavel.

## 7. O que NAO foi determinado

Honesto, e deliberate:

- **CMD0 / CMD8** — ausentes do modulo HAL; a resolver por observacao no probe de
  `sdcc_start` (E2), nao por leitura.
- **Qual slot (0..3) e' o cartao do usuario.**
- **Publisher de `FUN_101aac2a`** (o unico Posted externo, evento de insert/remove):
  sem caller estatico. Sem ele nao ha hot-plug, so boot-scan.
- **IRQ 15** — registrado junto com o 18, nunca caracterizado.
- **Campos `+0x38`, `+0x40`, `+0x64/0x68` e `0xA0X00080`** — xrefados, nunca
  caracterizados.
- **O registry walk que popula os slots de global do descritor de classe de
  driver** — e, portanto, quem escreve `*(0x143e5008)`. Ver a secao acima: o
  endereco e' campo indice 4 do descritor em `0x10ec8568`, e o consumo esta'
  mapeado, mas o produtor nao.
- **Os dois veneers `0x11166e50` / `0x11166e70`** — `blx` do `FUN_10ec7c1e`,
  medem ciclo. Decodificam como tabela ARM veneer, nao identificados. O probe os
  substitui por `mov r0,#0 ; bx lr` e imprime os bytes originais.
- **CAMINHO DMA** — `FUN_10b1b0c4` so usa DMA se `len%32==0` **e** a flag do slot
  estiver setada. O probe exercita so PIO.

## 8. Estado, e onde a escada parou

O probe subiu a escada de chamada direta. Cada degrau e' uma medicao, nao uma
suposicao.

| Degrau | Funcao | Resultado |
|---|---|---|
| L0 | `FUN_10ec7c1e` | **OK** — CMD13 vira `0x44d` no registrador certo |
| L1 | `FUN_10ec889c` | **OK** — 512 B / 128 dwords, byte-exatos |
| L2 | `FUN_10ec8744` (`sdcc_start`) | **PARCIAL** — emite **CMD7** e para |
| L3 | `FUN_10b1b0c4` (block layer) | **nao alcancado** — depende da mesma T2 |

### A T2 nao tem escritor conhecido — e por que isso nao se resolve com leitura

Uma busca por padrao de bytes do valor `0x143e5008` acha "16 referencias" e
**e' mentira**: o padrao casa com texto ASCII (`42554855` = `"BUH B"`,
`2064616f` = `" oda"`). Buscar bytes assim em dump de firmware produz falso
positivo em cima de string, e da para publicar um numero inventado com muita
confianca. O jeito certo e resolver os `ldr` literais.

Resolvendo todo `ldr Rt,[pc,#imm]` de Thumb-1 do segmento 11 e comparando o
**VALOR** guardado no pool (nao o endereco do pool — errar isso da zero hits,
porque o pool fica longe do alvo):

**30 referencias, todas consumidoras**, todas com a mesma forma
`r = *(0x143e5008); r += driveno*0xc8; slot = r[3]; sub = r + slot*0xc0 + 8`.
Nenhum escritor entre elas. `0x10b1afa0`, `0x10b1b0c4`, `0x10ec792e`,
`0x10ec7ca0`, `0x10ec8ab6` estao nessa lista — todos leem.

`0x1038d93e` (modulo de identificacao) tambem le, e mostra o que a T2 e':
ele preenche um struct de **stack** a partir dos bytes de resposta do cartao,
lendo `r2+4, +8, +9, +a, +b, +14..+17` — ou seja, e' o **parser de CSD**. A T2 ja
deveria estar povoada quando ele roda.

### A T2 e' campo de um descritor de classe de driver (achado de 2026-09-27)

O endereco `0x143e5008` nao aparece solto: e' o **indice 4 de um descritor de
classe de driver** em `0x10ec8568`, colado na string `"Unknown Driver"`:

```
indice 0  0x10a6ed0c   global da T1 (tabela de ponteiros de registro)
indice 1  0x143e5260   outro global
indice 2  0x143e5198   outro global
indice 3  0x143e50d0   outro global
indice 4  0x143e5008   A T2
indice 5..8  0x10ec8360 0x10ec835c 0x10ec8358 0x10ec8354  (getters, Thumb)
```

Os getters sao thunks de 4 bytes, `ldr r0,[pc,#0x214] ; b 0x10ec82e4`.
`0x10ec8360` e' o getter da T2.

Isso fecha o layout da T2, que antes tinha uma contradicao apparent:

```
bloco de 0xc8 por driveno, byte +3 = slot
sub-entrada em +8, com o driveno em *(i16*)(sub + 0)
```

O `0xc0` de passo de slot e' **folga**: o console tem um so slot SD, entao
`slot` e' sempre 0 e `8 + 4*0xc0 > 0xc8` nunca acontece. A contradicao que motivou
duas leituras erradas antes era o layout de multi-slot que este build nao usa.

**E explica por que nao existe escritor por referencia literal:** o ponteiro da T2
e' instalado por um *registry walk* de classe de driver que popula os slots de
global do descritor. Os getters nao tem caller direto (0 chamadas no segmento 11) —
sao alcancados pelas proprias posicoes de ponteiro do descritor, e o descritor so
e' carregado por codigo do modulo `0x10ec8xxx`.

O registry walk **nao foi localizado**. Ver §8.

### A parede, com precisao

O escritor da T2 nao esta entre as 30 referencias. Ele pertence a um init de
modulo que nao foi localizado, e a unica forma dinamica de acha-lo seria
**executar o codigo de usuario ARM11 ate o global mudar de zero** — com
watchpoint em `0x143e5008`. Isso esbarra no S3 original: o boot guiado do
`zeebo_lle` so' executa o kernel Rex (milestones em `0xf000xxxx`/`0xf001xxxx`,
entry `0x10000000` = paddr do segmento 0), e o codigo BREW so' entra por
injecao de applet, que nao passa por este init. Logo a busca pelo escritor e'
**aberta**, e fechar a T2 custa ou o init de usuario ou a camada
GPIO+clock+task do hotplug.

### Onde L2 para, e por que

`sdcc_start` emite CMD7 (medido) e entao o caminho pos-comando entra num laco de
retry de ~21 mil iteracoes dentro de `FUN_10ec792e` (426001 das 430501
instrucoes caem no bloco `0x10ec7b00`). Esse laco **le a T2 de runtime**:

```
FUN_10ec792e:
  r1 = *(0x143e5008)          ; T2  -> vale 0 (BSS, ver §2)
  r0 = *(i16*)drvno
  r7 = T2 + drvno*0xc8        ; = 0
  ldr r0, [r7, #4]            ; le o endereco 4: lixo
```

Tentar sintetizar a T2 **nao resolveu**: espelhar o bloco de ponteiros da T1
dentro de 4 sub-entradas de 0xc0 (+776 bytes) produz exatamente o mesmo
sintoma, o mesmo numero de instrucoes e o mesmo bloco quente. Logo o layout das
sub-entradas de 192 bytes **nao esta' determinado** — e `0xc8*drvno` nao
reconcilia com 4 sub-entadas de `0xc0` a partir de `+8` sem sobreposicao.

Por isso o gate de L2 e' **estreito e honesto**: cobra so o que esta medido
(CMD7 sai) e cobra explicitamente que a sequencia **nao** completa. Se um dia a
T2 for sintetizada, o segundo check fica vermelho e forca a revisao do doc, em
vez de virar um "deu certo" silencioso.

### O que desbloqueia L2/L3

A via normal de popular a T2 e' o **attach** (`FUN_10ec8ab6`), que chama
`thunk_FUN_11265c38(9|10|13, cfg)` — GPIO/TLMM — e clock-gating por slot. Sao
duas superficies novas. Alternativa: reverter o layout das sub-entradas de 0xc8
a partir do firmware, o que nao foi tentado por ser RE aberto sem prazo.

### Estado do probe

`tools/cpp/test_sdcc_probe.cpp` — L0, L1 e L2-parcial, com 4 controles
mutacionais (STATUS_BUSY, DROP_GO, FIFO_SWAP, CMD7). Alvo
`make test-sdcc-probe`, **Tier B** (exige `nand/1.1.2_APPS.bin`), em
`FIRMWARE_TARGETS` e nao em `check-fast`.

O probe tambem trasa dois diagnosticos reutilizaveis, porque "orcamento estourou"
nao diz nada: um ring buffer dos ultimos 40 PCs e um histograma dos blocos de
256 B mais visitados. Foi o histograma que mostrou que o tempo estava em
`FUN_10ec792e`, e nao no wait-for-ready que a leitura do codigo sugeria.

Nao integrado no boot do `zeebo_lle_main`. Alem do que ja funciona, isso
exigiria GPIO/TLMM, clock-gating, montagem do OEMFS (`hfat`) e um handler de
assert — o assert e' risco, nao feature: `Assertion hdev->driveno < max_sd_slots
failed` tem 9 xrefs e aborta o emulador (§6).

## 9. Estado geral (superscripto pelo §8)

- `tools/cpp/test_sdcc_probe.cpp` — E0 (emissao de comando) + E1 (leitura de
  bloco byte-exata), com 3 controles mutacionais que tem de ficar vermelhos.
  Alvo `make test-sdcc-probe`, **Tier B** (exige `nand/1.1.2_APPS.bin`), portanto
  em `FIRMWARE_TARGETS` e nao em `check-fast`.
- **Nao** integrado no boot do `zeebo_lle_main`. Isso exigiria, alem do que ja
  funciona: GPIO/TLMM (`thunk_FUN_11265c38` -> `blx 0x112df96c`), clock-gating
  (`thunk_FUN_10145ed0`), `INTR_ctl` (trivial, so repassa), montagem do OEMFS
  (`hfat`) e um handler de assert. Cada um e' superficie nova.
