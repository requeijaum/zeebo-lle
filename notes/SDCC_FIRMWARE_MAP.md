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
- ~~O registry walk que popula `*(0x143e5008)`~~ — **RESOLVIDO e nao existe**:
  nao ha ponteiro a popul. `0x143e5008` e' instancia estatica de BSS. Ver §8.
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

### CORRECAO: o "descritor de classe de driver" nao existe

Eu escrevi que `0x143e5008` era o indice 4 de um descritor de classe de driver em
`0x10ec8568`, colado na string `"Unknown Driver"`. **Esta errado.** Os 9 dwords
sao entradas consecutivas de um **literal pool** deste firmware, e nao uma struct.
Duas pruebas:

- `0x10ec8568` (a suposta base do descritor) nao aparece **nenhuma vez** no
  arquivo inteiro — nem em codigo, nem em tabela. Se fosse uma struct referenciada
  por um registry walk, seu endereco apareceria.
- Os "getters" (`0x10ec8354`..`0x10ec8362`) sao thunks de 4 bytes
  `ldr r0,[pc,#imm] ; b 0x10ec82e4`, cada um carregando UM dos globais. Sao
  quatro acessores independentes, nao slots de um objeto.

E' a **terceira vez** que adjacencia num literal pool me engana neste dump. Neste
firmware os pools sao intercalados com dados de string, entao dwords vizinhos nao
sao evidencia de struct. Ja registrei antes a mesma familia de erro em
"16 referencias = texto ASCII" e em `lsls #0x18` lido como bit 24. O metodo que
falha e sempre o mesmo: inferir estrutura a partir de bytes vizinhos, em vez de
seguir o dataflow.

**O que a leitura errada produziu, e a correcao:** ela sugeriu um registry walk
que popula slots de global. Nao existe registry walk porque **nao ha ponteiro
algum a popul** — `0x143e5008` e' o endereco de uma instancia estatica, usada
diretamente. Ver §8.

### O que a parede era, e como ela caiu

Eu via a parede como "preciso achar quem escreve `0x143e5008`". A pergunta
inteira estava errada: **nao ha quem escreva.** O driver usa o endereco
direto, e `0x143e5008` e' BSS estatica. O que de fato faltava era o modelo de
cartao sinalizar a conclusao do comando (STATUS bit 6), e um laco de poll que
nao tem nada a ver com a T2. Ver §8.

### L2 RESOLVIDO: a identificacao avanca (CMD7 -> CMD16 -> CMD13, r0 = 0)

O travamento **nao** era a T2, e a premissa estava errada. Tres correcoes:

**1. A "T2" nao e' ponteiro de runtime — e' instancia estatica de BSS.**
Tres funcoes resolvem o mesmo literal `0x143e5008` (`FUN_10ec7936`,
`FUN_10ec8ad0`, `FUN_10b1b0ea`) e fazem `base + driveno*0xc8` **sem
dereferenciar**. Nao ha alocador, e por isso nao ha escritor: e' uma
variavel estatica, zero no load, populavel pelo probe.
`0x143e5008 - 0x1140c000 = 0x2fd9008`, muito alem do `filesz 0x646a4` do
segmento 12 — BSS. Layout: bloco de `0xc8` por driveno, byte `+3` = slot,
sub-entrada em `+8` com o driveno em `*(i16*)(sub+0)`. O `0xc0` de passo de
slot e' folga (um so slot SD neste build).

**2. O laco travado e' um poll de STATUS, nao um retry de chamada.**
O hot-spot era a pagina de 256 B `0x10ec7b00`–`0x10ec7bff` (eu a tinha chamado
de "bloco `0x10ec7b00`", o que nomeava o COMECO da pagina, nao o laco). O
histograma de entrada de funcao mostrou que **nada** e' chamado 21 mil vezes: o
maior contador era 2. O laco esta em `0x10ec7bb6`, com bound `1 << 15` = 32768
iteracoes: 32768 x 13 = 426 mil instrucoes, exatamente o medido.

```
0x10ec7bb6  ldr r0,[r3]            ; STATUS
0x10ec7bb8  lsls r0,r0,#5 ; lsrs   ; ignora bits 0..4
0x10ec7bbc  lsls r2,r0,#0x19 ; bpl ; sai quando o bit 6 esta' setado
0x10ec7bca  lsls r2,r0,#0x1d ; bpl ; ... bit 2
0x10ec7bd8  lsls r2,r0,#0x1f ; beq ; ... bit 0
```

**Um deslocamento nao e' o indice do bit**: o shift traz o bit testado ate a
posicao de sinal, logo o bit e' `31 - shift` — 6, 2 e 0. Confirmado pelos tres
valores gravados no RCVD na sequencia: `0x40`, `0x04`, `0x01` — as mesmas
posicoes. O ramo do bit 6 e' o de sucesso (`r5 = 0`).

**3. O modelo de cartao tinha de sinalizar a conclusao.** Sem o bit 6 de STATUS
o driver gira ate o bound. Com ele: **430501 -> 3323 instrucoes**, e a
sequencia vai a `CMD7 -> CMD16 -> CMD13`, com o driver devolvendo **0**.

O bit 6 esta' **dentro** de `kCmdPollMask` (`0x018007FF`, bits 0..10), entao o
modelo depende do write-1-to-clear do RCVD para nao travar o drain do comando
seguinte.

O `FUN_10ec7b92` que a spike associou a ACMD41 e' na verdade um **decodificador
de STATUS**: le STATUS e classifica pelos mesmos tres testes (bits 6, 2, 0),
devolvendo 0, 2 ou 4.

### O que `sdcc_start` faz, inteiro (a cauda, medida)

O PC de saida do probe (`0x10ec885a`) mostra que a funcao **termina ali**, e
que o codigo de resultado e' `r6`:

```
0x10ec883e  bl  0x10ec7e94       ; CMD13 (o ultimo comando da seq)
0x10ec8844  cmp r0, #4           ; exige card-state 4
0x10ec8846  beq 0x10ec884a
0x10ec8848  movs r6, #9          ; senao: erro 9
0x10ec884a  ldr r0,[sp,#4]
0x10ec884c  blx 0x10f3a2c4       ; free do bloco auxiliar
0x10ec8856  add sp, #0x14
0x10ec885a  pop {r4,r5,r6,r7,pc} ; r0 = r6  ->  0 = ok
```

Entao **`r0 = 0` e' a prova mais forte que existe**, e nao so "emitiu CMD7":
o driver_passou pela identificacao. E o card-state vem do RSP0 do CMD13 por
`(RSP0 >> 9) & 0xF` (medido: o gate le o valor que o firmware leu no
registrador, `0x00000800`).

`CMD2/CMD3/CMD9` **nao estao neste caminho** — `sdcc_start` faz exatamente
CMD7, CMD16, CMD13 e volta. Eles pertencem a outro degrau (o
`FUN_10ec889c`, que constroi um bloco de 13 dwords com arg=`[r2]`, len=12 e
o modo em `[sp+0x10]`, e' o candidato a ser o wrapper de CMD9+CMD2/3).

### FASE 3: a read entry ACHADA, e o que ainda bloqueia

O alvo da leitura foi encontrado por **datflow**, nao por forma. E antes disso,
tres correcoes minhas, porque a evidencia que eu tinha contra a vtable estava
produzida por uma ferramenta quebrada.

**a. Meu buscador de BL estava ERRADO, e eu citei o resultado dele.**

Eu afirmava "nenhum `bl` do dump chama `0x10b1b0c4`" e "a tabela nao tem
referencia em codigo". O buscador testava `hw2 >> 15 == 0b11`, mas o par de bits
do BL e' `>> 14` — o bit 15 sozinho e' 1. Resultado: **zero chamadores para
tudo**, inclusive para `0x10ec7ca0`, que eu tinha VISTO sendo chamado em
`0x10ec8884`. Um buscador que diz "nao existe" sobre o que eu acabei de ver na
tela nao estava medindo nada. Corrigido e validado contra esse mesmo caso:

```
PIO read  0x10ec889c  <- 1 chamador: 0x10ec8eda
wrapper   0x10ec885c  <- 1 chamador: 0x10ec8f0a
issue     0x10ec7ca0  <- 19 chamadores
```

`0x10b1b0c4`, que eu tratei como "provavelmente o AlignmentFault handler", tem
sim um chamador: `0x10ce8fae`. E `0x10ce8xxx` e' justamente a regiao para onde
apontam as entradas de `0x1145ab08` — a tabela que eu havia descartado. **A
"descarte" estava apoiada no buscador quebrado.**

O que continua sem confirmacao: `0x10ec8dd2` tem **zero** chamadores diretos
(entrada de tabela), e a tabela que o contem nao achei. As duas ocorrencias do
ponteiro `0x10ec8dd3` sao thunks `ldr r0,=X; bx lr` — getters de endereco, nao
vtable. A tabela de ops e' montada em runtime por um init nao localizado.

**b. A read entry e' `FUN_10ec8dd2`.** Os dois chamadores unicos (do PIO read e
do wrapper de 13 dwords) caem na mesma funcao, e o prologue dela e'
`0x10ec8dd2`:

```
0x10ec8dee  lsls r0, r6, #0x1e   ; bit 1 do modo
...
0x10ec8eda  bl  0x10ec889c       ; data path PIO
   ou
0x10ec8eea  bl  0x10ec8960       ; o outro data path
0x10ec8efa  cmp r0, #0x19        ; CMD18/CMD25 = multiblock
0x10ec8f0a  bl  0x10ec885c       ; wrapper de 13 dwords
```

Layout do descritor, lido de `0x10ec8da4`, que monta um com a MESMA forma:
`[0]`=setor, `[4]`=comando, `[8]`=setor<<16, `[0xc]`=resp_type, `[0x20]`=flags.
Ali `[4]=0x37` — **CMD55**, o prefixo ACMD, que precede os comandos de dados.

**c. A decisao do bit de dados esta' no encoder, e e' medida.**
`0x10ec7c1e` (o encoder do CMDREG) tem a tabela em `0x10ec7c6e`:

```
cmp r0, #0x35 / #0x11 / #0x12 / #0x18 / #0x19  ->  orr r4, #(1<<12)
```

Ou seja, os comandos com fase de dados sao exatamente esses cinco — e `0x11`
(READ_SINGLE_BLOCK) esta' na lista **por construcao do firmware**, nao por
convencao minha. E a resposta longa (`0x018007ff` em `0x10ec7c34`) e' a
mascara de **lock/drain**, aplicada com `tst` contra `[r5+0x28]`; eu a chamava
de `kCmdPollMask`, que era nome errado.

### FASE 3: FECHADA — a read entry do firmware le um setor e TERMINA

`FUN_10ec8dd2` emite **CMDREG=0x1451** (GO|resp|DATA|CMD17), o PIO read do
proprio firmware consome os 128 dwords, os **512 bytes chegam byte-exatos** no
buffer de destino, a chamada **volta ao sentinela em 6442 instrucoes** e devolve
**0**. Tudo em gates, com 9 mutantes.

**O byte count: rastreado por hook de escrita, nao por aritmetica.** Eu tinha
semeado tres valores em tres candidatos e nenhum servia. O que resolveu foi um
hook `UC_HOOK_MEM_WRITE` na pilha, imprimindo **o PC de cada escrita**. As
escritas de `0x10ec7d40` viraram ser o `push` dos 8 registradores:

```
0x2ffff798 = 143e5010   r0 = sub-entrada
0x2ffff79c = 00000000   r1
0x2ffff7a0 = 20020000   r2   <-- o endereco do MEU descritor
0x2ffff7a4 = 143e5008   r4
0x2ffff7a8 = 143e5010   r5
0x2ffff7ac = 00000002   r6
0x2ffff7b0 = 20020000   r7
0x2ffff7b4 = 10ec8e01   lr
```

Ou seja: o slot que `0x10ec7de4` le como `[sp+0x10]` e' o **r2 empilhado** — e o
byte count e' `muls r6, contagem, r2`. **Nao ha "block size em local nao
inicializado": o que existe e' o terceiro ARGUMENTO da funcao.** E a read entry o
passa em `0x10ec8dfa: mov r2, r7`, com `r7 = [sp+0x48]` = o primeiro argumento de
pilha. Entao:

- `st[0]` = **block size** (512), nao o descritor;
- o **descritor** e' o `r1`, em registrador.

Com isso o comprimento cai de `0x20010000` para **512** e a chamada termina.
Antes disso o firmware pedia meio gigabyte, o orcamento estourava, e os 512
bytes corretos chegavam assim mesmo — o gate de payload ficaria verde sobre uma
leitura parcial. E' por isso que o gate de **comprimento** existe, e por isso o
mutante `BAD_LEN` (o valor errado) tem de reprovar nele.

**O detector de spin tinha o mesmo buraco que os gates.** Ele comparava o PC
*anterior*, entao um laco cujo back-edge pula para o inicio do bloco — como o
poll do PIO read, que alterna `0x10ec88c2` e `0x10ec88c4` — nunca repete o mesmo
endereco 20000x seguidas, e so' o orcamento de instrucoes reclamava. Agora conta
instrucoes **dentro de uma janela de 256 B**, o que separa "laco de duas
instrucoes" de "codigo que so passa por ali". No mutante `STATUS_BUSY` ele
reporta o poll exato:

```
[spin] 000010ec7c3a: 20000 instrucoes na janela 000010ec7c00..000010ec7d00
```

Um detector de spin que nao ve um spin e' o mesmo erro de quase ler, so' do outro
lado: os dois deixam um laco sem nome passar por "comportamento normal".


### SEND_CSD (CMD9): a identificacao de verdade, e a armadilha do `movs #9`

O `sdcc_start` faz CMD7/CMD16/CMD13 e **nao** le o CSD. Quem le e'
`FUN_10ec8648`, e eu a achei por dataflow, nao por forma: entre os 19 chamadores
do emissor `0x10ec7ca0`, procurei quem grava 9 num **campo de descritor**. O unico
e' `0x10ec866c: movs r0,#9 ; str r0,[sp,#0x30]`, com `desc = sp+0x2c`.

**A armadilha:** `movs rX, #9` aparece no driver em dois papeis — codigo de erro
**e** indice de comando. `0x10ec7e98: movs r4,#9` e' o valor de retorno de erro de
`FUN_10ec7e94`, enquanto `0x10ec866c` escreve 9 no descritor e vira CMD9. Um
`grep` por "#9" acha os dois e nao diz qual e' qual. A unica forma de distinguir e'
ver **onde** o valor e' guardado: registrador de retorno (erro) ou campo de
descritor (comando). A mesma confusao ja tinha me feito ler `0x10ec883e: bl
0x10ec7e94` como "o CMD13" — e isso esta' certo, porque `0x10ec7e94` monta
`[4] = 0xd`. Confirmei pelo log real (`CMD7 CMD16 CMD13`), nao pela leitura.

`FUN_10ec8648` exige que `FUN_10ec7e94` devolva **3** (standby, onde CMD9 e' legal
pela spec) e monta um descritor com `resp_type = 4`, o que faz o encoder pôr o
bit de 136 bits. Medido: **CMDREG = 0x4c9** (GO|136|resp|CMD9), o stub serve o
CSD, e o firmware **le o RSP0** — que o gate compara com o CSD servido, para nao
medir so' que o stub escreveu nos registradores. `r0 = 0` em 6942 instrucoes.

Gate `sdcc-csd`, com o mutante `CSD_STATE` (estado 4, onde CMD9 e' ilegal): o
driver devolve erro 9 sem emitir nada, e o gate reprova. 10 mutantes no probe.

**O que ainda falta da identificacao:** CMD2 (SEND_OP_COND) e CMD3
(SEND_REL_ADDR). O stub ja responde os dois, mas o CMD2 nao esta' neste caminho —
`sdcc_start` faz CMD7 direto, o que sugere que o console ja vem com o cartao em
estado de transferencia (RCA fixo, como o `0x00001234` do stub). Isso e' uma
inferencia a partir de um stub, entao ainda nao e' afirmacao: falta achar a
funcao que emite CMD2/CMD3 e ve-la rodar.

### CMD2 + CMD3: a identificacao que faltava, e um gate sem layout

`FUN_10ec847e` e' a identificacao completa: monta `[4] = 2` com `resp_type = 4`
(**SEND_OP_COND**), emite, guarda o CID no proprio estado, e no fim chama
`0x10ec7d00`, que e' **SEND_REL_ADDR** (`[4] = 3`, `resp_type = 2`). Medido:

```
CMDREG[0] = 0x4c2 (cmd 0x02)   GO | 136 bits | resp | CMD2
CMDREG[1] = 0x443 (cmd 0x03)   GO | resp | CMD3
r0 = 0 em 7424 instrucoes
```

**Duas coisas minhas que estavam erradas aqui:**

1. **A RCA nao e' o que o CMD3 devolve.** No caminho `resp_type = 2`,
   `0x10ec7d28` faz `b` **incondicional** para `0x10ec7d3a`, pulando o
   `lsrs r4, r0, #0x10`. A funcao devolve **2** — o comprimento de R2 em bytes —
   e nao a RCA. Eu tinha bancado um gate de "o driver guarda a RCA em ptr+4".
2. **O stub devolvia a RCA no meio errado de R2.** Para uma resposta de 6 bytes o
   firmware le `RSP0 >> 16` (`0x10ec7d38`), entao a RCA vai nos **bits altos**;
   o stub punha `0x00001234` nos baixos e o driver lia RCA = 0.

**E o gate do CID e' independente de layout, de proposito.** Eu nao sei em que
ordem de bytes o driver grava o CID no estado dele — e descobrir isso seria
chute. O que posso afirmar sem chute: se o CID servido mudar, o estado gravado
pelo driver tem de mudar. Entao o gate roda `0x10ec847e` **duas vezes**, com CIDs
completamente diferentes, e exige que o estado do driver mude. Medido: **8 bytes
mudam, o primeiro em `+0x5c`**. Se o gate passasse com o stub mudando e o driver
nao, ele estaria medindo o meu stub — que e' o defeito dos gates anteriores.

O check "RSP0 lido == cid[0]" foi **removido**: numa resposta de 136 bits o
firmware le `rsp[0]` e `rsp[1]` numa ordem que o meu hook de leitura nao
representa, e o gate de dependencia cobre o mesmo fato sem depender do layout.

Gate `sdcc-opcond` + mutante `NO_LONG_RSP` (o driver pede 136 bits e o stub finge
que nao viu): reprova em `sdcc-csd` **e** `sdcc-opcond`. **11 mutantes no probe.**


### A CAMADA DE FILESYSTEM: o que e' um `.mif`, e onde o OEMFS esta' (medido)

Eu escrevi antes que o OEMFS/hfat "esta' compilado dentro da imagem". **Medi, e e'
falso.** As 152 strings estao no dump, mas **nenhum codigo da imagem as
referencia** — nem como ponteiro literal, nem como destino de `ldr [pc]`:

```
OEMFS_Open("%s",%d)          @ 0x10aefca8   ptr-literais=0   ldr[pc]=0
OEMFS_Read(%d,%p,%d)         @ 0x10aeff64   ptr-literais=0   ldr[pc]=0
OEMFS_NativePath("%s")=>"%s" @ 0x10aefc3c   ptr-literais=0   ldr[pc]=0
```

A tabela de asserts tambem tem **zero** referencias. Formato do registro
`{msg, arquivo, 1, linha, 16}`, 20 bytes:

```
'Some called _towchar'        hfat_lfn.c     linha 222
'Someone called _fromwchar'   hfat_lfn.c     linha 2158
'Global find2 Buffer in use'  hfat_lfn.c     linha 2240
'Out of hfat Path buffers'    hfat_port_f.c  linha 377
'Out of hfat f_name buffers'  hfat_port_f.c  linha 446
'Out of hfat f_lfnint buffers'  hfat_port_f.c  linha 515
'Attempt to free bad hfat f_lfnint buffer'  hfat_port_f.c  linha 534
```

Duas correcoes: **o pool de LFN e' do `hfat_port_f.c`**, nao do `hfat_lfn.c` (a
logica de LFN esta' no `lfn`; a gestao dos pools, no `port`); e a tabela de asserts
nao e' tabela de funcoes, e' metadado sem consumidor.

**O que e' um `.mif`.** Decodificado: e' o **descritor/manifesto de um modulo
BREW**, nao codigo. Estrutura (little-endian):

```
0000  11 00 01 00 01 00 03 00   magic / versoes / n-secoes
0008  20 00 00 00 18 00 00 00   tabela de offsets (0x18, 0x38, 0x54, 0x90)
...
0054  ff fe  48 00 69 00 ...   strings em UTF-16LE
      "HI Corporation" / "2004, HI Corporation" / "3.0.0. 0. "
00a4  02 10 00 00              timestamp
00d4  c3 92 02 01              tamanho/CRC
```

O `276121.mif` traz "Nefs" / "Need For Speed Carbon" — o `.mif` e' o **descritor**
do modulo, e o conteudo vem separado. Ha duas variantes: uma com header
estruturado e outra opaca (alta entropia, que nao descomprime com zlib).

**CORRECAO: eu associei o modulo 19917 ao OEMFS, e isso nao se sustenta.** O
APPS tem uma **lista de caminhos de modulo** em `0x111da894..0x111da948`, com 11
entradas — `btilsec`, `qcsans_ttf`, `bbfe`, `brewappmgr`, `aeecoreapp`,
`aeedebugapp`, `aeesmsdebugset`, `aeetelephonydebugset`, `aeedebugset`, `19917`,
`19918`. Adjacentemente ha numeros pequenos que parecem ids (428, 249, 170, 223).
**Nao consegui decodificar o layout do registro**: os valores que li como
"ponteiro de funcao" nas posicoes +20 decodificam como **dados** (`movs r0,r0` de
padding, `str r0,[r0,r0]`), nao como codigo.

E o motivo da minha associacao e' exatamente o erro que eu ja corrigi seis vezes
nesta fase: **adjacencia de rodata**. As strings

```
0x10a88e44  fs:/mif/19917.mif
0x10a88e56  OEMFS.c
0x10a88e5e  @@@ OEMFS_Read
0x10a88e6d  @@@ OEMFS_Open
```

sao consecutivas no rodata, o que **nao** estabelece relacao alguma. E a lista de
caminhos de modulo esta' em `0x111da894` — cerca de **7,5 MB longe** dessas
strings. O unico motivo que eu tinha para o "19917 e' o OEMFS" era a adjacencia,
e ele desaparece.

**Consequencia:** a identidade do modulo que exporta `OEMFS_Open` e'
**desconhecida**. A hipotese de que o OEMFS seja um `.mif` continua *plausivel*
(o dump lista `fs:/mif/*.mif`, e `OEMFS_Open`/`OEMFS_Read` aparecem como nomes
de assert), mas **nao esta' provada, e nenhum modulo especifico esta'
identificado**.

**Onde as coisas estao, de fato:**

- `fs:/mif/*.mif` = modulos BREW, no **cartao SD**. Na extracao ha **65 `.mif`** e
  71 diretorios em `mod/`, que sao o **conteudo extraido** dos modulos — jogos
  (Kingdom Hearts, Quake 2, Doom, Need for Speed). Nenhum e' o filesystem, e
  **nao existe `19917.mif`**.
- O `/mif` do **EFS2** (filesystem interno do celular) e' outra coisa: contem
  `flixfile.dat` e `sdautocopy.log`. Nao sao modulos.
- `card0..card3` na extracao estao **vazios** — os slots de cartao.

**Refinamento do por que as strings estao no APPS sem ninguem as referenciar.**
Se as strings estao no rodata do APPS e nada no APPS as usa, a explicacao coerente
e' que quem as referencia esta **fora** do APPS: um modulo `.mif` que linka contra
simbolos exportados pelo APPS. E' exatamente o modelo de `fs:/mif/` +
`OEMFS_Open` como simbolo exportado. Entao o padrao das strings no APPS e'
**prova a existencia do modulo**, e nao a sua implementacao.

**A NAND tambem nao tem.** Contando ocorrencias de `f_lfnint`: `1.1.2.bin` = 3,
`1.1.2_spare.bin` = 3, `1.1.2_APPS.bin` = 3. Mesma quantidade — e' o mesmo rodata

**ONDE ISSO PARA, COM HONESTIDADE.** O que e' medido:

- a implementacao do OEMFS/hfat **nao esta' no APPS** — as format strings nao tem
  referencia por codigo (nem dword literal, nem `ldr [pc]`, nem `movw`+`movt`);
- a **NAND tambem nao tem** — `f_lfnint` aparece 3x em `1.1.2.bin`, 3x em
  `1.1.2_spare.bin`, 3x em `1.1.2_APPS.bin`: o mesmo rodata, sem codigo junto;
- a extracao tem **65 modulos BREW** (jogos), `card0..card3` **vazios**, e
  **nenhum `19917.mif`**;
- o APPS lista 11 caminhos de modulo, mas **nao consegui decodificar o registro**
  e **nenhum deles esta' associado ao OEMFS**.

O que **nao** e' medido: **qual modulo exporta `OEMFS_Open`**. Eu tinha dito
`19917.mif`, e isso vinha de adjacencia de rodata — sem valor. A hipotese "o OEMFS
e' um `.mif`" continua plausivel, sem prova.

Para fechar o H2/H3 pelo guest falta **descobrir qual modulo o carrega** e
**obter esse modulo**. Sem os dois, nao ha como exercitar o hfat, e prefiro dizer
isso a escrever um gate sobre rodata nao referenciada.
repetido no dump NAND, nenhuma copia a mais, nenhuma com codigo junto.


## L2 RESOLVIDO: a identificacao avanca (CMD7 -> CMD16 -> CMD13)

O travamento **nao** era a T2, e a premissa estava errada. Tres correcoes:

**1. A "T2" nao e' ponteiro de runtime — e' instancia estatica de BSS.**
Tres funcoes resolvem o mesmo literal `0x143e5008` (`FUN_10ec7936`,
`FUN_10ec8ad0`, `FUN_10b1b0ea`) e fazem `base + driveno*0xc8` **sem
dereferenciar**. Nao existe alocador, e por isso nao existe escritor: e' uma
variavel estatica, zero no load, populavel pelo probe.
`0x143e5008 - 0x1140c000 = 0x2fd9008`, muito alem do `filesz 0x646a4` do
segmento 12 — BSS. Layout: bloco de `0xc8` por driveno, byte `+3` = slot,
sub-entrada em `+8` com o driveno em `*(i16*)(sub+0)`. O `0xc0` de passo de slot
e' folga (um so slot SD neste build).

**2. O laco travado e' um poll de STATUS, nao um retry de chamada.**
O hot-spot era a pagina de 256 B `0x10ec7b00`–`0x10ec7bff` (eu a tinha chamado
de "bloco `0x10ec7b00`", o que nomeava o COMECO da pagina, nao o laco). O
histograma de entrada de funcao mostrou que **nada** e' chamado 21 mil vezes — o
maior contador era 2. O laco esta em `0x10ec7bb6`, com bound `1 << 15` = 32768
iteracoes: 32768 x 13 = 426 mil instrucoes, exatamente o medido.

```
0x10ec7bb6  ldr r0,[r3]            ; STATUS
0x10ec7bb8  lsls r0,r0,#5 ; lsrs   ; ignora bits 0..4
0x10ec7bbc  lsls r2,r0,#0x19 ; bpl ; sai quando o bit 6 esta' setado
0x10ec7bca  lsls r2,r0,#0x1d ; bpl ; ... bit 2
0x10ec7bd8  lsls r2,r0,#0x1f ; beq ; ... bit 0
```

**Um deslocamento nao e' o indice do bit**: o shift traz o bit testado ate a
posicao de sinal, logo o bit e' `31 - shift` — 6, 2 e 0. Confirmado pelos tres
valores gravados no RCVD na sequencia: `0x40`, `0x04`, `0x01`, as mesmas
posicoes. O ramo do bit 6 e' o de sucesso (`r5 = 0`).

**3. O modelo de cartao tinha de sinalizar a conclusao.** Sem o bit 6 de STATUS
o driver gira ate o bound. Com ele: **430501 -> 3323 instrucoes**, e a sequencia
vai a `CMD7 -> CMD16 -> CMD13`, com o driver devolvendo limpo.

O bit 6 esta' **dentro** de `kCmdPollMask` (`0x018007FF`, bits 0..10), entao o
modelo depende do write-1-to-clear do RCVD para nao travar o drain do comando
seguinte. E' por isso que o gate tem um mutante proprio (`NO_DONE`): sem ele, o
"sdcc_start completa CMD7/CMD16/CMD13" seria vacuamente verdadeiro.

O `FUN_10ec7b92` que a spike associou a ACMD41 e' na verdade um **decodificador
de STATUS**: le STATUS e classifica pelos mesmos tres testes (bits 6, 2, 0),
devolvendo 0, 2 ou 4.


## 9. Estado geral (superscripto pelo §8)

- `tools/cpp/test_sdcc_probe.cpp` — E0 (emissao de comando) + E1 (leitura de
  bloco byte-exata), com 3 controles mutacionais que tem de ficar vermelhos.
  Alvo `make test-sdcc-probe`, **Tier B** (exige `nand/1.1.2_APPS.bin`), portanto
  em `FIRMWARE_TARGETS` e nao em `check-fast`.
- **Nao** integrado no boot do `zeebo_lle_main`. Isso exigiria, alem do que ja
  funciona: GPIO/TLMM (`thunk_FUN_11265c38` -> `blx 0x112df96c`), clock-gating
  (`thunk_FUN_10145ed0`), `INTR_ctl` (trivial, so repassa), montagem do OEMFS
  (`hfat`) e um handler de assert. Cada um e' superficie nova.
