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
constexpr uint32_t kFunIssue     = 0x10ec7c1eu;  // emissor de comando
constexpr uint32_t kFunPioRead   = 0x10ec889cu;  // leitura PIO
constexpr uint32_t kVeneerA      = 0x11166e50u;  // medidor de ciclo (ARM veneer)
constexpr uint32_t kVeneerB      = 0x11166e70u;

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

constexpr uint32_t kCmd13 = 0x0Du;  // SEND_STATUS: resposta curta, sem dado
constexpr uint32_t kCmd17 = 0x11u;  // READ_SINGLE_BLOCK: com dados

constexpr uint32_t kDriveStruct = 0x20000000u;
constexpr uint32_t kDestBuf     = 0x20010000u;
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
uint64_t g_insn_budget = 0;

uint32_t status_value() {
    uint32_t s = g_card.base_status;
    if (g_card.data_armed && g_card.fifo_pos < g_card.sector.size())
        s |= kStatusRxAvail;
    return s;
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
        case kRegCmdReg:
            g_card.last_cmdreg = v;
            // So arma a fase de dados DEPOIS do comando: antes disso, o bit 10
            // esta' dentro de kCmdPollMask e o drain de comando nunca sairia.
            if ((v & kBitGo) && (v & kBitData)) {
                g_card.data_armed = true;
                g_card.fifo_pos = 0;
            }
            break;
        default:
            break;
    }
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

void on_code(uc_engine* uc, uint64_t addr, size_t, void*) {
    if (g_trace_pc && g_insn_count < 400) {
        std::printf("        [pc] %012llx\n", (unsigned long long)addr);
    }
    g_insn_count++;
    if ((addr & ~1u) == kSentinel) {
        g_hit_return = true;
        uc_emu_stop(uc);
        return;
    }
    if (--g_insn_budget == 0) {
        std::printf("        [pc] ORCAMENTO ESGOTADO em %012llx\n",
                    (unsigned long long)addr);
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
    g_insn_budget = 2000000;
    const uc_err err = uc_emu_start(uc, fn | 1u, kSentinel, 0, 0);
    RunResult r;
    r.err = static_cast<int>(err);
    uc_reg_read(uc, UC_ARM_REG_PC, &r.final_pc);
    // O `until` do Unicorn para no sentinela ANTES do hook de codigo rodar (a
    // pagina do sentinela nao esta' mapeada), entao o retorno e' conferido pelo
    // PC final em vez do flag do hook.
    r.returned = (r.final_pc & ~1u) == kSentinel;
    r.insns = g_insn_count;
    return r;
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
    ok = map_range(kSdccLo, kSdccHi - kSdccLo) && map_range(kStackLo, kStackTop - kStackLo) &&
         map_range(kDriveStruct, 0x1000) && map_range(kDestBuf, 0x1000);
    if (!ok) {
        std::printf("  RED   [RED:probe-map] falha ao mapar janela SDCC / pilha / scratch\n");
        return 1;
    }
    ck(true, "probe-map", "segmentos + janela SDCC %08x..%08x + pilha + scratch mapeados",
       kSdccLo, kSdccHi);

    // --- os dois veneers de medidor de ciclo nao estao identificados ---------
    // Medem tempo e nao afetam os registradores do SDCC. Os bytes originais sao
    // impressos: se a interpretacao do blx estiver errada, o log mostra.
    struct {
        uint32_t at;
        const char* name;
    } veneers[] = {{kVeneerA, "ciclo_a"}, {kVeneerB, "ciclo_b"}};
    for (auto& v : veneers) {
        uint32_t before = 0;
        if (uc_mem_read(uc, v.at, &before, 4) != UC_ERR_OK) {
            std::printf("  RED   [RED:probe-veneer] %s em %08x ilegivel\n", v.name, v.at);
            return 1;
        }
        const uint32_t stub_mov = 0xe3a00000u;  // mov r0, #0
        const uint32_t stub_bx = 0xe12fff1eu;   // bx lr
        uc_mem_write(uc, v.at, &stub_mov, 4);
        uc_mem_write(uc, v.at + 4, &stub_bx, 4);
        std::printf("        [veneer] %s @%08x: %08x -> mov r0,#0; bx lr\n", v.name, v.at,
                    before);
    }
    ck(true, "probe-veneer", "veneers de medidor de ciclo substituidos (ARM-mode)");

    // --- hooks (begin/end sao ENDERECOS ABSOLUTOS, nao tamanho) --------------
    uc_hook h_w, h_r, h_c;
    uc_hook_add(uc, &h_w, UC_HOOK_MEM_WRITE, (void*)on_mem_write, nullptr, kSdccLo, kSdccHi);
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

    uc_close(uc);

    if (g_red == 0) {
        std::printf("[test-sdcc-probe] PASS — comando emitido e bloco lido byte-exato "
                    "contra o stub.\n");
        return 0;
    }
    std::printf("[test-sdcc-probe] FAIL (%d RED)\n", g_red);
    return 1;
}
