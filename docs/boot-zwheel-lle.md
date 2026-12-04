# Boot da Z-Wheel em LLE puro de ROM — o que roda, medido (2026-12-01)

**Bancada:** `tools/cpp/test_zwheel_boot_lle.cpp` → `make test-zwheel-boot-lle` (Tier B, `exit 77` sem firmware/título).
**Material:** `nand/1.1.2_APPS.bin` + `~/.Tuxality/Infuse/brew/mod/274755/` (`tectoy.mod` + recursos).
**Motor:** Unicorn ARM, sem nenhum HLE de widget, form, SQLite ou TTF.

Resultado da execução de referência:

```
OK:romfs-constfile  178 descritores ConstFile + 7 .mod XIP
OK:xip-modules      forms 0x01028e51 / widgets 0x01028e35, 0x01028e2a, 0x01028e14 / isql 0x0102c4e8
OK:prefsdb          PrefsDB_Init (+0x530b4) == 0 e pISQLMgr != 0
OK:applet-create    CreateInstance(0x01070798) == 0, pApplet != 0
OK:events           10 x AEEEvent 0x7b0a entregues ao próprio applet na criação
OK:app-start        HandleEvent(EVT_APP_START) == 0
OK:vfs-title        tt_prefs.db, tectoy.cfg e uiconfig.xml abertos pelo VFS do título
OK:display-calls    o applet usou o IDisplay do shell (SetClipRect/GetClipRect)
INFO:frame-draws    nenhuma chamada de desenho ainda — ver §6
```

## 1. Cadeia de boot que roda de ponta a ponta

1. `1.1.2_APPS.bin` mapeado inteiro pelos `PT_LOAD`; diretório `ConstFile` em `0x11424b9c..0x11424e64` (178 descritores de 24 B).
2. Para cada `.mod` XIP com `prefix_size = 8`: `code_va = data_va + 8`, `AEEMod_Load` real executa e publica `IModule`; `IModule::CreateInstance` sai de `vtbl + 8`.
3. `tectoy.mod` carregado em `0x16000000` com o prefixo `[mod-8] = 0x10000`, `[mod-4] = 0x10a7440c`; o stub `BREW` v1 copia o prefixo para `+0x1f8`/`+0x1fc` e salta para `+0x200`.
4. `AEEMod_Load` do applet publica `IModule`; `CreateInstance(0x01070798)` roda `AEEApplet_New`, `AEEApplet_Init` e `PrefsDB_Init`, devolvendo `rc = 0` e um `pApplet` com `HandleEvent` em `mod_code + 0x0e1c` (thunk `ldr ip,[r0,#0x18]; bx ip`).
5. `HandleEvent(EVT_APP_START = 0)` devolve `0`.

`PrefsDB_Init` (`mod_code + (0x530b4 - 0x10200)`) abre `tt_prefs.db`, roda o `cbIntegrityCheck` do SQLite nativo de `isql.mod` e devolve `0` com `pISQLMgr` válido.
Nenhuma dessas classes foi simulada: `forms.mod`, `widgets.mod` e `isql.mod` são as imagens XIP de `1.1.2_APPS.bin`.

## 2. Correção de premissa do plano (v2 → v3)

`docs/plano_zwheel_lle.md` §1.3 listava `0x0102c4e8` (SQLMgr), `0x01035156` (TrueType) e a família de widgets `0x01028e5x/8e3x/8e1x` como ausentes da NAND de 128 MB e, portanto, candidatos a `[SHIM-eNAND-MISSING]`.
Isso está errado: elas estão **XIP dentro de `1.1.2_APPS.bin`** e instanciam nativamente em LLE.
O rótulo `hybrid/shim-enand` permanece necessário só para o que realmente falta (ex.: HID `0x0106c411`, overlay de classe `0x0100104f` como app-history do sistema).

## 3. ABI confirmada por execução (não por SDK de terceiros)

| Objeto | Índice de vtable | Comportamento verificado |
|---|---|---|
| `IShell` | 2 | `CreateInstance(this, clsid, ppObj)` → `0` e objeto real |
| `IShell` | 4 | `GetDeviceInfo(this, AEE5DeviceInfo*)` — largura/altura em `+4` |
| `IShell` | 11 | `SetTimer(this, ms, pfn, pUser)` |
| `IShell` | 21 | `SendEvent(this, flags, clsid, evt, wParam@[sp], dwParam@[sp+4])` |
| `IFileMgr` | 2 / 3 / 4 / 7 / 9 / 18 / 19 | `OpenFile` / `GetInfo(dwSize@+8)` / `Remove` / `Test` / `GetLastError` / `ResolvePath` / `CheckPathAccess(…, pdwActual em **R3**)` |
| `IFile` | 3 / 5 / 6 / 7 / 9 | `Read` / `Write` / `GetInfo(dwSize@+8)` / `Seek` / `GetInfoEx(dwSize@+0x0c)` |
| `IHeap` (`0x113e0438`) | 2 / 3 | `Malloc(this, sz, ppOut)` e `Realloc(this, ptr, sz, ppOut)` devolvem `SUCCESS` e escrevem o ponteiro em `*ppOut` |
| `IDisplay` | 4..7 | `DrawText`/`DrawRect`/`BitBlt`/`Update` (contador de chamadas de desenho) |
| `IEnv` | 4 / 5 | `ErrMalloc(this, sz, ppOut)`; consulta de contexto devolve bloco com `+0x10 = AppContext` |

Classes OEM do núcleo do firmware instanciadas pelo **construtor real** de `1.1.2_APPS.bin`, sem stub:
`ZEEBOMCP` (`0x01006c05` → `0x11085cb9`), `ICM` (`0x01011810` → `0x10ca68d1`) e `IConfig` (`0x01001011` → `0x112f2aa9`).
O `IConfig` é o que faz o applet abrir `tectoy.cfg` e `uiconfig.xml`: antes dele, só `tt_prefs.db` era lido.
A ordem do `IShell::CreateInstance` no harness passou a ser a do shell real: núcleo (`DISPLAY`/`HEAP`/`FILEMGR`) → módulos de ROM → stub só para o que nenhum módulo implementa.

Dois fatos de ABI que custaram iterações e agora estão travados por mutante:

- **`IFile::Seek` devolve `AEE_SUCCESS` (0), não o novo offset.** Devolver o offset faz `cbIntegrityCheck` do SQLite falhar, `PrefsDB_Init` sair com erro e o applet não completar a criação (mutante `SEEK_RETURNS_OFFSET` → `RED:prefsdb`).
- **`0x01001002` é `HEAP` e `0x01001003` é `FILEMGR`.** Trocar os dois entrega `IHeap` ao `isql.mod`, que decodifica os slots como `IFileMgr` e falha (mutante `SWAP_HEAP_FILEMGR` → `RED:prefsdb`).

## 4. Fronteiras explícitas do harness (o que ainda não é LLE)

- `AEEHelperFuncs` runtime-coupled: `MALLOC/FREE/REALLOC/DBGPRINTF/GETUPTIMEMS/GETAPPINSTANCE/GET_ACTIVE_ISHELL` são hospedados em Python/C++ porque dependem de heap e de estado de processo do shell, não de lógica do applet.
- Timer de alta resolução em `0xc5400000`: MMIO sintético (par de leituras estável), necessário para os laços de `delay`.
- Mutexes de kernel do OKL4 (`0x11166e50`, `0x11166e98`, `0x1112fc08`): no-op, porque o harness é cooperative single-thread — é uma chamada de kernel, não código de firmware.
- `IGL`/`IEGL`: criados/e destruídos sem rasterizar; contagem de chamadas exposta para o futuro backend.

## 5. Controles mutacionais (todos verdes)

| Mutante | Efeito | Tag que cai |
|---|---|---|
| `ZEEBO_ZWHEEL_BOOT_MUTANT_SWAP_HEAP_FILEMGR` | troca `HEAP`/`FILEMGR` no `CreateInstance` | `RED:prefsdb` |
| `ZEEBO_ZWHEEL_BOOT_MUTANT_SEEK_RETURNS_OFFSET` | `IFile::Seek` devolve o offset | `RED:prefsdb` |
| `ZEEBO_ZWHEEL_BOOT_MUTANT_NO_XIP_DELEGATION` | `IShell::CreateInstance` não delega aos `.mod` de ROM | `RED:applet-create` |

O terceiro mutante é o argumento contra mockar classes de ROM: sem delegar aos módulos XIP, o applet nem chega a existir.

## 6. O desenhista de form do RMUI roda em LLE (mapa de campos medido)

`forms.mod` tem o desenhista de form em `0x104296CC` (Thumb). Chamado com `(form, display)` sobre o `RootForm` `0x01028e51` criado nativamente, ele executa até o fim e devolve `0` — portão `form-paint`.
O que ele faz, lido do próprio código: cria um objeto de desenho com `IShell::CreateInstance(0x01028e13)`, aplica `SetClipRect` (vtable 18) e `GetClipRect` (19), desenha os dois sub-objetos opcionais do form e fecha com `Update`.
Mapa de campos do form que ele usa, útil para o próximo passo: `form+0x1c` = `IShell`, `form+0x68` = `IDisplay`, `form+0x6c` = retângulo de pintura, `form+0x80+0x30` e `form+0x80+0x3c` = sub-objetos opcionais (fundo/bitmap), `form+0x60..0x6c` = área/utilização.
O applet guarda esse form raiz em `pApplet + 0x24` (portão `applet-root`): é o mesmo objeto que o desenhista aceita, então o vínculo applet→form está correto.
Nada é desenhado porque o form está vazio: os widgets existem (`0x01028e2a`, `0x0103bd08`, `0x01028e19`, `0x0102fe2c`) e estão encadeados entre si (filhos apontados por `+0x14`/`+0x18` para o contêiner `0x0102ec17`), mas **nenhum** aponta para o `RootForm` e nada aponta para ele.
Falta o attach do form ativo (o `AddWidget` do RMUI), que é quem liga a árvore de widgets ao form que o applet expõe.
Chamar o mesmo desenhista sobre objetos de `widgets.mod` (`0x01028e35`) não é válido: `+0x1c` não é `IShell` naquele layout, e a leitura falha. O desenhista é de `forms.mod` e só aceita objetos de `forms.mod`.

## 7. Sink de desenho: framebuffer RGB565 com recorte

O harness agora tem framebuffer `640x480` RGB565 e implementa o `IDisplay` no mapeamento do firmware (`índice de vtable = slot do SDK + 2`, o mesmo deslocamento verificado em `IShell`):
`DrawText`=5, `DrawRect`=6, `BitBlt`=7, `Update`=8, `GetDeviceBitmap`=17, `SetClipRect`=19, `GetClipRect`=20, `Clone`=21.
O recorte é estado do sink (retângulo corrente, `NULL` = tela inteira), e `Update` conta frames.
Portão `framebuffer-sink`: desenha um retângulo pelo **mesmo caminho do firmware** (trampolim de `IDisplay` slot 6), confere `5000` pixels (100x50) e o valor RGB565 no pixel `(10,20)`.
Com `ZWHEEL_LLE_DUMP_PPM=1` o frame sai em `/tmp/zwheel_frame.ppm` (P6, 640x480) para inspeção visual.

## 8. Attach de widgets: existe, e vem de `widgets.mod`

Vigiando escritas no objeto do form (`form..form+0x400`), o harness mostra que `widgets.mod` **configura** o form: escreve flags em `+0x250`, limpa o retângulo de pintura em `+0x074..+0x07A` e grava ponteiros de objeto em `+0x28c`, `+0x178`, `+0x1d0`, `+0x284`.
Ou seja, o attach `AddWidget` acontece — não é ele que falta.
O despachante de eventos de widget está em `widgets.mod` `0x1133EB14`, e ele reconhece `0x700`, `0x701`, `0x702` (faixa de desenho/no-op do RMUI) e também `0x100`, `0x104`, `0x110`, `0x112`; qualquer outro evento cai em `0x1133F3AC`.
O despacho do applet, por sua vez, delega ao objeto guardado em `pApplet + 0x3580` (slot 6 da vtable dele) — e **esse campo está NULL** no fim do boot: o applet nunca elegeu o widget/form ativo, então nenhum evento chega ao despachante de widget.

## 9. Recursos `.bar` e dependências ausentes do dump

`IShell::LoadResData` (vtable 18) agora lê contêiner `.bar` de verdade: `magic 0x0011`, registry de 8 B por recurso (`{type u16, id u16, unk u16, entry_idx u16}`) e tabela de índices de 8 B (`{offset u32, size u32}` absolutos no arquivo).
O formato foi validado contra os 30 `.bar` de `1.1.2_APPS.bin` (todos batem em `reg_off = 0x20`, `idx_off` variável e payloads de bitmap começando com tamanho `u16` + `"image/bmp"`).
Portão `bar-resdata`: `LoadResData("fs:/sys/aeecontrols.bar", 4)` devolve `3742 B` com payload `image/bmp`.
Portão `vfs-deps`: todo arquivo pedido pelo applet existe no VFS, **exceto** a lista conhecida de ausentes — hoje `theme.bar` e `fontsize.map`.
Esses dois não existem nem no `1.1.2_APPS.bin` (178 entradas) nem no pacote `274755`; são dependência da eNAND/moviNAND, coerente com a fronteira física já documentada.

## 10. Caminho OEM: o applet nunca elege o form ativo

O applet pede ao shell exatamente uma vez cada classe OEM: `ZEEBOMCP` (`0x01006c05`) e `ICM` (`0x01011810`).
O construtor do MCP (`0x11085CB9`) roda dentro do próprio `CreateInstance` do applet e devolve objeto real.
O construtor do ICM (`0x10CA68D0`) também é utilizável: chamado direto depois do boot, devolve `rc=0` e objeto em `0x30049D20`.
O pedido de ICM sai com `ppObj = pApplet+0x28`, um slot temporário do próprio applet — não `+0x2c` (correção de uma leitura anterior).
Mesmo assim, o applet **nunca escreve** em `pApplet+0x3580` (widget/form ativo) durante todo o boot, e o slot temporário `+0x28` termina em `0`.
Quem zera `+0x28` são os próprios módulos: ao atender `CreateInstance` de uma classe que **não** implementam, `isql.mod` (`0x10FD4E36`), `icontrols.mod` (`0x109D5338`), `imenu.mod` (`0x109DCADE`) e o `tectoy.mod` (`0x16001018`) gravam `NULL` no `ppObj` que receberam.
O harness passava o `ppObj` do chamador a todos os módulos na busca, então esse `NULL` apagava o slot do applet — artefato de fidelidade, não comportamento do firmware.
Consequência medida: o applet repassa os eventos OEM `0x7B0C`, `0x7B0D` e `0x7B10` ao objeto de `pApplet+0x2c` pelo slot 3 da vtable; com o campo nulo o repasse vira `return 1` sem efeito, e nada chega ao despachante de widget.
A classe que o applet mais pede ao shell é `0x0102FA3E`: **1839 pedidos** entre 22 CLSIDs distintos — é o próximo alvo, porque hoje ela é atendida por um stub.

## 11. Fidelidade do `CreateInstance`: scratch por módulo é o padrão

Como módulo que não implementa a classe grava `NULL` no `ppObj` recebido, a busca agora dá a cada módulo um scratch próprio e só copia o objeto para o chamador quando o módulo devolve `rc=0` com ponteiro — o comportamento do shell real.
O scratch é **por profundidade** (16 slots em `0x2f003000`): o `CreateInstance` de um módulo pode chamar outro `CreateInstance`, e com um único scratch o valor de dentro sobrescrevia o de fora.
Esse era exatamente o defeito que fazia o boot divergir: a vtable do form saía com outro conteúdo, o applet criava três widgets a menos, não pedia o ICM e `EVT_APP_START` faltava em `widgets.mod 0x11344CB0` escrevendo em endereço igual ao código do evento.
Com o scratch por profundidade as duas trajetórias ficaram **idênticas**: 41 objetos, 1908 chamadas de `CreateInstance`, ICM pedido 1×, mesma sequência até o fim.
`ZWHEEL_LLE_LEGACY_PPOBJ=1` reproduz o comportamento antigo, para comparação.

## 12. Vtable do form raiz: 20 slots de código de ROM

Varredura medida da vtable do `RootForm` (`0x30040D7C`), com 20 ponteiros caindo em `forms.mod` (`0x1042xxxx`) e `widgets.mod` (`0x1134/0x1135`):
`0:0x104263A5 1:0x1042927D 2:0x10429261 3:0x104269DF 4:0x10426B21 5:0x10428FF1 6:0x10429295 7:0x10428C79 8:0x104295D5 9:0x10428C3F 21:0x10428C39 23:0x1134E0DD 24:0x1135B1C5 25:0x1135B1A5`.
Portão `form-vtable` exige pelo menos 7 slots de código de ROM — protege contra a vtable virar lixo.
Chamados com `(form, 0x700)` ou `(form, IDisplay)`, nenhum desses slots desenha: os slots 6 (`0x10429295`) e 8 (`0x104295D5`) devolvem `0x0E` (parâmetro recusado) e os slots 4 e 9 devolvem ponteiros. A pintura continua sendo o caminho `0x104296CC`, fora da vtable.

## 13. Dump de estado e diff de trajetória

`ZWHEEL_LLE_DUMP_JSON=/caminho.json` grava um retrato do boot: contadores, campos do `pApplet` (`+0x24`, `+0x28`, `+0x2c`, `+0x3580`), todos os objetos criados (`clsid`, objeto, vtable, módulo), os CLSIDs pedidos com contagem e os arquivos ausentes.
`tools/cpp/zwheel_diff.py A.json B.json` compara dois retratos e mostra o que só existe de um lado e quais pedidos ao shell mudaram.
Primeiro uso, default contra `ZWHEEL_LLE_PROBE_PPOBJ=1`:

```
criados: 41 x 38
  so em A: 0x01028e13, 0x01028e3c (x2), 0x01028e51 obj=0x30040ca8
  so em B: 0x01028e51 obj=0x30042080
pedidos: 0x01011810 A=1 B=0 | 0x01028e13 A=3 B=2 | 0x01028e3c A=4 B=2
```

O diff também registra a sequência de `CreateInstance` (`clsid`, `rc`, objeto gerado, ponteiro do heap), o que localiza a divergência na chamada exata: no defeito antigo, tudo era igual por **1903 chamadas** e a diferença aparecia na criação do `RootForm`.
Investigar com esse diff foi o que revelou que o problema era scratch compartilhado entre sondas aninhadas, não comportamento do firmware.

## 14. O `.mod` não é comprimido (e a conclusão "o applet nunca chama o form" foi corrigida na seção 24)

`ZWHEEL_LLE_DUMP_MOD=/caminho.bin` grava a imagem carregada do `.mod` em `0x16000000`. Comparada com o arquivo, a imagem difere em **138 bytes**, todos no cabeçalho (`AEEMod_Load` reescreve ponteiros de entrada) — ou seja, o `.mod` BREW v1 da Z-Wheel **não é comprimido** e o código pode ser lido direto do arquivo.
A única ocorrência de `str Rx,[Ry,#0x580]` no arquivo (`+0x82844`) está **dentro de uma região de dados** (`andeq r0,r0,...` ao redor): é falso positivo. Não existe escritor estático de `pApplet+0x3580`.
[CORRIGIDO na seção 24] A instrumentação `[form-vt]` originalmente media zero chamadas ao form; o número estava errado porque a comparação ignorava o bit0 (Thumb) dos ponteiros da vtable. Com o `RootForm` acionado de fato, o form não é inerte.
O texto abaixo sobre o thunk do slot 3 continua valendo. O `RootForm::slot3` é só um thunk que tail-chama o callback de `form+0xc` com `form+0x10`, sem entregar o evento.

## 15. `ZEEBOMCP`: objeto real, 12 métodos, nenhum chamado

O `ZEEBOMCP` criado pelo applet é um objeto de APPS com 12 slots de código na vtable: `0:0x11085C5F 1:0x11085C71 2:0x11085C91 3:0x110860F1 4:0x1108622B 5:0x11086343 6:0x110863FD 7:0x11086467` (e `31..34` em `0x10C66xxx`, tipicamente `AddRef`/`Release`/`QueryInterface`).
Hook nos 12 ponteiros mede **zero** chamadas do applet ao MCP em todo o boot (`INFO:mcp-dispatch`) — o objeto é criado e abandonado, igual ao form.
Dirigir o MCP na mão (`ZWHEEL_LLE_DRIVE_MCP=1`) mostra a assinatura: slots 0–2 devolvem `0`/`1`, e slots 3–7 faltam por **leitura não mapeada dentro de getters internos de APPS** (`0x11086144`, `0x11086262`, `0x11085EB2`, `0x11085FD6`).
O slot 3 (`0x110860F0`) recebe `(this, AEEApplet*)`, aloca dois blocos de `0x80`, e chama `IShell::CreateInstance` (slot 2 da vtable de shell) por um veneer — mas antes depende de um singleton de APPS obtido em `0x11130294` → veneer → `0x10D469AB`, que devolve um ponteiro inválido no nosso ambiente.
Cadeia medida por trás desse ponteiro: `0x11130294` (veneer) → `0x10D469AB` → `0x10D43564` (outra tabela de veneers) → `0x105D1C48`, que pede um serviço por CLSID via `[vtable+0x14]` e devolve `[objeto+0x10]`; o objeto vem de `0x107DC0B8` → `0x107A06D0` → …
Tentei atalho e não funciona: emular `0x107DC0B8` devolvendo o contexto de app do harness **quebra o boot inteiro** (cai para 5 eventos, o applet nem cria o form). Ou seja, não é getter de singleton — é rotina genérica usada em muitos pontos.
Esse é o próximo ponto a atacar: prover o estado interno de APPS que o shell real inicializa (o global que essa cadeia lê), não substituir a função.

## 16. Bloqueio atual medido: quem pinta é o shell, não o applet

O applet chega ao estado inicial, conversa com o `IDisplay` do shell (dois `SetClipRect`/`GetClipRect`) e para aí: **zero** chamadas de desenho.
Não é um evento faltando. A varredura `ZWHEEL_LLE_EVT_SWEEP=1` dispara `HandleEvent` para todo `AEEEvent` de `0x00..0x30` e de `0x100..0x130` (com `wParam` 0 e 23), bombeando os timers entre cada um, e nenhum produz desenho.
O `HandleEvent` real do applet é `pApplet + 0x18` = `mod_code + 0x6b310`, e ele só reconhece `0x100`, `0x104`, `0x110` e `0x112`; os demais caem no caminho comum.
Conclusão de engenharia: o ciclo de pintura do RMUI pertence ao **shell** (form ativo → `Draw` → `IDisplay`), que este harness ainda não modela. O próximo passo é descobrir onde o `pApplet` guarda o form raiz e chamar o `Draw` do widget, ou implementar a lista de forms ativos do shell.
Segunda lacuna identificada: `0x0102fa3e` (fábrica de sinais, `ISignal`) **não** é fornecida por nenhum dos 7 `.mod` de ROM — foi por isso que a delegação falhou e o stub continua. É interface do shell e permanece sem documentação pública.

## 17. ICM real: o contrato que faltava, e o caminho de pintura aberto

O applet pede o ICM (`0x01011810`) uma vez, em `pApplet+0x28`, durante o boot. Medido: o construtor de APPS (`0x10CA68D0`) devolve **`rc=0` sem objeto** nessa primeira chamada.
Três chamadas depois, com três `ppObj` diferentes (`pApplet+0x28`, heap, stack), ele cria normalmente (`0x30049D20`, `0x30049E18`, `0x30049F10`) — o problema é **estado de boot**, não o endereço.
O harness repete a chamada quando o objeto não aparece (desligável com `ZWHEEL_LLE_NO_ICM_RETRY=1`). Efeito medido: ICM real (`0x30049CE8`), **5 objetos a mais** no boot (41 → 46) e `EVT_APP_START` completa.
Portão novo `icm-created` trava isso: sem a repetição ele fica `RED`.
Com o ICM real o `EVT_APP_START` entra na rotina de superfície em `tectoy.mod+0x65380`: chama `IDisplay` slot 16 (que devolve o bitmap do dispositivo), depois o slot 13 do bitmap com `0x280`×`0x1E0`, e grava **640 / 480 / 1280** em `form+0xB8 / +0xBC / +0xC0` (largura, altura, pitch RGB565).
Ainda não há `DrawText`/`DrawRect`: `draws` continua 1 (o desenho sintético do portão), então a fábrica de superfície monta o descritor e o desenho propriamente dito acontece depois.
Efeito colateral honesto: nesse caminho o applet abre `tt_dlqueue.db`, que não existe no pacote (é criado na primeira execução no aparelho) — entrou na lista de ausentes esperados do portão `vfs-deps`.

## 18. Canvas real e a medicao de que o applet nao desenha

O bitmap do dispositivo agora aponta para um canvas RGB565 real do harness (`0x2D000000`, 640×480×2): `IBMP_OBJ+0x08` = canvas, que é exatamente o campo de onde o código do applet copia o ponteiro de pixels (`tectoy.mod+0x65408`).
`INFO:canvas` conta os pixels escritos e `ZWHEEL_LLE_DUMP_BMP=arquivo.ppm` grava o canvas em P6.
Medição: **0 pixels** — o applet nunca escreve no canvas.
`INFO:display-slots` mostra o histograma de chamadas ao `IDisplay` em todo o boot + bateria: `0:4 1:3 16:1 18:3 19:3`. Ou seja, `DrawText`(5), `DrawRect`(6), `Blt`(7) e `Update`(8) **nunca** são chamados.
Dirigir o ICM real na mão (`ZWHEEL_LLE_DRIVE_ICM=1`) devolve `0x0E`/`0x14` na maioria dos slots (7, 8, 10, 11, 13 e 18 devolvem 0) e não eletiva widget nem desenha.
Forçar `pApplet+0x2C` = ICM (`ZWHEEL_LLE_FORCE_ICM=1`) faz os eventos OEM `0x7B00..0x7B16` voltarem 0 (tratados) em vez de 1, mas `pApplet+0x3580` continua 0 e nada é pintado.
Conclusão medida: com ICM real o applet executa mais caminho, mas o laço de pintura do RMUI não é acionado — o descritor de superfície é montado e abandonado.

## 19. Onde a superfície do applet vive — e que ninguém a usa depois

O construtor de superfície é `tectoy.mod+0x652FC` (`Surface(this, p1, p2, p3)`), chamado **uma vez**, de `tectoy.mod+0x6C7B8`, com `r0 = pApplet+0x2060`, `r1 = [pApplet+0x20] = IShell`, `r2 = [pApplet+0x24] = RootForm`, `r3 = [pApplet+0x14] = IDisplay`.
Ou seja: a superfície de desenho é **embutida no applet** em `pApplet+0x2060`, e o descritor anterior (`+0xA8` pixels, `+0xB8/+0xBC/+0xC0` largura/altura/pitch) é dela, não do form.
Vigia de leitura nessa faixa (`pApplet+0x2100..pApplet+0x2130`) durante `EVT_APP_START` e toda a bateria: **nenhuma leitura**. A superfície é construída e abandonada.
O chamador continua em `+0x6C7F8` chamando `0xBB80` (montagem de UI) e trata o retorno, mas o caminho seguinte nunca chega a pintar.
`INFO:shell-slots` fecha o quadro do contrato de shell usado pelo título: `0:74 1:15 2:6453 21:14 42:28` — só `AddRef`, `Release`, `CreateInstance` e dois métodos (21 e 42) são usados. Nenhuma chamada de timer, evento ou notificação de pintura.

## 20. IShell 21 e 42 não são canal de pintura

O slot 21 do `IShell` é chamado 14 vezes, sempre pelo helper `tectoy.mod+0x6A314` (retorno em `+0x6A39C`) com `(shell, 0, cls=0x01070798, evt=0x7B0A, wp=4, dwp=&local)`: o applet pergunta **a si mesmo** por uma interface e lê `local` se o retorno for diferente de zero. Não é notificação de pintura.
`HandleEvent(0x7B0A)` responde: `wp=4` devolve 1 e escreve um ponteiro de objeto em `*dwp` (`0x300278D8`), `wp=1` devolve 1 e escreve o nome `"pt  "`; `wp=0/2/3/5` devolvem 0 sem escrever. Comportamento idêntico com e sem ICM forçado em `pApplet+0x2C`.
O slot 42 é chamado 28 vezes só de `isql.mod` (`0x10FC4B2F`/`0x10FC4B43`, `(shell, &buf, 0x64|4)`), durante a inicialização do SQLite — plataforma, não UI.
Portanto o contrato de shell do título é só `CreateInstance` + um auto-pedido de interface + leitura de propriedade; o `INFO:sendevent` registra isso e `ZWHEEL_LLE_OEM_SWEEP=1` imprime o contrato de `0x7B0A` (`[oem-7b0a]`).

## 21. A inicialização do applet falhava em `DLQUEUE_Init` — e o roteiro avançou

O ponto onde a pintura morria não era UI: o `EVT_APP_START` encadeia passos de inicialização (`tectoy.mod+0x6C7B8` superfície, `+0xBB80` banco SQLite, `+0x19C7C` fila de download…) e cada um aborta o evento no primeiro erro, logando por `[obj+0x9C]` (um `dbgprintf`).
Os últimos saltos do `EVT_APP_START` (`ZWHEEL_LLE_TAIL=1`) caíam em `0x6C964`: `bl 0x19C7C` devolveu erro, e a mensagem no `.mod` é `DLQUEUE_Init: Could not open database` (`DLQueueDB.c`, linha `0x61`).
Causa: `tt_dlqueue.db` não existe no pacote e o `OpenFile` do harness só criava arquivo com bits `0x0C`; o SQLite do título abre o banco com `mode=2` e o journal com `mode=4`. A máscara de criação padrão passou a `0x0E` (empírica: o aparelho real cria esse banco na primeira execução; `ZWHEEL_LLE_CREATE_MASK` ajusta).
Efeito medido: banco aberto (`mode=2 HIT`, journal `mode=4 HIT`), `EVT_APP_START` percorre muito mais código, 41→58 objetos criados, eventos 14→20 e o título passa a usar `IShell` slots 19, 41 e 44, ausentes antes.
Três classes novas caem no stub e são o próximo bloqueio: `0x01006c02` (vizinha do `ZEEBOMCP` `0x01006c05`), `0x01035156` e `0x0106c411` (`INFO:stub-classes`).
Pixels no canvas continuam 0 e `IDisplay` continua `0:4 1:3 16:1 18:3 19:3`: o novo trecho ainda não chega à pintura.

## 22. Tabela de classes do firmware e o controle de sistema

As três classes que caíam no stub têm dono: `0x01006C02` é o "system control" (`tectoymain.c`: `ERROR: Failed to create system control`, aborta o evento), `0x01035156` é a TrueType typeface (`Unable to create instance of TrueType TYPEFACE`) e `0x0106C411` é a interface USB HID do `Joystick.c` (`Unable to create USB HID interface`).
O firmware tem uma **tabela de classes** em `APPS 0x10C3A018..`: registros de 16 bytes `{clsid, flags, 0, ctor}` (ICM `0x01011810`→`0x10CA68D1`, `ZEEBOMCP 0x01006C05`→`0x11085CB9`, `0x01006C02`→`0x10E9F93F`, `0x01006C01`→`0x10E9F93F`…). O harness passou a consultar essa tabela antes do stub (`[class-table]`), no lugar de ctor fixo por classe.
Efeito medido: o controle de sistema é criado (`0x300FD538`) e, pela primeira vez, o título agenda timers: `IShell` slot 11 (`SetTimer`) chamado 401 vezes.
Ainda restam no stub a typeface e o HID, e o `EVT_APP_START` continua terminando no mesmo ponto: `Tectoy.c: Couldn't create animation video form` (`tectoy.mod+0x6DEFC`, que chama o construtor em `+0x1910` com `(this+0x2c, this, shell, display)`).

## 23. `EVT_APP_START` devolve TRUE pela primeira vez

O último abortador era o form de vídeo de abertura (`AnimationVideo_Form.c`, `tectoy.mod+0x1910`), que tem dois passos que falhavam:
- `opening_low.gif`: o título pede `IShell` slot 19 (carregar imagem) com o nome do arquivo e só segue se vier um objeto. O arquivo existe no pacote; o harness devolvia 0. Agora o slot 19 devolve um `IImage` mínimo (família `F_IIMG`, sem decodificar nada) quando o nome está no VFS.
- `sounds_loading.wav`: pede a classe `0x0100550D` (mídia). Ela não está na tabela de sistema, mas há uma segunda região de registros com o mesmo formato `{clsid, flags, X, ctor}` em `APPS 0x113CD9F8` (`0x0100550D`→`0x11072EB9`, `0x01005503`, `0x01005509`, `0x0105F3A9`…). O harness consulta as duas regiões.
Com isso o `HandleEvent(EVT_APP_START)` devolve **1 (TRUE)**. Até aqui o gate `app-start` exigia `== 0`, que só era verdade porque o evento abortava no primeiro erro de init; o gate agora exige `== 1` e descreve a cadeia concluída.
Medido depois disso: `IShell` slot 36 usado 104 vezes (log `LCT_GetSystemMode = %d` em laço), `SetTimer` 298 vezes, `gl=1`.
Continua sem pintar: canvas com 0 pixels e `IDisplay` em `0:4 1:3 16:1 18:3 19:3`. Restam no stub a typeface (`0x01035156`) e o HID (`0x0106C411`).

## 24. Animação de abertura, `ISHELL_Resume` e uma correção importante

Sequência medida depois do `EVT_APP_START`:
- `AnimationVideo_Form` espera `IImage` do GIF de abertura notificar a conclusão (`IImage` slot 10 = `Notify(pfn, pUser)`); sem isso o timer de 1 s conta 30 tentativas e falha com `Failure waiting for image load to complete`. O harness agora dispara `pfn(pUser, IImage, AEEImageInfo{640,480,…}, 0)` depois do `EVT_APP_START`.
- O som de abertura usa a classe de mídia `0x0100550D`, cujo código real depende de áudio (DSP/codec) e devolvia `1` em `SetMediaData`. O harness a substitui por um `IMedia` nativo que devolve SUCCESS (`ZWHEEL_LLE_REAL_MEDIA=1` usa o código da ROM); é a única parte do caminho que deixa de ser ROM por ser hardware.
- Com o GIF e o som ok, o timer de 1 s leva a animação ao estado 3 (fim, quadro −1). Aí o form chama `IShell` slot 36 = `ISHELL_Resume(AEECallback*)` com `pfnNotify` em `+0x10` e `pNotifyData` em `+0x14`; o harness enfileira (sem duplicar o mesmo callback) e o executa no laço de tempo virtual (`ZWHEEL_LLE_VTIME_S`, padrão 20 s).
- O callback `tectoy.mod+0x1750` chama o RootForm pelo slot 6 da vtable.

**Correção:** as notas anteriores diziam que o applet chamava 0 métodos do RootForm. Era defeito da bancada: a vigilância comparava o endereço da vtable (com bit0 = Thumb) com o PC (sem o bit). Corrigido, o applet chama o RootForm 58 vezes (slots 1, 3, 6, 7, 21, 23, 24, 27, 28, 29), principalmente o slot 3 (eventos de form `0x800/0x801`, `0x5000`, `0x507B`…). O mesmo vale para a vigilância do `ZEEBOMCP`, que continua em 0 depois da correção. Gate novo `form-driven`.
Também some o `gl=1` antigo: a faixa de trampolins de `IEGL` capturava endereços acima dela (a nova família `IImage` caía lá).
Continua sem pintura: `IDisplay` em `0:4 1:3 16:1 18:3 19:3`, canvas com 0 pixels.

## 25. O slot 6 do RootForm pede duas classes que não saem do construtor

Depois da animação, o `RootForm` (slot 6, chamado por `tectoy.mod+0x1750`) pede ao shell `0x01006C01` (ctor `0x11267D05`) e `0x01011811` (ctor `0x10E98053`), ambas da tabela de classes do firmware, e as duas voltam com `rc=0` e **objeto NULL**, sem erro.
Diferente do ICM, repetir o construtor não ajuda (`ZWHEEL_LLE_TABLE_RETRY=1` mostra `rc=0 obj=0` de novo e custa ~2 s por tentativa).
`ZWHEEL_LLE_TRACE_CTOR=<clsid>` rastreia os saltos de dentro do construtor: o de `0x01011811` chama `0x10F3AD94(1)` e atravessa uma cadeia de inicialização de ~100 saltos até um laço em `0x1112FBFC..0x1112FC04` (`0x11166E98` lê `[0xFF000FF0]+0xA`, uma estrutura de contexto de tarefa) que se repete até o limite de instruções do `call_guest`.
Hipótese NÃO verificada: o construtor bloqueia esperando outra tarefa do firmware (espera por semáforo/mensagem) que o emulador não executa; se for isso, o caminho é dar ao harness um agendador mínimo de tarefas ou implementar essas duas classes nativamente. Falta confirmar qual valor o laço testa e quem o escreveria.
Estado: o título continua sem chamar `IDisplay` para desenhar.

## 26. O "bloqueio de tarefa" era defeito do harness; o que vem depois são asserts do firmware

A hipótese da seção 25 (construtor espera outra tarefa) estava errada. O laço em `0x1112FBFC..0x1112FC04` era causado pelo próprio harness:
- `0x1112FBD8` é a função de lock do kernel (`lock(id 0..7)`). O harness tratava `0x1112FC08` como se fosse entrada de função e fazia `finish(0)` (volta para `lr`), mas esse endereço é a instrução `bl 0x11166E50` no meio da função; `lr` ainda apontava para `0x1112FBFC` e o código girava para sempre. Agora essa instrução é apenas pulada (`K_MUTEX_3`).
- A mesma função desreferencia duas tabelas globais (`0x1145B520`, `0x1145B524`) que o boot do SO aloca e o harness não executa; elas eram NULL. O harness aloca duas tabelas de 8 palavras e grava os ponteiros.
- `0x10B40C92` é um log de eventos de diagnóstico do kernel (anel de 5 palavras) cujos ponteiros também são NULL; passou a ser no-op (`K_DIAG_EVENT`).
Efeito: a bancada cai de ~14 s para ~1,6 s, e as chamadas ao RootForm sobem de 58 para 84.
Os construtores de `0x01011811` e `0x01006C01` e a primeira chamada do ICM agora terminam em **semihosting `SYS_EXIT`** (`mov r0,#0x18; svc #0x123456`, razão `0x20026`): são asserts/abortos do firmware (`lr=0x10C9731F`, `0x11267D81`, `0x1041C310`). Ainda não sei quais condições os disparam; o ICM continua sendo criado na segunda chamada (`obj=0x301A9F00`).

## 27. O assert era "Divide By Zero" (taxa do relógio), e o canvas não pode ficar na pilha

- Os dois construtores saíam por `svc #0x123456` (semihosting `SYS_EXIT`) dentro do `ERR_FATAL` do firmware (`0x101D8090..0x101D80C0`), que imprime `"<tipo>: <mensagem>"` caractere a caractere. `[ERR_FATAL]` agora mostra a mensagem: `Arithmetic exception: Divide By Zero`.
- A divisão é a conversão ticks→ms em `0x10C9730C`, cujo divisor é `[0x11A75468+0xC]`. O setter dessa taxa (`0x10C9766A`, via veneiro `0x111300EC`) é chamado pelo init de tempo do SO em `0x1106DBBC` com `r0 = 1<<15`, ou seja **32768 Hz** (relógio de sono); o harness agora grava esse valor. É a evidência mais direta que tenho do valor, não uma medição em hardware.
- Com isso os construtores deixam de abortar, mas ainda não devolvem objeto (`obj=0`) e passam a girar numa lista ligada de contextos em `0x10E89240` (`[0x1142208C]`, encadeada por `+0x3c`, nós de ~0x168 bytes na pilha do guest). Os nós se acumulam (aninhamento crescente), ou seja, é uma recursão do firmware, ainda não explicada.
- **Defeito do harness corrigido:** o canvas estava mapeado em `0x2D000000`, dentro da pilha do guest (`0x2C000000..0x2E100000`). Quando essa recursão afundou a pilha até lá, o framebuffer encheu de dados de pilha e a bancada chegou a reportar `145077 pixels não-zero` sem que ninguém pintasse (ponteiros de código `0x10E8xxxx` e de pilha dentro do "frame"). O canvas foi movido para `0x34000000` e o relatório volta a `0 pixels`, que é o estado real. `ZWHEEL_LLE_CANVAS_WRITERS=1` mostra quem escreve no canvas e `ZWHEEL_LLE_DUMP_RAW` grava os bytes crus.
- Nenhum pixel foi pintado de verdade até aqui.

## 28. Pilha de ponteiros do contexto de tarefa e caminhos `~classe/`

- As classes `0x01011811` e `0x01006C01` exigem o SO inteiro (a recursão da seção 27) e nenhum dos dois devolve objeto. O harness agora responde `ECLASSNOTSUPPORT` (20) sem executar o construtor (`ZWHEEL_LLE_RUN_OS_CTORS=1` força o real). É uma escolha de escopo, não uma emulação: o título tem de lidar com a ausência.
- O callback de `ISHELL_Resume` (`tectoy.mod+0x1750`) caía em escrita não mapeada em `0x108E5B9E`: `top = [ctx+0x6C] + 4; *top = r4`, com `ctx = [tls+4]` e `[ctx+0x6C] == 0`. É uma pilha de ponteiros do contexto de tarefa que o boot do SO inicializa; o harness aponta `ctx+0x6C` para uma área real (`0x2F005000`).
- Pedidos de arquivo no formato `fs:/~0x01070798/tectoy_pt.brf` (o diretório do módulo da classe) não normalizavam; `norm_vfs` agora remove o prefixo `~0x…/`. Os `.brf` existem no pacote.
- Efeito medido: chamadas ao RootForm 84 → 300, eventos 19 → 39, `IShell` slot 19 ×3, slot 41 ×12; a bancada continua em ~1,8 s.
- Ainda 0 pixels e `IDisplay` inalterado (`0:4 1:3 16:1 18:3 19:3`). Pedidos que ainda caem no stub: `0x0102F67C` (×4, chamador `tectoy.mod+0x74FA4`), `0x01035156` e `0x0106C411`. A primeira chamada do ICM ainda termina em exceção em `0x1041C310`; a segunda funciona.

## 29. Terceira região de classes: família `0x0102F679..0x0102F681` e `0x01039989`

- `0x0102F67C` não é classe de módulo: está numa terceira tabela de registros `{clsid, 9, 0, ctor}` em **`0x10E24068`** (note: alinhada a 8, não a 16), com 11 CLSIDs (`0x0102F679..681`, `0x01030852/3`) todos com o mesmo construtor `0x103E20F5`, que é um `switch` por CLSID (código de `tectoy_ui_utils.c` pede a família 4 vezes). O harness agora varre também essa região (`0x10E23C08..`).
- O construtor pede ao shell a classe `0x01039989` (`lr=0x103E21E1`) e devolve `ECLASSNOTSUPPORT` (3) quando ela falta. `0x01039989` não aparece como registro de construtor em APPS nem em nenhum arquivo do pacote Infuse (varredura de 2778 arquivos: só um falso positivo dentro de um `.mp3`); em APPS só aparece em listas de CLSIDs, de modo que não sei qual módulo a implementa.
- Experimento `ZWHEEL_LLE_NULL_FONT=1`: responde `0x01039989` com o objeto nulo do harness (todo método devolve SUCCESS). O construtor passa a devolver `rc=0` (com o próprio objeto nulo), mas `IDisplay` continua sem desenho (`0:4 1:3 16:1 18:3 19:3`) e o canvas segue com 0 pixels. Portanto isso não é o que falta para pintar, e fica atrás de variável de ambiente.
- Stubs restantes: `0x01035156` (TrueType typeface) e `0x0106C411` (HID).

## 30. Recursos `.brf`: formato e `LoadResString`/`LoadResDataEx`

- Os logs do título (`LoadResStringEx fail for ID (%d)`, `Unable to launch z-pad intructions form: 6`) vinham de strings de recurso não carregadas. `IShell` slot 41 = `LoadResDataEx(file, id, type, pBuf, pnSize)` (com `pBuf == -1` só consulta o tamanho) e slot 17 = `LoadResString(file, id, buf, nSize)`; o título chama primeiro o 41 para saber o tamanho, aloca e chama o 17.
- Formato do arquivo de recursos (`.brf`/`.bar`, versão `0x11`), medido em `tectoy_pt.brf`: cabeçalho com `+6` = número de faixas, `+8` = offset da tabela de faixas, `+16` = offset da tabela de offsets, `+20` = número de recursos, `+28` = fim dos dados. Faixa de 8 bytes `{u16 tipo, u16 id inicial, u16 extra, u16 índice}` cobre os ids `[id, id+extra]` com índices consecutivos; a tabela de offsets tem **um `u32` por recurso** (o tamanho é a distância até o próximo offset). Tipo 1 = string (UTF-16LE com BOM `FFFE`), tipo 6 = imagem (`u16` tamanho do MIME, MIME, dados).
- O `bar_lookup` anterior assumia entradas de índice de 8 bytes (offset+tamanho) e comparava o id no campo errado; foi reescrito com o formato acima e o gate `bar-resdata` (`aeecontrols.bar`, id 4, 1818 B, `image/bmp`) continua passando.
- Efeito: os erros de z-pad desaparecem; chamadas ao RootForm 302 → 400, eventos 39 → 57.
- Nova falha: o callback do `Resume` lê memória não mapeada em `widgets.mod+0x113580D6`, uma rotina de layout de texto que percorre uma string de trás para frente com comprimento lixo (`0x52C0C76D`, que parece não inicializado). Origem do comprimento ainda não identificada.
- Ainda 0 pixels; `IDisplay` sem desenho.

## 31. `IFont::MeasureText` e `widgets.mif`

- O comprimento lixo da seção 30 vinha de `IFont` (slot 4, `MeasureText(pcText, nChars, nMaxWidth, *pnFits, *pnPixels)`): o harness devolvia sucesso sem escrever as saídas, e o layout de texto de `widgets.mod` (`0x11357FB2`, `[r5+0x1C]` é o objeto de fonte) usava o valor não inicializado. Agora o slot 4 escreve `pnFits` e `pnPixels` com uma **métrica placeholder** (célula fixa de 8 px por caractere; não existe motor de fonte).
- O falta de leitura some e aparece a próxima: a criação da classe de widget `0x01028E26` chama `IShell` slot 19 com `widgets.mif`, que não está nos dumps (`fs:/mif/widgets.mif` existe só como nome em APPS), e o construtor desreferencia NULL (`0x107A683A`, endereço `0x78`). Com `ZWHEEL_LLE_FAKE_MIF=1` (imagem vazia) essa falha some (e o gate `vfs-deps` passou a listar `widgets.mif` como ausente conhecido); é só um experimento, o arquivo real não foi obtido.
- Com isso, a classe mais pedida e ausente passa a ser `0x01039989` (12 pedidos, vinda do fabricante `0x103E20F5` da família `0x0102F679..681`), além de `0x01035156` (typeface) e `0x0106C411` (HID). O módulo XIP `qcsans_ttf` não atende `0x01035156` nem `0x01039989` (é tentado antes do stub).
- Ainda 0 pixels e `IDisplay` sem chamadas de desenho (`0:4 1:3 16:1 18:3 19:3`).

## 32. O que é `0x01039989`

- O fabricante `0x103E20F5` (família `0x0102F679..681`) faz, para cada CLSID, `obj = IShell::CreateInstance(0x01039989)`, `QueryInterface(obj, 0x0101EB0B, &p)` e chama `p->vtbl[3](tabela, tamanho, 0)`, onde `tabela` e `tamanho` são dados embutidos em APPS (`0x10FF889C`/`0x1918`, `0x10FEFA0C`, `0x10FEFB60`…, um par por CLSID). Pelo desenho é o carregamento de uma fonte a partir de dados da ROM; chamo de "motor de fontes" só como hipótese de trabalho.
- `0x01039989` também aparece como **IID** aceito por um `QueryInterface` de APPS em `0x10987CE0` (junto com `0x0101EB0B` e `0x0102D080`), ou seja, o mesmo id é usado como classe e como interface; não achei o construtor dela em tabela nenhuma de APPS nem no pacote.
- Com `ZWHEEL_LLE_NULL_FONT=1` (objeto nulo) o fabricante devolve sucesso, então ele não é mais o bloqueio; mas o caminho de pintura continua sem chamar `IDisplay` (`0:4 1:3 16:1 18:3 19:3`), e o canvas continua com 0 pixels.
- Fica em aberto: qual evento ou chamada faz o RootForm repintar. Os 380 disparos de timer e os 400 métodos do form (esse número é o teto da medição `[form-vt]`, não do boot) não levam a `DrawText`/`FillRect`/`Update`.

## 33. A animação de abertura "termina" e o texto só é medido, nunca desenhado

- `ZWHEEL_LLE_WATCH=0xADDR[:len]` loga as primeiras escritas numa faixa com PC/LR; aplicado ao estado do formulário da animação (`user+0x2c`) mostra a sequência `0 → 1 → 2 → 3`: carregando, carregado (notify do `IImage`), tocando e **terminou**. O estado 3 é o fim normal (`tectoy+0x16A8`, quando o quadro atual passa do total devolvido pelo `IMedia`, que o harness deixa em 0), não necessariamente uma falha como o rótulo antigo dizia (rótulo corrigido).
- No estado 3 o título agenda por `ISHELL_Resume` o callback `0x16001750`, que aciona o RootForm slot 6 e dali a criação das telas seguintes (`CreateInstance` de `0x01028E47`, `0x01028E3F`, `0x01028E2A`, `0x0103BD08`, ICM…). `INFO:resume` mostra 2 callbacks na fase de tempo virtual.
- Contadores novos: `INFO:IBitmap-slots` (`1:2 2:1 13:1`, nenhuma escrita de pixel) e `INFO:IFont-slots` (`0:21 1:32 2:48 4:900 5:66`): o layout mede texto 900 vezes (`MeasureText`) e consulta métricas 66 vezes, mas ninguém desenha. `IDisplay` segue em `0:4 1:3 16:1 18:3 19:3`.
- Antes de a tela seguinte ser montada o título tenta `SendEvent` do evento privado `0x7B0A` com `wParam=2` ao CLSID do próprio applet (`0x01070798`) e registra `SendEvent to get Tectoy Font failed`; o harness responde 0. O que deveria responder (e devolver o objeto de fonte do título) ainda não está identificado.
- `IMedia` do harness passa a escrever o ponteiro de saída também no slot 12 (consulta de interface do callback do GIF).

## 34. Quem responde ao evento `0x7B0A` com `wParam=2`: a cadeia termina no typeface

- `ZWHEEL_LLE_TRACE_7B0A=1` rastreia a entrega: `HandleEvent` do applet (`0x16000E1C`) → despachante `0x1606B310` → RootForm slot 3 (forms) → o `switch` do applet em `0x1606BD4C`, e o caso `wParam==2` em **`0x1606BEBC`**. Ele só trabalha se `dwParam != 0` e `[r5+0x4B8]` e `[r5+0x4BC]` (campos do applet) forem não nulos; senão cai em `0x1606B640` e devolve 0, que é o que o título loga como `SendEvent to get Tectoy Font failed`.
- Esses campos são os objetos de fonte do título. Eles dependem do objeto de typeface que o applet pede em `tectoy+0x6CC80` (`CreateInstance(0x01035156)` gravado em `pApplet+0x34B8`) e que hoje cai no stub (`Error(3): Unable to create instance of TrueType TYPEFACE`).
- A classe `0x01035156` não é do módulo `qcsans_ttf`: o `CreateInstance` dele só reconhece `0x0103FB4B`, `0x0103FB4C` e `0x0105A1F8` (lido dos literais de `0x10BEE650`), e o próprio módulo (`0x10BEE260`) e outro código de APPS (`0x10E0B4D8`) a **consomem**, pedindo-a ao shell. Não encontrei o construtor dela em nenhuma tabela de APPS nem no pacote.
- Conclusão: o caminho de texto depende de uma classe de sistema (typeface TrueType) cuja implementação ainda não localizei. Sem ela não há objeto de fonte, o evento `0x7B0A/2` falha e nenhum texto é desenhado. A próxima etapa é achar essa implementação (provavelmente em APPS, registrada por um mecanismo diferente das três tabelas conhecidas) ou fornecer uma classe nativa mínima.

## 35. O typeface vem do módulo `btfe`, que também é XIP

- Strings de APPS (`fs:/mod/btfe/btfe.mod`, `fs:/mif/btfe.mif`, `BTFE BrewDC::UpdateGlyphDib: …`, `BREW Truetype Font Extension`) mostram que a extensão TrueType se chama **btfe** e que `qcsans_ttf` é só o módulo de dados de fonte que ela usa. O `btfe.mod` também está no ConstFile do `1.1.2_APPS.bin` (XIP, prefixo de 8 bytes), mas a lista de módulos da bancada tinha só 7.
- Com `btfe` na lista (`AEEMod_Load` real: `code=0x10A19F80`, `CreateInstance=0x10A52F4D`, `rc=0`) o gate `romfs-constfile` passa a exigir **8** módulos XIP, e:
  - `0x01035156` (typeface) e `0x01039989` deixam de cair no stub e o título deixa de logar `Unable to create instance of TrueType TYPEFACE` e `SendEvent to get Tectoy Font failed`;
  - `IFont::MeasureText` do harness cai de 900 para 10 chamadas (o layout passa a medir pelas fontes reais).
- Novo pedido ao stub: **`0x010551D0`** (5 vezes), além de `0x0106C411` (HID). `widgets.mif` continua ausente (`0x01028E26` falha sem `ZWHEEL_LLE_FAKE_MIF=1`).
- Ainda 0 pixels e `IDisplay` sem desenho (`0:4 1:3 16:1 18:3 19:3`): a próxima falta é a classe `0x010551D0`.

## 36. `0x010551D0` é o `IDisplay`; o `GetDestination` do btfe corrompia o objeto do BrewDC

- `0x010551D0` é pedida pelo construtor do `BrewDC` do btfe (`0x10A202xx`, mensagem `Unable to create IDisplay needed to create IDIB for bliting glyphs`): é a classe do próprio `IDisplay`. O harness passa a devolver `IDISP_OBJ` (`ZWHEEL_LLE_NO_BTFE_DISPLAY=1` volta ao stub). Os pedidos ao stub caem para só `0x0106C411` (HID).
- Com isso o título consegue obter as fontes (`0x1601F0B4` acha a fonte na tabela do applet), mas o objeto devolvido tinha o primeiro campo `1` em vez da vtable e o `AddRef` caía em `0x1606BF4C`. Causa: o btfe chama o **slot 4 do `IDisplay`** (`0x10A20024`, `blx [vtbl+0x10]` com `r1=&var` de pilha) como `GetDestination(this, IBitmap**)`, enquanto o harness tratava o slot 4 sempre como `MeasureTextEx` e gravava `1` em `*[sp]` (lixo de pilha que por acaso apontava para o objeto). O slot 4 agora trata `r1 >= 0x1000` como `GetDestination` e escreve `IBMP_OBJ`.
- Próxima falha: widgets chama a `QueryInterface` do btfe (`0x10A203DA`) com `this = 0x2F002400` (o `IDisplay` do harness, que não é um `BrewDC`) e lê `this+0x10`/`this+8` (`0x10A203EC`, `0x11354DD6`). Ou o canvas dos widgets guarda o `IDisplay` onde esperaria o `BrewDC`, ou o `QueryInterface` do `IDisplay` do harness devolve o próprio objeto onde deveria devolver outro. Ainda não distingui.
- `IDisplay` passa a receber slots 3 e 4 (`0:5 1:3 3:1 4:1 16:1 18:3 19:3`); ainda sem desenho e com 0 pixels.

## 37. O slot 3 do `IDisplay` é registro de ouvinte, e o harness apagava a própria vtable

- A falha da seção 36 não era a `QueryInterface`: um **sentinela** novo (`[SENTINELA]`, confere `[IDISP_OBJ] == IDISP_VT` a cada despacho de trampolim) mostrou `[IDISP_OBJ] = 4` na primeira chamada de `ISHELL_Resume` depois do `IDisplay` slot 3. Quem apagava a vtable era o stub `GetFontMetrics` do harness: o código de widgets (`0x11354DD0`) usa o slot 3 como `(this, struct*)` (registra um ouvinte no `IDisplay` obtido pela `QueryInterface` do `BrewDC`), e o stub gravava `12` e `4` em `r2`/`r3`, que ali eram ponteiros, e `r3 = IDISP_OBJ`.
- Correção: o slot 3 só é métrica quando `r1 < 0x1000` (valor de `AEEFont`); com `r1` ponteiro devolve 0 sem escrever. Mesma regra já aplicada ao slot 4 (`GetDestination`).
- Efeito: as duas falhas de leitura somem (sobra só a exceção da primeira chamada do ICM) e o `IDisplay` passa a receber `0:16 1:15 3:12 4:5 16:1 18:3 19:3`, ou seja, os widgets agora registram ouvintes e pedem o destino. Chamadas ao RootForm voltam a 400 (teto da medição) e eventos 57.
- Ainda 0 pixels: não há `DrawText`/`FillRect`/`BitBlt`/`Update` no `IDisplay` nem escrita em `IBitmap` (`1:2 2:1 13:1`).

## 38. O ouvinte do `IDisplay` é um `AEECallback`; as mensagens do z-pad sumiram

- O argumento do slot 3 do `IDisplay` é um `AEECallback` (`{pNext, pfnCancel, pfnNotify=0x11354159, pNotifyData=widget}`), um callback de um tiro que o display chama quando atualiza. O harness agora o enfileira como um `ISHELL_Resume` (`ZWHEEL_LLE_NO_DISPLAY_CB=1` desliga). `0x11354159` só reprograma um timer interno do widget (`ISHELL` slot 3 com `0x172`) e não desenha: `INFO:resume` passa a 14 callbacks, sem novas falhas, e o `IDisplay` segue sem desenho.
- Depois do btfe os logs `Couldn't create z-pad instruction form (3)` e `Unable to launch z-pad intructions form` deixaram de aparecer; sobra apenas `Unable to create USB HID interface` (`0x0106C411`).
- Chamadas do applet ao RootForm (histograma por slot, boot + bateria): slot 3 (`HandleEvent`) 69, slots 23–29 (widgets) ~270, slots 4/5/6/7/9 poucas. Nenhuma delas leva a `DrawText`/`FillRect`/`Update`; o próximo passo é achar quem, no RootContainer, decide pintar (invalidação, `Show`/ativação do formulário ou um evento de repintura que o harness não envia).

## 39. A primeira chamada do ICM depende de chamadas ao SO (svc e `udf`)

- A exceção `UC_ERR_EXCEPTION` em `0x1041C310` da primeira chamada do ICM (`0x01011810`, ctor de APPS `0x10CA68D1`) é um `svc #6` num stub do firmware (`0x1041C308`: `mov ip,sp; mov sp,r4; mov lr,pc; svc #6; pop {r4,pc}`). O `r4` vem de um TCB nulo (`0xFFFFFFE0`). O chamador está em `0x109651BE` (Thumb), com `lr`/pilha de retorno `0x109651C1`.
- O harness não tem SO. O `svc #6` agora restaura `sp = ip`, devolve `r0 = 0` e segue no `pop` (`ZWHEEL_LLE_NO_SVC6=1` desliga). É uma suposição sobre a semântica (retorno vazio), não um comportamento medido.
- Em seguida o ctor chama dois stubs de SO por instrução indefinida (`udf #0xfa55`) em `0x11166E90` e `0x11166EAC` (este após `mvn ip,#0xe3`); devolvem 0 (`ZWHEEL_LLE_NO_UDF_SYSCALL=1` desliga). Também suposição.
- Próximo bloqueio: `0x103B4AE0` lê `[tabela+8]` (`tabela` é uma global em `0x103B4D84` ainda a zero) e acessa o endereço `0xC`, ou seja, uma tabela de tarefas/threads do SO que o init de SO real preencheria. A primeira chamada do ICM continua terminando em falha e o `oem-init` continua sem escrita nos campos do applet.
- Os resultados de desenho não mudaram: 0 pixels, `IDisplay` sem chamadas de desenho. O `PASS` da bancada se mantém.

## 40. Tabela indexada do SO: a primeira chamada do ICM deixa de falhar

- `0x103B4AD0` devolve `[[0x1145B50C] + id*8 + 4]` (ou `[0x1145B508]` para `id == 0`), com a global `0x1145B504` na imagem de dados de APPS (`{0x80000000, 0x80000000, 0}`); o ponteiro em `+8` fica nulo porque o init do SO não roda. O harness aloca 0x200 bytes zerados em `0x2F004500` e grava o ponteiro em `0x1145B50C` (conteúdo real desconhecido; só a forma do código sustenta isso).
- Com isso, com `ZWHEEL_LLE_FAKE_MIF=1`, o boot inteiro roda **sem nenhum `[FAULT]`** (antes sobrava a exceção do ICM). O ICM responde `rc=0` já na primeira chamada.
- O aviso `INFO:oem-init` ("nenhuma escrita nos campos") está desatualizado: o tracer de escritas mostra `pApplet+0x28`/`+0x2c` sendo gravados. Fica para revisão.
- Continuam: 0 pixels, `IDisplay` sem desenho (`0:16 1:15 3:12 4:5 16:1 18:3 19:3`), 400 chamadas ao RootForm (teto da medição).

## 41. Eventos extras e o que o RootForm realmente é

- `ZWHEEL_LLE_EXTRA_EVENTS="evt:wp,..."` envia eventos adicionais ao applet antes da bateria. `EVT_APP_RESUME`/`SUSPEND`/`BROWSE_URL`/`MESSAGE`/`CONFIG` (3, 2, 4, 5, 6) e a varredura `ZWHEEL_LLE_EVT_SWEEP` (0..0x30 e 0x100..0x130, `wParam` 0 e 23) não produzem nenhum desenho nem escrita no canvas.
- O `HandleEvent` do RootForm (slot 3, `0x104269DF`) é um repassador: se `[this+0xC]` (função de tratamento instalada) for não nulo, chama-a com `r0 = [this+0x10]`; senão devolve 0. Vários slots da vtable (`0x10428C39`, `0x10428C3F`, `0x10428C79`) são corpos mínimos (`return 0`/erro). Ou seja, o RootForm é um invólucro de eventos e a pintura não parte dele.
- O applet aciona o RootForm só pelos slots 0, 1, 3, 4, 5, 6 (`r1=1`, `r2` = o próprio ponteiro do slot) e 7 (via forms) e 24/26/28/29 (widgets, `tectoy+0x42DB0..0x42E14`). Não há slot de pintura chamado pelo título.
- Hipótese ainda sem verificação: a pintura da Z-Wheel é feita pelo próprio `tectoy.mod` sobre a superfície `pApplet+0x2060` (a bancada já observa leituras ali) e não pelos widgets; isso explicaria 0 pixels mesmo com widgets e fontes de pé. O próximo teste é procurar em `tectoy.mod` quem escreve nessa superfície (`+0xA8` pixels, `+0xB8/+0xBC/+0xC0` largura/altura/pitch).

## 42. A Z-Wheel pinta por GL/EGL; a cobertura mostra o que roda

- `ZWHEEL_LLE_COV=lo:hi` registra os PCs distintos executados na faixa e imprime `INFO:cobertura` com os trechos contíguos. É a ferramenta para saber quais funções de um módulo o boot alcança.
- Superfície do título (`pApplet+0x2060`, ctor `0x160652FC..0x16065444`, `640x480`, pitch `0x500`, pixels em `0x34000000`): só o ctor executa; nenhum outro método da região `0x16064000..0x16068000` roda. Os strings do módulo (`eglGetDisplay failed.`, `eglInitialize failed.`, `eglChooseConfig failed.`, `eglCreateContext failed, Error %d.`, `eglMakeCurrent failed.`, `eglSwapIntervalOES`, `Error rendering stage!`) mostram que o desenho da Z-Wheel é um renderizador GL/EGL, não 2D por `IDisplay`/`IBitmap`. Isso é coerente com `gl=0` e com nenhuma chamada de desenho no `IDisplay`.
- **Correção:** a função em `0x16033CD4` (frame de `0x2C` bytes, aloca dois blocos de `0x50` bytes em `applet+0x35C8/0x35CC`) **não** é a inicialização de EGL: ela chama `0x16078338(IShell, "downloadspeed.cfg", &obj)` (leitura de configuração de velocidade de download, `Shop_Form.c` ao lado). Estar perto dos strings do `eglGetDisplay` era coincidência de layout. Nenhuma instrução de `tectoy.mod` que eu consiga resolver (`ldr`+`add pc`, `add/sub rX,pc,#`, palavra absoluta) referencia os strings de EGL; o ponto de entrada do renderizador GL continua desconhecido.
- O harness respondia `IGL`/`IEGL` falsos para os CLSIDs `0x0102F679`, `0x0102F681` e `0x01030852`, mas esses três pertencem à família de dados de fonte (seção 29). A interceptação agora só vale com `ZWHEEL_LLE_LEGACY_GL_CLSIDS=1`; sem ela esses ids vão para a tabela de classes de APPS. Nada mudou na bancada (`PASS`, `gl=0`): ninguém os pede no boot atual.
- Novo no log: `Failure while invoking ICM_GetSSInfo, with error: %d` (`0x16059778`): `tectoy+0x596A0` chama `ICM->vtbl[0x70/4](icm, buf, 0x340)` e recebe erro; o título segue com o valor padrão `0x6E`.

## 43. Fatos de referência sobre o desenho (e o que falta no LLE)

- Fonte: a documentação do emulador HLE irmão (só como referência de fatos, nada de código copiado) descreve a Z-Wheel assim: o palco 3D (`CreateStageWidget`) desenha em GL ES num pbuffer de 640x330 e entrega pixels RGB565 por `eglGetColorBufferQUALCOMM`; ele pede as classes `0x01028E14` (OwnerDrawWidget do roller) e `0x01028E05`; o jogo registra retornos de desenho nos widgets (slot 16) e o conteúdo dos formulários pendura-se em itens `>= 0x5000` do acessador `0x01028E51`.
- No nosso boot LLE o título **nunca pede** `0x01028E14` nem `0x01028E05` nem nada de EGL (lista completa de CLSIDs pedidos no boot: `0x0102FA3E` x23176, `0x01028E35` x26, `0x01001003` x24, `0x0103BD08` x17, `0x01012786` x17, `0x01028E2A` x16, `0x01028E19` x11, `0x010370A6` x10, `0x010551D0` x5, `0x0102C4E8` x5, `0x01028E3F` x5, `0x01001011` x5, e o resto com 4 ou menos). Ou seja, a montagem do menu principal e do palco não é alcançada: `tectoy+0x22D00..0x23400` tem cobertura zero.
- Como o LLE tem o `widgets.mod` real (XIP), a pintura dos widgets existe; o que falta é (a) a montagem do menu chegar ao palco/OwnerDraw e (b) algo que dispare o desenho do contêiner raiz. A ordem natural de trabalho: descobrir onde a montagem do menu para (cobertura de `tectoymain.c`) e só depois o gatilho de pintura.

## 44. A montagem da primeira tela acontece; os widgets de texto não têm método de desenho

- Depois do `0x16001750` o título monta a tela seguinte: formulários `0x01028E47`/`0x01028E3F`, widgets de texto `0x01028E2A` com modelo `0x0103BD08` e fonte `0x01012786`, textos de `tectoy_pt.brf` (ids 1049, 1178 via `tectoyli.brf`…), imagens do `.brf`, e leituras de `tt_prefs.db`/`tt_dlqueue.db`. Em cada texto o título pede a fonte por `0x7B0A` (agora com sucesso, `0x301D8888`, objeto do btfe com vtable `10A1F8FB 10A2041D 10A203D9 …`). Ou seja: o menu inicial **é** montado; o que não acontece é a pintura.
- `ZWHEEL_LLE_DRAW_SWEEP=<clsid>` chama cada slot 4..40 da vtable do último objeto desse CLSID como `Draw(this, canvas, 0, 0)` (canvas = primeira `0x01028E13`) e mostra quais slots mexem nos contadores de `IFont` (`DrawText`) e `IDisplay`/`IBitmap`. Para `0x01028E2A` a vtable tem só 14 slots (`1135BD59 11354AD1 1135BFCD 1135BF01 1135C0CD 113541BD 1135BEA5 11354C55 1135BEC1 1135C141 11353E0D 11354A29 1135BEAD 11354C85`): AddRef, Release, QI, HandleEvent e dez métodos de propriedades. Nenhum chamado dessa forma desenha.
- Conclusão provisória: o desenho dos widgets não é um método da vtable do widget de texto; deve haver um desenhista externo (o contêiner/ canvas, ou a classe do modelo/decorador) que percorre a árvore e chama o `DrawText` da fonte. Esse percurso é o que precisa ser disparado.
- `LCT_GetSystemMode` é lido 379 vezes (o byte global `[0x1016573F-relacionado]` vale 0) pelo `HandleEvent` do título; não é laço travado, e sim uma leitura por evento.

## 45. Canvas, invalidação e uma correção sobre o histograma do RootForm

- `0x01028E13` (vtable `11344CA1 11344DCD 11344D99 11344CAB 11344E15 11344CC9 11344E25 11344CDF 11344E3B`, com os textos `Root`/`theme.bar` no objeto) é um **repassador de display**: `[this+0xC]` é o objeto interno (o `IDisplay`); os slots 4, 5 e 6 repassam para os slots 14, 19 e 18 do `IDisplay`. É o canvas que os formulários usam e por isso o `IDisplay` recebe os slots 14/18/19.
- O callback do ouvinte do display (`0x11354159`) faz `0x11354178` (reprograma o estado do widget) e `0x1135BF74`, que é uma **invalidação**: monta um `AEERect {0, 0, [w+0xC], [w+0x10]}` e chama `pai->vtbl[3](pai, widget, &rect, 0)`, com `pai = [widget+0x14]`. A invalidação sobe pela árvore até quem trata no topo; o código do contêiner raiz que recebe isso e decide pintar é o que ainda não identifiquei.
- Correção: o histograma de chamadas ao RootForm da seção 41 e o `[form-vt]` casam só pelo `pc` igual ao ponteiro de método; funções de arquivo do título (`tectoy+0x42D70..0x42E28`: abre, lê tamanho e dados de um `IFile`) também aparecem nele. Os slots 24/26/28/29 atribuídos ao RootForm são, em parte, leituras de arquivo e não chamadas à vtable do formulário. A conclusão de que o título não chama método de pintura do RootForm continua válida, mas os números por slot devem ser lidos com essa ressalva.
- O `ZWHEEL_LLE_DRAW_SWEEP` com `0x01028E3F` mostrou que o slot 5 do contêiner da barra é `AddChild` (assinatura `(this, filho, posição, args)`), não `Draw`; varrer slots com `(this, canvas, 0, 0)` altera o estado e não serve para achar o desenho.

## 46. Primeiro desenho real: a repintura do contêiner raiz roda

Três defeitos do harness impediam o contêiner raiz dos widgets de pintar:

- **`ISHELL` slot 11 tem duas formas.** O contêiner raiz agenda a repintura com `shell->vtbl[11](shell, 0, &cb)`, onde `cb` é um ponteiro de heap para um `AEECallback` (`cb+0x10` = função `0x11351759`, `cb+0x14` = o contêiner). O harness só conhecia `SetTimer(ms, pfn, user)` e registrava o endereço do `cb` como se fosse código. Agora, com `r2` em heap (`0x30000000..0x33FFFFFF`), ele lê `pfn`/`user` de `cb+0x10/+0x14` (`ZWHEEL_LLE_NO_TIMEREX=1` desliga). O timer `0x11351759` passa a aparecer na lista (`x86 (0ms)`).
- **Slot 22 do `IDisplay`.** A repintura (`0x11351758`) chama `display->vtbl[0x58/4]` e pula o quadro se ele devolver 0 (`beq 0x1135181e`). O stub devolvia 0 para slots desconhecidos; agora o slot 22 devolve 1 (`ZWHEEL_LLE_DISPLAY_S22_ZERO=1` volta ao antigo).
- **Numeração do `IDisplay`.** Os widgets usam o índice "SDK+1", não "SDK+2": `DrawRect` = 5 (`r1` = retângulo, `r2` = `RGB_NONE` `0xFFFFFFFF`, `r3` = cor de preenchimento), `Update` = 7 (uma chamada por repintura, 269 no boot), `SetClipRect` = 18, `GetClipRect` = 19. O stub trata os slots 5..19 como 6..20 (e o slot 4 com `r1` pequeno como `DrawText`); `ZWHEEL_LLE_DISPLAY_NOSHIFT=1` volta ao mapeamento antigo. O gate `framebuffer-sink` passou a chamar os slots 18 (recorte) e 5 (`DrawRect`) do firmware. Os contadores de `INFO:display-slots` mostram o slot cru.
- **Extent do contêiner raiz.** `ZWHEEL_LLE_ROOT_EXTENT=1` grava 640x480 em `+0x10/+0x14` do contêiner raiz na primeira invalidação (experimento: o extent chega 0 e a invalidação sai por largura 0, `0x113514D0`); com o resto corrigido, o boot padrão já pinta sem essa variável.

Resultado medido (boot padrão, sem variáveis): `1367 desenho(s), 1843200 pixel(s), 269 frame(s) via IDisplay::Update`, `PASS` (`draws=1368 timers=183 eventos=61`). O `.ppm` (`ZWHEEL_LLE_DUMP_PPM=<caminho>`) mostra só o retângulo vermelho do autoteste do sink sobre fundo preto: os desenhos dos widgets são preenchimentos pretos (`r3 = 0`), e nenhum texto/imagem chega ao framebuffer (`textos=0`; `IFont` slot 3 e `IDisplay` `BitBlt` não são chamados). `INFO:canvas` (0 pixels em `0x34000000`) e o framebuffer do harness são buffers diferentes: o primeiro ainda não é alimentado.

## 47. Cor do `DrawRect` e conteúdo dos quadros

- `DrawRect` usa `RGBVAL` do BREW (`0xRRGGBBAA`) e `RGB_NONE = 0xFFFFFFFF` (sem preenchimento). O stub antigo usava `r3 & 0xFFFF` (cor errada). Agora converte para RGB565 (`R>>3<<11 | G>>2<<5 | B>>3`) e ignora `RGB_NONE`; o gate `framebuffer-sink` passa `0xFF000000` (vermelho).
- `ZWHEEL_LLE_DUMP_UPDATE=n:caminho` grava o framebuffer no n-ésimo `IDisplay::Update`; `ZWHEEL_LLE_DUMP_PPM=caminho` grava o final.
- Conteúdo medido: os `Update` 1, 2 e 5 mostram a tela **toda branca** (`0xFFFFFF00` em `DrawRect` do contêiner raiz, depois de quatro limpezas pretas por quadro) e o 50 mostra tudo preto; o `.ppm` final é preto com o retângulo vermelho do autoteste. Ou seja, a sequência hoje é fundo branco e depois fundo preto, sem texto nem imagem: o GIF `opening_low.gif` é entregue por `IImage` (slots 0/1/4/5, sem decodificação no harness) e o texto passa por `IDisplay` slot 4 (7 chamadas) sem produzir `textos`.
- Um quadro (3º `Update`) são: `Update`, `SetClipRect`, consulta do slot 22, quatro `DrawRect` pretos (`0x1133BA2B`), recortes aninhados (`0x1133E801/E815/E975`, `0x11344CDB/E37`) e um `DrawRect` `0xFFFFFF00`.

## 48. O primeiro texto desenhado é uma mensagem de erro (e a causa)

- O primeiro `DrawText` real (`IDisplay` slot 4, `r1 = 0x8000`, `r2` = texto, `r3` = nº de caracteres, `x`/`y` em `[sp]`/`[sp+4]`, chamado por `0x113572FD`) desenha `Não foi possível inicializar.` em (204, 232). O critério do stub para distinguir `DrawText` de `GetDestination` passou de `r1 < 0x1000` para `r1 < 0x10000000` (ponteiros de pilha/heap continuam sendo `GetDestination`).
- Essa string é o id 1002 de `tectoy_pt.brf`. Quem a pede é a rotina `0x1607051C` (`ShowMessage(this, id)`), chamada de `0x1606EE48` depois de `Couldn't create z-pad instruction form (3)` e `Unable to launch z-pad intructions form: 3` (mensagens de depuração do título). O erro 3 é `ECLASSNOTSUPPORT`: a tela de instruções do Z-Pad cria a classe de widget `0x01028E26`, que pede `widgets.mif` (ausente dos dumps) e cai no stub.
- Com `ZWHEEL_LLE_FAKE_MIF=1` (trata `widgets.mif` como imagem vazia) o erro some, o título desenha `Z-Pad` e o boot termina sem `[FAULT]`. Sem a variável há 12 `[FAULT]` nos callbacks de ouvinte do display (`0x11354159` lê `[0]` de um widget incompleto, `0x11354190`).
- O harness só registra o texto (`INFO:frame-draws ... 2 texto(s)`); não há rasterização de glifos, então o `.ppm` continua preto. Ferramentas: `ZWHEEL_LLE_TRACE_STR=1` imprime quem pede cada string (`[show-msg]`, `[str-caller]`), `ZWHEEL_LLE_TRACE_S4`/`TRACE_FRAME`/`TRACE_DISP` imprimem os argumentos do `IDisplay`.

## 49. Primeiro quadro com conteúdo (`FAKE_MIF=1`, `Update` #268)

- Com `ZWHEEL_LLE_FAKE_MIF=1` os `Update` 267 e 268 já trazem a tela de instruções do Z-Pad: fundo cinza (`DrawRect` `0xD0D0D000` em 640x480 → RGB 213/210/213), o título `Z-Pad` em (286, 62) (o stub marca cada caractere com 7 px de bloco branco; não há glifos), e um retângulo alto e fino (x ≈ 330, y ≈ 111, até depois da borda inferior) com contorno escuro e uma linha vermelha à esquerda (o autoteste do sink também deixa um retângulo vermelho).
- O retângulo alto vem de extents sem sentido: há `DrawRect` com `x=100 y=21 cx=1696 cy=0` e `y=12053`, ou seja, larguras/alturas de widgets calculadas com `IFont::MeasureText` placeholder (8 px por caractere) e `IFont` métricas inexistentes; é o próximo defeito a corrigir (o `AEEFontInfo`/`GetFontMetrics` do btfe).
- Reproduzir: `ZWHEEL_LLE_FAKE_MIF=1 ZWHEEL_LLE_DUMP_UPDATE=268:/caminho/q.ppm ./test_zwheel_boot_lle` (o `DrawText` verboso mostra o número do `Update`).

## 50. De onde vêm os extents absurdos (diagnóstico parcial)

- Cada borda de widget sai como quatro `DrawRect` de uma linha (`lr=0x1133BA2B`, fill `0`, frame `RGB_NONE`); o `DrawRect` verboso agora imprime `lr`. O retângulo gigante é `x=100 y=21 cx=1696 cy=12032` (e `y=12053`, `x=1796`, `x=-636`): um widget de texto cujo texto é a mensagem longa de 884 B (id 1108 de `tectoy_pt.brf`, 442 caracteres, as instruções do Z-Pad).
- `ZWHEEL_LLE_TRACE_FONT=1` mostra as chamadas ao `IFont` do harness (`0x2F002A00`): slot 5 é `GetInfo(this, AEEFontInfo*, nSize=4)` (o stub devolve ascent 12, descent 4, de `lr=0x11357555`), e slot 4 é `MeasureText(this, texto, nChars, maxLargura, &nCabem, &nPixels)`; a medição da mensagem longa chega com `nChars = 0x1B0` e `maxLargura = 0x7FFFFFFF` (sem quebra de linha), de `lr=0x113576E9`. Com 8 px fixos por caractere a largura medida é 3456 px, e a altura 12032 = 752 linhas de 16 px não decorre disso; portanto a altura vem de outra conta do widget (quebra de linha com largura de coluna errada, ou métrica de linha), ainda não identificada.
- Hipótese (não verificada): a quebra de linha do widget de texto chama `MeasureText` de novo com a largura da coluna e depende do `nCabem` devolvido; um `nCabem` que ignora espaços/limites de palavra (o stub devolve `min(n, maxLargura/8)`) pode gerar quase uma linha por caractere. O próximo teste é registrar as chamadas de `MeasureText` com `maxLargura` finita e ver a sequência de `nChars`.

## 51. A hipótese da quebra de linha cai

- `ZWHEEL_LLE_TRACE_FONT=1` agora também imprime `[IFont measure]`: no boot todas as medições chegam com `maxLargura = 0x7FFFFFFF` (largura natural), uma por texto (`n` = 9, 14, 2, 5 e 432, repetidos no segundo quadro). Não há medição com largura de coluna; logo o widget de texto **não** faz quebra de linha por `MeasureText` e o `nCabem` do stub não explica a altura 12032. A hipótese da seção 50 está descartada.
- O retângulo gigante passa por: rotina de borda do widget (`0x1133E7F7..E821`, que calcula o retângulo a partir de insets assinados de 8 bits lidos do estilo do widget, `0x11348AA4`/`0x1133BA06`) → repassador do canvas `0x11344FB1/FC9` → `IDisplay` `DrawRect`. Ou seja: o tamanho sai dos dados de estilo/tema do widget, que o módulo de widgets lê de `widgets.mif`. Com `FAKE_MIF=1` o arquivo é uma imagem vazia, então esses campos ficam com lixo; é provável (não verificado) que o retângulo absurdo seja consequência do arquivo ausente e não de um defeito do harness.
- Sem o `widgets.mif` real não há como validar o layout dos widgets; esse é o limite atual desse caminho. A bancada guarda `ZWHEEL_LLE_TRACE_FONT` e um `[bigrect]` (pilha de retorno) para quem tiver o arquivo.

## 52. O retângulo absurdo tem forma de ponteiro do harness (evidência parcial)

- `ZWHEEL_LLE_TRACE_STYLE=1` imprime, a cada passagem pela rotina de borda (`0x1133E7F6`), os registradores `r4..r7` e os bytes de `sp+0x10..0x70`. O bloco `sp+0x40` guarda o `IDisplay` (`0x2F002400`) e `sp+0x44` o retângulo base.
- Nas passagens normais o retângulo base é razoável (`0,0,640,480`, `0,0,640,15`, `0,0,640,50`…). Nas duas passagens do widget de texto longo ele é `{x=100, y=21, 0x06A0, 0x2F00}`: os dois últimos `int16` são, byte a byte, `a0 06 00 2f`, isto é, o valor de 32 bits `0x2F0006A0`, que cai no mapa de objetos/trampolins do harness (`0x2F000000..0x2F03FFFF`). Outro caso: `0x2F000778` (`78 07 00 2f`).
- Leitura: o retângulo do widget está sendo montado com um ponteiro do harness no lugar de `cx`/`cy` (os `int16` altos/baixos de `0x2F0006A0`). Isso aponta para um valor devolvido por um método que o stub implementa com um endereço (por exemplo, um método do `IFont`/`IBitmap`/`IImage` que devolve ponteiro onde o widget espera dimensões) e não para dados de estilo ausentes; a conclusão da seção 51 ("provável consequência do `widgets.mif` ausente") fica, portanto, **em aberto**.
- Pendente: descobrir quem grava `0x2F0006A0` no widget `0x30201350` (o `ZWHEEL_LLE_WATCH` do endereço do campo ainda não foi apontado para o offset certo).

## 53. Correção da seção 52: não é ponteiro do harness

- `ZWHEEL_LLE_WATCH_VAL=0xVALOR` (escritas de 32 bits com esse valor, ou de 16 bits com a metade baixa) mostrou que `0x6A0` e `0x2F00` são gravados **separadamente** como dois inteiros de 32 bits em `widget+0x2C/+0x30`, por `0x1135C06C/06E`, que é um `SetExtent(this, AEESize* p)` (`[this+0xC] = p->cx; [this+0x10] = p->cy`, depois notifica o pai). A coincidência com `0x2F0006A0` era só a leitura de dois `int16` adjacentes (`cx` baixo, `cy` alto de um `int32` mal interpretado pelo meu rastreador). Não há ponteiro do harness no retângulo; a hipótese da seção 52 está **errada**.
- O que os dados mostram: em todas as chamadas de `SetExtent` observadas (3 widgets com `cx` = 0x280, 0x6A0 e 0x778) a altura `cy` é a mesma constante `0x2F00` (12032). Uma altura idêntica em widgets de larguras diferentes é um limite padrão para "altura sem restrição" no cálculo de preferência de tamanho, não a altura de um texto; os `cx` vêm da largura natural do texto (212 caracteres x 8 px = 1696 para o texto de 432 caracteres, quebrado em duas linhas de ~216, e 0x778 = 1912).
- Origem de `0x2F00` e de quem passa esse `AEESize` a `SetExtent` (chamador em `0x1134B097`) ainda não foi lida; o próximo passo é decodificar o cálculo de preferência de tamanho do contêiner (`GetPreferredExtent`) e ver se `0x2F00` é uma constante do módulo ou vem de um valor de configuração (tema/`widgets.mif`).
- Rastreadores: `ZWHEEL_LLE_TRACE_STYLE=1` agora também imprime `[extent-in]` (extent de entrada da rotina de borda) e `[size-write]` (código e registradores no `SetExtent`).

## 54. A causa do `0x06A0 x 0x2F00`: `IImage::GetInfo` sem preencher a estrutura

- O cálculo de tamanho preferido do widget (`0x1134ABB8`) chama `[widget+0x5C]->vtbl[4](obj, &sp+4)` e lê `cy` em `sp+6` e uma largura em `sp+0xC`. O objeto era o `IImage` do harness (`0x2F003F00`, `fn = 0x2F010E10`): o slot 4 (`GetInfo(this, AEEImageInfo*)`) não escrevia nada, então o widget lia lixo de pilha — `0x06A0`/`0x2F00` são pedaços de endereços do harness deixados por chamadas anteriores. A seção 53 estava certa em que `SetExtent` grava dois inteiros, e a seção 52 estava parcialmente certa sobre o vazamento do harness (não era ponteiro de objeto, era resíduo de pilha).
- Correção: o slot 4 do `IImage`, quando chamado do módulo de widgets (`lr` em `0x113xxxxx`), preenche a estrutura com zeros (12 bytes: o chamador só reserva `sp+4..sp+0xF`; com 16 bytes a gravação apagava o `r4` salvo e o boot mudava de fluxo, `eventos=27`). `ZWHEEL_LLE_IMG_INFO_SIZE=WxH` testa outro tamanho e `ZWHEEL_LLE_NO_IMG_INFO=1` volta ao comportamento antigo. Chamadas do título (GIF de abertura) continuam sem preencher. Tamanho 0x0 é suposição: sem decodificador não há dimensões reais.
- Resultado (`FAKE_MIF=1`): sem retângulos gigantes; o `Update` #283 mostra só fundo cinza (306840 px) e o título `Z-Pad` (360 px, bloco de 36x10); `PASS` com `draws=1504 eventos=57`. O texto longo (432 caracteres) deixou de aparecer porque o widget agora tem extent vazio.
- `ZWHEEL_LLE_TRACE_STYLE=1` imprime também `[pref-h]` e `[pref-call]` (objeto e função chamados no cálculo de tamanho).

## 55. Tamanho não nulo para o `IImage` dos widgets muda o fluxo (em aberto)

- Com `ZWHEEL_LLE_IMG_INFO_SIZE=16x16` ou `600x300` (e `FAKE_MIF=1`) o boot termina sem `[FAULT]`, sem erro de depuração novo e sem classe em stub além de `0x0106C411`, mas com `eventos=19`, `timers=240` e **nenhum texto** (`textos=0`), contra `eventos=61`/`textos=2` com tamanho 0x0. Ou seja, quando o widget de imagem acredita ter uma imagem com tamanho, o título segue outro caminho e não chega à tela de instruções do Z-Pad.
- Não há como escolher o tamanho certo sem o formato de `widgets.mif` e sem o decodificador de imagens; por isso o padrão fica em 0x0 (documentado como suposição) e o caso não-nulo fica como pergunta aberta: qual chamada ao `IImage` (`Start`/`Draw`/`SetParm`, slots 4..12) o widget faz depois de ler o tamanho, e o que o título espera como resposta.

## 56. Por que o tamanho não nulo muda o fluxo: a animação de abertura nunca termina

- Com `ZWHEEL_LLE_IMG_INFO_SIZE=16x16` o `INFO:anim-form` fica em `estado=2` (tocando) com `quadro=16` e o timer `0x160014ac` (300 ms) se repete 131 vezes até o fim da bancada; com tamanho 0x0 o estado vai para 3 ("terminou ou falhou", `quadro=-1`) depois de 3 disparos e o título segue para a tela de instruções. O `16` do quadro é o valor devolvido por `GetInfo` (o título lê a informação do GIF de abertura pelo mesmo wrapper de widgets): ele passa a acreditar que há uma imagem animada e espera que o decodificador avance os quadros.
- Ou seja, o caminho padrão (0x0) é o caminho de **falha silenciosa** da animação: o boot só prossegue porque o harness não entrega imagem. Para um caminho real de sucesso o harness precisa (a) fornecer o GIF `opening_low.gif` com `AEEImageInfo` verdadeiro (largura, altura, nº de quadros, animado) e (b) chamar o callback registrado em `IImage::Notify` (slot 10, `0x1603D484`) a cada quadro, no tempo do GIF, e uma última vez ao terminar. Sem esse decodificador/temporizador a animação de sucesso não pode ser exercitada.
- Pendente: ler o cabeçalho do GIF no VFS (dimensões, nº de quadros e atrasos por bloco de controle gráfico), fixar o formato de `AEEImageInfo` usado pelo wrapper (campo de quadros, `cxFrame`) e implementar `Notify` por quadro; só então comparar o fluxo com o caminho de falha.

## 57. O GIF de abertura é estático; `GetInfo` agora devolve o cabeçalho real

- `opening_low.gif` (30123 B, `GIF89a`) tem **um único quadro**: tela lógica 640x480, tabela de cores global de 256 entradas (`0xF7`), um bloco de controle gráfico com atraso 0. Não é animação; a seção 56 supunha vários quadros.
- O `16` de `quadro=16` na seção 56 vinha de `cxFrame` ≠ `cx` na estrutura devolvida (`info[4]` zerado ou 16 contra `cx=16`...): o wrapper trata `cxFrame != cx` como GIF com vários quadros. Com `cx = cxFrame = 640` (imagem estática) a animação termina (`estado=3`) e o fluxo é o do caminho completo (`eventos=57` com `FAKE_MIF=1`, `61` sem).
- O `GetInfo` do `IImage` chamado de widgets agora lê o cabeçalho de `opening_low.gif` no VFS (`cx`, `cy`, `nColors`, `cxFrame = cx`) e só devolve zeros se o arquivo não existir; `ZWHEEL_LLE_IMG_INFO_SIZE=WxH` (agora também com 256 cores e `cxFrame = W`) continua como experimento. O layout `{cx, cy, nColors, bAnimated, cxFrame}` em `int16` é inferido (o `cxFrame` em `+8` e o `cy` em `+2` são os campos que o código lê).
- Medido, boot padrão (`FAKE_MIF=0`): `PASS draws=1483 timers=169 textos=2 eventos=61`, 286 `Update`; com `FAKE_MIF=1`: `draws=1543 timers=192 textos=2 eventos=57`. A animação deixou de ser "falha silenciosa": o estado 3 é agora a conclusão de uma imagem estática.

## 58. Primeira imagem real na tela: o GIF de abertura

- O wrapper de widgets configura o `IImage` por `SetParm` (slot 5): `nParm 8` = `IDisplay` de destino (`r2 = 0x2F002400`), `nParm 1` = origem (0, 0), `nParm 0` = tamanho (640 x 480), e então chama o slot 3 com `r1 = 0xFFFFFFFF`, `r2 = x`, `r3 = y`: `DrawFrame(this, nFrame = -1 (atual), x, y)`. Os nomes dos parâmetros e do slot 3 são inferidos pelos argumentos.
- O harness agora tem um decodificador mínimo de GIF (`gif_decode_first`: LZW de 12 bits, paleta global/local, entrelaçamento, só o primeiro quadro) e, no slot 3 do `IImage`, copia o `opening_low.gif` (640x480) para o framebuffer em `(x, y)`; `ZWHEEL_LLE_NO_GIF_DRAW=1` desliga. O log verboso mostra `[GIF] DrawFrame 640x480 em (0,0) (update #N)`; no boot isso acontece nos `Update` 9, 26 e 64 (o `Update` 9 ainda é o fundo liso; o `Update` 10 já mostra a imagem completa, 256 cores).
- Resultado visual (`ZWHEEL_LLE_DUMP_UPDATE=10:/caminho/q.ppm`), conferido por um modelo de visão: fundo branco, "Bem-Vindo ao zeebo!", o botão redondo com a bandeira do Brasil, a frase "Conecte-se a um mundo de jogos, internet e conteúdos educacionais." e três botões (`jogue`, `navegue`, `aprenda`). É a tela de boas-vindas da Z-Wheel, desenhada pelo caminho de código real do firmware (repintura do contêiner raiz → `IImage` → framebuffer). A captura não entra no repositório (arte proprietária).
- `PASS: draws=1486 timers=169 textos=2 eventos=61`.

## 59. Texto rasterizado e a tela do Z-Pad sobre a boas-vindas

- `tools/cpp/font8x12.h` é uma fonte bitmap provisória 8x12 (Latin-1, 32..255) gerada com a fonte padrão do Pillow (licença HPND); só serve para o `DrawText` do harness e não é a fonte do dispositivo (a do dispositivo vem do btfe/TrueType, que ainda não é rasterizado). O avanço é 8 px por caractere, igual ao `MeasureText` placeholder.
- `IDisplay` raw slot 10 é `SetColor(this, tipo, RGBVAL)` (tipo 1 = texto); o harness guarda a cor do texto (padrão preto) e o `DrawText` a usa, com recorte do `SetClipRect`. O bloco branco anterior foi substituído pelos glifos.
- `Update` 285 (`FAKE_MIF=1`): sobre o GIF de boas-vindas aparece a tela de instruções do Z-Pad, com o título `Z-Pad` em texto legível; ainda há o retângulo vermelho fino (borda do widget de imagem vazia) e o texto longo de instruções continua ausente (extent do widget vazio, seção 54). `PASS: draws=1556 timers=192 textos=2 eventos=57`.

## 60. Um objeto `IImage` por `LoadImage`

- `LoadImage` agora devolve um objeto por chamada (`0x2F005800 + 0x10*n`, mesma vtable do `IImage`) e o harness guarda o caminho de cada um; `ZWHEEL_LLE_ONE_IMAGE=1` volta ao objeto único. `GetInfo` devolve o cabeçalho do `opening_low.gif` só para o objeto do GIF (0x0 para `widgets.mif` falso e para `tectoy_pt.brf`), e `DrawFrame` só copia o GIF no objeto do GIF; o `Notify` registra o objeto que o pediu.
- O layout de `AEEImageInfo` no `GetInfo` continua `{cx, cy, nColors, ?, cxFrame}` com `cxFrame` em `+8` (confirmado de novo: a ordem `{cx, cy, cxFrame, nFrames, nColors}` usada no `Notify` deixa a animação em `estado=2`, `quadro=2`, e o boot sem texto; o callback do `Notify` usa outra estrutura).
- Resultado: `FAKE_MIF=1` e `0` seguem o mesmo fluxo (`estado=3`, `textos=2`); `PASS draws=1546 eventos=57`. O texto longo (432 caracteres) é medido, mas não gera `DrawText`; o título `Z-Pad` sim. Hipótese (não verificada): o texto longo é desenhado pela fonte do btfe (glifos em bitmap por um `IBitmap`/`BrewDC`, depois `BitBlt`), e não pelo `DrawText` do `IDisplay`.

## 61. `widgets.mif` falso passa a ser o padrão

- O boot sem `widgets.mif` termina na mensagem de erro `Não foi possível inicializar.` (seção 48), que o dispositivo real não mostra: o arquivo existe lá (o nome aparece em APPS como `fs:/mif/widgets.mif`) e só falta nos dumps. Por isso o harness agora trata `widgets.mif` como imagem vazia **por padrão** (suposição declarada); `ZWHEEL_LLE_NO_FAKE_MIF=1` reproduz o comportamento sem o arquivo (erro e 12 `[FAULT]` nos callbacks de ouvinte). `ZWHEEL_LLE_FAKE_MIF=1` continua aceito e não faz mais nada.
- Padrão: `PASS draws=1546 timers=192 textos=2 eventos=57`, 286 `Update`, `Z-Pad` legível sobre a boas-vindas. Os mutantes (`SWAP_HEAP_FILEMGR`, `SEEK_RETURNS_OFFSET`, `NO_XIP_DELEGATION`) continuam vermelhos e `test-clean-hygiene` verde.
- Rastreador novo: `ZWHEEL_LLE_TRACE_BTFE=1` imprime chamadas ao `IDisplay`/`IBitmap`/`IFont`/`IImage` vindas do btfe e dos widgets. No boot o btfe faz só 3 chamadas ao `IDisplay` (slot 4, `GetDestination`) e nenhuma de desenho: o texto longo não passa pelo btfe nem pelo `DrawText`; os 4 widgets de texto restantes (9, 14, 2 e 432 caracteres) são medidos mas não desenhados (extents de largura ou altura 0 em `SetExtent`).

## 62. Por que o texto longo não é desenhado: os contêineres da tela do Z-Pad ficam com extent 0x0

- Rastreadores novos em `ZWHEEL_LLE_TRACE_STYLE=1`: `[set-extent]` (cada `SetExtent` de widget, com o CLSID aproximado), `[container-setextent]` (entrada do `SetExtent` do contêiner, `0x1134B08C`, com tamanho e `lr` de quem chama), `[add-child]` (`AddChild`, `0x113411B2`, com extent do pai e do filho) e `[form-show]`.
- Os widgets de texto `0x01028E2A` recebem tamanhos preferidos razoáveis (por exemplo 161x27, 30x29, 69x28, 112x29), mas os contêineres `0x01028E19` da tela do Z-Pad (`0x30201738`, `0x3027DC68`, `0x3028BE18`, `0x30347370`…) recebem `SetExtent` **0x0**, e os frames `0x01028E36`/imagem `0x01028E26` onde está o texto longo ficam com largura negativa (-70, -63, -20) — largura disponível menos preferência, com a disponível em 0.
- Quem chama esse `SetExtent` 0x0 é o título (`tectoy+0x754A0`, `0x7F874`, `0x7F91C`): ele faz `obj->GetExtent(&r)` (`vtbl[5]`) e em seguida `obj->SetExtent(&r)` (`vtbl[7]`) com o mesmo valor; ou seja, só reaplica o extent que o contêiner já tem, que é 0. Na primeira tela o título dá o tamanho explícito (640x480, `lr=0x16001CA8`/`0x1603D528`); para a tela do Z-Pad ninguém dá 640x480 aos contêineres: o formulário (`0x301AE128`, filho do contêiner raiz `0x30040E30`, que tem 640x480) é adicionado ao raiz por `0x10429113` (forms) sem receber `SetExtent`.
- `AddChild` (`0x113411B3`) não força relayout. Falta saber qual chamada do forms/widgets deveria propagar o extent do raiz ao formulário novo (candidatas: um `SetExtent` do formulário no `Show` ou um relayout pendente por `ISHELL_Resume`/timer que o harness não entrega). O `[form-show]` mostra que `+0x74/+0x76` do `RootForm` são 0 (origem, não tamanho; o retângulo de tela é lido por `GetClipRect` e já vale 640x480).
- Pendente: ver o que o forms (`0x10429…`) faz ao empilhar um formulário (`Push`) e se a rotina de `Show` do formulário chama `SetExtent`; testar chamar `SetExtent(formulário, 640x480)` na mão, no harness, depois do `AddChild` do raiz, para ver se o texto longo e os botões aparecem.

## 63. Experimentos de extent que não resolveram (código descartado)

- Forçar `0x0 -> 640x480` no `SetExtent` do contêiner `0x01028E19` (`0x1134B08C`, no momento da chamada do título): os contêineres passam a ter 640x480, mas os widgets de texto do mesmo painel continuam com largura negativa (-70/-63/-20) e nenhum texto novo é desenhado (`draws` +4). A largura negativa não vem só do pai `0x01028E19`: o pai real do painel é o contêiner `0x01028E3F` (`0x301AE128`), adicionado ao raiz (`0x01028E51`, 640x480) por `0x10429113`, e esse contêiner nunca recebe `SetExtent`.
- Chamar `vtbl[7]` do objeto adicionado ao raiz não é `SetExtent` para a interface do formulário (devolve `0x11341695`, que retorna um ponteiro: parece `QueryInterface`/`GetWidget`), e `vtbl[7]` do objeto base de `0x01028E3F` (`0x1134118F`) não passou pelo `SetExtent` de widget (`0x1135C060`). Faltou identificar qual slot é `SetExtent` de `0x01028E3F`.
- Chamar o guest de dentro de um hook de código derruba o Unicorn (`core dumped`); chamadas adiadas para o retorno de `call_guest` de profundidade 0 funcionam. Todo esse código foi descartado; o que resta são só os rastreadores da seção 62.
- Próximo passo concreto: desmontar a vtable de `0x01028E3F` (ler os ponteiros em `[0x301AE128]`) para achar o slot de `SetExtent` (o que chama `0x1135C060`), e testá-lo com o adiamento acima.

## 64. A vtable de `0x01028E3F` não é a interface de `SetExtent`

- `ZWHEEL_LLE_TRACE_STYLE=1` imprime também `[vtable-filho]`, `[vtable-base]` e `[vtable-raiz]` no momento em que o raiz adota um formulário. O objeto base de `0x01028E3F` (`0x30346998`) tem 10 slots: `113407D1 1135C955 1135C935 113412B5 11341427 113411B3 11341669 1134118F 1135CA01 1135C87D`; o filho adicionado ao raiz (`base + 0x1C`) tem outra vtable (`11339AA1 11339AB1 11339AA9 11341199 11341711 1134109D 11341069 11341695 …`).
- O slot 7 do base (`0x1134118F`) é um thunk (`this += 0xC8`, chama `0x1135C4B8`), e `0x1135C4B8` compara `r1` com `0`/`[r0]` e chama `0x1135C320`: tem forma de `QueryInterface`/busca de interface, não de `SetExtent` (por isso a chamada de teste da seção 63 devolveu 0 sem tocar em extent). Também `0x113411B2` (o "AddChild" das seções 62/63) usa `this + 0xC8` e `0x1135C320` com `r1`/`r2` como seletores: provavelmente é `QueryInterface`-like com índice/posição e não `AddChild` puro. Os nomes das seções 62/63 ficam como "inferidos" para esse endereço.
- O contêiner `0x01028E3F` da primeira tela (`0x300FDC38`) também nunca recebe `SetExtent`; só o `0x01028E19` filho recebe 640x480 do título. Logo o layout dos filhos de `0x01028E3F` não depende de um `SetExtent` do próprio contêiner, e a hipótese "falta um `SetExtent` no formulário" (seção 62) está enfraquecida: precisa de uma segunda explicação (por exemplo o extent vir do `0x01028E19`/`0x01028E36` pais, ou de uma propriedade/estilo lida por `0x1135C320`).
- Próximo passo: ler `0x1135C320` e `0x1135C4B8` (o que buscam em `this + 0xC8`) e descobrir de onde `0x01028E36`/`0x01028E26` tiram a largura disponível (o `-70` do texto longo: `-70 = largura - 70`?) em vez de procurar um `SetExtent` ausente.

## 65. Correção da seção 64 e a origem do `-70`: tamanho dos PNG dos recursos

- **Correção:** `0x1135C320` é uma busca em lista circular (`r1` = 0/1 primeiro, -1 último, senão o nó de chave `r1`), e `0x113411B2` é de fato `AddChild` com posição/referência; o "QueryInterface-like" da seção 64 estava errado (ver também o thunk de `+0xC8`, que só ajusta o `this` para o subobjeto da lista de filhos).
- **O `-70`:** o título (`tectoy+0x7F850`) pergunta o extent do widget de imagem irmão (`GetExtent` = `GetPreferredExtent` `0x1134ABB8`, que lê `IImage::GetInfo`) e dimensiona o texto por `largura/2 - 70` e `altura` conforme a imagem (`mvn #0x45`, `sub #0x14`...). Com imagem 0x0 resultava `-70 x 10`.
- Os pedidos de `LoadImage` (raw slot 19) são na verdade `LoadResImage(arquivo, id)`: `r2` = id do recurso (`tectoy_pt.brf` ids 5029/5008/5050, que só existem em `tectoyli.brf`; `widgets.mif` ids 0xCB/0xCC). O stub agora lê o PNG do recurso (tipo 6: o `u16` de tamanho do MIME **inclui os próprios 2 bytes**; dados = PNG) no `.brf` pedido ou, na falta, em `tectoyli.brf`, e devolve largura e altura do `IHDR` em `GetInfo` (sem decodificar os pixels): 5029 = 39x25, 5008 = 576x313, 5050 = 282x269.
- Efeito: o texto longo passa a ter extent 218x286 (visível) com 218x644 (rolagem); o painel é 576x313 e a barra lateral 12x286. `PASS draws=1546 textos=2 eventos=57`. Ainda só `Z-Pad` é desenhado: o texto longo não gera `DrawText`; falta ver por quê (recorte/ordem de pintura) e decodificar os PNG para pintar o painel (a barra aparece com o contorno vermelho do widget vazio).

## 66. Quais widgets de texto são pintados

- Rastreadores novos (`ZWHEEL_LLE_TRACE_STYLE=1`): `[text-draw]` (entrada do `Draw` do widget de texto `0x01028E2A`, `0x11356E80`, chamado de `0x11354099`), `[text-paint]` (rotina de desenho de linha `0x11357118`, com recorte e `x, y` em `r2, r3`) e `[cont-slot 3/4]` (slots 3 e 4 do contêiner `0x01028E3F`, que recebem retângulo e são invalidação, não desenho).
- No boot só 4 widgets de texto têm o `Draw` chamado (`0x301AE700`, `0x30254D00`, `0x3034A460`, `0x30382D88`, dois por tela do Z-Pad) e só dois chegam ao `DrawText` (os de `Z-Pad`, com `x=286, y=62`, recorte `(286,62)-(355,90)`). Os demais widgets de texto, incluindo o de 432 caracteres, nunca têm o `Draw` chamado, embora agora tenham extent válido (218x286).
- Hipótese (não verificada): o percurso de pintura dos filhos de `0x01028E3F` depende das posições dos filhos, que o próprio contêiner calcularia ao ser dimensionado (`SetExtent` de contêiner de layout), e nenhum contêiner `0x01028E3F` recebe `SetExtent` no boot (nem o da primeira tela). Os `Draw` que ocorrem são dos widgets que o título posiciona à mão. Para testar: descobrir qual interface de `0x01028E3F` implementa `SetExtent` (o slot 7 da vtable do filho `base+0x1C` devolve `this+0x64`, não é setter) e chamar com 640x480 no retorno de `call_guest` de profundidade 0.

## 67. O texto longo aparece: `IImage` slot 12 (GetInfo de 12 bytes)

- A hipótese da seção 66 (posições dos filhos) estava errada. O `Draw` do widget de texto longo (`0x11353E0C`) **era** chamado, mas o recorte do canvas dos widgets (`0x301ADFC0`, `GetClipRect` = `0x11344CC9`) voltava `(0,0,0,0)` e a interseção `0x1134B25C` esvaziava todas as linhas. O recorte do rolagem (`0x1135A370`) intersecta o retângulo do conteúdo `{x, y, [r4+4], [r4+8]}`, onde `r4` é o cache de imagem do widget (`{IImage*, cx, cy, nFrames}`); `[r4+4]` vinha com lixo de heap (`0x181A37AE`).
- Esse cache é preenchido por `0x1135A544`: chama o `IImage` slot 12 com `r1 = buffer`, `r2 = 12` (`GetInfo` de 12 bytes, inteiros de 32 bits `{cx, cy, ?}`), divide `cx` pelo nº de quadros e guarda em `[r4+4]`. O stub tinha o slot 12 só como QueryInterface do GIF e não escrevia nada. Agora o slot 12 com `r2 == 12` escreve `{cx, cy, 0}` do PNG do `.brf` (zeros para `widgets.mif` e GIF); `ZWHEEL_LLE_NO_IMG_INFO=1` desliga.
- Resultado: `textos=2 -> 24`. As instruções reais do Z-Pad aparecem: "Como controlar seu Zeebo usando o controle Dragon: ...", "Para navegar e selecionar itens na tela, use os botões direcionais (d-pad) ou a alavanca analógica esquerda.", "Para escolher um item, seleci...". `PASS draws=1568 timers=197 textos=24 eventos=57`.
- Problemas visíveis no `Update` 285 (conferido por modelo de visão): a quebra de linha está errada (as linhas se repetem e os `x` caem: 330, 140, -101...), o texto é branco sobre cinza (o painel PNG de fundo não é desenhado), os acentos saem como `?` (a conversão para a bitmap Latin-1 usa o texto UTF-8 do log; verificar os glifos) e o corte à direita é do recorte de 268 px.
- Rastreadores novos: `ZWHEEL_LLE_TRACE_INTERSECT=1` (`[intersect]`, `[draw-clip-src]`, `[scroll-clip]`) e `[textwidget-draw]` em `ZWHEEL_LLE_TRACE_STYLE=1`.

## 68. Por que as linhas saem repetidas: as larguras vêm do motor TrueType real

- O widget de texto desenha o **parágrafo inteiro** em cada linha visual, deslocando o `x` para a esquerda pelo início da linha e deixando o recorte do widget esconder o resto. No parágrafo 1 (52 caracteres) os `x` são 330, 140, -101 (deslocamentos 190 e 431); no 2 (111 caracteres) 330, 179, -51, -192, -419, -602 (151, 381, 522, 749, 932). Os deslocamentos **não são múltiplos de 8 nem de 7**, ou seja, não vêm do `MeasureText` do stub (8 px/caractere) nem do `IDisplay` (`nChars*7`, nunca chamado como medida: as 29 chamadas do slot 4 são `GetDestination`).
- As larguras vêm do motor de fonte real: o `btfe` abre `tectoy.ttf` (`[OpenFile] 'tectoy.ttf' -> HIT`, depois de `fontsize.map` ausente), a fonte é Helvetica LT (1000 unidades/em, 388 glifos) e o `qcsans_ttf` também roda de XIP. A altura de linha 23 e os tamanhos 19/27/28/29 dos widgets sugerem corpo de 16 a 20 px (com 20 px a linha `usando o controle Dragon: ` mede 240 px, perto do deslocamento 241; com 16 px `Como controlar seu Zeebo` sem espaço final mede 189, perto do 190; os dois não fecham com o mesmo corpo, então o tamanho exato continua desconhecido).
- Consequência: o `DrawText` do harness, que usa a fonte bitmap 8x12 com avanço de 8 px, mostra trechos errados em cada linha (texto repetido, cortado no meio das palavras). Para o texto sair legível o harness precisa usar as mesmas larguras do motor: opções (a) FreeType (headers em `/usr/include/freetype2`) com `tectoy.ttf` do VFS e o corpo que o motor usa; (b) obter do próprio `btfe` (chamada ao guest dentro do tratador do `DrawText`, que é um `svc` e pode reentrar) a largura/glifos. Falta descobrir de onde o corpo da fonte vem (`fontsize.map` ausente: padrão do motor, ou o argumento `r1 = 0x1B` de `get-font`).

## 69. Texto com a fonte real: corpo 21 px e recorte por linha

- **Corpo da fonte (medido).** Ajustando uma quebra de linha gulosa com `tectoy.ttf` aos retângulos que o widget passa em cada `DrawText` (`prcBackground`, `[sp+8]`: `(330,113,190,23)`, `(330,136,236,23)`, `(330,159,80,23)`, `(330,205,151,23)`, `(330,228,230,23)`, `(330,251,141,23)`, `(330,274,227,23)`…), os dois parágrafos fecham com **21 px** e largura de coluna ~233: `Como controlar seu ` = 189 px, `Zeebo usando o controle ` = 238, `Dragon: ` = 79 contra 190/236/80 medidos pelo motor; no parágrafo 2 os cinco primeiros comprimentos saem 153/226/137/226/185 contra 151/230/141/227/183. O corpo é **estimativa por ajuste** (o `fontsize.map` não existe nos dumps); a diferença de 1 a 4 px por linha vem de arredondamento/hinting.
- **Referências (só fatos, sem copiar código):** a documentação e o código do `zeebx-emu` também registram que `fontsize.map` não existe em lugar nenhum do dump e desenham `tectoy.ttf` num corpo único (16 px, escolhido por eles, avanço de 7 px como substituto, ascent 12/descent 4); a classe de fonte que o roller pede é `0x0102F67C` e o item de cor `CLR_USER_TEXT` é 1 (coincide com o `SetColor` tipo 1 do harness). A zeebo-wiki (`F4b-oem-zwheel.md`) registra que `theme.bar` e `fontsize.map` faltam no NAND e no pacote, e que `tectoy.ttf` (158.908 B) está na ROM em `fs:/shared/fonts/tectoy.ttf` (`0x113A6BC0`), com o motor `qcsans_ttf` (`0x01035156`). Nossa medida (21 px) difere do 16 px deles porque aqui o objetivo é reproduzir as quebras de linha do motor real.
- **Recorte por linha.** O widget desenha o parágrafo inteiro deslocado em `x` e conta com o `prcBackground` de cada linha para esconder o resto; o harness agora lê esse retângulo e o intersecta com o recorte (`ZWHEEL_LLE_NO_TEXT_RECT=1` desliga; `ZWHEEL_LLE_TRACE_STYLE=1` imprime `[DrawText-args]` com `prc` e `flags`, `0xB0008000` nas linhas do texto longo e `0x40008000` no título).
- **FreeType opcional.** Com `pkg-config freetype2` o `Makefile` define `ZEEBO_HAVE_FREETYPE` e o harness rasteriza com `tectoy.ttf` do VFS (anti-aliasing, avanço hintado, corpo 21 px; `ZWHEEL_LLE_FONT_PX` muda o corpo e `ZWHEEL_LLE_BITMAP_FONT=1` volta à fonte bitmap). Sem FreeType continua a fonte bitmap 8x12. A fonte não entra no repositório (está só no pacote).
- Resultado (`Update` 285): as linhas quebram em fronteira de palavra (`Como controlar seu` / `Zeebo usando o controle` / `Dragon:`, `Para navegar e` / `selecionar itens na tela,` …) sem repetição; sobram letras cortadas por 1 a 2 px nas bordas (avanço) e texto branco sobre cinza (falta o painel PNG de fundo e o tema `theme.bar`).

## 70. A tela de instruções do Z-Pad inteira: painel e imagem PNG

- O `DrawFrame` (slot 3 do `IImage`) de um objeto vindo de `LoadResImage` de um `.brf` agora decodifica o PNG do recurso com libpng (API simplificada, RGBA 8 bits, uma vez por objeto) e mistura com alfa no framebuffer em `(x, y)`, respeitando o recorte; `ZWHEEL_LLE_NO_PNG_DRAW=1` desliga. O `Makefile` liga libpng só se `pkg-config libpng` existir (`ZEEBO_HAVE_LIBPNG`); sem ela segue sem imagens.
- No `Update` 285 desenham-se, nesta ordem: `5029` 39x25 em `(100, 23)` (o logotipo "z" do canto), `5008` 576x313 em `(32, 100)` (o painel escuro com fumaça azul) e `5050` 282x269 em `(42, 110)` (a foto do controle Dragon com cabo, direcional, duas alavancas e quatro botões). O texto longo fica à direita em `x = 330`, ou seja, imediatamente depois da foto (42 + 282 = 324), o que confirma o layout lido da lógica do título.
- Descrição por modelo de visão do quadro: painel `x 33..607, y 101..411`, texto branco sobre o painel escuro (contraste alto), barra de rolagem em `x 586..597` com contorno vermelho. Falta: as letras de borda ainda ficam cortadas por 1 a 2 px (arredondamento do avanço), o tema `theme.bar` (cores/estilo dos widgets) e o painel/barra desenhados pela extensão de widgets em vez de por `DrawRect`.
- `PASS draws=1574 timers=197 textos=24 eventos=57`. As imagens são arte proprietária: a captura não entra no repositório; reproduzir com `ZWHEEL_LLE_DUMP_UPDATE=285:/caminho/q.ppm`.

## 71. Entrada: o que já se sabe e o que as teclas fazem hoje

- Correção de escopo: `pApplet+0x3580` **não** fica NULL no fim do boot (é escrito para `0x300FD940`, CLSID `0x01006C02`, em `0x10E9F96E`); o item "Pending" antigo da wiki era sobre uma fase anterior.
- Os códigos de tecla da bateria do harness (`EVT_KEY_PRESS` 0x101 com `wParam` 20/21/23) não são códigos AVK do BREW. A documentação de referência do `zeebx-emu` dá `AVK_SELECT = 0xE015` (e `AVK_CLR = 0xE04A`, `AVK_0.. = 0xE030..`; as quatro setas não vêm com valor) e descreve que a tecla vai primeiro aos tratadores de widget e só depois ao applet.
- Experimento novo, `ZWHEEL_LLE_KEY_ROOT=1`: entrega `EVT_KEY` (0x100) com `wParam` de `0xE000` a `0xE01F` ao `HandleEvent` (slot 3, `0x104269DF`) do RootForm (`0x30040CC8`, vtable `0x30040D9C`) e compara o framebuffer. Resultado: `rc = -2` em todos os valores, nenhum `draws` novo depois dos três primeiros (que são repinturas do `pump`) e framebuffer **igual** em todos. Entregues direto ao applet (`ZWHEEL_LLE_EXTRA_EVENTS="256:wp"`, mesma faixa) também não mudam nada.
- Leitura: o `RootForm` devolve "não tratado" porque o foco/seleção está no formulário do Z-Pad (`0x301AE128`, filho `+0x1C` = `0x301AE144`) e nos widgets abaixo dele; as teclas precisam ser entregues ao widget com foco (ou o contêiner de foco precisa existir). O próximo passo é rastrear quem chama `HandleEvent` nos widgets (o de `widgets.mod` em `0x1133EB14`, que trata `0x100/0x104/0x110/0x112`) e descobrir o objeto de foco.

## 72. Por que nenhuma tecla funciona: o applet lê o controle por IHID, não por AVK

- Novos experimentos: `ZWHEEL_LLE_KEY_APPLET=1` entrega `EVT_KEY`/`EVT_KEY_PRESS`/`EVT_KEY_RELEASE` (0x100/0x101/0x102) com AVK `0xE000..0xE01F` ao `HandleEvent` do applet e compara o framebuffer: `rc = 0` e framebuffer **igual** em todos (os `draws+410/205` dos três primeiros são repinturas do `pump`). `ZWHEEL_LLE_TRACE_KEYS=1` imprime `[widget-he]` (entrada do `HandleEvent` de widget `0x1133EB14`): só chegam eventos `0x0801` (mudança de propriedade entre widgets, `wParam` 0x100..0x315), nenhum evento de tecla.
- Causa provável (a confirmar): o log do boot traz `[DBG] Unable to create USB HID interface` (`lr=0x160865A4`, em `tectoy`), isto é, o applet tenta criar a classe `AEECLSID_HID` (`0x0106C411`, ausente da NAND: pertence à moviNAND, ver `plano_zwheel_lle.md`) e, sem ela, não enumera o controle. A documentação do `zeebx-emu` descreve a mesma camada: o controle do console é lido por `IHID`/`IHIDDevice` (18 botões e 4 eixos por UID, eixos de 0 a 255 com repouso em 128, setas como botões `DPad_*`), a enumeração acontece durante o `EVT_APP_START`, e as teclas AVK só existem como atalho de teste.
- Consequência para o harness: para a Z-Wheel reagir a setas e botões é preciso servir `0x0106C411` (hoje o stub devolve falha) com um `IHID` mínimo (enumerar um dispositivo, `GetAxesInfo`/`GetButtonInfo`, leitura de estado), e depois entregar o evento de HID que o applet espera. Isso é o próximo passo de entrada; ainda não foi implementado.

## 73. `IHID` servido (só rastreio)

- O construtor de `tectoy+0x86534` (`r0` = IShell, `r1` = estrutura de saída `{shell, hid, dev}`) cria duas classes: `0x0106C411` (HID, em `+4`) e `0x01041207` (em `+8`, já servida pelo stub de `ISCB`); se a primeira falha, loga `Unable to create USB HID interface` (`+0x9C` do contexto de log, `lr=0x160865A4`) e se a segunda falha loga o equivalente.
- O harness agora serve `0x0106C411` com um objeto `IHID` próprio (`IHID_OBJ=0x2f007000`, família 16, `ZWHEEL_LLE_NO_HID=1` volta ao estado anterior): slots 0/1 como refcount e o resto devolve SUCCESS; `ZWHEEL_LLE_TRACE_HID=1` imprime `[IHID] slot N`.
- Efeito: a mensagem `Unable to create USB HID interface` some e `PASS draws=1574 timers=197 textos=24 eventos=57` não muda. **Nenhum método do `IHID` é chamado durante o boot nem durante a bateria de eventos**: o applet só guarda o ponteiro. A enumeração e a leitura do controle devem ser disparadas por algo que o harness ainda não faz (evento/ callback de HID ou um timer de polling). Próximo passo: achar no `tectoy` quem usa `[estrutura+4]` e qual evento/timer o aciona.

## 74. Teclas: os códigos certos e quem responde

- O construtor do `IHID` roda em `0x1606C9CC` (`blne 0x16086534`, `r0 = [pApplet+0x20]`) com a estrutura de saída em `pApplet+0x3578`: `+0` shell, `+4` objeto `IHID` (`0x357C`), `+8` segunda classe (`0x3580`, o objeto para o qual o applet despacha eventos, lido em `0x1607174C`). Com `ZWHEEL_LLE_RDWATCH_HID=1` (vigia leitura de `0x357C`; `=2` vigia `0x3580` como controle de sanidade) o `IHID` **nunca é lido** no boot: o applet o cria e não o usa. O `zeebx-emu` documenta o mesmo: no aparelho a tecla chega ao applet como `EVT_KEY`, não pelo `IHID`.
- Códigos AVK certos (`AEEVCodes.h`, conforme a documentação de referência): `0xE030` CLR, `0xE031`/`0xE032` cima/baixo, `0xE033`/`0xE034` esquerda/direita, `0xE035` SELECT, `0xE064` confirmar do controle. A varredura anterior só cobria `0xE000..0xE01F`; com `0xE000..0xE06F` (`ZWHEEL_LLE_KEY_APPLET=1`) o applet responde **`rc=1` (tratado)** a `0xE030`, `0xE04A`, `0xE063` e `0xE065`; cima/baixo/esquerda/direita/SELECT/`0xE064` voltam `rc=0` (não tratados) e nenhum causa `draws` novos nem muda o framebuffer.
- Leitura: o applet só consome CLR/atalhos; as setas e o SELECT deveriam ser consumidos pelos tratadores de tecla registrados pela tela do Z-Pad (a referência descreve uma fila de tratadores "do mais novo para o mais velho", incluindo um que responde "tratei" a qualquer tecla), e esses tratadores ainda não existem no boot do harness (ver o `INFO:oem-init`: a cadeia OEM do applet não terminou). Próximo passo: descobrir onde o applet registra tratadores de tecla (a lista lida em `0x1607174C`) e por que está vazia.

## 75. O caminho do `EVT_KEY` no applet (medido)

- Com `ZWHEEL_LLE_TRACE_KEYPC=1` (junto de `ZWHEEL_LLE_KEY_APPLET=1`) o harness grava os PCs do módulo executados em `HandleEvent(EVT_KEY, AVK)` e compara uma tecla tratada (`0xE030`, CLR: 88 instruções) com uma seta (`0xE031`: 115 instruções). O applet entrega primeiro ao objeto de `pApplet+0x24` (o RootForm `0x30040CC8`, thunk `0x104269DE`: chama o callback `[obj+0xC] = 0x10428D5D` com dado `[obj+0x10]`); se ele devolve 0, cai no tratador de teclas do próprio applet, que só reconhece `0xE030` (CLR), `0xE04A` e `0xE035` (`tectoy+0x18A4..0x18BC`: CLR/`0xE04A` ligam o bit `0x10000000` de `app+0x3610`).
- Divergência: CLR segue para `0x160018BC` (grava o bit), as setas para `0x160018E8` (não tratado). O callback do RootForm (`0x10428D5C`) delega primeiro ao filho `[this+0x20]` e depois só trata o evento `0x800` (consulta de interface por `wParam`); quando a tecla chega a ele devolve não tratado.
- A cadeia de foco por `+0x20` termina logo: `0x30040CC8 -> 0x30040E4C` (vtable `0x30040E54`, slot 3 = `0x11341199`) e o campo `+0x20` seguinte já é um ponteiro de código. O slot 3 desse objeto **não é** `HandleEvent`: é o thunk de `+0xC8` para a busca em lista circular (`0x1135C320`, seção 64), que devolve `-2` para a chave `0x100` (`ZWHEEL_LLE_KEY_ROOT=2` mostra `rc=-2` para toda tecla). Corrige a hipótese de "entregar a tecla ao slot 3 do contêiner".
- Em aberto: qual slot do contêiner/lista implementa `HandleEvent` e quem registra os tratadores de tecla da tela do Z-Pad (a referência descreve uma fila, com um tratador de `0x77300` que responde "tratei" a qualquer tecla); a nossa cadeia OEM ainda não termina (`INFO:oem-init`).

## 76. Eventos de foco existem; a tecla ainda não acha o tratador

- A referência (`zeebx-emu`, documentação do Z-Wheel e `machine/widget.rs`) explica o desenho: cada widget guarda um **tratador** (função + contexto) registrado pelo jogo no slot 4 do widget (estrutura com a função em `+0x20`), e os seletores `0x700` (marca foco), `0x702` (habilitado para foco), `0x711` (define o filho em foco) e `0x713` (lê o foco) são eventos de foco; no aparelho o applet oferece `0x100` ao acessador do widget raiz e quem roteia a tecla ao widget em foco é a extensão de interface. O applet descarta `0x100` por conta própria (o `switch` de `0x7B424` só conhece 0..3, 8, 0x110, 0x400, 0x4EC).
- Medido aqui (`ZWHEEL_LLE_TRACE_KEYS=1`, histograma de `[widget-he]`): o `HandleEvent` de widget recebe `0x700` (14x com `wp=1`, 4x com `wp=0`), `0x702` (11x), `0x711` (5x) e `0x712` (5x) durante o boot, ou seja, o código real do Z-Pad já marca e consulta foco; os eventos `0x801` (propriedades) dominam o resto.
- Experimento `ZWHEEL_LLE_KEY_WIDGET=0xOBJ[,..]`: `EVT_KEY` 0x100 com AVK de seta/SELECT direto ao `HandleEvent` de widget (`0x1133EB14`) de `0x3028C050` (texto longo), `0x301AE128`/`0x301AE144` (formulário) e `0x30040E4C` (contêiner): `rc=0` e framebuffer **igual** em todos. Esses objetos não são os "acessadores" a que o widget real responde (os `this` vistos em `[widget-he]` são estruturas de heap como `0x300106E4`/`0x30010AA0`), então o teste é negativo e não prova que o widget não trataria a tecla.
- Próximo passo: rastrear o registro do tratador (slot 4 de widget, função em `+0x20` da estrutura) para saber quais funções do `tectoy` tratam `EVT_KEY` e em qual objeto, e entregar a tecla nesse objeto.

## 77. Quem chama o tectoy a partir dos widgets (tratadores) e o `-2`

- `ZWHEEL_LLE_TRACE_CB=1` lista, por `lr`, a primeira função do `tectoy` chamada de dentro do código de `widgets`/`forms` (`0x113xxxxx`). Entre elas aparecem tratadores com a forma `fn(contexto, evento, parâmetro)`: `0x16067300` (Thumb; contexto `0x301AE288`, eventos `0x702` e `0x800`), `0x16067274` (`0x301AE288`), `0x1607CAB4` (`0x3021DBF8`) e `0x16077B2C` (contextos `0x3003CC30`, `0x300D7C78`). O `zeebx-emu` entrega a tecla a esse mesmo tipo de função com `[contexto, EVT_KEY, AVK, 0]`.
- `ZWHEEL_LLE_KEY_FN=0xFN:0xCTX` chama o tratador com `EVT_KEY` (setas, SELECT, `0xE064`): `0x16067301`, `0x16077301` e `0x16077B2D` devolvem `rc=-2` (`0xFFFFFFFE`) para toda tecla e os de `0x16067274`/`0x1607CAB4` (endereço ARM; eram Thumb) devolvem 0, sempre com framebuffer **igual**. O mesmo `-2` aparece no `HandleEvent` do RootForm e do contêiner, então é muito provável que `-2` seja o código "não tratado" desses tratadores, e que os contextos testados não sejam os do Z-Pad em foco.
- `ZWHEEL_LLE_KEY_WIDGET=auto` entrega `EVT_KEY` ao `HandleEvent` de widget de **todos** os 18 objetos vistos em `[widget-he]` (6 teclas cada): sempre `rc=0` e framebuffer igual; nenhum desses objetos guarda ponteiro de código do `tectoy` nos primeiros `0x80` bytes, ou seja, o tratador fica em estrutura apontada pelo widget, não no próprio objeto.
- Falta: capturar o **registro** do tratador (slot 4 do widget: estrutura `HandlerDesc` com função e contexto) para saber qual par `(fn, contexto)` pertence ao texto longo/formulário do Z-Pad e dar `0x100` a ele; e conferir se o roteamento do foco (`0x711`/`0x713`) devolve o widget do texto.

## 78. Correção: o `-2` era falha do harness; o tratador do Z-Pad responde "tratei" a tudo

- **Retratação das seções 75 e 77.** `call_guest` devolve `0xFFFFFFFE` (`-2`) quando o Unicorn falha, e o experimento `ZWHEEL_LLE_KEY_ROOT` mascarava o bit Thumb do endereço (`he & ~1`): o `HandleEvent` do RootForm e do contêiner era executado como ARM e **falhava com instrução inválida**. O "`rc=-2` = não tratado" e a leitura sobre o slot 3 do contêiner estavam errados (o slot 3 de `0x30040E4C` continua sendo o thunk de `+0xC8`, mas o `-2` não prova nada sobre ele). Corrigido; o mesmo vale para os `-2` de `ZWHEEL_LLE_KEY_FN` com `0x16067301`/`0x16077301`/`0x16077B2D`: são falhas (confira com `ZWHEEL_LLE_VERBOSE=1`, que imprime `[FAULT]`).
- **Resultado válido com o bit Thumb preservado** (`ZWHEEL_LLE_KEY_ROOT=1`, `AVK 0xE000..0xE06F`): o RootForm devolve `rc=1` (tratado) para `0xE030` (CLR) e `0` para setas, SELECT e `0xE064`, sem `draws` novos e framebuffer igual. Com `=2` (contêiner abaixo da raiz) tudo `0`.
- **Registro do tratador** (`ZWHEEL_LLE_TRACE_REG=1`, rastreia chamadas do `tectoy` aos widgets cujo `r1` aponta para uma estrutura com ponteiro de código do `tectoy`): o widget `0x30042148` recebe, em `0x1134E09C` (chamado de `0x1607589C`), o descritor `0x301AE290` com a função `0x16067308` em `+0x08` e a função `0x16067470` em `+0x20`, ambas com contexto `0x301AE288`. `0x16067308` é ARM e tem a forma `fn(this, pEvento)` (lê `[pEvento] == 0x1000` e `[pEvento+4]`), ou seja, é um ouvinte de notificações, não de teclas.
- **O tratador de tecla do formulário é `0x16067300`:** são duas instruções, `mov r0,#1; bx lr`. Isso confirma, com o módulo, o que a referência dizia de `0x77300`: o formulário do Z-Pad devolve "tratei" para **qualquer** tecla. Portanto, na tela de instruções as setas não chegam a rolar o texto por esse caminho; só CLR/atalhos (`0xE030`, `0xE04A`, `0xE063`, `0xE065`) têm efeito, via o tratador do applet.
- Falta: a ação de CLR (o bit `0x10000000` de `app+0x3610`) não muda o framebuffer sozinha; falta entregar o ciclo de eventos que o applet usa para sair da tela (timer/`pump`) e ver qual tela vem depois, que é o que torna a Z-Wheel navegável.

## 79. Relógio virtual de timers (opcional) e o que o CLR faz

- `ZWHEEL_LLE_CLR_RUN=N` manda CLR (`EVT_KEY 0xE030`, `rc=1`) e roda N rodadas de timers. Resultado no modo padrão: `app+0x3610 = 0x56400000` **já** tinha o bit `0x10000000` antes do CLR, o framebuffer não muda e a lista de timers cresce ~356 por rodada. Causa no harness: o modo padrão nunca tira um timer da lista ao disparar (`ISHELL_SetTimer` é de disparo único) e relê a lista inteira a cada rodada, o que só serve para repetir animações.
- `ZWHEEL_LLE_ONESHOT_TIMERS=1` (remove ao disparar, sem relógio) quebra o boot (`draws=266 textos=0`), porque nada avança o tempo. Por isso foi criado o **relógio virtual**: `ZWHEEL_LLE_VCLOCK=ms` guarda o prazo (`uptime + ms`) em cada `SetTimer`, dispara sempre o timer mais próximo (disparo único; os que se rearmam voltam com novo prazo), avança `GetUpTimeMS` só pelo escalonador e cada `pump` cobre `ms` de tempo virtual (500 a 60000 ms).
- Com `VCLOCK=5000`: `INFO:anim-form estado=3` (a animação de abertura termina **sozinha**, sem repetir callbacks) e `PASS draws=308 timers=27 textos=12 eventos=38`; com 60000 igual. São menos repinturas que no modo padrão (`draws=1574`, 286 `Update`) porque agora cada quadro é pintado uma vez por prazo real e não uma vez por rodada. O modo padrão continua sendo o do gate (limiares do teste foram ajustados a ele).
- Pendente: com o relógio virtual a tela de instruções ainda não chega ao quadro final (`textos=12`), e a saída do Z-Pad por CLR continua sem efeito visível; o próximo passo é rodar o relógio virtual com CLR e mais rodadas e conferir qual formulário o applet empilha.

## 80. A tela do Z-Pad é a do tempo ocioso (120 s), não um passo do boot

- Com o relógio virtual, o estado do boot fica explícito (`ZWHEEL_LLE_CLR_RUN=1` imprime os timers): depois da abertura restam **dois** timers, `0x160014ac` (6000 ms, `puser=0x300FD990`, o fim da animação de boas-vindas) e `0x160716E4` (**120000 ms**, `puser=pApplet`).
- Quadro final com `VCLOCK=20000`: continua a tela "Bem-Vindo ao zeebo!" (GIF de 640x480, 256 cores: texto "Conecte-se a um mundo de jogos, internet e conteúdos educacionais.", botões jogue/navegue/aprenda e a bandeira do Brasil, conferido por visão), sem painel do Z-Pad. Com `VCLOCK=130000` o timer de 120 s dispara e aparece, no `Update` #41, a página de instruções do Z-Pad completa, inclusive o último parágrafo "Para escolher um item, selecione-o pressionando o botão Confirmar (1)." (texto lido do log `[DrawText]`).
- Conclusão: a página do Z-Pad é uma tela de **ociosidade/atração** que o applet mostra depois de 2 minutos sem entrada (o timer `0x160716E4`), coerente com a referência (a Z-Wheel em atração monta e desmonta telas sem parar). O modo padrão do harness chegava a ela porque redispara todos os timers a cada rodada, ignorando os prazos. Isso explica por que CLR/setas "não fazem nada" ali: o caminho de uso real é outro (o menu de abertura recebe a entrada) e o próximo passo é entregá-la com o relógio virtual na tela de boas-vindas (botões jogue/navegue/aprenda), antes dos 120 s.
- O gate continua no modo padrão; o relógio virtual é opcional (`ZWHEEL_LLE_VCLOCK=ms`).

## 81. Eventos OEM `0x7B02..0x7B04` trocam de tela; teclas não

- Varredura de teclas com `VCLOCK=3000` (uma tecla por execução, `ZWHEEL_LLE_EXTRA_EVENTS=0x100:AVK`): CLR (`0xE030`) e `0xE04A` devolvem `rc=1` e o fluxo termina com `draws=266 textos=0` (sem o timer de ociosidade: depois do CLR o `CLR_RUN` com 130 s virtuais deixa `app+0x3610 = 0x46400000` e **zero** timers pendentes, isto é, o applet para de rearmar timers); as setas, `0xE035` e `0xE064` devolvem `rc=0` sem efeito. Nenhuma tecla leva da tela de boas-vindas a outra tela.
- Os eventos OEM, porém, mudam a tela: com `ZWHEEL_LLE_OEM_SWEEP=1` o applet devolve `rc=1` a `0x7B0C`/`0x7B0D` sem desenhar e `0x7B02`/`0x7B03`/`0x7B04` geram `draws+94/+99/+134`; `0x7B0A` com `wp=1/2/4` escreve a saída (fontes/recursos, seção 6). Entregando só `0x7B03` (ou `0x7B04`) com `wp=0` depois de `VCLOCK=5000` (`ZWHEEL_LLE_EXTRA_EVENTS=0x7b03:0`): `rc=1`, `draws+123` e uma **tela nova** no `Update` 54: faixa cinza de 50 px no topo com o logotipo "z" (PNG 39x25 em `(100,23)`) sobre o fundo escuro com fumaça azul (PNG 640x480 em `(0,0)`), a mesma arte do painel do Z-Pad ocupando a tela inteira (descrição por visão). No `Update` 55 aparece um `DrawFrame` do PNG 282x269 em `(788598284, 16781345)`: **posição não inicializada**, ou seja, o layout dessa tela ainda não recebeu extents (o `SetExtent` do contêiner/formulário novo não chegou).
- Leitura (hipótese): `0x7B02..0x7B04` são eventos de sistema que o shell real envia ao applet (algo como "controle conectado"/mudança de estado do HID) e que empilham a tela do Z-Pad em modo interativo; o resto da cadeia (posicionar widgets, foco, teclas) só funciona depois disso. Falta: identificar o significado de cada um (o `HandleEvent` do `tectoy` em `0x1606B3F4` mostra um `switch` com `0..3, 8, 0x110, 0x400, 0x4EC` e uma faixa `0x7Bxx` tratada à parte) e entregar o `SetExtent` 640x480 ao formulário novo.

## 82. O que `0x7B02..0x7B04` significam no `HandleEvent` do `tectoy`

- Lendo o `switch` de eventos do applet (`tectoy+0x6B4A8..0x6B520`, ARM): `evt == 0x7B04` carrega `r1 = 0x5ED` e chama `0x1607395C(applet, 0x5ED)`; `evt == 0x7B03` carrega `r1 = 0x5EE` e chama a mesma função; `evt == 0x7B02` desvia para `0x1606BBF0`; `0x7B0A`, `0x7B0B` e `0x7B0E` vão para `0x1606BD4C`, `0x1606BCF4` e `0x1606BCE4`; também há `0x7000`, `0x4EC`, `0x5064`. Os literais estão em `tectoy+0x6B860..0x6B870` (`0x4EC`, `0x5064`, `0x7B04`, `0x5ED`, `0x5EE`).
- `0x1607395C(applet, id)` **abre um formulário por identificador**: solta o anterior (`[applet+0x33EC]`, via `0x1602F2A4`), monta um novo a partir de `id` (`0x16041B5C` com a descrição do recurso) e o adiciona ao RootForm (`[applet+0x24]`, slot 5). Ou seja, `0x7B03` = "mostrar o formulário `0x5EE`" e `0x7B04` = "mostrar o `0x5ED`"; são comandos de navegação que o shell/menu da Z-Wheel envia ao applet (e é por isso que as teclas AVK não trocam de tela).
- A tela vista no `Update` 54 (fundo de fumaça + logotipo) é o formulário `0x5EE`/`0x5ED` construído a partir do recurso; as posições absurdas do `Update` 55 vêm de widgets desse formulário sem `SetExtent` (layout por contêiner).
- Falta: descobrir o que o recurso `0x5ED`/`0x5EE` descreve (em `tectoy_pt.brf`/`tectoyli.brf`: ids 1517/1518 decimais) e o que é `0x7B02`; entregar `SetExtent` 640x480 ao formulário novo; e verificar, nessa tela, a resposta às teclas.

## 83. `0x7B03` reconstrói a mesma página do Z-Pad; as teclas seguem sem efeito

- `0x7B02` só mexe em bits de estado (`app+0x3610`, bit `0x200000`) e chama um método do IShell (`[applet+0xC]`, slot 5); não troca de tela.
- Com `ZWHEEL_LLE_TRACE_STYLE=1`, depois de `0x7B03` o harness mostra o novo formulário recebendo `SetExtent` **640x480** (`[container-setextent] this=0x30041038`), o painel 576x313, a imagem 282x269 e o texto 218x286/218x644: é a **mesma página do Z-Pad** das seções 59 a 70, reconstruída por demanda (`0x1607395C(applet, 0x5EE)`). Portanto o `SetExtent` do formulário novo **não falta**; o `[add-child]` com extent `288594601x288625049` do filho `0x302FCA4C` é leitura do rastreador num ponteiro de interface interno (o valor `0x11351 7A9` é um ponteiro de código), não um widget sem tamanho.
- O `DrawFrame` do PNG 282x269 do `Update` 55 em `(788598284, 16781345)` continua sem explicação: a origem desses dois valores é lixo de um campo de posição que o widget de imagem leu antes de o pai posicioná-lo.
- Com essa página interativa construída, `EVT_KEY` com `0xE031`, `0xE032` (setas) devolve `rc=0` e não desenha nada, igual à versão de ociosidade (seção 78: o tratador do formulário só responde `1` a qualquer tecla quando recebe o evento certo). `0xE035` (SELECT) depois de `0x7B03` com `VCLOCK=5000` **não terminou em 300 s** (execução abortada pelo `timeout`): é um possível laço infinito/lentidão a investigar, e por isso essa combinação não deve entrar em gate.
- Falta: investigar o laço do SELECT (`ZWHEEL_LLE_VERBOSE=1` com `timeout` curto, olhando os últimos PCs), e a origem da posição lixo do PNG 282x269.

## 84. Correção: o SELECT não trava, a execução com `0x7B03` é que é lenta

- Retratação da seção 83. Medido com `time`: `ZWHEEL_LLE_VCLOCK=5000 ZWHEEL_LLE_EXTRA_EVENTS=0x7b03:0` leva **2 min 20 s** (contra ~10 s sem o evento) **com ou sem** o SELECT/seta depois; o SELECT devolve `rc=0` imediatamente (`[extra-event] evt=0x100 wp=57397 rc=0`) e o resto do tempo é o restante do boot (portões, `pump`, ~54 mil `CreateInstance` de `0x0102FA3E`, um por agendamento de timer) trabalhando sobre a página interativa recém-construída: `totals draws=408 timers=899 eventos=706`. O "não terminou em 300 s" foi minha soma de quatro execuções sequenciais de ~2,3 min dentro de um `timeout` de 600 s, não um laço do applet.
- Com o evento extra os portões do harness ficam vermelhos (`RED:oem-ctor` com `ICM ctor ... rc=0xFFFFFFFE`, `RED:bar-resdata` com `LoadResData('fs:/sys/aeecontrols.bar', id=4)` vazio, `FAIL: totals ... textos=0`): eles foram escritos para o boot sem entrada e partem do estado inicial; são instrumentos de exploração com `EXTRA_EVENTS`, não regressão.
- Pontos reais que o experimento expôs: (1) o ICM (`0x10CA68D0`) falha ao ser construído depois de `0x7B03` (rc `0xFFFFFFFE` é falha do Unicorn, ver seção 78) e (2) `aeecontrols.bar` id 4 não existe nos dumps (o `fs:/sys/aeecontrols.bar` não está disponível), o que impede qualquer widget de controles de se montar como no aparelho.

## 85. Causa dos `[FAULT]` depois de trocar de formulário: callbacks de display sem `CALLBACK_Cancel`

- Depois de `0x7B03` o log tem 155 `[FAULT]` iguais: `entry=0x11354159` (o ouvinte do display do widget de texto, seção 60), `UC_ERR_READ_UNMAPPED` em `pc=0x11354190`, `r0=0`, `r4=` o widget (`0x302FCBA0`, `0x3030B330`, ...). São os widgets do formulário **anterior** (soltos por `0x1607395C`) cujo `AEECallback` continua na fila `resume_q` do harness.
- Causa no harness: o slot 3 do `IDisplay` guarda `{pfnNotify, pNotifyData}` em `resume_q` sem guardar o endereço do `AEECallback` nem preencher `pfnCancel` (`+4`). No aparelho, o destrutor do widget chama `CALLBACK_Cancel(pcb)`, que usa `pfnCancel` para tirar o callback da fila; aqui nada o tira, então o callback dispara sobre memória já liberada. O mesmo vale para `ISHELL_Resume` (slot 36) e para os timers (`CancelTimer` casa por `pfn`/`pUser`, mas o `SetTimerEx` com `AEECallback` não grava o endereço do callback).
- O harness trata o `-2` como "ignorar" e segue, então os `FAULT` são ruído; mas o gate `oem-ctor` também vira `rc=0xFFFFFFFE` depois dessa sequência, o que indica que a pilha/estado do Unicorn fica sujo após falhas em cascata. Não confirmei que a causa é a mesma.
- Correção prevista (não feita): gravar o endereço do `AEECallback` ao enfileirar, apontar `pfnCancel` para um endereço de stub do harness reconhecido no hook de código e, quando o guest chamar `CALLBACK_Cancel`, retirar a entrada de `resume_q`/`timers`. Isso é pré-requisito para trocar de formulário sem lixo e, portanto, para navegar entre telas.

## 86. Retratação da seção 85: não é `CALLBACK_Cancel`

- Implementei o cancelamento (endereço do `AEECallback` guardado ao enfileirar, `pfnCancel` apontando para um stub do harness, remoção de `resume_q`/`timers` quando o guest o chama) e medi: o gate padrão continuou `PASS draws=1574 timers=197 textos=24 eventos=57`, mas **o stub nunca foi chamado** (`ZWHEEL_LLE_TRACE_CB_CANCEL` imprimiu 0 linhas) e os `[FAULT]` depois de `0x7B03` continuaram (179). A hipótese da seção 85 estava errada; a alteração foi descartada (`git checkout`) por não ter efeito comprovado.
- O que o log mostra de fato: o listener do display é `{pNext, pfnCancel, pfnNotify=0x11354159, pNotifyData=widget}` (campos em `+0/+4/+8/+C`) e o callback lê `[widget+0x104]` (o `IDisplay` do widget) em `0x11354190`, que é `0`. Os widgets que falham (`0x302FCBA0`, `0x3030B330`) pertencem ao formulário **novo** (aparecem nos `[set-extent]` logo após `0x7B03`), não ao anterior. Ou seja: o widget registra o ouvinte antes de receber o `IDisplay`, e o harness entrega o callback antes de o pai atribuí-lo. É o mesmo mecanismo dos 12 `[FAULT]` da seção 60 (aí o motivo era o `widgets.mif`), agora com mais widgets.
- Falta: ver quando `[widget+0x104]` é escrito (observador de escrita em `0x302FCBA0+0x104`) e adiar a entrega do callback até lá (ou entregá-lo só depois do `Draw`).

## 87. Linha do tempo dos `[FAULT]` pós-`0x7B03`: o widget já foi destruído

- Com `ZWHEEL_LLE_WATCH=0x302FCCA4:4` (o campo `[widget+0x104]` do widget `0x302FCBA0`), depois de `0x7B03`: o listener do display é registrado na linha 21905 do log (struct `0x302FCC3C`, `{0, 0, 0x11354159, widget}`) e as **únicas** escritas no campo são duas gravações de `0` em `pc=0x11354130` (`lr=0x113583A9`), na linha 27740, **antes** dos `[FAULT]` (linha 33574). Ou seja, o campo nunca foi preenchido nesse intervalo e o `IDisplay` do widget só é solto/zerado pelo **destrutor** do widget de texto (`0x113540BC`: cancela callbacks próprios, solta os objetos em `+0x98`, `+0xFC`, `+0x104` e `+0x10C` e zera os campos).
- Logo, o widget do formulário novo foi **destruído** antes de o harness entregar o callback do display; a seção 86 acertou em descartar o cancelamento, mas errou ao dizer que o widget "ainda não recebeu o display": ele já o perdeu. O listener `0x302FCC3C` fica na fila do harness porque o destrutor cancela só os `AEECallback` próprios (campo `pfnCancel` em `+8` do callback, formato BREW 3.x `{pNext, pmc, pfnCancel, pCancelData, pfnNotify, pNotifyData}`), e o do display depende de o `IDisplay` real cancelar o listener quando o widget o solta.
- Consequência prática: os `[FAULT]` pós-troca são entregas a widgets já mortos, benignas (o harness descarta o `-2`). A correção honesta é no `IDisplay` do harness: remover o listener de `resume_q` quando o widget soltar o display (o `Release` do `IDisplay` está em `[w+0x104]`, mas o harness só vê o `Release` do próprio objeto, compartilhado entre todos). Fica como pendência de baixa prioridade; não afeta o gate padrão.

## 88. O `rc=0xFFFFFFFE` do ICM depois de `0x7B03` (falha localizada, causa em aberto)

- Registro completo (`ZWHEEL_LLE_VERBOSE=1`, `VCLOCK=5000`, `EXTRA_EVENTS=0x7b03:0`, gate `oem-ctor`): as três chamadas do construtor `0x10CA68D1` (com `ppObj` = `pApplet+0x28`, `0x30040000` e `0x2E0FD000`) falham do mesmo jeito, `UC_ERR_READ_UNMAPPED` em `pc=0x11139C28` lendo o endereço `0x10`; no boot sem evento as mesmas chamadas dão `rc=0` e `[icm-write] pApplet+28 = 0x304186C8`.
- A função de `0x11139C10` (Thumb) faz: `obj = thunk 0x10F3D368()`; `rc = obj->vtbl[5](obj, 0x101E7EC9, &out)`; se `rc == 0`, devolve `[out + 0x10]`. Depois de `0x7B03`, `vtbl[5]` devolve `0` **sem escrever** `out` (`[sp]` fica `0`), e a leitura de `[0+0x10]` falha. No boot sem evento o mesmo caminho preenche `out`.
- `0x10F3D368` é um thunk de importação (`ldr pc,[pc,#-4]`) e o `0x101E7EC9` em `r1` é um ponteiro de função Thumb, não um CLSID: o par `(vtbl[5], 0x101E7EC9)` parece um "obter instância por função de criação". O slot 5 do IShell do harness não aparece no histograma (`shell-slots: 0 1 2 4 11 17 19 21 36 41 42 44`), então o objeto devolvido pelo thunk não é o IShell. Falta: identificar o objeto que o thunk devolve (hook no retorno de `0x10F3D368` nas duas execuções e comparar `r0`/`vtbl`) e por que, depois da construção do formulário novo, o slot 5 devolve sucesso sem preencher a saída.
- Observação metodológica: tudo isto só acontece com eventos extras (`EXTRA_EVENTS`), nunca no gate padrão.

## 89. Causa do `rc=0xFFFFFFFE` do ICM: o heap do harness acaba

- `ZWHEEL_LLE_TRACE_ICM=1` (hook em `0x11139C18`/`0x11139C22`): `obj = 0x2F002C00` (o `IEnv` do harness) e `vtbl[5] = 0x2F010414` (o slot 5 do `IEnv`, que aloca um bloco de 0x48 bytes com `alloc_heap` e o grava em `*r2`). No boot normal `out` volta preenchido (`0x30040C78`, `0x300421E8`, ...). Depois de `0x7B03` o `alloc_heap` devolve `0`: o aviso novo `[heap] ESGOTADO: pedido de 2020 bytes com heap_cur=0x31EFFDA8 (limite 0x31F00000)` aparece e `[sp]` fica `0` (o `poke` grava `0`), o que gera a leitura de `[0+0x10]` em `0x11139C28`.
- O heap é um alocador de ponteiro crescente de ~31 MB e o `FREE` do harness não devolve nada. Com `0x7B03` + `VCLOCK` o applet continua vivo e cada `pump` dispara até 400 timers, então a memória se esgota e tudo o que vem depois falha em cascata (o ICM, o `aeecontrols.bar` vazio, `textos=0` e os `[FAULT]` dos widgets: seções 84 a 88 eram sintomas disso, não causas independentes; a ordem dos eventos nelas continua válida).
- `ZWHEEL_LLE_FREE_HEAP=1` (novo, opcional) faz o `FREE` devolver o bloco a uma lista por tamanho e o `malloc` reaproveitá-lo. Efeito medido: o boot padrão passa a dar `PASS draws=1523 timers=170 textos=12 eventos=38` (o padrão sem a variável segue `draws=1574 timers=197 textos=24 eventos=57`), ou seja, a reutilização muda o comportamento do boot (provável dependência de endereços de heap ou `FREE` de blocos não alocados por `MALLOC`), e a execução com `0x7B03` + `VCLOCK=5000` deixa de terminar (4 min 40 s sem concluir), porque sem falta de memória o applet roda para sempre. Por isso a variável fica desligada por padrão e **não** é a correção do boot.
- Consequência para o plano: antes de analisar o que vem depois de uma troca de tela é preciso limitar a execução por tempo virtual (e não por esgotamento de memória) e entender por que a reutilização de blocos muda os totais.

## 90. O vazamento era do próprio harness (`IEnv` slot 5); o ICM agora falha de outro jeito

- O slot 5 do `IEnv` do harness alocava 0x48 bytes **a cada chamada** (dezenas de milhares por execução com `0x7B03`), esgotando o heap de 31 MB. Agora devolve um único bloco (`ZWHEEL_LLE_NO_IENV_CACHE=1` volta ao comportamento antigo). O gate padrão não muda (`PASS draws=1574 timers=197 textos=24 eventos=57`) e o aviso `[heap] ESGOTADO` some no cenário `0x7B03` + `VCLOCK=5000`.
- Com o heap sobrando, o `oem-ctor` deixa de ser uma falha do Unicorn e passa a devolver **`rc=0x00000002`** (código de erro do próprio construtor do ICM, `obj=0`): é uma falha lógica real depois da troca de tela, a investigar (o primeiro ponto é o que `0x10CA68D0` testa antes de devolver `2`). `aeecontrols.bar` id 4 continua ausente e o total do cenário segue `textos=0`.
- `ZWHEEL_LLE_VCLOCK_MAX=ms` (novo) limita o tempo virtual total do relógio virtual. Não encurtou o cenário (2 min 15 s): o tempo vai para os 706 `SendEvent 0x7B0A` e para os 899 timers, que vêm do laço do próprio applet, e não de `pump` do relógio virtual.
- `ZWHEEL_LLE_TRACE_UAF=1` (com `FREE_HEAP=1`) vigia escrita em bloco já liberado e `FREE` duplo: no boot padrão **não** encontrou nenhum, então a mudança de totais com `FREE_HEAP` (seção 89) não vem de uso após liberar escrita; resta leitura após liberar ou dependência do endereço.

## 91. `0x5ED` e `0x5EE` são mensagens do controle: `0x7B04` = desconectado, `0x7B03` = conectado

- Lendo `tectoy.brf`, `tectoy_pt.brf`, `_es` e `_esmx` com o formato da seção 30 (tipo 1, UTF-16LE): o id `0x5ED` (1517) é **"Please reconnect Z-Pad."** (pt: "Por favor, reconecte o controle."), o `0x5EE` (1518) é **"Z-Pad connected, press '1' button to continue."** (pt: "Controle conectado. Pressione 1 para continuar.") e o vizinho `0x5EC` (1516) é "There are no games in your library. Would you like to Shop for some now?".
- Portanto, o `switch` do applet (seção 82) significa: **`0x7B04` = controle desconectado** (mostra a mensagem `0x5ED`) e **`0x7B03` = controle conectado** (mostra `0x5EE` e espera o botão `1`, a tecla de confirmar, provavelmente `AVK 0xE064`). Isso confirma a suspeita de que são eventos de sistema ligados ao HID (o `IHID` da seção 73) e não comandos de menu. A tela vista no `Update` 54 é a moldura dessa mensagem; o texto não aparece nela porque a pintura usa o formulário do Z-Pad com o texto vindo de outro recurso.
- O "formulário `0x5EE`" das seções 82 e 83 é, então, uma tela de mensagem montada por `0x1607395C(applet, id)`, não a página de instruções; as seções 81 a 83 chamavam-na de "mesma página do Z-Pad" por causa da arte de fundo compartilhada.
- Medido: `0xE064` (e também `0xE031`/`0xE032`/`0xE035`) entregue ao applet depois de `0x7B03` devolve `rc=0` e `draws+0`; a mensagem não fecha. O botão `1` provavelmente é tratado por um tratador do formulário da mensagem que o harness não alcança (a entrega de tecla ao applet não chega a ele) ou por outro código AVK. Testados depois de `0x7B03`: `0xE020` e `0xE021` (`AVK_0`/`AVK_1`) também dão `rc=0` e `draws+0`. Como o `switch` do applet só conhece `0..3, 8, 0x110, 0x400, 0x4EC` e a faixa `0x7Bxx`, as teclas não são tratadas no `HandleEvent` do applet: o caminho é o RootForm/foco (a entrega de tecla a esse caminho depois de `0x7B03` ainda não foi feita).

## 92. A mensagem de "controle conectado" não reage a tecla nenhuma no RootForm

- `ZWHEEL_LLE_KEY_ROOT=1` já roda **depois** de `ZWHEEL_LLE_EXTRA_EVENTS`, então a combinação `EXTRA_EVENTS=0x7b03:0` + `KEY_ROOT=1` (com `VCLOCK=5000`, `VCLOCK_MAX=8000`, ~1 min) entrega as teclas ao RootForm com a mensagem montada: `0xE020`/`0xE021` (`AVK_0`/`AVK_1`), setas, SELECT e `0xE064` dão `rc=0` sem desenhar; só `0xE030` (CLR) dá `rc=1`.
- O formulário novo (`0x30041038`, o que recebeu `SetExtent` 640x480 depois de `0x7B03`) também devolve `rc=0` e `draws+0` para as mesmas teclas por `ZWHEEL_LLE_KEY_WIDGET=0x30041038`.
- Conclusão provisória: nenhum ponto de entrada de tecla alcançável pelo harness fecha a mensagem. Como o aparelho entrega a tecla ao tratador **registrado** pelo código da mensagem (a lista de tratadores da seção 77, `fn(ctx, EVT_KEY, AVK, 0)`), o próximo passo é capturar o registro desse tratador depois de `0x7B03` com `ZWHEEL_LLE_TRACE_REG=1` e chamá-lo diretamente com `ZWHEEL_LLE_KEY_FN`, em vez de procurar o ponto de entrada por tentativa.

## 93. Como a mensagem do controle é fechada: notificação `0x1000` de um botão, não tecla no applet

- `0x1607395C(applet, id)` (seção 82) chama o construtor genérico de diálogo `0x16041B5C`, que carrega **duas** strings (`0x16079518`: título e corpo, o id e um segundo id) e monta o formulário em `0x16041C40`; depois o applet adiciona o formulário ao RootForm. Não há registro de tratador de tecla nessas rotinas.
- O objeto do diálogo guarda um callback de confirmação em `+0x1C` (contexto em `+0x00`) e um opcional em `+0x14`. A função `0x1604194C` é o ouvinte de **notificações de widget**: só reage quando `[pEvento] == 0x1000` e então chama `+0x14(obj+4)` e `+0x1C(ctx, pEvento)`. É a mesma forma `fn(this, pEvento)` com `0x1000` do ouvinte `0x16067308` da seção 78.
- Logo, o botão `1` ("Pressione 1 para continuar") fecha a mensagem quando um **widget de botão focado** recebe a tecla e emite a notificação `0x1000`; o applet nunca vê a tecla, o que explica `rc=0` em applet, RootForm e formulário novo (seção 92).
- Teste: `ZWHEEL_LLE_KEY_WIDGET=auto` depois de `0x7B03` (todos os widgets vistos em `[widget-he]`, incluindo os do diálogo; teclas `0xE031..0xE035` e `0xE064`) continua dando `rc=0` e `draws+0` em todos. O botão ainda não está entre os objetos testados, ou só reage a um evento de foco anterior (`0x711`/`0x713`, seção 76).
- Falta: achar o widget de botão do diálogo (a classe pedida a `CreateInstance` por `0x16041C40`) e entregar-lhe primeiro o evento de foco e depois `EVT_KEY`.

## 94. O tratador do diálogo: `0x16041A6C` está em `dlg+0x0C`

- `ZWHEEL_LLE_DIALOG=1|key|cmd|ok` (novo, depois de `0x7B03`; use `VCLOCK=5000 VCLOCK_MAX=8000`) mostra o objeto do diálogo `[pApplet+0x33EC]` (`0x301B6DF0`) e deixa chamá-lo. Palavras do objeto: `+0x0C = 0x16041A6C` (tratador de eventos do diálogo), `+0x10 = 0x301B6D90` (contexto), `+0x14 = 0x160419C4` (destrutor), `+0x1C`... A seção 93 supôs que `0x1604194C` fosse o ouvinte do diálogo: chamá-lo com o objeto (`ok`) cai no destrutor `0x160419C4` e falha em `0x1602F170`, então essa suposição era **errada**; o tratador de eventos é `0x16041A6C` e `0x1604194C` é outro ouvinte (notificação `0x1000`).
- `0x16041A6C(ctx, evt, wp, dwp)` trata três eventos: `0x100` (`EVT_KEY`), `0x801` com `wp = 0x5064` e `0x7001`. Para `EVT_KEY` só testa o bit 0 de `[[ctx]+0x2138]` (se ligado devolve `1`, "tratado", **sem olhar qual tecla**; senão passa ao tratador seguinte em `ctx+0x14`). Chamado com `0xE020`, `0xE021`, `0xE031`, `0xE035` e `0xE064`: `rc=0` (bit desligado), `draws+0`.
- `EVT 0x801 wp=0x5064` (com `dwp` 0 ou 1) devolve `rc=1` (tratado), sem desenhar: é um evento de comando/foco que mexe em flags do widget (`[ctx+0x38]`, bit `0x40000`).
- Interpretação (hipótese): o diálogo consome qualquer tecla quando está ativo (bit ligado em `[[ctx]+0x2138]`) e o fechamento real vem de outro caminho (o comando `0x801/0x5064`, ou a tecla tratada por um widget filho). A pergunta objetiva que sobra é qual campo `[[ctx]+0x2138]` é (parte do contexto do applet) e quem o liga.

## 95. O bit que faz o diálogo consumir teclas é ligado por `0x16064A70`, que o harness nunca chama

- O campo `[[ctx]+0x2138]` da seção 94 é `pApplet+0x2138` = o campo `+0xD8` do **controlador de UI** em `pApplet+0x2060`. `ZWHEEL_LLE_WATCH=0x30026B38:4` mostra **uma única** escrita, `0` em `pc=0x16065374` (o `bic #3` de inicialização); nunca vira `1`, nem depois de `0x7B03`.
- Os setadores do bit 0/1 desse campo em `tectoy.mod` (varredura ARM com `skipdata`): `0x1601FD60`, `0x16064050`, `0x160644E8`, `0x16064AE0`, `0x16064B10`. O principal é `0x16064A70(ui, dado)`: faz `flags |= 2`, guarda `dado` em `+0x18`, grava `[+0xE8] = 2`, faz `flags |= 1` e chama o slot `0x3C` do objeto em `+4`. Tem oito chamadores estáticos (`0x16017400`, `0x1601C248`, `0x1601D868`, `0x16029404`, `0x1604F080`, `0x16054DE4`, `0x1605EBD8`, `0x16061D18`).
- Medido com o novo `ZWHEEL_LLE_HITPC=0xA,0xB,...` (imprime a primeira execução de cada PC): depois de `0x7B03` **rodam** `0x16041B5C` e `0x16041C40` (o diálogo é montado), mas **nenhum** dos oito chamadores nem `0x16064A70`, `0x1606403C` ou `0x16064468` executa: o diálogo é construído e nunca ativado.
- Prova do mecanismo: `ZWHEEL_LLE_DIALOG=act` chama `0x16064A70(0x30026A60, dlg)` à mão: os flags passam de `0x0` para `0x3` (a função falha mais adiante em `0x16064B48`, lendo `[0+...]`, depois de gravar os bits) e o tratador do diálogo passa a devolver `rc=1` ("tratado") para `0xE064` e `0xE020`, ou seja, **consome qualquer tecla** como previsto na seção 94. A tela não muda (`draws+0`): consumir a tecla não fecha a mensagem; o fechamento deve ser feito por quem trata a tecla seguinte (o ramo `[ctx+0x14]`) ou por um evento posterior.
- Falta: quem deveria chamar `0x16064A70` para este diálogo (nenhum dos oito chamadores executa), e o que o tratador seguinte faz com `0xE064`.

## 96. O construtor do diálogo (`0x16041C40`) não usa o caminho "modal"

- Os oito chamadores de `0x16064A70` (seção 95) não têm chamador estático (`bl`): são entradas de vtable, então o ativador do diálogo não está nessa lista.
- `0x16041C40` (lido por inteiro): registra o tratador `0x16041A6C` no widget de `+0x64` do `[r4+0x38]` (`vtbl[3](widget, r4+0x20)` com `[r4+0x28]` = tratador, `[r4+0x2C]` = r4); registra o ouvinte de notificações `0x1604194C` em `[r4+0xC]` (`vtbl[4]`, descritor em `+0x14`, contexto `+0x18`, retorno de chamada `+0x1C`); e, no fim, escolhe **como mostrar** o diálogo pelos bits do parâmetro de estilo: `0x4000000` desligado = não mostra; ligado com `0x1000000` = modal por `0x16064E20(ui, ...)`, que é quem liga os bits de `pApplet+0x2138`; ligado sem `0x1000000` = `AddForm` simples (`[r4+8]->vtbl[5](...,1)`).
- Medido com `ZWHEEL_LLE_HITPC`: depois de `0x7B03` o construtor chega a `0x16011998`, `0x1603DC24`, `0x16041944`, `0x160702FC` e **retorna** em `0x16041C28`, mas `0x16064E20`, `0x160419C4` e `0x16041E8C` não executam: o estilo usado por `0x1607395C` para as mensagens `0x5ED`/`0x5EE` **não** liga o bit modal, ou o valor devolvido (byte baixo) é `0`; não separei os dois casos.
- Então: a mensagem de "controle conectado" é adicionada como formulário comum, não modal. Teclas não são consumidas (bit desligado) e o botão `1` precisa chegar ao widget que o trata (ouvinte `0x1604194C`) pelo caminho normal de foco, que o harness ainda não reproduz.
- Falta: ler o valor de estilo que `0x1607395C` passa (`[pc,#0xfc]` na seção 82) e se o bit `0x1000000`/`0x4000000` está ligado.

## 97. O estilo é `0x20001`: o diálogo é mostrado pelo `AddForm` do applet, sem modal

- O literal de estilo de `0x1607395C` (`tectoy+0x73AF0`) vale **`0x20001`**. Ele passa por `0x16041B5C` e chega ao construtor `0x16041C40` como `r6`. Nenhum dos bits `0x8000000`, `0x4000000` e `0x1000000` está ligado.
- Consequências no construtor: sem `0x8000000` ele chama `0x160702FC` (registro do diálogo na lista do applet, que roda: `[hitpc] 0x160702fc`); sem `0x4000000` pula o bloco de exibição (nada de `0x16064E20`, nada de bits em `pApplet+0x2138`). O dialogo é exibido pelo **chamador**: o fim de `0x1607395C` faz `RootForm->vtbl[5](root, dialogo, 1)` (`AddForm`, fluxo da seção 82).
- Portanto o diálogo "controle conectado/desconectado" é, por desenho, um formulário comum no topo do RootForm. O bit 0 de `+0xD8` (modal) **não** deve ficar ligado e o fato de o tratador `0x16041A6C` devolver `0` em `EVT_KEY` é normal: ele repassa a tecla ao tratador seguinte (`[ctx+0x14]`) e quem fecha a mensagem é o widget filho que trata o botão `1`.
- Isso fecha as seções 94 a 96: não existe "ativador" faltando; a pergunta que sobra é só o roteamento de foco e tecla dentro do formulário comum (seção 76: foco `0x711`/`0x713`, tecla ao widget focado).

## 98. O widget do diálogo aceita tudo e mesmo assim nada fecha

- `ZWHEEL_LLE_DIALOG=wdg` (novo): resolve o widget do diálogo (`[[dlg+0x38]+0x64]`: `0x300FD8D8`, vtable `0x300FD9CC`, `HandleEvent = 0x113412B5`, que é do módulo de widgets) e lhe entrega eventos. `0x700`, `0x711` (foco) e `EVT_KEY` com `0xE064`, `0xE020` e `0xE035` devolvem **`rc=1`** (tratado) e **`draws+0`**, framebuffer igual.
- `ZWHEEL_LLE_HITPC` mostra o caminho: o `RootForm` (`lr=0x1042905D`/`0x10428FB9`) chama o tratador do diálogo `0x16041A6C` (a primeira vez com um evento do boot), o ramo `EVT_KEY` `0x16041B18` executa com `lr=0x10428FB9` e cai no repasse `0x16041B38`; o destrutor `0x160419C4` e o ouvinte `0x1604194C` **não** executam. Ou seja, a tecla chega ao tratador do diálogo pelo RootForm, o tratador a repassa e algum tratador seguinte a marca como tratada, mas ninguém emite a notificação `0x1000` que fecharia a mensagem.
- Hipótese, ainda não testada: quem emite `0x1000` é um widget de botão com foco (a imagem/texto do "botão 1" do formulário) e o formulário só o cria quando o `0x7B03` vem do HID real, com o contexto do controle ligado (`IHID`, seção 73), que o harness serve como casca vazia.
- Estado desta frente: a mensagem é montada, adicionada ao RootForm e recebe teclas até o tratador do diálogo; o fechamento depende do `IHID` real e não consegui reproduzi-lo sem inventar o contrato do `IHID`.

## 99. O contrato do `IHID` lido no código do `tectoy`

- O construtor do invólucro do HID (`0x16086534`, seção 73) faz, na ordem: `CreateInstance(0x0106C411)` (o `IHID`, em `this+4`; falha = a mensagem `Unable to create USB HID interface`), `CreateInstance(0x01041207)` (em `this+8`; é a classe que o harness serve como `ISCB`), `0x1602FC30(this+8, desc, this, 0, &this+0xC)` com `desc = 0x1601E968` (cria um sinal/ouvinte ligado ao callback `0x1601E968` com contexto `this` e devolve o identificador em `this+0xC`) e, se isso deu certo, chama o **slot 6 do IHID** (`vtbl+0x18`) com esse identificador, e `0x16087614(this)`. Em resumo: o `IHID` recebe um sinal e deve dispará-lo quando algo acontece com o controle.
- O callback de eventos (a partir de `0x1601E9B8`, contexto `this`) lê o evento com `0x1602FA14(this->hid, id, &ev)`, que é o **slot 4 do IHID** (`vtbl+0x10`), e olha o tipo em `ev[0]`: `0x0106C3FD` ou `0x0106C3FC`. Com o tipo reconhecido testa `ev[+0xC]` (um indicador) e `ev[+0x10]` (o id do dispositivo): se `ev[+0xC] == 0` chama `0x16084A10(this)`, senão `0x16087528(this)`, e depois atualiza o estado pelo ponteiro em `[this+0x350]` com `0x1606DEA4` (os dois nomes que sobram, "desconectou" e "conectou", são deduzidos da mensagem `0x7B03/0x7B04` e **não** foram confirmados no código chamado).
- O que o harness serve hoje (seção 73): slots 0/1 de refcount e `SUCCESS` nos demais, sem nunca criar o sinal nem escrever evento algum. Ou seja, nenhum evento do controle existe e a mensagem de "conectado/desconectado" só aparece quando eu injeto `0x7B03`/`0x7B04` à mão.
- Aviso de leitura: o ponto de entrada `0x1601E968` calculado pelo `pc` relativo começa com um `DBGPRINTF` e um salto para o epílogo (`0x1601EB6C`); o laço que lê o evento começa em `0x1601E9B8`. Pode ser que o ponteiro de callback seja outro ou que `0x1601E968` seja um trecho de asserção anterior; deixo em aberto qual é o ponto de entrada correto antes de chamá-lo.
- Próximo passo seguro (sem inventar contrato): vigiar com `ZWHEEL_LLE_HITPC` se `0x1602FC30` e `0x16087614` executam no boot (o construtor só chega até aí se o `IHID` e a classe `0x01041207` forem aceitos), e quais PCs do callback executam quando eu chamo o slot 6 do `IHID` à mão.

## 100. O callback do HID é `DeviceConnectCB` (`Joystick.c:847`) e funciona como laço sobre eventos

- As strings do próprio código dão o nome: `0x1601E968` imprime `*dbgprintf-%d* Joystick.c:847 DeviceConnectCB...` e, em vez de terminar, salta para o **cabeçalho do laço** em `0x1601EB6C` (não é epílogo, como eu havia suposto na seção 99): `while (hid->vtbl[5](hid, &id, &x, 0) == 0) { ... }`, com `id` em `sp+0x10` e `x` em `sp+0xC`. Quando o slot 5 do `IHID` devolve `0`, o corpo (`0x1601E9B8`) lê o evento com o **slot 4** (`GetEvent(hid, id, &ev)`), compara `ev[0]` com `0x0106C3FD` ou `0x0106C3FC` e, pelo indicador `ev[+0xC]`, chama `0x16084A10` (indicador 0) ou `0x16087528` (indicador ≠ 0). Quando o slot 5 devolve outro valor, o laço acaba (`0x1601EB94`).
- Corrige a seção 99 (o "ponto de entrada duvidoso" era um erro de leitura meu: `0x1601E968` é mesmo o callback, e o laço começa em `0x1601EB6C`).
- No harness, o sinal fica com `callback=0x1601E968 ctx=0x300D4950` (capturado com `ZWHEEL_LLE_HID_EVENT=1`, que também não deixa mais o stub genérico do `ISCB` gravar `ISIG_OBJ` em cima do código do callback, o que acontecia nas chamadas com `r1`/`r2` apontando para código). Chamando o callback à mão depois do boot (`ZWHEEL_LLE_HID_EVENT=1`) o laço sai logo (`rc=0x2F007000`, `draws+0`): o stub do `IHID` não foi alcançado nessa chamada (`[IHID]` não aparece com `TRACE_HID`), então a causa de o slot 5 não devolver `0` ainda está aberta: falta confirmar se `[ctx+4]` é mesmo o `IHID_OBJ` do harness no momento da chamada.
- O que isso já dá de firme: o conjunto mínimo para o `tectoy` receber um evento de conexão é `slot 5 = 0` uma vez (com `id` em `[r2-4]`) e `slot 4` escrevendo `ev = {0x0106C3FD, ..., [+0xC] = 1, [+0x10] = id}`; o harness ainda não consegue provar o efeito.

## 101. Defeito do harness: o `IHID` nunca foi atendido (trampolins fora da faixa do gancho)

- As famílias de trampolins ocupam `TRAMP_BASE + (base+slot)*4`; a do `IHID` começa no índice 1024 (`0x2F011000`), mas o gancho só tratava `pc < TRAMP_BASE + 4096` (índices 0..1023). Todas as chamadas ao `IHID` caíam no `bx lr` de preenchimento e devolviam `r0` intacto (o próprio `IHID_OBJ`), em vez de passarem pelo `case F_IHID`. Por isso `TRACE_HID` nunca imprimia nada e a seção 73 dizia "só rastreia".
- Corrigido (limite `4608` = 1152 trampolins). O gate padrão continua `PASS draws=1574 timers=197 textos=24 eventos=57`.
- Agora `ZWHEEL_LLE_TRACE_HID=1` mostra, no boot: slot 6 (`this, id=0, ...`: registro do sinal, com o identificador de `this+0xC`) e slot 7 duas vezes com `r1 = 0x0106C3FD` e `0x0106C3FC`, `r3 = 2` (o `0x16087614` registra os dois tipos de evento junto ao `IHID`).
- Com `ZWHEEL_LLE_HID_EVENT=1|0` (conectado|desconectado) o callback `DeviceConnectCB` (`0x1601E968`, `ctx 0x300D4950`) passa a ser disparado depois do boot: o slot 5 devolve `0` uma vez (`id=0`), o slot 4 entrega `ev = {0x0106C3FD, 0, 0, conectado, id}` e o laço termina no segundo slot 5 (`rc=1`).
- Efeito medido: com `HID_EVENT=1` o callback chama `0x16087528` (sem falha, `draws+0`, nenhum `0x1607395C`); com `HID_EVENT=0` chama `0x16084A10`, que cria **outro** sinal de HID (callback `0x16034C30`, `ctx 0x300D4960`) e falha dentro dele (`rc=0xFFFFFFFE`). Então a ordem das duas funções na seção 100 estava invertida em relação ao que eu supus pelo nome: `ev[+0xC] != 0` vai para `0x16087528` e `== 0` para `0x16084A10`, que abre o dispositivo (cria o segundo sinal).
- Nenhum dos dois caminhos chama `0x1607395C`, então a mensagem "controle conectado" (`0x7B03`) não nasce do `DeviceConnectCB`: o `0x7B03`/`0x7B04` vem de outra parte (provavelmente do próprio sinal do dispositivo aberto, `0x16034C30`).

## 102. Abrir o dispositivo: o `tectoy` classifica o controle pelo `vid`/`pid` e lê dois descritores

- `0x16084A10(this, id)` (o ramo `ev[+0xC] == 0` do `DeviceConnectCB`) procura uma entrada livre (13 palavras de 32 bytes por dispositivo, a partir de `this+0x10`) e faz, em ordem: `IHID->vtbl[3](hid, id, &entrada+0x10)` = **OpenDevice** (devolve em `entrada+0x10` o objeto do dispositivo); `0x1602FC30(this+8, 0x16034C30, &entrada+0x10, 0, &entrada+0x30)` = cria um segundo sinal, desta vez por dispositivo, e `dispositivo->vtbl[14](dispositivo, id_do_sinal)` o liga; `IHID->vtbl[4](hid, id, &info)` = **GetDeviceInfo** (info de 12 bytes: `u16 pid` em `+4`, `u16 vid` em `+6`); e `dispositivo->vtbl[11](.., this+0x8C)` e `vtbl[12](.., this+0xF0)` (dois descritores, provavelmente de relatório).
- A classificação (`0x16084B34..0x16084B98`): `vid 0x0583/pid 0xA009` → tipo 1, `0x0E8F/3` → tipo 2, `0x1A5C/0x3033` → tipo 3, qualquer outro → 0. Esses três pares de IDs são o que o `tectoy` reconhece como controle suportado.
- O harness agora serve isso (`ZWHEEL_LLE_HID_EVENT=0|1`, só com a variável ligada): `IHID` slots 3 (OpenDevice → `IDEV_OBJ 0x2F007200`) e 4 com `lr=0x16084B2C` (GetDeviceInfo → `pid 0xA009`, `vid 0x0583`, tipo 1), mais a família `F_IDEV` (índice 1088, 64 slots: refcount nos slots 0/1, `SUCCESS` no resto, `TRACE_HID=1` mostra os slots 14, 11 e 12 chamados). `0x16084A10` volta com sucesso e o callback termina com `rc=1` (sem falha).
- O que **não** apareceu: nem o caminho "conectado" (`0x16087528`) nem o "desconectado" (`0x16084A10`) chega a `0x1607395C`; o gate da variável (cenário com `VCLOCK_MAX=8000`) acaba em `draws=308 timers=29 eventos=38` nos dois casos, só porque o relógio virtual corta a execução. O gate padrão (sem `HID_EVENT`) continua `draws=1574 timers=197 textos=24 eventos=57`.
- Lacuna: quem converte "dispositivo classificado" em `0x7B03` ainda não foi encontrado. Candidato: o segundo sinal (`0x16034C30`, `ctx 0x300D4960`); disparar esse callback à mão, com `IDEV` devolvendo dados de relatório, é o passo seguinte.

## 103. O segundo sinal (`0x16034C30`) lê o relatório do controle e traduz o analógico em teclas

- `ZWHEEL_LLE_HID_EVENT=0|1` agora também dispara o sinal do dispositivo aberto (`hid-signal2`, `ctx 0x300D4960`): `0x16034C30(ctx)` chama `dispositivo->vtbl[10](dispositivo, ctx+0x28)` (**ReadReport**, devolve `0` se leu) e, se leu, desvia para `0x16034760([this+0x350], ctx)`.
- `0x16034760` (lido por inteiro): compara os dois eixos analógicos do relatório (`ctx+0x90..` = limites min/máx vindos dos descritores lidos nos slots 11/12 do dispositivo, e `[pApplet+0x35D0]` como escala) com limiares de 25% e 75% e monta uma máscara de direção (`1`/`2`/`4`/`8`); a cada mudança de bit chama `0x16034A30` ou `0x16034964` com um código de tecla: **`0x12`/`0x13` (horizontal) e `0x10`/`0x11` (vertical)**. Ou seja, o analógico do Z-Pad vira setas, e os botões digitais seguem por outro caminho.
- Medido: o sinal roda (`IDEV` slot 10, `rc=0`, `0x16034C30` executa), mas com relatório e descritores de zeros nada muda (`draws+0`, `0x1607395C` não executa), como esperado; o `0x7B03` ainda não vem daqui.
- Lacuna: o formato do relatório e dos descritores (slots 11/12) não é conhecido pelos dumps. Para ver o `tectoy` gerar teclas basta o `IDEV` slot 10 gravar valores nos eixos e os slots 11/12 gravarem min/máx coerentes; não escrevo esses bytes sem saber o formato, então esta frente para aqui.

## 104. O `tectoy` não gera `0x7B03`/`0x7B04`: quem os envia é o sistema

- Varredura do `tectoy.mod` por `0x7B02`, `0x7B03`, `0x7B04` e `0x7B0A`: como constante de 32 bits só há `0x7B02` (em `0x16035544`), `0x7B04` (`0x1606B868`, o literal do `switch` da seção 82) e `0x7B0A` (`0x1606A438`, `0x16074FB4`, `0x160781F0`); `0x7B03` não existe como literal (o `switch` o compara por `sub ip, r0, #0x7b00; subs ip, ip, #3`, ou seja, só **recebe**). Nenhuma instrução monta `0x7B03` ou `0x7B04` para enviar.
- `0x7B0A` tem uso diferente: em `0x160785A4` é o argumento de uma consulta ao shell (`shell->vtbl[0x54/4](shell, 0, 0x7B0A, ...)`), uma propriedade, não um evento enviado.
- O `tectoy` só envia teclas ao RootForm pelo `0x16034A30`/`0x16034964` (analógico → `0x10..0x13`, seção 103). Logo `0x7B02..0x7B04` são eventos de sistema (OEM) entregues ao `HandleEvent` do applet, como a seção 82 já sugeria; o harness só os produz via `EXTRA_EVENTS`. Para ver esses eventos nascerem é preciso olhar o lado do firmware (`APPS.bin`, módulo OEM): procurar quem chama `ISHELL_SendEvent`/`PostEvent` com `0x7B03`/`0x7B04` e em que condição (provavelmente o gerenciador de entrada quando o `IHID` abre/fecha um dispositivo).

## 105. Quem envia `0x7B03`/`0x7B04`: o monitor de dispositivos do módulo OEM (`0x10CA9C90`)

> **Correção (seção 109):** os endereços `0x10CA..`/`0x10C9..`/`0x108D..` desta seção foram obtidos com a conversão errada de VA (`+0x10000000`). O valor certo é `deslocamento_no_arquivo + 0x100C4000`; o monitor é `0x10D6DC90`. A conclusão lógica vale, a medição por endereço não.


- Varredura do `1.1.2_APPS.bin` por `0x7B03` e `0x7B04` (palavra de 32 bits): `0x7B03` em `0xA0B88` e `0xCAA0D4`; `0x7B04` em `0xA0B74` e `0xCAA0B0` (endereço guest = offset + `0x10000000`). Os literais de `0xCAA0xx` são referenciados por código ARM em `0x10CA9FB0` (`0x7B03`) e `0x10CA9E00`/`0x10CA9EC0` (`0x7B04`); os de `0xA0Bxx` ficam em código Thumb que não analisei.
- O contexto de `0x10CA9FB0` (função `0x10CA9C90(ctx)`, ARM): consulta `obj = 0x108D2F58(ctx[0])`; chama `obj->vtbl[5](obj, &a, &b, &c)` (o mesmo "próximo evento" que o `tectoy` usa no `IHID`, seção 100); enumera os dispositivos com `0x10C91D08(ctx[0], &lista, &contagem)` (uma lista de ids e uma contagem); compara a lista atual com a anterior (`[ctx+8]`) e, para cada dispositivo **novo**, faz `shell->vtbl[21](shell, 3, id_da_app, 0x7B03, 0, item)` (a mesma chamada `vtbl+0x54` do `PostEvent`/`SendEvent`, seção 104), e para cada dispositivo **removido** o mesmo com `0x7B04`. Isso casa com "conectado"/"desconectado" da seção 91.
- Hipótese forte, ainda não medida: `0x7B03` é o aviso "controle novo na lista" do monitor OEM, e o `tectoy` só o recebe.
- Medido: nenhum de `0x10CA9C90`, `0x108D2F58`, `0x10C91D08`, `0x10CA9FB0`, `0x10CA9E00` executa no boot do harness (`ZWHEEL_LLE_HITPC`), e `0x10CA9C90` não tem `bl` nem ponteiro direto em `APPS.bin`: é chamada por um mecanismo indireto (sinal/callback registrado pelo módulo OEM) que ainda não localizei.
- Próximo passo: achar quem registra `0x10CA9C90` (procurar o endereço relativo em literais `pc` e a criação do sinal do módulo OEM) e o que a faz disparar; é o mesmo ponto em que o `ICM` ctor (seção 88) falha, então a cadeia OEM inteira provavelmente só liga depois que o `ICM` existir.

## 106. Resultado negativo: ninguém aponta para `0x10CA9C90` por métodos estáticos simples

> **Correção (seção 109):** os endereços `0x10CA..`/`0x10C9..`/`0x108D..` desta seção foram obtidos com a conversão errada de VA (`+0x10000000`). O valor certo é `deslocamento_no_arquivo + 0x100C4000`; o monitor é `0x10D6DC90`. A conclusão lógica vale, a medição por endereço não.


- Procurei referências a `0x10CA9C90` em `APPS.bin` por: `bl`/`b` ARM, palavra absoluta (com e sem bit Thumb), `add rX, pc, #imm`/`sub rX, pc, #imm` e o par `ldr rX, [pc, #imm]` + `add rY, pc, rX` (deslocamento relativo) na faixa do módulo OEM e no arquivo todo. Nenhum achado.
- Hipóteses que explicam o vazio, nenhuma verificada: (a) o ponteiro está numa tabela de funções construída em tempo de execução ou com formato relocável do módulo OEM (deslocamento contra a base do módulo, não contra o `pc`); (b) o início real da função é anterior a `0x10CA9C90` e o chamador usa outra entrada; (c) o chamador está em código Thumb (as varreduras foram ARM).
- Próximo passo mais barato: em vez de achar o chamador no estático, rodar o harness com `ZWHEEL_LLE_HITPC` em vários prólogos do módulo OEM (`0x10CA9C00..0x10CAA000`) para ver se alguma função do mesmo arquivo executa e de onde vem (o `lr` do `hitpc` dá o chamador); se nenhuma executa, o monitor depende de algo que o `ICM` (seção 88) ainda não liberou.

## 107. Medido: nada do trecho OEM de `0x10C90000..0x10CAB000` executa no boot

> **Correção (seção 109):** os endereços `0x10CA..`/`0x10C9..`/`0x108D..` desta seção foram obtidos com a conversão errada de VA (`+0x10000000`). O valor certo é `deslocamento_no_arquivo + 0x100C4000`; o monitor é `0x10D6DC90`. A conclusão lógica vale, a medição por endereço não.


- `ZWHEEL_LLE_HITPC` nos 50 prólogos ARM (`push {..., lr}`) desse trecho: **nenhum** executa no boot do harness. O trecho é majoritariamente Thumb (o `ICM` ctor `0x10CA68D1` é Thumb e só roda depois de um `0x7B03` injetado), então a contagem de prólogos ARM é baixa e este teste cobre só o lado ARM.
- Leitura: o monitor de dispositivos (`0x10CA9C90`) e a cadeia que envia `0x7B03`/`0x7B04` pertencem ao serviço OEM do firmware, que o harness não inicializa: ele só carrega o `tectoy` e atende as interfaces pelas quais o `tectoy` chama. Para ver esses eventos nascerem sem injeção, o harness teria de executar a inicialização do serviço OEM (o `ICM` e quem o registra), que é um projeto à parte (LLE do OEM), não uma peça que falte no boot da Z-Wheel.
- Fecha o ramo "de onde vem o `0x7B03`": origem identificada no código (monitor OEM comparando listas de dispositivos), gatilho no harness por injeção (`EXTRA_EVENTS`), e o lado do `tectoy` (abrir o dispositivo, ler relatório, classificar `vid`/`pid`) já exercitado com o `IHID` (seções 101 a 103).

## 108. Cobertura Thumb do trecho OEM: uma única função executa no boot

> **Correção (seção 109):** os endereços `0x10CA..`/`0x10C9..`/`0x108D..` desta seção foram obtidos com a conversão errada de VA (`+0x10000000`). O valor certo é `deslocamento_no_arquivo + 0x100C4000`; o monitor é `0x10D6DC90`. A conclusão lógica vale, a medição por endereço não.


- `ZWHEEL_LLE_HITPC` em todos os 206 prólogos Thumb (`push {..., lr}`) de `0x10CA0000..0x10CAC000`: só `0x10CA4200` executa (`r0=0x10`, `lr=0x10CA68C7`). É o construtor-base de um objeto OEM (`blx 0x10C807C4`; grava um ponteiro de tabela em `[obj]` e o argumento em `[obj+0xC]`), chamado por uma função logo antes do `ICM` ctor (`0x10CA68D0`).
- O ponteiro de tabela vem de um literal (`0x112030AC`) que cai em **código** do arquivo (`0x1A000004`, `0xE5D40016`, ...), não em ponteiros: ou é endereço de ligação, com o módulo carregado em outra base, ou o literal é relativo. Isso mostra que o módulo OEM nesse trecho tem endereços que não coincidem com o mapeamento linear `offset + 0x10000000` que o harness usa para o resto (a convenção do `ICM` ctor `0x10CA68D1` e das rotinas em `0x10CA9xxx` pode precisar da mesma correção).
- Consequência prática: antes de seguir o monitor de dispositivos é preciso saber a regra de realocação desse módulo (base de carga e tabela de relocação). Sem isso, qualquer ponteiro de função seguido por mim (`0x10CA9C90` incluído) pode apontar para o lugar errado.

## 109. Correção: a conversão de endereço do `APPS.bin` usada nas seções 104 a 108 estava errada

- `APPS.bin` é um ELF; o segmento principal (`PT_LOAD` com `VA 0x1013A000`, deslocamento de arquivo `0x76000`, tamanho `0x12D2000`) dá **`VA = deslocamento_no_arquivo + 0x100C4000`**, e não `+ 0x10000000`. Confirmado em tempo de execução (`ZWHEEL_LLE_PEEK=0x10CA68D0` mostra `F8B5 0546 0E46 1746`, os bytes do `ICM` ctor, que no arquivo estão em `0xBE28D0`); a "função" que eu lia em `0x10CA4200` era outro código, por isso o literal `0x112030AC` caía em instruções.
- Efeito: os VAs de código do `APPS.bin` obtidos de deslocamentos de arquivo nas seções 105 a 108 estão deslocados em `0xC4000`. O monitor de dispositivos que chamei de `0x10CA9C90` é **`0x10D6DC90`**; os literais `0x7B03`/`0x7B04` do monitor estão em `0x10D6E0D4`/`0x10D6E0B0`; `0x108D2F58` é **`0x10996F58`** (obtém o `IHID`) e `0x10C91D08` é **`0x10D55D08`**; os literais `0xA0B88`/`0xA0B74` ficam em `0x10164B88`/`0x10164B74`. As conclusões lógicas (o monitor compara listas e envia `0x7B03`/`0x7B04`) não dependem do VA e continuam valendo; só a cobertura por `HITPC` das seções 107 e 108 foi medida nos endereços errados.
- Com a conversão certa, o monitor `0x10D6DC90` **é registrado** por `0x107ADE54`, que repete o padrão do `tectoy` da seção 99: cria a classe de registro (`0x105D3D78`), cria o sinal com `0x103F0E7C(registro, 0x10D6DC90, ctx, 0, &ctx+0xC)` (o callback é o monitor), obtém o `IHID` por `0x10996F58(ctx[0])` e chama o **slot 6** do `IHID` com o identificador do sinal; depois enumera por `0x10D55D08`. O chamador de `0x107ADE54` é um `bl` em `0x10996F50`.
- Medido: `0x107ADE54` **não** executa no boot do harness, nem o monitor. O registro do monitor repete o contrato do `IHID` que o harness já serve (slots 6, 3, 4 e 5), então um teste possível é chamar `0x107ADE54` à mão com um `ctx` válido e depois disparar o sinal.
- Novo: `ZWHEEL_LLE_PEEK=0xA,0xB` (com `ZWHEEL_LLE_DIALOG=1` e eventos extras) imprime 4 palavras de cada endereço do guest depois dos eventos, para conferir o mapeamento.

## 110. O registro do monitor OEM roda no harness; a enumeração esbarra no ponteiro do auxiliar

- `ZWHEEL_LLE_OEM_HID=1|2` (com `ZWHEEL_LLE_DIALOG=1` e um evento extra, `VCLOCK=5000 VCLOCK_MAX=8000`) chama `0x107ADE54(ctx)` à mão com `ctx[0] = IShell` (`=1`) ou `ctx[0] = &IShell` (`=2`, um nível de indireção a mais) e captura o sinal do monitor.
- `=1` falha cedo (`UC_ERR_FETCH_UNMAPPED pc=0xE12FFF1E` em `0x105D3DCC`: o auxiliar `0x105D3D78` desreferencia `ctx[0]` duas vezes). `=2` passa: `[ISCB] sinal do monitor OEM: callback=0x10D6DC90 ctx=0x301A8CC8`, ou seja, o registro do monitor roda até a criação do sinal, como no `tectoy`.
- Disparando o monitor (`0x10D6DC90(ctx)`) ele sai logo (`rc=0x2F007100`, `draws+0`) porque a enumeração `0x10D55D08` falha antes: `0x10F4AA1C(hid, IID 0x0106C3FD, 0, 0, &out)` não devolve o objeto e o código cai em um `DBGPRINTF` cujo ponteiro de funções auxiliares (um global do módulo OEM, endereço calculado em `0x10D55D6C` a partir de um literal relativo) não é o do harness (`pc=0x10D55D84`, leitura de `[r0+0x9C]` com `r0=0x101145CD`). O endereço que o código monta (`0x1098885D`, ímpar) mostra que há uma convenção de acesso a globais (tabela de globais do módulo, não um endereço simples) que eu ainda não decodifiquei, então não sei onde pôr o ponteiro das funções auxiliares para esse trecho.
- Estado: confirmado que o monitor OEM usa o mesmo contrato do `IHID` (slot 6 com o sinal), e que a chamada de enumeração precisa de mais de um método do `IHID` (a consulta com o IID `0x0106C3FD`, provavelmente o mesmo tipo de evento da seção 100) e de um global do módulo OEM inicializado. Os dois são trabalho de inicialização do módulo OEM, que fica para o LLE do serviço OEM.

## 111. A convenção de globais: `g = ldr [pc,#X] + pc` e `[g-4]` é o ponteiro das funções auxiliares

- Em `tectoy` o par `ldr r6, [pc, #lit]` + `add r6, pc, r6` seguido de `ldr r0, [r6, #-4]` calcula `g = 0x16000200` (`MOD_CODE`, o ponto de entrada `AEEMod_Load`) e lê `[g-4] = [0x160001FC]`, a palavra que o carregador de módulos grava logo antes do código com o ponteiro da tabela de funções auxiliares (`AEEHelperFuncs`, `DBGPRINTF` em `+0x9C`). Isso é o que o harness já fornece (`pfx` do `tectoy.mod`).
- No código do `APPS.bin` (`0x10D55D6C..0x10D55D74`) o mesmo idioma dá `g = 0x10988861` (endereço de uma função Thumb, `0x10988860`, com o bit Thumb ligado): `[g-4]` cai em `0x1098885D`, desalinhado; o ARM926 lê a palavra `0x1098885C` (`0x1145CDD0`, no harness igual ao arquivo) girada em 8 bits, e daí o `r0=0x101145CD` do fault da seção 110 (valor próximo, mas não igual: não confirmei a rotação exata).
- Leitura provável (não verificada): o "módulo" desse código tem a base `0x10988860`/`0x1098885C` e a palavra em `0x1098885C` (`0x1145CDD0`, um endereço da região RW `0x1140C000..`) é o ponteiro das funções auxiliares que o carregador do sistema grava; o literal carrega o bit Thumb por usar o endereço da função de entrada, e o código real não depende do alinhamento porque faz `bic` no endereço, o que o trecho em `0x10D55D74` não mostra. A conferência decisiva é ler o que existe em `0x1145CDD0` no harness (se é a tabela de funções auxiliares do OEM ou zeros).
- Próximo passo: `ZWHEEL_LLE_PEEK=0x1145CDD0,0x1145CDD4` para ver se a tabela existe e, se for zeros, preenchê-la com o mesmo `AEEHelperFuncs` que o `tectoy` usa (`0x10A7440C`) e repetir `OEM_HID=2`.

## 112. Medido: o alvo do ponteiro (`0x1145CDD0`) está zerado no harness

- `ZWHEEL_LLE_PEEK=0x1145CDD0,0x1145CDD4,0x10A7440C`: `0x1145CDD0` e `0x1145CDD4` são **zeros**; `0x10A7440C` (a tabela `AEEHelperFuncs` real do firmware, a mesma de `AEE_HELPER_TABLE_VA`) tem ponteiros válidos (`0x107C5C4D`, `0x107C5C55`, `0x109AA13D`, ...).
- Então, se a palavra em `0x1098885C` (`0x1145CDD0`) é de fato o ponteiro das funções auxiliares do módulo OEM, o carregador do sistema deveria ter copiado a tabela real para `0x1145CDD0`, e o harness não o fez: o `DBGPRINTF` do módulo cairia em um ponteiro nulo (`bx` para `0`). Isso casa com a ordem de grandeza do fault (um endereço derivado de `0x1145CDD0`), mas o desalinhamento de `g` (seção 111) continua sem explicação e a rotação exata não bate, então **não** tratei isso como causa confirmada.
- Experimento que decide (não feito): copiar `0x10A7440C..+0x200` para `0x1145CDD0` e repetir `OEM_HID=2`; se o monitor avançar além do `DBGPRINTF`, a hipótese está certa e o harness ganha a inicialização que falta para o módulo OEM de entrada.

## 113. Experimento refutado: copiar a tabela de auxiliares não muda o fault

- `ZWHEEL_LLE_OEM_TABLE=1` (com `OEM_HID=2`) copia `0x200` bytes de `AEE_HELPER_TABLE_VA` (`0x10A7440C`) para `0x1145CDD0` antes de chamar `0x107ADE54`. Resultado: **idêntico** (`pc=0x10D55D84`, `r0=0x101145CD`). Faz sentido: o Unicorn faz a leitura desalinhada de `0x1098885D` sem rotação (bytes `CD 45 11` + o primeiro byte `10` da palavra seguinte = `0x101145CD`), então `r0` nunca vira `0x1145CDD0` e a tabela copiada não é consultada.
- Isso também mostra que **`g` ímpar não é um endereço de global real**: no ARM926 a leitura desalinhada giraria a palavra (`0xD01145CD`), outro lixo. Ou seja, o literal `0xFFC32AE9` em `0x10D55F90` não vale o que o harness vê. A hipótese que sobra é que o carregador do sistema corrige (relocação) esses literais ao carregar o módulo OEM: `APPS.bin` não tem seções nem relocações (`readelf -S/-r` vazios), então qualquer correção estaria em uma tabela própria do firmware, que não localizei.
- Hipótese anterior (tabela zerada em `0x1145CDD0` como causa) está, portanto, **refutada** como causa do fault; a seção 112 vale só pelo dado medido (a região está zerada).
- Estado: a frente "OEM sem injeção" depende de entender e aplicar a relocação de literais do módulo OEM carregado pelo sistema. Sem esse dado, cada novo auxiliar do OEM que eu chamar à mão vai tropeçar no mesmo padrão. Fica registrado como bloqueio de conhecimento, não de código.

## 114. Resolvido: o monitor OEM envia `0x7B03` sozinho (sem injeção) quando o `IHID` do harness muda a lista

- **A chave era a convenção de globais** (seções 111 e 113). Em `APPS.bin` há 60 sites `ldr rX,[pc,#lit]; add rX,pc,rX; ldr rd,[rX,#-4]` com `g = 0x10988861` (endereço de uma função Thumb com o bit 0). Os outros módulos do firmware usam `g` par (`0x108388FC`, `0x10DEB518`, ...) e o prefixo `[g-4]` vale `0x10A7440C`, a tabela `AEEHelperFuncs` real. Os 60 sites ímpares **também** querem essa tabela: o Unicorn lê o endereço desalinhado e devolve lixo. `ZWHEEL_LLE_OEM_FIXLDR=1` varre o segmento principal do APPS (`0x1013A000`, `0x12D2000`), acha esses 60 sites e, no gancho de código, entrega `AEE_HELPER_TABLE_VA` no registrador de destino e pula a instrução.
- Com isso `0x107ADE54(ctx)` (inicialização do monitor, `OEM_HID=2`) termina com `rc=0`: registra o sinal do monitor (`0x10D6DC90`), chama o slot 6 do `IHID` e enumera.
- **Contrato da enumeração** (`0x10D55D08`): `IHID->vtbl[7](hid, 0x0106C3FD, buf, n, &quantos)` em duas chamadas: com `buf=0` devolve só a contagem em `*quantos`, depois preenche `buf` com os ids (4 bytes cada). O monitor guarda contagem e lista em `ctx+4`/`ctx+8` e, a cada disparo, compara a lista nova com a guardada; **dispositivo novo** gera `shell->vtbl[21](shell, 3, classe_do_applet, 0x7B03, 0, item)`, dispositivo que sumiu gera `0x7B04`. `classe_do_applet` vem do slot 8 do shell (applet ativo); o harness devolve `0x01070798` com `OEM_HID`.
- **Resultado medido** (`ZWHEEL_LLE_HID_DEVICES_INIT=0 ZWHEEL_LLE_HID_EVENT=1 ZWHEEL_LLE_OEM_FIXLDR=1 ZWHEEL_LLE_OEM_HID=2 ZWHEEL_LLE_DIALOG=1`, `VCLOCK=5000 VCLOCK_MAX=8000`, um evento extra qualquer como `0x7b0c:0`): na inicialização a lista tem 0 dispositivos; no disparo do monitor ela tem 1 e aparece `[shell-slot21] r1=3 r2=0x01070798 r3=0x00007b03 lr=0x10d6dfc4`, o applet recebe o evento, executa `0x1607395C` e o construtor do diálogo `0x16041C40` (`[hitpc]`), tudo sem injetar `0x7B03`. Com a lista igual na inicialização e no disparo (`HID_DEVICES_INIT` não definido) o monitor não envia nada, como deve ser: só reporta mudança.
- Variáveis novas: `ZWHEEL_LLE_OEM_FIXLDR`, `ZWHEEL_LLE_HID_DEVICES_INIT`, `ZWHEEL_LLE_HID_DEVICES`. O gate padrão (sem elas) não muda: `PASS draws=1574 timers=197 textos=24 eventos=57`.
- Corrige a seção 113: a hipótese "relocação de literais" estava errada; faltava só emular a leitura desalinhada que o hardware real trata como leitura do prefixo.

## 115. O analógico do Z-Pad vira `AVK` setas dentro do `tectoy` (medido)

- Novas variáveis (só com `ZWHEEL_LLE_HID_EVENT`): `ZWHEEL_LLE_HID_REPORT`, `ZWHEEL_LLE_HID_DESC11` e `ZWHEEL_LLE_HID_DESC12` (`"w0,w1,w2,..."`, até 25 palavras) preenchem os buffers que o dispositivo devolve nos slots 10 (relatório), 11 e 12 (descritores). `ZWHEEL_LLE_HITPC` agora imprime também `r1`.
- Layout deduzido de `0x16034760` e confirmado pela medição: descritor do slot 11 = `[1]` mínimo de X e `[2]` mínimo de Y; descritor do slot 12 = `[1]` máximo de X e `[2]` máximo de Y; relatório = `[1]` X e `[2]` Y. Com `DESC11="0,0,0"`, `DESC12="0,255,255"` e o dispositivo aberto (`HID_EVENT=0`), o sinal do dispositivo (`0x16034C30`) entrega ao applet (`0x1606DDBC(applet, tecla)`):
  - `REPORT="0,0,128"` (X no mínimo) → **`0xE033`** (esquerda);
  - `REPORT="0,255,128"` (X no máximo) → **`0xE034`** (direita);
  - `REPORT="0,128,0"` (Y no mínimo) → **`0xE031`** (cima);
  - `REPORT="0,128,255"` (Y no máximo) → **`0xE032`** (baixo).
  Os chamadores `0x16034888` (horizontal) e `0x16034908` (vertical) de `0x16034964` confirmam o eixo; os códigos internos `0x10..0x13` da seção 103 são traduzidos por `0x16034914` para essas teclas.
- Resultado: a entrada do controle chega ao applet **pelo caminho real do `tectoy`**, sem chamar o `HandleEvent` à mão; o harness só precisa servir o `IHID` e o dispositivo (seções 101 a 102 e 114). Os botões digitais (por exemplo o "1" do diálogo) usam outro campo do relatório, ainda não decodificado.

## 116. O caminho HID do `tectoy` é só analógico; os botões digitais não passam por ele

- `0x16034C30` (sinal do dispositivo) chama `ReadReport` (slot 10) e `0x16034760(applet, ctx)`; essa função inteira (`0x16034760..0x1603490C`) só calcula **quatro bits de direção** em `r4` (bit0 = X alto, bit1 = X baixo, bit2 = Y alto, bit3 = Y baixo, com zona morta de 25%/75% sobre a faixa dos descritores e o fator `[applet+0x35D0]`), compara com o estado anterior em `[ctx+0x198]` e emite **pressionar** (`0x16034964` → `0x1606DDBC`) ou **soltar** (`0x16034A30` → `0x1606DE5C`) para os códigos internos `0x10..0x13`. Não lê nenhum campo de botão do relatório.
- Conclusão: o botão "1" da mensagem `0x5EE` não chega por este caminho. Os botões digitais do Z-Pad chegam ao applet como teclas comuns entregues pelo sistema (`EVT_KEY`/`AVK_*`), no mesmo canal do teclado, portanto fora do `IHID`. Isso casa com o resultado das seções 92 e 120 (teclas `0xE064`, `0xE020`, `0xE021` entregues direto ao applet com `rc=0`): o `tectoy` só reage às setas analógicas via HID e deixa o resto da tela para o tratador de teclas do diálogo.
- O que isso fecha: não há "campo de botões" a decodificar no relatório. O que continua em aberto é qual tecla comum fecha o diálogo `0x5EE` e por qual tratador, ou seja, a pergunta da seção 94 (`0x16041A6C` testa o bit 0 de `[[ctx]+0x2138]`), não o HID.

## 117. Teclas no diálogo criado pelo caminho real (0x7B03 do monitor OEM)

- `ZWHEEL_LLE_OEM_KEYS="0xE064,0xE021,..."` (com a cadeia da seção 114) entrega `EVT_KEY` ao tratador do diálogo que o **monitor OEM** abriu, em vez de um diálogo montado à mão. Resultado: o diálogo existe em `[pApplet+0x33EC]=0x301B6F08`, tratador `0x16041A6C`, ctx `0x301B6EA8` (os mesmos papéis da seção 93), e as teclas dão `0xE064 rc=0`, `0xE021 rc=0`, `0xE020 rc=0`, **`0xE030 rc=1`**, `0xE035 rc=0`, `0xE031 rc=0`. O ponteiro do diálogo não muda em nenhuma delas.
- Ou seja, o diálogo nascido do caminho real se comporta igual ao fabricado nas seções 92 a 94: só CLR (`0xE030`) e a notificação de comando `0x801/0x5064` (seção 94) são tratadas. "Ponteiro inalterado" não prova que o diálogo continua aberto (não sei se o applet zera `[+0x33EC]` ao fechar), então não conclui "não fecha": só que nenhuma dessas teclas muda o estado visível pelo ponteiro.
- Fica registrado o que **não** foi feito: entregar o `1` como o sistema o entregaria (tecla do teclado, pelo RootForm com o diálogo no topo do foco) e conferir o quadro. A seção 94 mostrou que o diálogo é formulário comum e não modal, então a tecla segue a cadeia de foco normal; replicar isso exige a cadeia de foco do RootForm do harness, que a bancada não reproduz.

## 118. O diálogo do `0x7B03` real não se fecha sozinho no relógio virtual medido

- Cadeia da seção 114 com `VCLOCK_MAX=60000` e `HITPC=0x160419C4,0x16041A6C`: o disparo do monitor desenha (`draws+94`), o tratador do diálogo `0x16041A6C` recebe um único evento (`0x800`, `lr=0x1042905D`) e o destrutor `0x160419C4` **não** executa até o fim da execução (895 temporizadores vencidos). O `tectoy` não tem fechamento por tempo nesse intervalo.
- Junto com a seção 117 (só CLR tratada), sobram duas explicações para o "pressione 1": a tecla do sistema não passa pelo caminho que a bancada reproduz, ou o fechamento depende de um evento de comando que o sistema gera ao detectar o botão (`0x801/0x5064`, seção 94, que dá `rc=1` mas também não fecha). Não distingui as duas. O gate padrão não é afetado (as variáveis só valem quando definidas; esta corrida longa tem totais próprios, `FAIL` esperado por não ser o cenário do gate).

## 119. Como o diálogo trata teclas: bit 0 de `[applet+0x2138]` e o tratador de diálogo do firmware

- Tratador do `tectoy` `0x16041A6C`, ramo `EVT_KEY` (`0x16041B18`): se o bit 0 de `[[ctx]+0x2138]` (`[pApplet+0x2138]`) está ligado, **consome toda tecla** (`rc=1`); senão repassa ao próximo tratador (`[ctx+0x14]`, com `[ctx+0x18]` como objeto). Medido com `ZWHEEL_LLE_OEM_KEYS_FLAG=1`: `0xE021`, `0xE064` e `0xE020` passam de `rc=0` para `rc=1`; o valor natural do campo no diálogo criado pelo caminho real é `0`, e ninguém na bancada o liga.
- O "próximo tratador" do diálogo real é `0x10426505` (Thumb, **dentro do `APPS.bin`**, é o tratador de eventos do formulário de diálogo do firmware): para `EVT_KEY` (`0x100`) ele compara a tecla com `0xE030` (CLR, literal em `0x1042690C`, seguida de `0x506B`, `0x506A`, `0x507B`) e com o campo `[dlg+0x28]` (código de tecla configurado; vale `0` neste diálogo); se bate, chama `dlg->vtbl[3]` (HandleEvent do próprio diálogo) em `0x10426558`. Medido: `0xE030` chega a `0x10426558` (`rc=1`); as outras teclas caem em `0x1042662E` (`rc=0`).
- Ainda assim o destrutor `0x160419C4` não executa depois de `0xE030`, então o evento que o ramo `0x10426558` entrega ao diálogo não o fecha por si só; o que fecha precisa de outro passo que não identifiquei (um comando `0x801` com o par `0x506A`/`0x506B`, que são as constantes ao lado de CLR, é o candidato mais próximo; não testei esses valores).
- Resposta parcial à pergunta do "pressione 1": o diálogo **não** tem o `1` como tecla de fechar (`[dlg+0x28]=0`); o `1` deveria ser tratado antes, pelo applet/RootForm, o que não acontece nas teclas testadas.

## 120. `EVT 0x800` no diálogo é consulta de propriedade, não comando

- `ZWHEEL_LLE_OEM_CMDS="0x506A,0x506B,..."` (com a cadeia da seção 114) entrega `EVT 0x800` ao tratador do diálogo real com `wp` = id e `dwp` = ponteiro de um buffer zerado. Com `dwp` pequeno (`0` ou `1`) o tratador do firmware escreve em `[dwp]` e dá `UC_ERR_WRITE_UNMAPPED` (`0x1042662A`, `0x1042663A`, `0x1042664A`), o que mostra que `dwp` é ponteiro de saída: esse evento **consulta** propriedades (a leitura anterior de `0x801/0x5064` como "comando" da seção 94 precisa ser relida com essa chave).
- Medido: `0x506A` e `0x506B` voltam `rc=1`, saída `0`; `0x507B` e `0x5064` voltam `rc=1` com saída `1` (o diálogo declara essas duas propriedades ligadas). O destrutor `0x160419C4` não executa em nenhum caso.
- Estado: nenhuma tecla (`0xE020`, `0xE021`, `0xE030`, `0xE035`, `0xE064`) nem consulta fecha o diálogo na bancada. Se o fechamento depender do `1` do Z-Pad, a entrega dele não passa por nenhum caminho que a bancada alimenta, ou o diálogo só fecha por uma ação do próprio applet (por exemplo ao receber `0x7B04`/novo `0x7B03`, que não testei com o diálogo aberto).

## 121. Um segundo `0x7B03` substitui o diálogo (o destrutor roda); a saída do dispositivo não gerou `0x7B04`

- `ZWHEEL_LLE_OEM_POLL2=N` (cadeia da seção 114) dispara o monitor uma segunda vez com `N` dispositivos na lista (ids `1..N`).
- `N=2` (entra o id 2): o monitor envia **outro** `0x7B03` (`lr=0x10D6DFC4`), o applet refaz o diálogo e o antigo é destruído: `[hitpc] 0x160419C4 r0=0x301B6EA8 lr=0x10426B03` (chamado de dentro do código de diálogo do firmware) e `[pApplet+0x33EC]` passa de `0x301B6F08` para `0x303092D0`. O fechamento que a bancada não conseguia com teclas acontece quando o applet substitui o diálogo.
- `N=0` (some o id 1): **nenhum** `0x7B04` é enviado (um único `[shell-slot21]`, o do primeiro disparo), o diálogo continua `0x301B6F08`. Não sei por que: o ramo de `0x7B04` do monitor (`0x10D6DE00` em VA real, seção 109) pode exigir uma lista nova não vazia, ou outro estado em `ctx+4/ctx+8`; a hipótese de que a contagem `0` sai antes do laço de comparação é provável (o laço `0x10D6DE20` só roda se `[sp+8] != 0`), mas não a confirmei.
- Consequência: o tratador de "controle desconectado" (`0x5ED`) não foi exercido neste caminho real; para testá-lo é preciso trocar a lista por outra não vazia sem o id 1 (por exemplo `[2]`), que o stub atual não oferece (ele devolve sempre `1..N`).

## 122. `0x7B04` pelo caminho real: lista `[1]` → `[2]` substitui o diálogo por outro

- `ZWHEEL_LLE_OEM_POLL2_IDS="2"` (com `OEM_POLL2=1`) faz o stub devolver exatamente os ids dados no segundo disparo (e define a contagem), em vez de `1..N`.
- Resultado: com a lista indo de `[1]` para `[2]` o monitor envia **`0x7B04`** (`[shell-slot21] r3=0x00007B04 lr=0x10D6DED4`, o ramo "sumiu" da seção 109) e o diálogo antigo é destruído (`0x160419C4`, `lr=0x10426B03`); `[pApplet+0x33EC]` passa de `0x301B6F08` para `0x303092B0`, ou seja, o applet monta o diálogo de desconexão (`0x5ED`, "Please reconnect Z-Pad.") no lugar do de conexão. Nessa corrida **não** apareceu um segundo `0x7B03` para o id 2 novo: o monitor trata a remoção e para (não verifiquei se isso vale sempre ou só neste layout de listas).
- Fecha a pergunta da seção 121: o `0x7B04` sai do monitor pelo caminho real, com o contrato do `IHID` já servido, e o diálogo muda de acordo com o estado do controle.

## 123. Confirmado: o diálogo novo é o `0x5ED`

- `ZWHEEL_LLE_HITPC_ALL=1` faz o `HITPC` avisar em **todas** as execuções do PC, não só na primeira. Com `HITPC=0x1607395C` (abre o formulário de mensagem; `r1` = id da string) na cadeia `OEM_POLL2=1 OEM_POLL2_IDS=2`: primeiro `r1=0x05EE` ("Z-Pad connected, press '1' button to continue."), depois `r1=0x05ED` ("Please reconnect Z-Pad.").
- Ou seja, o ciclo completo roda pelo caminho real do firmware: lista `[]`→`[1]` gera `0x7B03` e a mensagem `0x5EE`; lista `[1]`→`[2]` gera `0x7B04`, destrói o diálogo e abre a mensagem `0x5ED`. A substituição do diálogo (e não um `1` do usuário) é o que o fecha na bancada.

## 124. A tecla SELECT chega ao botão do diálogo, mas não fecha

- A única constante de tecla do `tectoy` é `0xE035` (SELECT) em `0x160418D0`, ao lado de `0xE034`, no fim de um tratador de widget (`0x16041834..0x160418CC`): o botão do diálogo é ativado por SELECT/direita, não por `AVK_1` (que não aparece como constante no módulo).
- `ZWHEEL_LLE_OEM_KEYS_CREATED=0xE035` entrega a tecla (`vtbl[3]`) a cada um dos últimos 40 objetos criados, depois do `0x7B03` real. O objeto `clsid=0x01028E3F` criado logo depois do diálogo (`0x301B6F90`, filho de `0x301B6F08`) responde `rc=1` (as outras instâncias da mesma classe também; as de `0x01028E35` dão `-2`, falha do harness ao chamar). O tratador do diálogo `0x16041A6C` recebe então uma rajada de eventos (`0x800`, `0x801`, `0x100`, `0x101`, `0x104`, `0x110`), mas o destrutor `0x160419C4` **não** executa e `[pApplet+0x33EC]` continua `0x301B6F08`.
- Leitura: a ativação do botão chega ao tratador do diálogo, mas o comando que fecha não é gerado (ou o diálogo trata e não destrói). A chamada solta aos 40 objetos mistura widgets que não são do diálogo, então a rajada não prova que a causa seja o botão; falta chamar **só** o botão `0x301B6F90` e comparar os eventos que o diálogo recebe antes e depois.

## 125. Correção da seção 124: `vtbl[3]` dos widgets não é `HandleEvent`

- `0x113412B4` (o `vtbl[3]` do objeto `clsid=0x01028E3F` na seção 124) recebe **um retângulo** em `r2` (lê `ldrh [r6]`, `[r6+2]`, ...) e não `(evt, wp, dwp)`: é um método de geometria/invalidação, não o `HandleEvent` do botão. Logo, os `rc=1` de `OEM_KEYS_CREATED` e de `OEM_KEYS_OBJ` na seção 124 **não** mostram que o botão tratou o `SELECT`; mostram que esse método de retângulo devolveu 1 com uma tecla no lugar do retângulo. A leitura "o SELECT chega ao botão" fica retirada.
- Medido com o `HandleEvent` de widget conhecido (`0x1133EB14`, o mesmo usado em `KEY_WIDGET`, passado por `ZWHEEL_LLE_OEM_KEYS_HE=0x1133EB15` e `ZWHEEL_LLE_OEM_KEYS_OBJ=0xOBJ:0xKEY`): `AVK 0xE035` em `0x301B6F90` dá `rc=0` e nenhum evento chega ao tratador do diálogo. O botão não ativa (provavelmente exige foco/habilitação que a bancada não dá), mas não chequei esses campos.
- Também na rajada de criação o diálogo recebe `0x801` com `wp=0x507B`, `0x5064` e `0x5065` (lidos com `HITPC_ALL`, que agora imprime `r2`): são os comandos dos botões do diálogo, na ordem em que o firmware os registra.
- `ZWHEEL_LLE_HITPC` imprime também `r2`.

## 126. `0x1133EB14` não é um tratador de teclas

- Lido em Thumb: `0x1133EB14` compara o segundo argumento com `0x800`, `0x700`, `0x701`, `0x702` e constantes de propriedade (a de `[pc+0x3D8]`), lê argumentos extras da pilha (`[sp+0x34]`) e mexe em bits de estado do widget (`[this+0x3C]` bit 3, `[this+0x20+0x1C]`). É um tratador de **propriedades** do widget (`SetProperty`/`GetProperty`), não de `EVT_KEY`: por isso `AVK 0xE035` dá `rc=0` nele e a seção 125 não mostra que o botão "não ativa".
- Efeito sobre o que foi escrito: o nome `widget-he` usado nas seções 92 e 120 para `0x1133EB14` e o resultado "teclas em widgets dão `rc=0`" ficam sem valor como prova sobre o tratamento de teclas do botão. O `HandleEvent` real do botão (o que recebe `EVT_KEY`) continua não identificado.
- Para achá-lo sem adivinhar: com o botão focado no harness, seguir o caminho de uma tecla já tratada (o `CLR` `0xE030` do diálogo chega a `0x10426558`, seção 119) e olhar quem o `RootForm` chama a seguir, em vez de varrer `vtbl[3]`.

## 127. Pelo formulário raiz, só o CLR chega ao diálogo

- `ZWHEEL_LLE_OEM_KEYS_ROOT="0xE030,..."` entrega `EVT_KEY` ao formulário raiz do applet (`[pApplet+0x24]=0x30040BF0`, `HandleEvent=0x104269DF`, do firmware), como o sistema faria, com o diálogo do `0x7B03` real aberto.
- Medido: `0xE030` (CLR) é roteada até o tratador de diálogo do firmware (`[hitpc] 0x10426558 r0=0x301B6F08 r1=0xE030`, o objeto é o diálogo) e devolve `rc=1`; `0xE035` (SELECT), `0xE034` e `0xE021` devolvem `rc=0` e não chegam ao diálogo. O destrutor `0x160419C4` não executa e `[pApplet+0x33EC]` continua `0x301B6F08`.
- Hipótese (**não verificada**): o "1" da mensagem `0x5EE` é o botão do Z-Pad que o sistema mapeia para CLR/voltar, já que é a única tecla que o diálogo aceita. Se for isso, o que falta é descobrir por que `0x10426558` aceita a tecla e não fecha: a chamada seguinte (`dlg->vtbl[3]` com `r1=r3`) pode depender de um estado do diálogo (por exemplo `[dlg+0x28]=0`, que impede o fechamento) que a bancada não monta como o sistema.

## 128. `[dlg+0x28]` é a tecla de aceitar do diálogo, mas aceitar não o destrói

- `ZWHEEL_LLE_OEM_DLG_KEY=0xTECLA` grava `[dlg+0x28]` (16 bits) antes das teclas. Medido pelo formulário raiz (`KEYS_ROOT=0xE021,0xE030`): com `0` ou `0xE030` só o `0xE030` chega a `0x10426558` (`rc=1`); com **`0xE021`** o `0xE021` chega a `0x10426558` (`rc=1`) e o `0xE030` seguinte dá `rc=1` **sem** passar por `0x10426558`. Ou seja, `[dlg+0x28]` é o código da tecla que o diálogo aceita além do CLR, e a primeira aceitação muda um estado (a segunda tecla é consumida mais cedo).
- Em nenhum caso o destrutor `0x160419C4` executa nem `[pApplet+0x33EC]` muda. Então "aceitar" não destrói o diálogo na bancada: ou a destruição é adiada para um evento que o harness não entrega, ou ela é feita pelo applet em outro momento (como a substituição por um novo `0x7B03`/`0x7B04`, seções 121 e 122, que foi o único fechamento observado).
- O código de tecla do botão "1" do aparelho continua desconhecido; com `[dlg+0x28]=0` (o valor natural) só o CLR é aceito.

## 129. O botão "1" é `AVK_GP_1` (Guia do Desenvolvedor Zeebo 0.97 + tabela do firmware)

- Fonte local autorizada (`docs/remote/ZeeboDeveloperGuide0.97.pdf`, seções 4 e 6.3/6.4): os botões 1 a 4 do controle são `AEEUID_HIDJoystick_Button_1..4`, mapeados para **`AVK_GP_1..4`**; o botão 1 é o "enter/confirmar" da interface, o 2 é "voltar", o 3 é "informações" e o 4 depende da tela. `Start` = `AVK_SELECT`, `Back` = `AVK_CLR`, direcional = setas, polegares = `AVK_SOFT1/2`, ombros = `AVK_GP_5/6/SL/SR`. O guia diz que os botões chegam por `IHIDDevice_RegisterForButtonEvent`/`GetNextButtonEvent` e que o SDK traz um remapeamento (`AEEHIDButtons.c`) para o código de tecla.
- O `tectoy` **não** registra eventos de botão: só há duas chamadas à criação de sinal (`0x1602FC30`, em `0x16084AF8` e `0x16086624`): a conexão do HID e o eixo do dispositivo (seções 99 e 103). Os botões chegam então como `EVT_KEY` do sistema, pelo caminho de teclado.
- Códigos: no `APPS.bin` há uma tabela `{0xE063, 0xE064, 0xE065, 0xE066, ptr, ptr, ...}` em `0x1071C7A4` (quatro códigos consecutivos seguidos de ponteiros); o encaixe com os quatro botões é **inferência** (não vi a função que a lê), assim `AVK_GP_1 = 0xE063` seria a tecla do "1". Outras palavras `0xE064/0xE065` aparecem em código (`0x103589B8`, `0x10426904`, `0x1057BCAC`, ...).
- Medido (diálogo do `0x7B03` real, `ZWHEEL_LLE_OEM_KEYS_ROOT=0xE063..0xE066`, `ZWHEEL_LLE_OEM_KEYS_ROOT_EVT=0x100|0x101|0x102`): nenhuma combinação chega ao diálogo nem o fecha; só `0xE030` com `EVT_KEY` (`0x100`) é aceita (`rc=1`). Então a tecla do "1" não é tratada por este formulário do jeito que a bancada entrega, ou o diálogo só a reconhece depois de ter `[dlg+0x28]` ajustado (valor `0` aqui, seção 128), que o construtor `0x16041C40` deveria definir a partir do recurso `0x5EE` e não define na bancada.
- Novas variáveis: `ZWHEEL_LLE_OEM_KEYS_ROOT_EVT`; `[oem-keys]` agora imprime os 0x60 bytes do diálogo.

## 130. Mapa do `EVT_APP_START` do `tectoy` e o que a cadeia real do Z-Pad não dispara

- `HandleEvent` do applet (`0x1606B3F4`): primeiro repassa o evento ao formulário raiz (`[applet+0x24]`, `vtbl[3]`) e só trata ele mesmo se o formulário devolver 0; o `switch` do applet cobre `0..3`, `8`, `0x110`, `0x400`, `0x7000`, `0x7B02..0x7B04`, `0x7B0A/B/E` e **não** trata `EVT_KEY` (`0x100`): teclas só chegam à interface pelos formulários.
- `EVT_APP_START` (`0`) executa `0x1607185C(applet, 0)`: `0x1606C330` (pré-condição), `0x1606D074`, `0x16027FC4`, cria a classe `0x01006C02` em `applet+0x3580` (sucesso, `r5=0`, ramo `0x160718FC` → `0x160716E4`), consulta `0x160777A0` (`0` no boot: ramo sem argumento de lançamento, `0x16071968`), chama `0x1606DEFC` (que cria o objeto principal por `0x16001910(applet+0x2C, applet, [+0x20], [+0x24])`, aloca `0x34` bytes e usa o arquivo de `tectoymain.c`, e devolve sucesso) e termina em `0x16071BBC`. `EVT_APP_RESUME` (`3`) roda `0x1606B588`: `rc=1`, `draws+43`, sem tocar na região de montagem do menu (`tectoy+0x22D00..0x23500`, cobertura 0).
- Com a cadeia real completa (monitor OEM com `0x7B03` + dispositivo aberto por `HID_EVENT=0` + analógico, seções 114 e 115) nenhum dos pontos que levariam ao menu/palco executa: `0x16064A70`, `0x16064E20` e os chamadores de `0x16064A70` seguem sem rodar; roda só `0x160652FC` (construtor do controlador de UI) e o formulário `0x5EE`.
- Interpretação (hipótese): a tela do `0x5EE` é um passo intermediário e o menu principal depende de um evento/estado posterior ao "pressione 1" (a tecla do botão 1 é `AVK_GP_1`, seção 129); sem o código do tratador de tecla do diálogo de firmware não reproduzi essa transição.
- Corrige a seção 108/109 em um ponto: `0x16087528` é o tratamento de **remoção** de dispositivo (libera os objetos em `+0x2C`, `+0x30`, `+0x10` da entrada), não "conexão"; a conexão é `0x16084A10`. Com `HID_EVENT=1` o harness dispara o ramo de remoção; para conexão use `HID_EVENT=0`.

## 131. O formulário de diálogo do firmware fala um protocolo de propriedades; o `0x5EE` não instala ouvinte de fechamento

- O tratador `0x10426504` (firmware, Thumb) implementa um **protocolo de propriedades**: `EVT 0x800` = ler, `EVT 0x801` = gravar, `wp` = id, `dwp` = ponteiro (saída na leitura). Ids vistos: `0x5000` (pai, `[+0x20]`), `0x5064` e `0x5065` (liga/desliga e instala o filho `[+0x24]` com registro de retorno `0x10426D3F`), `0x5066..0x5069`, `0x506A/0x506B` (`[+0x58]`, `[+0x60]`), `0x506C`, `0x5074`, `0x507B`, `0x50C8/0x50C9` (`[+0x50]`, `[+0x54]`), e **`0x512F` = `[dlg+0x28]` (16 bits), a tecla de aceitar** (seção 128). O `EVT_KEY` só é tratado quando a tecla é `0xE030` ou igual a `[dlg+0x28]` (e `[+0x28]` não é 0).
- O ouvinte de fechamento do `tectoy` (`0x1604194C`, evento `0x1000`: chama o retorno em `[ouvinte+0x14]`, depois `[ouvinte+0x1C]` com o contexto `[ouvinte]`, e libera o objeto) é instalado por **uma única** rotina do `tectoy`, em `0x16063584` (monta `[o+0xC]=0x1604194C`, `[o+0x1C]=cb`, `[o]=ctx` e registra pelo slot 3 do diálogo), dentro da função de "mostrar formulário com retorno" que tem como início `0x16063504`. Medido: essa rotina **não executa** no boot nem na cadeia do `0x7B03`; o `0x1607395C` do `0x5EE` monta o diálogo sem retorno. Portanto o `0x5EE` não tem um ouvinte de fechamento: o destrutor `0x160419C4` só roda quando o applet substitui o diálogo (seção 121) ou quando outra tela o fecha.
- `ZWHEEL_LLE_OEM_NOTIFY=0xFN` chama `fn(dlg)` (ex.: `0x10426D3F`) com o diálogo real: devolve `dlg`, sem desenhar nem destruir.
- Consequência: a confirmação com "1" (`AVK_GP_1`) provavelmente não **fecha** o `0x5EE` por si; ela deve alimentar o estado do applet (`app+0x3610`, os bits de `0x7B02`, seção 83) para a tela seguinte. É o que falta testar: entregar `AVK_GP_1` pelo formulário raiz depois de configurar `[dlg+0x28]` pela propriedade `0x512F` (`EVT 0x801`) e conferir `app+0x3610`.

## 132. Medido: `AVK_GP_1` aceito pelo diálogo não muda o estado do applet

- Com `ZWHEEL_LLE_OEM_DLG_KEY=0xE063` (equivale a gravar a propriedade `0x512F`) e `ZWHEEL_LLE_OEM_KEYS_ROOT=0xE063` na cadeia do `0x7B03` real: a tecla chega ao tratador de diálogo do firmware (`0x10426558`, `rc=1`), o diálogo continua `0x301B6F08` e `app+0x3610` fica `0x46400000` (o mesmo valor visto depois do CLR na seção 81), sem desenho novo no momento da tecla. `[oem-root]` agora imprime `app+0x3610` e o total de desenhos.
- Ou seja, aceitar a tecla não basta: o "continuar" da tela depende de outra peça que não localizei (o retorno do `0x10426D3F` que o diálogo registra, ou o tratador do botão filho). O código-chave seguinte a ler é `0x10426D3E` (registro de retorno do diálogo) e o que o `0x10426558` chama em `dlg->vtbl[3]`.

## 133. `0xE063` é a única tecla de confirmação tratada, mas só pelo firmware

- `ZWHEEL_LLE_EXTRA_EVENTS="0x100:57443"` (`57443 = 0xE063`, o `AVK_GP_1` provável) no boot com `VCLOCK` de 1000 a 7000: `[extra-event] evt=0x100 wp=57443 rc=1`, enquanto `0xE064` e `0xE035` dão `rc=0`. É a primeira tecla de confirmação que o applet "trata" na bancada; confirma a tabela `0xE063..0xE066` da seção 129 para o botão 1.
- Mas a cobertura do `tectoy.mod` (`ZWHEEL_LLE_COV=0x16000000:0x16091000`, 9704 PCs) é **idêntica** com e sem a tecla, `app+0x3610` fica `0x46400000` e os timers não mudam: o `rc=1` vem do formulário raiz do firmware (`HandleEvent` do applet repassa o evento a `[applet+0x24]` antes de tratar), não de código do `tectoy`. A confirmação do "1" é, portanto, consumida pelo toolkit de formulários e não chega à lógica da Z-Wheel nesta bancada.
- Corrige a tabela de teclas de confirmação da wiki (12-01): lá `0xE064` foi tratado como "tecla de confirmar"; o certo é `0xE063` (botão 1) e `0xE064` (botão 2, voltar) pela tabela do firmware.
- `[extra-event]` agora imprime `app+0x3610` e o número de timers.

## 134. Onde o palco 3D é criado e quem o dispara (mapa estático, nada disso roda no boot)

- A classe `0x01028E14` (o `OwnerDrawWidget` do roller, seção 43) só aparece como literal em duas rotinas do `tectoy`: `0x16012C80` (fábrica genérica de widgets por tipo, com seis chamadores: `0x1600FED8`, `0x16010B40`, `0x16011998`, `0x16013010`, `0x16013578`, `0x1603679C`; o construtor de diálogo `0x16041C40` chega a ela por `0x16011998`) e **`0x160213D0`**, que cria o palco: tem um único chamador, `0x16021150`, e este tem quatro chamadores (`0x1604ECA0`, `0x16057714`, **`0x1606B1A4`**, `0x1606E2A8`). Nenhuma dessas rotinas executa no boot nem na cadeia do `0x7B03` (`HITPC`).
- `0x160213D0` grava em `[app+0x1E8]` o ponteiro `0x16020BDC`, e `0x16020BDC` é a rotina de **pintura de formulário**: pede um objeto ao formulário (`vtbl[3]`), configura uma superfície 640x480, e chama o gancho `[app+0x1E8]` (contexto `[app+0x1EC]`) antes de terminar. Outras rotinas gravam outros ganchos em `+0x1E8` (`0x1606321C` grava `0x1606B1A4`; `0x1601DD30` também; mais dez em `0x1605C1C4`, `0x1605C86C`, `0x1605D0E4`, `0x1605E77C`, `0x1605E830`, `0x1605F558`, `0x16060838`, ...), o que sugere uma máquina de estados de telas em que cada passo instala o gancho da próxima.
- Nenhuma das rotinas de passo (`0x1606321C`, `0x1601DD30`) nem `0x16020BDC` tem chamador estático nem ponteiro em palavra: são chamadas por ponteiro montado em tempo de execução (`ldr`+`add pc`), pelos manipuladores de eventos do applet, e o gatilho é o evento de pintura do formulário raiz, que a seção 43 já apontava como faltando.
- Experimento (`ZWHEEL_LLE_PAINT=0xINSTALADOR`, `0` = nenhum): chamar `0x16020BDC(app, RootForm, 0, 0)` à mão falha em `0x16020C34` (`[sp+0x24]=0`: o `RootForm` não devolve o objeto que a rotina espera no `vtbl[3]`), e o instalador `0x1606321C(app)` falha antes de gravar o gancho (`[+0x1E8]=0x27E4`, lixo). Os argumentos de `0x16020BDC` (o `r1` não é o `RootForm`) e o estado exigido por `0x1606321C` ainda são desconhecidos.
- Próximo passo concreto: descobrir qual objeto o `0x16020BDC` recebe em `r1` nas chamadas reais (ele é chamado dentro do `HandleEvent` de pintura) olhando o chamador dinâmico de `vtbl`, e qual evento/estado o `0x1606321C` espera em `app+0x210..0x214`.

## 135. A pintura de formulário (`0x16020BDC`) agora roda até chamar o gancho; o canvas do firmware devolve o `IBitmap` em `r0`

- `0x16020BDC(app, r1, ...)` recebe em `r1` o **canvas** `0x01028E13` (seção 45), não o `RootForm`: ele chama `canvas->vtbl[3]` (que faz `*out = display->vtbl[15]()`, método **sem argumento que devolve o `IBitmap` em `r0`**), depois `IBitmap::GetInfo` (`vtbl[12]`, 12 bytes), cria um bitmap compatível (`vtbl[13]`) e blita (640x480, `0x1E0`/`0x280`) antes de chamar o gancho `[app+0x1E8]` e liberar.
- O harness tratava o slot cru 15 do `IDisplay` (slot 16 após o deslocamento) só como `GetDeviceBitmap(this, &pBmp)` (saída por ponteiro) e devolvia `0`; com `r1` igual ao ponteiro do trampolim (o canvas chama por `blx r1` sem preparar `r1`), escrevia no trampolim e `*out` ficava `0`. Agora, se `r1` cai em código ou na região de trampolins (`0x2F000000..0x2F0FFFFF`), devolve o `IBitmap` em `r0`. Efeito no gate padrão: `PASS draws=1576 timers=197 textos=24 eventos=57` (eram `1574`; o `check-fast` continua verde).
- `ZWHEEL_LLE_PAINT_DISP=canvas` entrega o canvas a `0x16020BDC`: a rotina passa de `0x16020C34` até a chamada do gancho (`pc=0x16020CE8`, `[app+0x1E8]=0x27E4`, lixo), onde para. Falta um gancho válido em `[app+0x1E8]` e um passo que o instale: `0x1606321C(app)` falha em `0x16063250` ao chamar `vtbl[6]` de um objeto de `app` (`[r4+...]`) que está com lixo (`0x2590`), ou seja, depende de estado de `app` (objetos em `app+0x210`/`+0x214`) que só existe depois de uma etapa anterior da máquina de estados.
- Próximo passo: achar quem preenche `app+0x210`/`+0x214` e `app+0x1E8` em um boot real (varrer escritas com `ZWHEEL_LLE_WATCH` nessas posições e ver qual etapa as grava), e que evento do applet a dispara.

## 136. As rotinas de "cena" do `tectoy` não têm entrada pelos eventos do applet; os valores de `app+0x1E8/0x210/0x214` são modelo não relocado

- `ZWHEEL_LLE_WATCH` em `app+0x1E8` (`0x30024BE8`) e em `app+0x210..0x217` (`0x30024C10`): a única escrita no boot é a cópia da **imagem de dados inicial** do módulo (`0x160008D0`, cópia de 32 bytes por vez); os valores são deslocamentos de módulo, não ponteiros (`0x27E4`, `0x2BC4`, `0x2C27`, `0x2590`). Ou seja, eles **não** são objetos, e o `lr=0x2847` dos relatos é dado copiado pelo `ldm`, não um endereço de execução (`0x160008D0` é `memcpy`).
- Falha do instalador `0x1606321C` (seção 135): `0x16063250` chama `vtbl[6]` do objeto embutido em `app+0x1C0`, que no `tectoy` é uma estrutura de **`AEECallback`** (`+0x1C8` função, `+0x1CC` contexto, montada em `0x16061770`); o objeto que ele espera é preenchido por `0x160615D8`, que é o passo anterior da cena e tampouco roda.
- Mapa das rotinas de cena (todas sem chamador por `bl`, ligadas por ponteiros montados com `ldr`+`add pc`): `0x1601DEE0 → 0x1601DD30 → 0x1606B1A4 → 0x16021150 → 0x160213D0 (palco)`; `0x160615D8 → 0x1606321C → 0x1606B1A4`; `0x1605EBEC → 0x1605B8C4`; `0x16061430 → 0x160602B8`; `0x1605C42C/0x1605CF5C/0x1605D2E0/0x1605D8F8 → 0x1605D1F0 → 0x1605D0E4`. Gravadoras de `[app+0x1E8]`: `0x1605C1C4`, `0x1605C86C`, `0x1605D0E4`, `0x1605E77C`, `0x1605E830`, `0x1605F558`, `0x16060838`, `0x1606321C`, `0x160213D0`.
- Medição: `HITPC` nas 21 rotinas acima, no boot e depois de `EXTRA_EVENTS` `0x7B0A`(wp 0 e 1), `0x7B0B`, `0x7B0E`, `0x7B02`, `0x7000`, `0x8`, `0x110`: **nenhuma executa**. Nenhum evento do applet que testei entra na máquina de cenas.
- Hipótese (não verificada): a entrada é uma rotina de cena iniciada por um **temporizador ou retorno de `AEECallback`** registrado pelo próprio fluxo da animação de abertura (por isso `app+0x1C0` é um `AEECallback`), e depende de uma etapa de carga (bitmaps do roller) que a bancada não completa.
- Próximo passo: listar os registros de `ISHELL_SetTimer`/`AEECallback` feitos pelo `tectoy` no boot (endereços de retorno em `[timer]`) e ver qual deles aponta para uma rotina de cena; o `[timer-cb]` do harness já registra os endereços.

## 137. O retorno de `ISHELL_Resume` do `tectoy` não inicia cenas: é a checagem de SIM

- O único retorno que o `tectoy` registra no boot é `ISHELL_Resume` com `fn=0x16001750(app)` (`[Resume] cb=0x30027efc ... lr=0x16001644`): chama `[app+0x24]->vtbl[6](form, 1)` e salta para `0x16072464(app)`, que executa (`HITPC`).
- `0x16072464` chama `0x16068544(app)`, que cria a classe `AEECLSID_LCT_SIMCARD` (`0x01006C01`, nome em texto na string de erro `ERROR: Unable to create instance of AEECLSID_LCT_SIMCARD`, `tectoymain.c`) e chama `vtbl[3]` dela com um ponteiro de função do próprio `tectoy` (`0x16073B18`, é código, não string) e `app`: se devolve `0` o resultado é `0x28`; se não devolve, imprime `ERROR: Failed SIM Validity Check` e devolve `1`; se a criação falha, devolve `0x27`.
- O tratador `0x16072464` age assim: `0x28` → não faz nada (é o que acontece no boot: a bancada passa pela checagem); `0x27` → `0x1600F7B4(app)`; `1` → `0x1607157C(app)` (caminho de erro: "falha de SIM"). Ou seja, **não** é a entrada da sequência de cenas e não é onde se decide mostrar o menu. Interpretação (inferência pelas strings e pela ordem das chamadas): `0x28` equivale a "SIM válido".
- Corrige a expectativa das seções 135/136 sobre os retornos: nada que o `tectoy` registra no boot (um `Resume`, dois `SetTimerEx` do firmware com `ms=0`) aponta para uma rotina de cena.
- Efeito prático: a máquina de cenas só pode ser iniciada por eventos ainda não enviados (o diálogo `0x5EE` depende de `0x7B03`; o resto não tem gatilho conhecido). Voltar ao `HandleEvent` do applet e listar **todos** os `case` com os ramos que chamam rotinas de cena é o próximo passo concreto.

## 138. Raízes estáticas do palco 3D: 13 funções sem chamador, só uma executa (e é genérica)

- Subindo pelas arestas `bl` e pelos ponteiros montados com `ldr`+`add pc` a partir de `0x160213D0` (criador do palco), o grafo tem 157 funções e **13 raízes** (sem aresta de entrada): `0x1600100C`, `0x160014AC`, `0x1602E610`, `0x1605548C`, `0x160559FC`, `0x16055F64`, `0x16056BAC`, `0x1605C24C`, `0x1605E5F0`, `0x1605F92C`, `0x160632A8`, `0x1607EB74`, `0x16083580`. Nenhuma tem ponteiro em palavra de dados do módulo: são métodos de objetos chamados por `vtbl` ou retornos entregues ao firmware.
- `HITPC` nas 13 no boot: só `0x1600100C` executa, em quantidade (centenas de vezes, `r0=0x0102FA3E`, `r1=0x2F002000`): é uma rotina genérica de criação de instância usada por todo o aplicativo (`r0` é o `CLSID`), e não o gatilho. As outras 12 não rodam.
- Eventos do `HandleEvent` (`0x1606B3F4`) cobertos: `0, 1, 2, 3, 8, 0x110, 0x400` (subcasos `wp` `1..5`, `0xA`), `0x7000` e a faixa `0x7B02..0x7B0E`. Enviei `0x400` com `wp` `1..5` e `0x7000` com `wp` `1, 2, 5`: `rc=1` para `0x400` (exceto `wp=3`, `rc=0`), `rc=0` para `0x7000`, e nenhuma das 21 rotinas de cena (seção 136) nem os destinos `0x160728B8`, `0x1606D9F8`, `0x1606DA94`, `0x16043DF0`, `0x1607AC94`, `0x1601ABB0` roda além dos desvios que o boot já faz (o `0x16043DF0` é o `DBGPRINTF`).
- Conclusão: as 12 raízes são **métodos de objetos** (widgets/formulários do próprio fluxo de telas), chamados por `vtbl` depois que o primeiro formulário do menu existir; o primeiro elo da cadeia não está no `tectoy.mod`, e sim no firmware: o formulário raiz (`[applet+0x24]`, classe `0x01028E47`) precisa chamar um método do objeto de tela via `vtbl` ao ficar visível (evento de ativação/pintura). Esse é o gatilho que a bancada ainda não reproduz (seção 43).
- Aviso de uso: `ZWHEEL_LLE_HITPC_ALL=1` com uma rotina quente imprime milhares de linhas; usar sem `ALL` (só a primeira) e filtrar com `head`.

## 139. O RootForm não expõe o gatilho pelos métodos de `vtbl`

- A tabela do `RootForm` `0x30040BF0` é uma cópia na heap (`0x30040CC4`), criada pelo firmware: `[0]=0x104263A5`, `[1]=0x1042927D`, `[2]=0x10429261`, `[3]=0x104269DF` (`HandleEvent`), `[4]=0x10426B21`, `[5]=0x10428FF1`, `[6]=0x10429295`, `[7]=0x10428C79`, `[8]=0x104295D5`, `[9]=0x10428C3F` (APPS, Thumb). `[4]` reinicia o iterador de filhos, `[6]` e `[7]` percorrem a lista de filhos (`[+0x7C]`, `vtbl[5]`), `[9]` copia o retângulo `[+0x74..+0x7B]`.
- `ZWHEEL_LLE_ROOT_SLOT=N[,a1[,a2[,a3]]]` (novo) chama `vtbl[N](root, a1, a2, a3)` depois do boot. Medido com `N = 4..9` e argumentos zero: `rc` `0x30040BF0`, `0x0E`, `0`, `0x300FD688`, `0x0E`, `0x30040BF0`; desenhos `+18/+18/+9/+18/+18/+18`; **nenhuma** das 12 raízes de cena (seção 138) nem `0x160213D0` executa.
- Portanto o gatilho não é um método do `RootForm` chamado sem argumentos. Falta o evento que o próprio `tectoy` espera para trocar de tela, e o único caminho de tela confirmado que depende de estado externo é a mensagem `0x5EC` ("There are no games in your library"): ela **não** aparece no boot, o que indica que o fluxo ainda não chegou à consulta da biblioteca de jogos. A próxima frente é achar essa consulta (a classe de biblioteca que o `tectoy` cria antes de montar o menu) e ver por que não é alcançada.

## 140. Achado: CLR (ou `0xE04A`) pula a animação e libera a inicialização da biblioteca; faltam `AEECLSID_GL` e o SIM

- Correção da seção 137: no boot a checagem de SIM **não** devolve `0x28`: `0x16068544` não consegue criar `AEECLSID_LCT_SIMCARDCTL` (`0x01006C01`, que o harness responde com `ECLASSNOTSUPPORT` de propósito, porque o construtor do SO bloqueia) e imprime `ERROR: Unable to create instance of AEECLSID_LCT_SIMCARDCTL, cannot do SIM check`; o resultado é `0x27`, e `0x16072464` chama `0x1600F7B4` (visto em `HITPC`, `lr=0x1607248C`). `0x1600F7B4` é o tratador de "continuar" do applet: depende de `app+0x3610` (`0x10000000` decide entre `0x1606E8C4`, a inicialização da biblioteca, e `0x1606ED10`, a animação).
- O tratador de teclas do formulário da animação é `0x16001828`: para `EVT_KEY` com `[[ctx]+0x2138]` bit 0 zerado, `0xE063` devolve 1 sem efeito, e **`0xE030` (CLR) e `0xE04A` ligam `0x10000000` em `app+0x3610`** (`0x160018C4`) e devolvem 1; `0xE065` devolve 1; `0xE064` e `0xE035` passam adiante.
- Medido: `ZWHEEL_LLE_EXTRA_EVENTS="0x100:57392"` (CLR) com `VCLOCK=3000`: `app+0x3610 = 0x56400000`, e logo depois `0x1600F7B4` → **`0x1606E8C4` executa** (a primeira vez nesta frente) e as telas do menu começam a ser criadas (`[item-text]`, `[invalidate]`). Antes de `ZWHEEL_LLE_GL_STUB` isso termina em `[FAULT] pc=0x16086224 lr=0x16087AB8`: o `tectoy` chama o método `0x94` do objeto global em `0x1608F7E4`, a tabela de ponteiros do **OpenGL ES** (`AEECLSID_GL`, `0x01014BC3`; `0x16085C10..0x16086518` são ~80 invólucros finos de funções `gl*`/EGL), e o harness não cria a classe (`Failed to create AEECLSID_GL`).
- Novas variáveis (todas opcionais, o gate padrão não muda): `ZWHEEL_LLE_VFS_TOUCH="a;b"` (cria arquivos vazios no VFS antes do boot), `ZWHEEL_LLE_SIM_STUB=1` (objeto nulo para `0x01006C01`), `ZWHEEL_LLE_GL_STUB=1` (objeto nulo para `0x01014BC3..BC5`: o FAULT some e a inicialização continua), `ZWHEEL_LLE_APP_CALL=0xFN,a1,a2,a3` (chama `fn(applet, ...)` depois do boot), `ZWHEEL_LLE_APP_CALL_RM=arquivo`.
- Com `GL_STUB` a inicialização da biblioteca roda mais: surgem `Failure while invoking ICM_GetSSInfo, with error: 1` (o ICM do harness não responde `GetSSInfo`) e o `0x160296bc`/`0x1602895c` (mensagem `0x5EC`) ainda não executam; o `0x160213D0` (palco) tampouco. A cobertura de `tectoy+0x22D00..0x23500` continua 0.
- Próximos passos: (1) fazer o objeto GL registrar as chamadas por posição na tabela (contar `gl*` por slot), que é o primeiro passo para a emulação de gráficos 3D; (2) responder `ICM_GetSSInfo`; (3) ver onde a inicialização da biblioteca para.

## 141. Primeiras chamadas de OpenGL ES do `tectoy`: 356 chamadas GL/EGL com `GL_STUB`

- `ZWHEEL_LLE_GL_STUB=1` agora mapeia `AEECLSID_GL` (`0x01014BC3`) para o `IGL` do harness e `0x01014BC4` para o `IEGL` (antes eram objetos nulos). Dois ajustes de semântica foram necessários para o `tectoy` passar da inicialização 3D: EGL slot 7 é `eglQueryString(dpy, name)` e devolve um ponteiro de texto (o `tectoy` chama `STRSTR` no resultado de `EGL_EXTENSIONS`, `0x3055`; sem isso o `strlen(1)` do firmware dá `FAULT` em `0x10D80B78`), e GL slot 39 é `glGetString(name)` (`0x1F00..0x1F03`, também devolve texto: `Zeebo-LLE`, `Zeebo-LLE GL`, `OpenGL ES-CM 1.1`, extensões vazias). GL slot 37 é `glGetError` (o `tectoy` repete até `0`).
- `ZWHEEL_LLE_GL_SLOTS=1` imprime, no fim, as chamadas por posição da tabela com o `lr` da primeira: com CLR no boot (`EXTRA_EVENTS="0x100:57392"`, `VCLOCK=3000`): EGL `4, 5, 7, 8(x5), 10, 14, 17, 19` e GL `5, 8, 15, 19, 21, 24, 25, 28, 29, 35, 36(x25), 37(x51), 38, 39, 46, 47, 51, 57(x25), 67, 72, 74(x28), 75(x100)`: **356 chamadas** (`gl=356` no total, primeira vez que o contador de GL sai de zero nesta frente) e `timers=2009` (a animação passa a rodar). Os slots mais repetidos (75 e 24/28) vêm de um laço de 25~28 iterações em `0x1604C84C..0x1604CA48` (provavelmente estado por textura/camada).
- Mensagens do `tectoy`: `eglGetProcAddress('eglGetColorBufferQUALCOMM') failed` (extensão da Qualcomm, opcional), `Invalid images provided to CreateTectoyRollerWidget, could not initialize Roller` e `Unexpected error in CreateTectoyRollerWidget`: o criador do roller falha por **imagens** (as `LoadImage` do `tectoy_pt.brf` que ele pede: ids `0x1393`, `0x139F`, `0x138F`, `0x13F1`), e `CreateStageWidget failed, proceeding...` (antes do `GL_STUB` completo).
- Gate padrão e `check-fast` continuam verdes (o `GL_STUB` é opcional; no gate padrão `0x01014BC3` segue sem classe).
- Próximo passo: ver por que as imagens do roller são inválidas (`IImage` slot 12/1 devolve os 12 bytes de `GetInfo`? tamanhos 0?), com `LoadImage` ids `0x138F` e `0x13F1` (`r3=0x1001021`).

## 142. Bitmaps reais para o roller: o `tectoy` trata as imagens carregadas como `IBitmap`/`IDIB`

- O carregador de imagens do roller (`0x16079880`) usa a imagem carregada (`LoadImage` com `r3=0x1001021`) como **`IBitmap`**: `GetInfo` (`vtbl[12]`, 12 bytes: `cx`, `cy`, profundidade), `CreateCompatibleBitmap(this, &out, cx, cy)` (`vtbl[13]`), `BltIn(this, 0, 0, cx, cy, pSrc, 0, 0, rop=2)` (`vtbl[10]`) e `QueryInterface(AEEIID_DIB = 0x01001045)`, e depois lê do `IDIB` `+8` `pBmp`, `+0x14` `cx`, `+0x16` `cy`, `+0x18` `nPitch` (o resultado vai para as texturas GL). O harness devolvia sempre o `IBMP_OBJ` do dispositivo (sem campos), então o `IDIB` vinha vazio.
- Implementado (só com `ZWHEEL_LLE_GL_STUB=1`; `ZWHEEL_LLE_NO_REAL_BMP=1` desliga): `CreateCompatibleBitmap` pedido pelo `tectoy` (`lr` no módulo, `cx`/`cy` entre 1 e 4096) cria um bitmap de verdade na heap (`make_real_bmp`) com layout de `IDIB` (pixels BGRA de 32 bits, `nDepth=32`; o byte-order BGRA é suposição, falta confirmar contra a textura), e `BltIn` copia os pixels decodificados (PNG ou **BMP**: `bmp_decode_rgba`, 8/24/32 bits sem compressão; o `tectoy_pt.brf` tem 9 BMP e nenhum PNG como tipo de recurso 6 além dos já tratados). O reconhecimento de BMP dentro do `.brf` também só vale com `GL_STUB` (no gate padrão o fluxo não muda).
- Medido (CLR no boot, `GL_STUB`): `[bmp-blt] dst=0x30760a40 214x34 src=0x2f005860 PNG copiado` e `dst=0x30775bf8 214x34 src=0x2f005870 PNG copiado` (ids `5007 = 0x138F` e `5105 = 0x13F1`), mas o `Invalid images provided to CreateTectoyRollerWidget` continua.
- Causa localizada: `0x1605225C` valida a lista de camadas com `0x1600FDF0`, que compara a altura de cada entrada com `[obj+0x20]` e devolve `2` na primeira entrada nula. A lista tem **3** entradas esperadas (`[obj+8] = 3`) e o `tectoy` só montou duas (`{214, 34, pitch 0x358, ptr}` duas vezes); a terceira vem de um ramo que passa por `0x16076EE4` (`beq 0x16013CF0` pula a imagem quando devolve 0). Falta saber o que essa rotina devolve (uma terceira imagem; nenhuma outra `LoadImage` ou `OpenFile` de imagem acontece nessa fase, só `theme.bar` e `fontsize.map` ausentes).
- Novos utilitários: `ZWHEEL_LLE_HITPC_MEM=1` imprime 12 palavras em `r0` e nos dois ponteiros `[r0]` e `[r0+4]` de cada `HITPC`.
- Próximo passo: ler `0x16076EE4` (e o laço `0x16013A80..0x16013CF0`) e fazer a terceira camada existir.

## 143. O roller passa da validação de imagens: faltava o `GetInfo` do `IImage` para o `tectoy`

- A terceira camada do roller (índice `[sp+0x18]` de `0x16013578`, a camada gerada por `0x16076EE4`, tamanho `214x34`) era saltada porque o laço testa `fp > 0 && [sp+0x24] > 0` (`0x16013A8C`): `[sp+0x24]` é a largura devolvida por `IImage::GetInfo` (slot 4, `0x160138E4`, imagem `0x1393`, 440x49), e o harness só respondia a esse slot para chamadores do módulo de widgets (`lr` em `0x113xxxxx`). Com `GL_STUB` o slot 4 agora também responde a chamadores do `tectoy` (`lr` em `0x16000000..0x160FFFFF`) quando a imagem tem dimensões conhecidas.
- Medido (CLR no boot, `GL_STUB`): `[bmp-create] ... w=214 h=34 lr=0x16076f58` (a terceira camada), depois o bitmap do roller `w=440 h=49` (`lr=0x16014130`) e outro (`lr=0x1601FE60`); `Invalid images provided to CreateTectoyRollerWidget` e `Unexpected error in CreateTectoyRollerWidget` **somem**; `totals draws=280 timers=2032`.
- Em seguida o `tectoy` varre a biblioteca: `[DBG] Checking item %s with nOwner=%d` (`lr=0x16065D24`, uma linha por item), sem erros novos além de `ICM_GetSSInfo` e `eglGetProcAddress('eglGetColorBufferQUALCOMM')` (extensão opcional).
- Ainda não executam: `0x160213D0` (palco), `0x16021150`, `0x1606B1A4`, `0x1607395C`, `0x1602895C` (`0x5EC`) nem a região `tectoy+0x22D00..0x23500` (cobertura 0).
- Novas variáveis: `ZWHEEL_LLE_HITPC_REGS=1` (imprime `r0..r12` e `sp` em cada `HITPC`). O gate padrão não mudou.
- Próximo passo: ver onde a varredura da biblioteca para (`Checking item`: `nOwner`) e o que ela espera (a biblioteca vazia deve dar o `0x5EC`).

## 144. A tabela do `IGL` do `tectoy` é a lista alfabética do OpenGL ES 1.0 (Common-Lite)

- O objeto GL global do `tectoy` (`AEECLSID_GL = 0x01014BC3`, ponteiro em `tectoy+0x1608F7E4`) é uma **tabela de funções GL sem `this`** (o primeiro argumento do `glX` fica em `r0`, o segundo em `r1`...), na ordem alfabética do **OpenGL ES 1.0 Common-Lite** (só variantes de ponto fixo `x`): `slot = 3 + índice` (os slots 0..2 são `AddRef`/`Release`/`QueryInterface`), 77 funções, `glActiveTexture` (slot 3) até `glViewport` (slot 79). Confirmado por `glGetError=37`, `glGetString=39`, `glTexImage2D=74` e `glTexParameterx=75` (argumentos `0x2800/0x2600`) e por contagens coerentes (25 `glGenTextures` + 25 `glBindTexture` + 25 `glPixelStorei` + 100 `glTexParameterx` = 4 por textura). O harness traz a tabela (`kGlNames`).
- `ZWHEEL_LLE_GL_SLOTS=1` agora imprime o nome da função; `ZWHEEL_LLE_GL_TRACE=N` imprime as primeiras `N` chamadas com `r0..r3` e a pilha. No boot com CLR e `GL_STUB`: 25 texturas (`glGenTextures`, `glBindTexture`, `glPixelStorei`, 4 `glTexParameterx`), 28 `glTexImage2D` e 19 `glCompressedTexImage2D` (as texturas `.qxt` do palco), `glEnable`/`glDisable` (28 cada), `glCullFace`, `glDepthFunc`, `glShadeModel`, `glTexEnvx`, `glFrustumx`, `glLoadIdentity`, `glLoadMatrixx`, `glMatrixMode` (2), `glClearColorx`, e **nenhum** `glDrawArrays`/`glDrawElements`: a inicialização 3D termina, mas o palco ainda não desenha.
- O `tectoy` abre os ativos do palco (`stage_background.bmp`, `stage_curtain_map.qxt`, `stage_glass_map.qxt`, `assets/stage_slides/N/slidebanner.qxt` x15, `slidemodel.qxm`, `slideanim.qxa`, `banner1..3.qxt`, `graybordertxt2.qxt`): `.qxt` (textura), `.qxm` (modelo) e `.qxa` (animação) são formatos próprios; decodificá-los é o caminho para um renderizador real.
- Limitações atuais do stub GL: `glGenTextures` não escreve nomes de textura (os ids ficam indefinidos) e nenhuma função GL tem efeito (só contagem). Próximos passos: (1) fazer o `glGenTextures` devolver ids sequenciais e `glGetIntegerv` responder limites (tamanho máximo de textura etc.); (2) achar por que não há `glDrawElements` (o laço de renderização depende do temporizador de quadros ou do palco `0x160213D0`); (3) decodificar o formato `.qxt`/`.qxm`.

## 145. O palco é carregado, mas nada chama as funções de desenho GL

- `glGenTextures` agora devolve ids sequenciais e `glGetIntegerv` responde limites (`GL_MAX_TEXTURE_SIZE`/`GL_MAX_VIEWPORT_DIMS` = 1024, `GL_MAX_TEXTURE_UNITS` = 2; `ZWHEEL_LLE_NO_GL_IDS=1` desliga): sem mudança na sequência de chamadas (356), e ainda sem `glDrawArrays`/`glDrawElements`.
- Os 12 pontos de chamada de `glDrawArrays`/`glDrawElements` ficam em 6 funções (`0x1601F780`, `0x16020128`, `0x160420B4`, `0x16048BF4`, `0x16048CE0`, `0x16049834`); nenhuma executa, e o grafo para cima das 5 primeiras só chega às mesmas raízes sem chamador direto (`0x1600100C`, `0x160014AC`, `0x1602E610`, `0x160632A8`, `0x1607EB74`, `0x16083580`): são métodos chamados por tabela (desenho do widget).
- O palco é de fato criado: com CLR no boot o `tectoy` abre `stage_background.bmp`, `stage_curtain_map.qxt`, `stage_top_anim.qxa`, `assets/stage_slides/50088/{slidemodel.qxm,banner1..3.qxt,graybordertxt2.qxt,slideanim.qxa}` e `slidebanner.qxt` dos 15 slides `50081..50095`, e depois envia `0x7B0A` ao applet.
- Timers: `0x160671E8` dispara 1779 vezes (invalida o widget no pai: `pai = [widget+0x14]`; `pai->vtbl[3](pai, widget, 0, 0)`; o widget é `0x307260D0`, classe `0x01028E14`, pai `0x302D4EA8` classe `0x01028E3F`) e `0x1601FC88` 223 vezes (roller). O pai existe, mas nenhum desenho do widget chega ao `tectoy`.
- `ZWHEEL_LLE_DRAW_SWEEP` aceita agora um endereço de heap (>= `0x20000000`) como objeto; no fim da execução `[0x307260D0]` já é 0 (objeto liberado), então não serve como chamada tardia: o desenho precisa ser provocado durante a execução.
- Próximo passo: descobrir quem deveria pedir o desenho (a raiz agenda via `[raiz-agenda]` e o callback `0x11351759` desenha o formulário, mas o `tectoy` só recebe `Draw` dos widgets que o `RootForm` percorre; verificar se o palco entra na lista de filhos visíveis e se o `Draw` do firmware chega ao callback de `CreateOwnerDrawWidget`).

## 146. O palco 3D desenha: chamando o callback de desenho do `tectoy` saem 742 chamadas GL (64 `glDrawElements`)

- `0x16013010` é `CreateStageWidget`: aloca um bloco de 0x24 bytes `{[0] = 0x1606562C (desenho), [1] = 0x16065998 (destruição), [2] = estado do palco, [3] = largura, [4] = altura}` e o entrega à fábrica `0x16012C80` (widget `0x01028E14` com o `01028E05` interno em `+0x58`). `0x16013280` chama `0x16065B88` (varredura dos itens/ativos) e a criação **tem sucesso** (`0x16012C80` devolve não nulo, `0x16013400`).
- `0x1606562C(estado, ?, bitmap/display, ?)` é o callback de desenho: se `[estado+0x80] != 0` chama `0x1601F464` -> `0x16066BA4` (desenho do `SpinStage`: `0x1604FC38`) e depois `0x1602F494` (blit); senão só faz o blit do bitmap `[estado+0x78]`. `0x16065998` é o destruidor (libera texturas, `0x160668EC`).
- Nenhuma passagem do `RootForm` do firmware chama esse callback no harness (pintura nunca chega ao widget), mas chamá-lo à mão funciona: `ZWHEEL_LLE_STAGE_DRAW=0xCB` (`CB` = bloco do callback; aqui `0x30726088`; `ZWHEEL_LLE_STAGE_TICK=N` escolhe o tick, padrão 50) executa `[CB](estado, 0, IBMP_OBJ, 0)` dentro do timer `0x160671E8`. Medido (CLR no boot, `GL_STUB`): `rc=1`, `gl+742`, e os totais passam de 356 para **1098** chamadas, com `glDrawArrays` x8, `glDrawElements` x64, `glVertexPointer` x21, `glColor4x` x16 (nenhuma falha). Pela primeira vez o `tectoy` emite geometria do palco.
- Consequência: o motivo de o palco não desenhar sozinho está na pintura do firmware (o `0x160671E8` só invalida; o `Draw` do widget interno não é chamado pelo laço de pintura do harness), não no `tectoy` nem em GL.
- Próximos passos: (1) descobrir por que a raiz não pinta o widget `0x01028E14` (extensão/visibilidade) ou fazer o harness disparar o callback a cada quadro; (2) capturar os argumentos de `glVertexPointer`/`glDrawElements`/`glTexImage2D` para ter a geometria e as texturas do palco; (3) rasterizador mínimo (ES 1.0, só ponto fixo) para ver um quadro real.

## 147. Despejo do fluxo GL do palco (`ZWHEEL_LLE_GL_DUMP`) e formatos de textura

- `ZWHEEL_LLE_GL_DUMP=dir` grava `dir/events.jsonl` (uma linha por chamada GL: `n`, `f`, `slot`, `a` = `r0..r3` e `sp[0..5]`, `lr`) e, quando aplicável, os dados apontados em `dir/blob<N>.bin`: pixels de `glTexImage2D`, dados de `glCompressedTexImage2D`, matrizes de `glMultMatrixx`/`glLoadMatrixx` (campo `m`, 16 inteiros 16.16), parâmetros de `glMaterialxv` (`p`) e, em cada `glDrawElements`/`glDrawArrays`, os arrays de vértices (`v`), normais (`nrm`), cores (`c`) e coordenadas de textura (`t0`, `t1`) lidos no momento do desenho, com `size`, `type`, `stride` e o índice do blob, mais os índices (`idx`) e o índice máximo (`max`). Com `STAGE_DRAW`: 1086 eventos, 258 arquivos, 2,4 MB.
- Observado no quadro do palco (`STAGE_DRAW`): vértices em ponto fixo 16.16 (`type=0x140C`, 3 componentes, passo 12), coordenadas de textura 2D em 16.16, normais `short` (`0x1402`), índices `unsigned short` (`0x1403`; 96 vértices no primeiro `glDrawElements`), pilha de matrizes com 64 `glMultMatrixx` (cada objeto do palco), 8 `glDrawArrays` (retângulos `GL_TRIANGLE_FAN`, `mode=6`, 4 vértices), `glStencilFunc`/`glStencilOp` (espelho/máscara) e `glFrustumx` com `near ~ 1,1` (72090) e `far = 1000` (65536000) na pilha.
- Formatos das texturas: `GL_ATC_RGB_AMD` (`0x8C92`, 4 bits por pixel: `64x64` = 2048 bytes; os 15 `slidebanner.qxt`) e `GL_ATC_RGBA_EXPLICIT_ALPHA_AMD` (`0x8C93`, 8 bits por pixel, `256x256` = 65536 bytes), mais texturas RGB/RGBA não comprimidas em mipmaps (`0x1907`/`0x1908`, 512, 128 e 16 de lado). ATC é o formato de bloco 4x4 da Qualcomm (parente do S3TC/DXT1 e DXT3): é decodificável por software.
- Próximo passo: renderizador offline (Python/numpy) que lê o despejo, decodifica ATC, aplica a pilha de matrizes e o `glFrustumx` e rasteriza o quadro do palco em PNG, para ver pela primeira vez uma imagem produzida pelo `tectoy` em LLE.

## 148. Primeiro quadro do palco renderizado a partir do `tectoy` em LLE

- `tools/gl_dump_render.py DIR saida.png --first 356 [--fov 40]` lê o despejo (`ZWHEEL_LLE_GL_DUMP`), decodifica as texturas (ATC RGB/RGBA explícito, RGB/RGBA/RGB565 não comprimidas), reconstrói a pilha de matrizes (`glLoadMatrixx`, `glMultMatrixx`, `glTranslatex`, `glPush/PopMatrix`), usa uma projeção simétrica (os quatro primeiros argumentos de `glFrustumx` chegam 0; `near` e `far` vêm da pilha) e rasteriza triângulos (listas, tiras e leques) com z-buffer e textura com perspectiva correta, em 640x480. Sem stencil, iluminação nem mistura (alfa < 0,5 é descartado). Requer `numpy` e `Pillow`.
- Resultado (CLR no boot, `GL_STUB`, `STAGE_DRAW`, 72 desenhos, 25 texturas): um quadro reconhecível do palco da Z-Wheel, com o cilindro do teto, o painel do slide com borda cinza e, na textura ATC do slide, o texto em português "A rede Zeebo Net, a Loja On Line e o Navegador de Internet foram descontinuados", a plaquinha laranja "Obrigado" e o piso elíptico com foco de luz. Este é o primeiro quadro produzido pelo código do `tectoy` executado em LLE (a imagem usa arte proprietária e fica fora do git: `/tmp/zwheel_stage_frame.png`).
- Defeitos conhecidos do protótipo: bordas irregulares e buracos no cilindro (sem stencil/mistura; ordem de desenho de transparências), FOV adivinhado (os argumentos de `glFrustumx` se perdem), sem iluminação (`glMaterialxv`/normais), sem mipmaps nem filtragem, e a decodificação ATC assume a paleta 5/8 e 3/8 do modo sem o bit 15.
- Próximos passos: (1) achar os argumentos reais de `glFrustumx` (`0x160861F0`) para fixar o FOV; (2) implementar stencil e mistura (`glBlendFunc` x7, `glStencilFunc` x2); (3) levar o rasterizador para dentro do harness (ou para o `zeebx`/núcleo) e disparar o callback do palco a cada quadro.

## 149. O palco passa a desenhar sozinho: o tamanho do widget vinha de `ISHELL_GetDeviceInfo`

- Causa de o palco nunca desenhar: `CreateStageWidget` (`0x16013010`) lê o tamanho do palco com `ISHELL slot 4` (`0x16013128`: `r1 = sp+0x18`) como **dois `u16` `{cx, cy}` em `+0` e `+2`**, mas o harness só escrevia as dimensões em `+4` (layout de `AEEDeviceInfo` usado pelo firmware). Com 0x0 o `SetFrustumParams` (`0x16045050`) recebia largura/altura zero, o `glFrustumx` saía com `l=r=b=t=0` e a invalidação do widget saía por extensão vazia.
- Correção (só com `GL_STUB`, só para chamadores do `tectoy`): também escrever `{640, 480}` em `+0`. Resultado: o bitmap de fundo passa a `640x330` (`[bmp-create] w=640 h=330`), o `glFrustumx` sai com valores reais `l=-0,5627`, `r=+0,5627`, `b=-0,2900`, `t=+0,2900`, `near=1,1`, `far=1000` (razão 640:330) e **o palco desenha a cada tick sem ajuda**: 942 quadros (`glDrawArrays` x7536 = 8 por quadro, `glDrawElements` x60288 = 64 por quadro), `gl=699320`, `draws=14399`, sem falhas. `ZWHEEL_LLE_STAGE_DRAW` deixa de ser necessário (e o endereço do bloco do callback mudou).
- `ZWHEEL_LLE_GL_DUMP_MAX=N` limita o despejo a `N` eventos (padrão 20000; sem o teto o despejo chegava a 874 MB / 700 mil eventos). `gl_dump_render.py` passa a usar os quatro argumentos reais de `glFrustumx` quando não nulos (senão `--fov`). Quadro renderizado com a projeção real: palco coerente (painel laranja do slide com o texto, paredes brancas curvas, piso cinza com foco de luz).
- Gate padrão e `check-fast` inalterados (a correção só vale com `GL_STUB`).
- Próximos passos: (1) fixar o `glViewport`/aspecto (640x330) no renderizador; (2) stencil e mistura; (3) esperar alguns segundos de animação e renderizar vários quadros (rotação do carrossel, `slideanim.qxa`); (4) mapear as teclas (esquerda/direita do roller) para navegar pelos slides.

## 150. Fatos do console real (wiki F5-video, `zsdk-src`) aplicados ao GL do harness

- Fonte: dump de hardware real da wiki (`F5-video.md`) e o código recente do `zsdk-src` (só fatos, nada copiado). O ABI legado do GL tem **80 slots sem `this`** (3 + 77 funções) e o EGL **28 slots** (`eglGetProcAddress` = 8, `eglSwapBuffers` = 26): confirma a tabela da seção 144 e o slot 8 do EGL.
- `glGetString` passa a devolver os valores do console: `GL_VENDOR = QUALCOMM`, `GL_RENDERER = Q3Dimension MSM7500 01.02.37 0 4.0.0`, `GL_VERSION = OpenGL ES 1.0-CM` e as 24 extensões anunciadas (incluindo `GL_ATI_texture_compression_atitc`, o formato das texturas dos slides); `eglQueryString(EGL_EXTENSIONS)` devolve as extensões EGL da Qualcomm (a grafia exata dos tokens é suposição). Com isso o `tectoy` passa a chamar `eglGetProcAddress` para as funções Qualcomm: `eglGetProcAddress` (slot 8) agora devolve NULL (`ZWHEEL_LLE_EGL_OLD8=1` volta ao valor 1, que gera salto para 0); o `tectoy` trata a falha (`eglGetProcAddress('eglGetColorBufferQUALCOMM') failed`) e o resultado é o mesmo: 942 quadros, `gl=699336`.
- Do `zsdk-src`: o hardware real é ES 1.0 (`GLES11` nulo), logo as funções só-1.1 (`glTexParameteri`, `glTexEnvi`) não fazem nada e o `tectoy` usa as variantes de ponto fixo, o que bate com `glTexParameterx`/`glTexEnvx` no despejo; `GL_MAX_TEXTURE_SIZE` = 1024 e 2 unidades de textura (já respondidos); a profundidade é de 16 bits e o stencil de 0 bits na configuração do homebrew (o `tectoy` usa `glStencilFunc`/`glStencilOp` no espelho do piso, então a configuração do Z-Wheel provavelmente pede stencil).
- Quadros 0, 5 e 40 renderizados do despejo de 90 mil eventos (`gl_dump_render.py --frame K --vp 640x330`) são **idênticos** (diferença média 0): o carrossel está parado em repouso até chegar uma tecla; o próximo passo é injetar teclas (esquerda/direita) e comparar os quadros. A wiki F4b ganhou a seção do palco 3D.

## 151. As setas não movem o carrossel (negativo)

- Com CLR no boot e o palco desenhando, entregar ao applet `EVT_KEY` (`0x100`), `0x101` e `0x102` com as teclas `0xE031..0xE038` devolve sempre `rc=0` (não tratado), e as matrizes de 94 quadros consecutivos (hash de `glLoadMatrixx`/`glMultMatrixx`/`glTranslatex`/`glRotatex` por quadro) não mudam: o carrossel não avança.
- Hipóteses ainda abertas (não verificadas): o foco do formulário não está no widget do palco; o roller só trata um evento de comando/valor (não uma tecla); ou o tratador de teclas do palco (`0x1601FC88` e vizinhas) só é instalado depois de um evento que o harness não envia (por exemplo o `0x7B0A`/`0x7B02` já visto, ou o fim da varredura da biblioteca).
- Próximo passo: ler `0x1601FC88` (timer do roller, 223 disparos) e o tratador de eventos registrado pelo `CreateTectoyRollerWidget` para ver qual evento move o roller.

## 152. Teclas no palco: o tratador de teclas é um diálogo do `tectoy` (`0x16029264`), não o palco

- As teclas da seção 151 eram entregues cedo demais (o palco só existe depois da varredura da biblioteca, ~300 ticks do `0x160671E8`). Novas variáveis: `ZWHEEL_LLE_TICK_EVENTS="tick:evt:wp,..."` entrega eventos ao applet no N-ésimo tick do palco (`[tick-event] ... rc draws+ gl+`) e `ZWHEEL_LLE_KEY_OBJ=0xOBJ[:slot]` entrega os eventos de `ZWHEEL_LLE_EXTRA_EVENTS` direto ao `HandleEvent` de um widget.
- Com o palco existente (ticks 300 a 330), `EVT_KEY` (`0x100`) com `0xE034`, `0xE033`, `0xE035` e `0xE032`: `rc=0`, `0`, `1` (`draws+4`) e `1`; `0x101` e `0x102` sempre `rc=0`. Das 24 rotinas do `tectoy` que comparam o evento com `0x100` e a tecla com `0xE000..`, só `0x16029264` executa (r0 = `0x30903c20`, chamada pelo tratador de diálogo do firmware `0x1042xxxx` com `0x800/0x801`, o protocolo de propriedades da seção 152 anterior, e com `0x7B0A wp=2` em laço); o tratador do palco/roller (`0x16020F48` e vizinhas) nunca é chamado.
- Conclusão provisória: há um diálogo do `tectoy` (`0x30903C20`) ativo e com o foco, que consome as teclas (`0xE035` e `0xE032` devolvem 1: aceitar/cancelar?) e impede que cheguem ao palco; a varredura continua em `0x7B0A wp=2`. Próximo passo: identificar esse diálogo (classe `0x16029264`, mensagem exibida) e fechá-lo.

## 153. O tratador `0x16029264`: mapa de teclas (e o carrossel ainda não anda)

- Mapa lido do código (`0x16029354..0x160293BC`): `0xE030` (CLR) e `0xE04A` -> `0x16029410`; `0xE031` -> `0x16029424` (consulta `0x1603025C(obj+0x10, 4)`, chama `0x1602FFA4` e `0x1607A3AC(obj+4)`); `0xE032` -> `0x1602945C` (`0x1603025C(obj+0x10, 3)`, senão `0x160296A0`); `0xE035` (OK), `0xE064` -> `0x16029488` (confirma o item `[obj+0x18]+0x24` por `0x1602FDC0`); `0xE063` -> `0x160293C0`; `0xE065` -> `0x16029408`. `0xE033`/`0xE034` (esquerda/direita) não são tratadas aqui: o 0 que devolvem é esperado.
- Com o palco existindo desde os primeiros ticks, `0xE032` (ticks 1 e 4) e `0xE031` (tick 8) devolvem `rc=1`, mas as matrizes de 81 quadros consecutivos continuam idênticas: essas teclas mexem no estado deste formulário (lista/página), não animam o carrossel 3D. O movimento do roller/palco deve vir de outro caminho (o `ValueModel` do roller, `CreateTectoyRollerWidget`, ou eventos `0x7B0A wp=2` que chegam em laço).
- Próximo passo: ver quem consome `0x7B0A wp=2` (o laço de `0x16029264`) e o `ValueModel` do roller (`0x1601FC88` lê `[obj+0x34]` = modelo): provocar a mudança do valor do modelo e conferir se as matrizes mudam.

## 154. O carrossel gira sozinho: `stage_autorotate_secs=24` e o teto de 2000 disparos

- Por que as matrizes eram idênticas: o `tectoy.cfg` do módulo traz `stage_autorotate_secs=24` (o palco gira sozinho a cada 24 s de tempo virtual) e o laço do relógio virtual do harness (`vfired < 2000`) parava em ~942 quadros (~4 s simulados), antes da autorrotação. Novas variáveis: `ZWHEEL_LLE_VFIRE_MAX=N` (teto de disparos, padrão 2000), `ZWHEEL_LLE_VTIME_S` (já existia, padrão 20 s), `ZWHEEL_LLE_GL_FRAMEHASH=1` (imprime `[frame-hash] quadro=K hash=...` quando o hash das matrizes do quadro muda) e `ZWHEEL_LLE_GL_DUMP_FROM=N` (o despejo só grava os quadros >= N; antes disso só texturas).
- Medido (`VTIME_S=40`, `VFIRE_MAX=15000`, CLR no boot): o hash das matrizes fica fixo até o quadro 4799 e **muda em cada quadro a partir do 4800** (ritmo de 4 ms por quadro: ~19 s depois do início do palco, perto dos 24 s do cfg contando a abertura), ou seja, o carrossel anima. O ritmo de 4 ms por quadro e a duração da transição ainda não foram medidos.
- Próximo passo: despejar alguns quadros da transição (`DUMP_FROM=4795`) e renderizá-los para ver o movimento; depois ligar as setas (o cfg indica que o `tectoy` também muda de slide por tecla, `NoSlideToForm`/`SlideOnceToForm`).

## 155. Quadros da autorrotação renderizados (resultado parcial)

- `ZWHEEL_LLE_GL_DUMP_FROM=N` precisa manter os primeiros 1500 eventos (frustum, viewport, matrizes de inicialização, texturas); sem isso o renderizador desenha 0 triângulos, porque o estado de projeção é configurado uma só vez. Corrigido.
- Com `DUMP_FROM=4795` e 12000 eventos (17 `glClear`: 5 do início, 12 do trecho 4795+), os quadros do início saem idênticos ao `f0.png` (diferença média 0,0); os do trecho final diferem dele (média de 15,2 níveis de cinza), mas dois quadros do trecho (`r8` e `r12`) saem idênticos entre si, embora o hash das matrizes mude a cada quadro. Descrição por modelo de visão (não conferida pixel a pixel): a cena continua o palco branco com painel laranja "A rede Zeebo Net ... descontinuados", com mudanças sutis de iluminação/geometria nos quadros finais.
- Leitura honesta: confirmado que o estado dos quadros muda depois do tick 4800; **não** confirmado que o painel central mudou de slide (a transição visível pode estar mais adiante, ou a mudança por quadro é pequena demais para o renderizador offline, que não faz blend/stencil/luz). Próximo passo: hash por quadro do conteúdo desenhado (não só das matrizes) para achar o pico de mudança, e despejar essa janela; em seguida ligar as setas.

## 156. Como o carrossel gira (medido): `glRotatex` por slide, 3° por quadro

- `ZWHEEL_LLE_FH_ROT=1` (com `GL_FRAMEHASH=1`) imprime os `glRotatex`/`glTranslatex` dos quadros 4797..4802. Cada quadro desenha 5 slides, cada um com `glTranslatex(0, 602996, -139984)` (0; 9,20; -2,136 em 16.16) e um `glRotatex` em torno do eixo y (`0, 63369, 16836` = vetor (0, 0,967, 0,257) em 16.16): os ângulos (16.16 graus) são 360°, 330°, 300°, 30° e 60° antes de começar: 5 posições a 30° de distância sobre o anel.
- No quadro 4800 todos os ângulos caem 3° (`196608` em 16.16) por quadro: `23592960 -> 23396352`. Sem tecla, a autorrotação (`stage_autorotate_secs=24` do `tectoy.cfg`) mexe o anel uma vez e para: o hash das matrizes muda nos quadros 4800..4842 (24 mudanças no intervalo) e fica fixo até o fim da simulação (40 s). Ou seja, a transição de um slide dura ~42 quadros e depois o anel descansa; a rotação visível é pequena porque só um ou dois slides aparecem no enquadramento.
- Consequência para o renderizador: o movimento vem inteiro das matrizes (já reproduzidas); a ausência de diferença visível entre dois quadros próximos (`r8` = `r12`) é do renderizador offline (sem blend/luz) e do pouco movimento de 3° por quadro; para ver a mudança de slide é preciso comparar quadros separados por ~30 quadros.

## 157. Quadros antes e depois do passo da autorrotação (4799 x 4846): quase iguais

- Despejos separados (`DUMP_FROM=4799` e `4846`, 4200 eventos cada, 6 `glClear` cada) e o quadro 3 de cada um renderizado (72 desenhos): diferença média de 0,83 nível de cinza, e só 0,9% dos pixels diferem mais de 30 níveis. Visualmente o palco é praticamente o mesmo.
- Possíveis causas (não verificadas): com a biblioteca vazia todos os 5 slides do anel usam o mesmo banner de aviso (`A rede Zeebo Net... descontinuados`), então a rotação troca slides idênticos; ou os outros slides ficam fora do enquadramento/ocultos no renderizador offline (sem blend). A confirmação exigiria colorir cada slide por índice no renderizador.
- Próximo passo: o renderizador passar a pintar cada `glDrawElements` por um matiz derivado do índice do slide (o `glRotatex` anterior) para ver se o anel gira de fato; e só depois as setas.

## 158. Renderizador com `glRotatex`/`glScalex`: o anel de slides aparece e muda

- Causa do "quase igual" da seção 157: `tools/gl_dump_render.py` ignorava `glRotatex` e `glScalex` (e tratava os argumentos de `glTranslatex` como sem sinal), então todos os slides caíam na mesma posição. Corrigido (rotação com eixo normalizado, ângulo em 16.16 graus, argumentos com sinal).
- Resultado (quadro 3 do despejo `DUMP_FROM=4799`, 72 desenhos, e o do `DUMP_FROM=4846`): diferença média entre antes e depois do passo de 4,75 níveis de cinza, com 5,5% dos pixels mudando mais de 30 níveis (antes 0,9%); o quadro 4799 difere do quadro inicial `A0` em 15,6. Descrição por modelo de visão (não conferida pixel a pixel): o painel grande de aviso ("A rede Zeebo Net ... descontinuados") na frente, e um anel de painéis menores no alto do cilindro, com cinco visíveis: dois quase de perfil nas bordas, um com o logotipo Zeebo, um com "Obrigado" ao fundo e um com o logotipo Gamevil.
- Conclusão: o palco 3D da Z-Wheel em LLE puro renderiza (offline) o anel de slides e o passo da autorrotação muda a imagem. Falta ainda: blend/stencil/luz no renderizador, validar pixel a pixel contra uma referência e as teclas (setas) no palco.

## 159. O tratador de teclas do palco (`0x16065724`) e o timer da autorrotação (`0x16004FAC`)

- A autorrotação é o callback `0x16004FAC` (único disparo em ~24 s, `user=0x303A5140` = estado do palco), que chama `0x160670A4` (próximo slide) ou `0x16066F78` (anterior) com `(obj [estado+0x70], uptime, 0)`; `[estado+0x68]` = número de slides, `[estado+0x6C]` = slide atual, `[estado+0x88]` = sentido.
- O tratador de eventos do palco é `0x16065724(r0 = estado, r1 = evento, r2 = tecla, r3 = flags)`: `EVT_KEY` (`0x100`, ignorado se `r3 & 0x40`) com `0xE033` -> slide anterior (`0x16066F78`) e `0xE034` -> próximo (`0x160670A4`); depois reinicia o timer (`0x16066324`) e emite o evento `0x2F` com o índice (`0x16073D58`); também trata `0x700`, `0x701` e `0x702`. Confirma que `0xE033` = esquerda e `0xE034` = direita.
- Nova variável `ZWHEEL_LLE_STAGE_KEYS="tick:tecla,..."` chama esse tratador no tick N do palco com o estado lido de `r0`. Medido: `0xE034` no tick 100 devolve `rc=1` e o hash das matrizes passa a mudar **a partir do quadro 100** com a mesma sequência de hashes da autorrotação (`9c87d13a...`, `3cdf3dfe...`), ou seja, a seta direita dispara o mesmo passo da autorrotação, sem esperar os 24 s.
- Por que as teclas pelo applet não chegavam (seções 151 a 153): o evento `0x100` entregue ao applet é consumido pelo formulário da biblioteca e nunca é repassado ao palco; o caminho do firmware (widget -> `0x16065724`) não é reproduzido pelo harness. Próximo passo: achar quem chama `0x16065724` no caminho real (provavelmente a tabela de callbacks do widget `0x01028E14`) e reproduzi-lo, para que as teclas entreguem ao palco sem atalho.

## 160. Quem registra o tratador do palco: `CreateStageWidget` -> `HandlerDesc` no objeto pai

- `0x16013010` (`CreateStageWidget`) monta no estado do palco um `HandlerDesc` `{pfn = 0x16065724 em [+0x18], pData = estado em [+0x1C], pfnFree = 0 em [+0x20]}` (as outras funções do bloco, `0x1606562C` desenho e `0x16065998` destruição, vêm do mesmo ponto em `0x132AC` e `0x132B8`) e o entrega ao objeto pai `[sp+0xC]` pelo slot 4 da vtbl (`AddHandler`, `0x16013480`). Ou seja, o firmware chama o tratador de teclas do palco pela cadeia de handlers do formulário pai (`0x302D4EA8`, vtbl `0x302D4F9C`).
- Teste: `ZWHEEL_LLE_STAGE_KEYS_PARENT=0x302D4EA8:slot` com `ZWHEEL_LLE_STAGE_KEYS="100:0xE034"` entrega a tecla pelo `HandleEvent` do pai em vez de chamar o tratador direto. Slots 3 (`0x113412B5`) e 4 (`0x11341427`) devolvem `rc=1`, o slot 5 (`0x113411B3`) `rc=14`, mas o índice do slide fica em 7 e o hash das matrizes **não muda**: o pai consome a tecla sem repassá-la ao `HandlerDesc` do palco (falta foco, estado ou a ordem da cadeia; não investigado).
- Situação: o atalho `ZWHEEL_LLE_STAGE_KEYS` (chamada direta de `0x16065724`) é o jeito suportado de mover o carrossel no harness. Entregar a tecla pelo caminho do firmware fica em aberto: precisa ler o código do pai (`0x11341427`) para ver como percorre a lista de handlers.

## 161. As setas movem o carrossel pelo caminho do firmware

- Correção da seção 160: o `AddHandler` do `HandlerDesc` do palco (`0x16013488`, `r0`) vai para o widget **`0x307F4A90`** (vtbl `0x307F4AF8`), não para o `0x302D4EA8`. O slot 4 do `0x302D4EA8` (`0x11341427`) era um cálculo de coordenadas (soma deslocamentos e repassa ao filho), não o `HandleEvent`.
- O `HandleEvent` do widget pai é o slot 3 da vtbl (`0x1135BF01`). Entregar a tecla por ele aciona o tratador do palco pela cadeia de handlers do firmware: `0xE034` no tick 100 -> `rc=1`, índice do slide 7 -> 8, hash das matrizes muda a partir do quadro 100; `0xE033` no tick 300 -> `rc=1`, índice 8 -> 7. Slots 5 e 6 devolvem `-2` (não são `HandleEvent`).
- O harness agora guarda o pai (`g_stage_parent`, capturado em `0x16013488`) e `ZWHEEL_LLE_STAGE_KEYS="tick:tecla,..."` entrega por esse caminho por padrão (`ZWHEEL_LLE_STAGE_KEYS_DIRECT=1` volta à chamada direta de `0x16065724`; `ZWHEEL_LLE_STAGE_KEYS_PARENT=0xOBJ:slot` testa outro objeto).
- Estado: teclas esquerda/direita da Z-Wheel funcionam em LLE (firmware real roteando para o `tectoy`). Falta entregar essas teclas pelo `EXTRA_EVENTS`/applet (hoje o formulário da biblioteca as consome antes) e renderizar o resultado.

## 162. Antes e depois de `0xE034`: o anel anda uma posição

- `ZWHEEL_LLE_STAGE_KEYS="100:0xe034"` com despejos `DUMP_FROM=98` (quadro anterior à tecla) e `DUMP_FROM=150` (depois do passo), quadro 4 de cada despejo, 72 desenhos: diferença média de 4,75 níveis de cinza e 5,5% dos pixels diferentes em mais de 30 níveis, os mesmos números do passo da autorrotação (seção 158), como esperado: é a mesma transição.
- Descrição por modelo de visão (não conferida pixel a pixel): antes, o anel mostra da esquerda para a direita um painel de borda, o logotipo "zeebo", "Obrigado", "GAMEVIL" e um painel de borda com emblema vermelho; depois, "Obrigado", "GAMEVIL" e o círculo vermelho "EA" entre os painéis de borda, ou seja, o anel andou uma posição para a esquerda (o "zeebo" saiu de cena e entrou o "EA"). O painel grande da frente continua com o aviso de descontinuação nos dois quadros.
- Conclusão: a seta direita entregue pelo firmware (`HandleEvent` do widget pai) gira o carrossel em um slide e isso aparece no quadro renderizado. Faltam as teclas pelo applet, blend/stencil/luz no renderizador e a conferência pixel a pixel.

## 163. Por que a tecla pelo applet não chega: o adaptador da raiz (`[applet+0x24]`) não tem handler

- O `HandleEvent` do applet (`0x1606B310`) trata `EVT_KEY` (`0x100`) assim: guarda o relógio, consulta `[applet+0x3580]` (`vt[6]`) e, se não tratou, entrega o evento ao objeto `[applet+0x24]` (`vt[3]`) e só então cai no tratamento do próprio `tectoy`.
- `[applet+0x24]` = `0x30040BF0` (vtbl `0x30040CC4`) tem `HandleEvent = 0x104269DF` (código do firmware), que é um adaptador de callback: lê `fn = [this+0xC]` e `dado = [this+0x10]` e salta para `fn(dado, evento, wp, dw)`; se `fn == 0` devolve 0. Entregar `0xE034` por ele (`ZWHEEL_LLE_STAGE_KEYS_PARENT=0x30040BF0:3`) devolve `rc=0` e o índice do slide não muda: nesse adaptador **`[+0xC]` está vazio**, isto é, a raiz do contêiner de widgets nunca foi ligada ao applet no harness.
- Hipótese (não verificada): no console real o firmware liga o contêiner raiz (formulário/`IRootContainer`) a esse adaptador durante a criação do formulário principal, e a cadeia de handlers até o widget pai do palco (`0x307F4A90`) funciona a partir daí; no harness a criação do formulário passa por um caminho que não faz essa ligação (provavelmente um `IHANDLER_SetHandler`/`ISHELL_RegisterHandler` que o harness trata como no-op).
- Situação: `ZWHEEL_LLE_STAGE_KEYS` (seção 161) é o jeito de mover o carrossel; fazer as teclas pelo applet funcionarem exige localizar quem deveria escrever `[+0xC]`/`[+0x10]` do adaptador `0x30040BF0` (procurar escritas nesses endereços com `HITPC_MEM`) e reproduzir essa ligação.

## 164. Próximos passos naturais

1. Entender o `str` em endereço igual ao evento em `widgets.mod 0x11344CB0` (só aparece com `ZWHEEL_LLE_PROBE_PPOBJ=1`) e adotar o `ppObj` por módulo como default — é o caminho que faz o boot divergir para um estado em que o applet não pede ICM.
2. `0x0102FA3E` (1839 pedidos, hoje stub) é a classe mais pedida pelo `isql.mod` e continua como alvo de implementação real.
2. Ligar `IDisplay::DrawText`/`BitBlt` ao rasterizador para capturar o primeiro frame (o applet já desenha; falta o sink).
3. Levar este harness para dentro de `zeebo_lle_main` como estágio de boot do AppMgr, substituindo o caminho HLE atual do shell 274755.
