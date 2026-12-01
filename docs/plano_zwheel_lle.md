# Plano Geral Revisado — Boot e Futucação da Z-Wheel em LLE (App 274755 / `tectoy.mod`)

**Data de revisão:** 2026-12-01 (v2 — pós-auditoria crítica)  
**Branch:** `feat/zwheel-lle-boot`  
**Rótulo de evidência exigido:** `lle-firmware` (classes e código de `1.1.2_APPS.bin`) + `hybrid/shim-enand` (apenas para classes comprovadamente ausentes do dump NAND de 128 MB). Zero cópia de código de emuladores irmãos (`zeebx-emu` / `curupira`).

---

## 1. Realidade Empírica e Correção de Premissas (Por que a v1 estava errada)

1. **`0x10000` NÃO é endereço de execução:** `0x10000` é apenas a base de imagem onde o Ghidra abriu o arquivo cru (`VA_ghidra - 0x10000 = file_offset`). `tectoy.mod` é código ARM relocável/PIC (`elf2mod`) carregado dinamicamente no heap guest (ex.: `load_va = 0x12000000`), com palavras reservadas de módulo em `load_va - 8` e `load_va - 4` (`static_base`). Qualquer offset do Ghidra traduz-se para `load_va + (VA_ghidra - 0x10000)`.
2. **Não perder tempo com arqueologia de gnodes no EFS2:** O pacote oficial `274755` completo (606 arquivos: `274755.mif`, `tectoy.mod`, `tt_prefs.db`, `tt_game_info`, `tt_dlqueue.db`, `.qxm`, `.qxa`, `.qxt`, `.ttf`, `.brf`) já existe íntegro localmente (`/home/rafaelfrequiao/.Tuxality/Infuse/brew/`). Além disso, `zeebo_sdcard.h` já implementa VFS/FAT fail-closed.
3. **Fronteira física do dump `1.1.2` (NAND vs moviNAND/eNAND):**
   - **O que EXISTE em `1.1.2_APPS.bin`:** 84 tabelas de classes BREW com 425 classes nativas reais em ARM/Thumb — incluindo `IFileMgr` (`0x113e0438`), `ZEEBOMCP` (`0x01006c05` -> construtor `0x11085cb8`), `ICM` (`0x01011810` -> `0x10a5e1f0`), `AEEAppletNew` (`0x105322f2`), manipulador OEM `ZeeboApp` (`0x10532344`), alocador OEM/BREW e call sites clientes do toolkit `RMUI Ver: V0.1.196` (`0x103587be`, `0x1035f222`, `0x1035f23c`).
   - **O que NÃO EXISTE nos 128 MB da NAND:** Os módulos da moviNAND (`fs:/mmc4/`): `AEECLSID_SQLMGR` (`0x0102c4e8` — SQLite3), `AEECLSID_HID` (`0x0106c411`), `TrueType` (`0x01035156`), coleção `0x0100104f` e a família de widgets BREW 4.0 / RMUI (`0x01028e51`, `0x01028e35`, `0x01028e2a`, `0x01028e14`, etc.).
   - **CORRIGIDO em 2026-12-01 (v3):** `0x0102c4e8`, `0x01035156` e a família `0x01028e5x/8e3x/8e1x` **estão XIP dentro de `1.1.2_APPS.bin`** (178 entradas do diretório `ConstFile`) e instanciam nativamente em LLE — ver `docs/boot-zwheel-lle.md` e `make test-zwheel-boot-lle`. `[SHIM-eNAND-MISSING]` fica reservado ao que realmente falta (ex.: HID `0x0106c411`).
   - **Consequência arquitetural:** a arquitetura correta usa **código ARM real de `1.1.2_APPS.bin` + `tectoy.mod`** e injeta shims mínimos estritamente rotulados apenas para as classes realmente ausentes.
4. **Débitos abertos do `AUDIT_2026-09-10.md` que sabotam a futucação se não corrigidos antes:**
   - `zeebo_l4_mmu.h:324`: `if (prot == 0) prot = 1;` transforma guard pages sem permissão (`UC_PROT_NONE`) em páginas legíveis, cegando detecção de buffer over-read!
   - `zeebo_l4_mmu.h:400`: remapeamento sobreposto (`UC_ERR_MAP`) dessincroniza tabela lógica e mapa real do Unicorn.
   - `zeebo_lle_main.cpp`: leituras MMIO de MDDI e Adreno 130 não chegam aos modelos (`UnifiedMDDI::read` / `UnifiedAdreno130::read` retornam `0` ao guest).
   - `gpu/igl_hook.cpp:57`: overflow de `int` em `e * stride(...)` no cálculo de endereço de vértice.

---

## 2. Arquitetura em Duas Trilhas Paralelas

### Trilha 1 — Bancada LLE de "Futucação" de Parsers e Heap (`tectoy.mod` + Guard Pages + Alocador Real)
Ataca diretamente o "Não provado" de `docs/robustez-parsers-assets-zwheel.md`:
- Executar o código ARM real de `tectoy.mod` relocado em `load_va`, com `zeebo_l4_mmu.h` corrigido (`UC_PROT_NONE` real em guard pages logo após o fim exato das alocações) e tampos com o heap nativo do firmware (`OEM_Malloc` de `1.1.2_APPS.bin`).
- Medir deterministicamente (instrução exata de PC, endereço e valor escrito) o transbordo de `QXModelSerialize` (`offset_arquivo = VA_ghidra - 0x10000`: loader `+0x4c1ec`, serializer `+0x48658`, hierarquia `+0x3b750`) nas variantes `pocA` e `pocB` que o HLE mascarou.
- Estender a mesma auditoria instrumentada em LLE aos formatos ainda não auditados da Z-Wheel: `.qxa` (animação), `.qxt` (textura), `.brf` (resource file) e `.mif`.

### Trilha 2 — Boot Híbrido Honesto da Z-Wheel (`1.1.2_APPS.bin` + `tectoy.mod` -> Roda 3D Interativa)
Subir `tectoy.mod` do entry point ARM real (`AEEMod_Load`) até o carrossel 3D girando sob input:
1. **Descoberta e ligação das classes nativas do `1.1.2_APPS.bin`:** Extrair as 84 tabelas de classes do APPS (`{CLSID, flags, a, ctor}`) e despachar construtores ARM reais (`ZEEBOMCP` `0x11085cb8`, `ICM` `0x10a5e1f0`, etc.) quando solicitados por `ISHELL_CreateInstance`.
2. **Ciclo de construção real (`AEEMod_Load` -> `CreateInstance` -> auto-evento `0x7b0a`):** Registrar a instância do applet assim que `AEEAppletNew` (`0x105322f2`) grava o ponteiro, permitindo que o `ISHELL_SendEvent(0x01070798, 0x7b0a)` síncrono durante a construção obtenha o `PrefsDB` antes de `EVT_APP_START`.
3. **VFS e Bancos de Dados (`SQLMGR` + perfil gravável):** Servir `/mod/274755/*`, normalizar `fs:/~0x01070798/*` para o diretório do módulo, responder `preloaded.cfg` vazio (`FileInfo+0xc = 0`), prover `SQLMGR` (`0x0102c4e8`) via `libsqlite3` do sistema sobre cópia temporária gravável em `$TMPDIR` e inicializar o schema `DBINFO`/`DLITEMINFO` em `tt_dlqueue.db`.
4. **Toolkit RMUI Mínimo + Pipeline 3D (`IGL` -> `SoftRasterizer` -> `MDDI PRI_PTR`):** Implementar os contratos de widgets ausentes da eNAND guiados pelos call sites do APPS (`0x1035f222`: slot 3 com `0x800`/`0x801` e retorno booleano invertido onde `0 = erro`; slot 17 do `RollerWidget`), matar o `clear_color` azul de `zwheel_stub_hook`, renderizar o carrossel `.qxm` real e exigir gate de quadros distintos sob `AVK_LEFT`/`AVK_RIGHT`.

---

## 3. Os 20 Quick Wins Revisados (com Controles Negativos / Mutacionais)

### Bloco A: Saneamento da Fundação LLE e MMU (QW 1–4)
1. **QW1 — Fix `zeebo_l4_mmu.h` (`prot == 0` e `UC_ERR_MAP`):** Remover `if (prot == 0) prot = 1;` (AUDIT 1.5) e corrigir o unmap/remap em sobreposição (AUDIT 1.4). *Gate:* escrita/leitura em guard page `prot=0` DEVE disparar `UC_ERR_READ_UNMAPPED`/`PROT`; mutante com `prot=1` falha no gate.
2. **QW2 — Fix Overflow em `gpu/igl_hook.cpp` e MMIO Read de Vídeo:** Promover `e * stride` para `uint64_t`/bounds-checked (AUDIT 2.2) e conectar `UnifiedMDDI::read` + `UnifiedAdreno130::read` no hook de leitura MMIO do Core0 (AUDIT 2.1). *Gate:* guest ARM lê chip ID `0x01030000` e MDDI `0x102`/`0x21`.
3. **QW3 — Scanner das 84 Tabelas de Classes de `1.1.2_APPS.bin`:** Implementar extrator C++ com layout correto `{clsid, flags, ptr_a, ctor}` sobre `1.1.2_APPS.bin` e validar contra âncoras conhecidas (`IFileMgr` vtbl `0x113e0438`, `ZEEBOMCP` ctor `0x11085cb8`, `ICM` `0x10a5e1f0`), verificando que `0x01028e51` e `0x0102c4e8` realmente não constam.
4. **QW4 — Loader Estrutural de `274755.mif` + `tectoy.mod` (SKIP 77 se ausente):** Usar `MifParser` estrutural (seção 5, nunca scan cego que pega `0x01000100` — AUDIT 3.4) para extrair `clsid == 0x01070798` de `274755.mif`, injetar `tectoy.mod` em `load_va = 0x12000000` com prefixo `load_va - 8` e decodificar o prólogo ARM de `AEEMod_Load`.

### Bloco B: Bancada LLE de Futucação de Parsers e Heap (QW 5–10)
5. **QW5 — Execução Real de `AEEMod_Load` de `tectoy.mod` até a 1ª Dependência:** Rodar `tectoy.mod` em modo ARM a partir de `load_va` (estilo `zeebo_dd1a_diag.h`), resolvendo `static_base` e tabela de funções do módulo sem fabricar sucesso.
6. **QW6 — Harness LLE Isolado de `QXModelSerialize` (`+0x4c1ec` -> `+0x48658`) com Guard Page Exata:** Alocar o blob de `10992` bytes do `.qxm` de fábrica encostado no fim de uma página mapeada seguida de guard page `UC_PROT_NONE`. Provar que o `.qxm` de fábrica completa com 0 page faults e monta os 4 materiais em `blob + 0x2A4` / `blob + 0x2B4`.
7. **QW7 — Prova em LLE do Overflow de `pocA` / `pocB` (`offset 0x7C`):** Rodar o mesmo harness com contagem de materiais ampliada (`0x7C`) contra a guard page `UC_PROT_NONE` e capturar o PC ARM exato, registradores e offset exato do primeiro write out-of-bounds — fechando empiricamente o item "Não provado" da nota `robustez-parsers-assets-zwheel.md`.
8. **QW8 — Experimento de Adjacência no Heap Nativo do Firmware (`OEM_Malloc`):** Substituir a guard page pelo alocador real de `1.1.2_APPS.bin`, alocar um objeto adjacente sentinel (simulando `IWidget`/`IBitmap` com vptr) após o blob `.qxm` e medir se o cursor crescente sobrescreve a vptr adjacente com ponteiros internos do blob.
9. **QW9 — Teste de Integer Overflow em 32 bits na Hierarquia (`+0x3b750`):** Testar `hierarchy_count * 0x9c` e `meta_count * 0x10` com valores de wrap-around (`>= 0x029f16b2`) sob Unicorn, registrando se causa wrap de ponteiro para trás do próprio blob (corrupção de heap anterior).
10. **QW10 — Varredura LLE dos Demais Parsers de Assets (`.qxa`, `.qxt`, `.brf`):** Localizar em `tectoy.mod` os deserializadores irmãos (`QXAnim`, `QXTexture`, `.brf`), rodá-los sob guard page com mutações de cabeçalho/contagem e atualizar `docs/robustez-parsers-assets-zwheel.md` com dados medidos.

### Bloco C: Subsistema de Dados, VFS e Runtime Híbrido da Z-Wheel (QW 11–15)
11. **QW11 — VFS da Z-Wheel (`fs:/~0x01070798/` + `preloaded.cfg` + Perfil em `$TMPDIR`):** Estender o seam de `IFileMgr` para resolver o alias de classe `fs:/~0x01070798/*` -> `mod/274755/*`, copiar bancos mutáveis para `$TMPDIR` (preservando a mídia read-only) e responder `preloaded.cfg` existente com 0 bytes (`FileInfo+0xc == 0`).
12. **QW12 — Registro Precoce de Applet + Roteamento de `ISHELL_SendEvent` (`0x7b0a`):** Garantir que durante `CreateInstance`, assim que `AEEAppletNew` instancia o objeto `0x01070798`, chamadas síncronas a `ISHELL_SendEvent(cls=0x01070798, evt=0x7b0a)` alcancem o `HandleEvent` recém-registrado e devolvam `PrefsDB` em `dwParam`. *Gate:* zero ocorrências de `SendEvent to get PrefsDB failed`.
13. **QW13 — Ponte `[SHIM-eNAND-MISSING]` para `AEECLSID_SQLMGR` (`0x0102c4e8`) com `libsqlite3`:** Ligar `sqlite3` real ao contrato BREW (execução de queries + invocação do callback guest ARM linha a linha com colunas em texto) e inicializar `DBINFO (1,0)` / `DLITEMINFO` quando `tt_dlqueue.db` abrir com 0 bytes.
14. **QW14 — Ponte Nativa para `ZEEBOMCP` (`0x11085cb8`) e `ICM` (`0x10a5e1f0`) de `1.1.2_APPS.bin`:** Em vez de mockar em C++, despachar no Unicorn os construtores e vtables reais do firmware APPS para `0x01006c05` e `0x01011810` (slot 28 gravando em `+0xc`).
15. **QW15 — Contratos Mínimos `[SHIM-eNAND-MISSING]` de RMUI/Widgets, Coleção e Fonte:** Prover `0x0100104f` (`IVectorModel`, passo de lista != 0 para evitar `Divide By Zero`), `0x01035156` (`TrueType` lendo `tectoy.ttf`) e família `0x01028exx` (`0x01028e51`, `0x01028e35`, `0x01028e14`) respeitando o retorno booleano invertido do slot 3 (`1 = tratado`, `0 = erro`) e o slot 17 do `RollerWidget`.

### Bloco D: Renderização Real da Roda, Input e Gates Finais (QW 16–20)
16. **QW16 — Remoção do Stub Azul (`zwheel_stub_hook`) e Separação de Superfícies (Pbuffer vs Tela):** Apagar o `clear_color(0.1, 0.2, 0.8)` hardcoded; garantir que superfícies offscreen/pbuffer do `RollerWidget` (ex.: `214x34` ou viewport dedicada) não sobrescrevam o bitmap raiz `640x480`.
17. **QW17 — Composição 3D + 2D via `IglHook` / `SoftRasterizer` -> `MDDI PRI_PTR`:** Conectar as chamadas OpenGL ES emitidas por `SpinStage.c` / `StageWidget.c` de `tectoy.mod` ao `SoftRasterizer` e publicar o resultado via consumidor `MDDI PRI_PTR` real no `UnifiedDisplaySink`.
18. **QW18 — Gate de Quadro Não-Uniforme e Animação da Roda:** Executar `EVT_APP_START` + ticks de timer BREW reais do `tectoy.mod` e exigir `> 1` cor por frame (fim do falso PASS azul) e múltiplos hashes de frame distintos gerados pela animação idle do carrossel 3D.
19. **QW19 — Giro Interativo da Roda via `AVK_LEFT` / `AVK_RIGHT` (`make test-zwheel-real`):** Injetar `EVT_KEY_PRESS` (`0x0100`) / `EVT_KEY_RELEASE` (`0x0101`) com `AVK_LEFT` (`0xE033`) e `AVK_RIGHT` (`0xE034`), comprovando contra controle negativo (sem tecla) que a seleção/ângulo do carrossel muda no estado guest e nos pixels renderizados.
20. **QW20 — Gate de Higiene e Resolução de `PUBLIC_DISCLOSURE_TODO.md`:** Garantir `exit 77` (SKIP honesto) em todos os novos testes quando `1.1.2_APPS.bin` ou o pacote `274755` não estiverem presentes, nenhum byte proprietário na árvore git, e preparar plano de expurgo de `refs/` + adição de `LICENSE` (mediante autorização explícita antes de qualquer operação de histórico).
