// test_sdcc_probe.cpp — prova isolada do driver SDCC do firmware APPS.
//
// Objetivo: responder com o menor numero de suposicoes possivel se o codigo do
// firmware consegue falar com um cartao SDCC stub. Nao e' boot, nao e scheduler,
// nao e OEMFS, nao e hfat. Carregamos os segmentos do 1.1.2_APPS.bin, montamos um
// descritor de drive a mao e chamamos o driver direto.
//
// E0 — emissao de comando (FUN_10ec7c1e, 0x10ec7c1e)
// E1 — leitura de bloco PIO (FUN_10ec889c, 0x10ec889c): 512 bytes byte-exatos.
//
// A descoberta que viabiliza isto (ver notes/SDCC_FIRMWARE_MAP.md):
//   * o driver endereca registradores por uma TABELA DE PONTEIROS, nao por
//     constantes: T1 = *(*0x10a6ed0c) = 0x10e1a89c, 4 slots, stride 0x6c. O probe
//     nao precisa saber NENHUM endereco de registrador: le os ponteiros de onde o
//     proprio firmware le, e so mapeia a janela que eles nomeiam.
//   * a tabela stride-0xc8 que aparece em FUN_10ec7ca0 e' CODIGO MORTO: o
//     argumento em r1 e' descartado por FUN_10ec7c1e, que recalcula o indice a
//     partir de r0. Nao existe tabela alocada em runtime nesse caminho.
//   * cada slot e' page-aligned e os offsets sao os mesmos, entao o stub
//     classifica o acesso por `addr & 0xFF` e serve os 4 slots de uma vez.
//
// Uso:  test_sdcc_probe [caminho/1.1.2_APPS.bin]
//       ZEEBO_SDCC_PROBE_TRACE=1  imprime o endereco de cada instrucao
// Sem o firmware -> exit 77 (SKIP), nunca PASS silencioso.
#include <cinttypes>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <algorithm>
#include <cstring>
#include <string>
#include <vector>

#include <unicorn/unicorn.h>

namespace {

// --- geometria da imagem (confirmada nos program headers do ELF) ------------
constexpr uint32_t kSeg11Vaddr = 0x1013a000u;

// --- o que o driver usa, tudo reconferido em tempo de execucao -------------
constexpr uint32_t kGlobalT1     = 0x10a6ed0cu;
constexpr uint32_t kExpectT1Base = 0x10e1a89cu;
constexpr uint32_t kT1Stride     = 0x6cu;
constexpr uint32_t kFunIssue     = 0x10ec7c1eu;  // encoder do CMDREG
constexpr uint32_t kFunIssue2    = 0x10ec7ca0u;  // wrapper que chama o encoder
constexpr uint32_t kFunPioRead   = 0x10ec889cu;  // leitura PIO
// A read entry, achada por chamadores de 0x10ec889c e 0x10ec885c (ambos
// chamados de dentro dela). Ver o bloco E3.
constexpr uint32_t kFunReadEntry = 0x10ec8dd2u;
// SEND_CSD. Achei por dataflow: entre os 19 chamadores do emissor 0x10ec7ca0,
// o unico que grava 9 num CAMPO DE DESCRITOR (e nao num registrador de
// retorno) e' 0x10ec866c -> `movs r0,#9 ; str r0,[sp,#0x30]`, com desc = sp+0x2c.
constexpr uint32_t kFunSendCsd   = 0x10ec8648u;
// SEND_OP_COND (CMD2) + SEND_REL_ADDR (CMD3) numa funcao so: 0x10ec847e monta
// [4]=2 com resp_type=4, guarda o CID em ptr+0x60, e no fim chama 0x10ec7d00,
// que e' o CMD3 (`[4]=3`, resp_type=2) e devolve a RCA como `RSP0 >> 16`.
constexpr uint32_t kFunSendOpCond = 0x10ec847eu;
constexpr uint32_t kFunSendRelAddr = 0x10ec7d00u;

// --- janela SDCC: os 4 slots, do mais baixo ao mais alto -------------------
constexpr uint32_t kSdccLo = 0xC1400000u;
constexpr uint32_t kSdccHi = 0xC1700100u;
constexpr uint32_t kSlotBase[4] = {0xC1700000u, 0xC1600000u, 0xC1500000u,
                                   0xC1400000u};

// Offsets de REGISTRO dentro do bloco de 0x100 de cada slot. Sao os mesmos para
// os 4 slots, entao o stub classifica o acesso por `addr & 0xFF` e serve todos
// sem tabela hardcoded.
//
// Cuidado: o INDICE do campo na tabela T1 NAO e' o offset do registro. Os dois
// sao guardados separados de proposito, porque confundi-loscustou uma iteracao
// (o campo +0x38 aponta para base+0x44, e o FIFO e' o campo +0x3c, nao +0x80).
constexpr uint32_t kRegCmdArg = 0x08;
constexpr uint32_t kRegCmdReg = 0x0C;
constexpr uint32_t kRegStatus = 0x34;
constexpr uint32_t kRegRcvd   = 0x38;
constexpr uint32_t kRegFifo   = 0x80;
constexpr uint32_t kRegRsp0   = 0x14;  // RSP0..RSP3 em 0x14,0x18,0x1c,0x20
constexpr uint32_t kRegRsp3   = 0x20;

// Chamadas externas ao modulo HAL que o sdcc_start puxa. Nenhuma e' "hardware":
// sao o alocador e o memset da libc do firmware. Servidas no hook de codigo.
constexpr uint32_t kSvcMemset  = 0x10984850u;
constexpr uint32_t kSvcMalloc  = 0x10f3a2c4u;  // NULL e' tratado pelo chamador
constexpr uint32_t kSvcCalloc  = 0x10f3b898u;
constexpr uint32_t kSvcHelperA = 0x10f3b8a8u;
constexpr uint32_t kSvcHelperB = 0x10f3b8b0u;
// Medidores de ciclo que o driver chama em volta das transicoes. Nao ha
// hardware de timer no probe, e eles nao afetam nenhum registrador do SDCC.
constexpr uint32_t kSvcCycleA  = 0x11166e50u;
constexpr uint32_t kSvcCycleB  = 0x11166e70u;
constexpr uint32_t kSvcDelay   = 0x10f3a530u;  // busy-wait em ms, do wait-for-ready
// Lock/unlock do device instance. Um objeto de lock zerado no BSS e' a causa
// classica de laco APARENTE sem chamada nenhuma (a primitiva de lock gira), que e
// exatamente a assinatura do hot-spot medido: 430 mil instrucoes, zero chamadas.
// Servicios que a read entry (0x10ec8dd2) alcanca via 0x10ec7d40. Nao fazem
// parte do modelo do cartao: sao camada de plataforma. stubados como os outros.
constexpr uint32_t kSvcNewA    = 0x10d412b4u;
constexpr uint32_t kSvcNewB    = 0x10c9716eu;
constexpr uint32_t kSvcLock    = 0x10d4216cu;
constexpr uint32_t kSvcUnlock  = 0x10d4217cu;

// Campo da tabela T1 -> offset de registro que ele deve apontar.
constexpr uint32_t kT1FieldBase   = 0x00;
constexpr uint32_t kT1FieldCmdArg = 0x08;
constexpr uint32_t kT1FieldCmdReg = 0x0C;
constexpr uint32_t kT1FieldStatus = 0x28;
constexpr uint32_t kT1FieldRcvd   = 0x2C;
constexpr uint32_t kT1FieldFifo   = 0x3C;

// Bits compostos por FUN_10ec7c1e em CMDREG.
constexpr uint32_t kBitGo      = 0x00400u;
constexpr uint32_t kBitResp    = 0x00040u;
constexpr uint32_t kBitData    = 0x01000u;
// Mascara do poll de STATUS na emissao de comando (literal em 0x10ec7e8c):
// bits 0..10, 23 e 24. Se qualquer um estiver setado, o drain do driver gira.
[[maybe_unused]] constexpr uint32_t kCmdPollMask = 0x018007FFu;
// Mascara de ERRO do PIO read (literal em 0x10ec8938): bits 1, 3, 5, 9.
[[maybe_unused]] constexpr uint32_t kPioErrMask = 0x0000022Au;
// STATUS "dado disponivel". O PIO read faz `lsls r3,#0xa` e depois `bpl`, ou
// seja, testa o SINAL depois de subir 10: isso e' o bit 21 (0x200000), nao o bit
// 10. O bit 21 esta' FORA de kCmdPollMask (bits 0..10, 23, 24), entao a fase de
// dados nao trava o drain de comando — mas o stub so arma depois do comando
// porque e' assim que o hardware se comporta.
constexpr uint32_t kStatusRxAvail = 0x00200000u;

// Descritor do drive para FUN_10ec8744 (sdcc_start). Campos confirmados por
// leitura do codigo: +0x00 u16 drvno, +0x02 u8 modo, +0x04 u16 RCA (vira o
// argumento de CMD7 e CMD13), +0x74 u32, +0x7d u8 estado, +0x60 regiao auxiliar
// (o codigo le +0x60+0x1c e escreve +0x60+0x1d).
constexpr uint32_t kDrv2Mode  = 0x02u;
constexpr uint32_t kDrv2Rca   = 0x04u;
constexpr uint32_t kDrv2Blk   = 0x74u;
constexpr uint32_t kDrv2State = 0x7Du;
constexpr uint32_t kDrv2Aux   = 0x60u;

constexpr uint32_t kFunSdccStart = 0x10ec8744u;
// A "T2" NAO e' ponteiro de runtime: o driver usa o ENDERECO direto. Tres
// funcoes resolvem o mesmo literal 0x143e5008 (FUN_10ec7936, FUN_10ec8ad0,
// FUN_10b1b0ea) e fazem `base + driveno*0xc8` sem dereferenciar. E' uma
// INSTANCIA ESTATICA em BSS (0x143e5008 - 0x1140c000 = 0x2fd9008, bem alem do
// filesz 0x646a4 do segmento 12), logo zero no load e populavel pelo probe.
//
// Layout derivado do codigo, nao chutado:
//   bloco de 0xc8 por driveno; byte +3 = indice do slot
//   sub-entrada em +8, com o driveno em *(i16*)(sub + 0)
// O `0xc0` de passo de slot e' folga: o console tem UM slot SD, entao slot e'
// sempre 0 e 8 + 4*0xc0 > 0xc8 nunca acontece.
constexpr uint32_t kInstBase    = 0x143e5008u;
constexpr uint32_t kInstStride  = 0xC8u;
constexpr uint32_t kInstSlotOfs = 0x03u;
constexpr uint32_t kInstSubOfs  = 0x08u;
constexpr uint32_t kInstDrvnoOfs = 0x00u;

constexpr uint32_t kCmd13 = 0x0Du;  // SEND_STATUS: resposta curta, sem dado
constexpr uint32_t kCmd17 = 0x11u;  // READ_SINGLE_BLOCK: com dados
constexpr uint32_t kFunReadBlock = 0x10b1b0c4u;  // caminho de LEITURA do block layer

constexpr uint32_t kDriveStruct = 0x20000000u;
constexpr uint32_t kDestBuf     = 0x20010000u;
constexpr uint32_t kDescBlock   = 0x20020000u;  // descritor de 13 dwords
// Pool de transferencia que 0x10ec7d40 exige: le sub_entrada+0x80 e, se
// zero, tenta alocar (0x10ec7610 + 0x10f3a2c4) e aborta se falhar — dai o
// r0=1 de 0x10ec8e08. Registro de 0x6c, mesmo formato do T1: [+0]=base e os
// registradores em +8/+0xc/+0x28/+0x2c/+0x3c.
constexpr uint32_t kXferPool    = 0x20030000u;
constexpr uint32_t kStackTop    = 0x30000000u;
constexpr uint32_t kStackLo     = 0x2FF00000u;
constexpr uint32_t kSentinel    = 0xF0F0F0F0u;

// Campos do descritor de drive lidos por FUN_10ec7c1e.
constexpr uint32_t kDrvDrvno    = 0x00;  // i16
constexpr uint32_t kDrvCmd      = 0x04;  // u32
constexpr uint32_t kDrvArg      = 0x08;  // u32
constexpr uint32_t kDrvRespType = 0x0Cu;  // u8
constexpr uint32_t kDrvMulti    = 0x20u;  // u32
constexpr uint32_t kDrvBlklen   = 0x74u;  // u32

constexpr uint32_t kSectorLen = 512;

int g_red = 0;
bool g_trace_pc = false;
uint64_t g_spin_lo = 0;
uint32_t g_spin_count = 0;
constexpr uint64_t kSpinWin = 0x100;  // janela de 256 B: o laco inteiro cabe

uint32_t g_spun_at = 0;

// Histograma de entrada de funcao. Um `push {...,lr}` marca inicio de funcao, entao
// pre-escaneamos o segmento 11 uma vez num bitmap; no hook e' so um teste de bit.
// Responde "qual funcao roda 21 mil vezes" — o hot-spot por bloco diz onde o
// tempo passa, nao se e' retry de chamada.
constexpr uint32_t kCodeLo = 0x1013a000u;
constexpr uint32_t kCodeHi = 0x1140c000u;
std::vector<uint8_t> g_fn_bitmap;
constexpr size_t kCallCap = 4096;
uint32_t g_fn_addr[kCallCap];
uint32_t g_fn_count[kCallCap];
size_t g_fn_n = 0;
// Ring buffer dos ultimos PCs: no fim de uma execucao longa, e' a unica forma
// de saber onde ela realmente passou o tempo.
// Head ring: os primeiros PCs, que o ring de cauda nao mostra. Num laco interno
// a cabeca diz a estrutura do laco; a cauda so' mostra onde parou.
constexpr size_t kHeadN = 400;
uint64_t g_head[kHeadN];
size_t g_head_n = 0;
constexpr size_t kRingN = 40;
uint64_t g_ring[kRingN];
size_t g_ring_pos = 0;
void fn_bitmap_build(const std::vector<uint8_t>& img) {
    g_fn_bitmap.assign((kCodeHi - kCodeLo) / 8 + 1, 0);
    for (uint32_t v = kCodeLo; v + 2 <= kCodeHi; v += 2) {
        const size_t off = static_cast<size_t>(v) - kSeg11Vaddr + 0x00076000u;
        if (off + 2 > img.size()) break;
        const uint16_t hw = static_cast<uint16_t>(img[off] | (img[off + 1] << 8));
        if ((hw & 0xFF00) == 0xB500)
            g_fn_bitmap[(v - kCodeLo) >> 3] |= static_cast<uint8_t>(1u << ((v - kCodeLo) & 7));
    }
}
inline bool fn_is_entry(uint32_t pc) {
    if (pc < kCodeLo || pc >= kCodeHi) return false;
    return (g_fn_bitmap[(pc - kCodeLo) >> 3] >> ((pc - kCodeLo) & 7)) & 1u;
}
void fn_note(uint32_t pc) {
    for (size_t i = 0; i < g_fn_n; ++i)
        if (g_fn_addr[i] == pc) { ++g_fn_count[i]; return; }
    if (g_fn_n < kCallCap) { g_fn_addr[g_fn_n] = pc; g_fn_count[g_fn_n] = 1; ++g_fn_n; }
}
void fn_dump(const char* titulo, size_t topn) {
    std::printf("        [call] %s:", titulo);
    for (size_t k = 0; k < topn; ++k) {
        size_t best = kCallCap;
        for (size_t j = 0; j < g_fn_n; ++j)
            if (g_fn_count[j] > 0 && (best == kCallCap || g_fn_count[j] > g_fn_count[best]))
                best = j;
        if (best == kCallCap) break;
        std::printf(" %08x:%u", g_fn_addr[best], g_fn_count[best]);
        g_fn_count[best] = 0;
    }
    std::printf("\n");
}

void head_push(uint64_t pc) {
    if (g_head_n < kHeadN) g_head[g_head_n++] = pc;
}
void head_dump(const char* titulo) {
    std::printf("        [head] %s (%zu PCs):", titulo, g_head_n);
    for (size_t i = 0; i < g_head_n; ++i) std::printf(" %08x", (uint32_t)g_head[i]);
    std::printf("\n");
}
void ring_push(uint64_t pc) {
    g_ring[g_ring_pos % kRingN] = pc;
    ++g_ring_pos;
}
// Hot-spots por pagina de 4 KiB: responde "onde foi o tempo", que o ring
// (so' a cauda) nao responde.
constexpr size_t kPages = 4096;  // potencia de dois; bloco de 256 B
uint32_t g_page_hits[kPages];
uint32_t g_page_key[kPages];
size_t g_page_n = 0;
void page_note(uint32_t pc) {
    const uint32_t page = pc >> 8;
    const size_t i = page & (kPages - 1);
    if (g_page_hits[i] == 0 && g_page_n < kPages) g_page_key[i] = page;
    if (g_page_hits[i] != 0 && g_page_key[i] != page) return;  // colisao
    g_page_hits[i]++;
}
void page_dump(const char* titulo, size_t topn) {
    // Varre TODOS os slots: o array e' indexado por hash da pagina, entao os
    // indices usados sao esparsos e um laco de 0..g_page_n nao os pegaria.
    std::printf("        [hot] %s:", titulo);
    size_t printed = 0;
    for (size_t k = 0; k < topn && printed < topn; ++k) {
        size_t best = kPages;
        for (size_t j = 0; j < kPages; ++j)
            if (g_page_hits[j] > 0 && (best == kPages || g_page_hits[j] > g_page_hits[best]))
                best = j;
        if (best == kPages) break;
        std::printf(" %06x:%u", g_page_key[best] << 8, g_page_hits[best]);
        g_page_hits[best] = 0;  // consumido
        ++printed;
    }
    std::printf("\n");
}

void ring_dump(const char* titulo) {
    std::printf("        [ring] %s (%zu PCs):", titulo, g_ring_pos);
    const size_t n = g_ring_pos < kRingN ? g_ring_pos : kRingN;
    for (size_t i = 0; i < n; ++i) {
        const uint64_t pc = g_ring[(g_ring_pos - n + i) % kRingN];
        std::printf(" %08x", (uint32_t)pc);
    }
    std::printf("\n");
}

void ck(bool cond, const char* tag, const char* fmt, ...) {
    char msg[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof msg, fmt, ap);
    va_end(ap);
    if (cond) {
        std::printf("  ok    [%s] %s\n", tag, msg);
    } else {
        std::printf("  RED   [RED:%s] %s\n", tag, msg);
        ++g_red;
    }
}

struct Access {
    uint32_t addr;
    uint32_t value;
    bool is_write;
};

// Cartao stub. Modela o minimo que os dois caminhos do driver exigem.
struct Card {
    // estado legivel
    std::vector<uint8_t> sector;  // devolvido no CMD17
    size_t fifo_pos = 0;
    bool data_armed = false;
    uint32_t base_status = 0;  // bits fixos (0 em cenario limpo)

    // --- identificacao (E2) ---
    // CID e CSD sao 16 bytes plausiveis, NAO capturados de hardware. O que o
    // firmware exige de verdade esta' em §4 do notes/SDCC_FIRMWARE_MAP.md:
    // CMD13 devolve card-state = (RSP0 >> 9) & 0xF, e o sdcc_start quer 4.
    uint32_t rca = 0x00001234u;
    uint32_t cid[4] = {0x03534432u, 0x58324c80u, 0x00096e28u, 0x2f7a1b04u};
    uint32_t csd[4] = {0xd0270132u, 0x0f5903ffu, 0xffffe927u, 0x92404059u};
    // CMD13 devolve o card-state em (RSP0 >> 9) & 0xF, e 0x10ec8844 exige 4
    // (0x800 >> 9 = 4 = "tran"). Ver o mutante STATE_3: com 3, o driver
    // salta para `movs r6,#9` e devolve erro — e o gate tem que pegar isso,
    // senao o "devolveu 0" e' vacuo.
    // CMD13 devolve o card-state em (RSP0 >> 9) & 0xF, e 0x10ec8844 exige 4
    // (0x800 >> 9 = 4 = "tran"). O mutante STATE_3 troca por 3: o driver cai
    // em `movs r6,#9` e devolve erro.
    uint32_t card_status = 0x00000800u;  // (>>9)&0xF == 4, estado "tran"
    uint32_t rsp[4] = {0, 0, 0, 0};
    // A ultima resposta de 136 bits servida, para o gate do SEND_CSD.
    bool long_rsp_served = false;
    uint32_t long_rsp_cmd = 0;
    // MUTANTE: o driver pede 136 bits e o stub finge que nao viu, obrigando-o a
    // ler RSP0 = 0. Os gates do CID e do CSD tem de reprovar.
    bool mute_long_rsp =
#ifdef ZEEBO_SDCC_PROBE_MUTANT_NO_LONG_RSP
        true;
#else
        false;
#endif
    // STATUS bit 7 = "cartao pronto". O wait-for-ready de FUN_10ec7466 faz
    // `lsls r0,#0x18` + `bmi`: desloca 24 e testa o sinal, logo o bit testado
    // e' 7 (7+24=31), NAO o 24 — ler "24" aqui foi o erro que custou uma volta.
    // O bit 7 esta' dentro da mascara de drain 0x018007FF, entao o modelo
    // precisa respeitar o write-1-to-clear do RCVD: o drain limpa o bit e o
    // cartao o reasserta depois que o comando sai.
    bool ready = false;
    // STATUS bit 6 = "comando concluido (sucesso)".
    //
    // O laco de poll do driver (0x10ec7bb6) faz `lsls r2,r0,#0x19 ; bpl` — e um
    // deslocamento NAO e' o indice do bit: o shift traz o bit testado ate a
    // posicao de sinal, logo o bit e' 31 - 0x19 = 6. Os tres ramos testam
    // 31-0x19=6, 31-0x1d=2 e 31-0x1f=0, e gravam em RCVD exatamente 0x40,
    // 0x04 e 0x01 — a mesma posicao de bit, o que confirma a leitura. Ja errei
    // uma vez nesta familia de codigo (lsls #0x18 lido como bit 24 em vez de 7).
    //
    // O bound do laco e' 1<<15 iteracoes: 32768 x 13 = ~426 mil instrucoes sem
    // nenhuma chamada, que e' exatamente o hot-spot medido. O bit 6 esta' dentro
    // de kCmdPollMask, entao o modelo depende do write-1-to-clear do RCVD para
    // nao travar o drain do comando seguinte.
    bool done = false;
    uint32_t rcvd_writes = 0;
    std::vector<uint32_t> cmds;  // indices observados, em ordem
    bool identified = false;

    // observacao
    std::vector<Access> writes;
    std::vector<Access> reads;
    uint32_t last_cmdreg = 0;
    uint32_t last_cmdarg = 0;
    uint32_t fifo_dwords = 0;
    bool fifo_overrun = false;
};

Card g_card;
bool g_hit_return = false;
uint64_t g_insn_count = 0;
uint32_t g_n75aa = 0, g_n42680 = 0, g_n410fc = 0;
uint32_t g_ret0 = 0;  // r0 no retorno da ultima chamada
// O RSP0 que o FIRMWARE leu. Checar g_card.card_status seria checar o meu
// proprio literal — o gate precisa do valor que passou pelo registrador.
uint32_t g_rsp0_read = 0;
// Log de CMDREG durante a traced read: com ele eu VEJO o que a firmware emite
// em vez de inferir pelo codigo.
bool g_trace_cmds = false;
bool g_trace_svcs = false;
bool g_trace_chain = false;
bool g_trace_stack = false;
uint32_t m_at_48 = 0;
// Marco mensuravel: a read entry chegou a chamar o EMISSOR de comando
// (0x10ec7ca0)? Antes dos gates de sub[0x74]/sub[0xb4]/sub[0x68] ela parava
// bem antes, devolvendo 1 sem emitir nada.
uint32_t g_reach_issue = 0;
uint32_t g_pio_calls = 0;
uint32_t g_pio_len = 0;
int g_cur_rot = -1;
std::vector<uint32_t> g_cmd_log;
uint64_t g_insn_budget = 0;

uint32_t status_value() {
    uint32_t s = g_card.base_status;
    if (g_card.ready) s |= 0x00000080u;  // bit 7: cartao pronto
    if (g_card.done) s |= 0x00000040u;   // bit 6: comando concluido
    if (g_card.data_armed && g_card.fifo_pos < g_card.sector.size())
        s |= kStatusRxAvail;
    return s;
}

// Monta a resposta do cartao para um comando recem-emitido. E' aqui que o
// stub "descobre" CMD0/CMD8: o firmware emite o indice, o stub loga, e nao ha
// nenhuma suposicao sobre quais comandos o sdcc_start usa.
void on_card_command(uint32_t cmd, uint32_t cmdreg) {
#ifdef ZEEBO_SDCC_PROBE_MUTANT_CMD7
    // MUTANTE (controle negativo): o log de comandos passa a registrar um
    // indice fixo. Se o gate do CMD7 fosse vacuamente verdadeiro, ele
    // continuaria verde -- e nao deve.
    g_card.cmds.push_back(0x7Fu);
#else
    g_card.cmds.push_back(cmd);
#endif
    g_card.rsp[0] = 0;
    g_card.rsp[1] = 0;
    g_card.rsp[2] = 0;
    g_card.rsp[3] = 0;
    if ((cmdreg & 0x80u) && !g_card.mute_long_rsp) {
        // resposta de 136 bits: CID (CMD2) ou CSD (CMD9)
        const uint32_t* src = (cmd == 0x02u) ? g_card.cid : g_card.csd;
        for (int i = 0; i < 4; ++i) g_card.rsp[i] = src[i];
        g_card.long_rsp_served = 1;   // usado pelos gates do CSD e do CID
        g_card.long_rsp_cmd = cmd;
        return;
    }
    if (!(cmdreg & 0x40u)) return;  // sem resposta
    switch (cmd) {
        // SEND_REL_ADDR: resposta de 6 bytes, e o firmware le `RSP0 >> 16`
        // (0x10ec7d38). A RCA vai nos bits ALTOS de R2, nao nos baixos — o stub
        // devolvia 0x00001234 no meio errado e o driver lia RCA = 0.
        case 0x03u: g_card.rsp[0] = g_card.rca << 16; break;   // SEND_REL_ADDR
        case 0x08u: g_card.rsp[0] = 0x000001AAu; break;         // CHECK: aceita-voltage
        case 0x0Du:  // SEND_STATUS
            g_card.rsp[0] = g_card.card_status;
#ifdef ZEEBO_SDCC_PROBE_MUTANT_STATE_3
            g_card.rsp[0] = 0x00000600u;  // card-state 3: 0x10ec8844 exige 4
#endif
            break;
        default:    g_card.rsp[0] = 0; break;
    }
}

void on_mem_write(uc_engine*, uc_mem_type, uint64_t addr, int size, int64_t value, void*) {
    if (size != 4) return;
    const uint32_t a = static_cast<uint32_t>(addr);
    const uint32_t v = static_cast<uint32_t>(value);
    g_card.writes.push_back({a, v, true});
    switch (a & 0xFF) {
        case kRegCmdArg:
            g_card.last_cmdarg = v;
            break;
        case kRegRcvd:
            // write-1-to-clear: o firmware drena os bits mascarados de STATUS
            // escrevendo a mascara em RCVD. O bit 24 cai junto.
            g_card.rcvd_writes++;
            g_card.ready = false;
            g_card.done = false;
            break;
        case kRegCmdReg:
            g_card.last_cmdreg = v;
            if (g_trace_cmds && (v & kBitGo))
                g_cmd_log.push_back(v);
            if (!(v & kBitGo)) break;
            g_card.ready = true;  // comando disparado: o cartao volta a ficar pronto
#ifndef ZEEBO_SDCC_PROBE_MUTANT_NO_DONE
            g_card.done = true;   // e o hardware sinaliza a conclusao no STATUS
#endif
            // O indice do comando cabe em 6 bits: todos os flags de controle
            // (GO 0x400, resp 0x40, resp136 0x80, multi 0x800, data 0x1000) sao
            // maiores que 0x3f, entao o indice sai limpo.
            on_card_command(v & 0x3Fu, v);
            // So arma a fase de dados DEPOIS do comando: antes disso, o bit 21
            // (RX disponivel) e' lido como sinal pelo PIO e o drain de comando
            // nunca sairia.
            if (v & kBitData) {
                g_card.data_armed = true;
                g_card.fifo_pos = 0;
            }
            break;
        default:
            break;
    }
}

// Dataflow do byte count: quem ESCREVE o valor no slot que 0x10ec7d40 le? Um
// hook de escrita na pilha com o PC da instrucao. Sem isso eu preciso adivinhar
// a aritmetica do frame — e ela ja me falhou duas vezes.
bool on_stack_write(uc_engine* uc, uc_mem_type, uint64_t addr, int size, int64_t val,
                    void*) {
    if (!g_trace_stack) return true;
    if (size != 4) return true;
    const uint32_t a = static_cast<uint32_t>(addr);
    if (a < 0x2FFFF780u || a > 0x2FFFF830u) return true;  // janela do frame
    uint32_t pc = 0;
    uc_reg_read(uc, UC_ARM_REG_PC, &pc);
    std::printf("        [wstack] pc=%08x escreveu %08x = %08x\n", pc, a,
                static_cast<uint32_t>(val));
    return true;
}

// Diagnostico: qual endereco faultou. O emulador so' diz "read unmapped", e
// Several locais do probe ficam em janelas diferentes; sem o endereco, "nao
// mapeado" e' um palpite.
bool on_unmapped(uc_engine*, uc_mem_type type, uint64_t addr, int size, int64_t, void*) {
    std::printf("        [fault] acesso nao mapeado addr=%08x size=%d tipo=%d\n",
                static_cast<uint32_t>(addr), size, static_cast<int>(type));
    return false;
}

void on_mem_read(uc_engine* uc, uc_mem_type, uint64_t addr, int size, int64_t, void*) {
    if (size != 4) return;
    const uint32_t a = static_cast<uint32_t>(addr);
    g_card.reads.push_back({a, 0, false});
    uint32_t v = 0;
    switch (a & 0xFF) {
        case kRegStatus:
            v = status_value();
            break;
        case kRegRsp0:
        case 0x18:
        case 0x1C:
        case kRegRsp3:
            v = g_card.rsp[((a & 0xFFu) - kRegRsp0) / 4u];
            if ((a & 0xFFu) == kRegRsp0) g_rsp0_read = v;
            break;
        case kRegFifo: {
            if (g_card.fifo_pos + 4 <= g_card.sector.size()) {
                std::memcpy(&v, g_card.sector.data() + g_card.fifo_pos, 4);
                g_card.fifo_pos += 4;
                g_card.fifo_dwords++;
            } else {
                g_card.fifo_overrun = true;
            }
            break;
        }
        default:
            break;
    }
    uc_mem_write(uc, addr, &v, 4);
}

// Devolve ao chamador preservando o estado Thumb: o `blx` de um caller Thumb
// para um destino PAR trocou o bit T do CPSR, entao sem restaura-lo o
// interpretador continua em ARM e tudo depois decodifica errado.
void return_to_caller(uc_engine* uc) {
    uint32_t lr = 0, cpsr = 0;
    uc_reg_read(uc, UC_ARM_REG_LR, &lr);
    uc_reg_read(uc, UC_ARM_REG_CPSR, &cpsr);
    cpsr |= (1u << 5);  // T
    uc_reg_write(uc, UC_ARM_REG_CPSR, &cpsr);
    uc_reg_write(uc, UC_ARM_REG_PC, &lr);
}

void on_code(uc_engine* uc, uint64_t addr, size_t, void*) {
    if (g_trace_pc && g_insn_count < 400) {
        std::printf("        [pc] %012llx\n", (unsigned long long)addr);
    }
    g_insn_count++;
    head_push(addr);
    ring_push(addr);
    page_note(static_cast<uint32_t>(addr));
    {
        const uint32_t a = static_cast<uint32_t>(addr & ~1ull);
        if (fn_is_entry(a)) fn_note(a);
        if (a == 0x10ec75aau) ++g_n75aa;
        if (a == 0x10d42680u) ++g_n42680;
        if (a == 0x10d410fcu) ++g_n410fc;
    }
    if ((addr & ~1u) == kSentinel) {
        g_hit_return = true;
        uc_emu_stop(uc);
        return;
    }

    // --- servicos de host: as chamadas externas do modulo HAL ---------------
    const uint32_t a32 = static_cast<uint32_t>(addr & ~1ull);
    if (a32 == kSvcMemset) {
        uint32_t dst = 0, val = 0, len = 0;
        uc_reg_read(uc, UC_ARM_REG_R0, &dst);
        uc_reg_read(uc, UC_ARM_REG_R1, &val);
        uc_reg_read(uc, UC_ARM_REG_R2, &len);
        if (len > 0x10000u) len = 0x10000u;  // teto: nunca escrever sem limite
        const uint8_t b = static_cast<uint8_t>(val);
        for (uint32_t i = 0; i < len; ++i) uc_mem_write(uc, dst + i, &b, 1);
        return_to_caller(uc);
        return;
    }
    if (addr == kFunIssue2) { ++g_reach_issue; }
    // Quantas vezes o PIO read e' chamado, e com que COMPRIMENTO. E' o que
    // decide se o poll do bit 21 tem saida: se o firmware pedir mais bytes do
    // que o stub tem, o bit 21 nunca mais volta e o spin e' infinito por
    // construcao — nao e' bug do driver.
    // O byte count: entrada de 0x10ec7d40 (le [sp+0x10] do SEU frame) e o
    // retorno (medido na instrucao seguinte ao bl, 0x10ec8e00).
    if (g_trace_chain && (addr & ~1ull) == 0x10ec7d40u) {
        uint32_t sp = 0, r5 = 0;
        uc_reg_read(uc, UC_ARM_REG_SP, &sp);
        uc_reg_read(uc, UC_ARM_REG_R5, &r5);
        uint32_t slot = 0;
        uc_mem_read(uc, sp + 0x10, &slot, 4);
        std::printf("        [cnt] 0x10ec7d40 entrada: sp=%08x r5=%u (sub=%08x) frame:",
                    sp, r5, r5);
        for (int k = 0; k <= 0x18; k += 4) {
            uint32_t m = 0;
            uc_mem_read(uc, sp + k, &m, 4);
            std::printf(" +%02x=%08x", k, m);
        }
        std::printf("\n");
        std::printf("        [cnt] sub[0x68]=%u sub[0x74]=%u sub[0xb4]=%u sub[0x80]=%08x\n",
                    [&] { uint32_t v; uc_mem_read(uc, r5 + 0x68, &v, 4); return v; }(),
                    [&] { uint32_t v; uc_mem_read(uc, r5 + 0x74, &v, 4); return v; }(),
                    [&] { uint32_t v; uc_mem_read(uc, r5 + 0xb4, &v, 4); return v; }(),
                    [&] { uint32_t v; uc_mem_read(uc, r5 + 0x80, &v, 4); return v; }());
    }
    if (g_trace_chain && (addr & ~1ull) == 0x10ec7de6u) {
        uint32_t sp = 0, r0 = 0, r6 = 0, mem = 0;
        uc_reg_read(uc, UC_ARM_REG_SP, &sp);
        uc_reg_read(uc, UC_ARM_REG_R0, &r0);
        uc_reg_read(uc, UC_ARM_REG_R6, &r6);
        uc_mem_read(uc, sp + 0x10, &mem, 4);
        std::printf("        [cnt] 0x10ec7de6: r0=%u r6=%u [sp+0x10]=%u -> r6=%u\n", r0, r6,
                    mem, r0 * mem);
    }
    if (g_trace_chain && (addr & ~1ull) == 0x10ec7e12u) {
        uint32_t r6 = 0;
        uc_reg_read(uc, UC_ARM_REG_R6, &r6);
        std::printf("        [cnt] retorno: r6=%u (0x%x)\n", r6, r6);
    }
    if (g_trace_chain && (addr & ~1ull) == 0x10ec8e00u) {
        uint32_t r0 = 0;
        uc_reg_read(uc, UC_ARM_REG_R0, &r0);
        std::printf("        [cnt] 0x10ec7d40 devolveu %u (0x%x)\n", r0, r0);
    }
    if (addr == kFunPioRead) {
        uint32_t len = 0, dst = 0;
        uc_reg_read(uc, UC_ARM_REG_R2, &len);
        uc_reg_read(uc, UC_ARM_REG_R1, &dst);
        g_pio_len = len;
        std::printf("        [pio] rot=%d PIO read #%u: dest=%08x len=%u (o stub tem %zu)\n",
                    g_cur_rot, ++g_pio_calls, dst, len, g_card.sector.size());
    }
    // Onde r4 (o ponteiro de descritor) morre: registro r0..r4 na entrada de
    // cada elo da cadeia da camada de bus. Medir, em vez de supor qual elo
    // perde o valor.
    if (g_trace_chain) {
        static const uint32_t kChain[] = {0x10ec8dd2u, 0x10ec7d40u, 0x10ec74ccu,
                                          0x108e5cbau, 0x106eb294u, 0x1014e902u,
                                          0x1014e89cu, 0x1014e802u, 0x10ec7c1eu,
                                          0x10ec7ca0u};
        for (uint32_t c : kChain) {
            if ((addr & ~1ull) == c) {
                uint32_t v[5];
                for (int i = 0; i < 5; ++i) uc_reg_read(uc, UC_ARM_REG_R0 + i, &v[i]);
                std::printf("        [chain] %08x <- r0=%08x r1=%08x r2=%08x r3=%08x "
                            "r4=%08x\n", c, v[0], v[1], v[2], v[3], v[4]);
                if ((addr & ~1ull) == 0x10ec7ca0u && g_trace_stack) {
                    uint32_t sp = 0;
                    uc_reg_read(uc, UC_ARM_REG_SP, &sp);
                    std::printf("        [stack] sp=%08x; ", sp);
                    for (int k = 0x40; k <= 0x54; k += 4) {
                        uint32_t m = 0;
                        uc_mem_read(uc, sp + k, &m, 4);
                        std::printf("+%02x=%08x ", k, m);
                    }
                    std::printf("\n        [stack] a posicao que a read entry le "
                                "([sp+0x48])=%08x; meu descritor=%08x; "
                                "sp_orig-0x800+0 = %08x\n",
                                m_at_48, kDescBlock, kStackTop - 0x800);
                }
                break;
            }
        }
    }
    if (a32 == kSvcMalloc || a32 == kSvcCalloc || a32 == kSvcHelperA ||
        a32 == kSvcHelperB || a32 == kSvcCycleA || a32 == kSvcCycleB ||
        a32 == kSvcDelay || a32 == kSvcLock || a32 == kSvcUnlock ||
        a32 == kSvcNewA || a32 == kSvcNewB) {
        if (g_trace_svcs) {
            const char* nm = a32 == kSvcNewA ? "0x10d412b4"
                             : a32 == kSvcNewB ? "0x10c9716e"
                             : a32 == kSvcMalloc ? "malloc" : "outro";
            std::printf("        [svc] %s stubado -> 0\n", nm);
        }
        // NULL e' um retorno legitimo: o chamador do malloc tem branch explicito
        // para ele (guarda o default 0x4b00). Devolver NULL mantem o caminho real.
        uint32_t zero = 0;
        uc_reg_write(uc, UC_ARM_REG_R0, &zero);
        return_to_caller(uc);
        return;
    }
    // Detector de spin: o mesmo PC repetido e' sempre um poll do driver, e o
    // endereco diz QUAL poll. Sem isso, "orcamento estourado" nao diz nada.
    //
    // A JANELA e' o que fecha o buraco que um "mesmo PC" deixa: um laco cujo
    // back-edge pula para o inicio do bloco (como o poll do PIO read, que
    // alterna 0x10ec88c2 e 0x10ec88c4) nunca repete o MESMO address 20000x
    // seguidas, e so' o orcamento de instrucoes reclamava. Contar instrucoes
    // DENTRO da janela distingue "laco de 2 instrucoes" de "codigo que so
    // passa por ali", que e' o caso comum.
    if (addr - g_spin_lo < kSpinWin) {
        ++g_spin_count;
        if (g_spin_count == 20000u) {
            std::printf("        [spin] %012llx: 20000 instrucoes na janela "
                        "%012llx..%012llx sem sair do poll\n",
                        (unsigned long long)addr, (unsigned long long)g_spin_lo,
                        (unsigned long long)(g_spin_lo + kSpinWin));
            g_spun_at = static_cast<uint32_t>(addr & ~1ull);
            uc_emu_stop(uc);
            return;
        }
    } else {
        g_spin_lo = addr & ~0xFFu;
        g_spin_count = 0;
    }
    if (--g_insn_budget == 0) {
        std::printf("        [pc] ORCAMENTO ESGOTADO em %012llx\n",
                    (unsigned long long)addr);
        g_spun_at = static_cast<uint32_t>(addr & ~1ull);
        uc_emu_stop(uc);
    }
}

uint32_t rd32(const std::vector<uint8_t>& d, size_t off) {
    uint32_t v;
    std::memcpy(&v, d.data() + off, 4);
    return v;
}

uint64_t file_off(uint32_t vaddr) {
    return static_cast<uint64_t>(vaddr) - kSeg11Vaddr + 0x00076000u;
}

struct Seg {
    uint32_t vaddr, memsz, filesz, offset;
};

bool load_segments(const std::vector<uint8_t>& img, std::vector<Seg>* out,
                   std::string* why) {
    if (img.size() < 52 || std::memcmp(img.data(), "\x7f" "ELF", 4) != 0) {
        *why = "nao e' ELF32";
        return false;
    }
    const uint32_t phoff = rd32(img, 0x1C);
    const uint16_t phentsize = static_cast<uint16_t>(img[0x2A] | (img[0x2B] << 8));
    const uint16_t phnum = static_cast<uint16_t>(img[0x2C] | (img[0x2D] << 8));
    if (phentsize != 32) {
        *why = "e_phentsize inesperado";
        return false;
    }
    for (uint16_t i = 0; i < phnum; i++) {
        const size_t o = phoff + static_cast<size_t>(i) * phentsize;
        if (o + 32 > img.size()) {
            *why = "program header fora do arquivo";
            return false;
        }
        if (rd32(img, o) != 1u) continue;  // PT_LOAD
        Seg s;
        s.offset = rd32(img, o + 4);
        s.vaddr  = rd32(img, o + 8);
        s.filesz = rd32(img, o + 16);
        s.memsz  = rd32(img, o + 20);
        if (static_cast<uint64_t>(s.offset) + s.filesz > img.size()) {
            *why = "segmento ultrapassa o arquivo";
            return false;
        }
        out->push_back(s);
    }
    if (out->empty()) {
        *why = "nenhum PT_LOAD";
        return false;
    }
    return true;
}

// Setor sintetico deterministico, com assinatura nos dois extremos para pegar
// off-by-one e buffer curto (o que o "tamanho certo" sozinho nao pegaria).
std::vector<uint8_t> make_sector(uint32_t n) {
    std::vector<uint8_t> s(kSectorLen);
    for (size_t i = 0; i < s.size(); ++i)
        s[i] = static_cast<uint8_t>((i * 31u + n * 7u + 11u) & 0xFFu);
    std::memcpy(s.data(), "ZEEBOSDC", 8);
    s[8] = static_cast<uint8_t>(n >> 8);
    s[9] = static_cast<uint8_t>(n);
    std::memcpy(s.data() + kSectorLen - 9, "SDCCEND", 7);
    s[kSectorLen - 2] = static_cast<uint8_t>(n >> 8);
    s[kSectorLen - 1] = static_cast<uint8_t>(n);
    return s;
}

// Monta o descritor de drive. `cmd` no indice, `arg` como argumento do comando.
void write_drive(uc_engine* uc, uint32_t cmd, uint32_t arg, uint8_t resp_type,
                 uint32_t multiblock, uint32_t blocklen) {
    uint8_t drv[0x80];
    std::memset(drv, 0, sizeof drv);
    auto put32 = [&](uint32_t off, uint32_t v) {
        drv[off + 0] = static_cast<uint8_t>(v);
        drv[off + 1] = static_cast<uint8_t>(v >> 8);
        drv[off + 2] = static_cast<uint8_t>(v >> 16);
        drv[off + 3] = static_cast<uint8_t>(v >> 24);
    };
    drv[kDrvDrvno] = 0;  // slot 0 do T1 -> 0xC1700000
    put32(kDrvCmd, cmd);
    put32(kDrvArg, arg);
    drv[kDrvRespType] = resp_type;
    put32(kDrvMulti, multiblock);
    put32(kDrvBlklen, blocklen);
    uc_mem_write(uc, kDriveStruct, drv, sizeof drv);
}

struct RunResult {
    bool returned = false;
    uint32_t final_pc = 0;
    int err = 0;
    uint64_t insns = 0;
};

RunResult call_fn(uc_engine* uc, uint32_t fn, uint32_t r0, uint32_t r1, uint32_t r2) {
    uint32_t sp = kStackTop - 0x400;
    uint32_t lr = kSentinel | 1u;
    uc_reg_write(uc, UC_ARM_REG_SP, &sp);
    uc_reg_write(uc, UC_ARM_REG_LR, &lr);
    uc_reg_write(uc, UC_ARM_REG_R0, &r0);
    uc_reg_write(uc, UC_ARM_REG_R1, &r1);
    uc_reg_write(uc, UC_ARM_REG_R2, &r2);
    g_hit_return = false;
    g_ring_pos = 0;
    g_page_n = 0;
    g_fn_n = 0;
    g_head_n = 0;
    g_n75aa = g_n42680 = g_n410fc = 0;
    std::memset(g_page_hits, 0, sizeof g_page_hits);
    std::memset(g_page_key, 0, sizeof g_page_key);
    g_insn_budget = 2000000;
    const uc_err err = uc_emu_start(uc, fn | 1u, kSentinel, 0, 0);
    RunResult r;
    r.err = static_cast<int>(err);
    uc_reg_read(uc, UC_ARM_REG_PC, &r.final_pc);
    // O `until` do Unicorn para no sentinela ANTES do hook de codigo rodar (a
    // pagina do sentinela nao esta' mapeada), entao o retorno e' conferido pelo
    // PC final em vez do flag do hook.
    r.returned = (r.final_pc & ~1u) == kSentinel;
    uc_reg_read(uc, UC_ARM_REG_R0, &g_ret0);
    r.insns = g_insn_count;
    return r;
}

// Chamada com argumentos na PILHA. A read entry (FUN_10ec8dd2) le 7 words de
// argumentos: 4 em registradores e 3 (ou mais) na pilha, entao o call_fn de 3
// regs nao basta. Os argumentos de pilha comecam em sp_original (apos o
// prologue `push {r0..r7,lr}; sub sp,#0x24`, [sp+0x48] e' o primeiro deles).
RunResult call_fn_stack(uc_engine* uc, uint32_t fn, const uint32_t* regs, size_t nregs,
                        const uint32_t* stack, size_t nstack) {
    uint32_t sp = kStackTop - 0x800;
    uc_mem_write(uc, sp, stack, nstack * 4);
    uint32_t lr = kSentinel | 1u;
    uc_reg_write(uc, UC_ARM_REG_SP, &sp);
    uc_reg_write(uc, UC_ARM_REG_LR, &lr);
    uc_reg_write(uc, UC_ARM_REG_R0, &regs[0]);
    uc_reg_write(uc, UC_ARM_REG_R1, &regs[1]);
    uc_reg_write(uc, UC_ARM_REG_R2, &regs[2]);
    if (nregs > 3) uc_reg_write(uc, UC_ARM_REG_R3, &regs[3]);
    if (nregs > 4) uc_reg_write(uc, UC_ARM_REG_R4, &regs[4]);
    g_hit_return = false;
    g_ring_pos = g_page_n = g_fn_n = g_head_n = 0;
    g_reach_issue = 0;
    g_pio_calls = 0;
    g_pio_len = 0;
    g_spin_lo = 0;
    g_spin_count = 0;
    g_insn_budget = 4000000;
    const uc_err err = uc_emu_start(uc, fn | 1u, kSentinel, 0, 0);
    RunResult r;
    r.err = static_cast<int>(err);
    uc_reg_read(uc, UC_ARM_REG_PC, &r.final_pc);
    r.returned = (r.final_pc & ~1u) == kSentinel;
    uc_reg_read(uc, UC_ARM_REG_R0, &g_ret0);
    r.insns = g_insn_count;
    return r;
}

// Popula a instancia ESTATICA do driver em kInstBase. Ver o comentario das
// constantes: nao e' ponteiro de runtime, e' BSS mapeada, entao o probe escreve
// nela direto em vez de simular alocacao.
void populate_instance(uc_engine* uc, uint32_t driveno) {
    const uint32_t block = kInstBase + driveno * kInstStride;
    std::vector<uint8_t> blk(kInstStride, 0);
    blk[kInstSlotOfs] = 0;  // um unico slot SD neste build
    blk[kInstSubOfs + kInstDrvnoOfs] = static_cast<uint8_t>(driveno & 0xFF);
    blk[kInstSubOfs + kInstDrvnoOfs + 1] = static_cast<uint8_t>((driveno >> 8) & 0xFF);
    uc_mem_write(uc, block, blk.data(), blk.size());
}

}  // namespace

int main(int argc, char** argv) {
    const char* path = (argc >= 2) ? argv[1] : "../../nand/1.1.2_APPS.bin";
    g_trace_pc = std::getenv("ZEEBO_SDCC_PROBE_TRACE") != nullptr;

    std::FILE* f = std::fopen(path, "rb");
    if (!f) {
        std::printf("SKIP (exit 77): firmware APPS ausente: %s\n", path);
        return 77;
    }
    std::fseek(f, 0, SEEK_END);
    const long fsz = std::ftell(f);
    std::fseek(f, 0, SEEK_SET);
    if (fsz <= 0) {
        std::fclose(f);
        std::printf("SKIP (exit 77): firmware APPS ilegivel: %s\n", path);
        return 77;
    }
    std::vector<uint8_t> img(static_cast<size_t>(fsz));
    const size_t got = std::fread(img.data(), 1, img.size(), f);
    std::fclose(f);
    if (got != img.size()) {
        std::printf("SKIP (exit 77): leitura parcial de %s\n", path);
        return 77;
    }
    std::printf("[test-sdcc-probe] APPS %s (%zu bytes)\n", path, img.size());

    std::vector<Seg> segs;
    std::string why;
    if (!load_segments(img, &segs, &why)) {
        std::printf("  RED   [RED:probe-elf] %s\n", why.c_str());
        return 1;
    }
    bool have_seg11 = false;
    for (const Seg& s : segs)
        if (s.vaddr == kSeg11Vaddr) have_seg11 = true;
    fn_bitmap_build(img);
    ck(have_seg11, "probe-elf", "%zu segmentos PT_LOAD; codigo+dados em %08x", segs.size(),
       kSeg11Vaddr);
    if (!have_seg11) return 1;

    // --- a tabela de ponteiros que o driver usa, conferida antes de rodar ---
    const uint32_t t1_base = rd32(img, file_off(kGlobalT1));
    ck(t1_base == kExpectT1Base, "probe-t1", "global %08x -> %08x (esperado %08x)",
       kGlobalT1, t1_base, kExpectT1Base);
    if (t1_base != kExpectT1Base) return 1;

    bool t1_ok = true;
    std::string t1_why;
    struct Want {
        uint32_t field, reg;
        const char* name;
    };
    const Want wants[] = {
        {kT1FieldCmdArg, kRegCmdArg, "cmdarg"}, {kT1FieldCmdReg, kRegCmdReg, "cmdreg"},
        {kT1FieldStatus, kRegStatus, "status"}, {kT1FieldRcvd, kRegRcvd, "rcvd"},
        {kT1FieldFifo, kRegFifo, "fifo"},
    };
    for (int slot = 0; slot < 4 && t1_ok; slot++) {
        const size_t b = file_off(kExpectT1Base + static_cast<uint32_t>(slot) * kT1Stride);
        const uint32_t base = rd32(img, b + kT1FieldBase);
        if (base != kSlotBase[slot]) {
            t1_ok = false;
            t1_why = "base do slot" + std::to_string(slot);
            break;
        }
        for (const Want& w : wants) {
            const uint32_t got = rd32(img, b + w.field);
            if (got != base + w.reg) {
                t1_ok = false;
                t1_why = "slot" + std::to_string(slot) + " campo +" +
                         std::to_string(w.field) + " (" + w.name + ") = " +
                         [&] {
                             char buf[16];
                             std::snprintf(buf, sizeof buf, "%08x", got);
                             return std::string(buf);
                         }() + ", esperado base+" + [&] {
                             char buf[8];
                             std::snprintf(buf, sizeof buf, "%02x", w.reg);
                             return std::string(buf);
                         }();
                break;
            }
        }
    }
    ck(t1_ok, "probe-t1", "os 4 slots da tabela T1 apontam base+offset como esperado%s",
       t1_ok ? "" : (": " + t1_why).c_str());

    // --- maquina ---
    uc_engine* uc = nullptr;
    if (uc_open(UC_ARCH_ARM, UC_MODE_THUMB, &uc) != UC_ERR_OK) {
        std::printf("  RED   [RED:probe-uc] uc_open falhou\n");
        return 1;
    }
    auto map_range = [&](uint32_t lo, uint32_t size) {
        return uc_mem_map(uc, lo & ~0xFFFu, (size + 0xFFFu) & ~0xFFFu, UC_PROT_ALL) ==
               UC_ERR_OK;
    };
    bool ok = true;
    for (const Seg& s : segs) {
        if (s.memsz == 0) continue;
        if (!map_range(s.vaddr, s.memsz)) ok = false;
        if (s.filesz) uc_mem_write(uc, s.vaddr, img.data() + s.offset, s.filesz);
    }
    if (!ok) {
        std::printf("  RED   [RED:probe-map] falha ao mapar um segmento\n");
        return 1;
    }
    // kDescBlock e kXferPool entram aqui: eu os escrevia sem mapeia-los, e o
    // uc_mem_write falhava EM SILENCIO — o stub de cartao ficava sem descritor
    // e a leitura morria num "read unmapped" que eu levei um tempo para
    // localizar, porque o emulador so' diz "nao mapeado", nunca onde.
    ok = map_range(kSdccLo, kSdccHi - kSdccLo) && map_range(kStackLo, kStackTop - kStackLo) &&
         map_range(kDriveStruct, 0x1000) && map_range(kDestBuf, 0x1000) &&
         map_range(kDescBlock, 0x1000) && map_range(kXferPool, 0x1000);
    if (!ok) {
        std::printf("  RED   [RED:probe-map] falha ao mapar janela SDCC / pilha / scratch\n");
        return 1;
    }
    ck(true, "probe-map", "segmentos + janela SDCC %08x..%08x + pilha + scratch mapeados",
       kSdccLo, kSdccHi);

    // --- chamadas externas servidas no host -------------------------------
    // Interceptadas, NAO patcheadas: nenhum byte do firmware e' alterado. O
    // hook de codigo reconhece o endereco, executa o equivalente e volta.
    // O log mostra os bytes originais de cada um, para que uma leitura errada
    // de endereca apareca em vez de passar em silencio.
    struct {
        uint32_t at;
        const char* nome;
    } servicos[] = {
        {kSvcMemset, "memset"},   {kSvcMalloc, "malloc"}, {kSvcCalloc, "calloc"},
        {kSvcHelperA, "helperA"}, {kSvcHelperB, "helperB"}, {kSvcCycleA, "ciclo_a"},
        {kSvcCycleB, "ciclo_b"}, {kSvcDelay, "delay"},
        {kSvcLock, "lock"}, {kSvcUnlock, "unlock"},
    };
    for (auto& sv : servicos) {
        uint32_t before = 0;
        if (uc_mem_read(uc, sv.at, &before, 4) != UC_ERR_OK) {
            std::printf("  RED   [RED:probe-svc] %s em %08x ilegivel\n", sv.nome, sv.at);
            return 1;
        }
        std::printf("        [svc] %-8s @%08x  (bytes originais %08x)\n", sv.nome, sv.at,
                    before);
    }
    ck(true, "probe-svc", "%zu chamadas externas interceptadas (nenhum byte alterado)",
       sizeof servicos / sizeof servicos[0]);

    // --- hooks (begin/end sao ENDERECOS ABSOLUTOS, nao tamanho) --------------
    uc_hook h_w, h_r, h_c;
    uc_hook_add(uc, &h_w, UC_HOOK_MEM_WRITE, (void*)on_mem_write, nullptr, kSdccLo, kSdccHi);
    uc_hook h_sw;
    uc_hook_add(uc, &h_sw, UC_HOOK_MEM_WRITE, (void*)on_stack_write, nullptr, kStackLo,
                kStackTop - kStackLo);
    uc_hook h_fault;
    uc_hook_add(uc, &h_fault, UC_HOOK_MEM_READ_UNMAPPED | UC_HOOK_MEM_WRITE_UNMAPPED |
                               UC_HOOK_MEM_FETCH_UNMAPPED,
                (void*)on_unmapped, nullptr, 1, 0);
    uc_hook_add(uc, &h_r, UC_HOOK_MEM_READ, (void*)on_mem_read, nullptr, kSdccLo, kSdccHi);
    uc_hook_add(uc, &h_c, UC_HOOK_CODE, (void*)on_code, nullptr, 0, ~0ULL);

    std::printf("== E0: emissao de comando (CMD13, resposta curta, sem dados)\n");
    {
        g_card = Card{};
        write_drive(uc, kCmd13, 0xDEADBEEFu, /*resp_type=*/1, /*multiblock=*/0, kSectorLen);

        // Controle mutacional: STATUS persistente faz o drain do firmware girar
        // ate o orcamento estourar. Prova que o guard de timeout e' real.
        // A mascara do poll (0x018007FF) cobre bits 0..10, 23, 24 — o bit tem de
        // cair nessa faixa (bit 11 = 0x800 NAO serve).
#ifdef ZEEBO_SDCC_PROBE_MUTANT_STATUS_BUSY
        g_card.base_status = 0x00000001u;
#endif

        const RunResult r = call_fn(uc, kFunIssue, kDriveStruct, 0, 0);
        ck(r.returned, "probe-return",
           "FUN_10ec7c1e devolveu ao sentinela apos %" PRIu64 " instr (pc=%08x err=%s)",
           r.insns, r.final_pc, uc_strerror(static_cast<uc_err>(r.err)));

        const uint32_t exp_cmd = kBitGo | kBitResp | kCmd13;  // 0x44D
        bool saw_status = false, saw_arg = false, saw_cmd = false;
        for (const Access& a : g_card.reads)
            if ((a.addr & 0xFF) == kRegStatus) saw_status = true;
        for (const Access& a : g_card.writes) {
            if ((a.addr & 0xFF) == kRegCmdArg && a.value == 0xDEADBEEFu) saw_arg = true;
#ifdef ZEEBO_SDCC_PROBE_MUTANT_DROP_GO
            if ((a.addr & 0xFF) == kRegCmdReg && a.value == (exp_cmd & ~kBitGo)) saw_cmd = true;
#else
            if ((a.addr & 0xFF) == kRegCmdReg && a.value == exp_cmd) saw_cmd = true;
#endif
        }
        std::printf("        [E0] escritas:");
        for (const Access& a : g_card.writes) std::printf(" %08x<=%08x", a.addr, a.value);
        std::printf("\n");
        ck(saw_status, "probe-cmd", "STATUS foi lido (poll antes do comando)");
        ck(saw_arg, "probe-cmd", "arg 0xdeadbeef escrito no CMDARG");
#ifdef ZEEBO_SDCC_PROBE_MUTANT_DROP_GO
        ck(saw_cmd, "probe-cmd", "CMDREG escrito (mutante: sem o bit GO)");
#else
        ck(saw_cmd, "probe-cmd", "CMDREG escrito com 0x%03x (GO|resp|CMD13)", exp_cmd);
#endif
    }

    std::printf("== E1: leitura de bloco PIO (CMD17 + 512 bytes byte-exatos)\n");
    {
        g_card = Card{};
        constexpr uint32_t kSectorNo = 0x2Au;
        // A comparacao e' sempre contra o setor PRISTINO: o que o stub entrega
        // e' `g_card.sector`, que o mutante pode deturpar. Comparar contra ele
        // proprio faria o mutante passar por construcao.
        const std::vector<uint8_t> expected = make_sector(kSectorNo);
        g_card.sector = expected;
#ifdef ZEEBO_SDCC_PROBE_MUTANT_FIFO_SWAP
        for (size_t i = 0; i + 1 < g_card.sector.size(); i += 2)
            std::swap(g_card.sector[i], g_card.sector[i + 1]);
#endif
        write_drive(uc, kCmd17, kSectorNo, /*resp_type=*/1, /*multiblock=*/0, kSectorLen);

        const RunResult r1 = call_fn(uc, kFunIssue, kDriveStruct, 0, 0);
        ck(r1.returned, "probe-read", "CMD17 emitido (%" PRIu64 " instr, err=%s)", r1.insns,
           uc_strerror(static_cast<uc_err>(r1.err)));
        const uint32_t exp_cmd = kBitGo | kBitResp | kBitData | kCmd17;  // 0x1451
        ck(g_card.last_cmdreg == exp_cmd, "probe-read",
           "CMDREG = 0x%03x (GO|resp|data|CMD17)", g_card.last_cmdreg);
        ck(g_card.last_cmdarg == kSectorNo, "probe-read", "CMDARG = %u (setor %u)",
           g_card.last_cmdarg, kSectorNo);
        ck(g_card.data_armed, "probe-read", "stub armou a fase de dados ao ver o bit DATA");

        uc_mem_write(uc, kDestBuf, std::string(kSectorLen, '\0').data(), kSectorLen);
        const RunResult r2 = call_fn(uc, kFunPioRead, /*drvno=*/0, kDestBuf, kSectorLen);
        ck(r2.returned, "probe-read", "FUN_10ec889c devolveu (%" PRIu64 " instr, err=%s)",
           r2.insns, uc_strerror(static_cast<uc_err>(r2.err)));
        ck(g_card.fifo_dwords == kSectorLen / 4, "probe-read",
           "FIFO consumiu %u dwords (esperado %u)", g_card.fifo_dwords, kSectorLen / 4);
        ck(!g_card.fifo_overrun, "probe-read", "FIFO nunca passou do fim do setor");

        std::vector<uint8_t> got(kSectorLen);
        uc_mem_read(uc, kDestBuf, got.data(), kSectorLen);
        const bool exact = got == expected;
        ck(exact, "probe-data", "os 512 bytes chegaram byte-exatos");
        if (!exact) {
            size_t first = 0;
            while (first < kSectorLen && got[first] == expected[first]) ++first;
            std::printf("        [E1] primeiro byte divergente em %zu: got=%02x want=%02x\n",
                        first, got[first], expected[first]);
            std::printf("        [E1] inicio lido: ");
            for (size_t i = 0; i < 12 && i < kSectorLen; ++i)
                std::printf("%02x ", got[i]);
            std::printf("\n");
        }
    }

    std::printf("== E2: identificacao do cartao (sdcc_start @%08x)\n", kFunSdccStart);
    {
        g_card = Card{};
        std::vector<uint8_t> drv2(0x100, 0);
        auto put16 = [&](size_t off, uint16_t v) {
            drv2[off] = static_cast<uint8_t>(v);
            drv2[off + 1] = static_cast<uint8_t>(v >> 8);
        };
        put16(kDrv2Rca, 0);
        drv2[kDrv2Mode] = 0;
        drv2[kDrv2State] = 0;
        drv2[kDrv2Aux + 0x1c] = 0;
        uc_mem_write(uc, kDriveStruct, drv2.data(), drv2.size());
        populate_instance(uc, 0);
        std::printf("        [E2] instancia ESTATICA populada em %08x (%u B por driveno)\n",
                    kInstBase, kInstStride);

        const RunResult r = call_fn(uc, kFunSdccStart, kDriveStruct, 0, 0);
        // r0 no retorno de sdcc_start e' o codigo de resultado: 0 = identificacao
        // ok, 9 = card-state diferente de 4 (0x10ec8848), 0xd = CMD7 falhou
        // (0x10ec7a6). O gate usa isso alem de olhar a sequencia.
        uint32_t ret = 0;
        uc_reg_read(uc, UC_ARM_REG_R0, &ret);
        std::printf("        [E2] %" PRIu64 " instr, pc=%08x, r0=%u, %zu escritas na janela SDCC\n",
                    r.insns, r.final_pc, ret, g_card.writes.size());
        std::printf("        [E2] comandos emitidos:");
        for (uint32_t c : g_card.cmds) std::printf(" CMD%u", c);
        std::printf("\n");
        {
            // Onde exatamente sdcc_start parou: o PC de saida diz qual ramo.
            std::printf("        [E2] ultimo PC antes do sentinela: ");
            for (size_t i = 0; i < g_head_n; ++i) { }
            // reconstroi a cauda do ring para achar o retorno
            const size_t n = g_ring_pos < kRingN ? g_ring_pos : kRingN;
            for (size_t i = 0; i < n; ++i) {
                const uint64_t pc = g_ring[(g_ring_pos - n + i) % kRingN];
                if (pc >= 0x10ec8744u && pc < 0x10ec8900u)
                    std::printf(" %08x", (uint32_t)pc);
            }
            std::printf("\n");
        }
        head_dump("primeiros PCs");
        ring_dump("ultimos PCs");
        page_dump("blocos mais quentes", 4);
        fn_dump("funcoes mais chamadas", 6);

        auto has = [&](uint32_t c) {
            for (uint32_t x : g_card.cmds)
                if (x == c) return true;
            return false;
        };

        // --- Gate da Fase 0.3 ------------------------------------------------
        // "Achou o escritor" NAO e' sucesso. O sucesso e' a sequencia de
        // identificacao ter AVANCADO, e ela e' medida aqui. O bit 6 de STATUS
        // ("comando concluido") e' o que destrava: sem ele o driver gira no poll
        // de 0x10ec7bb6 ate o bound de 1<<15 e emite so CMD7.
        ck(r.returned, "sdcc-start", "sdcc_start devolveu ao sentinela (%" PRIu64 " instr)",
           r.insns);
        // O retorno e' a prova mais forte: 0 = identificacao ok. 9 seria
        // card-state != 4, 0xd seria CMD7 recusado. Um gate so' de "emitiu CMD7"
        // passaria com o driver devolvendo erro.
        ck(g_ret0 == 0, "sdcc-start",
           "sdcc_start devolveu 0 (identificacao ok), nao %u", g_ret0);
        ck(has(0x07u), "sdcc-start", "CMD7 emitido (selecionar o cartao)");
        ck(has(0x10u), "sdcc-start", "CMD16 emitido (bloco de 512)");
        ck(has(0x0Du), "sdcc-start", "CMD13 emitido (estado do cartao)");
        // O CMD13 tem de devolver card-state 4 (tran). O driver le
        // (RSP0 >> 9) & 0xF; se o stub devolver outra coisa, ele recusa.
        ck((((g_rsp0_read >> 9) & 0xFu) == 4u), "sdcc-start",
           "o firmware leu card-state 4 (tran) no RSP0 do CMD13 (RSP0=%08x), "
           "que e' o que 0x10ec8844 exige", g_rsp0_read);
        // A prova de que o gate nao e' vacuo: um budget de instrucoes que o
        // laco de poll estouraria. O passo travado gastava 430501.
        ck(r.insns < 20000, "sdcc-start",
           "a sequencia nao entrou no poll de 1<<15 (%" PRIu64 " instr < 20000)", r.insns);
    }

    // ---------------------------------------------------------------- E3
    // A READ ENTRY — ACHADA POR DATAFLOW. E ela esta' BLOQUEADA por mais um
    // nivel. Registro honesto, sem gate.
    //
    // Criterio aceito aqui: so aceitei alvo com chamadores. Corrigindo o meu
    // buscador de BL (usava o par de bits >>15 em vez de >>14, e o mapeamento
    // arquivo<->vaddr sem o BASE_OFF), a busca deu:
    //
    //   PIO read  0x10ec889c  <- 1 chamador: 0x10ec8eda
    //   wrapper   0x10ec885c  <- 1 chamador: 0x10ec8f0a
    //
    // Os dois estao na MESMA funcao, cujo prologue e' 0x10ec8dd2. Essa e' a
    // read entry: escolhe o data path por um bit de modo (PIO 0x10ec889c vs
    // 0x10ec8960 em 0x10ec8eea), trata CMD18/CMD25 multiblock (0x10ec8efa) e
    // fecha com o wrapper de 13 dwords.
    //
    // O layout do descritor vem de 0x10ec8da4, que monta um com a MESMA forma:
    // [0]=setor, [4]=comando, [8]=setor<<16, [0xc]=resp_type, [0x20]=flags.
    std::printf("== E3: a read entry (FUN_10ec8dd2) le um setor de verdade\n");
    {

        g_card = Card{};
        const std::vector<uint8_t> expected = make_sector(0x37u);
        // modo: bit0 = 0 (issue direto), bit1 = 1 (data path PIO, 0x10ec889c)
        const uint32_t kModePio = 2;

        // Descritor de 13 dwords, layout TODO pelo dataflow de 0x10ec7c1e:
        //   [0] ldrsh -> DRIVENO   (0x10ec7c1e: `ldrsh r0,[r6,r3]` com r3=0)
        //   [4] o comando          (0x10ec7c6e compara contra 0x11/0x12/...)
        //   [8] o argumento        (0x10ec8da4 grava `sub[4] << 16` aqui)
        //   [0xc] resp_type         (0x10ec7c50: 0 -> sem resposta)
        // Eu punha o SETOR em [0]; o firmware leu 55 como DRIVENO e o registro
        // T1 saiu em 0x6c*55, fora de qualquer mapa.
        uint32_t desc[13];
        std::memset(desc, 0, sizeof desc);
        desc[0] = 0;  // [0] driveno
#ifdef ZEEBO_SDCC_PROBE_MUTANT_NO_DATA
        desc[1] = 0x08u;  // [4] CMD8: resposta curta, SEM fase de dados
#else
        desc[1] = kCmd17;  // [4] READ_SINGLE_BLOCK
#endif
        desc[2] = 0x37u << 16;  // [8] setor << 16
        desc[3] = 1;            // [0xc] resp_type curto
        uc_mem_write(uc, kDescBlock, desc, sizeof desc);
        {
            const uint32_t sector16 = 0x37u;
            uc_mem_write(uc, kInstBase + kInstSubOfs + 4u, &sector16, 2);
        }

        // Pool de transferencia exigido por 0x10ec7d40: registros de 0x6c, o
        // mesmo formato do T1. Montado aqui.
        for (uint32_t slot = 0; slot < 4; ++slot) {
            uint32_t rec[0x6c / 4];
            std::memset(rec, 0, sizeof rec);
            const uint32_t base = kSlotBase[slot];
            rec[kT1FieldBase / 4] = base;
            rec[kT1FieldCmdArg / 4] = base + kRegCmdArg;
            rec[kT1FieldCmdReg / 4] = base + kRegCmdReg;
            rec[kT1FieldStatus / 4] = base + kRegStatus;
            rec[kT1FieldRcvd / 4] = base + kRegRcvd;
            rec[kT1FieldFifo / 4] = base + kRegFifo;
            uc_mem_write(uc, kXferPool + slot * kT1Stride, rec, sizeof rec);
        }
        // Portoes medidos de 0x10ec7d40:
        //   sub+0x80 -> pool; sub+0x74 (0x10ec7db2) "presente";
        //   sub+0xb4 (0x10ec7db4, e NAO o registro do pool) e sub+0x68 (contagem)
        uc_mem_write(uc, kInstBase + kInstSubOfs + 0x80u, &kXferPool, 4);
        const uint32_t kOne = 1;
        uc_mem_write(uc, kInstBase + kInstSubOfs + 0x74u, &kOne, 4);
        uc_mem_write(uc, kInstBase + kInstSubOfs + 0xB4u, &kOne, 4);
#ifndef ZEEBO_SDCC_PROBE_MUTANT_NO_COUNT
        uc_mem_write(uc, kInstBase + kInstSubOfs + 0x68u, &kOne, 4);
#endif

        // O block size entra em `muls r6, contagem, [sp+0x10]` dentro de
        // 0x10ec7d40. Este slot e' lido e nunca escrito pela funcao. Ja errei a
        // aritmetica do frame duas vezes (o push de 9 palavras = 0x24, e o sp
        // do hook ser o de ANTES do push), entao em vez de calcular eu semeio
        // valores DIFERENTES em varios candidatos: o firmware usa um deles, e o
        // valor que aparecer em r6 diz qual.
        {
            const uint32_t sp = kStackTop - 0x800;
            const uint32_t bs = kSectorLen;
            const uint32_t m1 = 0x5A5A0000u | kSectorLen;
            const uint32_t m2 = 0x0BAD0000u | kSectorLen;
            uc_mem_write(uc, sp - 0x60, &bs, 4);
            uc_mem_write(uc, sp - 0x5Cu, &m1, 4);
            uc_mem_write(uc, sp - 0x70u, &m2, 4);
            std::printf("        [E3] block size semeado: sp-0x60=%u  sp-0x5c=%#x  "
                        "sp-0x70=%#x\n", bs, m1, m2);
        }

        // A ASSINATURA, medida pelo alinhamento dos slots empilhados. O frame da
        // read entry e' 0x48 (push de 9 palavras = 0x24, mais sub #0x24), e
        // 0x48-0x24 = 0x24, entao [sp+0x28] cai sobre o slot do r1 empilhado e
        // [sp+0x30] sobre o do r3. As "variaveis locais nunca escritas" que me
        // bloquearam por duas etapas ERAM os argumentos, lidos do home slot.
        const uint32_t regs[4] = {kInstBase, kDescBlock, kModePio, kDestBuf};

        RunResult r{};
        uint32_t best_cmds = 0, best_reach = 0, best_insns = 0, best_len = 0;
        uint32_t best_r0 = 0xFFFFFFFFu;
        bool best_returned = false;
        for (int rot = 0; rot < 3; ++rot) {
            // st[0] = BLOCK SIZE, e nao o descritor. Rastreado por dataflow: o
            // hook de escrita mostra que [sp+0x10] dentro de 0x10ec7d40 e' o
            // r2 EMPILHADO, e o byte count e' `muls r6, contagem, r2`. A read
            // entry passa r7 (= [sp+0x48] = st[0]) em r2 (0x10ec8dfa: mov r2,r7).
            // Eu punha ai o endereco do descritor, e o firmware multiplicava
            // 1 setor x 0x20020000 bytes. O descritor e' o r1, em registrador.
            uint32_t st[8] = {0, 0, 0, 0, 0, 0, 0, 0};
#ifdef ZEEBO_SDCC_PROBE_MUTANT_BAD_LEN
            st[0] = kDescBlock;  // MUTANTE: o block size errado (o valor que eu
                                 // usava antes de rastrear o r2 empilhado)
#else
            st[0] = kSectorLen;  // o block size, em r2 via 0x10ec8dfa
#endif
            st[1 + rot] = kDescBlock;    // o resto: onde o descritor e' lido?
            g_card = Card{};
            g_card.sector = expected;
#ifdef ZEEBO_SDCC_PROBE_MUTANT_FIFO_SWAP
            // DENTRO do laco: o laco faz `g_card = Card{}` e reassina o sector a
            // cada rotacao, entao um deturpador posto antes seria desfeito — e
            // foi assim que este gate ficou vacuamente verde na 1a tentativa.
            for (size_t i = 0; i + 1 < g_card.sector.size(); i += 2)
                std::swap(g_card.sector[i], g_card.sector[i + 1]);
#endif
            g_cmd_log.clear();
            g_trace_cmds = true;
            g_cur_rot = rot;
            g_trace_stack = (rot == 0);
            r = call_fn_stack(uc, kFunReadEntry, regs, 4, st, 8);
            g_trace_cmds = false;
            std::printf("        [E3] rot=%d: %" PRIu64 " instr, r0=%u, pc=%08x, "
                        "cmds=%zu, emissor=%u, PIO len=%u\n", rot, r.insns, g_ret0,
                        r.final_pc, g_cmd_log.size(), g_reach_issue, g_pio_len);
            for (size_t i = 0; i < g_cmd_log.size() && i < 4; ++i)
                std::printf("              CMDREG[%zu] = 0x%03x (cmd 0x%02x)\n", i,
                            g_cmd_log[i], g_cmd_log[i] & 0x3F);
            if (g_reach_issue) {
                best_cmds = std::max(best_cmds, static_cast<uint32_t>(g_cmd_log.size()));
                best_reach = std::max(best_reach, g_reach_issue);
                best_insns = std::max(best_insns, static_cast<uint32_t>(r.insns));
                best_len = g_pio_len;
                best_r0 = g_ret0;
                best_returned = r.returned;
                break;
            }
        }

        // GATE: a read entry alcança o EMISSOR de comando. Antes de popular
        // sub[0x74], sub[0xb4] e sub[0x68] ela devolvia 1 sem emitir nada, e
        // este check ficava vermelho — e' o que impede o gate de ser vacuamente
        // verde. O mutante NO_COUNT reprova nele.
        ck(best_reach > 0, "sdcc-read2",
           "a read entry do firmware alcancou o emissor de comando 0x10ec7ca0 "
           "(%u vezes)", best_reach);

        // GATE: ela emite CMD17 COM a fase de dados. O bit nao vem do stub — sai
        // da tabela do encoder (0x10ec7c6e) — entao o mutante NO_DATA tem de
        // reprovar aqui.
        bool saw_data_cmd = false;
        for (uint32_t c : g_cmd_log)
            if (c == (kBitGo | kBitResp | kBitData | kCmd17)) saw_data_cmd = true;
        ck(saw_data_cmd, "sdcc-read3",
           "a read entry emitiu CMDREG=0x%03x (GO|resp|DATA|CMD17) pelo caminho do "
           "firmware", kBitGo | kBitResp | kBitData | kCmd17);

        // E o payload: os 512 bytes do setor no buffer de destino, byte a byte,
        // com os 128 dwords consumidos do FIFO pelo PIO read do firmware. A
        // comparacao e' contra o setor PRISTINO, nunca contra g_card.sector.
        std::vector<uint8_t> got(kSectorLen, 0);
        uc_mem_read(uc, kDestBuf, got.data(), kSectorLen);
        const bool payload_exact = got == expected;
        if (!payload_exact) {
            size_t i = 0;
            while (i < kSectorLen && got[i] == expected[i]) ++i;
            std::printf("        [E3] payload diverge em %zu: got=%02x want=%02x\n", i,
                        got[i], expected[i]);
        }

        // GATES DE PAYLOAD — agora que a transferencia TERMINA.
        //
        // Eles foram deliberately impressos, e nao cobrados, enquanto o byte
        // count valia 0x20020000: o firmware pedia 0x20010000 bytes, o orcamento
        // estourava, e mesmo assim os 512 bytes corretos chegavam — ou seja, um
        // gate aqui ficaria VERDE sobre uma leitura parcial de meio gigabyte. Com
        // o comprimento certo (512, rastreado por dataflow ate o r2 empilhado) e
        // a chamada terminando no sentinela, eles passam a ser gates de verdade.
        ck(g_card.data_armed, "sdcc-read3", "o stub armou a fase de dados ao ver o bit DATA");
        ck(g_card.fifo_dwords == kSectorLen / 4, "sdcc-read3",
           "o PIO read consumiu %u dwords do FIFO (esperado %u)", g_card.fifo_dwords,
           kSectorLen / 4);
        ck(!g_card.fifo_overrun, "sdcc-read3", "o FIFO nunca passou do fim do setor");
        ck(payload_exact, "sdcc-read3",
           "os 512 bytes do setor chegaram byte-exatos no buffer de destino pela "
           "read entry do firmware");
        // O comprimento: e' o que separa "leu 512" de "leu meio gigabyte e parou".
        // O mutante BAD_LEN volta ao valor errado e tem de reprovar aqui.
        ck(best_len == kSectorLen, "sdcc-read3",
           "o PIO read foi chamado com %u bytes (esperado %u)", best_len, kSectorLen);
        // E o termino: sem este, um gate de payload passaria com a leitura
        // truncada pelo orcamento.
        ck(best_returned, "sdcc-read3",
           "a read entry TERMINOU (voltou ao sentinela) em %" PRIu64 " instrucoes",
           best_insns);
        ck(best_insns < 1000000u, "sdcc-read3",
           "a transferencia terminou sem estourar o orcamento (%" PRIu64 " instr)",
           best_insns);
        // E o codigo de retorno da read entry, que e' o veredito do driver.
        ck(best_r0 == 0, "sdcc-read3",
           "a read entry devolveu 0 (leitura ok), nao %u", best_r0);
        if (!payload_exact) {
            size_t i = 0;
            while (i < kSectorLen && got[i] == expected[i]) ++i;
            std::printf("        [E3] payload diverge em %zu: got=%02x want=%02x\n", i,
                        got[i], expected[i]);
        }
    }

    // ---------------------------------------------------------------- E4
    // SEND_CSD: a identificacao de verdade do cartao (o CID/CSD), que o
    // sdcc_start NAO faz — ele so' faz CMD7/CMD16/CMD13.
    std::printf("== E4: SEND_CSD (CMD9) pelo caminho do firmware\n");
    {
        g_card = Card{};
        g_card.csd[0] = 0x400e0032u;  // CSD v2, SCC, 512-byte sectors
        g_card.csd[1] = 0x5a26f3fbu;
        g_card.csd[2] = 0xffe8e90bu;
        g_card.csd[3] = 0x92404059u;
        populate_instance(uc, 0);
        // 0x10ec8648 exige que 0x10ec7e94 (SEND_STATUS) devolva 3 — estado
        // standby, onde CMD9 e' legal pela spec. Medido: `cmp r0,#3 ; beq`.
#ifdef ZEEBO_SDCC_PROBE_MUTANT_CSD_STATE
        g_card.card_status = 0x00000800u;  // MUTANTE: estado 4, onde CMD9 e' ilegal
#else
        g_card.card_status = 0x00000600u;  // (>>9)&0xF == 3 = standby
#endif

        // Argumento: [0] = driveno (u16), [4] = o valor que vai para desc[8].
        uint32_t arg[2] = {0, 0};
        uc_mem_write(uc, kDriveStruct, arg, sizeof arg);

        g_cmd_log.clear();
        g_card.cmds.clear();
        g_trace_cmds = true;
        g_rsp0_read = 0xDEADBEEFu;  // zera para o gate: o RSP0 lido tem de ser o CSD
        const RunResult r = call_fn(uc, kFunSendCsd, kDriveStruct, 0, 0);
        g_trace_cmds = false;
        std::printf("        [E4] %" PRIu64 " instr, r0=%u, pc=%08x, cmds=%zu\n", r.insns,
                    g_ret0, r.final_pc, g_cmd_log.size());
        for (size_t i = 0; i < g_cmd_log.size(); ++i)
            std::printf("              CMDREG[%zu] = 0x%03x (cmd 0x%02x)\n", i,
                        g_cmd_log[i], g_cmd_log[i] & 0x3F);
        for (size_t i = 0; i < g_card.cmds.size(); ++i)
            std::printf("              cmd[%zu] = 0x%02x\n", i, g_card.cmds[i]);

        bool saw_csd = false;
        for (uint32_t c : g_cmd_log)
            if ((c & 0x3Fu) == 0x09u) saw_csd = true;
        ck(saw_csd, "sdcc-csd", "a firmware emitiu CMD9 (SEND_CSD) pelo caminho do driver");
        ck(g_card.long_rsp_served, "sdcc-csd", "o stub serviu a resposta de 136 bits");
        ck(g_card.long_rsp_cmd == 0x09u, "sdcc-csd", "a resposta longa foi para o CMD9 (CSD), nao CID");
        // E que o firmware CONSUMIU o CSD: o RSP0 que ele leu tem de ser o
        // primeiro dword do CSD que o stub serviu. Sem este check, o gate
        // passaria so' porque o stub escreveu nos registradores.
        std::printf("        [E4] RSP0 lido pelo firmware = %08x (csd[0]=%08x)\n",
                    g_rsp0_read, g_card.csd[0]);
        ck(g_rsp0_read == g_card.csd[0], "sdcc-csd",
           "o firmware leu o CSD do cartao no RSP0 (%08x)", g_card.csd[0]);
        ck(r.returned && g_ret0 == 0, "sdcc-csd",
           "SEND_CSD devolveu 0 (ok) em %" PRIu64 " instr", r.insns);
    }

    // ---------------------------------------------------------------- E5
    // SEND_OP_COND (CMD2) + SEND_REL_ADDR (CMD3): a identificacao completa.
    std::printf("== E5: CMD2 + CMD3 pelo caminho do firmware\n");
    {
        g_card = Card{};
        g_card.cid[0] = 0x03534432u;   // identificacao de cartao, nao capturada
        g_card.cid[1] = 0x58324c80u;  // de hardware — ver o comentario no
        g_card.cid[2] = 0x00096e28u;  // struct Card
        g_card.cid[3] = 0x2f7a1b04u;
        g_card.rca = 0x00001234u;
        g_card.card_status = 0;       // CMD2 e' legal no estado idle
        populate_instance(uc, 0);

        // ptr: [0] driveno (u16), [2] tipo (6 = SD, 2 = MMC), [4] RCA de saida,
        // [0x5c]/[0x60] CID/CSD.
        std::vector<uint8_t> arg(0x80, 0);
        arg[0] = 0; arg[1] = 0;       // driveno 0
        arg[2] = 6;                   // tipo SD
        uc_mem_write(uc, kDriveStruct, arg.data(), arg.size());

        g_cmd_log.clear();
        g_card.cmds.clear();
        g_trace_cmds = true;
        g_rsp0_read = 0xDEADBEEFu;
        const RunResult r = call_fn(uc, kFunSendOpCond, kDriveStruct, 0, 0);
        g_trace_cmds = false;
        std::printf("        [E5] %" PRIu64 " instr, r0=%u, pc=%08x\n", r.insns, g_ret0,
                    r.final_pc);
        for (size_t i = 0; i < g_cmd_log.size(); ++i)
            std::printf("              CMDREG[%zu] = 0x%03x (cmd 0x%02x)\n", i,
                        g_cmd_log[i], g_cmd_log[i] & 0x3F);
        for (size_t i = 0; i < g_card.cmds.size(); ++i)
            std::printf("              cmd[%zu] = 0x%02x\n", i, g_card.cmds[i]);

        bool saw_op_cond = false, saw_rel_addr = false;
        for (uint32_t c : g_cmd_log) {
            const uint32_t k = c & 0x3Fu;
            if (k == 0x02u) saw_op_cond = true;
            if (k == 0x03u) saw_rel_addr = true;
        }
        ck(saw_op_cond, "sdcc-opcond", "o firmware emitiu CMD2 (SEND_OP_COND)");
        ck(saw_rel_addr, "sdcc-opcond", "e CMD3 (SEND_REL_ADDR) em seguida");
        // (o check "RSP0 lido == cid[0]" foi REMOVIDO: numa resposta de 136 bits
        // o firmware le rsp[0] e rsp[1] em uma ordem que o meu hook de leitura
        // nao representa, e o gate "o estado depende do CID" abaixo cobre o
        // mesmo fato sem depender do layout.)

        // A RCA de saida: 0x10ec7d00 devolve `RSP0 >> 16` e 0x10ec8508 guarda
        // em [r4+4]. Conferir no buffer do guest, e nao num log meu.
        // GATE INDEPENDENTE DE LAYOUT. Eu nao sei em que ordem de bytes o
        // driver grava o CID no seu estado, e descobrir isso seria chute. O que
        // posso afirmar sem chute: se o CID servido mudar, o estado gravado pelo
        // driver TEM de mudar. Entao rodo duas vezes com CIDs diferentes e
        // comparo — se nao mudar, o gate so' estaria medindo o meu stub.
        //
        // (Um detalhe que a leitura dio: o CMD3 com resp_type=2 devolve 2, o
        // COMPRIMENTO de R2, e nao a RCA — 0x10ec7d28 salta por cima do
        // `lsrs r4,r0,#0x10`. Minha expectativa de "o driver guarda a RCA em
        // ptr+4" era falsa.)
        std::vector<uint8_t> state1(0x80, 0);
        uc_mem_read(uc, kDriveStruct, state1.data(), state1.size());
        const std::vector<uint8_t> before = state1;

        // segunda execucao: mesmo caminho, CID completamente diferente
        g_card.cid[0] = 0xAA55AA55u;
        g_card.cid[1] = 0x13571357u;
        g_card.cid[2] = 0x24682468u;
        g_card.cid[3] = 0xFFFFFFFFu;
        std::vector<uint8_t> arg2(0x80, 0);
        arg2[0] = 0; arg2[1] = 0; arg2[2] = 6;
        uc_mem_write(uc, kDriveStruct, arg2.data(), arg2.size());
        g_card.cmds.clear();
        (void)call_fn(uc, kFunSendOpCond, kDriveStruct, 0, 0);
        std::vector<uint8_t> state2(0x80, 0);
        uc_mem_read(uc, kDriveStruct, state2.data(), state2.size());

        size_t diff = 0;
        size_t first_diff = 0;
        for (size_t i = 0; i < state1.size(); ++i)
            if (state1[i] != state2[i]) { if (!diff) first_diff = i; ++diff; }
        std::printf("        [E5] dois CIDs diferentes -> %zu bytes do estado do "
                    "driver mudaram (primeiro em +%zu)\n", diff, first_diff);
        ck(diff > 0, "sdcc-opcond",
           "o estado do driver depende do CID servido (%zu bytes mudaram)", diff);

        ck(g_card.long_rsp_cmd == 0x02u, "sdcc-opcond",
           "a resposta de 136 bits foi servida ao CMD2 (o CID), nao ao CSD");
        ck(r.returned && g_ret0 == 0, "sdcc-opcond",
           "SEND_OP_COND devolveu 0 (ok) em %" PRIu64 " instr", r.insns);
        (void)before;
    }

    uc_close(uc);

    if (g_red == 0) {
        std::printf("[test-sdcc-probe] PASS — identificacao completa: CMD7/16/13, CMD2+CMD3 (CID), "
                    "CMD9 (CSD), e um setor lido byte-exato pela read entry.\n");
        std::printf("        NAO E' AFIRMADO: a montagem OEMFS/hfat — a proxima "
                    "camada, e o que levaria um LFN hostil ate o strcpy. Ver "
                    "notes/SDCC_FIRMWARE_MAP.md §8.\n");
        return 0;
    }
    std::printf("[test-sdcc-probe] FAIL (%d RED)\n", g_red);
    return 1;
}
