# Robustez de parsers de assets no componente de shell (app 274755)

Nota de pesquisa sobre **validação de entrada** no pipeline de assets do shell OEM do
Zeebo. Escopo: análise estática do binário e observação em emulador. Não há aqui
procedimento de modificação de código, nem artefato executável.

## Por que este documento existe

O projeto investiga dois caminhos de entrada de dados no console: o portão de manutenção
(`61u.key`) e o pipeline de mídia. O primeiro é fechado por verificação criptográfica — o
carregador de módulos valida assinatura de código e descarrega o que não valida
(`CodeSigVerify` / `BREWSigVerify` / `CodeSigPolicy` no APPS 1.1.2). O segundo **não é
assinado por projeto**: assets (`.qxm`, `.qxa`, `.qxt`, `.ttf`, `.bmp`, `.mif`) são dados
consumidos por código já autenticado.

Isso torna a pergunta relevante para quem mantém emulação, preservação ou hardware:
*os parsers de assets validam o que leem?* Este documento registra o que foi medido, com o
mesmo critério de evidência do resto do repositório, e separa explicitamente o que é leitura
de binário do que é observação de bancada.

## Método

- Binário analisado: `tectoy.mod` (app 274755, class ID `0x01070798`), obtido de mídia de
  preservação; nenhum byte proprietário é distribuído no repositório.
- Decompilação: Ghidra, base `0x10000` (portanto **endereço virtual − `0x10000` = offset no
  arquivo**). Funções conferidas contra o mapa do projeto de reimplementação.
- Bancada: `zeebx-headless` 0.6.0, saída de vídeo `none`, captura de quadro a quadro.

## Estrutura do arquivo de modelo (`.qxm`) — medido

O carregador lê `0x0C` bytes (magic `QX\0\0`), lê o sub-cabeçalho seguinte, e o **blob de
modelo** começa em `0x0C + hdr[0]` — no arquivo de fábrica `hdr[0] = 0x6C`, logo `0x78`.
O blob é alocado com o **tamanho restante** do arquivo (`tamanho − hdr[0] − 0x0C`, ou seja
`10992` B no arquivo de fábrica) e lido inteiro para a memória; os `hdr[0] − 0x0C` bytes
anteriores vão para uma alocação separada.

| campo | offset no arquivo | offset no blob | valor de fábrica |
|---|---|---|---|
| magic | `0x00` | — | `QX\0\0` |
| `hdr[0]` (recorte do sub-cabeçalho) | `0x0C` | — | `0x6C` |
| primeiro campo do modelo | `0x78` | `+0x00` | `0x1011` |
| contagem de materiais (`ushort`) | `0x7C` | `+0x04` | `4` |
| contagem de hierarquia (`int`) | `0x80` | `+0x08` | `4` |

O formato é **in-place**: o blob é a própria estrutura, e o parse substitui deslocamentos por
ponteiros, caminhando um cursor (`FUN_0004b45c`, `FUN_0004b750`, `FUN_0004ba68`).

## Achados

### F1 — O cursor não é comparado com o fim da alocação  [leitura de binário]

`FUN_00058658` (`QXModelSerialize.c`) recebe **apenas** o ponteiro do cursor, nunca o limite
do buffer. Em `FUN_0005c1ec` o tamanho restante do arquivo é conhecido no momento da alocação,
mas não é propagado para o parse.

Escopo da afirmação: examinei os cinco pontos da cadeia (`FUN_00058658`, `FUN_0004b45c`,
`FUN_0004b750`, `FUN_0004c738`, `FUN_0004ba68`) e nos cinco os testes são de nulidade,
alinhamento e consistência interna — **não localizei** comparação com o fim da alocação. Pela
regra do próprio projeto, ausência de referência não prova ausência: um caminho de verificação
fora dessa cadeia (ou em versão diferente do binário) não está descartado.

### F2 — A contagem vem do arquivo e controla a escrita  [leitura de binário]

No laço de materiais:

```c
uVar1 = *(ushort *)(iStack_28 + 4);        /* count do arquivo            */
*(uint *)(iStack_28 + 0xc) = uStack_24;    /* array de ponteiros = cursor */
uStack_24 = (uint)uVar1 * 4 + uStack_24;
...
*(uint *)(*(int *)(iVar4 + 0xc) + uVar6 * 4) = uVar5;   /* escrita */
} while (uVar6 < *(ushort *)(iVar4 + 4));
```

Os únicos testes no caminho são `!= NULL` e alinhamento a 4 (`& 3`). Não localizei teto para a
contagem nem comparação com o tamanho restante do arquivo.

Detalhe de layout que fecha a conta: o array ocupa `count * 4` bytes a partir do cursor, e as
estruturas de material vêm **depois** dele (`cursor + count*4 + i*0x44`). No arquivo de
fábrica o cursor do array é `blob+0x2A4` (`0x34` + `hierarchy_count*0x9C`, com
`hierarchy_count = 4` e sem a seção de meta-informação); com `count = 4`, os quatro materiais
cabem em `blob+0x2B4` em diante.

### F3 — A mesma classe aparece na hierarquia  [leitura de binário]

`FUN_0004b750` multiplica contagens lidas do blob (`hierarchy_count * 0x9c`,
`meta_count * 0x10`) em aritmética de 32 bits, também sem teto, para avançar o cursor.

### F4 — Na bancada, o campo é consumido; a consequência não é observável no HLE  [observação]

Quatro variantes, 40–45 s cada, mesmo pacote, apenas o offset `0x7C` alterado (e, no controle, o
magic). Contagem de quadros **distintos** por hash de arquivo, sobre todos os quadros:

| variante | alteração | quadros | quadros distintos | estabiliza no quadro | resultado |
|---|---|---|---|---|---|
| base | — | 1674 | 145 | 1673 (não estabiliza) | carrossel 3D animado, funciona |
| A | contagem ampliada | 2486 | 4 | 470 | tela estática sem conteúdo |
| B | contagem ampliada (máximo do campo) | 1929 | 3 | 469 | tela estática sem conteúdo |
| C (controle) | magic inválido | 1923 | 3 | 461 | tela estática sem conteúdo |

Interpretação: o campo é de fato consumido (a base anima com 145 quadros distintos; qualquer
alteração congela). Mas a variante A, a B e o controle produzem praticamente o mesmo estado
final — A difere do controle por **um** quadro, o que não é argumento de nada. Ou seja: a tela
sem conteúdo é o comportamento normal de "modelo não carregou", e **não** evidencia escrita
fora do buffer. A explicação mais provável para a ausência de falha é o heap do HLE, grande e
contíguo — mas isso é **inferência** a partir do resultado, não medida do alocador.

Nota de método: a primeira versão desta tabela trazia "15" para a base e "3" para as demais,
números obtidos por **amostragem** de quadros e apresentados como exatos. A contagem acima é
exaustiva e corrige aqueles valores.

## O que está provado e o que não está

Provado (leitura de binário, reproduzível por qualquer pessoa com o mesmo binário):
- o tamanho alocado não chega ao parse; o cursor não tem limite;
- a contagem que controla a escrita vem do arquivo, sem teto nem validação;
- o mesmo padrão existe na hierarquia.

Não provado:
- **que a escrita efetivamente saia da alocação no alvo** — a bancada HLE não mostra, e o
  heap do emulador não é o do console;
- qualquer consequência de controle de fluxo: os valores escritos são ponteiros para dentro
  do próprio blob (crescentes), não bytes livres; uma consequência de controle de fluxo
  dependeria de um objeto adjacente cujo campo fosse usado como ponteiro — hipótese, não medida;
- o mesmo vale para os demais formatos (`.qxa`, `.qxt`, `.ttf`, `.mif`), que **não** foram
  auditados.

## Por que isso importa para o projeto

- Para o **LLE/emulação**: parsers que confiam no arquivo são fonte de diferença de
  comportamento entre emulador e console. Um HLE tolerante esconde exatamente o que o
  hardware faria (travamento, corrupção silenciosa).
- Para **preservação**: a cadeia SD → eNAND usada pela rotina de cópia do shell
  (`EMApplet`, `fs:/card0/mod` → `fs:/mcp/mod`) não valida conteúdo; a integridade do que
  entra depende do cartão.
- Para **quem for escrever um shell alternativo** (o caso deste repositório irmão): a lição
  é a inversa — receber contagem do arquivo e escrever em buffer exige teto explícito e
  comparação com o tamanho lido.

## Limites e conduta

- Nada aqui foi testado em console físico por este autor.
- Não há artefato, amostra alterada ou procedimento de modificação publicado junto desta
  nota; os arquivos de bancada ficam no repositório privado de pesquisa.
- Se algum mantenedor ou pesquisador quiser reproduzir ou discutir, o caminho é contato
  direto e divulgação coordenada — a nota existe para registrar o método e o estado da
  evidência, não para servir de receita.
- Correções são bem-vindas: qualquer pessoa que mostre erro de leitura aqui tem prioridade
  sobre a conclusão.

## Referências internas

- `docs/rex-abstraction-layer.md`, `docs/l4e-syscall-abi.md` — contexto de tarefas e espaço.
- `docs/zeetris_lifecycle.md` — convenção de rótulo de evidência usada neste repositório.
- Evidência primária (fora deste repo): decompilação de `tectoy.mod` e capturas da bancada.
