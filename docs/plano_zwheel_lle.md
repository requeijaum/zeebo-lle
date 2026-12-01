# Plano Geral de Boot e Investigação da Z-Wheel em LLE (App 274755 / tectoy.mod)

**Data de criação:** 2026-12-01  
**Branch:** `feat/zwheel-lle-boot`  
**Escopo:** Boot e execução fiel do componente de shell do Zeebo em emulação LLE (Unicorn ARMv6), com consumo de assets reais (`.qxm`, `.qxa`, `.qxt`), pipeline gráfico IGL/MDDI e ciclo de eventos interativo, superando stubs sintéticos e telas azuis.

---

## 1. Contexto e Diagnóstico

### O que existe hoje
- **Harness sintético (`zeebo_zwheel_harness.cpp` / `dispatch_zwheel_app_start`):** Carrega `nand/1.1.2_APPS.bin`, despacha `EVT_APP_START` (0x1f96) para o manipulador em `0x10532344` usando uma estrutura scratch fabricada em `0x22000000`.
- **Hook de vtable gráfica:** Intercepta o slot 10 da vtable gráfica com um hook de host que apenas limpa o framebuffer com uma cor sólida azul (`clear_color(0.1f, 0.2f, 0.8f, 1.0f)`).
- **EFS2 Guard:** Rejeita a execução direta do bloco indireto histórico `274755` (bloco @0x3a92000), pois ele contém apenas metadados/assinatura string, e não código executável ARM/ELF.

### O que NÃO é boot real
- Telas uniformes com SHA-256 fixo não comprovam renderização do guest.
- Objetos applet/vtable alocados no scratch do host não refletem o estado nativo de execução do runtime BREW.
- O executável genuíno do shell é o `tectoy.mod` (Class ID `0x01070798`, base `0x10000`), que manipula modelos 3D proprietários (`.qxm`).

### Objetivo primário
Executar o código genuíno da Z-Wheel/Shell em LLE, alimentando-o com os assets reais deserializados, convertendo primitivas via IGL e gerando quadros dinâmicos e não-uniformes derivados do guest sob controle de eventos de entrada (D-Pad / navegação).

---

## 2. Fases de Execução

### Fase 1: Proveniência e Extração dos Binários e Assets
- Localizar e extrair de forma íntegra a cadeia completa de clusters do `tectoy.mod` do catálogo EFS2 (resolvendo a filiação de inodes `0x7ff13` e `0x1fae8`).
- Extrair os arquivos de modelo 3D e animação do shell (`.qxm`, `.qxa`, `.qxt`, `.mif`) da partição de assets para a bancada de testes.
- Garantir validação estrita de Class ID e ponto de entrada (`AEEMod_Load`).

### Fase 2: Deserialização de Modelos 3D (`.qxm`) e Bounds Checking
- Reproduzir e testar sob Unicorn a cadeia de deserialização in-place (`FUN_00058658`, `FUN_0004b45c`, `FUN_0004b750`) partindo da base `0x10000`.
- Monitorar e auditar o avanço do cursor de alocação de materiais (`blob + 0x2A4` -> `blob + 0x2B4`) e hierarquia, prevenindo e detectando acessos fora de limites.
- Registrar o mapa de memória guest e o heap utilizado pelo alocador do shell.

### Fase 3: Roteamento Gráfico (IGL e Scanout MDDI)
- Remover o preenchimento de cor azul fixa no stub da vtable gráfica (slot 10).
- Conectar as chamadas de desenho e submissão de vértices ao `IglHook` / `SoftRasterizer`.
- Acoplar o scanout de lista RGB565 (`PRI_PTR`) ao pipeline de vídeo para apresentação de quadros reais.

### Fase 4: Ciclo de Vida Nativo e Input Interativo
- Substituir o scratch do host pela instanciação do applet através dos pontos de entrada nativos do módulo (`AEEApplet_New`).
- Despachar `EVT_APP_START` para a instância real e manter o loop de eventos ativo.
- Injetar eventos de teclado/d-pad (`EVT_KEY_PRESS` / `EVT_KEY_RELEASE`) e verificar a rotação e atualização visual do carrossel 3D do shell.

---

## 3. Os 20 Quick Wins (QWs)

### Bloco A: Extração, EFS2 e Integridade de Binários (QW 1–5)
1. **QW1: Dump e Verificação do `tectoy.mod` Real:** Adicionar teste unitário que valida hash, tamanho, cabeçalho MIF e ponto de entrada (`AEEMod_Load`) do binário descompactado da Z-Wheel.
2. **QW2: Identificação do Gnode EFS2 para Inode `0x7ff13`:** Corrigir/provar no traversal de EFS2 a cadeia completa de clusters do `tectoy.mod` em vez do bloco indireto cru de 64 KiB.
3. **QW3: Extração dos Assets do Shell (`.qxm`, `.qxa`, `.qxt`):** Criar utilitário/teste que localiza e extrai os arquivos do carrossel 3D do EFS2 para `testdata/zwheel/`.
4. **QW4: Asserção de Não-Mapeamento de Metadados como Código:** Reforçar o guard fail-closed de EFS2 para rejeitar terminantemente qualquer tentativa de executar o blob `274755` bruto (metadado) sem o container `.mod`.
5. **QW5: Class ID Validator:** Adicionar checagem estrita do Class ID `0x01070798` no carregador de módulos BREW antes de chamar o entry point.

### Bloco B: Deserializador de Modelo 3D e Proteção de Memória (QW 6–10)
6. **QW6: Teste Unitário Isolado do Parser `.qxm`:** Construir harness em Unicorn que carrega apenas o blob `.qxm` de fábrica e executa `FUN_00058658` (`QXModelSerialize.c`) da base `0x10000`.
7. **QW7: Monitor de Bounds no Cursor do Modelo:** Injetar hooks de memória Unicorn nas extremidades da alocação de `FUN_0005c1ec` para registrar qualquer escrita/leitura fora dos `10992` bytes de fábrica.
8. **QW8: Rastreamento do Array de Materiais (`blob + 0x2A4`):** Criar probe que valida se os 4 materiais de fábrica são montados exatamente nas posições calculadas (`blob + 0x2B4` em diante) sem corrupção.
9. **QW9: Validador de Hierarquia de 32 bits:** Adicionar teste mutacional com contagens de hierarquia infladas para observar exatamente onde o cálculo de offset `count * 0x9c` transborda a memória guest.
10. **QW10: Logging Estruturado de Alocações do Shell:** Monitorar as chamadas a `AEE_malloc` / `sys_malloc` feitas pelo shell para mapear o heap guest da Z-Wheel.

### Bloco C: Gráficos, IGL e Pipeline MDDI (QW 11–15)
11. **QW11: Desacoplar Stub Azul de `zwheel_stub_hook`:** Eliminar o `clear_color(0.1, 0.2, 0.8)` hardcoded; retornar 0 e delegar para o `IglHook` / `SoftRasterizer`.
12. **QW12: Captura de Chamada Vtable[10]:** Extrair e decodificar a assinatura real do método chamado no slot 10 da vtable do ZeeboApp (ponteiro `this`, argumentos, retorno esperado).
13. **QW13: Conexão do Framebuffer MDDI ao Display Sink:** Integrar o scanout de lista RGB565 (`PRI_PTR`) diretamente ao buffer de saída gerado pelo applet.
14. **QW14: Verificação de Quadro Não-Uniforme (Non-Uniform Frame Gate):** Criar asserção que falha se o frame gerado tiver entropia zero (uma única cor sólida), garantindo evidência de desenho real do modelo 3D.
15. **QW15: Renderização das Primitivas do Carrossel:** Alimentar os vértices e índices deserializados pelo `.qxm` diretamente no rasterizador para comparar com o carrossel de 145 quadros do HLE.

### Bloco D: Ciclo de Vida, Input e Validação de Execução (QW 16–20)
16. **QW16: Instanciação Real do Applet via `AEEApplet_New`:** Substituir a estrutura scratch em `0x22000000` pela inicialização genuína do applet BREW via código ARM guest.
17. **QW17: Handshake `EVT_APP_START` com Estrutura Nativa:** Despachar `0x1f96` para a instância real e verificar se os ponteiros internos de contexto (`sb+0x30`, etc.) são devidamente preenchidos.
18. **QW18: Injeção de Input do D-Pad / Z-Wheel (`EVT_KEY_*`):** Encaminhar eventos de navegação (`AVK_LEFT`, `AVK_RIGHT`, `AVK_SELECT`) e validar alteração no ângulo/matriz do modelo 3D.
19. **QW19: Teste de Regressão Automatizado `make test-zwheel-real`:** Adicionar target no Makefile que roda a Z-Wheel por 2 segundos headless e exige > 10 quadros distintos sem crashes.
20. **QW20: Limpeza do Repo / Commit das Políticas de Segurança:** Documentar no README as regras de execução do shell e isolar dados proprietários em conformidade com o `PUBLIC_DISCLOSURE_TODO.md`.
