// test_zwheel_parsers_lle.cpp — Bancada LLE (Unicorn ARM) para o módulo real da
// Z-Wheel (tectoy.mod, App 274755, Class ID 0x01070798):
//   1. Executa o stub BREW v1 (+0x00 -> +0x40 -> +0x150 -> +0x200) e AEEMod_Load
//      real sob Unicorn ARM, instanciando IModule via AEEStaticMod_New (+0x117c).
//   2. Executa QXModelSerialize (file_off +0x48658 / Ghidra 0x58658) sobre o blob
//      de fábrica stage_top_model.qxm (10992 B) encostado no fim de uma página
//      seguida de guard page UC_PROT_NONE: prova 0 page faults, montagem do array
//      em blob+0x2A4 e os 4 materiais em blob+0x2B4 (+0x44 cada).
//   3. Prova empiricamente em LLE o que estava marcado como "Não provado" em
//      docs/robustez-parsers-assets-zwheel.md:
//        (a) Mutando material_count (blob+0x04 / file+0x7C) para 0x2000 contra
//            guard page UC_PROT_NONE, captura a instrução ARM exata (file_off
//            +0x48918: str r4, [r0, r5, lsl #2]) escrevendo no primeiro endereço
//            fora do buffer (blob + 10992).
//        (b) Em heap contíguo (simulando objeto BREW adjacente com vtable logo após
//            o blob de 10992 B), prova que o laço sobrescreve a vptr adjacente com
//            um ponteiro interno crescente do próprio blob.
//   4. Audita em LLE os dois parsers irmãos inéditos do pacote 274755:
//        (c) QXAnimation (file_off +0x44368 / Ghidra 0x54368): stage_top_anim.qxa
//            (840 B de blob) passa limpo com guard page, e mutar o count em
//            blob+0x24 dispara write OOB determinístico na guard page.
//        (d) QXTexture (file_off +0x4e768 / Ghidra 0x5e768): stage_roof_light_m.qxt
//            (128x128) passa limpo com guard page, e declarar dimensões 512x512 num
//            arquivo truncado faz o memmove ler além do fim da alocação (read OOB
//            capturado na guard page!).
//
// Se tectoy.mod ou os assets de 274755 não existirem nesta máquina (clean clone),
// retorna 77 (SKIP honesto, nunca falso PASS).
//
// Controles mutacionais (Makefile):
//   - ZEEBO_ZWHEEL_MUTANT_WEAK_GUARD=1   (mapeia guard page como RW em vez de NONE)
//     -> RED:qxm-oob-guard / RED:qxt-oob-read
//   - ZEEBO_ZWHEEL_MUTANT_NO_RELOC_PFX=1 (omite cópia/prefixo [code_base-4])
//     -> RED:aeemod-load

#include <unicorn/unicorn.h>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <string>
#include <vector>

using u8  = uint8_t;
using u16 = uint16_t;
using u32 = uint32_t;

static int g_fails = 0;

static void check(bool ok, const char* tag, const char* msg) {
    if (!ok) {
        std::printf("RED:%s — %s\n", tag, msg);
        ++g_fails;
    } else {
        std::printf("OK:%s — %s\n", tag, msg);
    }
}

static bool read_file_bytes(const std::string& p, std::vector<u8>* out) {
    std::ifstream f(p, std::ios::binary);
    if (!f) return false;
    f.seekg(0, std::ios::end);
    const auto sz = f.tellg();
    if (sz <= 0) return false;
    f.seekg(0, std::ios::beg);
    out->resize(static_cast<size_t>(sz));
    return static_cast<bool>(f.read(reinterpret_cast<char*>(out->data()), sz));
}

static u32 rd32(const u8* p) {
    u32 v = 0;
    std::memcpy(&v, p, 4);
    return v;
}

static void wr16(u8* p, u16 v) { std::memcpy(p, &v, 2); }
static void wr32(u8* p, u32 v) { std::memcpy(p, &v, 4); }

struct FaultRecord {
    bool        hit  = false;
    uc_mem_type type = UC_MEM_READ;
    u32         addr = 0;
    u32         pc   = 0;
    int         size = 0;
    u32         val  = 0;
};

struct HarnessEnv {
    uc_engine*  uc        = nullptr;
    u32         mod_base  = 0x12000000u; // onde o arquivo tectoy.mod começa (+0x00)
    u32         code_base = 0x12000200u; // +0x200 = AEEMod_Load real (r6/sb apontam aqui)
    u32         heap_cur  = 0x30010000u;
    u32         heap_lim  = 0x30200000u;
    u32         dbg_calls = 0;
    FaultRecord fault;
};

static constexpr u32 SENTINEL_RET_VA     = 0x2fff0000u;
static constexpr u32 HELPER_TBL_VA       = 0x2f000000u;
static constexpr u32 HELPER_TRAMP_MEMMOV = 0x2f001000u;
static constexpr u32 HELPER_TRAMP_MEMSET = 0x2f001004u;
static constexpr u32 HELPER_TRAMP_MALLOC = 0x2f001008u;
static constexpr u32 HELPER_TRAMP_FREE   = 0x2f00100cu;
static constexpr u32 HELPER_TRAMP_DBG    = 0x2f001010u;
static constexpr u32 ISHELL_OBJ_VA       = 0x2f002000u;
static constexpr u32 ISHELL_VTBL_VA      = 0x2f002100u;
static constexpr u32 ISHELL_ADDREF_TRAMP = 0x2f001014u;

static void helper_code_hook(uc_engine* uc, uint64_t address, uint32_t, void* ud) {
    auto* env = static_cast<HarnessEnv*>(ud);
    const u32 pc = static_cast<u32>(address);
    u32 r0 = 0, r1 = 0, r2 = 0, lr = 0;
    uc_reg_read(uc, UC_ARM_REG_R0, &r0);
    uc_reg_read(uc, UC_ARM_REG_R1, &r1);
    uc_reg_read(uc, UC_ARM_REG_R2, &r2);
    uc_reg_read(uc, UC_ARM_REG_LR, &lr);

    if (pc == HELPER_TRAMP_MALLOC) {
        const u32 aligned = (r0 + 7u) & ~7u;
        u32 res = 0;
        if (env->heap_cur + aligned <= env->heap_lim) {
            res = env->heap_cur;
            env->heap_cur += aligned;
            std::vector<u8> zeros(aligned, 0);
            uc_mem_write(uc, res, zeros.data(), zeros.size());
        }
        uc_reg_write(uc, UC_ARM_REG_R0, &res);
        uc_reg_write(uc, UC_ARM_REG_PC, &lr);
    } else if (pc == HELPER_TRAMP_FREE) {
        u32 z = 0;
        uc_reg_write(uc, UC_ARM_REG_R0, &z);
        uc_reg_write(uc, UC_ARM_REG_PC, &lr);
    } else if (pc == HELPER_TRAMP_DBG) {
        env->dbg_calls++;
        u32 z = 0;
        uc_reg_write(uc, UC_ARM_REG_R0, &z);
        uc_reg_write(uc, UC_ARM_REG_PC, &lr);
    } else if (pc == HELPER_TRAMP_MEMMOV) {
        // memmove(dst=r0, src=r1, len=r2): lê byte a byte via uc_mem_read/write
        // mas para respeitar guard pages UC_PROT_NONE do Unicorn, copiamos com
        // loop ARM real! Portanto NÃO interceptamos memmove aqui — deixamos o
        // stub ARM real rodar para que o próprio Unicorn dispare UC_MEM_READ_PROT!
    } else if (pc == ISHELL_ADDREF_TRAMP) {
        u32 one = 1;
        uc_reg_write(uc, UC_ARM_REG_R0, &one);
        uc_reg_write(uc, UC_ARM_REG_PC, &lr);
    }
}

static bool mem_fault_hook(uc_engine* uc, uc_mem_type type, uint64_t address,
                           int size, int64_t value, void* ud) {
    auto* env = static_cast<HarnessEnv*>(ud);
    if (!env->fault.hit) {
        u32 pc = 0;
        uc_reg_read(uc, UC_ARM_REG_PC, &pc);
        env->fault.hit  = true;
        env->fault.type = type;
        env->fault.addr = static_cast<u32>(address);
        env->fault.pc   = pc;
        env->fault.size = size;
        env->fault.val  = static_cast<u32>(value);
    }
    return false; // aborta uc_emu_start imediatamente e honestamente
}

static bool init_harness(HarnessEnv* env, const std::vector<u8>& mod_bytes) {
    if (uc_open(UC_ARCH_ARM, UC_MODE_ARM, &env->uc) != UC_ERR_OK) return false;
    uc_engine* uc = env->uc;

    // 1. Mapeia região do módulo com página anterior p/ prefixo [mod_base - 8]
    uc_mem_map(uc, 0x11fff000u, 0x00100000u, UC_PROT_ALL);
    uc_mem_write(uc, env->mod_base, mod_bytes.data(), mod_bytes.size());

#if !ZEEBO_ZWHEEL_MUTANT_NO_RELOC_PFX
    // Prefixo BREW [mod_base - 8] = 0x10000, [mod_base - 4] = HELPER_TBL_VA.
    // O próprio stub BREW v1 em +0x168..+0x174 copia [mod_base-8,-4] para
    // [code_base-8,-4] (+0x1f8,+0x1fc) quando AEEMod_Load roda!
    u32 pfx_lo = 0x00010000u;
    u32 pfx_hi = HELPER_TBL_VA;
    uc_mem_write(uc, env->mod_base - 8u, &pfx_lo, 4);
    uc_mem_write(uc, env->mod_base - 4u, &pfx_hi, 4);
#endif

    // 2. Mapeia tabela AEEHelperFuncs + trampolins + rotina memmove/memset ARM genuína
    //    (para que leituras/escritas de memmove passem pela MMU/guard pages do Unicorn!)
    uc_mem_map(uc, HELPER_TBL_VA, 0x10000u, UC_PROT_ALL);
    uc_mem_map(uc, SENTINEL_RET_VA, 0x1000u, UC_PROT_ALL);
    // Stack & scratch & heap
    uc_mem_map(uc, 0x2e000000u, 0x00100000u, UC_PROT_ALL); // stack @ 0x2e0f0000
    uc_mem_map(uc, 0x30000000u, 0x00200000u, UC_PROT_ALL); // heap

    u32 bx_lr = 0xe12fff1eu;
    uc_mem_write(uc, HELPER_TRAMP_MALLOC, &bx_lr, 4);
    uc_mem_write(uc, HELPER_TRAMP_FREE,   &bx_lr, 4);
    uc_mem_write(uc, HELPER_TRAMP_DBG,    &bx_lr, 4);
    uc_mem_write(uc, ISHELL_ADDREF_TRAMP, &bx_lr, 4);

    // Rotina ARM real de memcpy/memmove byte-a-byte em 0x2f001100:
    //   mov ip, r0
    // loop:
    //   subs r2, r2, #1
    //   movlo r0, ip
    //   bxlo lr
    //   ldrb r3, [r1], #1
    //   strb r3, [ip], #1
    //   b loop
    const u32 arm_memmove_va = 0x2f001100u;
    const u32 arm_memmove[] = {
        0xe1a0c000u, // mov ip, r0
        0xe2522001u, // subs r2, r2, #1
        0x31a0000cu, // movlo r0, ip
        0x312fff1eu, // bxlo lr
        0xe4d13001u, // ldrb r3, [r1], #1
        0xe4cc3001u, // strb r3, [ip], #1
        0xeafffff9u, // b loop
    };
    uc_mem_write(uc, arm_memmove_va, arm_memmove, sizeof(arm_memmove));

    // Rotina ARM real de memset(dst=r0, val=r1, len=r2) em 0x2f001140:
    const u32 arm_memset_va = 0x2f001140u;
    const u32 arm_memset[] = {
        0xe1a0c000u, // mov ip, r0
        0xe2522001u, // subs r2, r2, #1
        0x31a0000cu, // movlo r0, ip
        0x312fff1eu, // bxlo lr
        0xe4cc1001u, // strb r1, [ip], #1
        0xeafffffau, // b loop
    };
    uc_mem_write(uc, arm_memset_va, arm_memset, sizeof(arm_memset));

    u32 fn_memmove = arm_memmove_va;
    u32 fn_memset  = arm_memset_va;
    u32 fn_malloc  = HELPER_TRAMP_MALLOC;
    u32 fn_free    = HELPER_TRAMP_FREE;
    u32 fn_dbg     = HELPER_TRAMP_DBG;
    uc_mem_write(uc, HELPER_TBL_VA + 0x00, &fn_memmove, 4);
    uc_mem_write(uc, HELPER_TBL_VA + 0x04, &fn_memset,  4);
    uc_mem_write(uc, HELPER_TBL_VA + 0x68, &fn_malloc,  4);
    uc_mem_write(uc, HELPER_TBL_VA + 0x6c, &fn_free,    4);
    uc_mem_write(uc, HELPER_TBL_VA + 0x9c, &fn_dbg,     4);

    // Objeto IShell mínimo (slot 0 = AddRef) p/ AEEMod_Load
    u32 vt = ISHELL_VTBL_VA;
    u32 addref = ISHELL_ADDREF_TRAMP;
    uc_mem_write(uc, ISHELL_OBJ_VA,  &vt,     4);
    uc_mem_write(uc, ISHELL_VTBL_VA, &addref, 4);

    uc_hook h_code, h_fault;
    uc_hook_add(uc, &h_code, UC_HOOK_CODE, reinterpret_cast<void*>(helper_code_hook),
                env, HELPER_TRAMP_MALLOC, ISHELL_ADDREF_TRAMP + 4u);
    uc_hook_add(uc, &h_fault,
                UC_HOOK_MEM_READ_UNMAPPED | UC_HOOK_MEM_WRITE_UNMAPPED |
                UC_HOOK_MEM_FETCH_UNMAPPED | UC_HOOK_MEM_READ_PROT |
                UC_HOOK_MEM_WRITE_PROT | UC_HOOK_MEM_FETCH_PROT,
                reinterpret_cast<void*>(mem_fault_hook), env, 1, 0);
    return true;
}

static uc_err call_arm(HarnessEnv* env, u32 entry_va, u32 r0, u32 r1, u32 r2, u32* out_r0) {
    env->fault = FaultRecord{};
    u32 sp = 0x2e0f0000u;
    u32 lr = SENTINEL_RET_VA;
    uc_reg_write(env->uc, UC_ARM_REG_SP, &sp);
    uc_reg_write(env->uc, UC_ARM_REG_LR, &lr);
    uc_reg_write(env->uc, UC_ARM_REG_R0, &r0);
    uc_reg_write(env->uc, UC_ARM_REG_R1, &r1);
    uc_reg_write(env->uc, UC_ARM_REG_R2, &r2);
    uc_err err = uc_emu_start(env->uc, entry_va, SENTINEL_RET_VA, 0, 2000000);
    if (out_r0) uc_reg_read(env->uc, UC_ARM_REG_R0, out_r0);
    return err;
}

int main() {
    const std::string mod_path = "/home/rafaelfrequiao/.Tuxality/Infuse/brew/mod/274755/tectoy.mod";
    const std::string asset_dir =
        "/home/rafaelfrequiao/.config/zeebx/cache/"
        "base-6da32f373dbddadb6c42131c9eb5d30816b7cc8690563b4d98fd3edfc60c0f0a/mod/274755";
    const std::string qxm_path = asset_dir + "/stage_top_model.qxm";
    const std::string qxa_path = asset_dir + "/stage_top_anim.qxa";
    const std::string qxt_path = asset_dir + "/stage_roof_light_m.qxt";

    std::vector<u8> mod_bytes, qxm_file, qxa_file, qxt_file;
    if (!read_file_bytes(mod_path, &mod_bytes) ||
        !read_file_bytes(qxm_path, &qxm_file) ||
        !read_file_bytes(qxa_path, &qxa_file) ||
        !read_file_bytes(qxt_path, &qxt_file)) {
        std::printf("SKIP: tectoy.mod ou assets 274755 ausentes nesta máquina (exit 77)\n");
        return 77;
    }

    HarnessEnv env;
    if (!init_harness(&env, mod_bytes)) {
        std::printf("RED:uc-init — falha ao inicializar Unicorn\n");
        return 1;
    }

    // -----------------------------------------------------------------------
    // 1. Execução real de AEEMod_Load (stub BREW +0x00 -> +0x200 -> +0x117c)
    // -----------------------------------------------------------------------
    {
        const u32 pp_mod_va = 0x2e010000u;
        u32 zero = 0;
        uc_mem_write(env.uc, pp_mod_va, &zero, 4);
        u32 r0_ret = 0xffffffffu;
        uc_err err = call_arm(&env, env.mod_base, ISHELL_OBJ_VA, 0u, pp_mod_va, &r0_ret);
        u32 p_imod = 0, copied_helper = 0;
        uc_mem_read(env.uc, pp_mod_va, &p_imod, 4);
        uc_mem_read(env.uc, env.code_base - 4u, &copied_helper, 4);

        const bool ok = (err == UC_ERR_OK) && !env.fault.hit &&
                        (r0_ret == 0u) && (p_imod != 0u) &&
                        (copied_helper == HELPER_TBL_VA);
        check(ok, "aeemod-load",
              "AEEMod_Load real de tectoy.mod reloca prefixo p/ code_base-4, aloca IModule e retorna SUCCESS (0)");
        if (!ok) {
            uc_close(env.uc);
            return 1;
        }
    }

    const int guard_prot =
#if ZEEBO_ZWHEEL_MUTANT_WEAK_GUARD
        UC_PROT_ALL;
#else
        UC_PROT_NONE;
#endif

    const u32 qxm_serialize_va = env.code_base + (0x58658u - 0x10200u); // file_off +0x48658
    const u32 qxa_serialize_va = env.code_base + (0x54368u - 0x10200u); // file_off +0x44368
    const u32 qxt_serialize_va = env.code_base + (0x5e768u - 0x10200u); // file_off +0x4e768

    // -----------------------------------------------------------------------
    // 2. QXModelSerialize (.qxm de fábrica = 10992 B) encostado em Guard Page!
    // -----------------------------------------------------------------------
    const u32 hdr0 = rd32(qxm_file.data() + 0x0c); // 0x6c
    const size_t qxm_blob_off = 0x0cu + hdr0;      // 0x78
    const std::vector<u8> qxm_blob(qxm_file.begin() + static_cast<std::ptrdiff_t>(qxm_blob_off),
                                   qxm_file.end()); // 10992 B (0x2af0)
    {
        // Coloca os 10992 bytes (0x2af0) terminando EXATAMENTE na fronteira da guard page:
        // Região RW: [0x40000000, 0x40003000) (12 KiB)
        // Guard NONE:[0x40003000, 0x40013000) (64 KiB)
        // Blob start: 0x40003000 - 0x2af0 = 0x40000510 (alinhado a 16 bytes!).
        const u32 rw_base    = 0x40000000u;
        const u32 guard_base = 0x40003000u;
        const u32 blob_va    = guard_base - static_cast<u32>(qxm_blob.size()); // 0x40000510
        uc_mem_map(env.uc, rw_base,    0x3000u,  UC_PROT_ALL);
        uc_mem_map(env.uc, guard_base, 0x10000u, UC_PROT_READ);
        uc_mem_protect(env.uc, guard_base, 0x10000u, guard_prot);
        uc_mem_write(env.uc, blob_va, qxm_blob.data(), qxm_blob.size());

        const u32 cursor_slot_va = 0x2e010100u;
        uc_mem_write(env.uc, cursor_slot_va, &blob_va, 4);

        u32 model_ptr = 0;
        uc_err err = call_arm(&env, qxm_serialize_va, cursor_slot_va, 0, 0, &model_ptr);

        u32 end_cursor = 0, mat_arr_va = 0, mat0 = 0, mat3 = 0;
        uc_mem_read(env.uc, cursor_slot_va, &end_cursor, 4);
        uc_mem_read(env.uc, blob_va + 0x0cu, &mat_arr_va, 4);
        uc_mem_read(env.uc, mat_arr_va + 0u,  &mat0, 4);
        uc_mem_read(env.uc, mat_arr_va + 12u, &mat3, 4);

        const bool ok = (err == UC_ERR_OK) && !env.fault.hit &&
                        (model_ptr != 0u) &&
                        (end_cursor == guard_base) &&
                        (mat_arr_va == blob_va + 0x2a4u) &&
                        (mat0 == blob_va + 0x2b4u) &&
                        (mat3 == blob_va + 0x2b4u + 3u * 0x44u);
        check(ok, "qxm-factory-exact",
              "stage_top_model.qxm (10992 B) deserializa com 0 faults, mat_array=blob+0x2A4, mat[0..3]=blob+0x2B4+i*0x44 e cursor final exato em blob+10992");

        // -------------------------------------------------------------------
        // 3a. Prova LLE do Write OOB em QXModelSerialize (count=0x0800 em +0x04)
        //     Array = blob+0x2A4; primeiro mat ptr escrito = mat_arr[0] OK, mas
        //     quando mat_arr[i] cruza guard_base (0x40003000), dispara WRITE_PROT!
        // -------------------------------------------------------------------
        std::vector<u8> evil_qxm = qxm_blob;
        wr16(evil_qxm.data() + 0x04, 0x0c00u); // 3072 materiais -> array de 12288 B (> 10992 B!)
        uc_mem_write(env.uc, blob_va, evil_qxm.data(), evil_qxm.size());
        uc_mem_write(env.uc, cursor_slot_va, &blob_va, 4);

        u32 r0_oob = 0;
        uc_err err_oob = call_arm(&env, qxm_serialize_va, cursor_slot_va, 0, 0, &r0_oob);
        const u32 expected_pc = env.code_base + (0x58918u - 0x10200u); // str r4, [r0, r5, lsl #2]
        const bool oob_caught =
            (err_oob != UC_ERR_OK) && env.fault.hit &&
            (env.fault.type == UC_MEM_WRITE_PROT) &&
            (env.fault.addr == guard_base) &&
            (env.fault.pc == expected_pc);
        check(oob_caught, "qxm-oob-guard",
              "QXModelSerialize com count ampliado dispara WRITE_PROT exato em blob+10992 na instrução +0x48918 (str r4,[r0,r5,lsl #2])");
    }

    // -----------------------------------------------------------------------
    // 3b. Prova LLE de Corrupção de Objeto Adjacente no Heap (vtable clobber)
    // -----------------------------------------------------------------------
    {
        const u32 heap_arena = 0x41000000u;
        uc_mem_map(env.uc, heap_arena, 0x20000u, UC_PROT_ALL);
        const u32 blob_va = heap_arena + 0x100u;
        const u32 adj_widget_va = blob_va + static_cast<u32>(qxm_blob.size()); // logo após os 10992 B
        const u32 orig_vptr = 0x11350000u; // vtable legítima simulada de IWidget adjacente
        uc_mem_write(env.uc, adj_widget_va, &orig_vptr, 4);

        // Para atingir adj_widget_va (offset 0x2af0 desde blob_va) a partir de mat_arr (blob+0x2a4):
        // distância = 0x2af0 - 0x2a4 = 0x284c = 2579 * 4 -> basta material_count = 2580!
        // E para que r4 (blob + 0x2a4 + count*4 + i*0x44) não seja 0 nem desalinhado, tudo é múltiplo de 4.
        std::vector<u8> adj_qxm = qxm_blob;
        wr16(adj_qxm.data() + 0x04, 2584u);
        uc_mem_write(env.uc, blob_va, adj_qxm.data(), adj_qxm.size());

        const u32 cursor_slot_va = 0x2e010104u;
        uc_mem_write(env.uc, cursor_slot_va, &blob_va, 4);
        u32 r0_adj = 0;
        call_arm(&env, qxm_serialize_va, cursor_slot_va, 0, 0, &r0_adj);

        u32 clobbered_vptr = 0;
        uc_mem_read(env.uc, adj_widget_va, &clobbered_vptr, 4);
        const u32 expected_injected_ptr =
            blob_va + 0x2a4u + 2584u * 4u + 2579u * 0x44u;
        check(clobbered_vptr != orig_vptr && clobbered_vptr == expected_injected_ptr,
              "qxm-heap-vptr-clobber",
              "Em heap contíguo, count=2584 sobrescreve deterministicamente a vptr do objeto adjacente em blob+10992");
    }

    // -----------------------------------------------------------------------
    // 4a. Auditoria LLE de QXAnimation (.qxa, file_off +0x44368 / Ghidra 0x54368)
    // -----------------------------------------------------------------------
    {
        const std::vector<u8> qxa_blob(qxa_file.begin() + 0x0c, qxa_file.end()); // 840 B (0x348)
        const u32 rw_base    = 0x42000000u;
        const u32 guard_base = 0x42001000u;
        const u32 blob_va    = guard_base - static_cast<u32>(qxa_blob.size()); // 0x42000cb8 (múltiplo de 4!)
        uc_mem_map(env.uc, rw_base,    0x1000u,  UC_PROT_ALL);
        uc_mem_map(env.uc, guard_base, 0x10000u, UC_PROT_READ);
        uc_mem_protect(env.uc, guard_base, 0x10000u, guard_prot);
        uc_mem_write(env.uc, blob_va, qxa_blob.data(), qxa_blob.size());

        const u32 cursor_slot_va = 0x2e010108u;
        uc_mem_write(env.uc, cursor_slot_va, &blob_va, 4);
        u32 anim_ptr = 0;
        uc_err err = call_arm(&env, qxa_serialize_va, cursor_slot_va, 0, 0, &anim_ptr);
        check(err == UC_ERR_OK && !env.fault.hit && anim_ptr == blob_va,
              "qxa-factory-exact",
              "stage_top_anim.qxa (840 B) deserializa limpo em QXAnimation (+0x44368) com guard page exata");

        // Mutando node/channel count em blob+0x24 para 1024 -> cursor salta p/ guard page
        // e FUN_00057358 escreve fora do buffer!
        std::vector<u8> evil_qxa = qxa_blob;
        wr32(evil_qxa.data() + 0x24, 1024u);
        uc_mem_write(env.uc, blob_va, evil_qxa.data(), evil_qxa.size());
        uc_mem_write(env.uc, cursor_slot_va, &blob_va, 4);
        u32 r0_qxa_oob = 0;
        uc_err err_oob = call_arm(&env, qxa_serialize_va, cursor_slot_va, 0, 0, &r0_qxa_oob);
        check(err_oob != UC_ERR_OK && env.fault.hit &&
              (env.fault.type == UC_MEM_READ_PROT || env.fault.type == UC_MEM_WRITE_PROT) &&
              env.fault.addr >= guard_base,
              "qxa-oob-guard",
              "QXAnimation (+0x44368) sem checagem de tamanho transborda para a guard page quando blob+0x24 é inflado");
    }

    // -----------------------------------------------------------------------
    // 4b. Auditoria LLE de QXTexture (.qxt, file_off +0x4e768 / Ghidra 0x5e768)
    //     Descoberta inédita: FUN_0005e768 calcula mipmap byte size a partir de
    //     width/height/format do arquivo (+0x00, +0x04, +0x08) via FUN_0005e47c,
    //     aloca `size` no heap e faz memmove(dst, blob+0x1c, size) SEM checar se o
    //     arquivo realmente contém `size` bytes -> Heap Over-Read clássico!
    // -----------------------------------------------------------------------
    {
        const std::vector<u8> qxt_blob(qxt_file.begin() + 0x0c, qxt_file.end()); // 65563 B
        const u32 rw_base    = 0x43000000u;
        const u32 guard_base = 0x43011000u; // 68 KiB
        const u32 aligned_sz = static_cast<u32>((qxt_blob.size() + 3u) & ~3u);
        const u32 blob_va    = guard_base - aligned_sz;
        uc_mem_map(env.uc, rw_base,    0x11000u, UC_PROT_ALL);
        uc_mem_map(env.uc, guard_base, 0x20000u, UC_PROT_READ);
        uc_mem_protect(env.uc, guard_base, 0x20000u, guard_prot);
        uc_mem_write(env.uc, blob_va, qxt_blob.data(), qxt_blob.size());

        const u32 cursor_slot_va = 0x2e01010cu;
        uc_mem_write(env.uc, cursor_slot_va, &blob_va, 4);
        u32 tex_obj = 0;
        uc_err err = call_arm(&env, qxt_serialize_va, cursor_slot_va, 0, 0, &tex_obj);
        u32 tex_pixels = 0;
        if (tex_obj) uc_mem_read(env.uc, tex_obj + 0x10u, &tex_pixels, 4);
        check(err == UC_ERR_OK && !env.fault.hit && tex_obj != 0u && tex_pixels != 0u,
              "qxt-factory-exact",
              "stage_roof_light_m.qxt (128x128) deserializa limpo em QXTexture (+0x4e768) com guard page");

        // Agora truncamos o buffer para apenas 64 bytes encostados na guard page, mas
        // mantemos width=128, height=128 (65536 B esperados) no cabeçalho do QXT:
        const u32 tiny_va = guard_base - 64u;
        uc_mem_write(env.uc, tiny_va, qxt_blob.data(), 64u);
        uc_mem_write(env.uc, cursor_slot_va, &tiny_va, 4);
        u32 r0_qxt_oob = 0;
        uc_err err_qxt_oob = call_arm(&env, qxt_serialize_va, cursor_slot_va, 0, 0, &r0_qxt_oob);
        check(err_qxt_oob != UC_ERR_OK && env.fault.hit &&
              env.fault.type == UC_MEM_READ_PROT &&
              env.fault.addr == guard_base,
              "qxt-oob-read",
              "QXTexture (+0x4e768) sofre Heap Over-Read determinístico em memmove ao ler textura truncada com dimensões 128x128");
    }

    uc_close(env.uc);
    if (g_fails != 0) {
        std::printf("FAIL: %d checagem(ns) vermelha(s)\n", g_fails);
        return 1;
    }
    std::printf("PASS: test_zwheel_parsers_lle (AEEMod_Load + QXM + QXA + QXT + Heap Clobber provados em LLE)\n");
    return 0;
}
