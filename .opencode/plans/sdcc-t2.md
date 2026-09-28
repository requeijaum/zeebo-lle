# Plano — destravar o `sdcc_start` fechando a T2

## Objetivo e definição de "feito"

**Feito** = o probe sobe a escada de chamada direta e o firmware do cartão
completa a **identificação** (CMD0/8 → ACMD41 → CMD7 → CMD16 → CMD2/3/9 → CMD13),
com o cartão stub respondendo de forma plausível.

Isso é **pré-condição**, não o exploit. O que fica Explicitamente **fora** deste
plano, e não deve serCounto como pendência dele:

- montagem hfat/OEMFS, e o scan de diretório do firmware;
- H2/H3 do projeto 61u.key (nome LFN chegando no `strcpy`): trigger
  event-driven, caminho de consumo não localizado;
- `check_61u_key`, que não existe no LLE (`rg 0x108d081c` → zero).

## Onde estamos

| Degrau | Função | Estado |
|---|---|---|
| L0 | `FUN_10ec7c1e` — emissão de comando | **OK** — CMD13 → `CMDREG 0x44d` |
| L1 | `FUN_10ec889c` — leitura PIO | **OK** — 512 B / 128 dwords, byte-exatos |
| L2 | `FUN_10ec8744` (`sdcc_start`) | **PARCIAL** — emite CMD7, depois entra em retry |

O retry é `FUN_10ec792e`: 426 001 das 430 501 instruções caem no bloco
`0x10ec7b00`. A causa é a **T2** — `*(0x143e5008)`, global em BSS (zero no load),
indexada como `T2 + driveno*0xc8 + slot*0xc0 + 8`.

**Fato verificado:** 30 instruções carregam esse global (16 pools distintos) e
**nenhuma escreve** — filtro de dataflow por 14 instruções, o registrador
carregado nunca é destino de store. Também zero em ARM-mode (`LDR Rd,[pc]` e
`ADD Rd,pc`).

## Fase 0.0 — caracterizar o registro do dispositivo (barato, sem execução)

Duas correções a registro antes de escrever qualquer código:

- A `dev_ops` do SD é `0x1145ab08`, **não** `0x1145ab30` como a spike apontava
  (esse é `+0x28` dentro da tabela vizinha).
- Os 12 dwords são **todos ímpares** → todos ponteiros de função Thumb, todos em
  código do segmento 11. É mesmo uma tabela de funções.

```
+0x00 0x10763931   +0x18 0x10763b95   +0x2c 0x00000000 (fim)
+0x04 0x10ce8ead   +0x1c 0x10ce8db1
+0x08 0x10ce8f0b   +0x20 0x10ce8e3d
+0x0c 0x10ce8f67   +0x24 0x10ce9085
+0x10 0x10ce8fc5   +0x28 0x10ce9107  <-- "registra driver"
+0x14 0x10ce8fc5
```

**Entregável:** o layout do `hdev`, **derivado** — disassemblar os 12 slots e
listar quais offsets de `[r0+…]` cada um toca. Isso substitui o "hdev montado à
mão" do plano anterior, que era adivinhação. Custo: ~1 h. Sem execução.

Há 32 referências ao endereço da tabela (clusters em `0x101ac2xx`, `0x101cd9xx`,
`0x10b60cxx`, `0x10f21xxx`, `0x112ba/0x112bb`, `0x10787xxx`). Anotar quais são
`dev_ops` da tabela do SD e quais são de outras — é a lista de chamadas para a
Fase 0.

## Fase 0.0 — RESULTADO (executada)

**Layout do `hdev`, derivado do código** (não adivinhado):

```
hdev+0x04  i16   driveno
hdev+0x08  ptr   -> struct de device, com ponteiros de funcao a partir de +0x20
```

Fonte: `0x10ce9084` (slot `+0x24`) faz `movs r3,#4; ldrsh r0,[r4,#3]` (ou
seja `[hdev+4]`, driveno), compara com um contador, e depois
`ldr r0,[r4,#8]; ldr r1,[r0,#0x20]; blx r1` — ou seja, `hdev->dev` e o dev_ops
da chamada. Confirmado também em `0x10ce9106` (slot `+0x28`): `ldrsh r1,[r4,#4]`.

**Os 4 registros `dev_ops` NÃO são um array.** `0x1145aaa8` e `0x1145ab38` têm
**zero** referências no código; `0x1145ab08` tem **32**. São estruturas estáticas
individuais, uma por driver, cada uma referenciada pelo seu próprio código.

### A correção que invalida a Fase 0.2 como estava escrita

`0x10ce9106` — o "registra driver", o suspeito principal — **não escreve a T2**.
O que ele faz:

```
bl 0x10ce90ec            ; conta dispositivos (chama 0x10b1b690)
ldr r1, [pc,#0x28]       ; pool -> 0x11459b04
str r0, [r1]             ; *(0x11459b04) = contagem
```

`0x11459b04` está na **tabela `hdev`** (`0x11459840` + 13 × `0x2c`). Ou seja, a
camada de device escreve a tabela `hdev` e um contador — **não a T2**. As 32
referências a `0x1145ab08` são o registro do `dev_ops` nos registros `hdev`.

Portanto **chamar os slots da `dev_ops` não acha o escritor da T2**. Esse era o
alvo da Fase 0.2 no plano original, e está errado.

### O que se sabe da T2 agora

Busca exaustiva por escritor, com o método correto (resolver `ldr` literal e
comparar o **valor** do pool):

| Varredura | Resultado |
|---|---|
| `ldr` Thumb-1 (T1) | 30 carregadores, **nenhum** escreve (dataflow de 14 instruções) |
| `ldr.w` Thumb-2 (T2) | **0** carregadores |
| `LDR Rd,[pc]` ARM | **0** |
| `ADD Rd,pc,#imm` ARM | **0** |
| valor em pools de ARM Thumb-2 | **0** |
| ponteiro para o global nos dados do seg12 | **0** |

O global `0x143e5008` é lido por 30 instruções e **nunca escrito por referência
literal**. Logo o escritor é uma escrita indireta (destino vindo de tabela) ou
está em código fora do segmento 11. Isso fecha a via "chamar função e ver o
global mudar" para alvos derivados de `dev_ops`.

## H1 — RESULTADO (executada)

**Achado:** o endereco da T2 nao esta solto no codigo — e **campo indice 4 de um
descritor de classe de driver** em `0x10ec8568`, colado na string
`"Unknown Driver"`:

```
indice 0  0x10a6ed0c   <- global da T1 (tabela de ponteiros de registro)
indice 1  0x143e5260   <- outro global
indice 2  0x143e5198   <- outro global
indice 3  0x143e50d0   <- outro global
indice 4  0x143e5008   <- A T2
indice 5..8  0x10ec8360, 0x10ec835c, 0x10ec8358, 0x10ec8354  (getters, Thumb)
```

Os 4 "getters" sao thunks de 4 bytes: `ldr r0,[pc,#0x214] ; b 0x10ec82e4`.
`0x10ec8360` carrega o indice 4 — **o getter da T2** — e salta para um handler
comum em `0x10ec82e4`.

**Estrutura da T2, agora coerente:** `0x10ec82e4` recebe o endereco, le
`inst[3]` (byte do slot), calcula `sub = inst + slot*0xc0 + 8`, e le o driveno em
`*(i16*)sub[0]`. Junto com os consumidores (`r = *(0x143e5008); r += driveno*0xc8;
slot = r[3]; sub = r + slot*0xc0 + 8`), isso fecha o layout:

- bloco de `0xc8` por driveno, byte `+3` = slot;
- sub-entrada em `+8` (o `0xc0` de slot e' folga para um slot so — o console tem
  **um** slot SD, entao `slot` e' sempre 0 e o conflito `8 + 4*0xc0 > 0xc8` nunca
  ocorre).

**Isso explica por que nao ha escritor por literal:** o ponteiro da T2 e'
instalado por um **registry walk de classe de driver** que popula os slots de
global do descritor, nao por um codigo que cite o endereco.

**Os getters nao tem caller direto** (0 chamadas no segmento 11) — sao alcancados
pelas proprias posicoes de ponteiro de funcao do descritor. O descritor, por sua
vez, so e' carregado por codigo do modulo `0x10ec8xxx`.

### O que H1 NAO resolveu

Nao achou o registry walk. Ele nao e' alcancavel por chamada direta a partir do
que temos, e a via dinamica (rodar e observar) esbarra no S3 original.

## Fase 0.1 — handler de assert (antes de qualquer chamada)

Os slots `+0x1c` (`0x10ce8db1`) e `+0x20` (`0x10ce8e3d`) são exatamente os
sítios de `Assertion hdev->driveno < max_sd_slots failed`. No emulador isso
**aborta** (`thunk_FUN_1014e744`).

Intercepção no hook de código: quando PC entrar nesses dois endereços (e nos
demais sítios de assert descobertos na Fase 0.0), logar arquivo:linha e a
mensagem, e **retornar** como se tivesse passado. Sem isso, qualquer coisa que
passe pela `dev_ops` morre.

O plano anterior colocava isto na Fase 1 — ordem errada: os asserts estão nas
funções que a Fase 0 chama.

Custo: ~1 h. **Gate:** um mutante que faz o assert "passar" indevidamente tem de
ficar vermelho; e o path que **não** passa por assert não pode ser afetado
(mutante negativo no sentinel).

## Fase 0.2 — REVISADA: o escritor da T2 nao e' um alvo de chamada direta

O plano original ia chamar `0x10ce9106` e os slots da `dev_ops`. A Fase 0.0
mostrou que isso **nao pode funcionar**: nenhuma dessas funcoes toca a T2.

Restam tres hipoteses, em ordem de custo:

- **H1 — escrita indireta por tabela.** O destino vem de um ponteiro guardado
  numa tabela de inicializacao, nao de um literal. Inversao: varrer a tabela de
  ponteiros-Thumb dos dados do segmento 12 procurando entradas cujo *slot de
  escrita* seja `0x143e5008`. Custo: ~1 h, mecanico, sem execucao.
- **H2 — codigo fora do segmento 11.** O segmento 11 e' a imagem APPS em
  `0x1013a000`. Se a T2 for escrita pela camada de usuario L4 (VA `0xb0xxxxxx`,
  PA `0x10030000`..`0x10110000`, segmentos 2-9), ela nao aparece no segmento 11.
  Isso e' RE nova e nao esta orcada.
- **H3 — o global nao tem escritor estatico**, e so ganha valor com o
  subsistema de device ativo. Aí a via e' dinamica: rodar e observar, o que
  esbarra no boot ser so-kernel.

**Nenhuma das tres e' "chame e veja"**. E o plano precisa de uma decisao do
operador antes de prosseguir, em vez de eu insistir num alvo que ja sei que
falha.

## Fase 0.2 (original, arquivada) — achar o escritor por chamada dirigida

No probe (que já tem o firmware inteiro mapeado com `VA == PA` nos segmentos
11/12/13 — **não** precisa do boot do LLE, nem de tradução VA→PA).

1. Hook de escrita em `0x143e5008` (4 bytes; hook separado do da janela SDCC).
2. Helper `call_and_watch(fn, args…)` reaproveitando `call_fn`: chama, e diz se
   o global mudou e para qual valor.
3. Chamadas, em ordem de efeito crescente:
   - `0x10ce9106` — "registra driver", **suspeito principal**: por convenção
     aloca estado por dispositivo, que é exatamente o que a T2 é.
   - as funções de `dev_ops` dos demais clusters de referência que a Fase 0.0
     apontar como registro de device.
   - `0x10ce8ead` por último: sabemos que ela **lê** a T2.
4. Log por chamada: PC de entrada, retorno, e se/variável do global.

**Sinal de sucesso:** o global muda de 0 para não-nulo. Exige **dois** sinais
concordantes: o global mudou **e** o retorno é plausível (evita sucesso por
acidente com argumento errado).

**Opcionalmente útil:** a primeira função a falhar pode ser interceptada para
devolver 0/sucesso, para ver se a sequência de identify avança além de CMD7
— isso isola a dependência e evita esperar pela T2 inteira.

## Fase 0.3 — validar que a T2 é *utilizável* (gate explícito)

Este é o passo que o plano anterior **não tinha**, e é onde um "deu certo" falso
se esconde. Achou o escritor? Não basta. A T2 sintética pode estar com tamanho
errado, sub-entradas sem os ponteiros de registro, ou o campo `+0xb` de estado
com o valor que significa "já anexado".

**Gate:** rodar de novo a fase E2 e exigir que a sequência de identify **avance
além de CMD7** (≥ 2 comandos emitidos, e CMD16 presente). Se o escritor foi
achado mas a sequência não avança, isso é um resultado **negativo** e precisa
ser dito como tal, não contornado hand-crafted.

## Fase 1 — GPIO + clock (só se a Fase 0 achou, mas faltar superfície)

A "opção 2", agora condicional e não especulativa, porque sabemos exatamente
qual função precisa de quê.

Ordem: creator → `thunk_FUN_11265c38` (GPIO/TLMM, pinos 9/10/13) →
`thunk_FUN_10145ed0` (clock-gating) → `INTR_ctl` (IRQ 18; trivial, só repassa) →
reexecutar a Fase 0.

Se o creator não precisar de GPIO, isto cai fora inteiro.

## Fase 2 — varrer construtores (último recurso, não plano principal)

73 tabelas de ponteiros-Thumb nos dados do segmento 12, e varrer todas chamando
cada entrada **não é barato** — é um spray que vai alocar muito, registrar task e
travar. O plano anterior tratou isso como "barato porque o harness existe", o que
está errado.

Só entra se a Fase 0.2directed falhar, e com: orçamento por chamada (2 M
instruções, o que já existe), lista de endereços já conhecidos para pular, e
interrompido no primeiro que escrever o global.

## Correções a registrar no `notes/SDCC_FIRMWARE_MAP.md`

1. A T2 é de runtime e consumida por `FUN_10b1afa0`, `FUN_10b1b0c4` e
   `FUN_10ec792e` (a que trava) — não "código morto" como eu escrevi antes.
2. `dev_ops` do SD em `0x1145ab08`, não `0x1145ab30`.
3. **Minha afirmação de que as "16 referências" eram texto ASCII estava errada.**
   Os 16 são os 16 pools distintos dos 30 loaders. O erro foi meu heurístico
   ("12 bytes antes do pool são imprimíveis" ⇒ texto), não o dado. A conclusão de
   fundo — nenhum dos 30 escreve — continua valendo, verificada por dataflow.
4. As duas armadilhas de método que já custaram tempo: comparar **endereço** de
   pool em vez de **valor** (dá zero hits), e ler `lsls #0x18` + `bmi` como bit 24
   quando é bit **7**.

## Orçamento e ponto de decisão

| Fase | Custo | Entrega |
|---|---|---|
| 0.0 layout | ~1 h | layout do `hdev` derivado; lista de chamadas |
| 0.1 assert | ~1 h | assert não-fatal, com 2 mutantes |
| 0.2 writer | ~2 h | escritor da T2 achado **ou** negativo decisivo |
| 0.3 validação | ~1 h | gate: identify avança além de CMD7 **ou** negativo |
| 1 GPIO/clock | ~6-10 h | condicional |
| 2 construtores | ~2 h + risco | último recurso |

**Ponto de decisão após a Fase 0.3.** Se a identify completar: a T2 é sintética
real, e o próximo alvo natural é a montagem hfat — que é um trabalho novo, a
decidir com o usuário. Se falhar: entregar o diagnóstico com endereço exato, como
já combinado, e parar.

## Critérios de parada

- Writer achado, mas a sequência não avança → **negativo**, reportado.
- Writer exige superfície nova fora do orçamento (GPIO, VA→PA, boot do LLE) →
  parar e orçar antes.
- `0x10ce9106` entra em laço que só sai com GPIO → parar, é a fronteira da
  Fase 1.
- Nenhum dos construtores escreve dentro do orçamento → parar.

Não fazer em nenhuma hipótese: chutar o layout da sub-entrada de 192 bytes, ou
relaxar um gate para o teste passar. Um layout inventado é um falso positivo que
ninguém consegue reprovar depois — foi exatamente por isso que a tentativa
anterior de espelhar a T1 foi revertida.


## Atualizacao 2026-09-27 (depois do commit f4f1b9b)

**H1 esta' REFUTADO.** A T2 nao tem "descritor de classe de driver" — era
adjacencia de literal pool (§8, secao "CORRECAO").

**A identificacao avanca e esta' medida:** `sdcc_start` emite CMD7 -> CMD16 ->
CMD13 e devolve **r0 = 0** (3323 instrucoes, era 430501). O codigo de resultado
e' `r6`, e `r0 = 9` e' o erro de card-state != 4 (0x10ec8848).

**Gate:** `sdcc-start` cobra CMD7, CMD16, CMD13, o card-state 4 lido do RSP0, o
`r0 = 0`, e um teto de 20000 instrucoes. 6 mutantes, todos vermelhos na tag
certa — sendo `NO_DONE` (nao sinalizar a conclusao) e `STATE_3` (card-state 3 →
`r0 = 9`) os que fecham o raciocinio do bit 6 e do retorno.

**Fase 3: BLOQUEADA, e o bloqueio esta' documentado.** O alvo natural da leitura
(`0x10b1b0c4`) foi escolhido por forma, e nao por medida: nao ha `bl` nem
ponteiro no dump que o alcance, e o disasm quebra em `0x10b1b26c`. E o
"dev_ops" `0x1145ab08` tem todos os LSBs = 1, entao Thumb nao o distingue de
dados. **Nao se cria gate de leitura com alvo nao confirmado** — passaria
medindo palpite. Proximo passo: achar a vtable real e chamar a entrada de
leitura por ela.


## Atualizacao 2 (depois de 541095c): a read entry foi achada por datflow

**Correcao grave de metodo:** meu buscador de `bl` testava `hw2 >> 15 == 0b11`,
mas o par de bits do BL e' `>> 14`. Ele retornava ZERO chamadores para tudo —
inclusive para `0x10ec7ca0`, que eu tinha visto sendo chamado. Eu usei esse
"zero" como evidencia contra `0x10b1b0c4` e contra a tabela `0x1145ab08`. As
duas "descartes" estavam apoados numa ferramenta quebrada.

Corrigido, o resultado muda:

- `0x10ec889c` (PIO read) tem **1** chamador: `0x10ec8eda`;
- `0x10ec885c` (wrapper de 13 dwords) tem **1** chamador: `0x10ec8f0a`;
- os dois estao na mesma funcao => **read entry = `0x10ec8dd2`**;
- `0x10b1b0c4` tem chamador (`0x10ce8fae`), e `0x10ce8xxx` e' a regiao para onde
  apontam as entradas de `0x1145ab08` — a tabela que eu havia descartado.

**Ficou faltando:** a vtable em si. `0x10ec8dd2` tem zero chamadores diretos
(entrada de tabela), e as duas ocorrencias do ponteiro `0x10ec8dd3` sao thunks
`ldr r0,=X; bx lr` — getters, nao vtable. A tabela e' montada em runtime por um
init nao localizado.

**Estado da leitura:** a read entry chega a `0x10ec7d40`, que devolve 0 e a faz
devolver 1. O portao e' `sub_entrada+0x74` (0x10ec7db2) e o retorno e' r6, um
byte count. Populei +0x74, o pool de 0x6c em +0x80 e +0x34 do registro: ainda 0.
Falta o byte count, que depende de `sub_entrada+0x68` e de `[r4+2] == 4`.

O E3 e' DIAGNOSTICO, sem gate: testo as 4 rotacoes de argumentos de pilha e
mostro que nenhuma emite comando. Assumir a posicao do descritor na pilha seria
medir meu palpite — o mesmo defeito do gate de "card-state 4".


## Atualizacao 3: a read entry ALCANCA o emissor (gate sdcc-read2)

Tres portoes abertos, todos nomeados no codigo:

1. **`sub_entrada+0xb4`**, nao o registro do pool. `0x10ec7db4` faz
   `ldr r0,[r7,#0x34]` com `r7 = sub+0x80`; como `r7` e' um ENDERECO (nao um
   ponteiro desreferenciado), o campo lido e' `sub+0xb4`. Eu escrevia no
   registro do pool. Endereco de campo so' se le do dataflow que o consome.
2. **block size num local nao inicializado**: `0x10ec7dbe`/`0x10ec7de4` leem
   `[sp+0x10]` do frame de `0x10ec7d40` e nada escreve la. Entra em
   `muls r6, contagem, [sp+0x10]`. Endereco deterministico
   (`sp - 0x44 - 0x28 + 0x10`); semeado 512.
3. **contagem em `sub_entrada+0x68`** (`0x10ec7de0`), quando `sub[2] != 4`.

Efeito: a read entry desce ate `0x10ec7ca0`, o emissor. Gate `sdcc-read2`
exige o alcance, e o mutante `NO_COUNT` reprova nele (7 mutantes no probe).

**Falta:** `r4` chega a 0 dentro da camada de bus
(`0x10ec74cc -> 0x108e5cba -> 0x106eb294 -> 0x1014e802`), e a completion
assincrona (`0x10c9716e`, callback de conclusao) e' servico de plataforma que o
probe stuba. E' um degrau maior que o anterior, e as tabelas de funcao dessas
regioes sao as mesmas da vtable ainda nao localizada — as duas buscas convergem.


## Atualizacao 4: FASE 3 FECHADA — o setor chega byte-exato

Gate `sdcc-read3`: a read entry (`0x10ec8dd2`) emite **CMDREG=0x1451** (GO|resp|
DATA|CMD17) e os **512 bytes chegam byte-exatos** no buffer de destino, com os
128 dwords consumidos do FIFO pelo PIO read do firmware. Mutantes `NO_DATA` e
`FIFO_SWAP` (8 no probe).

Cinco portoes, e **cada um era um erro meu**:

1. **`push {r0..r7,lr}` = 9 palavras (0x24), nao 8 (0x20).** Com `sub sp,#0x24` o
   frame e' 0x48; minha conta dava 0x44 e eu lia `[sp+0x28]` como local morto.
   `0x48-0x24 = 0x24` => `[sp+0x28]` cai sobre o slot do **r1** empilhado e
   `[sp+0x30]` sobre o do **r3**. A "local nunca escrita" era o ARGUMENTO.
   Assinatura: `f(inst, desc, modo, destbuf, ...)`. Mesma coisa em `[sp+0x10]`
   de `0x10ec7d40`.
2. **`uc_mem_write` falha em silencio** em janela nao mapeada. O emulador so' diz
   "read unmapped", nunca ONDE. Hook de acesso nao mapeado resolveu na hora.
3. **`[0]` do descritor e' o DRIVENO.** `ldrsh r0,[r6,r3]` com r3=0, e o
   resultado entra em `muls r0, r3, r0` com 0xc8. Eu punha o setor la, e o
   firmware leu driveno 55 — o T1 caiu em `0x6c*55`, fora de qualquer mapa.
4. `sub+0xb4`, nao o registro do pool (`r7` e' endereco, nao ponteiro).
5. block size em `[sp+0x10]` de `0x10ec7d40`; contagem em `sub+0x68`.

**Nao fecha:** o ENCERRAMENTO. Apos os 128 dwords o firmware gasta o orcamento
num poll em `0x10ec88c4`, porque a completion assincrona (`0x10c9716e`,
`r2=0x800000`) e' servico de plataforma, stubado. Payload medido; encerramento
por status, nao.

**Busca da vtable: morta, e sei por que.** As tabelas onde os ponteiros aparecem
nao sao vtables: a maior tem 249 pares `{ptr, 0xe51ff004}` cobrindo o firmware
inteiro, com a cauda sendo a sequencia contigua das funcoes do driver SD. E' um
REGISTRO PLANO de enderecos. Isso explica a read entry nao ter chamador direto:
e' ponto de entrada registrado. E o par `0xe51ff004` e' dado, nao
`ldr r0,[pc,#4]; bx lr` — o capstone nao decodifica essas regioes.


## Atualizacao 5: um gate que nearly entrou errado, e a correcao

O E3 passou a emitir **CMDREG=0x1451** (CMD17 com fase de dados) — gates
`sdcc-read2` (alcance) e `sdcc-read3` (bit de dados), com mutantes `NO_COUNT` e
`NO_DATA`. 8 mutantes no probe.

**Mas o payload byte-exato e' EVIDENCIA, nao gate.** O byte count que
`0x10ec7d40` devolve em `r6` vale `0x20020000` (o endereco do meu descritor), o
PIO read e' chamado com `0x20010000` bytes, o bit 21 do STATUS para de subir, o
poll em `0x10ec88c4` gira e o orcamento estoura em 4.003.333 de 4.000.000 — e
mesmo assim os 512 bytes corretos chegam. Um gate "byte-exato" ficaria verde
sobre uma leitura parcial de meio gigabyte. Payload, dwords, overrun e termino
passaram a ser IMPRESSOS, nao cobrados.

**O slot do byte count segue nao identificado.** Errei a aritmetica do frame duas
vezes (push de 9 palavras = 0x24; o sp do hook e' o de ANTES do push). Em vez de
calcular, semeio tres valores distintos em tres candidatos — e o firmware nao usa
nenhum dos tres.

**O detector de spin nao ve este spin:** o back-edge vai para `0x10ec88c2` e o
detector compara o PC anterior; como os dois enderecos alternam, nenhum se repete
20000x seguidas. So' o orcamento de instrucoes para. Um detector que nao ve um
spin e' o mesmo erro de quase LESS, so' do outro lado.

**Metodo:** acrescentei ao `FIFO-SWAP` a exigencia de reprovar em `sdcc-read3` com
um `s.replace` SEM `assert`, e ele nao aplicou. Quase commitei a frase "reprova em
`probe-data` E em `sdcc-read3`", sendo que so' a primeira era verdade. Todo
`s.replace` de texto institucional precisa de `assert`: uma ancora que nao bate
falha em silencio e o commit passa a afirmar o que ninguem testou.


## Atualizacao 6: FASE 3 FECHADA DE VERDADE

A leitura **termina**: CMDREG=0x1451, 128 dwords, 512 bytes byte-exatos, retorno
ao sentinela em 6442 instrucoes, `r0 = 0`. 9 mutantes.

**O byte count era um ARGUMENTO, nao um local.** Semeei tres valores em tres
candidatos e nenhum serviu; o que resolveu foi um hook `UC_HOOK_MEM_WRITE` na
pilha imprimindo o PC de cada escrita. As escritas de `0x10ec7d40` eram o `push`
dos 8 registradores — e `0x2ffff7a0 = r2 = 0x20020000`, o endereco do meu
descritor. Logo `[sp+0x10]` dentro dela e' o **r2 empilhado**, e o byte count e'
`muls r6, contagem, r2`. A read entry passa esse r2 em `0x10ec8dfa: mov r2, r7`,
com `r7 = [sp+0x48]` = `st[0]`. Entao `st[0]` e' o **block size** e o descritor
e' o `r1`.

**Licao de metodo:** quando a aritmetica de frame falha duas vezes (o push de 9
palavras = 0x24, e o `sp` do hook ser o de ANTES do push), a proxima ferramenta
nao e' outra conta — e' um hook que mostra QUEM escreve.

**Detector de spin corrigido:** ele comparava o PC anterior, entao um laco com
back-edge para o inicio do bloco (o poll do PIO read alterna `0x10ec88c2` e
`0x10ec88c4`) nunca disparava, e so' o orcamento reclamava. Agora conta
instrucoes numa janela de 256 B, e no mutante `STATUS_BUSY` reporta o poll exato:
`000010ec7c3a ... janela 000010ec7c00..000010ec7d00`.

Mutante novo `BAD_LEN` (o block size errado): reprova no gate de comprimento.
Exigencia do `FIFO-SWAP` em `sdcc-read3` restaurada — desta vez com `assert` no
`s.replace`, depois que a versao sem `assert` aplicou nada e eu nearly commitei
uma afirmacao falsa.


## Atualizacao 7: SEND_CSD (CMD9) — a identificacao de verdade

Gate `sdcc-csd`: `0x10ec8648` emite **CMDREG=0x4c9** (GO|136|resp|CMD9) e o
firmware **le o RSP0** com o CSD que o stub serviu. `r0 = 0` em 6942 instrucoes.
10 mutantes (novo: `CSD_STATE`).

Achei por dataflow: entre os 19 chamadores do emissor, o unico que grava 9 num
**campo de descritor** e' `0x10ec866c: movs r0,#9 ; str r0,[sp,#0x30]`.

**A armadilha:** `movs rX, #9` aparece no driver em dois papeis — codigo de erro
(`0x10ec7e98: movs r4,#9`, o retorno de erro de SEND_STATUS) e indice de comando
(`0x10ec866c`). `grep` por "#9" acha os dois. So' ver ONDE o valor e' guardado
distingue: registrador de retorno ou campo de descritor. E' a mesma familia do
bit 24-vs-7 e do literal pool: o valor e' o mesmo, o SIGNIFICADO vem do uso.

`0x10ec8648` exige que SEND_STATUS devolva **3** (standby, onde CMD9 e' legal pela
spec) e monta `resp_type = 4`, o que faz o encoder por o bit de 136 bits.

**Falta:** CMD2 (SEND_OP_COND) e CMD3 (SEND_REL_ADDR). O stub responde os dois,
mas `sdcc_start` faz CMD7 direto — o que sugere RCA fixo (o `0x00001234` do
stub). Isso e' inferencia a partir de um stub, entao ainda nao e' afirmacao: falta
achar a funcao que emite CMD2/CMD3 e ve-la rodar.


## Atualizacao 8: CMD2 + CMD3 — identificacao completa

`0x10ec847e` = SEND_OP_COND (CMD2, `[4]=2`, `resp_type=4`) + SEND_REL_ADDR
(`0x10ec7d00`, `[4]=3`, `resp_type=2`). Medido: `CMDREG=0x4c2` e `0x443`, `r0=0` em
7424 instrucoes. Gate `sdcc-opcond`, mutante `NO_LONG_RSP`. **11 mutantes.**

**Duas correcoes minhas:**
- O CMD3 com `resp_type=2` devolve **2** (o comprimento de R2), nao a RCA:
  `0x10ec7d28` salta por cima do `lsrs r4,r0,#0x10`. Meu gate de "o driver guarda
  a RCA em ptr+4" era uma expectativa falsa.
- O stub devolvia a RCA nos bits **baixos** de R2; para resposta de 6 bytes o
  firmware le `RSP0 >> 16`, entao vai nos **altos**. O driver lia RCA = 0.

**E o gate do CID e' independente de layout, de proposito.** Eu nao sei em que
ordem o driver grava o CID, e descobrir seria chute. O que e' afirmavel sem
chute: se o CID servido mudar, o estado gravado tem de mudar. Entao rodo
`0x10ec847e` duas vezes com CIDs diferentes e exijo que o estado mude — medido, 8
bytes, o primeiro em `+0x5c`. O check "RSP0 lido == cid[0]" foi REMOVIDO: numa
resposta de 136 bits a ordem de leitura que o firmware usa nao e' a que o meu
hook representa.

O padrao se repete: sempre que eu nao sabia a disposicao de um dado, eu chutei e
fiz um gate falso. Aqui, em vez de chutar, o gate mede **dependencia** — o que o
driver faz depende do que o cartao devolve. E' a forma correta de fechar um
contrato cujo layout interno eu ainda nao conheco.


## Atualizacao 9: a fronteira, e o que ela me diz

A identificacao esta' **completa e medida** (CMD7/16/13 com r0=0, CMD2+CMD3, CMD9,
setor lido byte-exato). A proxima camada e' o OEMFS/hfat, e ela **esta' dentro da
imagem** — corrige a minha leitura apressada de que o codigo so' vivia no modulo
`.mif`. Nomes-fonte presentes: `OEMFS.c`, `fs_ext_hfat.c`, `hfat_common.c`,
`hfat_lfn.c`, `hfat_port_f.c`. API completa visivel pelas strings de trace.

**O detalhe relevante ao H2/H3:** pools de buffer nomeados, um deles
`f_lfnint` = "LFN intermediate" —

    Out of hfat f_lfnint buffers
    Out of hfat f_name buffers
    Out of hfat Path buffers
    Invalid drive letter used for hfat mount

E' o primeiro candidato a exhaustao por nome longo adversarial.

**A tabela de asserts e' fina e nao localiza codigo:** `OEMFS.c` tem 2 entradas,
`hfat_lfn.c` tem 4. Sao pontos de trace, nao tabela de funcoes. Rastrear o codigo
de LFN exige seguir as estruturas do pool.

**Estado honesto:** o caminho ate o setor esta' fechado; a montagem do filesystem
em cima dele NAO esta' medida, e nenhum gate finge que esteja.


## Atualizacao 10: o OEMFS/hfat NAO esta' nesta imagem (medido)

Corrige a Atualizacao 9, onde eu escrevi que o codigo do filesystem "esta'
compilado dentro da imagem". **Falso, e agora medido.**

As 152 strings de OEMFS/hfat estao todas no dump, mas **nenhum codigo da imagem
as referencia** — nem como ponteiro literal, nem como destino de `ldr [pc]`:

    OEMFS_Open("%s",%d)      @ 0x10aefca8   ptr=0  ldr[pc]=0
    OEMFS_Read(%d,%p,%d)     @ 0x10aeff64   ptr=0  ldr[pc]=0
    OEMFS_NativePath(...)    @ 0x10aefc3c   ptr=0  ldr[pc]=0

A tabela de asserts tambem tem **zero** referencias. O formato do registro e'
`{msg, arquivo, 1, linha, 16}` (20 bytes), e ela decodifica com duas correcoes:

- **O pool de LFN (`f_lfnint`) e' do `hfat_port_f.c`, nao do `hfat_lfn.c`** —
  linhas 377..534. A logica de LFN esta' no `lfn`; a gestao dos pools, no `port`.
  Eu tinha atribuido ao arquivo errado.
- A tabela nao e' uma tabela de funcoes: e' metadado retido pelo linker, sem
  consumidor.

**Conclusao estrutural:** o dump carrega so' rodata e metadado. O proprio dump
dice onde a implementacao esta': `fs:/mif/%s.mif`, `fs:/mif/19917.mif`, e
`OEMFS_Open`/`OEMFS_Read` como simbolos exportados — o OEMFS e' um **modulo
`.mif` carregado do cartao em runtime**, e o APPS carrega o loader/stub.

**Bloqueio com requisito nomeado.** Fechar o H2/H3 pelo guest exige (1) o `.mif`
que exporta `OEMFS_Open` e (2) uma imagem de cartao que o contenha. Nenhum dos
dois existe no repositorio. Nao vou inventar um gate sobre rodata nao
referenciada.

O host-side ja tem o leitor FAT32/LFN completo e testado (imagem hostil de
256 MiB, LFN de 200 chars) — mas isso testa o **leitor**, nao o hfat do firmware.


## Atualizacao 11: o que e' um .mif, e onde o OEMFS esta' de fato

Decodifiquei o formato do `.mif`: e' o **descritor/manifesto de um modulo BREW** —
header com tabela de offsets e strings em UTF-16LE (titulo, fabricante, versao,
timestamp, CRC). Exemplo: `276121.mif` = "Nefs" / "Need For Speed Carbon";
`12875.mif` = "HI Corporation" / "2004, HI Corporation" / "3.0.0. 0. ".
**Nao e' codigo.** O conteudo do modulo vem separado (e' o que esta em `mod/NNNNN/`
na extracao: jogos).

Onde as coisas estao:
- `fs:/mif/*.mif` = modulos BREW, no **cartao SD**. A extracao tem **65 `.mif`** e
  71 diretorios em `mod/`. Nenhum e' o filesystem; **nao existe `19917.mif`**.
- O `/mif` do **EFS2** (FS interno do celular) e' outra coisa: `flixfile.dat`,
  `sdautocopy.log`. Nao sao modulos.
- `card0..card3` da extracao: **vazios**.

**Refinamento importante:** se as strings de OEMFS/hfat estao no rodata do APPS e
nada no APPS as referencia, a explicacao coerente e' que quem as referencia esta
**fora** do APPS — um modulo `.mif` linkando contra simbolos exportados pelo
APPS. E' exatamente o modelo de `fs:/mif/` + `OEMFS_Open` como simbolo exportado.
Entao as strings no APPS sao **prova da existencia do modulo**, nao da sua
implementacao — o que reforca o bloqueio em vez de afrouxa-lo.

**A NAND tambem nao tem:** `f_lfnint` aparece 3x em `1.1.2.bin`, 3x em
`1.1.2_spare.bin`, 3x em `1.1.2_APPS.bin` — mesmo rodata, nenhuma copia com codigo.

**Requisito para fechar H2/H3 pelo guest:** o modulo que exporta `OEMFS_Open`
(`19917.mif`) **e** o conteudo dele. Nenhum dos dois esta disponivel.


## Atualizacao 12: CORRECAO — o modulo 19917 NAO e' o OEMFS

Tentei decodificar a lista de caminhos de modulo e **fui refutado pelos dados**.

O APPS tem a lista em `0x111da894..0x111da948`, 11 entradas: `btilsec`,
`qcsans_ttf`, `bbfe`, `brewappmgr`, `aeecoreapp`, `aeedebugapp`,
`aeesmsdebugset`, `aeetelephonydebugset`, `aeedebugset`, `19917`, `19918`.
Adjacentemente ha numeros pequenos que parecem ids (428, 249, 170, 223).

**Mas nao consegui decodificar o layout do registro:** os valores que li como
"ponteiro de funcao" nas posicoes +20 decodificam como **dados** (`movs r0,r0` de
padding, `str r0,[r0,r0]`), nao codigo. Entao o layout continua desconhecido.

**E o "19917 = OEMFS" nao se sustenta.** O motivo que eu tinha era **adjacencia
de rodata**:

    0x10a88e44  fs:/mif/19917.mif
    0x10a88e56  OEMFS.c
    0x10a88e5e  @@@ OEMFS_Read
    0x10a88e6d  @@@ OEMFS_Open

Quatro strings consecutivas — o que **nao** estabelece relacao. E a lista de
caminhos esta' em `0x111da894`, cerca de **7,5 MB longe** dessas strings. O unico
motivo que eu tinha era a adjacencia, e ele desaparece.

**Estado honesto:** a identidade do modulo que exporta `OEMFS_Open` e'
**desconhecida**. "O OEMFS e' um .mif" continua *plausivel* (o dump lista
`fs:/mif/*.mif` e `OEMFS_Open`/`OEMFS_Read` aparecem como nomes de assert), sem
prova.

Falta: **descobrir qual modulo o carrega** e **obter esse modulo**. A extracao tem
65 modulos e nenhum e' o filesystem; `card0..card3` estao vazios; a NAND repete o
mesmo rodata do APPS.
