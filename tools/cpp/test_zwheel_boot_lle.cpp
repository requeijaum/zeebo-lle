// test_zwheel_boot_lle.cpp — Bancada LLE do BOOT da Z-Wheel (App 274755,
// CLSID 0x01070798) sobre o firmware 1.1.2_APPS.bin + tectoy.mod, sem nenhum
// mock de classe BREW que já exista em ROM.
//
// O que este teste executa de verdade (Unicorn ARM, sem HLE de widget/isql):
//   1. Mapeia os PT_LOAD de nand/1.1.2_APPS.bin e varre o diretório ConstFile
//      ROMFS (VA 0x11424b9c..0x11424e64, 24 B por descritor).
//   2. Executa o AEEMod_Load real de cada extensão XIP embutida
//      (forms, widgets, isql, icontrols, imenu, framewidget, qcsans_ttf, btfe) e lê
//      o ponteiro de IModule::CreateInstance em vtbl+8 de cada módulo.
//   3. Fornece apenas o que NÃO está no binário (o "shell" L4/BREW): IShell,
//      IDisplay, IFileMgr/IFile, IHeap, IFont, IBitmap, IEnv, ISignalCBFactory,
//      IAppHistory, IGL/IEGL e a tabela AEEHelperFuncs (MALLOC/FREE/REALLOC/
//      DBGPRINTF/GETUPTIMEMS/GETAPPINSTANCE/GET_ACTIVE_ISHELL). O timer de alta
//      resolução (0xc5400000) e os mutexes de kernel do OKL4 são fronteiras
//      explícitas: MMIO sintético e "cooperative single-thread".
//   4. Carrega tectoy.mod em 0x16000000 (prefixo BREW [mod-8,-4]), roda o
//      AEEMod_Load real, PrefsDB_Init (+0x530b4), IModule::CreateInstance
//      (0x01070798) e por fim HandleEvent(EVT_APP_START = 0).
//
// Portões (OK:/RED: no stdout):
//   romfs-constfile  178 descritores e os 7 stems XIP presentes
//   xip-modules      CreateInstance nativo de forms/widgets/isql/ttf == 0
//   vfs-title        tt_prefs.db / tectoy.cfg / uiconfig.xml abertos do título
//   prefsdb          PrefsDB_Init == 0 e pISQLMgr != 0 (isql.mod real)
//   applet-create    CreateInstance(0x01070798) == 0, pApplet != 0
//   events           o applet enviou AEEEvent 0x7b0a a si mesmo na criação
//   app-start        HandleEvent(EVT_APP_START) == 0
//
// Sem firmware ou sem o pacote do título (clean clone): exit 77 (SKIP honesto).
//
// Controles mutacionais (Makefile):
//   -DZEEBO_ZWHEEL_BOOT_MUTANT_SWAP_HEAP_FILEMGR=1
//     troca 0x01001002 (HEAP) por 0x01001003 (FILEMGR): isql.mod recebe IHeap
//     no lugar de IFileMgr -> RED:prefsdb.
//   -DZEEBO_ZWHEEL_BOOT_MUTANT_SEEK_RETURNS_OFFSET=1
//     IFile::Seek devolve o novo offset em vez de AEE_SUCCESS -> RED:prefsdb.
//   -DZEEBO_ZWHEEL_BOOT_MUTANT_NO_XIP_DELEGATION=1
//     IShell::CreateInstance só conhece os CLSIDs do harness e não delega aos
//     módulos XIP de ROM -> RED:applet-create (prova que mockar as classes de
//     ROM não é viável).

#include <unicorn/unicorn.h>
#include "font8x12.h"
#ifdef ZEEBO_HAVE_LIBPNG
#include <png.h>
#endif
#ifdef ZEEBO_HAVE_FREETYPE
#include <ft2build.h>
#include FT_FREETYPE_H
#endif

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <string>
#include <unordered_map>
#include <set>
#include <vector>

using u8  = uint8_t;
using u16 = uint16_t;
using u32 = uint32_t;

namespace fs = std::filesystem;

static int  g_fails   = 0;
static bool g_verbose = std::getenv("ZWHEEL_LLE_VERBOSE") != nullptr;

static void check(bool ok, const char* tag, const char* msg) {
    if (ok) {
        std::printf("OK:%s — %s\n", tag, msg);
    } else {
        std::printf("RED:%s — %s\n", tag, msg);
        ++g_fails;
    }
}

[[noreturn]] static void skip(const char* why) {
    std::printf("SKIP: %s\n", why);
    std::exit(77);
}

static bool read_file(const fs::path& p, std::vector<u8>* out) {
    std::ifstream f(p, std::ios::binary);
    if (!f) return false;
    f.seekg(0, std::ios::end);
    const std::streamoff sz = f.tellg();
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

// ---------------------------------------------------------------------------
// Endereços do firmware 1.1.2 (ver zeebo-wiki F4b / docs/plano_zwheel_lle.md)
// ---------------------------------------------------------------------------
static constexpr u32 CONSTFILE_DIR_START = 0x11424b9cu;
static constexpr u32 CONSTFILE_DIR_END   = 0x11424e64u;  // terminador NULL
static constexpr u32 CONSTFILE_EXPECTED  = 178u;
static constexpr u32 AEE_HELPER_TABLE_VA = 0x10a7440cu;

// AEEHelperFuncs: entradas usadas pelo código do applet/isql.
static constexpr u32 H_MALLOC_1          = 0x10d6f944u;
static constexpr u32 H_MALLOC_2          = 0x101c00f8u;
static constexpr u32 H_MALLOC_3          = 0x105d7f1cu;
static std::set<u32> g_cov;
static u32 g_cov_lo = 0, g_cov_hi = 0;
static constexpr u32 H_FREE_1            = 0x11155878u;
static constexpr u32 H_FREE_2            = 0x105d7e3cu;
static constexpr u32 H_REALLOC           = 0x10d6f988u;
static constexpr u32 H_DBGPRINTF         = 0x11155860u;
static constexpr u32 H_GETAPPINSTANCE    = 0x10989592u;
static constexpr u32 H_GET_ACTIVE_ISHELL = 0x10b9c634u;
static u32 g_stage_parent = 0;   // widget pai que recebe o HandlerDesc do palco (0x16013488)
static constexpr u32 H_GETUPTIMEMS_1     = 0x1130a3ecu;
static constexpr u32 H_GETUPTIMEMS_2     = 0x111554acu;
// Mutexes de kernel OKL4/Iguana: cooperative single-thread => no-op honesto.
static constexpr u32 K_MUTEX_1           = 0x11166e98u;
static constexpr u32 K_MUTEX_2           = 0x11166e50u;
static constexpr u32 K_MUTEX_3           = 0x1112fc08u;
static constexpr u32 K_DIAG_EVENT        = 0x10b40c92u;

// Objetos de plataforma (endereços do harness, não do firmware).
static constexpr u32 ISHELL_OBJ = 0x2f002000u, ISHELL_VT = 0x2f002100u;
static constexpr u32 IDISP_OBJ  = 0x2f002400u, IDISP_VT  = 0x2f002500u;
static constexpr u32 IFMGR_OBJ  = 0x2f002800u, IFMGR_VT  = 0x2f002900u;
static constexpr u32 IFONT_OBJ  = 0x2f002a00u, IFONT_VT  = 0x2f002b00u;
static constexpr u32 IENV_OBJ   = 0x2f002c00u, IENV_VT   = 0x2f002d00u;
static constexpr u32 IBMP_OBJ   = 0x2f002e00u, IBMP_VT   = 0x2f002f00u;
static constexpr u32 IHEAP_OBJ  = 0x2f003100u, IHEAP_VT  = 0x2f003300u;
static bool g_oem_polled = false;
static int g_oem_ndev_override = -1;   // ZWHEEL_LLE_OEM_POLL2: contagem de dispositivos do 2o disparo do monitor   // o monitor OEM ja foi disparado a mao
static u32 g_oem_cb = 0, g_oem_ctx = 0;   // monitor OEM (0x10D6DC90) e seu contexto
static u32 g_hid_cb = 0, g_hid_ctx = 0, g_hid_pending = 0, g_hid_cb2 = 0, g_hid_ctx2 = 0;   // 2o sinal: por dispositivo   // callback do sinal do HID (ZWHEEL_LLE_HID_EVENT)
static constexpr u32 ISCB_OBJ   = 0x2f003400u, ISCB_VT   = 0x2f003500u;
static constexpr u32 ISIG_OBJ   = 0x2f003600u, ISIG_VT   = 0x2f003700u;
static constexpr u32 IFILE_VT   = 0x2f003800u;
static constexpr u32 IGL_OBJ    = 0x2f003900u, IGL_VT    = 0x2f001a00u;
static constexpr u32 IEGL_OBJ   = 0x2f003b00u, IEGL_VT   = 0x2f001c00u;
static constexpr u32 IDEV_OBJ   = 0x2f007200u, IDEV_VT   = 0x2f007300u;   // dispositivo HID aberto pelo IHID (ZWHEEL_LLE_HID_EVENT)
static constexpr u32 IHID_OBJ   = 0x2f007000u, IHID_VT   = 0x2f007100u;   // IHID (0x0106C411): so rastreia
static constexpr u32 IMED_OBJ   = 0x2f004200u, IMED_VT   = 0x2f004300u;   // IMedia (audio): hardware, nao emulado
static constexpr u32 IIMG_OBJ   = 0x2f003f00u, IIMG_VT   = 0x2f004000u;   // IImage (GIF de abertura)
static constexpr u32 IHIST_OBJ  = 0x2f003d00u, IHIST_VT  = 0x2f003e00u;
static constexpr u32 APPCTX_OBJ = 0x2f003000u;
// Canvas do harness: buffer RGB565 real entregue ao applet como "bitmap do
// dispositivo". Se o applet pinta por escrita direta de memoria, os pixels
// aparecem aqui.
// O canvas NAO pode ficar em 0x2D000000: a pilha do guest ocupa 0x2C000000..0x2E100000 e uma
// recursao profunda do firmware escrevia sobre o framebuffer (parecia "pixels" sem ninguem pintar).
static constexpr u32 CANVAS     = 0x34000000u;
static constexpr u32 CANVAS_SIZE = 640u * 480u * 2u;
static constexpr u32 TRAMP_BASE = 0x2f010000u;
static constexpr u32 SENTINEL   = 0x2f00f000u;
// Pilha do guest: 32 MB, topo em STACK_TOP. SQlite/forms usam frames grandes e
// o shell reentra (SendEvent -> HandleEvent) durante a própria inicialização.
static constexpr u32 STACK_BASE = 0x2c000000u;
static constexpr u32 STACK_TOP  = 0x2e100000u;

static constexpr u32 MOD_BASE = 0x16000000u;  // tectoy.mod + 0x00 (stub BREW v1)
static constexpr u32 MOD_CODE = 0x16000200u;  // + 0x200 = AEEMod_Load real

// Famílias: trampolim = base(fam) + slot.
enum Fam : int {
    F_ISHELL = 0, F_IDISPLAY, F_IFILEMGR, F_IFONT, F_IENV, F_IBITMAP,
    F_ISCB, F_ISIG, F_IHEAP, F_IFILE, F_IHIST, F_IGL, F_IEGL,
    F_IIMG = 14, F_IMED = 15, F_IHID = 16, F_IDEV = 17   // base 14*64 = 896: logo depois de IGL/IEGL
};
static constexpr u32 kStride = 64u;
static constexpr u32 kGlSize = 96u;
static u32 fam_base(int fam) {
    if (fam == F_IGL)  return 11u * kStride;
    if (fam == F_IEGL) return 11u * kStride + kGlSize;
    return static_cast<u32>(fam) * kStride;
}
static u32 fam_vtbl(int fam) {
    switch (fam) {
        case F_ISHELL:  return ISHELL_VT;
        case F_IDISPLAY: return IDISP_VT;
        case F_IFILEMGR: return IFMGR_VT;
        case F_IFONT:   return IFONT_VT;
        case F_IENV:    return IENV_VT;
        case F_IBITMAP: return IBMP_VT;
        case F_ISCB:    return ISCB_VT;
        case F_ISIG:    return ISIG_VT;
        case F_IHEAP:   return IHEAP_VT;
        case F_IHIST:   return IHIST_VT;
        case F_IGL:     return IGL_VT;
        case F_IEGL:    return IEGL_VT;
        case F_IIMG:    return IIMG_VT;
        case F_IMED:    return IMED_VT;
        case F_IHID:    return IHID_VT;
        case F_IDEV:    return IDEV_VT;
        default:        return 0;
    }
}

// ---------------------------------------------------------------------------
struct RomfsEntry {
    std::string path;
    u32 path_va = 0, payload_sz = 0, prefix_sz = 0, total_sz = 0, data_va = 0;
};

struct ModuleSlot {
    std::string stem;
    u32 code_va  = 0;
    u32 p_module = 0;
    u32 ci_fn    = 0;   // IModule::CreateInstance (vtbl + 8)
};

struct Harness {
    uc_engine* uc = nullptr;

    std::vector<u8>        apps;
    std::vector<RomfsEntry> romfs;
    std::unordered_map<std::string, std::vector<u8>> vfs;  // chave minúscula
    std::vector<ModuleSlot> mods;

    u32 heap_cur = 0x30010000u;
    u32 heap_lim = 0x31f00000u;
    std::map<u32, u32> blk_size;                       // bloco -> tamanho alinhado (so com ZWHEEL_LLE_FREE_HEAP)
    std::set<u32> freed_now;                           // blocos que estao na lista livre agora (ZWHEEL_LLE_TRACE_UAF)
    std::map<u32, std::vector<u32>> free_blocks;       // tamanho alinhado -> blocos liberados
    u32 uptime   = 1000u;

    struct Handle { std::string key; size_t pos = 0; };
    std::map<u32, Handle> handles;
    int last_fmgr_err = 0;

    u32 p_applet = 0;
    u32 app_hevt = 0;

    struct Ev { u32 cls, evt, wp, dwp; };
    std::vector<Ev> events;

    struct Timer { u32 ms, pfn, puser; u32 due = 0; };
    std::vector<Timer> timers;

    struct Draw {
        int  slot = 0;              // índice de vtable em IDisplay
        u32  a1 = 0, a2 = 0, a3 = 0;
        u32  s0 = 0, s1 = 0;        // [sp], [sp+4]
        std::string text;           // decodificado de DrawText
    };
    std::vector<Draw> draws_log;
    std::vector<std::string> text_drawn;   // todo texto efetivamente desenhado

    // Sink de desenho: framebuffer RGB565 640x480 + recorte corrente.
    static constexpr int kFbW = 640;
    static constexpr int kFbH = 480;
    std::vector<u16> fb = std::vector<u16>(static_cast<size_t>(kFbW) * kFbH, 0);
    bool  clip_active = false;
    int   clip_x0 = 0, clip_y0 = 0, clip_x1 = kFbW, clip_y1 = kFbH;
    u32   text_rgb = 0x000000ffu;   // RGBVAL do texto (IDisplay::SetColor, tipo 1); padrao preto
    int   frames = 0;
    int   pixels_written = 0;

    // Observação de escritas no objeto do form (para descobrir quem o configura).
    u32 watch_lo = 0, watch_hi = 0;
    int watch_hits = 0;
    u32 rdwatch_lo = 0, rdwatch_hi = 0;   // leituras do descritor de superficie
    int rdwatch_hits = 0;
    std::map<int, u32> disp_slots;        // IDisplay: slot -> chamadas
    std::map<int, u32> bmp_slots;         // IBitmap: slot -> chamadas
    std::map<int, u32> font_slots;        // IFont: slot -> chamadas
    std::map<int, u32> shell_slots;       // IShell: slot -> chamadas
    int watch_limit = 40;
    int active_writes = 0;
    int icm_writes = 0;
    int fa3e_log = 0;
    int mod_rc_log = 0;
    std::vector<u32> form_vt_fns;  // entradas de codigo da vtable do RootForm
    std::vector<u32> form_vt_slots;
    int form_vt_hits = 0;
    std::vector<u32> mcp_vt_fns;   // idem para o ZEEBOMCP (objeto OEM)
    std::vector<u32> mcp_vt_slots;
    int mcp_vt_hits = 0;
    int trace16 = 0;
    int surface_ctor_log = 0;
    u32 tail[64] = {0};
    u32 tail_n = 0;
    u32 prev_pc = 0;
    int avf_log = 0;
    u32 img_pfn = 0, img_user = 0, img_obj = 0;
    struct BmpInfo { u32 w = 0, h = 0, data = 0; };
    std::map<u32, BmpInfo> bmps;   // IBitmap/IDIB criados por CreateCompatibleBitmap (ZWHEEL_LLE_NO_REAL_BMP=1 desliga)
    std::map<u32, std::vector<u8>> img_png;   // objeto IImage -> bytes PNG do recurso
    std::map<u32, std::pair<int, int>> img_dims;   // objeto IImage -> tamanho do PNG do .brf
    std::map<u32, std::string> img_paths;   // objeto IImage -> caminho pedido a LoadImage
    int spin_log = 0, spin_n = 0, list_n = 0, cw_n = 0, tx_n = 0;
    bool win_on = false;
    u32 win_prev = 0, win_n = 0;
    std::pair<u32, u32> win_log[20000];
    std::vector<std::pair<u32, u32>> resume_q;   // ISHELL_Resume: callbacks do proximo turno do laco
    u32 avf_prev = 0;
    int shell_slot_log = 0;
    int probe_depth = 0;           // aninhamento das sondas por modulo
    u32 probe_va = 0;              // faixa vigiada durante a sonda por modulo
    std::map<u32, int> probe_writes;   // offset -> quantas escritas
    std::map<u32, u32> clsid_calls;   // CLSID -> quantas vezes o applet pediu
    std::map<u32, u32> stub_classes;  // CLSID -> quantas vezes caiu no stub
    std::map<int, u32> unsupported_slots;  // (familia*64+slot) -> quantas vezes
    struct CiRec { u32 clsid, rc, obj, heap; };
    std::vector<CiRec> ci_log;        // sequencia de CreateInstance (para diff)
    std::vector<std::string> opened;      // fase corrente
    std::vector<std::string> opened_all;  // acumulado (todas as fases)
    std::vector<std::string> missed;
    int draws  = 0;
    int gl_calls = 0;
    std::map<u32, std::pair<int, u32>> gl_slot_hits, egl_slot_hits;   // slot -> {chamadas, primeiro lr}
    int unhandled_clsids = 0;
    // Histograma de chamadas de plataforma (verboso): família*100+slot -> contagem.
    std::map<u32, u32> call_hist;
    std::vector<u32> clsids_seen;
    struct Created { u32 clsid, obj, vt; std::string by; };
    std::vector<Created> created;   // objetos devolvidos por CreateInstance
};

// ---------------------------------------------------------------------------
// Mapa VA -> offset do arquivo (PT_LOAD do APPS)
// ---------------------------------------------------------------------------
struct Seg { u32 va, off, filesz, memsz; };
struct ElfMap {
    std::vector<Seg> segs;
    bool rd32(u32 va, u32* out) const {
        for (const auto& s : segs) {
            if (va >= s.va && va + 4 <= s.va + s.filesz) { *out = 0; return true; }
        }
        return false;
    }
};

static bool parse_elf(const std::vector<u8>& img, std::vector<Seg>* segs) {
    if (img.size() < 52 || std::memcmp(img.data(), "\x7f" "ELF", 4) != 0) return false;
    const u32 phoff = rd32(img.data() + 28);
    u16 phent = 0, phnum = 0;
    std::memcpy(&phent, img.data() + 42, 2);
    std::memcpy(&phnum, img.data() + 44, 2);
    for (u16 i = 0; i < phnum; ++i) {
        const u8* p = img.data() + phoff + static_cast<u32>(i) * phent;
        const u32 ptype  = rd32(p + 0);
        const u32 poff   = rd32(p + 4);
        const u32 pvaddr = rd32(p + 8);
        const u32 filesz = rd32(p + 16);
        const u32 memsz  = rd32(p + 20);
        if (ptype == 1 && filesz > 0) segs->push_back({pvaddr, poff, filesz, memsz});
    }
    return !segs->empty();
}

static const u8* va_ptr(const std::vector<u8>& img, const std::vector<Seg>& segs, u32 va) {
    for (const auto& s : segs) {
        if (va >= s.va && va < s.va + s.filesz) return img.data() + s.off + (va - s.va);
    }
    return nullptr;
}

// ---------------------------------------------------------------------------
// Tabela do IGL do tectoy (AEECLSID_GL): slot = 3 + indice na lista alfabetica do OpenGL ES 1.0 (Common-Lite). Confirmado por glGetError=37, glGetString=39, glTexImage2D=74, glTexParameterx=75.
static const char* const kGlNames[] = {"glActiveTexture", "glAlphaFuncx", "glBindTexture", "glBlendFunc", "glClear", "glClearColorx", "glClearDepthx", "glClearStencil", "glClientActiveTexture", "glColor4x", "glColorMask", "glColorPointer", "glCompressedTexImage2D", "glCompressedTexSubImage2D", "glCopyTexImage2D", "glCopyTexSubImage2D", "glCullFace", "glDeleteTextures", "glDepthFunc", "glDepthMask", "glDepthRangex", "glDisable", "glDisableClientState", "glDrawArrays", "glDrawElements", "glEnable", "glEnableClientState", "glFinish", "glFlush", "glFogx", "glFogxv", "glFrontFace", "glFrustumx", "glGenTextures", "glGetError", "glGetIntegerv", "glGetString", "glHint", "glLightModelx", "glLightModelxv", "glLightx", "glLightxv", "glLineWidthx", "glLoadIdentity", "glLoadMatrixx", "glLogicOp", "glMaterialx", "glMaterialxv", "glMatrixMode", "glMultMatrixx", "glMultiTexCoord4x", "glNormal3x", "glNormalPointer", "glOrthox", "glPixelStorei", "glPointSizex", "glPolygonOffsetx", "glPopMatrix", "glPushMatrix", "glReadPixels", "glRotatex", "glSampleCoverage", "glScalex", "glScissor", "glShadeModel", "glStencilFunc", "glStencilMask", "glStencilOp", "glTexCoordPointer", "glTexEnvx", "glTexEnvxv", "glTexImage2D", "glTexParameterx", "glTexSubImage2D", "glTranslatex", "glVertexPointer", "glViewport"};
static const char* gl_name(u32 slot) { return slot >= 3 && slot - 3 < sizeof(kGlNames) / sizeof(kGlNames[0]) ? kGlNames[slot - 3] : "?"; }


// Despejo do fluxo GL (ZWHEEL_LLE_GL_DUMP=dir): events.jsonl com cada chamada (nome, r0..r3, sp[0..5]) e, quando aplicavel, os dados
// apontados (texturas, matrizes, arrays de vertices/indices lidos no momento do desenho) em dir/blob<N>.bin.
struct GlDumpArr { u32 size = 0, type = 0, stride = 0, ptr = 0; bool en = false; };
static FILE* g_gl_ev = nullptr;
static std::string g_gl_dir;
static int g_gl_blobs = 0, g_gl_n = 0;
static GlDumpArr g_ga_v, g_ga_n, g_ga_c, g_ga_t[4];
static u32 g_gl_cat = 0;
static int gl_dump_blob(uc_engine* uc, u32 addr, u32 n) {
    if (!addr || !n || n > (64u << 20)) return -1;
    std::vector<u8> b(n);
    if (uc_mem_read(uc, addr, b.data(), n) != UC_ERR_OK) return -1;
    const int id = g_gl_blobs++;
    FILE* f = std::fopen((g_gl_dir + "/blob" + std::to_string(id) + ".bin").c_str(), "wb");
    if (!f) return -1;
    std::fwrite(b.data(), 1, n, f);
    std::fclose(f);
    return id;
}
static u32 gl_type_bytes(u32 t) { return (t == 0x1400u || t == 0x1401u) ? 1u : (t == 0x1402u || t == 0x1403u) ? 2u : 4u; }
static void gl_dump_call(uc_engine* uc, const char* name, u32 slot, u32 r0, u32 r1, u32 r2, u32 r3, u32 sp, u32 lr) {
    if (!g_gl_ev) return;
    static const int cap = std::getenv("ZWHEEL_LLE_GL_DUMP_MAX") ? std::atoi(std::getenv("ZWHEEL_LLE_GL_DUMP_MAX")) : 20000;   // teto de eventos (padrao 20000): o palco passa a desenhar a cada tick
    if (g_gl_n >= cap) return;
    static const int from_frame = std::getenv("ZWHEEL_LLE_GL_DUMP_FROM") ? std::atoi(std::getenv("ZWHEEL_LLE_GL_DUMP_FROM")) : 0;   // so grava os quadros >= N (glClear delimita); antes disso grava apenas as texturas
    static int dframe = -1;
    if (std::string(name) == "glClear") ++dframe;
    static int seen_ev = 0;
    ++seen_ev;
    if (from_frame && dframe < from_frame && seen_ev > 1500) {   // os primeiros 1500 eventos (inicializacao: frustum, viewport, matrizes) sempre entram
        const std::string nm0 = name;
        if (nm0 != "glTexImage2D" && nm0 != "glCompressedTexImage2D" && nm0 != "glGenTextures") return;
    }
    u32 st[6] = {0};
    uc_mem_read(uc, sp, st, sizeof(st));
    std::string extra;
    auto arr = [&](const char* k, const GlDumpArr& a, u32 lo, u32 hi) {
        if (!a.en || !a.ptr) return;
        const u32 es = a.size * gl_type_bytes(a.type);
        const u32 stride = a.stride ? a.stride : es;
        const int b = gl_dump_blob(uc, a.ptr + lo * stride, (hi - lo + 1) * stride);
        extra += std::string(",\"") + k + "\":{\"size\":" + std::to_string(a.size) + ",\"type\":" + std::to_string(a.type) + ",\"stride\":" + std::to_string(stride) + ",\"first\":" + std::to_string(lo) + ",\"blob\":" + std::to_string(b) + "}";
    };
    auto words = [&](const char* k, u32 addr, u32 n) {
        u32 w[16] = {0};
        if (!addr || uc_mem_read(uc, addr, w, n * 4) != UC_ERR_OK) return;
        extra += std::string(",\"") + k + "\":[";
        for (u32 i = 0; i < n; ++i) extra += (i ? "," : "") + std::to_string(static_cast<int32_t>(w[i]));
        extra += "]";
    };
    const std::string nm = name;
    if (nm == "glVertexPointer") { g_ga_v.size = r0; g_ga_v.type = r1; g_ga_v.stride = r2; g_ga_v.ptr = r3; }
    else if (nm == "glNormalPointer") { g_ga_n.size = 3; g_ga_n.type = r0; g_ga_n.stride = r1; g_ga_n.ptr = r2; }
    else if (nm == "glColorPointer") { g_ga_c.size = r0; g_ga_c.type = r1; g_ga_c.stride = r2; g_ga_c.ptr = r3; }
    else if (nm == "glTexCoordPointer") { auto& t = g_ga_t[g_gl_cat & 3]; t.size = r0; t.type = r1; t.stride = r2; t.ptr = r3; }
    else if (nm == "glClientActiveTexture") g_gl_cat = r0 - 0x84c0u;
    else if (nm == "glEnableClientState" || nm == "glDisableClientState") {
        const bool on = nm[2] == 'E';
        if (r0 == 0x8074u) g_ga_v.en = on; else if (r0 == 0x8075u) g_ga_n.en = on; else if (r0 == 0x8076u) g_ga_c.en = on; else if (r0 == 0x8078u) g_ga_t[g_gl_cat & 3].en = on;
    }
    else if (nm == "glMultMatrixx" || nm == "glLoadMatrixx") words("m", r0, 16);
    else if (nm == "glMaterialxv" || nm == "glLightxv" || nm == "glLightModelxv" || nm == "glFogxv") words("p", r2, 4);
    else if (nm == "glTexEnvxv") words("p", r2, 4);
    else if (nm == "glTexImage2D" && st[4]) {
        const u32 fmt = st[2], ty = st[3];
        const u32 bpp = ty == 0x8363u || ty == 0x8033u || ty == 0x8034u ? 2u : fmt == 0x1907u ? 3u : fmt == 0x1908u ? 4u : fmt == 0x190au ? 2u : 1u;
        extra += ",\"blob\":" + std::to_string(gl_dump_blob(uc, st[4], r3 * st[0] * bpp));
    }
    else if (nm == "glCompressedTexImage2D") extra += ",\"blob\":" + std::to_string(gl_dump_blob(uc, st[3], st[2]));
    else if (nm == "glDrawElements") {
        const u32 cnt = r1, ty = r2, ip = r3;
        const u32 isz = gl_type_bytes(ty);
        std::vector<u8> ib(static_cast<size_t>(cnt) * isz, 0);
        if (ip && cnt && cnt < (1u << 20)) uc_mem_read(uc, ip, ib.data(), ib.size());
        u32 mx = 0;
        for (u32 i = 0; i < cnt && cnt < (1u << 20); ++i) { u32 v = 0; std::memcpy(&v, &ib[i * isz], isz); if (v > mx) mx = v; }
        extra += ",\"idx\":" + std::to_string(gl_dump_blob(uc, ip, cnt * isz)) + ",\"max\":" + std::to_string(mx);
        arr("v", g_ga_v, 0, mx); arr("nrm", g_ga_n, 0, mx); arr("c", g_ga_c, 0, mx);
        for (int i = 0; i < 2; ++i) arr(i ? "t1" : "t0", g_ga_t[i], 0, mx);
    }
    else if (nm == "glDrawArrays") {
        const u32 first = r1, cnt = r2;
        if (cnt) { arr("v", g_ga_v, first, first + cnt - 1); arr("nrm", g_ga_n, first, first + cnt - 1); arr("c", g_ga_c, first, first + cnt - 1);
                   for (int i = 0; i < 2; ++i) arr(i ? "t1" : "t0", g_ga_t[i], first, first + cnt - 1); }
    }
    std::fprintf(g_gl_ev, "{\"n\":%d,\"f\":\"%s\",\"slot\":%u,\"a\":[%d,%d,%d,%d,%d,%d,%d,%d,%d,%d],\"lr\":%u%s}\n", g_gl_n++, name, slot,
                 static_cast<int32_t>(r0), static_cast<int32_t>(r1), static_cast<int32_t>(r2), static_cast<int32_t>(r3),
                 static_cast<int32_t>(st[0]), static_cast<int32_t>(st[1]), static_cast<int32_t>(st[2]), static_cast<int32_t>(st[3]),
                 static_cast<int32_t>(st[4]), static_cast<int32_t>(st[5]), lr, extra.c_str());
}

static u32 alloc_heap(Harness* h, u32 sz) {
    const u32 aligned = (sz + 7u) & ~7u;
    static const bool reuse = std::getenv("ZWHEEL_LLE_FREE_HEAP") != nullptr;   // FREE devolve o bloco (padrao: heap so cresce)
    if (reuse) {
        auto& fl = h->free_blocks[aligned];
        if (!fl.empty()) {
            const u32 res = fl.back();
            fl.pop_back();
            h->freed_now.erase(res);
            std::vector<u8> zeros(aligned, 0);
            uc_mem_write(h->uc, res, zeros.data(), zeros.size());
            return res;
        }
    }
    if (h->heap_cur + aligned > h->heap_lim) {
        static bool warned = false;
        if (!warned) { warned = true; std::printf("    [heap] ESGOTADO: pedido de %u bytes com heap_cur=0x%08x (limite 0x%08x)\n", sz, h->heap_cur, h->heap_lim); }
        return 0;
    }
    const u32 res = h->heap_cur;
    h->heap_cur += aligned;
    if (reuse) h->blk_size[res] = aligned;
    std::vector<u8> zeros(aligned, 0);
    uc_mem_write(h->uc, res, zeros.data(), zeros.size());
    return res;
}

// Bitmap de verdade (layout de IDIB: +8 pBmp, +0x14 cx, +0x16 cy, +0x18 nPitch, +0x1A nDepth; pixels BGRA de 32 bits).
static u32 make_real_bmp(Harness* h, uc_engine* uc, u32 w, u32 hh) {
    const u32 obj = alloc_heap(h, 64u);
    const u32 pitch = w * 4u;
    const u32 data = alloc_heap(h, pitch * hh);
    u8 zero[64] = {0};
    uc_mem_write(uc, obj, zero, sizeof(zero));
    const u32 vt = IBMP_VT;
    uc_mem_write(uc, obj, &vt, 4);
    const u16 w16 = static_cast<u16>(w), h16 = static_cast<u16>(hh), pt16 = static_cast<u16>(pitch), dp16 = 32;
    uc_mem_write(uc, obj + 8, &data, 4);
    uc_mem_write(uc, obj + 0x14, &w16, 2);
    uc_mem_write(uc, obj + 0x16, &h16, 2);
    uc_mem_write(uc, obj + 0x18, &pt16, 2);
    uc_mem_write(uc, obj + 0x1a, &dp16, 2);
    h->bmps[obj] = {w, hh, data};
    return obj;
}

static std::string read_cstr(uc_engine* uc, u32 va) {
    if (!va) return std::string();
    char buf[256];
    std::memset(buf, 0, sizeof(buf));
    if (uc_mem_read(uc, va, buf, sizeof(buf) - 1) != UC_ERR_OK) return std::string();
    return std::string(buf);
}

// Lê uma string AECHAR (UTF-16LE) do guest; ASCII é o caso real do firmware.
static std::string read_utf16(uc_engine* uc, u32 va, int nchars) {
    if (!va || nchars <= 0) return std::string();
    if (nchars > 256) nchars = 256;
    std::vector<char16_t> buf(static_cast<size_t>(nchars) + 1, 0);
    if (uc_mem_read(uc, va, buf.data(), static_cast<size_t>(nchars) * 2) != UC_ERR_OK) {
        return std::string();
    }
    std::string s;
    for (int i = 0; i < nchars; ++i) {
        const char16_t c = buf[static_cast<size_t>(i)];
        if (!c) break;
        s.push_back(c < 0x80 ? static_cast<char>(c) : '?');
    }
    return s;
}

// Pinta um retângulo no framebuffer respeitando o recorte corrente.
static void dump_fb_ppm(const Harness* h, const char* path) {
    if (FILE* f = std::fopen(path, "wb")) {
        std::fprintf(f, "P6\n%d %d\n255\n", Harness::kFbW, Harness::kFbH);
        for (u16 px : h->fb) {
            const u8 rgb[3] = {static_cast<u8>(((px >> 11) & 0x1f) * 255 / 31),
                               static_cast<u8>(((px >> 5) & 0x3f) * 255 / 63),
                               static_cast<u8>((px & 0x1f) * 255 / 31)};
            std::fwrite(rgb, 1, 3, f);
        }
        std::fclose(f);
    }
}

// Decodificador minimo de GIF (primeiro quadro, sem entrelacamento exigido): devolve pixels RGB565.
// Serve so para o GIF de abertura (1 quadro, 640x480, paleta global); ignora quadros seguintes.
static bool gif_decode_first(const std::vector<u8>& g, int& W, int& H, std::vector<u16>& out) {
    if (g.size() < 13 || g[0] != 'G' || g[1] != 'I' || g[2] != 'F') return false;
    W = g[6] | (g[7] << 8);
    H = g[8] | (g[9] << 8);
    size_t p = 13;
    std::vector<u8> pal;
    if (g[10] & 0x80) {
        const size_t n = 3u * (2u << (g[10] & 7));
        if (p + n > g.size()) return false;
        pal.assign(g.begin() + p, g.begin() + p + n);
        p += n;
    }
    while (p < g.size()) {
        const u8 b = g[p];
        if (b == 0x21) {
            p += 2;
            while (p < g.size() && g[p]) p += g[p] + 1u;
            ++p;
        } else if (b == 0x2C) {
            if (p + 10 > g.size()) return false;
            const int ix = g[p + 1] | (g[p + 2] << 8), iy = g[p + 3] | (g[p + 4] << 8);
            const int iw = g[p + 5] | (g[p + 6] << 8), ih = g[p + 7] | (g[p + 8] << 8);
            const u8 fl = g[p + 9];
            p += 10;
            if (fl & 0x80) {
                const size_t n = 3u * (2u << (fl & 7));
                if (p + n > g.size()) return false;
                pal.assign(g.begin() + p, g.begin() + p + n);
                p += n;
            }
            const bool interlaced = (fl & 0x40) != 0;
            if (p >= g.size()) return false;
            const int minc = g[p++];
            if (minc < 2 || minc > 11) return false;
            std::vector<u8> data;
            while (p < g.size() && g[p]) {
                if (p + 1u + g[p] > g.size()) return false;
                data.insert(data.end(), g.begin() + p + 1, g.begin() + p + 1 + g[p]);
                p += g[p] + 1u;
            }
            std::vector<u8> idx;
            idx.reserve(static_cast<size_t>(iw) * ih);
            const int clear = 1 << minc, eoi = clear + 1;
            std::vector<int> prefix(4096, -1);
            std::vector<u8> suffix(4096, 0), stack;
            int bits = minc + 1, next = eoi + 1, prev = -1;
            u32 acc = 0;
            int nacc = 0;
            size_t di = 0;
            for (int i = 0; i < clear; ++i) suffix[i] = static_cast<u8>(i);
            while (idx.size() < static_cast<size_t>(iw) * ih) {
                while (nacc < bits && di < data.size()) { acc |= static_cast<u32>(data[di++]) << nacc; nacc += 8; }
                if (nacc < bits) break;
                int code = static_cast<int>(acc & ((1u << bits) - 1u));
                acc >>= bits;
                nacc -= bits;
                if (code == clear) { bits = minc + 1; next = eoi + 1; prev = -1; continue; }
                if (code == eoi) break;
                int cur = code;
                stack.clear();
                if (code >= next) {
                    if (prev < 0) return false;
                    int t = prev;
                    while (prefix[t] >= 0) t = prefix[t];
                    stack.push_back(suffix[t]);
                    cur = prev;
                }
                while (cur >= clear) { stack.push_back(suffix[cur]); cur = prefix[cur]; }
                stack.push_back(suffix[cur]);
                const u8 first = stack.back();
                for (auto it = stack.rbegin(); it != stack.rend(); ++it) idx.push_back(*it);
                if (prev >= 0 && next < 4096) {
                    prefix[next] = prev;
                    suffix[next] = first;
                    ++next;
                    if (next == (1 << bits) && bits < 12) ++bits;
                }
                prev = code;
            }
            idx.resize(static_cast<size_t>(iw) * ih, 0);
            out.assign(static_cast<size_t>(W) * H, 0);
            for (int row = 0; row < ih; ++row) {
                int dst = row;
                if (interlaced) {
                    int r = row, pass = 0;
                    static const int start[4] = {0, 4, 2, 1}, step[4] = {8, 8, 4, 2};
                    const int h8 = (ih + 7) / 8, h4 = (ih + 3) / 4, h2 = (ih + 1) / 2;
                    const int cnt[3] = {h8, h4, h2};
                    while (pass < 3 && r >= cnt[pass]) { r -= cnt[pass]; ++pass; }
                    dst = start[pass] + r * step[pass];
                }
                for (int col = 0; col < iw; ++col) {
                    const int x = ix + col, y = iy + dst;
                    if (x < 0 || y < 0 || x >= W || y >= H) continue;
                    const size_t c = 3u * idx[static_cast<size_t>(row) * iw + col];
                    if (c + 2 >= pal.size()) continue;
                    out[static_cast<size_t>(y) * W + x] = static_cast<u16>(((pal[c] >> 3) << 11) | ((pal[c + 1] >> 2) << 5) | (pal[c + 2] >> 3));
                }
            }
            return true;
        } else if (b == 0x3B) {
            break;
        } else {
            return false;
        }
    }
    return false;
}

static std::string norm_vfs(const std::string& raw);

// Procura o recurso de imagem (tipo 6: u16 tamanho do MIME, MIME, dados) com o id dado num .brf do VFS;
// se for PNG, devolve largura e altura do IHDR. Nao decodifica os pixels.
static bool brf_png_dims(const Harness* h, const std::string& raw, u32 rid, int& w, int& hgt, std::vector<u8>* png = nullptr) {
    std::string base = norm_vfs(raw);
    std::vector<std::string> files = {base};
    const size_t sl = base.rfind('/');
    files.push_back((sl == std::string::npos ? std::string() : base.substr(0, sl + 1)) + "tectoyli.brf");
    for (const auto& fn : files) {
        const auto it = h->vfs.find(fn);
        if (it == h->vfs.end()) continue;
        const auto& d = it->second;
        auto u16at = [&](size_t o) -> u32 { return o + 2 <= d.size() ? d[o] | (d[o + 1] << 8) : 0u; };
        auto u32at = [&](size_t o) -> u32 { return o + 4 <= d.size() ? d[o] | (d[o + 1] << 8) | (d[o + 2] << 16) | (static_cast<u32>(d[o + 3]) << 24) : 0u; };
        if (d.size() < 32) continue;
        const u32 nb = u16at(6), ot = u32at(8), offt = u32at(16), nres = u32at(20), end = u32at(28);
        for (u32 b = 0; b < nb; ++b) {
            const size_t bo = ot + 8u * b;
            const u32 type = u16at(bo), id0 = u16at(bo + 2), extra = u16at(bo + 4), idx = u16at(bo + 6);
            if (type != 6 || rid < id0 || rid > id0 + extra) continue;
            const u32 ri = idx + (rid - id0);
            if (ri >= nres) continue;
            const u32 a = u32at(offt + 4u * ri), e = ri + 1 < nres ? u32at(offt + 4u * (ri + 1)) : end;
            if (a >= e || e > d.size()) continue;
            const u32 ml = u16at(a);
            const size_t po = a + ml;   // o u16 de tamanho conta os proprios 2 bytes (MIME com NUL + dados)
            if (po + 30 <= e && d[po] == 'B' && d[po + 1] == 'M' && std::getenv("ZWHEEL_LLE_GL_STUB")) {   // recurso BMP (tectoy*.brf): so com GL_STUB, para nao mudar o fluxo do gate padrao
                w = static_cast<int>(u32at(po + 18));
                const int bh = static_cast<int>(u32at(po + 22));
                hgt = bh < 0 ? -bh : bh;
                if (png) png->assign(d.begin() + static_cast<std::ptrdiff_t>(po), d.begin() + static_cast<std::ptrdiff_t>(e));
                return true;
            }
            if (po + 24 > e || d[po] != 0x89 || d[po + 1] != 'P') continue;
            w = static_cast<int>(u32at(po + 16) >> 24 | (u32at(po + 16) >> 8 & 0xff00u) | (u32at(po + 16) << 8 & 0xff0000u) | (u32at(po + 16) << 24));
            hgt = static_cast<int>(u32at(po + 20) >> 24 | (u32at(po + 20) >> 8 & 0xff00u) | (u32at(po + 20) << 8 & 0xff0000u) | (u32at(po + 20) << 24));
            if (png) png->assign(d.begin() + static_cast<std::ptrdiff_t>(po), d.begin() + static_cast<std::ptrdiff_t>(e));
            return true;
        }
    }
    return false;
}

#ifdef ZEEBO_HAVE_FREETYPE
// Texto com a fonte real do pacote (tectoy.ttf do VFS, Helvetica LT): as larguras de linha do widget de
// texto vem do motor TrueType do btfe, entao o harness usa FreeType com o mesmo corpo (21 px medido pelas
// quebras de linha: ver docs, secao 69). ZWHEEL_LLE_FONT_PX muda o corpo; ZWHEEL_LLE_BITMAP_FONT=1 usa a
// fonte bitmap provisoria.
struct FtState { FT_Library lib = nullptr; FT_Face face = nullptr; bool tried = false, ok = false; int px = 21; };
static FtState g_ft;
static bool ft_ready(const Harness* h) {
    if (g_ft.tried) return g_ft.ok;
    g_ft.tried = true;
    if (std::getenv("ZWHEEL_LLE_BITMAP_FONT")) return false;
    const auto it = h->vfs.find("fs:/mod/274755/tectoy.ttf");
    if (it == h->vfs.end() || FT_Init_FreeType(&g_ft.lib) != 0) return false;
    if (FT_New_Memory_Face(g_ft.lib, it->second.data(), static_cast<FT_Long>(it->second.size()), 0, &g_ft.face) != 0) return false;
    if (const char* e = std::getenv("ZWHEEL_LLE_FONT_PX")) g_ft.px = std::max(6, std::atoi(e));
    FT_Set_Pixel_Sizes(g_ft.face, 0, static_cast<FT_UInt>(g_ft.px));
    g_ft.ok = true;
    return true;
}
#endif

// BMP do Windows (8/24/32 bits, sem compressao) -> RGBA 8 bits. Usado pelos recursos de imagem do tectoy (tectoy*.brf).
static bool bmp_decode_rgba(const std::vector<u8>& d, int& w, int& hgt, std::vector<u8>& rgba) {
    if (d.size() < 54 || d[0] != 'B' || d[1] != 'M') return false;
    auto u16 = [&](size_t o) -> u32 { return d[o] | (d[o + 1] << 8); };
    auto u32 = [&](size_t o) -> uint32_t { return d[o] | (d[o + 1] << 8) | (d[o + 2] << 16) | (static_cast<uint32_t>(d[o + 3]) << 24); };
    const uint32_t off = u32(10), hs = u32(14);
    const int32_t bw = static_cast<int32_t>(u32(18)), bh = static_cast<int32_t>(u32(22));
    const uint32_t bpp = u16(28), comp = u32(30);
    if (bw <= 0 || bh == 0 || (comp != 0 && comp != 3) || (bpp != 8 && bpp != 24 && bpp != 32)) return false;
    const int rows = bh < 0 ? -bh : bh;
    const size_t stride = ((static_cast<size_t>(bw) * bpp + 31) / 32) * 4;
    if (off + stride * rows > d.size()) return false;
    const size_t pal = 14 + hs;
    w = bw; hgt = rows;
    rgba.assign(static_cast<size_t>(w) * hgt * 4, 0xff);
    for (int y = 0; y < rows; ++y) {
        const int sy = bh < 0 ? y : rows - 1 - y;
        const u8* src = &d[off + stride * sy];
        u8* dst = &rgba[static_cast<size_t>(y) * w * 4];
        for (int x = 0; x < w; ++x) {
            if (bpp == 8) {
                const size_t pe = pal + 4u * src[x];
                if (pe + 3 < d.size()) { dst[4 * x] = d[pe + 2]; dst[4 * x + 1] = d[pe + 1]; dst[4 * x + 2] = d[pe]; }
            } else {
                const u8* q = src + x * (bpp / 8);
                dst[4 * x] = q[2]; dst[4 * x + 1] = q[1]; dst[4 * x + 2] = q[0];
                if (bpp == 32) dst[4 * x + 3] = q[3];
            }
        }
    }
    return true;
}

#ifdef ZEEBO_HAVE_LIBPNG
// Decodifica um PNG (RGBA 8 bits) com a API simplificada do libpng.
static bool png_decode_rgba(const std::vector<u8>& data, int& w, int& hgt, std::vector<u8>& rgba) {
    png_image im;
    std::memset(&im, 0, sizeof(im));
    im.version = PNG_IMAGE_VERSION;
    if (!png_image_begin_read_from_memory(&im, data.data(), data.size())) return false;
    im.format = PNG_FORMAT_RGBA;
    w = static_cast<int>(im.width);
    hgt = static_cast<int>(im.height);
    rgba.assign(PNG_IMAGE_SIZE(im), 0);
    const bool ok = png_image_finish_read(&im, nullptr, rgba.data(), 0, nullptr) != 0;
    png_image_free(&im);
    return ok;
}
#endif

static void fb_text(Harness* h, int x, int y, const std::vector<u16>& chars, u32 rgbval) {
    const u16 c565 = static_cast<u16>((((rgbval >> 24) & 0xffu) >> 3 << 11) | (((rgbval >> 16) & 0xffu) >> 2 << 5) | (((rgbval >> 8) & 0xffu) >> 3));
#ifdef ZEEBO_HAVE_FREETYPE
    if (ft_ready(h)) {
        const int base = y + static_cast<int>(g_ft.face->size->metrics.ascender >> 6);
        int pen = x;
        const int cr = (rgbval >> 24) & 0xff, cg = (rgbval >> 16) & 0xff, cb = (rgbval >> 8) & 0xff;
        for (u16 ch : chars) {
            if (FT_Load_Char(g_ft.face, ch, FT_LOAD_RENDER) != 0) { pen += g_ft.px / 2; continue; }
            const FT_GlyphSlot g = g_ft.face->glyph;
            for (unsigned row = 0; row < g->bitmap.rows; ++row)
                for (unsigned col = 0; col < g->bitmap.width; ++col) {
                    const int a = g->bitmap.buffer[row * static_cast<unsigned>(g->bitmap.pitch) + col];
                    if (!a) continue;
                    const int px = pen + g->bitmap_left + static_cast<int>(col), py = base - g->bitmap_top + static_cast<int>(row);
                    if (px < h->clip_x0 || py < h->clip_y0 || px >= h->clip_x1 || py >= h->clip_y1) continue;
                    if (px < 0 || py < 0 || px >= Harness::kFbW || py >= Harness::kFbH) continue;
                    u16& d = h->fb[static_cast<size_t>(py) * Harness::kFbW + px];
                    const int dr = ((d >> 11) & 31) << 3, dg = ((d >> 5) & 63) << 2, db = (d & 31) << 3;
                    const int r = (cr * a + dr * (255 - a)) / 255, gg = (cg * a + dg * (255 - a)) / 255, b = (cb * a + db * (255 - a)) / 255;
                    d = static_cast<u16>(((r >> 3) << 11) | ((gg >> 2) << 5) | (b >> 3));
                }
            pen += static_cast<int>(g->advance.x >> 6);
        }
        return;
    }
#endif
    int cx = x;
    for (u16 ch : chars) {
        const unsigned g = (ch >= 32 && ch < 256) ? ch - 32u : '?' - 32u;
        for (int row = 0; row < 12; ++row)
            for (int col = 0; col < 8; ++col) {
                if (!(kFont8x12[g][row] & (0x80 >> col))) continue;
                const int px = cx + col, py = y + row;
                if (px < h->clip_x0 || py < h->clip_y0 || px >= h->clip_x1 || py >= h->clip_y1) continue;
                if (px < 0 || py < 0 || px >= Harness::kFbW || py >= Harness::kFbH) continue;
                h->fb[static_cast<size_t>(py) * Harness::kFbW + px] = c565;
            }
        cx += 8;
    }
}

static void fb_fill(Harness* h, int x, int y, int w, int cy, u16 color) {
    int x0 = x, y0 = y, x1 = x + w, y1 = y + cy;
    if (h->clip_active) {
        if (x0 < h->clip_x0) x0 = h->clip_x0;
        if (y0 < h->clip_y0) y0 = h->clip_y0;
        if (x1 > h->clip_x1) x1 = h->clip_x1;
        if (y1 > h->clip_y1) y1 = h->clip_y1;
    }
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > Harness::kFbW) x1 = Harness::kFbW;
    if (y1 > Harness::kFbH) y1 = Harness::kFbH;
    if (x1 <= x0 || y1 <= y0) return;
    for (int yy = y0; yy < y1; ++yy) {
        u16* row = h->fb.data() + static_cast<size_t>(yy) * Harness::kFbW;
        for (int xx = x0; xx < x1; ++xx) row[xx] = color;
    }
    h->pixels_written += (x1 - x0) * (y1 - y0);
}

static std::string lower_slash(std::string s) {
    for (char& c : s) {
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
        if (c == '\\') c = '/';
    }
    return s;
}

static std::string norm_vfs(const std::string& raw) {
    std::string p = lower_slash(raw);
    // "~0x01070798/arquivo" (ou "fs:/~0x.../arquivo"): diretorio do modulo da classe dada.
    {
        const size_t t0 = p.compare(0, 4, "fs:/") == 0 ? 4 : 0;
        if (p.compare(t0, 3, "~0x") == 0) {
            const size_t sl = p.find('/', t0);
            p = sl == std::string::npos ? std::string() : p.substr(sl + 1);
        }
    }
    if (p.size() < 4 || p.compare(0, 4, "fs:/") != 0) {
        std::string rel = (!p.empty() && p.front() == '/') ? p.substr(1) : p;
        while (rel.compare(0, 2, "./") == 0) rel.erase(0, 2);   // ".\\x.wav" == "x.wav"
        p = "fs:/mod/274755/" + rel;
    }
    return p;
}

// ---------------------------------------------------------------------------
// Contêiner .bar (Resource Manager): magic 0x0011, registry de 8 B por recurso
// {type u16, id u16, unk u16, entry_idx u16} e tabela de índices de 8 B
// {offset u32, size u32} absolutos no arquivo. Formato validado contra 30 .bar
// reais de 1.1.2_APPS.bin.
// ---------------------------------------------------------------------------
struct BarHit { u32 off = 0, size = 0; bool ok = false; };

// Arquivo de recursos BREW (.brf/.bar, versao 0x11). Cabecalho: +8 = offset da tabela de
// faixas, +6 = numero de faixas, +16 = offset da tabela de offsets, +20 = numero de recursos.
// Faixa (8 bytes): {u16 tipo, u16 id inicial, u16 extra, u16 indice}; cobre os ids
// [id, id+extra] com indices consecutivos a partir de `indice`. A tabela de offsets tem
// 1 u32 por recurso; o tamanho e a distancia ate o proximo offset (o ultimo vai ate o
// fim declarado em +28). Strings sao UTF-16LE com BOM FFFE; imagens: u16 tam do MIME +
// MIME + dados.
static BarHit bar_lookup(const std::vector<u8>& b, u32 res_id, int want_type = 0) {
    BarHit hit;
    if (b.size() < 0x20) return hit;
    auto rd16 = [&](size_t o) -> u32 { return static_cast<u32>(b[o] | (b[o + 1] << 8)); };
    auto rd32 = [&](size_t o) -> u32 {
        return static_cast<u32>(b[o]) | (static_cast<u32>(b[o + 1]) << 8) |
               (static_cast<u32>(b[o + 2]) << 16) | (static_cast<u32>(b[o + 3]) << 24);
    };
    if (rd16(0) != 0x0011u) return hit;
    const u32 reg_cnt = rd16(6);
    const u32 reg_off = rd32(8);
    const u32 idx_off = rd32(16);
    const u32 idx_cnt = rd32(20);
    const u32 data_end = std::min<u32>(rd32(28), static_cast<u32>(b.size()));
    if (reg_off + reg_cnt * 8ull > b.size() || idx_off + idx_cnt * 4ull > b.size()) return hit;
    for (u32 i = 0; i < reg_cnt; ++i) {
        const u32 type  = rd16(reg_off + i * 8u);
        const u32 first = rd16(reg_off + i * 8u + 2);
        const u32 extra = rd16(reg_off + i * 8u + 4);
        const u32 ent   = rd16(reg_off + i * 8u + 6);
        if (res_id < first || res_id > first + extra) continue;
        if (want_type && type != static_cast<u32>(want_type)) continue;
        const u32 idx = ent + (res_id - first);
        if (idx >= idx_cnt) continue;
        const u32 off = rd32(idx_off + idx * 4u);
        const u32 end = idx + 1 < idx_cnt ? rd32(idx_off + (idx + 1) * 4u) : data_end;
        if (off >= b.size() || end < off || end > b.size()) continue;
        hit.off = off; hit.size = end - off; hit.ok = true;
        return hit;
    }
    return hit;
}

// ---------------------------------------------------------------------------
// Hook de código: helpers AEE + serviços de plataforma + MMIO do timer.
// ---------------------------------------------------------------------------
static u32 call_guest(Harness* h, u32 entry, u32 r0, u32 r1, u32 r2, u32 r3);

static std::set<u32> g_wdg_this;   // 'this' vistos no HandleEvent de widget (0x1133EB14)
static std::vector<u32>* g_keypc = nullptr;   // ZWHEEL_LLE_KEY_APPLET: PCs de modulo executados na entrega da tecla
// Codigo OEM do APPS.bin: 60 sites fazem `g = ldr [pc,#lit] + pc; ldr rd,[g,#-4]` com g = 0x10988861 (endereco Thumb com bit 0).
// O firmware real le o ponteiro das funcoes auxiliares ali (como o prefixo AEEMod_Load dos modulos de g par); o Unicorn le o
// endereco desalinhado e devolve lixo. ZWHEEL_LLE_OEM_HID emula a leitura nesses sites (pc -> registrador de destino).
static std::unordered_map<u32, int> g_oem_ldr;
static void hook_code(uc_engine* uc, uint64_t address, uint32_t, void* ud) {
    if (!g_oem_ldr.empty()) {
        const auto it = g_oem_ldr.find(static_cast<u32>(address));
        if (it != g_oem_ldr.end()) {
            const u32 v = AEE_HELPER_TABLE_VA, np = static_cast<u32>(address) + 4u;
            uc_reg_write(uc, UC_ARM_REG_R0 + it->second, &v);
            uc_reg_write(uc, UC_ARM_REG_PC, &np);
            return;
        }
    }
    auto* h = static_cast<Harness*>(ud);
    const u32 pc = static_cast<u32>(address);
    if (g_keypc && pc >= 0x16000000u && pc < 0x16100000u) g_keypc->push_back(pc);
    u32 r0 = 0, r1 = 0, r2 = 0, r3 = 0, lr = 0, sp = 0;
    uc_reg_read(uc, UC_ARM_REG_R0, &r0);
    uc_reg_read(uc, UC_ARM_REG_R1, &r1);
    uc_reg_read(uc, UC_ARM_REG_R2, &r2);
    uc_reg_read(uc, UC_ARM_REG_R3, &r3);
    uc_reg_read(uc, UC_ARM_REG_LR, &lr);
    uc_reg_read(uc, UC_ARM_REG_SP, &sp);

    auto finish = [&](u32 value) {
        uc_reg_write(uc, UC_ARM_REG_R0, &value);
        uc_reg_write(uc, UC_ARM_REG_PC, &lr);
    };
    auto poke = [&](u32 va, u32 v) {
        if (va >= 0x2e000000u && va < 0x32000000u) uc_mem_write(uc, va, &v, 4);
    };

    // Chamadas da vtable do ZEEBOMCP: mostra se o applet usa o objeto OEM.
    for (size_t i = 0; i < h->mcp_vt_fns.size(); ++i) {
        if ((h->mcp_vt_fns[i] & ~1u) == pc) {   // bit0 = Thumb
            if (h->mcp_vt_hits < 60) {
                ++h->mcp_vt_hits;
                std::printf("    [mcp-vt] slot=%u pc=0x%08x lr=0x%08x r1=0x%08x r2=0x%08x\n",
                            h->mcp_vt_slots[i], pc, lr, r1, r2);
            }
            break;
        }
    }

    // Chamadas da vtable do RootForm: mostra quais metodos o applet aciona.
    for (size_t i = 0; i < h->form_vt_fns.size(); ++i) {
        if ((h->form_vt_fns[i] & ~1u) == pc) {   // bit0 = Thumb
            if (h->form_vt_hits < 400) {
                ++h->form_vt_hits;
                std::printf("    [form-vt] slot=%u pc=0x%08x lr=0x%08x r1=0x%08x r2=0x%08x r3=0x%08x\n",
                            h->form_vt_slots[i], pc, lr, r1, r2, r3);
            }
            break;
        }
    }

    // ---------------- AEEHelperFuncs ----------------
    if (pc == H_MALLOC_1 || pc == H_MALLOC_2 || pc == H_MALLOC_3) { finish(alloc_heap(h, r0 & 0x7fffffffu)); return; }
    if ((pc == 0x113412B4u || pc == 0x1134F158u || pc == 0x1135B9A8u) && g_verbose && std::getenv("ZWHEEL_LLE_TRACE_INVAL")) {
        u32 fl = 0;
        uc_mem_read(uc, r0 + 0xecu, &fl, 4);
        u32 o14 = 0, o18 = 0;
        uc_mem_read(uc, r0 + 0x14u, &o14, 4);
        uc_mem_read(uc, r0 + 0x18u, &o18, 4);
        std::printf("      [inval-chain] fn=0x%08x this=0x%08x flags=0x%08x lr=0x%08x [+0x14]=0x%08x [+0x18]=0x%08x\n", pc, r0, fl, lr, o14, o18);
        if (o18 > 0x30000000u && o18 < 0x31000000u) {
            u32 vt = 0, f3 = 0;
            uc_mem_read(uc, o18, &vt, 4);
            uc_mem_read(uc, vt + 12, &f3, 4);
            std::printf("      [inval-chain]   dono=0x%08x vt=0x%08x vt[3]=0x%08x\n", o18, vt, f3);
        }
    }
    if (pc == 0x11351448u && std::getenv("ZWHEEL_LLE_ROOT_EXTENT")) {
        // Experimento: o contêiner raiz nunca recebe extent (+0x10/+0x14 = 0), e a invalidacao
        // sai por largura 0. Da a ele o tamanho da tela.
        u32 ex[2] = {0, 0};
        uc_mem_read(uc, r0 + 0x10u, ex, 8);
        if (ex[0] == 0 && ex[1] == 0) {
            const u32 nx[2] = {640u, 480u};
            uc_mem_write(uc, r0 + 0x10u, nx, 8);
        }
    }
    if (pc == 0x1133E7F6u && g_verbose && std::getenv("ZWHEEL_LLE_TRACE_STYLE")) {
        // rotina de borda do widget: antes de desenhar o 1o lado; mostra o retangulo calculado
        // (sp+0x10), o bloco de estilo (sp+0x20..0x30) e o retangulo base (sp+0x44..)
        u32 spv = 0, r4v = 0, r5v = 0, r6v = 0, r7v = 0;
        uc_reg_read(uc, UC_ARM_REG_SP, &spv);
        uc_reg_read(uc, UC_ARM_REG_R4, &r4v);
        uc_reg_read(uc, UC_ARM_REG_R5, &r5v);
        uc_reg_read(uc, UC_ARM_REG_R6, &r6v);
        uc_reg_read(uc, UC_ARM_REG_R7, &r7v);
        u8 blk[0x70] = {0};
        uc_mem_read(uc, spv, blk, sizeof(blk));
        std::printf("    [style] r4=%08x r5=%08x r6=%08x r7=%08x\n      sp+10:", r4v, r5v, r6v, r7v);
        for (int i = 0x10; i < 0x30; ++i) std::printf(" %02x", blk[i]);
        std::printf("\n      sp+30:");
        for (int i = 0x30; i < 0x70; ++i) std::printf(" %02x", blk[i]);
        std::printf("\n");
    }
    if (pc == 0x1133EA6Au && g_verbose && std::getenv("ZWHEEL_LLE_TRACE_STYLE")) {
        u32 r6v = 0, w[4] = {0, 0, 0, 0}, spv = 0;
        uc_reg_read(uc, UC_ARM_REG_R6, &r6v);
        uc_reg_read(uc, UC_ARM_REG_SP, &spv);
        uc_mem_read(uc, r6v, w, 16);
        std::printf("    [extent-in] r6=0x%08x [r6..]=%08x %08x %08x %08x sp=0x%08x\n", r6v, w[0], w[1], w[2], w[3], spv);
    }
    if (pc == 0x1135C06Cu && g_verbose && std::getenv("ZWHEEL_LLE_TRACE_STYLE")) {
        u32 r3v = 0, r6v = 0, vt = 0;
        uc_reg_read(uc, UC_ARM_REG_R3, &r3v);
        uc_reg_read(uc, UC_ARM_REG_R6, &r6v);
        uc_mem_read(uc, r0, &vt, 4);
        u32 cls = 0;
        for (const auto& c : h->created) if (c.obj && r0 >= c.obj && r0 < c.obj + 0x400u) cls = c.clsid;
        std::printf("    [set-extent] widget=0x%08x clsid~0x%08x vt=0x%08x cx=%d cy=%d lr=0x%08x\n", r0, cls, vt, static_cast<int>(r3v), static_cast<int>(r6v), lr);
    }
    if (pc == 0x1134AC14u && g_verbose && std::getenv("ZWHEEL_LLE_TRACE_STYLE")) {
        u32 r1v = 0, r4v = 0, spv = 0, ov = 0, m2c = 0, sp6 = 0, cur = 0;
        uc_reg_read(uc, UC_ARM_REG_R1, &r1v);
        uc_reg_read(uc, UC_ARM_REG_R4, &r4v);
        uc_reg_read(uc, UC_ARM_REG_SP, &spv);
        uc_mem_read(uc, r1v + 0x1cu, &ov, 4);
        uc_mem_read(uc, r1v + 0x2cu, &m2c, 4);
        uc_mem_read(uc, spv + 6u, &sp6, 2);
        uc_mem_read(uc, r4v + 4u, &cur, 4);
        std::printf("    [pref-h] base=0x%08x override[+0x1c]=0x%x [+0x2c]=0x%x sp+6=0x%x cur_out_h=0x%x\n", r1v, ov, m2c, sp6 & 0xffffu, cur);
    }
    if (pc == 0x1134ABD0u && g_verbose && std::getenv("ZWHEEL_LLE_TRACE_STYLE")) {
        u32 r2v = 0;
        uc_reg_read(uc, UC_ARM_REG_R2, &r2v);
        std::printf("    [pref-call] obj=0x%08x fn=0x%08x out=0x%08x lr=0x%08x\n", r0, r2v, r1, lr);
    }
    if (pc == 0x1134B08Cu && g_verbose && std::getenv("ZWHEEL_LLE_TRACE_STYLE")) {
        u32 sz[2] = {0, 0};
        uc_mem_read(uc, r1, sz, 8);
        std::printf("    [container-setextent] this=0x%08x size=%dx%d caller lr=0x%08x\n", r0, static_cast<int>(sz[0]), static_cast<int>(sz[1]), lr);
    }
    if (pc == 0x113411B2u && g_verbose && std::getenv("ZWHEEL_LLE_TRACE_STYLE")) {
        u32 ext[2] = {0, 0}, cext[2] = {0, 0};
        uc_mem_read(uc, r0 + 0x10u, ext, 8);
        uc_mem_read(uc, r1 + 0x10u, cext, 8);
        if (r2 == 1u && r0 == 0x30040E30u) {   // so no adotar do formulario pelo raiz: vtable do filho e do pai
            u32 vtc = 0, vtp = 0, fc[16] = {0}, fp[16] = {0};
            uc_mem_read(uc, r1, &vtc, 4); uc_mem_read(uc, r0, &vtp, 4);
            uc_mem_read(uc, vtc, fc, sizeof(fc)); uc_mem_read(uc, vtp, fp, sizeof(fp));
            std::printf("    [vtable-filho 0x%08x]", r1);
            for (u32 v : fc) std::printf(" %08x", v);
            { u32 vb = 0, fb[24] = {0}; uc_mem_read(uc, r1 - 0x1Cu, &vb, 4); uc_mem_read(uc, vb, fb, sizeof(fb));
              std::printf("\n    [vtable-base 0x%08x]", r1 - 0x1Cu); for (u32 v : fb) std::printf(" %08x", v); }
            std::printf("\n    [vtable-raiz]");
            for (u32 v : fp) std::printf(" %08x", v);
            std::printf("\n");
        }
        std::printf("    [add-child] pai=0x%08x (ext %dx%d) filho=0x%08x (ext %dx%d) pos=%d lr=0x%08x\n", r0, static_cast<int>(ext[0]), static_cast<int>(ext[1]),
                    r1, static_cast<int>(cext[0]), static_cast<int>(cext[1]), static_cast<int>(r2), lr);
    }
    if (pc == 0x104290ECu && g_verbose && std::getenv("ZWHEEL_LLE_TRACE_STYLE")) {
        u32 r4v = 0, e[2] = {0, 0};
        uc_reg_read(uc, UC_ARM_REG_R4, &r4v);
        uc_mem_read(uc, r4v + 0x74u, e, 4);
        std::printf("    [form-show] this=0x%08x [+0x74]=%d [+0x76]=%d\n", r4v, static_cast<int16_t>(e[0] & 0xffffu), static_cast<int16_t>(e[0] >> 16));
    }
    if (pc == 0x11354C54u && g_verbose && std::getenv("ZWHEEL_LLE_TRACE_STYLE")) {
        int32_t sz[2] = {0, 0};
        uc_mem_read(uc, r1, sz, 8);
        if (sz[0] <= 0) std::printf("    [text-setextent] this=0x%08x size=%dx%d lr=0x%08x\n", r0, sz[0], sz[1], lr);
    }
    if (pc == 0x1607F854u && g_verbose && std::getenv("ZWHEEL_LLE_TRACE_STYLE")) {
        u32 spv = 0, obj = 0, ex[2] = {0, 0}, vt = 0, fn = 0;
        uc_reg_read(uc, UC_ARM_REG_SP, &spv);
        uc_mem_read(uc, spv + 0x34u, &obj, 4);
        uc_mem_read(uc, spv + 0x38u, ex, 8);
        uc_mem_read(uc, obj, &vt, 4);
        uc_mem_read(uc, vt + 0x14u, &fn, 4);
        std::printf("    [tectoy-parent-extent] obj=0x%08x vt=0x%08x getextent=0x%08x -> %dx%d\n", obj, vt, fn, static_cast<int>(ex[0]), static_cast<int>(ex[1]));
    }
    if (pc == 0x11357118u && g_verbose && std::getenv("ZWHEEL_LLE_TRACE_STYLE")) {
        u32 w0 = 0, w1 = 0;
        uc_mem_read(uc, r0 + 0xCu, &w0, 4);
        uc_mem_read(uc, r0 + 0x10u, &w1, 4);
        std::printf("    [text-paint] this=0x%08x ext=%dx%d r1=0x%08x r2=0x%08x r3=0x%08x lr=0x%08x clip=(%d,%d)-(%d,%d)\n", r0, static_cast<int>(w0), static_cast<int>(w1),
                    r1, r2, r3, lr, h->clip_x0, h->clip_y0, h->clip_x1, h->clip_y1);
    }
    if ((pc == 0x11341426u || pc == 0x113412B4u) && g_verbose && std::getenv("ZWHEEL_LLE_TRACE_STYLE")) {
        static int nn = 0;
        if (nn++ < 80) std::printf("    [cont-slot %s] this=0x%08x r1=0x%08x r2=0x%08x lr=0x%08x\n", pc == 0x11341426u ? "4" : "3", r0, r1, r2, lr);
    }
    if (pc == 0x11356E80u && g_verbose && std::getenv("ZWHEEL_LLE_TRACE_STYLE")) {
        std::printf("    [text-draw] this=0x%08x r1=0x%08x r2=0x%08x r3=0x%08x lr=0x%08x\n", r0, r1, r2, r3, lr);
    }
    if (pc == 0x11353E0Cu && g_verbose && std::getenv("ZWHEEL_LLE_TRACE_STYLE")) {
        u32 e[2] = {0, 0};
        uc_mem_read(uc, r0 + 0xCu, e, 8);
        std::printf("    [textwidget-draw] this=0x%08x ext=%dx%d r1=0x%08x r2=0x%08x r3=0x%08x lr=0x%08x\n", r0, static_cast<int>(e[0]), static_cast<int>(e[1]), r1, r2, r3, lr);
    }
    if (pc == 0x1134B25Cu && g_verbose && std::getenv("ZWHEEL_LLE_TRACE_INTERSECT")) {
        int16_t a[4] = {0}, b[4] = {0};
        uc_mem_read(uc, r1, a, 8);
        uc_mem_read(uc, r2, b, 8);
        std::printf("    [intersect] A=(%d,%d,%d,%d) B=(%d,%d,%d,%d) lr=0x%08x\n", a[0], a[1], a[2], a[3], b[0], b[1], b[2], b[3], lr);
    }
    if (pc == 0x11354058u && g_verbose && std::getenv("ZWHEEL_LLE_TRACE_INTERSECT")) {
        u32 r2v = 0, spv = 0;
        uc_reg_read(uc, UC_ARM_REG_R2, &r2v);
        uc_reg_read(uc, UC_ARM_REG_SP, &spv);
        std::printf("    [draw-clip-src] obj=0x%08x fn=0x%08x out=0x%08x sp=0x%08x\n", r0, r2v, r1, spv);
    }
    if (pc == 0x1135405Au && g_verbose && std::getenv("ZWHEEL_LLE_TRACE_INTERSECT")) {
        int16_t a[4] = {0};
        uc_mem_read(uc, r1 + 0u, a, 0);
        u32 spv = 0;
        uc_reg_read(uc, UC_ARM_REG_SP, &spv);
        uc_mem_read(uc, spv + 0x30u, a, 8);
        std::printf("    [draw-clip-src] resultado rect=(%d,%d,%d,%d)\n", a[0], a[1], a[2], a[3]);
    }
    if (pc == 0x1135A370u && g_verbose && std::getenv("ZWHEEL_LLE_TRACE_INTERSECT")) {
        u32 r4v = 0, r5v = 0, r6v = 0, spv = 0, q[4] = {0}, sv[8] = {0};
        uc_reg_read(uc, UC_ARM_REG_R4, &r4v);
        uc_reg_read(uc, UC_ARM_REG_R5, &r5v);
        uc_reg_read(uc, UC_ARM_REG_R6, &r6v);
        uc_reg_read(uc, UC_ARM_REG_SP, &spv);
        uc_mem_read(uc, r4v, q, 16);
        uc_mem_read(uc, spv, sv, 32);
        std::printf("    [scroll-clip] r4=0x%08x [r4..]=%08x %08x %08x %08x r5=%d r6=%d sp: %08x %08x %08x %08x %08x %08x %08x %08x\n", r4v, q[0], q[1], q[2], q[3],
                    static_cast<int>(r5v), static_cast<int>(r6v), sv[0], sv[1], sv[2], sv[3], sv[4], sv[5], sv[6], sv[7]);
    }
    if (pc == 0x1133EB14u) g_wdg_this.insert(r0);
    {   // ZWHEEL_LLE_HITPC=0xA,0xB,...: avisa na primeira vez que cada PC executa (com lr e r0), para saber se um caminho roda
        static std::set<u32> want;
        static bool parsed = false;
        static std::set<u32> hit;
        if (!parsed) {
            parsed = true;
            if (const char* hp = std::getenv("ZWHEEL_LLE_HITPC")) {
                for (const char* q = hp; *q;) {
                    char* e = nullptr;
                    const u32 v = static_cast<u32>(std::strtoul(q, &e, 0));
                    if (e == q) break;
                    want.insert(v);
                    q = (*e == ',') ? e + 1 : e;
                }
            }
        }
        if (!want.empty() && want.count(pc) && (hit.insert(pc).second || std::getenv("ZWHEEL_LLE_HITPC_ALL")))
            std::printf("    [hitpc] 0x%08x r0=0x%08x r1=0x%08x r2=0x%08x lr=0x%08x\n", pc, r0, r1, r2, lr);
        if (!want.empty() && want.count(pc) && std::getenv("ZWHEEL_LLE_HITPC_REGS")) {   // r0..r12 e sp de cada HITPC
            static const int rg[] = {UC_ARM_REG_R0, UC_ARM_REG_R1, UC_ARM_REG_R2, UC_ARM_REG_R3, UC_ARM_REG_R4, UC_ARM_REG_R5, UC_ARM_REG_R6,
                                     UC_ARM_REG_R7, UC_ARM_REG_R8, UC_ARM_REG_R9, UC_ARM_REG_R10, UC_ARM_REG_R11, UC_ARM_REG_R12, UC_ARM_REG_SP};
            std::printf("      [regs]");
            for (int r : rg) { u32 v = 0; uc_reg_read(uc, r, &v); std::printf(" %x", v); }
            std::printf("\n");
        }
        if (!want.empty() && want.count(pc) && std::getenv("ZWHEEL_LLE_HITPC_MEM")) {   // 12 palavras em r0 e nos dois ponteiros [r0] e [r0+4]
            u32 w0[24] = {0}, wa[12] = {0}, wb[12] = {0};
            uc_mem_read(uc, r0, w0, sizeof(w0));
            if (w0[0] >= 0x2e000000u) uc_mem_read(uc, w0[0], wa, sizeof(wa));
            if (w0[1] >= 0x2e000000u) uc_mem_read(uc, w0[1], wb, sizeof(wb));
            std::printf("      [mem r0]  ");
            for (u32 v : w0) std::printf(" %x", v);
            std::printf("\n      [mem *r0] ");
            for (u32 v : wa) std::printf(" %x", v);
            std::printf("\n      [mem *r0+4]");
            for (u32 v : wb) std::printf(" %x", v);
            std::printf("\n");
        }
    }
    if (g_verbose && std::getenv("ZWHEEL_LLE_TRACE_ICM") && (pc == 0x11139C18u || pc == 0x11139C22u)) {
        // 0x11139C10: obj = thunk(); rc = obj->vtbl[5](obj, 0x101E7EC9, &out); a leitura de [out+0x10] depende de rc/out.
        u32 vt = 0, f5 = 0, outv = 0;
        uc_mem_read(uc, r0, &vt, 4);
        if (pc == 0x11139C18u && vt) uc_mem_read(uc, vt + 0x14u, &f5, 4);
        if (pc == 0x11139C22u) uc_mem_read(uc, sp, &outv, 4);
        if (pc == 0x11139C18u) std::printf("    [icm-obj] obj=0x%08x vtbl=0x%08x vt[5]=0x%08x\n", r0, vt, f5);
        else std::printf("    [icm-qi] rc=0x%08x [sp]=0x%08x\n", r0, outv);
    }
    if (g_verbose && std::getenv("ZWHEEL_LLE_TRACE_REG") && (lr & ~1u) >= 0x16000000u && (lr & ~1u) < 0x16090000u &&
        pc >= 0x11300000u && pc < 0x11430000u && r1 >= 0x2e000000u && r1 < 0x32000000u) {
        // Chamada do tectoy para widgets com r1 -> estrutura que contem ponteiro de codigo do tectoy: registro de tratador.
        u32 w[16] = {0};
        if (uc_mem_read(uc, r1, w, sizeof(w)) == UC_ERR_OK) {
            for (int i = 0; i < 16; ++i)
                if (w[i] >= 0x16000000u && w[i] < 0x16090000u) {
                    static std::set<std::pair<u32, u32>> seenr;
                    if (seenr.insert({pc, w[i]}).second)
                        std::printf("    [handler-reg] widgetfn=0x%08x this=0x%08x desc=0x%08x +0x%02x=fn 0x%08x (ctx +0x%02x=0x%08x) lr=0x%08x\n",
                                    pc, r0, r1, i * 4, w[i], (i + 1) * 4, w[(i + 1) & 15], lr);
                }
        }
    }
    if (pc >= 0x16000000u && pc < 0x16090000u && (lr & ~1u) >= 0x11300000u && (lr & ~1u) < 0x11430000u && g_verbose && std::getenv("ZWHEEL_LLE_TRACE_CB")) {
        static std::set<std::pair<u32, u32>> seen;
        if (seen.insert({lr, 0}).second && seen.size() < 200)
            std::printf("    [widget->tectoy] fn=0x%08x r0=0x%08x r1=0x%08x r2=0x%08x lr=0x%08x\n", pc, r0, r1, r2, lr);
    }
    if (pc == 0x1133EB14u && g_verbose && std::getenv("ZWHEEL_LLE_TRACE_KEYS")) {
        static int nk = 0;
        if (nk++ < 100000) std::printf("    [widget-he] this=0x%08x evt=0x%04x wp=0x%04x lr=0x%08x\n", r0, r1, r2, lr);
    }
    if (pc == 0x16086534u && g_verbose && std::getenv("ZWHEEL_LLE_TRACE_HID")) {
        std::printf("    [hid-ctor] shell=0x%08x out=0x%08x lr=0x%08x\n", r0, r1, lr);
    }
    if (pc == 0x1607051Cu && g_verbose && std::getenv("ZWHEEL_LLE_TRACE_STR")) {
        std::printf("    [show-msg] this=0x%08x id=%u lr=0x%08x\n", r0, r1, lr);
    }
    if (pc == 0x16079668u && g_verbose && std::getenv("ZWHEEL_LLE_TRACE_STR")) {
        // quem pediu a string: varre a pilha atras de enderecos de retorno no tectoy.mod
        u32 spv = 0, ids = 0;
        uc_reg_read(uc, UC_ARM_REG_SP, &spv);
        uc_reg_read(uc, UC_ARM_REG_R7, &ids);
        std::printf("    [str-caller] r7(id)=%u sp=0x%08x pilha:", ids, spv);
        for (u32 k = 0; k < 96; ++k) {
            u32 w = 0;
            uc_mem_read(uc, spv + k * 4u, &w, 4);
            if (w >= 0x16000000u && w < 0x160a0000u) std::printf(" +%u:%08x", k * 4u, w);
        }
        std::printf("\n");
    }
    if (pc == 0x113514CAu && g_verbose && std::getenv("ZWHEEL_LLE_TRACE_INVAL")) {   // raiz: apos acumular o retangulo sujo
        u32 r4v = 0, a24 = 0, a28 = 0, a2c = 0, rw = 0, rh = 0;
        uc_reg_read(uc, UC_ARM_REG_R4, &r4v);
        uc_mem_read(uc, r4v + 0x124u, &a24, 4);
        uc_mem_read(uc, r4v + 0x128u, &a28, 4);
        uc_mem_read(uc, r4v + 0xacu, &a2c, 4);
        uc_mem_read(uc, r4v + 0x120u, &rw, 4);
        std::printf("      [inval-raiz] this=0x%08x [+0x124]=0x%08x [+0x128]=0x%08x [+0xac]=0x%08x [+0x120]=0x%08x\n", r4v, a24, a28, a2c, rw);
        (void)rh;
    }
    if (pc == 0x1135153Eu && g_verbose) {   // raiz agenda o redesenho: shell->vtbl[11](shell, 0, &cb)
        u32 r4v = 0, r3v = 0, fnv = 0, usv = 0;
        uc_reg_read(uc, UC_ARM_REG_R4, &r4v);
        uc_reg_read(uc, UC_ARM_REG_R3, &r3v);
        uc_mem_read(uc, r2 + 0x10u, &fnv, 4);
        uc_mem_read(uc, r2 + 0x14u, &usv, 4);
        std::printf("    [raiz-agenda] shell=0x%08x fn_slot=0x%08x r1=%u r2(cb)=0x%08x cb+0x10=0x%08x cb+0x14=0x%08x\n", r0, r4v, r1, r2, fnv, usv);
        (void)r3v;
    }
    if (pc == 0x16013488u) { uc_reg_read(uc, UC_ARM_REG_R0, &g_stage_parent); }   // AddHandler(pai, HandlerDesc do palco): guarda o widget pai
    if (pc == 0x160671E8u && std::getenv("ZWHEEL_LLE_STAGE_KEYS")) {   // ZWHEEL_LLE_STAGE_KEYS="tick:tecla,..." chama o HandleEvent do palco (0x16065724: 0xE033 = slide anterior, 0xE034 = proximo) com r0 = estado do palco
        static int tk2 = 0;
        static bool in_call = false;
        if (!in_call) {
            ++tk2;
            u32 st = 0;
            uc_reg_read(uc, UC_ARM_REG_R0, &st);
            std::string sx(std::getenv("ZWHEEL_LLE_STAGE_KEYS"));
            size_t pos2 = 0;
            while (pos2 < sx.size()) {
                size_t end = sx.find(',', pos2);
                if (end == std::string::npos) end = sx.size();
                const std::string tok = sx.substr(pos2, end - pos2);
                pos2 = end + 1;
                char* q = nullptr;
                const int at = static_cast<int>(std::strtol(tok.c_str(), &q, 0));
                if (at != tk2 || !q || *q != ':') continue;
                const u32 key = static_cast<u32>(std::strtoul(q + 1, nullptr, 0));
                in_call = true;
                u32 fnk = 0x16065724u, objk = st;
                {   u32 root = 0, rvt = 0, rfn = 0, a580 = 0;
                    uc_mem_read(uc, h->p_applet + 0x24, &root, 4);
                    if (root) { uc_mem_read(uc, root, &rvt, 4); if (rvt) uc_mem_read(uc, rvt + 12, &rfn, 4); }
                    uc_mem_read(uc, h->p_applet + 0x3580, &a580, 4);
                    std::printf("    [stage-key] applet=0x%08x raiz[+0x24]=0x%08x vt=0x%08x HandleEvent=0x%08x [+0x3580]=0x%08x pai-do-palco=0x%08x\n", h->p_applet, root, rvt, rfn, a580, g_stage_parent); }
                if (g_stage_parent && !std::getenv("ZWHEEL_LLE_STAGE_KEYS_DIRECT") && !std::getenv("ZWHEEL_LLE_STAGE_KEYS_PARENT")) {   // padrao: entrega pelo HandleEvent (vtbl slot 3) do widget pai, o caminho do firmware
                    uc_mem_read(uc, g_stage_parent, &objk, 4);
                    u32 vt = objk; objk = g_stage_parent; fnk = 0;
                    if (vt) uc_mem_read(uc, vt + 12, &fnk, 4);
                    std::printf("    [stage-key] via pai=0x%08x vt=0x%08x fn=0x%08x\n", objk, vt, fnk);
                } else if (const char* pe = std::getenv("ZWHEEL_LLE_STAGE_KEYS_PARENT")) {   // 0xOBJ[:slot]: entrega a tecla pelo HandleEvent de um objeto (ex.: o pai do palco), nao direto ao tratador
                    char* e3 = nullptr;
                    objk = static_cast<u32>(std::strtoul(pe, &e3, 0));
                    const u32 slot = (e3 && *e3 == ':') ? static_cast<u32>(std::strtoul(e3 + 1, nullptr, 0)) : 4u;
                    u32 vt = 0; fnk = 0;
                    uc_mem_read(uc, objk, &vt, 4);
                    if (vt) uc_mem_read(uc, vt + 4 * slot, &fnk, 4);
                    std::printf("    [stage-key] via obj=0x%08x vt=0x%08x slot=%u fn=0x%08x\n", objk, vt, slot, fnk);
                }
                const u32 rc = fnk ? call_guest(h, fnk, objk, 0x100u, key, 0u) : 0xffffu;
                in_call = false;
                std::printf("    [stage-key] tick=%d estado=0x%08x tecla=0x%x rc=%u idx=", tk2, st, key, rc);
                u32 idx = 0;
                uc_mem_read(uc, st + 0x6c, &idx, 4);
                std::printf("%u\n", idx);
            }
        }
    }
    if (pc == 0x160671ECu && std::getenv("ZWHEEL_LLE_TICK_EVENTS")) {   // ZWHEEL_LLE_TICK_EVENTS="tick:evt:wp,..." entrega eventos ao applet no N-esimo tick do palco (o palco so existe depois da varredura da biblioteca)
        static int tk = 0;
        ++tk;
        std::string sx(std::getenv("ZWHEEL_LLE_TICK_EVENTS"));
        size_t pos2 = 0;
        while (pos2 < sx.size()) {
            size_t end = sx.find(',', pos2);
            if (end == std::string::npos) end = sx.size();
            const std::string tok = sx.substr(pos2, end - pos2);
            pos2 = end + 1;
            char* q = nullptr;
            const int at = static_cast<int>(std::strtol(tok.c_str(), &q, 0));
            if (at != tk || !q || *q != ':') continue;
            const u32 ev = static_cast<u32>(std::strtoul(q + 1, &q, 0));
            const u32 wp = (q && *q == ':') ? static_cast<u32>(std::strtoul(q + 1, nullptr, 0)) : 0u;
            const int d0 = h->draws, g0 = h->gl_calls;
            const u32 rc = call_guest(h, h->app_hevt, h->p_applet, ev, wp, 0);
            std::printf("    [tick-event] tick=%d evt=0x%x wp=0x%x rc=%u draws+%d gl+%d\n", tk, ev, wp, rc, h->draws - d0, h->gl_calls - g0);
        }
    }
    if (pc == 0x160671ECu && std::getenv("ZWHEEL_LLE_DRAW_ON_TICK")) {   // timer do palco: na N-esima vez, varre o vtbl do widget com Draw(this, canvas, 0, 0)
        static int ticks = 0;
        if (++ticks == std::atoi(std::getenv("ZWHEEL_LLE_DRAW_ON_TICK"))) {
            u32 w = 0, cv = 0, wvt = 0;
            uc_mem_read(uc, r0 + 0xcu, &w, 4);
            for (const auto& c : h->created) if (c.clsid == 0x01028e13u && c.obj && !cv) cv = c.obj;
            if (w) uc_mem_read(uc, w, &wvt, 4);
            std::printf("    [draw-tick] widget=0x%08x vt=0x%08x canvas=0x%08x\n", w, wvt, cv);
            const int g0 = h->gl_calls;
            for (u32 slot = 4; w && wvt && slot <= 30; ++slot) {
                u32 fn = 0;
                if (uc_mem_read(uc, wvt + slot * 4u, &fn, 4) != UC_ERR_OK || fn < 0x10000000u || fn >= 0x20000000u) continue;
                const int d0 = h->draws, gg = h->gl_calls;
                const u32 rc = call_guest(h, fn, w, cv, 0, 0);
                std::printf("    [draw-tick] slot=%2u fn=0x%08x rc=0x%08x draws+%d gl+%d\n", slot, fn, rc, h->draws - d0, h->gl_calls - gg);
            }
            std::printf("    [draw-tick] gl total +%d\n", h->gl_calls - g0);
        }
    }
    if (pc == 0x160671ECu && std::getenv("ZWHEEL_LLE_STAGE_DRAW")) {   // ZWHEEL_LLE_STAGE_DRAW=0xCB[:flag]: no tick N (ZWHEEL_LLE_STAGE_TICK, padrao 50) chama o callback de desenho do palco [[CB]+0](estado=[CB+8], 0, IBMP_OBJ, 0); com flag liga [estado+0x80]
        static int sticks = 0;
        const int want_tick = std::getenv("ZWHEEL_LLE_STAGE_TICK") ? std::atoi(std::getenv("ZWHEEL_LLE_STAGE_TICK")) : 50;
        if (++sticks == want_tick) {
            char* endp = nullptr;
            const u32 cb = static_cast<u32>(std::strtoul(std::getenv("ZWHEEL_LLE_STAGE_DRAW"), &endp, 0));
            const bool force = endp && *endp == ':';
            u32 vt = 0, fn = 0, st = 0;
            uc_mem_read(uc, cb, &vt, 4);
            uc_mem_read(uc, cb + 8, &st, 4);
            fn = vt;   // [CB] ja e o ponteiro da funcao de desenho (0x1606562C)
            if (force && st) { const u32 one = 1; uc_mem_write(uc, st + 0x80, &one, 4); }
            std::printf("    [stage-draw] cb=0x%08x fn=0x%08x estado=0x%08x\n", cb, fn, st);
            if (fn && st) {
                const int g0 = h->gl_calls, d0 = h->draws;
                const u32 rc = call_guest(h, fn, st, 0, IBMP_OBJ, 0);
                std::printf("    [stage-draw] rc=0x%08x gl+%d draws+%d\n", rc, h->gl_calls - g0, h->draws - d0);
            }
        }
    }
    if (pc == 0x1135BF9Au && g_verbose) {   // invalidacao: pai->vtbl[3](pai, widget, &rect, 0)
        u32 r4v = 0;
        uc_reg_read(uc, UC_ARM_REG_R4, &r4v);
        u32 fl = 0;
        uc_mem_read(uc, r0 + 0xecu, &fl, 4);
        std::printf("    [invalidate] pai=0x%08x fn=0x%08x widget=0x%08x rect@0x%08x lr=0x%08x flags_pai=0x%08x\n", r0, r4v, r1, r2, lr, fl);
    }
    if (g_cov_hi && pc >= g_cov_lo && pc < g_cov_hi) g_cov.insert(pc);
    if (pc == H_FREE_1 || pc == H_FREE_2) {
        if (std::getenv("ZWHEEL_LLE_FREE_HEAP")) {   // devolve o bloco a lista do seu tamanho (ignora ponteiros desconhecidos e duplos)
            const auto it = h->blk_size.find(r0);
            if (it != h->blk_size.end()) {
                auto& fl = h->free_blocks[it->second];
                if (std::find(fl.begin(), fl.end(), r0) == fl.end()) { fl.push_back(r0); h->freed_now.insert(r0); }
                else if (g_verbose && std::getenv("ZWHEEL_LLE_TRACE_UAF")) std::printf("    [uaf] FREE duplo de 0x%08x lr=0x%08x\n", r0, lr);
            }
        }
        finish(0);
        return;
    }
    // Chamadas ao SO por instrucao indefinida (`udf #0xfa55` em 0x11166E90 e, depois de
    // `mvn ip,#0xe3`, em 0x11166EAC): sem SO no harness, devolvem 0 (ZWHEEL_LLE_NO_UDF_SYSCALL=1 desliga).
    if ((pc == 0x11166E90u || pc == 0x11166EACu) && !std::getenv("ZWHEEL_LLE_NO_UDF_SYSCALL")) {
        finish(0);
        return;
    }
    if (pc == H_REALLOC) {
        const u32 sz = r1 & 0x7fffffffu;
        if (!sz) { finish(0); return; }
        const u32 dst = alloc_heap(h, sz);
        if (dst && r0) {
            std::vector<u8> tmp(sz > 65536u ? 65536u : sz, 0);
            uc_mem_read(uc, r0, tmp.data(), tmp.size());
            uc_mem_write(uc, dst, tmp.data(), tmp.size());
        }
        finish(dst);
        return;
    }
    if (pc == H_DBGPRINTF) {
        const std::string fmt = read_cstr(uc, r0);
        if (g_verbose && !fmt.empty()) {
            std::printf("    [DBG] %s", fmt.c_str());
            if (fmt.compare(0, 12, "*dbgprintf-%") != 0) std::printf("   (r1=%d lr=0x%08x)", static_cast<int>(r1), lr);
            std::printf("\n");
        }
        finish(0);
        return;
    }
    if (pc == H_GETAPPINSTANCE)    { finish(APPCTX_OBJ); return; }
    if (pc == H_GET_ACTIVE_ISHELL) { finish(ISHELL_OBJ); return; }
    if (pc == H_GETUPTIMEMS_1 || pc == H_GETUPTIMEMS_2) {
        if (!std::getenv("ZWHEEL_LLE_VCLOCK")) h->uptime += 4u;
        finish(h->uptime);
        return;
    }
    if (pc == K_MUTEX_1 || pc == K_MUTEX_2) { finish(0); return; }
    // Log de eventos de diagnostico do kernel (anel de 5 palavras por evento; cabeca/tamanho
    // em estruturas que o boot do SO inicializa e o harness nao executa). So diagnostico.
    if (pc == K_DIAG_EVENT) { finish(0); return; }
    // K_MUTEX_3 NAO e entrada de funcao: e a instrucao `bl 0x11166e50` no meio de
    // 0x1112fbd8 (lock). finish() voltava para lr (=0x1112fbfc, do bl anterior) e girava
    // para sempre; o correto e pular so essa instrucao.
    if (pc == K_MUTEX_3) {
        const u32 next = pc + 4u;
        uc_reg_write(uc, UC_ARM_REG_PC, &next);
        return;
    }
    if (pc == 0x1606BF24u || pc == 0x1606BF28u) {   // wp=2 de 0x7b0a: obj->vtbl[8](&spec, &pFont)
        u32 r3v = 0, spv = 0, outv = 0;
        uc_reg_read(uc, UC_ARM_REG_R3, &r3v);
        uc_reg_read(uc, UC_ARM_REG_SP, &spv);
        uc_mem_read(uc, spv + 8, &outv, 4);
        std::printf("    [get-font] %s obj/r0=0x%08x fn/r3=0x%08x r1=0x%08x [sp+8]=0x%08x\n",
                    pc == 0x1606BF24u ? "chamada" : "retorno", r0, r3v, r1, outv);
        if (pc == 0x1606BF28u && outv) {
            u32 vt0 = 0, vtw[12] = {0};
            uc_mem_read(uc, outv, &vt0, 4);
            uc_mem_read(uc, vt0, vtw, sizeof(vtw));
            u32 ow[8] = {0};
            uc_mem_read(uc, outv, ow, sizeof(ow));
            std::printf("    [get-font] obj@0x%08x:", outv);
            for (u32 x : ow) std::printf(" %08x", x);
            std::printf("\n");
            std::printf("    [get-font] obj[0]=0x%08x vtbl:", vt0);
            for (u32 x : vtw) std::printf(" %08x", x);
            std::printf("\n");
        }
    }
    if ((pc == 0x11349596u || pc == 0x113495a4u) && h->tx_n < 60) {   // widgets: QI do item -> GetText
        ++h->tx_n;
        u32 vt = 0, fn = 0, iid_lit = 0, vt2 = 0;
        uc_mem_read(uc, r0, &vt, 4);
        uc_mem_read(uc, vt + (pc == 0x11349596u ? 8u : 0x1cu), &fn, 4);
        uc_mem_read(uc, 0x1134963cu, &iid_lit, 4);
        (void)vt2;
        std::printf("    [item-text] %s obj=0x%08x vtbl=0x%08x fn=0x%08x r1=0x%08x\n",
                    pc == 0x11349596u ? "QI" : "GetText", r0, vt, fn, r1);
    }
    if (pc == 0x10E89240u && h->list_n < 30) {   // percorre lista ligada de timers do firmware
        ++h->list_n;
        u32 r6v = 0, glob = 0, n44 = 0, n3c = 0, r1v = 0;
        uc_reg_read(uc, UC_ARM_REG_R6, &r6v);
        uc_mem_read(uc, r6v, &glob, 4);
        uc_mem_read(uc, r0 + 0x44u, &n44, 4);
        uc_mem_read(uc, r0 + 0x3cu, &n3c, 4);
        uc_reg_read(uc, UC_ARM_REG_R1, &r1v);
        std::printf("    [timerlist] g=0x%08x node=0x%08x [+0x44]=0x%08x [+0x3c]=0x%08x\n", r6v, r0, n44, n3c);
        (void)glob; (void)r1v;
    }
    if (pc == 0x10C97310u && h->spin_n < 6) {   // conversao ticks->ms: divisor = [g+0xc]
        ++h->spin_n;
        u32 lit = 0, g = 0, den = 0;
        uc_mem_read(uc, 0x10c975a0u, &lit, 4);
        uc_mem_read(uc, lit + 0xcu, &den, 4);
        std::printf("    [ticks] literal=0x%08x [+0xc]=0x%08x (divisor) r0=0x%08x lr=0x%08x\n", lit, den, r0, lr);
        (void)g;
    }
    if (pc == 0x101D8096u) {   // ERR_FATAL do firmware: imprime "<tipo> <mensagem>" e sai por semihosting
        u32 r4v = 0, r5v = 0;
        uc_reg_read(uc, UC_ARM_REG_R4, &r4v);
        uc_reg_read(uc, UC_ARM_REG_R5, &r5v);
        std::printf("    [ERR_FATAL] r5='%s' r4='%s' (lr empilhado: ver [FAULT])\n",
                    read_cstr(uc, r5v).substr(0, 100).c_str(), read_cstr(uc, r4v).substr(0, 160).c_str());
    }
    if (pc == 0x1112FC0Cu && h->spin_n < 3) {
        ++h->spin_n;
        u32 a = 0, b = 0, ap = 0, bp = 0;
        uc_mem_read(uc, 0x1112fc44u, &a, 4);
        uc_mem_read(uc, 0x1112fc48u, &b, 4);
        uc_mem_read(uc, a, &ap, 4);
        uc_mem_read(uc, b, &bp, 4);
        std::printf("    [lock-tables] [0x1112fc44]=0x%08x -> 0x%08x ; [0x1112fc48]=0x%08x -> 0x%08x\n", a, ap, b, bp);
    }
    if (pc == 0x1112FC04u && h->spin_log < 1) {   // despeja o codigo REAL em memoria
        ++h->spin_log;
        u32 w[20] = {0};
        uc_mem_read(uc, 0x1112fbf0u, w, sizeof(w));
        std::printf("    [spin-code] 0x1112fbf0:");
        for (u32 x : w) std::printf(" %08x", x);
        std::printf("\n    [spin-regs] r0=0x%08x r1=0x%08x r2=0x%08x r3=0x%08x\n", r0, r1, r2, r3);
        u32 cpsr = 0; uc_reg_read(uc, UC_ARM_REG_CPSR, &cpsr);
        std::printf("    [spin-cpsr] 0x%08x (T=%u)\n", cpsr, (cpsr >> 5) & 1u);
    }
    if (pc >= 0x1112FBF8u && pc <= 0x1112FC10u && h->spin_n < 24 && h->spin_log >= 1) {
        ++h->spin_n;
        u32 ipv = 0, cp = 0;
        uc_reg_read(uc, UC_ARM_REG_R12, &ipv);
        uc_reg_read(uc, UC_ARM_REG_CPSR, &cp);
        std::printf("    [spin-step] pc=0x%08x r0=0x%08x ip=0x%08x cpsr=0x%08x lr=0x%08x\n", pc, r0, ipv, cp, lr);
    }
    if (pc == 0x1112FC34u && h->spin_log < 6) {   // spinlock do firmware: swp r3,r2,[r1]; cmp r3,#0
        ++h->spin_log;
        u32 r6v = 0, sp0 = 0, caller = 0;
        uc_reg_read(uc, UC_ARM_REG_R6, &r6v);
        uc_reg_read(uc, UC_ARM_REG_SP, &sp0);
        uc_mem_read(uc, sp0 + 0x20, &caller, 4);   // lr empilhado por push {r0-r6,ip,lr}
        std::printf("    [spinlock] lock#%u addr=0x%08x valor_anterior=%u chamador=0x%08x\n", r6v, r1, r3, caller);
    }
    if (pc == 0x1041C30Eu && !std::getenv("ZWHEEL_LLE_NO_SVC6")) {
        // svc #6 do stub 0x1041C308 ("mov ip,sp; mov sp,r4; mov lr,pc; svc #6"): troca de
        // pilha para o modo supervisor com ip = pilha antiga. O harness nao tem SO: devolve
        // 0 e restaura a pilha (r4 vem de um TCB nulo, 0xffffffe0, e derrubava o ctor do ICM).
        u32 ipv = 0;
        uc_reg_read(uc, UC_ARM_REG_R12, &ipv);
        uc_reg_write(uc, UC_ARM_REG_SP, &ipv);
        u32 z = 0;
        uc_reg_write(uc, UC_ARM_REG_R0, &z);
        u32 npc = 0x1041C311u;
        uc_reg_write(uc, UC_ARM_REG_PC, &npc);
        return;
    }
    if (pc == 0x1041C308u) {   // stub de syscall do firmware: mov ip,sp; mov sp,r4; mov lr,pc; svc #6
        static int svc_n = 0;
        if (svc_n++ < 4) {
            u32 r4v = 0, r5v = 0, spv = 0, ipv = 0;
            uc_reg_read(uc, UC_ARM_REG_R4, &r4v);
            uc_reg_read(uc, UC_ARM_REG_R5, &r5v);
            uc_reg_read(uc, UC_ARM_REG_SP, &spv);
            uc_reg_read(uc, UC_ARM_REG_R12, &ipv);
            std::printf("    [svc6-stub] lr=0x%08x r0=0x%08x r1=0x%08x r2=0x%08x r3=0x%08x r4=0x%08x r5=0x%08x sp=0x%08x\n",
                        lr, r0, r1, r2, r3, r4v, r5v, spv);
            u32 sw[6] = {0};
            uc_mem_read(uc, spv, sw, sizeof(sw));
            std::printf("    [svc6-stub] pilha: %08x %08x %08x %08x %08x %08x\n", sw[0], sw[1], sw[2], sw[3], sw[4], sw[5]);
        }
    }
    if (h->win_on) {   // janela de rastreio de saltos (ZWHEEL_LLE_TRACE_CTOR)
        static const bool all = std::getenv("ZWHEEL_LLE_TRACE_ALL") != nullptr;
        if ((all || (pc != h->win_prev + 4u && pc != h->win_prev + 2u)) && pc < TRAMP_BASE) {
            h->win_log[h->win_n++ % 20000u] = {h->win_prev, pc};
        }
        h->win_prev = pc;
    }
    if (pc >= 0x16000000u && pc < 0x16090000u) {
        if (pc != h->prev_pc + 4u && pc != h->prev_pc + 2u) {
            h->tail[h->tail_n++ % 64u] = (h->prev_pc << 0) ; // origem
            h->tail[h->tail_n++ % 64u] = pc;                 // destino
        }
        h->prev_pc = pc;
    }
    if (pc == 0x1606C7BCu) {
        std::printf("    [surface-ret] rc=0x%08x (0 = ok)\n", r0);
    }
    if (pc >= 0x16001910u && pc < 0x16001b20u && std::getenv("ZWHEEL_LLE_TRACE_AVF") &&
        h->avf_log < 120) {
        if (pc != h->avf_prev + 4u) {
            ++h->avf_log;
            std::printf("    [avf] %x>%x r0=0x%08x\n", h->avf_prev - 0x16000000u, pc - 0x16000000u, r0);
        }
        h->avf_prev = pc;
    }
    if (pc == 0x16063DDCu) {   // retorno de IMedia::SetMediaData em SoundManager.c
        u32 o = 0, vt = 0, fn = 0, r4v = 0;
        uc_reg_read(uc, UC_ARM_REG_SP, &r4v);
        uc_mem_read(uc, r4v + 0x1c, &o, 4);
        if (o) { uc_mem_read(uc, o, &vt, 4); uc_mem_read(uc, vt + 0xc, &fn, 4); }
        std::printf("    [setmediadata] rc=%u obj=0x%08x vt=0x%08x fn=0x%08x\n", r0, o, vt, fn);
    }
    // Caminho de UI em tectoy+0xBB80: pontos de decisao (erro x sucesso).
    if (pc == 0x1600BB80u || pc == 0x1600BBE0u || pc == 0x1600BC14u || pc == 0x1600BC24u ||
        pc == 0x1600BED0u) {
        const char* nm = pc == 0x1600BB80u ? "entrada" : pc == 0x1600BBE0u ? "ERRO create"
                       : pc == 0x1600BC14u ? "create ok -> 0xbed0" : pc == 0x1600BC24u
                       ? "ERRO 0xbed0" : "0xbed0";
        u32 r5v = 0;
        uc_reg_read(uc, UC_ARM_REG_R5, &r5v);
        std::printf("    [ui-bb80] %-20s r0=0x%08x r1=0x%08x r5=0x%08x lr=0x%08x\n", nm, r0, r1, r5v, lr);
    }
    // Construtor da superficie do applet (tectoy+0x652FC): quem chama e com que
    // argumentos. r4 no corpo = objeto de superficie (nao o form).
    if (pc == 0x160652FCu && h->surface_ctor_log < 6) {
        u32 spv = 0;
        uc_reg_read(uc, UC_ARM_REG_SP, &spv);
        ++h->surface_ctor_log;
        std::printf("    [surface-ctor] this=0x%08x r1=0x%08x r2=0x%08x r3=0x%08x lr=0x%08x sp=0x%08x\n",
                    r0, r1, r2, r3, lr, spv);
    }
    // Ponto de desenho do applet: bx r2 com r2=[vtable+0x40] do objeto em [r4+4].
    if (pc == 0x16065394u) {
        u32 o4 = 0, vt = 0, cal = 0, r4v = 0;
        uc_reg_read(uc, UC_ARM_REG_R4, &r4v);
        uc_mem_read(uc, r4v + 4, &o4, 4);
        if (o4 && uc_mem_read(uc, o4, &vt, 4) == UC_ERR_OK) uc_mem_read(uc, vt + 0x40, &cal, 4);
        std::printf("    [draw-site] obj=[r4+4]=0x%08x vt=0x%08x slot16=0x%08x sp=0x%08x r5=0x%08x\n",
                    o4, vt, cal, r1, r0);
    }

    // ---------------- Objetos de plataforma ----------------
    if (pc < TRAMP_BASE || pc >= TRAMP_BASE + 4864u) return;   // 1216 trampolins (IHID comeca em 1024, IDEV em 1088)
    const u32 idx = (pc - TRAMP_BASE) / 4u;

    if (idx >= fam_base(F_IEGL) && idx < fam_base(F_IEGL) + kGlSize) {
        const u32 gslot = idx - fam_base(F_IEGL);
        ++h->gl_calls;
        { auto& e = h->egl_slot_hits[gslot]; if (!e.first++) e.second = lr; }
        if (gslot == 8 && g_verbose) std::printf("    [egl8] r0=0x%x r1=0x%x r2=0x%x r3=0x%x lr=0x%08x\n", r0, r1, r2, r3, lr);
        if (gslot == 8 && !std::getenv("ZWHEEL_LLE_EGL_OLD8")) {   // eglGetProcAddress(nome) (wiki F5-video: GetProcAddress=8): sem entradas, devolve NULL (o tectoy trata a falha)
            finish(0);
            return;
        }
        if (gslot == 8 && !std::getenv("ZWHEEL_LLE_NO_EGL_SIZE") && r3 >= 0x10000000u && (r2 == 0x3057u || r2 == 0x3056u)) {   // eglQuerySurface(dpy, surf, EGL_WIDTH/EGL_HEIGHT, &v): 640x480
            const u32 v = r2 == 0x3057u ? 640u : 480u;
            uc_mem_write(uc, r3, &v, 4);
            finish(1);
            return;
        }
        if (gslot == 7 && !std::getenv("ZWHEEL_LLE_EGL_OLD7")) {   // eglQueryString(dpy, name): devolve ponteiro de texto (o tectoy chama STRSTR no resultado de EGL_EXTENSIONS 0x3055)
            static u32 s_str = 0;
            if (!s_str) {
                s_str = alloc_heap(h, 512u);
                const char txt[] = "EGL_QUALCOMM_color_buffer EGL_QUALCOMM_get_color_buffer EGL_EXT_swap_control EGL_QUALCOMM_surface_scale EGL_QUALCOMM_surface_rotate EGL_QUALCOMM_surface_transparency EGL_QUALCOMM_surface_color_key EGL_QUALCOMM_surface_overlay";   // lista da wiki F5-video (nomes exatos dos tokens: suposicao)
                uc_mem_write(uc, s_str, txt, sizeof(txt));
            }
            finish(s_str);
            return;
        }
        if (gslot == 6 || gslot == 7 || gslot == 24) { poke(r2, 1); poke(r3, 1); }
        finish(1);
        return;
    }
    if (idx >= fam_base(F_IGL) && idx < fam_base(F_IEGL)) {
        ++h->gl_calls;
        { auto& e = h->gl_slot_hits[idx - fam_base(F_IGL)]; if (!e.first++) e.second = lr; }
        if (std::getenv("ZWHEEL_LLE_GL_FRAMEHASH")) {   // hash das matrizes por quadro (glClear delimita); imprime quando muda
            static uint64_t fh = 1469598103934665603ull, last = 0;
            static int fno = -1;
            const u32 sl = idx - fam_base(F_IGL);
            auto mix = [&](u32 v) { fh = (fh ^ v) * 1099511628211ull; };
            if (sl == 7) {   // glClear
                if (fno >= 0 && fh != last) { std::printf("    [frame-hash] quadro=%d uptime=%u hash=%016llx\n", fno, h->uptime, static_cast<unsigned long long>(fh)); last = fh; }
                ++fno; fh = 1469598103934665603ull;
            } else if (std::getenv("ZWHEEL_LLE_FH_ROT") && (sl == 63 || sl == 77) && fno >= 4797 && fno < 4803) {   // imprime Rotatex/Translatex dos quadros 4797..4802
                std::printf("    [fh-%s] quadro=%d %d %d %d %d\n", sl == 63 ? "rot" : "tr", fno, static_cast<int>(r0), static_cast<int>(r1), static_cast<int>(r2), static_cast<int>(r3));
                mix(r0); mix(r1); mix(r2); mix(r3);
            } else if (sl == 52 || sl == 47 || sl == 77 || sl == 63 || sl == 65 /* MultMatrixx, LoadMatrixx, Translatex, Rotatex, Scalex */) {
                u32 w[16] = {0};
                if ((sl == 52 || sl == 47) && r0) uc_mem_read(uc, r0, w, sizeof(w));
                for (u32 v : w) mix(v);
                mix(r0); mix(r1); mix(r2); mix(r3);
            }
        }
        if (const char* gd = std::getenv("ZWHEEL_LLE_GL_DUMP")) {   // despejo completo do fluxo GL (ver gl_dump_call)
            if (!g_gl_ev) { g_gl_dir = gd; std::system(("mkdir -p '" + g_gl_dir + "'").c_str()); g_gl_ev = std::fopen((g_gl_dir + "/events.jsonl").c_str(), "w"); }
            gl_dump_call(uc, gl_name(idx - fam_base(F_IGL)), idx - fam_base(F_IGL), r0, r1, r2, r3, sp, lr);
        }
        if (const char* gt = std::getenv("ZWHEEL_LLE_GL_TRACE")) {   // ZWHEEL_LLE_GL_TRACE=N: primeiras N chamadas GL com argumentos (r1..r3, pilha)
            static int gl_traced = 0;
            if (gl_traced < std::atoi(gt)) {
                ++gl_traced;
                u32 st[4] = {0, 0, 0, 0};
                uc_mem_read(uc, sp, st, 16);
                std::printf("    [gl-call] #%d %s(0x%x, 0x%x, 0x%x, 0x%x, sp=[0x%x 0x%x 0x%x 0x%x]) slot=%u lr=0x%08x\n", gl_traced, gl_name(idx - fam_base(F_IGL)), r0, r1, r2, r3, st[0], st[1], st[2], st[3], idx - fam_base(F_IGL), lr);
            }
        }
        if (idx - fam_base(F_IGL) == 36u && r0 && r0 <= 4096u && r1 && !std::getenv("ZWHEEL_LLE_NO_GL_IDS")) {   // glGenTextures(n, ids): ids sequenciais
            static u32 next_tex = 1;
            for (u32 i = 0; i < r0; ++i) { const u32 v = next_tex++; uc_mem_write(uc, r1 + 4 * i, &v, 4); }
            finish(0);
            return;
        }
        if (idx - fam_base(F_IGL) == 38u && r1 && !std::getenv("ZWHEEL_LLE_NO_GL_IDS")) {   // glGetIntegerv(pname, out): limites
            u32 v = 0;
            if (r0 == 0x0D33u) v = 1024;          // GL_MAX_TEXTURE_SIZE
            else if (r0 == 0x0D3Au) v = 1024;     // GL_MAX_VIEWPORT_DIMS
            else if (r0 == 0x84E2u) v = 2;        // GL_MAX_TEXTURE_UNITS
            else if (r0 == 0x86A2u) v = 0;        // GL_NUM_COMPRESSED_TEXTURE_FORMATS
            if (g_verbose) std::printf("    [glGetIntegerv] pname=0x%x -> %u\n", r0, v);
            uc_mem_write(uc, r1, &v, 4);
            finish(0);
            return;
        }
        if (idx - fam_base(F_IGL) == 39u) {   // glGetString(name): 0x1F00 vendor, 0x1F01 renderer, 0x1F02 version, 0x1F03 extensions
            static std::map<u32, u32> strs;
            auto it = strs.find(r1);
            if (it == strs.end()) {
                // Valores do console real (dump de hardware da wiki F5-video): vendor, renderer, versao e extensoes anunciadas.
                const char* txt = r1 == 0x1f00u ? "QUALCOMM" : r1 == 0x1f01u ? "Q3Dimension MSM7500 01.02.37 0 4.0.0" : r1 == 0x1f02u ? "OpenGL ES 1.0-CM"
                    : "GL_ARB_texture_env_combine GL_ARB_texture_env_crossbar GL_ARB_texture_env_dot3 GL_ARB_texture_mirrored_repeat GL_ARB_vertex_buffer_object "
                      "GL_ATI_extended_texture_coordinate_data_formats GL_ATI_imageon_misc GL_ATI_texture_compression_atitc GL_EXT_blend_equation_separate "
                      "GL_EXT_blend_func_separate GL_EXT_blend_minmax GL_EXT_blend_subtract GL_EXT_stencil_wrap GL_OES_byte_coordinates "
                      "GL_OES_compressed_paletted_texture GL_OES_draw_texture GL_OES_fixed_point GL_OES_matrix_palette GL_OES_point_size_array "
                      "GL_OES_point_sprite GL_OES_read_format GL_OES_single_precision GL_OES_vertex_buffer_object GL_QUALCOMM_vertex_buffer_object";
                const u32 sa = alloc_heap(h, 1024u);
                uc_mem_write(uc, sa, txt, std::strlen(txt) + 1);
                it = strs.emplace(r1, sa).first;
            }
            finish(it->second);
            return;
        }
        finish(0);
        return;
    }

    const int fam  = static_cast<int>(idx / kStride);
    const u32 raw_slot = idx % kStride;
    // Os widgets (forms/widgets/btfe, que usam o IDisplay do firmware) indexam um a menos que o
    // mapeamento "SDK+2" do stub: DrawRect = 5 (r2 = RGB_NONE, r3 = preenchimento), Update = 7
    // (uma chamada por repintura), SetClipRect = 18, GetClipRect = 19. Os slots 5..19 sao tratados
    // como 6..20 e o slot 4 com r1 pequeno (fonte) como DrawText. ZWHEEL_LLE_DISPLAY_NOSHIFT=1
    // volta ao mapeamento antigo. Os contadores de INFO usam o slot cru.
    const u32 slot = (fam == F_IDISPLAY && !std::getenv("ZWHEEL_LLE_DISPLAY_NOSHIFT"))
                         ? ((raw_slot >= 5 && raw_slot <= 19) ? raw_slot + 1u
                            : (raw_slot == 4 && r1 < 0x10000000u) ? 5u : raw_slot)
                         : raw_slot;
    if (fam == F_IDISPLAY) ++h->disp_slots[static_cast<int>(raw_slot)];
    if ((fam == F_IDISPLAY || fam == F_IBITMAP || fam == F_IFONT || fam == F_IIMG) && g_verbose && std::getenv("ZWHEEL_LLE_TRACE_BTFE") &&
        ((lr >= 0x10A00000u && lr < 0x10A60000u) || (lr >= 0x11300000u && lr < 0x11400000u && fam != F_IDISPLAY))) {
        static int nb = 0;
        if (nb++ < 120)
            std::printf("    [btfe-call] fam=%d slot=%u r1=0x%08x r2=0x%08x r3=0x%08x lr=0x%08x\n", fam, raw_slot, r1, r2, r3, lr);
    }
    if (fam == F_IBITMAP) ++h->bmp_slots[static_cast<int>(slot)];
    {   // sentinela: a vtable dos objetos nativos nao pode ser apagada por ninguem
        static bool warned = false;
        u32 w0 = IDISP_VT;
        uc_mem_read(h->uc, IDISP_OBJ, &w0, 4);
        if (w0 != IDISP_VT && !warned) {
            warned = true;
            u32 lrv = 0;
            uc_reg_read(h->uc, UC_ARM_REG_LR, &lrv);
            std::printf("    [SENTINELA] [IDISP_OBJ]=0x%08x (esperado 0x%08x) ao despachar fam=%d slot=%u lr=0x%08x\n",
                        w0, IDISP_VT, static_cast<int>(fam), static_cast<unsigned>(slot), lrv);
        }
    }
    if (fam == F_IFONT) ++h->font_slots[static_cast<int>(slot)];
    if (fam == F_ISHELL)   ++h->shell_slots[static_cast<int>(slot)];
    if (fam == F_ISHELL && (slot == 21) && h->shell_slot_log < 400) {
        ++h->shell_slot_log;
        std::printf("    [shell-slot%d] r0=0x%08x r1=0x%08x r2=0x%08x r3=0x%08x lr=0x%08x\n",
                    static_cast<int>(slot), r0, r1, r2, r3, lr);
    }
    if (slot == 16u && std::getenv("ZWHEEL_LLE_ICM_RETRY") && h->trace16 < 12) {
        ++h->trace16;
        std::printf("    [slot16] fam=%d pc=0x%08x r0=0x%08x r1=0x%08x r2=0x%08x r3=0x%08x lr=0x%08x\n",
                    fam, pc, r0, r1, r2, r3, lr);
    }
    u32 out = 0;
    ++h->call_hist[static_cast<u32>(fam) * 100u + slot];

    switch (fam) {
        case F_ISHELL: {
            if (slot <= 1) { out = 1; break; }
            if (slot == 2) {   // CreateInstance(this, AEECLSID clsid=r1, void** ppObj=r2)
                ++h->clsid_calls[r1];
                if ((r1 == 0x01011810u || r1 == 0x01006c05u || r1 == 0x01001011u) && g_verbose) {
                    std::printf("    [OEM-req] clsid=0x%08x lr=0x%08x ppObj=0x%08x\n", r1, lr, r2);
                }
                if (r1 == 0x0102fa3eu && g_verbose && h->fa3e_log < 8) {
                    ++h->fa3e_log;
                    std::printf("    [0x0102fa3e #%d] lr=0x%08x ppObj=0x%08x\n", h->fa3e_log, lr, r2);
                }
                if (g_verbose) {
                    std::printf("    [CreateInstance] clsid=0x%08x ppObj=0x%08x\n", r1, r2);
                }
                const u32 clsid = r1;
                // AEE: *ppObj sai NULL quando a criacao falha. Sem isso, um
                // ponteiro velho do slot do chamador sobrevive e o applet usa
                // objeto errado (provoca chamada de slot com assinatura trocada).
                poke(r2, 0);
                if (h->clsids_seen.size() < 200) h->clsids_seen.push_back(clsid);
#if ZEEBO_ZWHEEL_BOOT_MUTANT_SWAP_HEAP_FILEMGR
                if (clsid == 0x01001002u) { poke(r2, IFMGR_OBJ); out = 0; break; }
                if (clsid == 0x01001003u) { poke(r2, IHEAP_OBJ); out = 0; break; }
#endif
                // Núcleo do shell: essas três classes são do próprio shell, não de módulo.
                if (clsid == 0x01001001u || clsid == 0x0100102bu) { poke(r2, IDISP_OBJ);  out = 0; break; }
                if (clsid == 0x01001003u) { poke(r2, IFMGR_OBJ);  out = 0; break; }
                if (clsid == 0x01001002u) { poke(r2, IHEAP_OBJ);  out = 0; break; }
                // Ordem do shell real: módulos primeiro; stub só para o que nenhum
                // módulo de ROM implementa (HID, overlay etc.).
                {
                    bool xok = false;
#if !ZEEBO_ZWHEEL_BOOT_MUTANT_NO_XIP_DELEGATION
                    // Cada módulo recebe um ppObj PRÓPRIO (scratch): módulo que não
                    // implementa a classe escreve NULL no ppObj, e passar o do
                    // chamador fazia esse NULL apagar o slot do applet.
                    // Módulo que não implementa a classe escreve NULL no ppObj que
                    // recebe, então a busca usa um scratch por módulo (e por
                    // profundidade) e só copia para o chamador no sucesso — é o
                    // comportamento do shell real. ZWHEEL_LLE_LEGACY_PPOBJ=1 volta
                    // ao comportamento antigo (passar o ppObj do chamador).
                    const bool use_probe = std::getenv("ZWHEEL_LLE_LEGACY_PPOBJ") == nullptr;
                    // Um scratch por profundidade: o CreateInstance de um modulo pode
                    // chamar outro CreateInstance, e um scratch unico fazia o valor de
                    // dentro sobrescrever o de fora.
                    const u32 probe = 0x2f003000u + 16u * static_cast<u32>(h->probe_depth % 16);
                    if (use_probe) ++h->probe_depth;   // pagina de trampolins, livre do stack do guest
                    for (const auto& m : h->mods) {
                        if (!m.p_module || !m.ci_fn) continue;
                        const u32 zero0 = 0;
                        u32 out_va = r2;
                        if (use_probe) {
                            uc_mem_write(uc, probe, &zero0, 4);
                            out_va = probe;
                            h->probe_va = probe;
                        }
                        const u32 rc = call_guest(h, m.ci_fn, m.p_module, ISHELL_OBJ, clsid, out_va);
                        u32 got = 0;
                        uc_mem_read(uc, out_va, &got, 4);
                        if (rc != 0 && got && h->mod_rc_log < 12) {
                            ++h->mod_rc_log;
                            std::printf("    [mod-rc] %s clsid=0x%08x rc=0x%08x obj=0x%08x\n",
                                        m.stem.c_str(), clsid, rc, got);
                        }
                        h->probe_va = 0;
                        if (const char* tc = std::getenv("ZWHEEL_LLE_TRACE_CLS")) {
                            if (static_cast<u32>(std::strtoul(tc, nullptr, 0)) == clsid) {
                                std::printf("    [trace-cls] modulo=%-9s rc=0x%08x obj=0x%08x\n",
                                            m.stem.c_str(), rc, got);
                            }
                        }
                        if (rc == 0 && got) {
                            poke(r2, got);
                            u32 ovt = 0;
                            uc_mem_read(uc, got, &ovt, 4);
                            if (h->created.size() < 400) {
                                h->created.push_back({clsid, got, ovt, m.stem});
                            }
                            out = 0;
                            xok = true;
                            break;
                        }
                    }
                    if (use_probe) --h->probe_depth;
#endif
                    if (xok) break;
                }
                // Classes OEM que vivem no núcleo do firmware (não em .mod): o
                // construtor real está em APPS e recebe (pIShell, clsid, ppObj).
                if (clsid == 0x01006c05u) {   // ZEEBOMCP
                    out = call_guest(h, 0x11085cb9u, ISHELL_OBJ, clsid, r2, 0);
                    u32 got = 0; uc_mem_read(uc, r2, &got, 4);
                    if (got && h->created.size() < 400) {
                        u32 ovt = 0; uc_mem_read(uc, got, &ovt, 4);
                        h->created.push_back({clsid, got, ovt, "APPS"});
                    }
                    if (g_verbose) std::printf("    [OEM] ZEEBOMCP rc=0x%08x obj=0x%08x\n", out, got);
                    break;
                }
                if (clsid == 0x01011810u) {   // ICM
                    out = call_guest(h, 0x10ca68d1u, ISHELL_OBJ, clsid, r2, 0);
                    u32 got = 0; uc_mem_read(uc, r2, &got, 4);
                    // O ctor do ICM devolve 0 sem objeto quando chamado durante o
                    // boot, mas funciona em qualquer ppObj depois. Se a primeira
                    // tentativa nao produz objeto, tenta de novo: se o objeto
                    // aparecer, o problema e estado, nao endereco.
                    if (!got && !std::getenv("ZWHEEL_LLE_NO_ICM_RETRY")) {
                        for (int t = 0; t < 2 && !got; ++t) {
                            out = call_guest(h, 0x10ca68d1u, ISHELL_OBJ, clsid, r2, 0);
                            uc_mem_read(uc, r2, &got, 4);
                        }
                        std::printf("    [icm-retry] obj=0x%08x rc=0x%08x\n", got, out);
                    }
                    if (got && h->created.size() < 400) {
                        u32 ovt = 0; uc_mem_read(uc, got, &ovt, 4);
                        h->created.push_back({clsid, got, ovt, "APPS"});
                    }
                    if (g_verbose) std::printf("    [OEM] ICM rc=0x%08x obj=0x%08x\n", out, got);
                    break;
                }
                if (clsid == 0x01001011u) {   // IConfig (construtor real em APPS)
                    out = call_guest(h, 0x112f2aa9u, ISHELL_OBJ, clsid, r2, 0);
                    break;
                }
                if (clsid == 0x0100104fu) { poke(r2, IHIST_OBJ);  out = 0; break; }
                if (clsid == 0x0106c411u && !std::getenv("ZWHEEL_LLE_NO_HID")) { poke(r2, IHID_OBJ); out = 0; break; }
                if (clsid == 0x01012786u || clsid == 0x01012787u || clsid == 0x01012788u) {
                    poke(r2, IFONT_OBJ); out = 0; break;
                }
                if (clsid == 0x0102fa3eu || clsid == 0x01041207u) { poke(r2, ISCB_OBJ); out = 0; break; }
                if (clsid == 0x0102eb51u || (clsid == 0x0102f679u && std::getenv("ZWHEEL_LLE_LEGACY_GL_CLSIDS")) || clsid == 0x010127d4u) {
                    poke(r2, IGL_OBJ); out = 0; break;
                }
                if (clsid == 0x0102eb52u || ((clsid == 0x01030852u || clsid == 0x0102f681u) && std::getenv("ZWHEEL_LLE_LEGACY_GL_CLSIDS"))) {
                    poke(r2, IEGL_OBJ); out = 0; break;
                }
                // Tabela de classes do firmware (APPS 0x10C3A020..): registros de 16
                // bytes {clsid, flags, 0, ctor}. Classes sem .mod que o titulo pede
                // (ex.: controle de sistema 0x01006C02) tem construtor aqui.
                {
                    u32 ctor = 0;
                    // Duas regioes com o mesmo formato de registro: classes de
                    // sistema (0x10C3A018) e classes de midia (0x113CD9F8).
                    // 3a regiao (0x10E24068: 0x0102F67B/0x0102F67C com o mesmo ctor 0x103E20F5).
                    const u32 regions[3][2] = {{0x10c3a018u, 0x10c3a800u}, {0x113cd9f8u, 0x113cdb80u}, {0x10e23c08u, 0x10e24400u}};
                    for (const auto& rg : regions) {
                        for (u32 a = rg[0]; a < rg[1] && !ctor; a += 16u) {
                            u32 rec[4] = {0, 0, 0, 0};
                            if (uc_mem_read(uc, a, rec, 16) != UC_ERR_OK) break;
                            if (rec[0] == clsid && (rec[3] & 1u)) ctor = rec[3];
                        }
                    }
                    // Classes de plataforma que exigem o SO inteiro (timers/tarefas do kernel): o
                    // construtor entra numa recursao do firmware sem devolver objeto. Respondem
                    // ECLASSNOTSUPPORT (20), como num aparelho sem o recurso, a menos que
                    // ZWHEEL_LLE_RUN_OS_CTORS=1 force o construtor real.
                    if (ctor && clsid == 0x01006c01u && std::getenv("ZWHEEL_LLE_SIM_STUB")) {   // AEECLSID_LCT_SIMCARDCTL: objeto nulo (todo metodo devolve 0 = SIM valido, 0x16068544)
                        poke(r2, IMED_OBJ);
                        out = 0;
                        std::printf("    [class-table] clsid=0x%08x -> objeto nulo (ZWHEEL_LLE_SIM_STUB)\n", clsid);
                        break;
                    }
                    if (ctor && (clsid == 0x01011811u || clsid == 0x01006c01u) &&
                        !std::getenv("ZWHEEL_LLE_RUN_OS_CTORS")) {
                        const u32 z1 = 0;
                        uc_mem_write(uc, r2, &z1, 4);
                        out = 20;
                        std::printf("    [class-table] clsid=0x%08x -> ECLASSNOTSUPPORT (ctor do SO nao executado)\n", clsid);
                        break;
                    }
                    if (ctor && clsid == 0x0100550du && !std::getenv("ZWHEEL_LLE_REAL_MEDIA")) {
                        poke(r2, IMED_OBJ);
                        out = 0;
                        std::printf("    [class-table] clsid=0x%08x -> IMedia nativo (audio nao emulado)\n", clsid);
                        break;
                    }
                    if (ctor) {
                        const u32 z0 = 0;
                        uc_mem_write(uc, r2, &z0, 4);
                        const char* tc = std::getenv("ZWHEEL_LLE_TRACE_CTOR");
                        const bool wtrace = tc && static_cast<u32>(std::strtoul(tc, nullptr, 0)) == clsid;
                        if (wtrace) { h->win_on = true; h->win_n = 0; h->win_prev = 0; }
                        out = call_guest(h, ctor, ISHELL_OBJ, clsid, r2, 0);
                        if (wtrace) {
                            h->win_on = false;
                            std::printf("    [ctor-trace] clsid=0x%08x saltos:", clsid);
                            // Mostra os saltos ANTES do primeiro 0x10E89230 (entrada do percorredor da lista).
                            u32 stop = h->win_n > 20000u ? 20000u : h->win_n;
                            for (u32 i = 0; i < stop; ++i)
                                if (h->win_log[i].second == 0x10e89230u) { stop = i; break; }
                            for (u32 i = stop > 90 ? stop - 90 : 0; i < stop; ++i)
                                std::printf(" %x>%x", h->win_log[i].first, h->win_log[i].second);
                            std::printf("\n");
                        }
                        u32 got = 0; uc_mem_read(uc, r2, &got, 4);
                        // Os construtores de APPS devolvem rc=0 com objeto NULL na primeira
                        // chamada (estado de boot, ver ICM). Repetir NAO ajuda em 0x01011811 e
                        // 0x01006c01 (o ctor bloqueia esperando outra tarefa e gasta o limite de
                        // instrucoes), entao so com ZWHEEL_LLE_TABLE_RETRY=1.
                        if (!out && !got && std::getenv("ZWHEEL_LLE_TABLE_RETRY")) {
                            uc_mem_write(uc, r2, &z0, 4);
                            out = call_guest(h, ctor, ISHELL_OBJ, clsid, r2, 0);
                            uc_mem_read(uc, r2, &got, 4);
                            std::printf("    [class-table] retry clsid=0x%08x -> rc=0x%08x obj=0x%08x\n", clsid, out, got);
                        }
                        if (got && h->created.size() < 400) {
                            u32 ovt = 0; uc_mem_read(uc, got, &ovt, 4);
                            h->created.push_back({clsid, got, ovt, "APPS-tab"});
                        }
                        std::printf("    [class-table] clsid=0x%08x ctor=0x%08x rc=0x%08x obj=0x%08x\n",
                                    clsid, ctor, out, got);
                        break;
                    }
                }
                ++h->unhandled_clsids;
                // Experimento: classe de fonte 0x01039989 (pedida pelo fabrica 0x103E20F5 de
                // 0x0102F679..681) como objeto nulo (todo metodo devolve SUCCESS).
                // 0x010551D0: pedida pelo BrewDC do btfe ("Unable to create IDisplay needed to
                // create IDIB for bliting glyphs"): o proprio IDisplay do dispositivo.
                if (clsid == 0x010551d0u && !std::getenv("ZWHEEL_LLE_NO_BTFE_DISPLAY")) {
                    poke(r2, IDISP_OBJ);
                    out = 0;
                    break;
                }
                if ((clsid == 0x01014bc3u || clsid == 0x01014bc4u || clsid == 0x01014bc5u) && std::getenv("ZWHEEL_LLE_GL_STUB")) {   // AEECLSID_GL (0x01014BC3) / EGL (0x01014BC4): objetos IGL/IEGL do harness (contam chamadas por slot; GL devolve 0, EGL devolve 1)
                    poke(r2, clsid == 0x01014bc3u ? IGL_OBJ : IEGL_OBJ);
                    out = 0;
                    std::printf("    [gl-stub] clsid=0x%08x -> %s do harness (ZWHEEL_LLE_GL_STUB)\n", clsid, clsid == 0x01014bc3u ? "IGL" : "IEGL");
                    break;
                }
                if (clsid == 0x01039989u && std::getenv("ZWHEEL_LLE_NULL_FONT")) {
                    poke(r2, IMED_OBJ);
                    out = 0;
                    break;
                }
                if (g_verbose) std::printf("    [STUB-CLASS] 0x%08x\n", clsid);
                ++h->stub_classes[clsid];
                std::printf("    [stub-caller] clsid=0x%08x lr=0x%08x ppObj=0x%08x\n", clsid, lr, r2);
                out = 3;
                break;
            }
            if (slot == 4) {  // GetDeviceInfo(this, AEEDeviceInfo* pdi=r1)
                u16 dims[2] = {640, 480};
                if (r1) uc_mem_write(uc, r1 + 4, dims, 4);
                if (r1 && lr >= 0x16000000u && lr < 0x16100000u && std::getenv("ZWHEEL_LLE_GL_STUB")) uc_mem_write(uc, r1, dims, 4);   // o CreateStageWidget do tectoy le {cx, cy} em +0/+2 (tamanho do widget/palco)
                out = 0;
                break;
            }
            if (slot == 17) {   // LoadResString(this, pszResFile=r1, nResID=r2, AECHAR* buf=r3, nSize=[sp])
                // Devolve o tamanho em bytes da string (sem o NUL) ou 0 se nao existe.
                u32 nsize = 0;
                uc_mem_read(uc, sp, &nsize, 4);
                const std::string raw = read_cstr(uc, r1);
                auto it = h->vfs.find(norm_vfs(raw));
                out = 0;
                if (it != h->vfs.end()) {
                    const BarHit hit = bar_lookup(it->second, r2, 1);
                    if (hit.ok && hit.size >= 2 && it->second[hit.off] == 0xff && it->second[hit.off + 1] == 0xfe) {
                        const u32 bytes = (hit.size - 2u) & ~1u;
                        if (r3 && nsize >= 2) {
                            const u32 n = std::min<u32>(bytes, (nsize - 2u) & ~1u);
                            uc_mem_write(uc, r3, it->second.data() + hit.off + 2, n);
                            const u16 nul = 0;
                            uc_mem_write(uc, r3 + n, &nul, 2);
                            out = n;
                        } else {
                            out = bytes;   // so consulta o tamanho
                        }
                    }
                }
                if (g_verbose) std::printf("    [LoadResString] '%s' id=%u -> %u B lr=0x%08x\n", raw.c_str(), r2, out, lr);
                break;
            }
            if (slot == 41) {   // LoadResDataEx(this, pszResFile=r1, nResID=r2, ResType=r3, pBuf=[sp], pnSize=[sp+4])
                u32 sw2[2] = {0, 0};
                uc_mem_read(uc, sp, sw2, 8);
                const std::string raw = read_cstr(uc, r1);
                auto it = h->vfs.find(norm_vfs(raw));
                out = 0;
                if (sw2[1]) { const u32 z0 = 0; uc_mem_write(uc, sw2[1], &z0, 4); }
                if (it != h->vfs.end()) {
                    const BarHit hit = bar_lookup(it->second, r2, static_cast<int>(r3));
                    if (hit.ok && sw2[0] == 0xffffffffu) {
                        // pBuf == -1: so consulta o tamanho (o titulo aloca e chama LoadResString).
                        // Para string, o tamanho em bytes com NUL e o do recurso (o BOM vira NUL).
                        if (sw2[1]) uc_mem_write(uc, sw2[1], &hit.size, 4);
                        out = 1;
                    } else if (hit.ok) {
                        const u32 dst = alloc_heap(h, hit.size + 4u);
                        if (dst) {
                            uc_mem_write(uc, dst, it->second.data() + hit.off, hit.size);
                            const u32 z0 = 0;
                            uc_mem_write(uc, dst + hit.size, &z0, 4);
                            out = dst;
                            if (sw2[1]) uc_mem_write(uc, sw2[1], &hit.size, 4);
                        }
                    }
                }
                if (g_verbose) std::printf("    [LoadResDataEx] '%s' id=%u type=%u -> 0x%08x\n", raw.c_str(), r2, r3, out);
                break;
            }
            if (slot == 18) {   // LoadResData(this, pszResFile=r1, nResID=r2, ResType=r3)
                const std::string raw = read_cstr(uc, r1);
                const std::string key = norm_vfs(raw);
                auto it = h->vfs.find(key);
                if (it != h->vfs.end()) {
                    const BarHit hit = bar_lookup(it->second, r2);
                    if (hit.ok) {
                        const u32 dst = alloc_heap(h, hit.size);
                        if (dst) {
                            uc_mem_write(uc, dst, it->second.data() + hit.off, hit.size);
                            out = dst;
                            if (g_verbose) {
                                std::printf("    [LoadResData] '%s' id=%u -> %u B @0x%08x\n",
                                            raw.c_str(), r2, hit.size, dst);
                            }
                        } else {
                            out = 0;
                        }
                    } else {
                        if (g_verbose) {
                            std::printf("    [LoadResData] '%s' id=%u -> NAO ENCONTRADO\n",
                                        raw.c_str(), r2);
                        }
                        out = 0;
                    }
                } else {
                    if (g_verbose) {
                        std::printf("    [LoadResData] '%s' -> arquivo ausente do VFS\n", raw.c_str());
                    }
                    out = 0;
                }
                break;
            }
            if (slot == 11) {   // SetTimer(this, dwMsecs=r1, pfn=r2, pUser=r3)
                // Forma SetTimerEx(this, ms, AEECallback*): o contêiner raiz dos widgets passa um
                // ponteiro de heap em r2 (o callback fica em cb+0x10 = pfn, cb+0x14 = dado).
                if (r2 >= 0x30000000u && r2 < 0x34000000u && !std::getenv("ZWHEEL_LLE_NO_TIMEREX")) {
                    u32 cbw[2] = {0, 0};
                    uc_mem_read(uc, r2 + 0x10u, cbw, 8);
                    if (g_verbose) std::printf("    [SetTimerEx] ms=%u cb=0x%08x pfn=0x%08x user=0x%08x\n", r1, r2, cbw[0], cbw[1]);
                    if (cbw[0]) h->timers.push_back({r1, cbw[0], cbw[1], h->uptime + r1});
                    out = 0;
                    break;
                }
                h->timers.push_back({r1, r2, r3, h->uptime + r1});
                out = 0;
                break;
            }
            if (slot == 12) {   // CancelTimer(this, pfn=r1, pUser=r2)
                for (auto it = h->timers.begin(); it != h->timers.end(); ++it) {
                    if (it->pfn == r1 && it->puser == r2) { h->timers.erase(it); break; }
                }
                out = 0;
                break;
            }
            if (slot == 19) {  // LoadImage(this, path=r1, ...): IImage se o arquivo existe no VFS
                const std::string raw = read_cstr(uc, r1);
                // SUPOSICAO (padrao): widgets.mif existe no dispositivo e so falta nos dumps; o stub o trata como
                // imagem vazia. ZWHEEL_LLE_NO_FAKE_MIF=1 mostra o comportamento sem o arquivo. Antes: ZWHEEL_LLE_FAKE_MIF=1 tratava widgets.mif (que nao esta nos dumps) como
                // imagem vazia, para ver o que a classe de widget faz com ela.
                const bool has = h->vfs.count(norm_vfs(raw)) != 0 ||
                                 (!std::getenv("ZWHEEL_LLE_NO_FAKE_MIF") && raw == "widgets.mif");
                h->opened_all.push_back(raw);
                if (g_verbose) std::printf("    [LoadImage] '%s' r2=0x%x r3=0x%x lr=0x%08x -> %s\n", raw.c_str(), r2, r3, lr, has ? "IImage" : "AUSENTE");
                if (!has) h->missed.push_back(raw);
                if (has && !std::getenv("ZWHEEL_LLE_ONE_IMAGE")) {
                    // um objeto IImage por LoadImage (mesma vtable), para o stub saber de que arquivo vem
                    const u32 n = static_cast<u32>(h->img_paths.size());
                    const u32 obj = 0x2f005800u + 0x10u * (n % 64u);
                    const u32 vt = IIMG_VT;
                    uc_mem_write(uc, obj, &vt, 4);
                    h->img_paths[obj] = raw;
                    int pw = 0, ph = 0;
                    if (raw.size() > 4 && raw.compare(raw.size() - 4, 4, ".brf") == 0 && brf_png_dims(h, raw, r2, pw, ph, &h->img_png[obj])) {
                        h->img_dims[obj] = {pw, ph};
                        if (g_verbose) std::printf("    [LoadImage] id %u e PNG %dx%d\n", r2, pw, ph);
                    }
                    out = obj;
                } else {
                    out = has ? IIMG_OBJ : 0;
                }
                break;
            }
            if (slot == 36) {  // Resume(this, AEECallback* pcb): pfnNotify(+0x10)/pNotifyData(+0x14)
                u32 fn = 0, ud2 = 0;
                uc_mem_read(uc, r1 + 0x10u, &fn, 4);
                uc_mem_read(uc, r1 + 0x14u, &ud2, 4);
                // O mesmo AEECallback so fica pendente uma vez (Resume e idempotente).
                if (fn && std::find(h->resume_q.begin(), h->resume_q.end(), std::make_pair(fn, ud2)) ==
                              h->resume_q.end())
                    h->resume_q.push_back({fn, ud2});
                if (g_verbose) std::printf("    [Resume] cb=0x%08x fn=0x%08x user=0x%08x lr=0x%08x\n", r1, fn, ud2, lr);
                out = 0;
                break;
            }
            if (slot == 8 && std::getenv("ZWHEEL_LLE_OEM_HID")) {   // o monitor OEM pergunta a classe do applet ativo (0x10D6DDD4)
                out = 0x01070798u;
                break;
            }
            if (slot == 21) {  // SendEvent(this, flags=r1, cls=r2, evt=r3, wp=[sp], dwp=[sp+4])
                u32 wparam[2] = {0, 0};
                uc_mem_read(uc, sp, wparam, 8);
                h->events.push_back({r2, r3, wparam[0], wparam[1]});
                if (r2 == 0x01070798u && h->p_applet && h->app_hevt) {
                    const bool wt = r3 == 0x7b0a && wparam[0] == 2 && std::getenv("ZWHEEL_LLE_TRACE_7B0A") && !h->win_on;
                    if (wt) { h->win_on = true; h->win_n = 0; h->win_prev = 0; }
                    out = call_guest(h, h->app_hevt, h->p_applet, r3, wparam[0], wparam[1]);
                    if (wt) {
                        h->win_on = false;
                        std::printf("    [7b0a-trace] wp=2 rc=%u saltos:", out);
                        for (u32 i = 0; i < h->win_n && i < 120; ++i)
                            std::printf(" %x>%x", h->win_log[i].first, h->win_log[i].second);
                        std::printf("\n");
                    }
                    break;
                }
                out = 1;
                break;
            }
            out = 0;
            break;
        }
        case F_IDISPLAY: {
            // Mapeamento de vtable do firmware: índice = slot do SDK + 2 (o mesmo
            // deslocamento verificado em IShell). Clip = 19/20, DrawText = 5,
            // DrawRect = 6, BitBlt = 7, Update = 8, GetDeviceBitmap = 17.
            if (slot <= 1) { out = 1; break; }
            if (raw_slot == 4 && g_verbose && std::getenv("ZWHEEL_LLE_TRACE_S4")) {
                u32 sw[4] = {0, 0, 0, 0};
                uc_mem_read(uc, sp, sw, 16);
                std::printf("    [IDisplay s4] r1=0x%08x r2=0x%08x r3=0x%08x sp0=0x%08x sp1=0x%08x sp2=0x%08x lr=0x%08x\n", r1, r2, r3, sw[0], sw[1], sw[2], lr);
            }
            if (g_verbose && std::getenv("ZWHEEL_LLE_TRACE_FRAME")) {
                static int upd = 0, nlog = 0;
                if (raw_slot == 7) ++upd;
                if (upd >= 3 && upd < 4 && nlog++ < 80)
                    std::printf("    [frame] raw=%u r1=0x%08x r2=0x%08x r3=0x%08x lr=0x%08x\n", raw_slot, r1, r2, r3, lr);
            }
            if ((slot == 5 || slot == 7 || slot == 18 || slot == 19) && g_verbose && std::getenv("ZWHEEL_LLE_TRACE_DISP")) {
                static int shc[32] = {0};
                if (shc[slot]++ < 4) std::printf("    [IDisplay s%u] r1=0x%08x r2=0x%08x r3=0x%08x lr=0x%08x\n", slot, r1, r2, r3, lr);
            }
            if (slot >= 21 && g_verbose) {
                static int sh = 0;
                if (sh++ < 6) std::printf("    [IDisplay s%u] r0=0x%08x r1=0x%08x r2=0x%08x r3=0x%08x lr=0x%08x\n", slot, r0, r1, r2, r3, lr);
            }
            if (slot == 22 && !std::getenv("ZWHEEL_LLE_DISPLAY_S22_ZERO")) {
                // 0x11351758 (repintura do contêiner raiz): se o slot 0x58 do IDisplay devolve 0
                // o quadro e pulado (`beq 0x1135181e`). Verdadeiro = display pronto para desenhar.
                out = 1;
                break;
            }
            if (slot == 2) {   // QueryInterface: so o proprio IDisplay (IID desconhecido -> ECLASSNOTSUPPORT)
                if (g_verbose) std::printf("    [IDisplay QI] iid=0x%08x lr=0x%08x\n", r1, lr);
                if (std::getenv("ZWHEEL_LLE_DISPLAY_QI_SELF")) { poke(r2, IDISP_OBJ); out = 0; }
                else { poke(r2, 0); out = 3; }
                break;
            }
            if (slot == 3) {   // GetFontMetrics(this, AEEFont, int* ascent, int* descent)
                if (g_verbose) std::printf("    [IDisplay s3] r0=0x%08x r1=0x%08x r2=0x%08x r3=0x%08x lr=0x%08x\n", r0, r1, r2, r3, lr);
                // widgets (0x11354DD0) usa este slot como registro de ouvinte: (this, struct*),
                // com r1 = ponteiro. O stub de metricas gravava 12/4 em r2/r3, que ali sao
                // ponteiros/objetos (apagava a vtable do IDisplay do harness).
                if (r1 >= 0x1000u) {
                    u32 lw[4] = {0};
                    uc_mem_read(uc, r1, lw, sizeof(lw));
                    if (g_verbose) std::printf("    [IDisplay listener] struct=0x%08x: %08x %08x %08x %08x\n", r1, lw[0], lw[1], lw[2], lw[3]);
                    // AEECallback {pNext, pfnCancel, pfnNotify, pNotifyData}: o ouvinte do display e
                    // um callback de um tiro (repintura); o harness o entrega no proximo turno.
                    if (lw[2] && !std::getenv("ZWHEEL_LLE_NO_DISPLAY_CB") &&
                        std::find(h->resume_q.begin(), h->resume_q.end(), std::make_pair(lw[2], lw[3])) == h->resume_q.end())
                        h->resume_q.push_back({lw[2], lw[3]});
                    out = 0;
                    break;
                }
                poke(r2, 12);
                poke(r3, 4);
                out = 0;
                break;
            }
            if (slot == 4) {   // MeasureTextEx(this, font, txt, nChars, maxWidth, int* pnFits)
                // btfe (0x10A20024) usa o MESMO slot como GetDestination(this, IBitmap** pp):
                // r1 e um ponteiro de pilha, nao um AEEFont. Antes o stub de MeasureTextEx
                // gravava 1 num ponteiro lixo de [sp] e corrompia o objeto do BrewDC.
                if (r1 >= 0x1000u) {
                    poke(r1, IBMP_OBJ);
                    out = 0;
                    break;
                }
                u32 sw[1] = {0};
                uc_mem_read(uc, sp, sw, 4);
                if (g_verbose) std::printf("    [IDisplay s4] r0=0x%08x r1=0x%08x r2=0x%08x r3=0x%08x [sp]=0x%08x lr=0x%08x\n", r0, r1, r2, r3, sw[0], lr);
                if (sw[0]) poke(sw[0], 1);
                out = (r3 & 0xffffu) * 7u;
                break;
            }
            if (slot == 16) {   // devolve o bitmap do dispositivo (IBitmap do harness)
                if ((r1 >= 0x10000000u && r1 < 0x20000000u) || (r1 >= 0x2f000000u && r1 < 0x2f100000u)) {   // (r1 = o proprio ponteiro do trampolim) o canvas do firmware (0x01028E13, slot 3) chama sem argumento e espera o IBitmap em r0
                    out = IBMP_OBJ;
                    break;
                }
                if (r1) poke(r1, IBMP_OBJ);
                out = 0;
                break;
            }
            if (slot == 19 || slot == 20) {   // SetClipRect(r1=AEERect*) / GetClipRect(r1=AEERect*)
                if (slot == 19) {
                    if (!r1) {
                        h->clip_active = false;
                        h->clip_x0 = 0; h->clip_y0 = 0;
                        h->clip_x1 = Harness::kFbW; h->clip_y1 = Harness::kFbH;
                    } else {
                        int16_t rc2[4] = {0, 0, 0, 0};
                        uc_mem_read(uc, r1, rc2, 8);
                        h->clip_active = true;
                        h->clip_x0 = rc2[0];
                        h->clip_y0 = rc2[1];
                        h->clip_x1 = rc2[0] + rc2[2];
                        h->clip_y1 = rc2[1] + rc2[3];
                    }
                } else if (r1) {
                    int16_t rc2[4] = {static_cast<int16_t>(h->clip_x0), static_cast<int16_t>(h->clip_y0),
                                      static_cast<int16_t>(h->clip_x1 - h->clip_x0),
                                      static_cast<int16_t>(h->clip_y1 - h->clip_y0)};
                    uc_mem_write(uc, r1, rc2, 8);
                }
                out = 0;
                break;
            }
            if (slot == 17) {   // GetDeviceBitmap(this, IBitmap** ppBmp)
                poke(r1, IBMP_OBJ);
                out = 0;
                break;
            }
            if (slot == 21) { poke(r1, IDISP_OBJ); out = 0; break; }   // Clone
            if (raw_slot == 10 && r1 == 1u && !std::getenv("ZWHEEL_LLE_DISPLAY_NOSHIFT")) {
                // SetColor(this, CLR_USER_TEXT=1, RGBVAL): cor do texto; devolve a anterior.
                const u32 prev = h->text_rgb;
                h->text_rgb = r2;
                out = prev;
                break;
            }
            if (slot == 5) {   // DrawText(this, font=r1, AECHAR* txt=r2, nChars=r3, x=[sp], y=[sp+4], ...)
                u32 sw[4] = {0, 0, 0, 0};
                uc_mem_read(uc, sp, sw, 16);
                ++h->draws;
                Harness::Draw d;
                d.slot = 5; d.a1 = r1; d.a2 = r2; d.a3 = r3; d.s0 = sw[0]; d.s1 = sw[1];
                d.text = read_utf16(uc, r2, static_cast<int>(r3 & 0xffffu));
                if (!d.text.empty()) h->text_drawn.push_back(d.text);
                const int tx = static_cast<int>(sw[0]);
                const int ty = static_cast<int>(sw[1]);
                {
                    std::vector<u16> chs;
                    const int nch = static_cast<int>(r3 & 0xffffu);
                    for (int k = 0; k < nch && k < 1024; ++k) {
                        u16 c = 0;
                        if (uc_mem_read(uc, r2 + 2u * static_cast<u32>(k), &c, 2) != UC_ERR_OK || c == 0) break;
                        chs.push_back(c);
                    }
                    // prcBackground ([sp+8]): o widget de texto recorta cada linha visual nesse retangulo
                    // (desenha o paragrafo inteiro deslocado em x). Sem o recorte as linhas vizinhas aparecem.
                    const int sx0 = h->clip_x0, sy0 = h->clip_y0, sx1 = h->clip_x1, sy1 = h->clip_y1;
                    int16_t prc[4] = {0, 0, 0, 0};
                    const bool has_prc = sw[2] >= 0x10000000u && uc_mem_read(uc, sw[2], prc, 8) == UC_ERR_OK && !std::getenv("ZWHEEL_LLE_NO_TEXT_RECT");
                    if (g_verbose && std::getenv("ZWHEEL_LLE_TRACE_STYLE"))
                        std::printf("    [DrawText-args] prc=0x%08x (%d,%d,%d,%d) flags=0x%08x\n", sw[2], prc[0], prc[1], prc[2], prc[3], sw[3]);
                    if (has_prc) {
                        h->clip_x0 = std::max(h->clip_x0, static_cast<int>(prc[0]));
                        h->clip_y0 = std::max(h->clip_y0, static_cast<int>(prc[1]));
                        h->clip_x1 = std::min(h->clip_x1, prc[0] + prc[2]);
                        h->clip_y1 = std::min(h->clip_y1, prc[1] + prc[3]);
                    }
                    fb_text(h, tx, ty, chs, h->text_rgb);
                    h->clip_x0 = sx0; h->clip_y0 = sy0; h->clip_x1 = sx1; h->clip_y1 = sy1;
                }
                if (g_verbose && h->draws_log.size() < 400) {
                    std::printf("    [DrawText] (update #%d) x=%d y=%d n=%u '%s'\n", h->frames, tx, ty,
                                r3 & 0xffffu, d.text.c_str());
                }
                if (h->draws_log.size() < 4000) h->draws_log.push_back(std::move(d));
                out = 0;
                break;
            }
            if (slot == 6) {   // DrawRect(this, AEERect* prc=r1, frame=r2, fill=r3, flags=[sp])
                ++h->draws;
                if (r1) {
                    int16_t rc2[4] = {0, 0, 0, 0};
                    uc_mem_read(uc, r1, rc2, 8);
                    // RGBVAL do BREW = 0xRRGGBBAA; RGB_NONE (0xFFFFFFFF) = sem preenchimento.
                    if (r3 != 0xFFFFFFFFu) {
                        const u16 c565 = static_cast<u16>((((r3 >> 24) & 0xffu) >> 3 << 11) |
                                                          (((r3 >> 16) & 0xffu) >> 2 << 5) |
                                                          (((r3 >> 8) & 0xffu) >> 3));
                        fb_fill(h, rc2[0], rc2[1], rc2[2], rc2[3], c565);
                    }
                    if (g_verbose && (rc2[2] > 1000 || rc2[3] > 1000)) {
                        static int once = 0;
                        if (once++ < 2) {
                            std::printf("    [bigrect] pilha:");
                            for (u32 k = 0; k < 64; ++k) {
                                u32 w = 0;
                                uc_mem_read(uc, sp + k * 4u, &w, 4);
                                if ((w >= 0x11300000u && w < 0x11400000u) || (w >= 0x16000000u && w < 0x160a0000u)) std::printf(" +%u:%08x", k * 4u, w);
                            }
                            std::printf("\n");
                        }
                    }
                    if (g_verbose) {
                        std::printf("    [DrawRect] x=%d y=%d cx=%d cy=%d fill=0x%08x frame=0x%08x lr=0x%08x\n",
                                    rc2[0], rc2[1], rc2[2], rc2[3], r3, r2, lr);
                    }
                }
                out = 0;
                break;
            }
            if (slot == 7) {   // BitBlt(this, xDest=r1, yDest=r2, cx=r3, cy=[sp], src=[sp+4], ...)
                u32 sw[4] = {0, 0, 0, 0};
                uc_mem_read(uc, sp, sw, 16);
                ++h->draws;
                const int cx2 = static_cast<int>(r3);
                const int cy2 = static_cast<int>(sw[0]);
                // Sem bitmap real ainda: preenche com um padrão determinístico para
                // provar geometria e recorte.
                for (int yy = 0; yy < cy2; ++yy) {
                    fb_fill(h, static_cast<int>(r1), static_cast<int>(r2) + yy, cx2, 1,
                            static_cast<u16>((yy * 31) & 0xffff));
                }
                if (g_verbose && h->draws_log.size() < 400) {
                    std::printf("    [BitBlt] x=%u y=%u cx=%d cy=%d src=0x%08x\n",
                                r1, r2, cx2, cy2, sw[1]);
                }
                out = 0;
                break;
            }
            if (slot == 8) {   // Update(this, boolean bDefer)
                ++h->frames;
                // ZWHEEL_LLE_DUMP_UPDATE=n:caminho grava o framebuffer no n-esimo Update.
                if (const char* du = std::getenv("ZWHEEL_LLE_DUMP_UPDATE")) {
                    char* e = nullptr;
                    const int want = static_cast<int>(std::strtol(du, &e, 10));
                    if (e && *e == ':' && h->frames == want) dump_fb_ppm(h, e + 1);
                }
                out = 0;
                break;
            }
            if (g_verbose) std::printf("    [IDisplay %u] lr=0x%08x r1=0x%08x r2=0x%08x\n", slot, lr, r1, r2);
            out = 0;
            break;
        }

        case F_IFILEMGR: {
            if (slot <= 1) { out = 1; break; }
            if (slot == 2) {  // OpenFile(this, path=r1, mode=r2)
                const std::string raw = read_cstr(uc, r1);
                const std::string key = norm_vfs(raw);
                auto it = h->vfs.find(key);
                std::vector<u8>* buf = (it != h->vfs.end()) ? &it->second : nullptr;
                static const u32 create_mask = std::getenv("ZWHEEL_LLE_CREATE_MASK")
                    ? static_cast<u32>(std::strtoul(std::getenv("ZWHEEL_LLE_CREATE_MASK"), nullptr, 0))
                    : 0x0eu;
                if (!buf && (r2 & create_mask)) { h->vfs[key] = std::vector<u8>(); buf = &h->vfs[key]; }
                h->opened.push_back(raw);
                h->opened_all.push_back(raw);
                if (g_verbose) {
                    std::printf("    [OpenFile] '%s' mode=%u -> %s\n", raw.c_str(), r2,
                                buf ? "HIT" : "MISS");
                }
                if (buf) {
                    h->last_fmgr_err = 0;
                    const u32 fobj = alloc_heap(h, 16);
                    const u32 vt = IFILE_VT;
                    uc_mem_write(uc, fobj, &vt, 4);
                    h->handles[fobj] = {key, 0};
                    out = fobj;
                } else {
                    h->last_fmgr_err = 4;   // EFILENOEXISTS
                    h->missed.push_back(raw);
                    out = 0;
                }
                break;
            }
            if (slot == 3) {  // GetInfo(this, path=r1, AEEFileInfo* pi=r2) -> dwSize @ +8
                const std::string key = norm_vfs(read_cstr(uc, r1));
                auto it = h->vfs.find(key);
                if (it != h->vfs.end()) {
                    h->last_fmgr_err = 0;
                    const u32 sz = static_cast<u32>(it->second.size());
                    if (r2) uc_mem_write(uc, r2 + 8, &sz, 4);
                    out = 0;
                } else {
                    h->last_fmgr_err = 4;
                    out = 4;
                }
                break;
            }
            if (slot == 4) {  // Remove
                h->vfs.erase(norm_vfs(read_cstr(uc, r1)));
                h->last_fmgr_err = 0;
                out = 0;
                break;
            }
            if (slot == 7) {  // Test
                const std::string key = norm_vfs(read_cstr(uc, r1));
                out = h->vfs.count(key) ? 0u : 4u;
                h->last_fmgr_err = static_cast<int>(out);
                break;
            }
            if (slot == 8) {  // GetFreeSpace
                poke(r1, 64u * 1024u * 1024u);
                out = 32u * 1024u * 1024u;
                break;
            }
            if (slot == 9) { out = static_cast<u32>(h->last_fmgr_err); break; }  // GetLastError
            if (slot == 18) {  // ResolvePath(this, in=r1, out=r2, pnOutLen=r3)
                const std::string full = norm_vfs(read_cstr(uc, r1));
                if (r2) uc_mem_write(uc, r2, full.c_str(), full.size() + 1);
                if (r3) { const u32 n = static_cast<u32>(full.size() + 1); uc_mem_write(uc, r3, &n, 4); }
                out = 0;
                break;
            }
            if (slot == 19) {  // CheckPathAccess(this, path=r1, desired=r2, pdwActual=r3)
                poke(r3, r2);
                out = 0;
                break;
            }
            if (slot == 20) {  // EnumInit/EnumNext/EnumGetStat/EnumRelease (dir listing)
                out = 0;
                break;
            }
            out = 0;
            break;
        }
        case F_IFONT: {
            if (slot <= 1) { out = 1; break; }
            if (g_verbose && std::getenv("ZWHEEL_LLE_TRACE_FONT") && slot >= 3)
                std::printf("    [IFont s%u] this=0x%08x r1=0x%08x r2=0x%08x r3=0x%08x lr=0x%08x\n", slot, r0, r1, r2, r3, lr);
            if (slot == 2) { poke(r2, 0); out = 3; break; }   // QueryInterface honesto
            if (slot == 4) {   // MeasureText(this, pcText=r1, nChars=r2, nMaxWidth=r3, int* pnFits=[sp], int* pnPixels=[sp+4])
                // Metrica PLACEHOLDER: celula fixa de 8 px por caractere (nao ha motor de fonte real).
                u32 outp[2] = {0, 0};
                uc_mem_read(uc, sp, outp, 8);
                int32_t n = static_cast<int32_t>(r2);
                if (n < 0) {   // -1: ate o NUL (limite 1024)
                    n = 0;
                    for (; n < 1024; ++n) {
                        u16 ch = 0;
                        if (!r1 || uc_mem_read(uc, r1 + 2u * static_cast<u32>(n), &ch, 2) != UC_ERR_OK || ch == 0) break;
                    }
                }
                if (g_verbose && std::getenv("ZWHEEL_LLE_TRACE_FONT"))
                    std::printf("    [IFont measure] n=%d maxw=%d outp=0x%08x/0x%08x lr=0x%08x\n", n, static_cast<int32_t>(r3), outp[0], outp[1], lr);
                int32_t fits = n;
                const int32_t maxw = static_cast<int32_t>(r3);
                if (maxw >= 0 && fits > maxw / 8) fits = maxw / 8;
                const int32_t px = fits * 8;
                if (outp[0]) uc_mem_write(uc, outp[0], &fits, 4);
                if (outp[1]) uc_mem_write(uc, outp[1], &px, 4);
                out = 0;
                break;
            }
            if (slot == 5) {                                   // GetInfo(this, AEEFontInfo* pfi=r1)
                u16 asc_desc[2] = {12, 4};
                if (r1) uc_mem_write(uc, r1, asc_desc, 4);
                out = 0;
                break;
            }
            out = 0;
            break;
        }
        case F_IENV: {
            if (slot <= 1) { out = 1; break; }
            if (slot == 4) { poke(r2, alloc_heap(h, r1)); out = 0; break; }  // ErrMalloc
            if (slot == 5) {  // contexto: bloco cuja vtable é IEnv e +0x10 = AppContext
                static u32 cached = 0;   // um bloco so: o contexto e sempre o mesmo e a chamada ocorre dezenas de milhares de vezes
                if (!cached || std::getenv("ZWHEEL_LLE_NO_IENV_CACHE")) cached = alloc_heap(h, 0x48);
                const u32 blk = cached;
                const u32 vt = IENV_VT, ctx = APPCTX_OBJ;
                uc_mem_write(uc, blk, &vt, 4);
                uc_mem_write(uc, blk + 0x10, &ctx, 4);
                poke(r2, blk);
                out = 0;
                break;
            }
            out = 0;
            break;
        }
        case F_IHID: {
            // IHID (AEECLSID_HID 0x0106C411): o tectoy o cria em 0x16086534 e enumera o controle. Por ora so
            // rastreia as chamadas (ZWHEEL_LLE_TRACE_HID=1) e devolve SUCCESS; o contrato real ainda e desconhecido.
            if (g_verbose && std::getenv("ZWHEEL_LLE_TRACE_HID"))
                std::printf("    [IHID] slot %u r0=0x%08x r1=0x%08x r2=0x%08x r3=0x%08x lr=0x%08x\n", static_cast<unsigned>(slot), r0, r1, r2, r3, lr);
            if (slot <= 1) { out = 1; break; }
            if (slot == 5 && std::getenv("ZWHEEL_LLE_HID_EVENT")) {
                // slot 5 = proximo evento: (this, &id, &x, 0) devolve 0 enquanto houver; um evento por disparo do sinal.
                if (g_hid_pending > 0) {
                    --g_hid_pending;
                    const u32 zero = 0;
                    uc_mem_write(uc, r1, &zero, 4);
                    uc_mem_write(uc, r2, &zero, 4);
                    out = 0;
                } else {
                    out = 1;
                }
                break;
            }
            if (slot == 7 && lr == 0x10f4aa58u && std::getenv("ZWHEEL_LLE_HID_EVENT")) {
                // 0x10D55D08 (monitor OEM): lista de dispositivos em duas chamadas, IHID->vtbl[7](hid, iid, buf, n, &quantos):
                // 1a com buf=0 devolve a contagem; 2a preenche buf com os ids. Um dispositivo (id 1); ZWHEEL_LLE_HID_DEVICES muda a contagem.
                u32 sp_now = 0, outp = 0;
                uc_reg_read(uc, UC_ARM_REG_SP, &sp_now);
                uc_mem_read(uc, sp_now, &outp, 4);
                const char* nd = std::getenv("ZWHEEL_LLE_HID_DEVICES");
                const char* ni = std::getenv("ZWHEEL_LLE_HID_DEVICES_INIT");   // dispositivos na inicializacao (antes do 1o poll do monitor)
                const u32 ndev_base = (!g_oem_polled && ni) ? static_cast<u32>(std::strtoul(ni, nullptr, 0))
                                                        : (nd ? static_cast<u32>(std::strtoul(nd, nullptr, 0)) : 1u);
                const u32 ndev = g_oem_ndev_override >= 0 ? static_cast<u32>(g_oem_ndev_override) : ndev_base;
                std::vector<u32> ids_v;   // ZWHEEL_LLE_OEM_POLL2_IDS="2,3": ids do 2o disparo (define tambem a contagem)
                if (g_oem_ndev_override >= 0) if (const char* ie = std::getenv("ZWHEEL_LLE_OEM_POLL2_IDS"))
                    for (const char* q = ie; *q;) { char* en = nullptr; const u32 v = static_cast<u32>(std::strtoul(q, &en, 0)); if (en == q) break; ids_v.push_back(v); q = (*en == ',') ? en + 1 : en; }
                const u32 ndev2 = ids_v.empty() ? ndev : static_cast<u32>(ids_v.size());
                if (r2) for (u32 k = 0; k < ndev2 && k < r3; ++k) { const u32 id = ids_v.empty() ? k + 1 : ids_v[k]; uc_mem_write(uc, r2 + 4u * k, &id, 4); }
                if (outp) uc_mem_write(uc, outp, &ndev2, 4);
                std::printf("    [IHID] lista iid=0x%08x buf=0x%08x n=%u -> %u dispositivo(s)\n", r1, r2, r3, ndev2);
                out = 0;
                break;
            }
            if (slot == 3 && std::getenv("ZWHEEL_LLE_HID_EVENT")) {   // OpenDevice(this, id, &pDev): devolve o dispositivo
                poke(r2, IDEV_OBJ);
                out = 0;
                break;
            }
            if (slot == 4 && lr == 0x16084b2cu && std::getenv("ZWHEEL_LLE_HID_EVENT")) {
                // 0x16084B28: GetDeviceInfo(this, id, &info), info de 12 bytes: u16 pid em +4 e u16 vid em +6; o tectoy
                // classifica (vid 0x0583/pid 0xA009 = tipo 1, 0x0E8F/3 = tipo 2, 0x1A5C/0x3033 = tipo 3).
                const u8 info[12] = {0, 0, 0, 0, 0x09, 0xA0, 0x83, 0x05, 0, 0, 0, 0};
                uc_mem_write(uc, r2, info, sizeof(info));
                out = 0;
                break;
            }
            if (slot == 4 && std::getenv("ZWHEEL_LLE_HID_EVENT")) {
                // slot 4 do IHID (lido no callback 0x1601E968..): GetEvent(this, id, &ev). ev[0]=tipo 0x0106C3FD,
                // ev[+0xC]=indicador (ZWHEEL_LLE_HID_EVENT=1 conectado, 0 desconectado), ev[+0x10]=id do dispositivo.
                const u32 conectado = static_cast<u32>(std::strtoul(std::getenv("ZWHEEL_LLE_HID_EVENT"), nullptr, 0)) ? 1u : 0u;
                const u32 ev[5] = {0x0106C3FDu, 0, 0, conectado, r1};
                uc_mem_write(uc, r2, ev, sizeof(ev));
                std::printf("    [IHID] GetEvent id=%u -> tipo 0x0106C3FD conectado=%u\n", r1, conectado);
            }
            out = 0;
            break;
        }
        case F_IDEV: {
            // Dispositivo HID aberto (IHID slot 3): slots 0/1 de refcount e SUCCESS nos demais; so rastreia.
            if (g_verbose && std::getenv("ZWHEEL_LLE_TRACE_HID"))
                std::printf("    [IDEV] slot %u r0=0x%08x r1=0x%08x r2=0x%08x r3=0x%08x lr=0x%08x\n", static_cast<unsigned>(slot), r0, r1, r2, r3, lr);
            if ((slot == 10 || slot == 11 || slot == 12) && std::getenv("ZWHEEL_LLE_HID_EVENT")) {
                // slot 10 = ReadReport(dev, buf), slot 11/12 = descritores (buf 0x64 bytes cada). Palavras por ambiente:
                // ZWHEEL_LLE_HID_REPORT / HID_DESC11 / HID_DESC12 = "w0,w1,w2,..." (decimal ou 0x). Nao definidos = zeros.
                const char* e = slot == 10 ? std::getenv("ZWHEEL_LLE_HID_REPORT")
                                           : (slot == 11 ? std::getenv("ZWHEEL_LLE_HID_DESC11") : std::getenv("ZWHEEL_LLE_HID_DESC12"));
                if (e && r1) {
                    u32 k = 0;
                    for (const char* q = e; *q && k < 25;) {
                        char* en = nullptr;
                        const u32 v = static_cast<u32>(std::strtoul(q, &en, 0));
                        if (en == q) break;
                        uc_mem_write(uc, r1 + 4u * k++, &v, 4);
                        q = (*en == ',') ? en + 1 : en;
                    }
                }
                out = 0;
                break;
            }
            out = (slot <= 1) ? 1 : 0;
            break;
        }
        case F_IMED: {
            // IMedia de audio (sounds_*.wav): o caminho de som usa DSP/codec, fora do
            // escopo; todo metodo devolve SUCCESS e QueryInterface devolve o proprio objeto.
            if (slot <= 1) { out = 1; break; }
            if (slot == 2 || slot == 3 || slot == 12) poke(r2, IMED_OBJ);   // QI / CreateMedia(pmd, &pm) / slot 12 (iid, &obj) do callback do GIF
            out = 0;
            break;
        }
        case F_IIMG: {
            // IImage do GIF de abertura: so existe para o titulo poder configurar
            // (SetParm etc.) — nao decodifica nada.
            if (g_verbose) std::printf("    [IImage] slot %u r0=0x%08x r1=0x%08x r2=0x%08x r3=0x%08x lr=0x%08x\n",
                                       static_cast<unsigned>(slot), r0, r1, r2, r3, lr);
            if (slot <= 1) { out = 1; break; }
            if (slot == 13 && r1 && r2 && r3 && r2 <= 4096u && r3 <= 4096u && lr >= 0x16000000u && lr < 0x16100000u &&
                !std::getenv("ZWHEEL_LLE_NO_REAL_BMP")) {   // CreateCompatibleBitmap sobre a imagem carregada (o tectoy trata a imagem como IBitmap)
                poke(r1, make_real_bmp(h, uc, r2, r3));
                out = 0;
                break;
            }
            if (slot == 12 && r2 == 12u && r1 >= 0x2e000000u && !std::getenv("ZWHEEL_LLE_NO_IMG_INFO")) {
                // GetInfo de 12 bytes usado pelo cache de imagem dos widgets (0x1135A544): {cx, cy, ?} em int32.
                // Sem isto o widget guardava lixo de heap como largura (virava o recorte vazio do texto longo).
                u32 w3[3] = {0, 0, 0};
                if (const auto dit = h->img_dims.find(r0); dit != h->img_dims.end()) {
                    w3[0] = static_cast<u32>(dit->second.first);
                    w3[1] = static_cast<u32>(dit->second.second);
                }
                uc_mem_write(uc, r1, w3, sizeof(w3));
                out = 0;
                break;
            }
            if (slot == 4 && r1 >= 0x10000000u &&
                ((lr >= 0x11300000u && lr < 0x11400000u) ||
                 (lr >= 0x16000000u && lr < 0x16100000u && std::getenv("ZWHEEL_LLE_GL_STUB") && h->img_dims.count(r0))) &&   // o roller do tectoy tambem le o tamanho da imagem (cx em [sp+0x68])
                !std::getenv("ZWHEEL_LLE_NO_IMG_INFO")) {   // so o chamador no modulo de widgets
                // GetInfo(this, AEEImageInfo* pi): o widget de imagem le o tamanho preferido daqui.
                // Sem decodificador o stub devolve tamanho 0 x 0 (antes deixava lixo de pilha, que
                // virava 0x06A0 x 0x2F00 no SetExtent). So vale para chamadas vindas do modulo de widgets:
                // o titulo (GIF de abertura) muda de fluxo se receber 0 x 0. ZWHEEL_LLE_NO_IMG_INFO=1 desliga.
                u16 info[6] = {0, 0, 0, 0, 0, 0};   // 12 bytes: cx, cy, nColors, ?, cxFrame (o codigo le cy em +2 e cxFrame em +8)
                if (const char* isz = std::getenv("ZWHEEL_LLE_IMG_INFO_SIZE")) {   // "WxH" (experimento)
                    unsigned iw = 0, ih = 0;
                    if (std::sscanf(isz, "%ux%u", &iw, &ih) == 2) {
                        info[0] = static_cast<u16>(iw); info[1] = static_cast<u16>(ih);
                        info[2] = 256; info[4] = static_cast<u16>(iw);
                    }
                } else {
                    // Padrao: cabecalho do GIF de abertura se este objeto veio dele (ou se nao ha
                    // mapa por objeto); imagens sem arquivo (widgets.mif falso) ficam 0 x 0.
                    if (const auto dit = h->img_dims.find(r0); dit != h->img_dims.end()) {
                        info[0] = static_cast<u16>(dit->second.first);
                        info[1] = static_cast<u16>(dit->second.second);
                        info[4] = info[0];
                    }
                    const auto pit = h->img_paths.find(r0);
                    const bool is_gif = pit == h->img_paths.end() ||
                                        (pit->second.size() >= 15 && pit->second.rfind("opening_low.gif") == pit->second.size() - 15);
                    for (const auto& kv : h->vfs) {
                        const auto& g = kv.second;
                        if (is_gif && kv.first.size() >= 15 && kv.first.rfind("opening_low.gif") == kv.first.size() - 15 &&
                            g.size() > 13 && g[0] == 'G' && g[1] == 'I' && g[2] == 'F') {
                            info[0] = static_cast<u16>(g[6] | (g[7] << 8));
                            info[1] = static_cast<u16>(g[8] | (g[9] << 8));
                            info[2] = (g[10] & 0x80) ? static_cast<u16>(2u << (g[10] & 7)) : 0;
                            info[4] = info[0];
                            break;
                        }
                    }
                }
                uc_mem_write(uc, r1, info, sizeof(info));
                out = 0;
                break;
            }
#ifdef ZEEBO_HAVE_LIBPNG
            if (slot == 3 && !std::getenv("ZWHEEL_LLE_NO_PNG_DRAW") && h->img_png.count(r0)) {
                // DrawFrame de uma imagem PNG dos recursos: decodifica uma vez e mistura (alfa) no framebuffer.
                static std::map<u32, std::pair<std::pair<int, int>, std::vector<u8>>> cache;
                auto& c = cache[r0];
                if (c.second.empty() && !png_decode_rgba(h->img_png[r0], c.first.first, c.first.second, c.second)) c.second.assign(1, 0);
                if (c.second.size() > 1) {
                    const int pw = c.first.first, ph = c.first.second, dx = static_cast<int>(r2), dy = static_cast<int>(r3);
                    ++h->draws;
                    for (int yy = 0; yy < ph; ++yy)
                        for (int xx = 0; xx < pw; ++xx) {
                            const int px = dx + xx, py = dy + yy;
                            if (px < h->clip_x0 || py < h->clip_y0 || px >= h->clip_x1 || py >= h->clip_y1) continue;
                            if (px < 0 || py < 0 || px >= Harness::kFbW || py >= Harness::kFbH) continue;
                            const u8* q = &c.second[(static_cast<size_t>(yy) * pw + xx) * 4];
                            const int a = q[3];
                            if (!a) continue;
                            u16& d = h->fb[static_cast<size_t>(py) * Harness::kFbW + px];
                            const int dr = ((d >> 11) & 31) << 3, dg = ((d >> 5) & 63) << 2, db = (d & 31) << 3;
                            const int r = (q[0] * a + dr * (255 - a)) / 255, g = (q[1] * a + dg * (255 - a)) / 255, b = (q[2] * a + db * (255 - a)) / 255;
                            d = static_cast<u16>(((r >> 3) << 11) | ((g >> 2) << 5) | (b >> 3));
                        }
                    if (g_verbose) std::printf("    [PNG] DrawFrame %dx%d em (%d,%d) (update #%d)\n", pw, ph, dx, dy, h->frames);
                }
                out = 0;
                break;
            }
#endif
            if (slot == 3 && !std::getenv("ZWHEEL_LLE_NO_GIF_DRAW")) {
                // DrawFrame(this, nFrame=r1 (-1 = atual), x=r2, y=r3) no IDisplay escolhido por
                // SetParm(8, IDisplay): decodifica o GIF de abertura (1 quadro) e copia ao framebuffer.
                static bool tried = false;
                static int gw = 0, gh = 0;
                static std::vector<u16> gpix;
                if (!tried) {
                    tried = true;
                    for (const auto& kv : h->vfs) {
                        if (kv.first.size() >= 15 && kv.first.rfind("opening_low.gif") == kv.first.size() - 15)
                            gif_decode_first(kv.second, gw, gh, gpix);
                    }
                }
                const auto dpit = h->img_paths.find(r0);
                const bool dgif = dpit == h->img_paths.end() ||
                                  (dpit->second.size() >= 15 && dpit->second.rfind("opening_low.gif") == dpit->second.size() - 15);
                if (!gpix.empty() && dgif) {
                    ++h->draws;
                    const int dx = static_cast<int>(r2), dy = static_cast<int>(r3);
                    for (int yy = 0; yy < gh; ++yy)
                        for (int xx = 0; xx < gw; ++xx) {
                            const int px = dx + xx, py = dy + yy;
                            if (px < 0 || py < 0 || px >= Harness::kFbW || py >= Harness::kFbH) continue;
                            h->fb[static_cast<size_t>(py) * Harness::kFbW + px] = gpix[static_cast<size_t>(yy) * gw + xx];
                        }
                    if (g_verbose) std::printf("    [GIF] DrawFrame %dx%d em (%d,%d) (update #%d)\n", gw, gh, dx, dy, h->frames);
                }
                out = 0;
                break;
            }
            if (slot == 10) {   // Notify(this, pfn=r1, pUser=r2): conclusao do decode
                h->img_pfn = r1;
                h->img_user = r2;
                h->img_obj = r0;
                out = 0;
                break;
            }
            out = 0;
            break;
        }
        case F_IBITMAP: {
            if (slot <= 1) { out = 1; break; }
            if (slot == 13 && g_verbose) std::printf("    [bmp-create] this=0x%08x out=0x%08x w=%u h=%u lr=0x%08x\n", r0, r1, r2, r3, lr);
            if (slot == 2 && h->bmps.count(r0)) { poke(r2, r0); out = 0; break; }   // QI (DIB) do bitmap real: o proprio objeto, que tem o layout de IDIB
            if (slot == 2) { poke(r2, IBMP_OBJ); out = 0; break; }
            if (slot == 13 && r1 && r2 && r3 && r2 <= 4096u && r3 <= 4096u && lr >= 0x16000000u && lr < 0x16100000u &&
                !std::getenv("ZWHEEL_LLE_NO_REAL_BMP")) {
                // CreateCompatibleBitmap(this, &pBmp, w, h) pedido pelo tectoy (cache de imagens do roller): bitmap de verdade
                // com layout de IDIB {+8 pBmp, +0x14 cx, +0x16 cy, +0x18 nPitch, +0x1A nDepth}; pixels BGRA de 32 bits.
                const u32 obj = make_real_bmp(h, uc, r2, r3);
                poke(r1, obj);
                out = 0;
                break;
            }
            if (slot == 10 && h->bmps.count(r0)) {   // BltIn(this, xDst=r1, yDst=r2, dx=r3, dy=[sp], pSrc=[sp+4], xSrc, ySrc, rop): copia o PNG decodificado para o bitmap
                u32 sa[2] = {0, 0};
                uc_mem_read(uc, sp, sa, 8);
                const auto bi = h->bmps[r0];
                int sw = 0, sh = 0;
                std::vector<u8> rgba;
                bool ok = false;
#ifdef ZEEBO_HAVE_LIBPNG
                if (h->img_png.count(sa[1])) {
                    const auto& pb = h->img_png[sa[1]];
                    ok = (pb.size() > 2 && pb[0] == 'B' && pb[1] == 'M') ? bmp_decode_rgba(pb, sw, sh, rgba) : png_decode_rgba(pb, sw, sh, rgba);
                }
#endif
                if (ok) {
                    std::vector<u8> out_px(static_cast<size_t>(bi.w) * bi.h * 4, 0);
                    for (u32 y = 0; y < bi.h && y < static_cast<u32>(sh); ++y)
                        for (u32 x = 0; x < bi.w && x < static_cast<u32>(sw); ++x) {
                            const u8* sp4 = &rgba[(static_cast<size_t>(y) * sw + x) * 4];
                            u8* dp = &out_px[(static_cast<size_t>(y) * bi.w + x) * 4];
                            dp[0] = sp4[2]; dp[1] = sp4[1]; dp[2] = sp4[0]; dp[3] = sp4[3];
                        }
                    uc_mem_write(uc, bi.data, out_px.data(), out_px.size());
                }
                if (g_verbose) std::printf("    [bmp-blt] dst=0x%08x %ux%u src=0x%08x %s\n", r0, bi.w, bi.h, sa[1], ok ? "PNG copiado" : "sem PNG");
                out = 0;
                break;
            }
            if (slot == 13) {   // cria/obtem bitmap com o tamanho pedido
                if (r1) poke(r1, IBMP_OBJ);
                out = 0;
                break;
            }
            if (slot == 5) {
                const u32 dims[3] = {640, 480, 16};
                if (r1) uc_mem_write(uc, r1, dims, 12);
                out = 0;
                break;
            }
            if (slot == 6) { poke(r1, IBMP_OBJ); out = 0; break; }
            out = 0;
            break;
        }
        case F_ISCB: {   // 0x0102fa3e — interface ainda nao documentada
            if (slot <= 1) { out = 1; break; }
            if (g_verbose) {
                static int shown = 0;
                ++shown;
                if (shown <= 10 || shown % 500 == 0) {
                    u32 pc_now = 0;
                    uc_reg_read(uc, UC_ARM_REG_PC, &pc_now);
                    std::printf("    [ISCB s%u #%d] this=0x%08x r1=0x%08x r2=0x%08x r3=0x%08x "
                                "lr=0x%08x tramp=0x%08x\n",
                                slot, shown, r0, r1, r2, r3, lr, pc_now);
                }
            }
            if (slot == 3 && lr == 0x1602fc54u && std::getenv("ZWHEEL_LLE_HID_EVENT")) {
                // 0x1602FC30(this+8, callback, ctx, 0, &id): guarda o callback do HID (0x1601E968) e o contexto, sem
                // gravar em cima do codigo (o stub generico grava ISIG_OBJ em r1/r2/r3).
                if (!g_hid_cb) { g_hid_cb = r1; g_hid_ctx = r2; } else if (!g_hid_cb2) { g_hid_cb2 = r1; g_hid_ctx2 = r2; }
                std::printf("    [ISCB] sinal do HID: callback=0x%08x ctx=0x%08x\n", r1, r2);
                out = 0;
                break;
            }
            if (slot == 3 && r1 == 0x10d6dc90u && std::getenv("ZWHEEL_LLE_OEM_HID")) {   // monitor de dispositivos do modulo OEM
                g_oem_cb = r1;
                g_oem_ctx = r2;
                std::printf("    [ISCB] sinal do monitor OEM: callback=0x%08x ctx=0x%08x\n", r1, r2);
                out = 0;
                break;
            }
            poke(r1, ISIG_OBJ); poke(r2, ISIG_OBJ); poke(r3, ISIG_OBJ);
            out = 0;
            break;
        }
        case F_ISIG: {
            if (slot <= 1) { out = 1; break; }
            out = 0;
            break;
        }
        case F_IHEAP: {  // vtbl 0x113e0438 no APPS: Malloc/Realloc devolvem SUCCESS e escrevem *ppOut
            if (slot <= 1) { out = 1; break; }
            if (slot == 2) {
                const u32 p = alloc_heap(h, r1 & 0x7fffffffu);
                if (r2 >= 0x2e000000u && r2 < 0x32000000u) { poke(r2, p); out = 0; }
                else { out = p; }
                break;
            }
            if (slot == 3) {
                const u32 sz  = r2 & 0x7fffffffu;
                const u32 dst = sz ? alloc_heap(h, sz) : 0;
                if (dst && r1) {
                    std::vector<u8> tmp(sz > 65536u ? 65536u : sz, 0);
                    uc_mem_read(uc, r1, tmp.data(), tmp.size());
                    uc_mem_write(uc, dst, tmp.data(), tmp.size());
                }
                if (r3 >= 0x2e000000u && r3 < 0x32000000u) { poke(r3, dst); out = 0; }
                else { out = dst; }
                break;
            }
            out = 0;
            break;
        }
        case F_IFILE: {
            auto it = h->handles.find(r0);
            const bool have = it != h->handles.end();
            if (slot <= 1) { out = 1; break; }
            if (!have) { out = 0; break; }
            auto& st = it->second;
            auto& buf = h->vfs[st.key];
            if (slot == 3) {  // Read(this, pDest=r1, dwCount=r2)
                const size_t avail = st.pos < buf.size() ? buf.size() - st.pos : 0;
                const size_t n = (r2 < avail) ? r2 : avail;
                if (n) uc_mem_write(uc, r1, buf.data() + st.pos, n);
                st.pos += n;
                out = static_cast<u32>(n);
                break;
            }
            if (slot == 5) {  // Write(this, pBuf=r1, dwCount=r2)
                if (st.pos + r2 > buf.size()) buf.resize(st.pos + r2, 0);
                std::vector<u8> tmp(r2, 0);
                if (r2) uc_mem_read(uc, r1, tmp.data(), r2);
                if (r2) std::memcpy(buf.data() + st.pos, tmp.data(), r2);
                st.pos += r2;
                out = r2;
                break;
            }
            if (slot == 6) {  // GetInfo(this, AEEFileInfo* pi=r1): dwSize @ +8
                const u32 sz = static_cast<u32>(buf.size());
                if (r1) uc_mem_write(uc, r1 + 8, &sz, 4);
                out = 0;
                break;
            }
            if (slot == 9) {  // GetInfoEx(this, AEEFileInfoEx* pi=r1): dwSize @ +0x0c
                const u32 sz = static_cast<u32>(buf.size());
                if (r1) uc_mem_write(uc, r1 + 0x0c, &sz, 4);
                out = 0;
                break;
            }
            if (slot == 7) {  // Seek(this, seekType=r1, pos=r2) -> SUCCESS (0)
                const int32_t rel = static_cast<int32_t>(r2);
                int64_t np = static_cast<int64_t>(st.pos);
                if (r1 == 0)      np = rel;
                else if (r1 == 1) np = static_cast<int64_t>(buf.size()) + rel;
                else              np = np + rel;
                if (np < 0) np = 0;
                st.pos = static_cast<size_t>(np);
#if ZEEBO_ZWHEEL_BOOT_MUTANT_SEEK_RETURNS_OFFSET
                out = static_cast<u32>(st.pos);   // mentira: BREW IFile_Seek devolve SUCCESS
#else
                out = 0;
#endif
                break;
            }
            out = 0;
            break;
        }
        case F_IHIST: {  // AEECLSID_APPHISTORY (0x0100104f)
            if (slot <= 1) { out = 1; break; }
            if (slot == 4) { out = 27; break; }   // Next(): fim do histórico
            if (slot == 7) { poke(r1, 0x01070798u); out = 0; break; }
            out = 0;
            break;
        }
        default: {
            if (slot <= 1) { out = 1; break; }
            out = (slot == 2) ? 3u : 0u;
            break;
        }
    }

    if (fam == F_ISHELL && slot == 2 && h->ci_log.size() < 2000) {
        u32 produced = 0;
        if (r2) uc_mem_read(uc, r2, &produced, 4);
        h->ci_log.push_back({r1, out, produced, h->heap_cur});
        if (const char* tc = std::getenv("ZWHEEL_LLE_TRACE_CLS")) {
            if (static_cast<u32>(std::strtoul(tc, nullptr, 0)) == r1) {
                std::printf("    [trace-cls] clsid=0x%08x lr=0x%08x ppObj=0x%08x rc=0x%08x obj=0x%08x\n",
                            r1, lr, r2, out, produced);
            }
        }
    }
    uc_reg_write(uc, UC_ARM_REG_R0, &out);
    uc_reg_write(uc, UC_ARM_REG_PC, &lr);
    (void)fam_vtbl;
}

// ---------------------------------------------------------------------------
// Chamada reentrante ao guest (CreateInstance, HandleEvent, SendEvent síncrono).
// ---------------------------------------------------------------------------
static constexpr size_t kMaxDepth = 24;
static int g_depth = 0;

static u32 call_guest(Harness* h, u32 entry, u32 r0, u32 r1, u32 r2, u32 r3) {
    uc_engine* uc = h->uc;
    if (!entry) return 0xffffffffu;
    if (g_depth >= static_cast<int>(kMaxDepth)) return 0xffffffffu;

    const int regs[] = {UC_ARM_REG_R0, UC_ARM_REG_R1, UC_ARM_REG_R2, UC_ARM_REG_R3,
                        UC_ARM_REG_R4, UC_ARM_REG_R5, UC_ARM_REG_R6, UC_ARM_REG_R7,
                        UC_ARM_REG_R8, UC_ARM_REG_R9, UC_ARM_REG_R10, UC_ARM_REG_R11,
                        UC_ARM_REG_R12, UC_ARM_REG_SP, UC_ARM_REG_LR, UC_ARM_REG_PC};
    u32 saved[16];
    for (int i = 0; i < 16; ++i) uc_reg_read(uc, regs[i], &saved[i]);

    // Reentrância usa a MESMA pilha do guest (frames reais se empilham); só a
    // primeira chamada (SP fora da região) recebe o topo do stack do harness.
    u32 sp = saved[13];
    if (sp < STACK_BASE + 0x1000u || sp > STACK_TOP) sp = STACK_TOP - 0x1000u;
    uc_reg_write(uc, UC_ARM_REG_SP, &sp);
    const u32 sent = SENTINEL;
    uc_reg_write(uc, UC_ARM_REG_LR, &sent);
    uc_reg_write(uc, UC_ARM_REG_R0, &r0);
    uc_reg_write(uc, UC_ARM_REG_R1, &r1);
    uc_reg_write(uc, UC_ARM_REG_R2, &r2);
    uc_reg_write(uc, UC_ARM_REG_R3, &r3);

    ++g_depth;
    const uc_err err = uc_emu_start(uc, entry, SENTINEL, 0, 60000000ull);
    --g_depth;

    u32 ret = 0xffffffffu;
    if (err == UC_ERR_OK) {
        uc_reg_read(uc, UC_ARM_REG_R0, &ret);
    } else {
        u32 pc = 0, sp_now = 0;
        uc_reg_read(uc, UC_ARM_REG_PC, &pc);
        uc_reg_read(uc, UC_ARM_REG_SP, &sp_now);
        if (g_verbose) {
            u32 q[8] = {0}, lrf = 0;
            for (int i = 0; i < 8; ++i) uc_reg_read(uc, UC_ARM_REG_R0 + i, &q[i]);
            uc_reg_read(uc, UC_ARM_REG_LR, &lrf);
            std::printf("    [FAULT] entry=0x%08x err=%s pc=0x%08x sp=0x%08x depth=%d lr=0x%08x r0-r7=%08x %08x %08x %08x %08x %08x %08x %08x\n",
                        entry, uc_strerror(err), pc, sp_now, g_depth, lrf, q[0], q[1], q[2], q[3], q[4], q[5], q[6], q[7]);
            // Retornos provaveis na pilha (palavras impares em codigo Thumb de APPS/modulos).
            std::printf("    [FAULT-stack]");
            int shown = 0;
            for (u32 o = 0; o < 0x300 && shown < 14; o += 4) {
                u32 w = 0;
                if (uc_mem_read(uc, sp_now + o, &w, 4) != UC_ERR_OK) break;
                if ((w & 1u) && ((w >= 0x10000000u && w < 0x14000000u) || (w >= 0x16000000u && w < 0x16100000u))) {
                    std::printf(" +%x:%08x", o, w);
                    ++shown;
                }
            }
            std::printf("\n");
        }
        ret = 0xfffffffeu;
    }
    for (int i = 0; i < 16; ++i) uc_reg_write(uc, regs[i], &saved[i]);
    return ret;
}

// ---------------------------------------------------------------------------
static uint64_t g_mmio_ticks = 0;

static void hook_mmio_read(uc_engine* uc, uc_mem_type, uint64_t addr, int size, int64_t, void*) {
    ++g_mmio_ticks;
    const u32 v = static_cast<u32>((g_mmio_ticks / 2) * 1000);  // par de leituras estável
    uc_mem_write(uc, addr, &v, static_cast<size_t>(size));
}

// Loga leituras do descritor de superficie (largura/altura/pitch) no form.
static void hook_mem_read(uc_engine* uc, uc_mem_type, uint64_t addr, int size, int64_t, void* ud) {
    auto* h = static_cast<Harness*>(ud);
    if (addr < h->rdwatch_lo || addr >= h->rdwatch_hi) return;
    if (h->rdwatch_hits >= 24) return;
    ++h->rdwatch_hits;
    u32 pcv = 0;
    uc_reg_read(uc, UC_ARM_REG_PC, &pcv);
    std::printf("    [desc-read] +0x%03x size=%d pc=0x%08x\n",
                static_cast<unsigned>(addr - h->rdwatch_lo), size, pcv);
}

// Loga escritas na faixa vigiada (o objeto do form) com PC e offset.
static void hook_mem_write(uc_engine* uc, uc_mem_type, uint64_t addr, int size, int64_t value, void* ud) {
    auto* h = static_cast<Harness*>(ud);
    if (!h->freed_now.empty() && g_verbose && std::getenv("ZWHEEL_LLE_TRACE_UAF")) {   // escrita do guest em bloco ja liberado
        auto it = h->blk_size.upper_bound(static_cast<u32>(addr));
        if (it != h->blk_size.begin()) {
            --it;
            static int un = 0;
            if (h->freed_now.count(it->first) && addr < it->first + it->second && un < 25) {
                ++un;
                u32 pcv = 0, lrv = 0;
                uc_reg_read(uc, UC_ARM_REG_PC, &pcv);
                uc_reg_read(uc, UC_ARM_REG_LR, &lrv);
                std::printf("    [uaf] escrita em bloco liberado 0x%08x+0x%x (tam %u) pc=0x%08x lr=0x%08x\n", it->first, static_cast<unsigned>(addr - it->first), it->second, pcv, lrv);
            }
        }
    }
    // ZWHEEL_LLE_WATCH=0xADDR[:len]: loga as primeiras escritas na faixa com PC/LR/valor.
    {
        static const char* wv = std::getenv("ZWHEEL_LLE_WATCH");
        static u32 wlo = 0, whi = 0;
        static bool wparsed = false;
        if (wv && !wparsed) {
            wparsed = true;
            char* e = nullptr;
            wlo = static_cast<u32>(std::strtoul(wv, &e, 0));
            whi = wlo + (e && *e == ':' ? static_cast<u32>(std::strtoul(e + 1, nullptr, 0)) : 4u);
        }
        static int wn = 0;
        if (wv && addr >= wlo && addr < whi && wn < 40) {
            ++wn;
            u32 pcv = 0, lrv = 0;
            uc_reg_read(uc, UC_ARM_REG_PC, &pcv);
            uc_reg_read(uc, UC_ARM_REG_LR, &lrv);
            std::printf("    [watch] 0x%08llx size=%d val=0x%llx pc=0x%08x lr=0x%08x depth=%d\n",
                        static_cast<unsigned long long>(addr), size, static_cast<unsigned long long>(value), pcv, lrv, g_depth);
        }
    }
    // ZWHEEL_LLE_WATCH_VAL=0xVALOR: loga escritas de 32 bits com esse valor (ou de 16 bits com a
    // metade baixa), para achar quem grava um ponteiro do harness onde se esperava um numero.
    {
        static const char* vv = std::getenv("ZWHEEL_LLE_WATCH_VAL");
        static u32 want = 0;
        static bool vparsed = false;
        if (vv && !vparsed) { vparsed = true; want = static_cast<u32>(std::strtoul(vv, nullptr, 0)); }
        static int vn = 0;
        const bool hit = vv && vn < 30 &&
                         ((size == 4 && static_cast<u32>(value) == want) ||
                          (size == 2 && (static_cast<u32>(value) & 0xffffu) == (want & 0xffffu) && (want & 0xffffu) > 0x100u));
        if (hit) {
            ++vn;
            u32 pcv = 0, lrv = 0;
            uc_reg_read(uc, UC_ARM_REG_PC, &pcv);
            uc_reg_read(uc, UC_ARM_REG_LR, &lrv);
            std::printf("    [watch-val] 0x%08llx size=%d val=0x%llx pc=0x%08x lr=0x%08x\n",
                        static_cast<unsigned long long>(addr), size, static_cast<unsigned long long>(value), pcv, lrv);
        }
    }
    // Quem escreve no canvas? (ZWHEEL_LLE_CANVAS_WRITERS=1): primeiras escritas com PC/LR.
    if (addr >= CANVAS && addr < CANVAS + CANVAS_SIZE && h->cw_n < 12 && std::getenv("ZWHEEL_LLE_CANVAS_WRITERS")) {
        ++h->cw_n;
        u32 pcv = 0, lrv = 0, spv = 0;
        uc_reg_read(uc, UC_ARM_REG_PC, &pcv);
        uc_reg_read(uc, UC_ARM_REG_LR, &lrv);
        uc_reg_read(uc, UC_ARM_REG_SP, &spv);
        std::printf("    [canvas-write] +0x%06x size=%d val=0x%llx pc=0x%08x lr=0x%08x sp=0x%08x depth=%d\n",
                    static_cast<unsigned>(addr - CANVAS), size, static_cast<unsigned long long>(value),
                    pcv, lrv, spv, g_depth);
    }
    // Escritas no ppObj da sonda: revela se o modulo escreve mais que 4 bytes.
    if (h->probe_va && addr >= h->probe_va && addr < h->probe_va + 16u) {
        ++h->probe_writes[static_cast<u32>(addr - h->probe_va)];
    }
    // O applet guarda o widget/form ativo em pApplet+0x3580: qualquer escrita ali
    // revela quem elege o form ativo.
    if (h->p_applet && addr >= h->p_applet + 0x28u && addr < h->p_applet + 0x30u) {
        u32 pc = 0, lr = 0;
        uc_reg_read(uc, UC_ARM_REG_PC, &pc);
        uc_reg_read(uc, UC_ARM_REG_LR, &lr);
        if (h->icm_writes < 20) {
            ++h->icm_writes;
            std::printf("    [icm-write] pApplet+%02x = 0x%08llx pc=0x%08x lr=0x%08x\n",
                        static_cast<unsigned>(addr - h->p_applet),
                        static_cast<unsigned long long>(value), pc, lr);
        }
    }
    if (h->p_applet && addr >= h->p_applet + 0x3580u && addr < h->p_applet + 0x3584u) {
        u32 pc = 0, lr = 0;
        uc_reg_read(uc, UC_ARM_REG_PC, &pc);
        uc_reg_read(uc, UC_ARM_REG_LR, &lr);
        if (h->active_writes < 20) {
            ++h->active_writes;
            std::printf("    [active-write] pApplet+0x3580 = 0x%08llx pc=0x%08x lr=0x%08x\n",
                        static_cast<unsigned long long>(value), pc, lr);
        }
    }
    if (addr < h->watch_lo || addr >= h->watch_hi) return;
    if (h->watch_hits >= h->watch_limit) return;
    u32 pc = 0, lr = 0;
    uc_reg_read(uc, UC_ARM_REG_PC, &pc);
    uc_reg_read(uc, UC_ARM_REG_LR, &lr);
    ++h->watch_hits;
    std::printf("    [form-write] +0x%03x size=%d val=0x%08llx pc=0x%08x lr=0x%08x\n",
                static_cast<unsigned>(addr - h->watch_lo), size,
                static_cast<unsigned long long>(value), pc, lr);
}

static bool hook_mem_unmapped(uc_engine* uc, uc_mem_type, uint64_t addr, int, int64_t, void*) {
    if (g_verbose) {
        u32 pc = 0, lr = 0;
        uc_reg_read(uc, UC_ARM_REG_PC, &pc);
        uc_reg_read(uc, UC_ARM_REG_LR, &lr);
        std::printf("    [UNMAPPED] addr=0x%08llx pc=0x%08x lr=0x%08x\n",
                    static_cast<unsigned long long>(addr), pc, lr);
    }
    return false;
}

// Captura o pApplet assim que AEEApplet_New retorna, para que o SendEvent
// síncrono (AEEEvent 0x7b0a) disparado durante AEEApplet_Init seja entregue
// ao HandleEvent do próprio applet, como o shell faz.
static void hook_applet_capture(uc_engine* uc, uint64_t, uint32_t, void* ud) {
    auto* h = static_cast<Harness*>(ud);
    u32 r4 = 0;
    uc_reg_read(uc, UC_ARM_REG_R4, &r4);
    if (!r4) return;
    u32 p = 0;
    if (uc_mem_read(uc, r4, &p, 4) != UC_ERR_OK || !p) return;
    // Só aceita ponteiros que caem no heap do harness: o hook dispara no meio
    // de qualquer frame que passe por esse endereço.
    if (p < 0x30000000u || p >= 0x32000000u) return;
    h->p_applet = p;
    u32 vt = 0;
    if (uc_mem_read(uc, p, &vt, 4) == UC_ERR_OK && vt) {
        u32 hevt = 0;
        if (uc_mem_read(uc, vt + 8, &hevt, 4) == UC_ERR_OK) h->app_hevt = hevt;
    }
}

int main() {
    if (const char* cv = std::getenv("ZWHEEL_LLE_COV")) {   // faixa lo:hi de PCs a cobrir
        char* e = nullptr;
        g_cov_lo = static_cast<u32>(std::strtoul(cv, &e, 0));
        g_cov_hi = e && *e == ':' ? static_cast<u32>(std::strtoul(e + 1, nullptr, 0)) : g_cov_lo + 0x1000u;
    }
    // ---------------- caminhos do material ----------------
    const fs::path here = fs::current_path();
    auto pick = [&](const std::vector<fs::path>& cands) -> fs::path {
        for (const auto& c : cands) {
            std::error_code ec;
            if (fs::is_regular_file(c, ec) || fs::is_directory(c, ec)) return c;
        }
        return {};
    };
    const fs::path apps_path = pick({here / "../../nand/1.1.2_APPS.bin", here / "nand/1.1.2_APPS.bin",
                                     "nand/1.1.2_APPS.bin"});
    if (apps_path.empty()) skip("nand/1.1.2_APPS.bin ausente (clean clone)");

    const fs::path title_dir = pick({
        fs::path(std::getenv("HOME") ? std::getenv("HOME") : "") / ".Tuxality/Infuse/brew/mod/274755",
        fs::path(std::getenv("HOME") ? std::getenv("HOME") : "") /
            ".config/zeebx/cache/base-6da32f373dbddadb6c42131c9eb5d30816b7cc8690563b4d98fd3edfc60c0f0a/mod/274755",
    });
    if (title_dir.empty()) skip("pacote do titulo 274755 ausente (clean clone)");

    const fs::path mod_path = title_dir / "tectoy.mod";
    std::error_code ec;
    if (!fs::is_regular_file(mod_path, ec)) skip("tectoy.mod ausente (clean clone)");

    Harness h;

    // ---------------- APPS.bin ----------------
    if (!read_file(apps_path, &h.apps)) skip("APPS.bin ilegivel");
    std::vector<Seg> segs;
    if (!parse_elf(h.apps, &segs)) { std::printf("RED:firmware — APPS.bin nao e ELF valido\n"); return 1; }

    if (uc_open(UC_ARCH_ARM, UC_MODE_ARM, &h.uc) != UC_ERR_OK) {
        std::printf("RED:firmware — uc_open falhou\n");
        return 1;
    }
    uc_engine* uc = h.uc;

    for (const auto& s : segs) {
        const u32 base = s.va & ~0xfffu;
        const u32 end  = (s.va + (s.filesz > s.memsz ? s.filesz : s.memsz) + 0xfffu) & ~0xfffu;
        uc_mem_map(uc, base, end - base, UC_PROT_ALL);
        if (s.filesz) uc_mem_write(uc, s.va, h.apps.data() + s.off, s.filesz);
    }

    uc_mem_map(uc, 0xff000000u, 0x10000u, UC_PROT_ALL);   // UTCB / TLS L4e
    uc_mem_map(uc, 0xc5400000u, 0x10000u, UC_PROT_ALL);   // timer de alta resolução
    uc_mem_map(uc, STACK_BASE, STACK_TOP - STACK_BASE, UC_PROT_ALL); // stack
    uc_mem_map(uc, 0x2f000000u, 0x00040000u, UC_PROT_ALL); // objetos/trampolins
    uc_mem_map(uc, CANVAS, CANVAS_SIZE, UC_PROT_ALL);      // canvas RGB565
    uc_mem_map(uc, 0x30000000u, 0x02000000u, UC_PROT_ALL); // heap
    uc_mem_map(uc, MOD_BASE - 0x1000u, 0x00200000u, UC_PROT_ALL); // tectoy.mod

    // ---------------- TLS + ambiente ----------------
    {
        const u32 tls = 0x2f003200u, sub = 0x2f003220u, ienv = IENV_OBJ;
        uc_mem_write(uc, 0xff000ff0u, &tls, 4);
        uc_mem_write(uc, tls + 4, &sub, 4);
        uc_mem_write(uc, sub + 8, &ienv, 4);
        // Contexto da tarefa (sub = [tls+4]): +0x6c e o topo de uma pilha de ponteiros
        // que o codigo de widgets/forms (0x108E5B98) empurra com `top += 4; *top = r4`.
        // O boot do SO deixa isso apontando para uma area real; NULL escrevia em 0x4.
        const u32 pushstack = 0x2f005000u - 4u;
        uc_mem_write(uc, sub + 0x6c, &pushstack, 4);
    }

    // ---------------- objetos de plataforma + trampolins ----------------
    {
        const struct { u32 obj, vt; } objs[] = {
            {ISHELL_OBJ, ISHELL_VT}, {IDISP_OBJ, IDISP_VT}, {IFMGR_OBJ, IFMGR_VT},
            {IFONT_OBJ, IFONT_VT},   {IENV_OBJ, IENV_VT},   {IBMP_OBJ, IBMP_VT},
            {IHEAP_OBJ, IHEAP_VT},   {ISCB_OBJ, ISCB_VT},   {ISIG_OBJ, ISIG_VT},
            {IGL_OBJ, IGL_VT},       {IEGL_OBJ, IEGL_VT},   {IHIST_OBJ, IHIST_VT},
            {IIMG_OBJ, IIMG_VT},     {IMED_OBJ, IMED_VT},     {IHID_OBJ, IHID_VT},   {IDEV_OBJ, IDEV_VT},
        };
        for (const auto& o : objs) uc_mem_write(uc, o.obj, &o.vt, 4);
        // O bitmap do dispositivo aponta para o canvas: +0x08 e onde o codigo do
        // applet le o ponteiro de pixels (visto em tectoy+0x65408).
        const u32 canvas_va = CANVAS;
        uc_mem_write(uc, IBMP_OBJ + 8, &canvas_va, 4);
        const u32 shell = ISHELL_OBJ, disp = IDISP_OBJ;
        uc_mem_write(uc, APPCTX_OBJ + 0x0c, &shell, 4);
        uc_mem_write(uc, APPCTX_OBJ + 0x14, &disp, 4);

        const u32 bx_lr = 0xe12fff1eu;
        for (u32 i = 0; i < 1216u; ++i) uc_mem_write(uc, TRAMP_BASE + i * 4u, &bx_lr, 4);

        auto fill = [&](int fam, u32 vt, u32 nslots) {
            for (u32 s = 0; s < nslots; ++s) {
                const u32 t = TRAMP_BASE + (fam_base(fam) + s) * 4u;
                uc_mem_write(uc, vt + s * 4u, &t, 4);
            }
        };
        fill(F_ISHELL, ISHELL_VT, 64);
        fill(F_IDISPLAY, IDISP_VT, 64);
        fill(F_IFILEMGR, IFMGR_VT, 64);
        fill(F_IFONT, IFONT_VT, 64);
        fill(F_IENV, IENV_VT, 64);
        fill(F_IBITMAP, IBMP_VT, 64);
        fill(F_ISCB, ISCB_VT, 64);
        fill(F_ISIG, ISIG_VT, 64);
        fill(F_IHEAP, IHEAP_VT, 64);
        fill(F_IHIST, IHIST_VT, 64);
        fill(F_IGL, IGL_VT, kGlSize);
        fill(F_IEGL, IEGL_VT, kGlSize);
        fill(F_IIMG, IIMG_VT, 64);
        fill(F_IMED, IMED_VT, 64);
        fill(F_IHID, IHID_VT, 64);
        fill(F_IDEV, IDEV_VT, 64);
        // Tabelas de lock do kernel (APPS 0x1145B520/0x1145B524): o firmware as aloca no
        // boot do SO, que o harness nao executa. A funcao de lock em 0x1112FBD8 (id 0..7)
        // desreferencia os dois ponteiros; com NULL ela escrevia em memoria nao mapeada.
        {
            const u32 owner_tbl = 0x2f004400u, lock_tbl = 0x2f004440u;
            const u8 zeros[64] = {0};
            uc_mem_write(uc, owner_tbl, zeros, sizeof(zeros));
            uc_mem_write(uc, lock_tbl, zeros, sizeof(zeros));
            uc_mem_write(uc, 0x1145b520u, &owner_tbl, 4);
            uc_mem_write(uc, 0x1145b524u, &lock_tbl, 4);
            // Tabela indexada do SO (global 0x1145B504; 0x103B4AD0 le [[0x1145B50C] + id*8 + 4]):
            // o init do SO a preenche; sem ela o ctor do ICM le o endereco 0xC. Entradas zeradas
            // (valor derivado so da forma do codigo; o conteudo real e desconhecido).
            {
                const u32 os_tbl = 0x2f004500u;
                const u8 z2[0x200] = {0};
                uc_mem_write(uc, os_tbl, z2, sizeof(z2));
                uc_mem_write(uc, 0x1145b50cu, &os_tbl, 4);
            }
            // Taxa do relogio de sono: o init de tempo do SO (0x1106DBBC) chama
            // set_rate(1<<15) = 32768 Hz, que grava em [0x11A75468+0xC]. Sem isso a
            // conversao ticks->ms (0x10C9730C) divide por zero e o firmware aborta
            // ("Arithmetic exception: Divide By Zero").
            const u32 tick_hz = 32768u;
            uc_mem_write(uc, 0x11a75468u + 0xcu, &tick_hz, 4);
        }

        // vtable de IFile: só um despachante (família F_IFILE não tem objeto fixo)
        for (u32 s = 0; s < 64u; ++s) {
            const u32 t = TRAMP_BASE + (fam_base(F_IFILE) + s) * 4u;
            uc_mem_write(uc, IFILE_VT + s * 4u, &t, 4);
        }
    }

    uc_hook hk_code, hk_mmio, hk_unmapped, hk_applet;
    uc_hook_add(uc, &hk_code, UC_HOOK_CODE, reinterpret_cast<void*>(hook_code), &h, 1, 0);
    uc_hook hk_w0;
    uc_hook_add(uc, &hk_w0, UC_HOOK_MEM_WRITE, reinterpret_cast<void*>(hook_mem_write), &h, 1, 0);
    uc_hook_add(uc, &hk_mmio, UC_HOOK_MEM_READ, reinterpret_cast<void*>(hook_mmio_read), nullptr,
                0xc5400000ull, 0xc5401000ull);
    uc_hook_add(uc, &hk_unmapped, UC_HOOK_MEM_UNMAPPED, reinterpret_cast<void*>(hook_mem_unmapped), nullptr,
                1, 0);

    // ---------------- ROMFS ConstFile ----------------
    for (u32 va = CONSTFILE_DIR_START; va < CONSTFILE_DIR_END; va += 4u) {
        const u8* sp = va_ptr(h.apps, segs, va);
        if (!sp) break;
        const u32 desc_va = rd32(sp);
        if (!desc_va) break;
        const u8* dp = va_ptr(h.apps, segs, desc_va);
        if (!dp) continue;
        RomfsEntry e;
        e.path_va   = rd32(dp + 0);
        e.payload_sz = rd32(dp + 8);
        e.prefix_sz  = rd32(dp + 12);
        e.total_sz   = rd32(dp + 16);
        e.data_va    = rd32(dp + 20);
        const u8* psp = va_ptr(h.apps, segs, e.path_va);
        if (!psp) continue;
        e.path = std::string(reinterpret_cast<const char*>(psp));
        h.romfs.push_back(e);
    }
    check(h.romfs.size() == CONSTFILE_EXPECTED, "romfs-constfile",
          "diretorio ConstFile do 1.1.2_APPS.bin tem 178 descritores");
    if (h.romfs.size() != CONSTFILE_EXPECTED) {
        std::printf("     (encontrados %zu)\n", h.romfs.size());
    }

    // VFS = ROMFS do firmware + diretório do título
    for (const auto& e : h.romfs) {
        const u8* d = va_ptr(h.apps, segs, e.data_va);
        if (!d) continue;
        std::vector<u8> blob;
        if (e.total_sz > e.prefix_sz) {
            blob.assign(d + e.prefix_sz, d + e.total_sz);
        }
        h.vfs[lower_slash(e.path)] = std::move(blob);
    }
    {
        for (const auto& de : fs::recursive_directory_iterator(title_dir, ec)) {
            if (!de.is_regular_file()) continue;
            std::string rel = fs::relative(de.path(), title_dir).generic_string();
            std::vector<u8> buf;
            if (!read_file(de.path(), &buf)) continue;
            h.vfs["fs:/mod/274755/" + lower_slash(rel)] = std::move(buf);
        }
        // Os mesmos recursos também aparecem sob o AppID privado.
        std::vector<std::pair<std::string, std::vector<u8>>> dup;
        for (const auto& kv : h.vfs) {
            if (kv.first.rfind("fs:/mod/274755/", 0) == 0) {
                dup.emplace_back("fs:/~0x01070798/" + kv.first.substr(16), kv.second);
            }
        }
        for (auto& kv : dup) h.vfs[kv.first] = std::move(kv.second);
        h.vfs["fs:/mod/274755/preloaded.cfg"]  = std::vector<u8>();
        h.vfs["fs:/~0x01070798/preloaded.cfg"] = std::vector<u8>();
    }

    // ZWHEEL_LLE_VFS_TOUCH="a.tmp;b/c.dat": cria arquivos vazios no VFS antes do boot (ex.: ttgmrun.tmp, que
    // 0x160777A0 testa em EVT_APP_START para escolher entre a animacao de abertura e o fluxo normal).
    if (const char* vt = std::getenv("ZWHEEL_LLE_VFS_TOUCH")) {
        std::string all = vt;
        size_t pos = 0;
        while (pos <= all.size()) {
            const size_t nx = all.find(';', pos);
            const std::string one = all.substr(pos, nx == std::string::npos ? std::string::npos : nx - pos);
            if (!one.empty()) h.vfs[norm_vfs(one)] = std::vector<u8>();
            if (nx == std::string::npos) break;
            pos = nx + 1;
        }
    }

    // ---------------- módulos XIP reais do firmware ----------------
    const char* kXip[] = {"forms", "widgets", "isql", "icontrols", "imenu", "framewidget", "qcsans_ttf", "btfe"};
    int xip_found = 0;
    for (const char* stem : kXip) {
        // O diretório do .mod nem sempre repete o nome (qcsans_ttf vive em
        // fs:/mod/btfe/), então casa pelo basename e deduplica por data_va.
        const std::string want = std::string(stem) + ".mod";
        const RomfsEntry* ent = nullptr;
        u32 seen_va = 0;
        for (const auto& e : h.romfs) {
            if (e.prefix_sz != 8) continue;
            const std::string lo = lower_slash(e.path);
            const std::string base = lo.substr(lo.rfind('/') + 1);
            if (base != want) continue;
            bool dup = false;
            for (const auto& m : h.mods) if (m.code_va == e.data_va + 8) dup = true;
            if (dup) { seen_va = e.data_va; continue; }
            ent = &e;
            break;
        }
        (void)seen_va;
        if (!ent) continue;
        ++xip_found;

        ModuleSlot m;
        m.stem     = stem;
        m.code_va  = ent->data_va + 8;           // [data_va]=0x10000, [data_va+4]=helper table
        const u32 pp = 0x2e010000u;
        const u32 zero = 0;
        uc_mem_write(uc, pp, &zero, 4);
        const u32 rc = call_guest(&h, m.code_va, ISHELL_OBJ, 0, pp, 0);
        u32 pmod = 0, vt = 0;
        uc_mem_read(uc, pp, &pmod, 4);
        m.p_module = pmod;
        if (rc == 0 && pmod) {
            uc_mem_read(uc, pmod, &vt, 4);
            if (vt) uc_mem_read(uc, vt + 8, &m.ci_fn, 4);
        }
        if (g_verbose) {
            std::printf("    [MOD] %-12s code=0x%08x rc=%u pModule=0x%08x CreateInstance=0x%08x\n",
                        stem, m.code_va, rc, m.p_module, m.ci_fn);
        }
        h.mods.push_back(m);
    }
    check(xip_found == 8, "romfs-constfile", "8 modulos XIP embutidos (forms/widgets/isql/icontrols/imenu/framewidget/qcsans_ttf/btfe)");

    // Instancia classes nativas de ROM: prova que os módulos XIP estão vivos.
    {
        struct Probe { const char* name; u32 clsid; };
        const Probe probes[] = {
            {"forms (0x01028e51)",    0x01028e51u},
            {"widgets (0x01028e35)",  0x01028e35u},
            {"widgets (0x01028e2a)",  0x01028e2au},
            {"widgets (0x01028e14)",  0x01028e14u},
            {"isql (0x0102c4e8)",     0x0102c4e8u},
        };
        for (const auto& p : probes) {
            bool ok = false;
            for (const auto& m : h.mods) {
                if (!m.p_module || !m.ci_fn) continue;
                const u32 pp = 0x2e010020u;
                const u32 zero = 0;
                uc_mem_write(uc, pp, &zero, 4);
                const u32 rc = call_guest(&h, m.ci_fn, m.p_module, ISHELL_OBJ, p.clsid, pp);
                u32 obj = 0;
                uc_mem_read(uc, pp, &obj, 4);
                if (rc == 0 && obj) { ok = true; break; }
            }
            char msg[160];
            std::snprintf(msg, sizeof(msg), "CreateInstance nativo de %s", p.name);
            check(ok, "xip-modules", msg);
        }
    }

    // ---------------- tectoy.mod: AEEMod_Load ----------------
    {
        std::vector<u8> mod;
        if (!read_file(mod_path, &mod)) skip("tectoy.mod ilegivel");
        uc_mem_write(uc, MOD_BASE, mod.data(), mod.size());
        const u32 pfx_lo = 0x00010000u, pfx_hi = AEE_HELPER_TABLE_VA;
        uc_mem_write(uc, MOD_BASE - 8u, &pfx_lo, 4);
        uc_mem_write(uc, MOD_BASE - 4u, &pfx_hi, 4);

        const u32 pp = 0x2e010040u, zero = 0;
        uc_mem_write(uc, pp, &zero, 4);
        const u32 rc = call_guest(&h, MOD_BASE, ISHELL_OBJ, 0, pp, 0);
        u32 pmod = 0, vt = 0, ci = 0;
        uc_mem_read(uc, pp, &pmod, 4);
        if (pmod) {
            uc_mem_read(uc, pmod, &vt, 4);
            if (vt) uc_mem_read(uc, vt + 8, &ci, 4);
        }
        check(rc == 0 && pmod != 0 && ci != 0, "xip-modules",
              "AEEMod_Load real de tectoy.mod publica IModule::CreateInstance");
        if (!(rc == 0 && pmod && ci)) {
            std::printf("     rc=%u pModule=0x%08x CreateInstance=0x%08x\n", rc, pmod, ci);
            std::printf("total fails=%d\n", g_fails);
            return 1;
        }
        h.mods.push_back({"tectoy", MOD_BASE, pmod, ci});

        // O .mod BREW v1 é comprimido no arquivo: o AEEMod_Load decompõe em
        // memória. Dump dessa memória é o que permite analisar o código real.
        if (const char* mp = std::getenv("ZWHEEL_LLE_DUMP_MOD")) {
            std::vector<u8> img(4u << 20, 0);
            size_t got_bytes = 0;
            for (size_t off = 0; off < img.size(); off += 0x10000u) {
                if (uc_mem_read(uc, MOD_BASE + off, img.data() + off, 0x10000u) != UC_ERR_OK) break;
                got_bytes = off + 0x10000u;
            }
            if (got_bytes) {
                if (FILE* mf = std::fopen(mp, "wb")) {
                    std::fwrite(img.data(), 1, img.size(), mf);
                    std::fclose(mf);
                    std::printf("     mod decomposto: %s (base 0x%08x)\n", mp, MOD_BASE);
                }
            }
        }

        // ---------------- PrefsDB_Init (+0x530b4) ----------------
        {
            const u32 prefs = alloc_heap(&h, 0x600);
            h.opened.clear();
            h.missed.clear();
            const u32 fn = MOD_CODE + (0x530b4u - 0x10200u);
            const u32 prc = call_guest(&h, fn, prefs, ISHELL_OBJ, 0, 0);
            u32 mgr = 0, conn = 0;
            uc_mem_read(uc, prefs + 4, &mgr, 4);
            uc_mem_read(uc, prefs + 8, &conn, 4);

            bool saw_db = false;
            for (const auto& o : h.opened) {
                const std::string lo = lower_slash(o);
                if (lo == "tt_prefs.db") saw_db = true;
            }
            check(prc == 0 && mgr != 0, "prefsdb",
                  "PrefsDB_Init == 0 e pISQLMgr != 0 (isql.mod + IFile/IFileMgr reais)");
            if (!saw_db && g_verbose) std::printf("    (PrefsDB_Init nao abriu tt_prefs.db)\n");
        }

        // ---------------- CreateInstance(0x01070798) ----------------
        h.p_applet = 0;
        h.app_hevt = 0;
        h.events.clear();
        h.opened.clear();
        h.missed.clear();

        // Despacha o SendEvent(0x7b0a) síncrono para o applet logo que o
        // AEEApplet_New publica o ponteiro, como o shell faz.
        uc_hook_add(uc, &hk_applet, UC_HOOK_CODE,
                    reinterpret_cast<void*>(hook_applet_capture), &h,
                    static_cast<uint64_t>(MOD_CODE) + 0x1080u,
                    static_cast<uint64_t>(MOD_CODE) + 0x1084u);

        const u32 pp_app = 0x2e010060u, zero2 = 0;
        uc_mem_write(uc, pp_app, &zero2, 4);
        const u32 rc_ci = call_guest(&h, ci, pmod, ISHELL_OBJ, 0x01070798u, pp_app);
        u32 p_app = 0;
        uc_mem_read(uc, pp_app, &p_app, 4);
        if (!p_app) p_app = h.p_applet;
        if (p_app) {
            u32 vt2 = 0, hevt = 0;
            uc_mem_read(uc, p_app, &vt2, 4);
            if (vt2) uc_mem_read(uc, vt2 + 8, &hevt, 4);
            h.p_applet = p_app;
            h.app_hevt = hevt;
            if (g_verbose) {
                u32 w[8] = {0, 0, 0, 0, 0, 0, 0, 0};
                uc_mem_read(uc, p_app, w, sizeof(w));
                std::printf("    [applet] p=0x%08x words:", p_app);
                for (u32 x : w) std::printf(" 0x%08x", x);
                std::printf("\n    [applet] HandleEvent real=0x%08x (pApplet+0x18)\n", w[6]);
            }
        }

        char msg[200];
        std::snprintf(msg, sizeof(msg),
                      "CreateInstance(0x01070798) == 0 (rc=%u) e pApplet=0x%08x com HandleEvent=0x%08x",
                      rc_ci, h.p_applet, h.app_hevt);
        check(rc_ci == 0 && h.p_applet != 0 && h.app_hevt >= MOD_CODE &&
                  h.app_hevt < MOD_BASE + 0x200000u, "applet-create", msg);

        int evt_7b0a = 0;
        for (const auto& e : h.events) if (e.evt == 0x7b0au) ++evt_7b0a;
        std::snprintf(msg, sizeof(msg),
                      "applet enviou %d evento(s) AEEEvent 0x7b0a a si mesmo na criacao", evt_7b0a);
        check(evt_7b0a > 0, "events", msg);

        if (h.p_applet && h.app_hevt) {
            h.tail_n = 0;
            const u32 src = call_guest(&h, h.app_hevt, h.p_applet, 0, 0, 0);  // EVT_APP_START
            if (std::getenv("ZWHEEL_LLE_TAIL")) {
                std::printf("    [tail] ultimos PCs do tectoy em EVT_APP_START:");
                const u32 n0 = h.tail_n < 64u ? 0u : h.tail_n - 64u;
                for (u32 i = n0 & ~1u; i + 1 < h.tail_n; i += 2)
                    std::printf(" %x>%x", h.tail[i % 64u] - 0x16000000u, h.tail[(i + 1) % 64u] - 0x16000000u);
                std::printf("\n");
            }
            // BREW: HandleEvent devolve TRUE quando trata o evento. Ate aqui o
            // EVT_APP_START devolvia 0 porque a cadeia de init abortava no primeiro
            // erro (DLQUEUE_Init, system control, GIF, form de video); com todas as
            // dependencias atendidas ele devolve 1, e esse e o portao.
            std::snprintf(msg, sizeof(msg),
                          "HandleEvent(EVT_APP_START) == TRUE: cadeia de init concluida (rc=%u)", src);
            check(src == 1, "app-start", msg);
        } else {
            check(false, "app-start", "sem pApplet/HandleEvent para iniciar o applet");
        }

        // ---- bateria de eventos + bombeamento de timers ----
        // Cada evento é entregue ao HandleEvent e, em seguida, os timers
        // registrados são disparados: é assim que o shell real avança o applet
        // entre dois eventos de input.
        size_t fired = 0;
        auto pump = [&]() {
            if (std::getenv("ZWHEEL_LLE_VCLOCK")) {
                // Relogio virtual: o timer mais proximo dispara no seu instante (disparo unico, como o ISHELL_SetTimer);
                // callbacks que se rearmam voltam com novo prazo. Horizonte por rodada: ZWHEEL_LLE_VCLOCK=ms (padrao 1000).
                const u32 horizon = h.uptime + std::max(1, std::atoi(std::getenv("ZWHEEL_LLE_VCLOCK")));
                static const u32 vmax = std::getenv("ZWHEEL_LLE_VCLOCK_MAX") ? static_cast<u32>(std::atoi(std::getenv("ZWHEEL_LLE_VCLOCK_MAX"))) : 0u;   // teto de tempo virtual total (ms)
                while (fired < 400 && !h.timers.empty() && !(vmax && h.uptime >= vmax)) {
                    auto it = std::min_element(h.timers.begin(), h.timers.end(), [](const Harness::Timer& a, const Harness::Timer& b) { return a.due < b.due; });
                    if (it->due > horizon) break;
                    const Harness::Timer t = *it;
                    h.timers.erase(it);
                    if (t.due > h.uptime) h.uptime = t.due;
                    if (t.pfn) { call_guest(&h, t.pfn, t.puser, 0, 0, 0); ++fired; }
                }
                if (h.uptime < horizon) h.uptime = horizon;
                return;
            }
            for (int round = 0; round < 2 && fired < 400; ++round) {
                const std::vector<Harness::Timer> snapshot = h.timers;  // callbacks cancelam
                if (snapshot.empty()) break;
                for (const auto& t : snapshot) {
                    if (fired >= 400) break;
                    if (!t.pfn) continue;
                    if (std::getenv("ZWHEEL_LLE_ONESHOT_TIMERS")) {   // ISHELL_SetTimer e de disparo unico: sai da lista ao disparar
                        const auto it = std::find_if(h.timers.begin(), h.timers.end(), [&](const Harness::Timer& x) { return x.pfn == t.pfn && x.puser == t.puser; });
                        if (it == h.timers.end()) continue;   // cancelado por um callback anterior da mesma rodada
                        h.timers.erase(it);
                    }
                    call_guest(&h, t.pfn, t.puser, 0, 0, 0);
                    ++fired;
                }
            }
        };
        // O IImage do GIF de abertura notifica a conclusao do decode: o shell real
        // chama pfn(pUser, IImage, AEEImageInfo*, nErr=0) de forma assincrona.
        if (h.img_pfn && !std::getenv("ZWHEEL_LLE_NO_IMG_NOTIFY")) {
            const u32 info = 0x2f003f40u;
            const u16 inf[8] = {640, 480, 640, 1, 256, 0, 0, 0};   // cx cy cxFrame nFrames nColors
            uc_mem_write(uc, info, inf, sizeof(inf));
            const u32 nrc = call_guest(&h, h.img_pfn, h.img_user, h.img_obj ? h.img_obj : IIMG_OBJ, info, 0);
            std::printf("INFO:img-notify — callback do IImage 0x%08x(user=0x%08x) -> rc=0x%08x\n",
                        h.img_pfn, h.img_user, nrc);
        }
        pump();
        {
            // Instala a vigilância de escritas no form que o applet expõe, para
            // descobrir se/como ele é configurado (attach de widgets).
            u32 held_form = 0;
            if (h.p_applet) uc_mem_read(uc, h.p_applet + 0x24, &held_form, 4);
            if (held_form) {
                u32 vt0 = 0;
                uc_mem_read(uc, held_form, &vt0, 4);
                for (u32 s0 = 0; s0 < 32 && vt0; ++s0) {
                    u32 fn = 0;
                    if (uc_mem_read(uc, vt0 + s0 * 4u, &fn, 4) != UC_ERR_OK) break;
                    const bool is_code = (fn >= 0x10425ed4u && fn < 0x1042a400u) ||
                                         (fn >= 0x11339580u && fn < 0x11360000u);
                    if (is_code) { h.form_vt_fns.push_back(fn); h.form_vt_slots.push_back(s0); }
                }
                // Mesmo mapeamento para o ZEEBOMCP, se existir.
                for (const auto& c : h.created) {
                    if (c.clsid != 0x01006c05u || !c.vt) continue;
                    for (u32 s0 = 0; s0 < 48; ++s0) {
                        u32 fn = 0;
                        if (uc_mem_read(uc, c.vt + s0 * 4u, &fn, 4) != UC_ERR_OK) break;
                        if (fn >= 0x10a00000u && fn < 0x11430000u) {
                            h.mcp_vt_fns.push_back(fn);
                            h.mcp_vt_slots.push_back(s0);
                        }
                    }
                }
                if (g_verbose) {
                    std::printf("    [mcp-vt] objeto clsid=0x01006c05, %zu slot(s) de codigo em APPS\n",
                                h.mcp_vt_fns.size());
                    for (size_t i = 0; i < h.mcp_vt_fns.size() && i < 12; ++i) {
                        std::printf("       slot=%u fn=0x%08x\n", h.mcp_vt_slots[i], h.mcp_vt_fns[i]);
                    }
                }
                h.watch_lo = held_form;
                h.watch_hi = held_form + 0x400u;
                uc_hook hk_w, hk_r;
                uc_hook_add(uc, &hk_w, UC_HOOK_MEM_WRITE,
                            reinterpret_cast<void*>(hook_mem_write), &h, 1, 0);
                // Vigia a LEITURA do descritor de superficie do form
                // (+0xB8 largura, +0xBC altura, +0xC0 pitch): mostra quem consome
                // o descritor que a rotina 0x65380 monta.
                // Descritor da superficie do applet: vive embutido em
                // pApplet+0x2060 (construtor tectoy+0x652FC, chamado com
                // (surface, IShell, RootForm, IDisplay)). +0xa8 = pixels,
                // +0xb8/+0xbc/+0xc0 = largura/altura/pitch.
                if (h.p_applet) {
                    h.rdwatch_lo = h.p_applet + 0x2060u + 0xa0u;
                    h.rdwatch_hi = h.p_applet + 0x2060u + 0xd0u;
                    if (std::getenv("ZWHEEL_LLE_RDWATCH_HID")) {   // leituras do ponteiro do IHID (pApplet+0x357C)
                        h.rdwatch_lo = h.p_applet + (std::getenv("ZWHEEL_LLE_RDWATCH_HID")[0] == '2' ? 0x3580u : 0x357cu);
                        h.rdwatch_hi = h.rdwatch_lo + 4u;
                    }
                } else {
                    h.rdwatch_lo = held_form + 0xb8u;
                    h.rdwatch_hi = held_form + 0xc8u;
                }
                uc_hook_add(uc, &hk_r, UC_HOOK_MEM_READ,
                            reinterpret_cast<void*>(hook_mem_read), &h, 1,
                            h.rdwatch_lo, h.rdwatch_hi);
                if (g_verbose) std::printf("    [watch] form 0x%08x..0x%08x\n", h.watch_lo, h.watch_hi);
            }
        }
        {
            struct EvKind { const char* name; u32 evt; u32 wp; };
            const EvKind battery[] = {
                {"EVT_KEY_PRESS(AVK_SELECT)", 0x101, 23},
                {"EVT_KEY(0x100)",            0x100, 0},
                {"EVT(0x104)",                0x104, 0},
                {"EVT(0x110)",                0x110, 0},
                {"EVT_KEY_PRESS(AVK_UP)",     0x101, 20},
                {"EVT_KEY_PRESS(AVK_DOWN)",   0x101, 21},
            };
            // ZWHEEL_LLE_EXTRA_EVENTS="evt:wp,evt:wp" acrescenta eventos antes da bateria.
            if (const char* ex = std::getenv("ZWHEEL_LLE_EXTRA_EVENTS")) {
                std::string sx(ex);
                size_t pos = 0;
                while (pos < sx.size()) {
                    size_t end = sx.find(',', pos);
                    if (end == std::string::npos) end = sx.size();
                    const std::string tok = sx.substr(pos, end - pos);
                    pos = end + 1;
                    const size_t c = tok.find(':');
                    const u32 ev = static_cast<u32>(std::strtoul(tok.c_str(), nullptr, 0));
                    const u32 wp = c == std::string::npos ? 0u : static_cast<u32>(std::strtoul(tok.c_str() + c + 1, nullptr, 0));
                    const int before = h.draws;
                    u32 rc = 0;
                    if (const char* ko = std::getenv("ZWHEEL_LLE_KEY_OBJ")) {   // ZWHEEL_LLE_KEY_OBJ=0xOBJ[:slot]: entrega o evento direto ao HandleEvent do widget (vtbl[slot], padrao 3)
                        char* e2 = nullptr;
                        const u32 obj = static_cast<u32>(std::strtoul(ko, &e2, 0));
                        const u32 slot = (e2 && *e2 == ':') ? static_cast<u32>(std::strtoul(e2 + 1, nullptr, 0)) : 3u;
                        u32 vt = 0, fn = 0;
                        uc_mem_read(uc, obj, &vt, 4);
                        if (vt) uc_mem_read(uc, vt + 4 * slot, &fn, 4);
                        rc = (ev == 0x100 && wp == 57392u) ? call_guest(&h, h.app_hevt, h.p_applet, ev, wp, 0) : (fn ? call_guest(&h, fn, obj, ev, wp, 0) : 0xffffu);
                        std::printf("    [key-obj] obj=0x%08x vt=0x%08x fn=0x%08x\n", obj, vt, fn);
                    } else
                        rc = call_guest(&h, h.app_hevt, h.p_applet, ev, wp, 0);
                    pump();
                    {
                    u32 st3610 = 0;
                    uc_mem_read(uc, h.p_applet + 0x3610u, &st3610, 4);
                    std::printf("    [extra-event] evt=0x%x wp=%u rc=%u draws+%d app+0x3610=0x%08x timers=%zu\n", ev, wp, rc, h.draws - before, st3610, h.timers.size());
                    if (g_verbose && std::getenv("ZWHEEL_LLE_SHOW_TIMERS")) for (const auto& tm : h.timers) std::printf("      [timer-pend] pfn=0x%08x user=0x%08x due=%u uptime=%u\n", tm.pfn, tm.puser, tm.due, h.uptime);
                }
                }
            }
            // ZWHEEL_LLE_KEY_ROOT=1: entrega EVT_KEY (0x100) AVK 0xE000..0xE020 ao RootForm (0x01028E51) pelo
            // HandleEvent (slot 3 da vtable do form) e mostra rc, draws e se o framebuffer mudou. O BREW entrega
            // a tecla primeiro aos tratadores de widget e so depois ao applet.
            if (const char* ac = std::getenv("ZWHEEL_LLE_APP_CALL")) {   // ZWHEEL_LLE_APP_CALL=0xFN[,a1[,a2[,a3]]]: chama fn(applet, a1, a2, a3) depois do boot
                char* e = nullptr;
                const u32 fn = static_cast<u32>(std::strtoul(ac, &e, 0));
                u32 v[3] = {0, 0, 0};
                for (int k = 0; k < 3 && e && *e == ','; ++k) v[k] = static_cast<u32>(std::strtoul(e + 1, &e, 0));
                if (const char* rm = std::getenv("ZWHEEL_LLE_APP_CALL_RM")) h.vfs.erase(norm_vfs(rm));   // remove um arquivo do VFS antes da chamada
                const int b6 = h.draws;
                const u32 rc11 = call_guest(&h, fn, h.p_applet, v[0], v[1], v[2]);
                pump();
                std::printf("    [app-call] 0x%08x(app, 0x%x, 0x%x, 0x%x) rc=0x%08x draws+%d\n", fn, v[0], v[1], v[2], rc11, h.draws - b6);
            }
            if (const char* rs = std::getenv("ZWHEEL_LLE_ROOT_SLOT")) {   // ZWHEEL_LLE_ROOT_SLOT=N[,a1[,a2[,a3]]]: chama vtbl[N] do RootForm [applet+0x24] com (root, a1, a2, a3)
                u32 root = 0, vt = 0, fn = 0;
                uc_mem_read(uc, h.p_applet + 0x24u, &root, 4);
                uc_mem_read(uc, root, &vt, 4);
                u32 v[4] = {0, 0, 0, 0};
                char* e = nullptr;
                v[0] = static_cast<u32>(std::strtoul(rs, &e, 0));
                for (int k = 1; k < 4 && e && *e == ','; ++k) v[k] = static_cast<u32>(std::strtoul(e + 1, &e, 0));
                uc_mem_read(uc, vt + 4u * v[0], &fn, 4);
                const int b5 = h.draws;
                const u32 rc10 = call_guest(&h, fn, root, v[1], v[2], v[3]);
                pump();
                std::printf("    [root-slot] vtbl[%u]=0x%08x(root=0x%08x, 0x%x, 0x%x, 0x%x) rc=0x%08x draws+%d\n", v[0], fn, root, v[1], v[2], v[3], rc10, h.draws - b5);
            }
            if (const char* pt = std::getenv("ZWHEEL_LLE_PAINT")) {   // ZWHEEL_LLE_PAINT=0xINSTALADOR (0 = nenhum): chama 0x16020BDC (pintura do formulario) com o RootForm
                const u32 inst = static_cast<u32>(std::strtoul(pt, nullptr, 0));
                u32 root = 0;
                uc_mem_read(uc, h.p_applet + 0x24u, &root, 4);
                if (inst > 1) {
                    const u32 r0 = call_guest(&h, inst, h.p_applet, 0, 0, 0);
                    u32 hook = 0, hctx = 0;
                    uc_mem_read(uc, h.p_applet + 0x1e8u, &hook, 4);
                    uc_mem_read(uc, h.p_applet + 0x1ecu, &hctx, 4);
                    std::printf("    [paint] instalador 0x%08x rc=0x%08x gancho [+0x1E8]=0x%08x [+0x1EC]=0x%08x\n", inst, r0, hook, hctx);
                }
                const int b4 = h.draws;
                const u32 rc9 = call_guest(&h, 0x16020bdcu, h.p_applet, [&]() -> u32 {   // r1: ZWHEEL_LLE_PAINT_DISP=1 -> IDisplay, =canvas -> primeiro 0x01028E13 criado; senao o RootForm
                    const char* pd = std::getenv("ZWHEEL_LLE_PAINT_DISP");
                    if (!pd) return root;
                    if (pd[0] == 'c') { for (const auto& c : h.created) if (c.clsid == 0x01028e13u && c.obj) return c.obj; }
                    return IDISP_OBJ;
                }(), 0, 0);
                pump();
                u32 hook2 = 0;
                uc_mem_read(uc, h.p_applet + 0x1e8u, &hook2, 4);
                std::printf("    [paint] 0x16020BDC(app, root=0x%08x) rc=0x%08x draws+%d gancho agora=0x%08x\n", root, rc9, h.draws - b4, hook2);
            }
            if (std::getenv("ZWHEEL_LLE_KEY_ROOT")) {
                u32 root_o = 0, root_vt = 0, he = 0;
                for (const auto& c : h.created) if (c.clsid == 0x01028e51u && c.obj) { root_o = c.obj; root_vt = c.vt; }
                if (std::getenv("ZWHEEL_LLE_KEY_ROOT")[0] == '2' && root_o) {   // =2: um nivel abaixo (pApplet+0x24 -> +0x20)
                    uc_mem_read(uc, root_o + 0x20u, &root_o, 4);
                    uc_mem_read(uc, root_o, &root_vt, 4);
                }
                if (root_o && root_vt) uc_mem_read(uc, root_vt + 12u, &he, 4);
                std::printf("    [key-root] root=0x%08x vt=0x%08x HandleEvent=0x%08x\n", root_o, root_vt, he);
                auto fbhash = [&]() { uint64_t x = 1469598103934665603ull; for (u16 v : h.fb) x = (x ^ v) * 1099511628211ull; return x; };
                for (u32 k = 0xE000u; he && k < 0xE070u; ++k) {
                    const uint64_t h0 = fbhash();
                    const int before = h.draws;
                    const u32 rc = call_guest(&h, he, root_o, 0x100u, k, 0);
                    pump();
                    std::printf("    [key-root] AVK 0x%04x rc=%u draws+%d fb %s\n", k, rc, h.draws - before, fbhash() == h0 ? "igual" : "MUDOU");
                }
            }
            if (std::getenv("ZWHEEL_LLE_DIALOG")) {
                // Depois de 0x7B03/0x7B04 o applet guarda o dialogo em [pApplet+0x33EC] (0x1607395C). Mostra o objeto e,
                // com ZWHEEL_LLE_DIALOG=ok, entrega a notificacao 0x1000 ao ouvinte 0x1604194C (o que um botao faria).
                u32 dlg = 0;
                uc_mem_read(uc, h.p_applet + 0x33ECu, &dlg, 4);
                u32 dw[16] = {0};
                if (dlg) uc_mem_read(uc, dlg, dw, sizeof(dw));
                std::printf("    [dialog] obj=0x%08x:", dlg);
                for (u32 v : dw) std::printf(" %08x", v);
                std::printf("\n");
                if (dlg && std::getenv("ZWHEEL_LLE_DIALOG")[0] == 'k') {
                    // dlg+0x0C = tratador de eventos do dialogo (0x16041A6C), dlg+0x10 = seu contexto: fn(ctx, EVT_KEY, AVK, 0).
                    const u32 hfn = dw[3], hctx = dw[4];
                    auto fbd = [&]() { uint64_t x = 1469598103934665603ull; for (u16 v : h.fb) x = (x ^ v) * 1099511628211ull; return x; };
                    for (u32 k : {0xE020u, 0xE021u, 0xE031u, 0xE035u, 0xE064u}) {
                        const uint64_t h0 = fbd();
                        const int before = h.draws;
                        const u32 rc = call_guest(&h, hfn, hctx, 0x100u, k, 0);
                        pump();
                        std::printf("    [dialog-key] fn=0x%08x ctx=0x%08x AVK 0x%04x rc=0x%08x draws+%d fb %s\n", hfn, hctx, k, rc, h.draws - before, fbd() == h0 ? "igual" : "MUDOU");
                    }
                }
                if (std::getenv("ZWHEEL_LLE_DIALOG")[0] == 'a') {   // ativa o controlador de UI (pApplet+0x2060) por 0x16064A70(obj, dlg) e testa a tecla
                    const u32 ui = h.p_applet + 0x2060u;
                    u32 fl0 = 0, fl1 = 0;
                    uc_mem_read(uc, ui + 0xd8u, &fl0, 4);
                    const int before = h.draws;
                    const u32 rc = call_guest(&h, 0x16064a70u, ui, dlg, 0, 0);
                    pump();
                    uc_mem_read(uc, ui + 0xd8u, &fl1, 4);
                    std::printf("    [dialog-act] 0x16064A70(0x%08x, dlg) rc=0x%08x flags 0x%x -> 0x%x draws+%d\n", ui, rc, fl0, fl1, h.draws - before);
                    for (u32 k : {0xE064u, 0xE020u}) {
                        const int b2 = h.draws;
                        const u32 r2 = call_guest(&h, dw[3], dw[4], 0x100u, k, 0);
                        pump();
                        std::printf("    [dialog-act] EVT_KEY 0x%04x rc=0x%08x draws+%d\n", k, r2, h.draws - b2);
                    }
                }
                if (std::getenv("ZWHEEL_LLE_OEM_HID")) {
                    // Inicializa o monitor OEM a mao: 0x107ADE54(ctx) com ctx = {IShell, 0, 0, 0, ...} (o padrao do tectoy, seção 99).
                    const u32 octx = alloc_heap(&h, 0x100u);
                    const u32 zeros[8] = {0};
                    uc_mem_write(uc, octx, zeros, sizeof(zeros));
                    // ctx[0]: o auxiliar 0x105D3D78 desreferencia duas vezes; ZWHEEL_LLE_OEM_HID=2 passa um nivel de indirecao a mais.
                    u32 first = ISHELL_OBJ;
                    if (std::getenv("ZWHEEL_LLE_OEM_HID")[0] == '2') {
                        const u32 cell = alloc_heap(&h, 16u);
                        uc_mem_write(uc, cell, &first, 4);
                        first = cell;
                    }
                    uc_mem_write(uc, octx, &first, 4);
                    if (std::getenv("ZWHEEL_LLE_OEM_TABLE")) {   // experimento: copia AEEHelperFuncs (0x10A7440C) para o alvo 0x1145CDD0
                        std::vector<u8> tbl(0x200);
                        uc_mem_read(uc, AEE_HELPER_TABLE_VA, tbl.data(), tbl.size());
                        uc_mem_write(uc, 0x1145cdd0u, tbl.data(), tbl.size());
                    }
                    if (std::getenv("ZWHEEL_LLE_OEM_FIXLDR")) {   // acha os sites do idioma e liga a emulacao (varre o segmento principal do APPS)
                        const u32 base = 0x1013a000u, size = 0x12d2000u;
                        std::vector<u32> img(size / 4u);
                        uc_mem_read(uc, base, img.data(), size);
                        for (u32 i = 0; i + 8 < img.size(); ++i) {
                            const u32 w = img[i];
                            if ((w & 0x0f7f0000u) != 0x051f0000u || !((w >> 20) & 1u)) continue;
                            const u32 va = base + i * 4u, rd = (w >> 12) & 0xfu, imm = w & 0xfffu;
                            const u32 la = va + 8u + (((w >> 23) & 1u) ? imm : static_cast<u32>(-static_cast<int32_t>(imm)));
                            if (la < base || la + 4u > base + size) continue;
                            const u32 lit = img[(la - base) / 4u];
                            for (u32 k = 1; k <= 2; ++k) {
                                const u32 w2 = img[i + k];
                                if (((w2 >> 20) & 0xffu) != 0x08u || ((w2 >> 16) & 0xfu) != 15u || (w2 & 0xfu) != rd || (w2 & 0xff0u) != 0u) continue;
                                const u32 rd2 = (w2 >> 12) & 0xfu;
                                if (((va + 4u * k + 8u + lit) & 0xffffffffu) != 0x10988861u) continue;
                                for (u32 j = 1; j <= 2; ++j) {
                                    const u32 w3 = img[i + k + j];
                                    if ((w3 & 0x0fff0fffu) == (0x05100004u | (rd2 << 16)))
                                        g_oem_ldr[base + (i + k + j) * 4u] = static_cast<int>((w3 >> 12) & 0xfu);
                                }
                            }
                        }
                        std::printf("    [oem-fixldr] %zu sites do idioma com g=0x10988861\n", g_oem_ldr.size());
                    }
                    const u32 rc = call_guest(&h, 0x107ade54u, octx, 0, 0, 0);
                    std::printf("    [oem-hid] 0x107ADE54(ctx 0x%08x) rc=0x%08x callback=0x%08x ctx=0x%08x\n", octx, rc, g_oem_cb, g_oem_ctx);
                    if (g_oem_cb) {
                        g_hid_pending = 1;
                        g_oem_polled = true;
                        const int before = h.draws;
                        const u32 rc2 = call_guest(&h, g_oem_cb, g_oem_ctx, 0, 0, 0);
                        pump();
                        std::printf("    [oem-hid] monitor rc=0x%08x draws+%d\n", rc2, h.draws - before);
                        if (const char* p2 = std::getenv("ZWHEEL_LLE_OEM_POLL2")) {   // 2o disparo do monitor com outra contagem de dispositivos
                            g_oem_ndev_override = static_cast<int>(std::strtol(p2, nullptr, 0));
                            u32 d0 = 0, d1 = 0;
                            uc_mem_read(uc, h.p_applet + 0x33ECu, &d0, 4);
                            const int b2 = h.draws;
                            const u32 rcp = call_guest(&h, g_oem_cb, g_oem_ctx, 0, 0, 0);
                            pump();
                            uc_mem_read(uc, h.p_applet + 0x33ECu, &d1, 4);
                            std::printf("    [oem-poll2] dispositivos=%d rc=%u draws+%d dialogo 0x%08x -> 0x%08x\n", g_oem_ndev_override, rcp, h.draws - b2, d0, d1);
                        }
                        if (const char* ok = std::getenv("ZWHEEL_LLE_OEM_KEYS")) {   // teclas "0xE064,0xE021,.." ao dialogo criado pelo caminho real (0x7B03)
                            u32 dlg = 0, dw[6] = {0};
                            uc_mem_read(uc, h.p_applet + 0x33ECu, &dlg, 4);
                            if (dlg) uc_mem_read(uc, dlg, dw, sizeof(dw));
                            std::printf("    [oem-keys] dialogo=0x%08x tratador=0x%08x ctx=0x%08x\n", dlg, dw[3], dw[4]);
                            if (dlg) {
                                u32 df[24] = {0};
                                uc_mem_read(uc, dlg, df, sizeof(df));
                                std::printf("    [oem-keys] dialogo+0x00..0x5C:");
                                for (u32 v : df) std::printf(" %08x", v);
                                std::printf("\n");
                            }
                            if (const char* oc = std::getenv("ZWHEEL_LLE_OEM_CMDS")) {   // "0x506A,0x506B": EVT_COMMAND (0x800) com cada wp, dwp 0 e 1
                                for (const char* q = oc; *q && dlg;) {
                                    char* en = nullptr;
                                    const u32 wp = static_cast<u32>(std::strtoul(q, &en, 0));
                                    if (en == q) break;
                                    q = (*en == ',') ? en + 1 : en;
                                    // No firmware o EVT 0x800 usa dwp como ponteiro de saida (escreve em [dwp]); passa um buffer zerado.
                                    const u32 ob = alloc_heap(&h, 64u);
                                    const u32 z16[16] = {0};
                                    uc_mem_write(uc, ob, z16, sizeof(z16));
                                    const u32 rc4 = call_guest(&h, dw[3], dw[4], 0x800u, wp, ob);
                                    pump();
                                    u32 ov[4] = {0};
                                    uc_mem_read(uc, ob, ov, sizeof(ov));
                                    std::printf("    [oem-cmd] evt 0x800 wp=0x%04x rc=%u saida=%08x %08x %08x %08x\n", wp, rc4, ov[0], ov[1], ov[2], ov[3]);
                                }
                            }
                            if (const char* dk = std::getenv("ZWHEEL_LLE_OEM_DLG_KEY"); dk && dlg) {   // experimento: [dlg+0x28] (u16) = tecla de fechar
                                const uint16_t kv = static_cast<uint16_t>(std::strtoul(dk, nullptr, 0));
                                uc_mem_write(uc, dlg + 0x28u, &kv, 2);
                            }
                            if (const char* nf = std::getenv("ZWHEEL_LLE_OEM_NOTIFY"); nf && dlg) {   // chama o callback de notificacao do botao registrado pelo dialogo (0x10426D3F(dlg))
                                const u32 fn = static_cast<u32>(std::strtoul(nf, nullptr, 0));
                                const int b3 = h.draws;
                                u32 fl64 = 0;
                                uc_mem_read(uc, dlg + 0x64u, &fl64, 4);
                                if (const char* sf2 = std::getenv("ZWHEEL_LLE_OEM_NOTIFY_FL")) {   // liga bits em [dlg+0x64]
                                    fl64 |= static_cast<u32>(std::strtoul(sf2, nullptr, 0));
                                    uc_mem_write(uc, dlg + 0x64u, &fl64, 4);
                                }
                                std::printf("    [oem-notify] [dlg+0x64]=0x%08x\n", fl64);
                                const u32 nb = alloc_heap(&h, 32u);
                                const u32 nt[8] = {0x2000u, 0, 0, 0x40u, 0, 0, 0, 0};   // notificacao 0x2000 com bit 6 em [+0xC]
                                uc_mem_write(uc, nb, nt, sizeof(nt));
                                const u32 rc8 = call_guest(&h, fn, dlg, nb, 0, 0);
                                pump();
                                u32 now = 0;
                                uc_mem_read(uc, h.p_applet + 0x33ECu, &now, 4);
                                std::printf("    [oem-notify] fn=0x%08x(dlg) rc=0x%08x draws+%d dialogo=0x%08x\n", fn, rc8, h.draws - b3, now);
                            }
                            if (const char* kr = std::getenv("ZWHEEL_LLE_OEM_KEYS_ROOT")) {   // teclas "0xE030,.." pelo formulario raiz do applet ([pApplet+0x24], vtbl[3])
                                u32 root = 0, rvt = 0, rhe = 0;
                                uc_mem_read(uc, h.p_applet + 0x24u, &root, 4);
                                if (root) uc_mem_read(uc, root, &rvt, 4);
                                if (rvt) uc_mem_read(uc, rvt + 12u, &rhe, 4);
                                std::printf("    [oem-root] root=0x%08x he=0x%08x\n", root, rhe);
                                for (const char* q = kr; *q && rhe;) {
                                    char* e2 = nullptr;
                                    const u32 kk = static_cast<u32>(std::strtoul(q, &e2, 0));
                                    if (e2 == q) break;
                                    q = (*e2 == ',') ? e2 + 1 : e2;
                                    std::printf("    [oem-root] --- AVK 0x%04x\n", kk);
                                    const char* re = std::getenv("ZWHEEL_LLE_OEM_KEYS_ROOT_EVT");   // evento (0x100 EVT_KEY, 0x101 EVT_KEY_PRESS, 0x102 EVT_KEY_RELEASE)
                                    const u32 rc7 = call_guest(&h, rhe, root, re ? static_cast<u32>(std::strtoul(re, nullptr, 0)) : 0x100u, kk, 0);
                                    pump();
                                    u32 now = 0;
                                    uc_mem_read(uc, h.p_applet + 0x33ECu, &now, 4);
                                    u32 st = 0;
                                    uc_mem_read(uc, h.p_applet + 0x3610u, &st, 4);
                                    std::printf("    [oem-root] rc=%u dialogo=0x%08x app+0x3610=0x%08x draws=%d\n", rc7, now, st, h.draws);
                                }
                            }
                            if (const char* ko = std::getenv("ZWHEEL_LLE_OEM_KEYS_OBJ")) {   // "0xOBJ:0xKEY,0xKEY": so esse objeto (HandleEvent = vtbl[3])
                                char* en = nullptr;
                                const u32 ob2 = static_cast<u32>(std::strtoul(ko, &en, 0));
                                u32 vt2 = 0, he3 = 0;
                                uc_mem_read(uc, ob2, &vt2, 4);
                                if (vt2) uc_mem_read(uc, vt2 + 12u, &he3, 4);
                                if (const char* hv = std::getenv("ZWHEEL_LLE_OEM_KEYS_HE")) he3 = static_cast<u32>(std::strtoul(hv, nullptr, 0));   // HandleEvent explicito (ex.: 0x1133EB15)
                                for (const char* q = (*en == ':') ? en + 1 : en; *q && he3;) {
                                    char* e2 = nullptr;
                                    const u32 kk = static_cast<u32>(std::strtoul(q, &e2, 0));
                                    if (e2 == q) break;
                                    q = (*e2 == ',') ? e2 + 1 : e2;
                                    std::printf("    [oem-obj] --- AVK 0x%04x em obj=0x%08x he=0x%08x\n", kk, ob2, he3);
                                    const u32 rc6 = call_guest(&h, he3, ob2, 0x100u, kk, 0);
                                    pump();
                                    u32 now = 0;
                                    uc_mem_read(uc, h.p_applet + 0x33ECu, &now, 4);
                                    std::printf("    [oem-obj] rc=%u dialogo=0x%08x\n", rc6, now);
                                }
                            }
                            if (const char* kc = std::getenv("ZWHEEL_LLE_OEM_KEYS_CREATED")) {   // tecla a cada objeto criado depois do diálogo (HandleEvent = vtbl[3])
                                const u32 kk = static_cast<u32>(std::strtoul(kc, nullptr, 0));
                                const size_t nobj = h.created.size();
                                for (size_t i = nobj > 40 ? nobj - 40 : 0; i < nobj; ++i) {
                                    const auto c = h.created[i];
                                    u32 he2 = 0;
                                    if (!c.obj || !c.vt || uc_mem_read(uc, c.vt + 12u, &he2, 4) != UC_ERR_OK || he2 < 0x10000000u) continue;
                                    const u32 rc5 = call_guest(&h, he2, c.obj, 0x100u, kk, 0);
                                    u32 now = 0;
                                    uc_mem_read(uc, h.p_applet + 0x33ECu, &now, 4);
                                    std::printf("    [oem-created] clsid=0x%08x obj=0x%08x he=0x%08x AVK 0x%04x rc=%u dialogo=0x%08x\n", c.clsid, c.obj, he2, kk, rc5, now);
                                }
                                pump();
                            }
                            u32 fl = 0;
                            uc_mem_read(uc, h.p_applet + 0x2138u, &fl, 4);
                            std::printf("    [oem-keys] [pApplet+0x2138]=0x%08x\n", fl);
                            if (const char* sf = std::getenv("ZWHEEL_LLE_OEM_KEYS_FLAG")) {   // experimento: liga bits em [pApplet+0x2138]
                                fl |= static_cast<u32>(std::strtoul(sf, nullptr, 0));
                                uc_mem_write(uc, h.p_applet + 0x2138u, &fl, 4);
                            }
                            for (const char* q = ok; *q;) {
                                char* en = nullptr;
                                const u32 k = static_cast<u32>(std::strtoul(q, &en, 0));
                                if (en == q) break;
                                q = (*en == ',') ? en + 1 : en;
                                if (!dlg) continue;
                                const u32 rc3 = call_guest(&h, dw[3], dw[4], 0x100u, k, 0);
                                pump();
                                u32 now = 0;
                                uc_mem_read(uc, h.p_applet + 0x33ECu, &now, 4);
                                std::printf("    [oem-keys] AVK 0x%04x rc=%u dialogo agora=0x%08x\n", k, rc3, now);
                            }
                        }
                    }
                }
                if (const char* pk = std::getenv("ZWHEEL_LLE_PEEK")) {   // ZWHEEL_LLE_PEEK=0xA,0xB: 4 palavras de cada endereco do guest
                    for (const char* q = pk; *q;) {
                        char* e = nullptr;
                        const u32 a = static_cast<u32>(std::strtoul(q, &e, 0));
                        if (e == q) break;
                        u32 w4[4] = {0};
                        const bool ok = uc_mem_read(uc, a, w4, sizeof(w4)) == UC_ERR_OK;
                        std::printf("    [peek] 0x%08x: %s %08x %08x %08x %08x\n", a, ok ? "ok" : "NAO-MAPEADO", w4[0], w4[1], w4[2], w4[3]);
                        q = (*e == ',') ? e + 1 : e;
                    }
                }
                if (std::getenv("ZWHEEL_LLE_HID_EVENT") && g_hid_cb) {   // dispara o sinal do HID: callback(ctx)
                    u32 hid = 0, hvt = 0, s4 = 0, s5 = 0;
                    uc_mem_read(uc, g_hid_ctx + 4u, &hid, 4);
                    if (hid) uc_mem_read(uc, hid, &hvt, 4);
                    if (hvt) { uc_mem_read(uc, hvt + 0x10u, &s4, 4); uc_mem_read(uc, hvt + 0x14u, &s5, 4); }
                    std::printf("    [hid-signal] [ctx+4]=0x%08x vtbl=0x%08x slot4=0x%08x slot5=0x%08x (IHID_OBJ=0x%08x IHID_VT=0x%08x)\n", hid, hvt, s4, s5, IHID_OBJ, IHID_VT);
                    g_hid_pending = 1;
                    const int before = h.draws;
                    const u32 rc = call_guest(&h, g_hid_cb, g_hid_ctx, 0, 0, 0);
                    pump();
                    std::printf("    [hid-signal] callback 0x%08x(ctx 0x%08x) rc=0x%08x draws+%d\n", g_hid_cb, g_hid_ctx, rc, h.draws - before);
                    if (g_hid_cb2) {   // sinal do dispositivo aberto (0x16034C30): dispara com ZWHEEL_LLE_HID_SIG2=1
                        const int b2 = h.draws;
                        const u32 rc2 = call_guest(&h, g_hid_cb2, g_hid_ctx2, 0, 0, 0);
                        pump();
                        std::printf("    [hid-signal2] callback 0x%08x(ctx 0x%08x) rc=0x%08x draws+%d\n", g_hid_cb2, g_hid_ctx2, rc2, h.draws - b2);
                    }
                }
                if (dlg && std::getenv("ZWHEEL_LLE_DIALOG")[0] == 'w') {   // widget do dialogo ([[dlg+0x38]+0x64], onde o tratador 0x16041A6C foi registrado)
                    u32 holder = dw[14], wdg = 0, wvt = 0, whe = 0;
                    if (holder) uc_mem_read(uc, holder + 0x64u, &wdg, 4);
                    if (wdg) uc_mem_read(uc, wdg, &wvt, 4);
                    if (wvt) uc_mem_read(uc, wvt + 12u, &whe, 4);
                    std::printf("    [dialog-w] holder=0x%08x widget=0x%08x vtbl=0x%08x HandleEvent=0x%08x\n", holder, wdg, wvt, whe);
                    auto fbw = [&]() { uint64_t x = 1469598103934665603ull; for (u16 v : h.fb) x = (x ^ v) * 1099511628211ull; return x; };
                    struct Ev { u32 evt, wp; };
                    for (Ev e : {Ev{0x700u, 1u}, Ev{0x711u, 1u}, Ev{0x100u, 0xE064u}, Ev{0x100u, 0xE020u}, Ev{0x100u, 0xE035u}}) {
                        if (!whe) break;
                        const uint64_t h0 = fbw();
                        const int before = h.draws;
                        const u32 rc = call_guest(&h, whe, wdg, e.evt, e.wp, 0);
                        pump();
                        std::printf("    [dialog-w] evt=0x%x wp=0x%x rc=0x%08x draws+%d fb %s\n", e.evt, e.wp, rc, h.draws - before, fbw() == h0 ? "igual" : "MUDOU");
                    }
                }
                if (dlg && std::getenv("ZWHEEL_LLE_DIALOG")[0] == 'c') {   // evento 0x801 (comando) com wp 0x5064 e dwp 0/1 ao tratador do dialogo
                    for (u32 dwp : {0u, 1u}) {
                        const int before = h.draws;
                        const u32 rc = call_guest(&h, dw[3], dw[4], 0x801u, 0x5064u, dwp);
                        pump();
                        std::printf("    [dialog-cmd] EVT 0x801 wp=0x5064 dwp=%u rc=0x%08x draws+%d\n", dwp, rc, h.draws - before);
                    }
                }
                if (dlg && std::getenv("ZWHEEL_LLE_DIALOG")[0] == 'o') {
                    const u32 evb = 0x2e0fd100u;
                    const u32 ev[4] = {0x1000u, 0, 0, 0};
                    uc_mem_write(uc, evb, ev, sizeof(ev));
                    const int before = h.draws;
                    const u32 rc = call_guest(&h, 0x1604194cu, dlg, evb, 0, 0);
                    pump();
                    std::printf("    [dialog] notificacao 0x1000 rc=0x%08x draws+%d\n", rc, h.draws - before);
                }
            }
            if (const char* cr = std::getenv("ZWHEEL_LLE_CLR_RUN")) {
                // ZWHEEL_LLE_CLR_RUN=N: manda CLR (EVT_KEY 0xE030) e roda N rodadas de timers, mostrando
                // draws, timers pendentes e se o framebuffer muda (o applet deveria sair da tela do Z-Pad).
                const int nr = std::max(1, std::atoi(cr));
                auto fbr = [&]() { uint64_t x = 1469598103934665603ull; for (u16 v : h.fb) x = (x ^ v) * 1099511628211ull; return x; };
                uint64_t last = fbr();
                const u32 rcc = call_guest(&h, h.app_hevt, h.p_applet, 0x100u, 0xE030u, 0);
                u32 b610 = 0;
                uc_mem_read(uc, h.p_applet + 0x3610u, &b610, 4);
                std::printf("    [clr-run] CLR rc=%u app+0x3610=0x%08x timers=%zu uptime=%u\n", rcc, b610, h.timers.size(), h.uptime);
                for (size_t ti = 0; ti < h.timers.size() && ti < 6; ++ti)
                    std::printf("    [clr-run]   timer ms=%u pfn=0x%08x puser=0x%08x due=%u\n", h.timers[ti].ms, h.timers[ti].pfn, h.timers[ti].puser, h.timers[ti].due);
                for (int r = 0; r < nr; ++r) {
                    fired = 0;
                    const int before = h.draws;
                    pump();
                    uc_mem_read(uc, h.p_applet + 0x3610u, &b610, 4);
                    const uint64_t now = fbr();
                    if (now != last || h.draws != before || r < 3)
                        std::printf("    [clr-run] rodada %d: draws+%d timers=%zu app+0x3610=0x%08x fb %s\n", r, h.draws - before, h.timers.size(), b610, now == last ? "igual" : "MUDOU");
                    last = now;
                }
            }
            if (const char* kf = std::getenv("ZWHEEL_LLE_KEY_FN")) {
                // ZWHEEL_LLE_KEY_FN=0xFN:0xCTX: chama o tratador do tectoy (fn(ctx, evt, wp, dwp)) com EVT_KEY.
                const u32 fn = static_cast<u32>(std::strtoul(kf, nullptr, 0));
                const char* cc = std::strchr(kf, ':');
                const u32 ctx = cc ? static_cast<u32>(std::strtoul(cc + 1, nullptr, 0)) : 0u;
                auto fbk = [&]() { uint64_t x = 1469598103934665603ull; for (u16 v : h.fb) x = (x ^ v) * 1099511628211ull; return x; };
                for (u32 k : {0xE031u, 0xE032u, 0xE033u, 0xE034u, 0xE035u, 0xE064u}) {
                    const uint64_t h0 = fbk();
                    const int before = h.draws;
                    const u32 rc = call_guest(&h, fn, ctx, 0x100u, k, 0);
                    pump();
                    std::printf("    [key-fn] fn=0x%08x ctx=0x%08x AVK 0x%04x rc=%d draws+%d fb %s\n", fn, ctx, k, static_cast<int>(rc), h.draws - before, fbk() == h0 ? "igual" : "MUDOU");
                }
            }
            if (const char* kw = std::getenv("ZWHEEL_LLE_KEY_WIDGET")) {
                // ZWHEEL_LLE_KEY_WIDGET=0xOBJ[,0xOBJ..]: entrega EVT_KEY (0x100) com AVK setas/SELECT ao HandleEvent
                // de widget (widgets.mod 0x1133EB14) de cada objeto e mostra rc e se o framebuffer mudou.
                auto fbh = [&]() { uint64_t x = 1469598103934665603ull; for (u16 v : h.fb) x = (x ^ v) * 1099511628211ull; return x; };
                std::string ks(kw);
                if (ks == "auto") {
                    for (u32 o : g_wdg_this) {   // procura ponteiros de codigo do tectoy (tratadores) nos 0x80 bytes do objeto
                        u32 w[32] = {0};
                        uc_mem_read(uc, o, w, sizeof(w));
                        for (int i = 0; i < 32; ++i)
                            if (w[i] >= 0x16000000u && w[i] < 0x16090000u) std::printf("    [widget-handler] obj=0x%08x +0x%02x = 0x%08x\n", o, i * 4, w[i]);
                    }
                }
                if (ks == "auto") { ks.clear(); for (u32 o : g_wdg_this) { char b[16]; std::snprintf(b, sizeof(b), "0x%x,", o); ks += b; } }
                size_t pp = 0;
                while (pp < ks.size()) {
                    size_t e2 = ks.find(',', pp);
                    if (e2 == std::string::npos) e2 = ks.size();
                    const u32 obj = static_cast<u32>(std::strtoul(ks.substr(pp, e2 - pp).c_str(), nullptr, 0));
                    pp = e2 + 1;
                    for (u32 k : {0xE031u, 0xE032u, 0xE033u, 0xE034u, 0xE035u, 0xE064u}) {
                        const uint64_t h0 = fbh();
                        const int before = h.draws;
                        const u32 rc = call_guest(&h, 0x1133eb15u, obj, 0x100u, k, 0);
                        pump();
                        std::printf("    [key-widget] obj=0x%08x AVK 0x%04x rc=%d draws+%d fb %s\n", obj, k, static_cast<int>(rc), h.draws - before, fbh() == h0 ? "igual" : "MUDOU");
                    }
                }
            }
            if (std::getenv("ZWHEEL_LLE_KEY_APPLET")) {
                // Mesma varredura entregue ao applet (HandleEvent do tectoy): EVT_KEY, EVT_KEY_PRESS e EVT_KEY_RELEASE.
                auto fbhash2 = [&]() { uint64_t x = 1469598103934665603ull; for (u16 v : h.fb) x = (x ^ v) * 1099511628211ull; return x; };
                if (std::getenv("ZWHEEL_LLE_TRACE_KEYPC")) {
                    u32 f24 = 0, vt24 = 0, he24 = 0;
                    uc_mem_read(uc, h.p_applet + 0x24u, &f24, 4);
                    if (f24) uc_mem_read(uc, f24, &vt24, 4);
                    if (vt24) uc_mem_read(uc, vt24 + 12u, &he24, 4);
                    u32 cb[2] = {0, 0};
                    if (f24) uc_mem_read(uc, f24 + 0xCu, cb, 8);
                    std::printf("    [keypc] pApplet+0x24=0x%08x vtable=0x%08x HandleEvent=0x%08x [+0xC]=0x%08x [+0x10]=0x%08x\n", f24, vt24, he24, cb[0], cb[1]);
                    // Cadeia de foco: [form+0x20] e o filho a quem o RootForm entrega primeiro cada evento.
                    u32 cur = f24;
                    for (int lvl = 0; cur && lvl < 6; ++lvl) {
                        u32 vt = 0, fn3 = 0, nxt = 0, fnp[2] = {0, 0};
                        uc_mem_read(uc, cur, &vt, 4);
                        if (vt) uc_mem_read(uc, vt + 12u, &fn3, 4);
                        uc_mem_read(uc, cur + 0xCu, fnp, 8);
                        uc_mem_read(uc, cur + 0x20u, &nxt, 4);
                        std::printf("    [keypc] cadeia[%d] obj=0x%08x vt=0x%08x slot3=0x%08x cb=0x%08x/0x%08x filho(+0x20)=0x%08x\n", lvl, cur, vt, fn3, fnp[0], fnp[1], nxt);
                        cur = nxt;
                    }
                    // Compara o caminho de EVT_KEY de uma tecla tratada (CLR 0xE030) com o de uma seta (0xE031).
                    std::vector<std::vector<u32>> tr;
                    for (u32 k : {0xE030u, 0xE031u}) {
                        std::vector<u32> v; g_keypc = &v;
                        call_guest(&h, h.app_hevt, h.p_applet, 0x100u, k, 0);
                        g_keypc = nullptr;
                        tr.push_back(v);
                        std::printf("    [keypc] AVK 0x%04x: %zu instrucoes de modulo, ultimas:", k, v.size());
                        for (size_t i = v.size() > 6 ? v.size() - 6 : 0; i < v.size(); ++i) std::printf(" %08x", v[i]);
                        std::printf("\n");
                    }
                    size_t i = 0;
                    while (i < tr[0].size() && i < tr[1].size() && tr[0][i] == tr[1][i]) ++i;
                    std::printf("    [keypc] divergem na instrucao %zu: CLR=0x%08x seta=0x%08x (anterior 0x%08x)\n", i,
                                i < tr[0].size() ? tr[0][i] : 0u, i < tr[1].size() ? tr[1][i] : 0u, i ? tr[0][i - 1] : 0u);
                }
                for (u32 ev : {0x100u, 0x101u, 0x102u})
                    for (u32 k = 0xE000u; k < 0xE070u; ++k) {
                        const uint64_t h0 = fbhash2();
                        const int before = h.draws;
                        const u32 rc = call_guest(&h, h.app_hevt, h.p_applet, ev, k, 0);
                        pump();
                        if (rc || h.draws != before || fbhash2() != h0)
                            std::printf("    [key-applet] evt=0x%x AVK 0x%04x rc=%u draws+%d fb %s\n", ev, k, rc, h.draws - before, fbhash2() == h0 ? "igual" : "MUDOU");
                    }
            }
            for (const auto& e : battery) {
                const int before = h.draws;
                const u32 rc = call_guest(&h, h.app_hevt, h.p_applet, e.evt, e.wp, 0);
                pump();
                if (g_verbose) {
                    std::printf("    [event] %-24s rc=%u draws+%d (total %d)\n",
                                e.name, rc, h.draws - before, h.draws);
                }
            }
        }
        // Experimento: dirigir o ICM real (o applet agora cria um). O ICM e o
        // objeto OEM que o HandleEvent do tectoy procura em pApplet+0x2C para os
        // eventos 0x7B0C/0x7B0D/0x7B10.
        if (std::getenv("ZWHEEL_LLE_DRIVE_ICM")) {
            u32 icm = 0, icm_vt = 0;
            for (const auto& c : h.created) {
                if (c.clsid == 0x01011810u && c.obj) { icm = c.obj; icm_vt = c.vt; }
            }
            std::printf("    [drive-icm] icm=0x%08x vt=0x%08x\n", icm, icm_vt);
            for (u32 s0 = 0; icm && s0 < 24; ++s0) {
                u32 fn = 0;
                if (uc_mem_read(uc, icm_vt + s0 * 4u, &fn, 4) != UC_ERR_OK) break;
                const bool code = (fn >= 0x10a00000u && fn < 0x11430000u);
                if (!code) continue;
                const int before = h.draws;
                const u32 rc = call_guest(&h, fn, icm, h.p_applet, 0, 0);
                pump();
                u32 active = 0;
                uc_mem_read(uc, h.p_applet + 0x3580u, &active, 4);
                std::printf("    [drive-icm] slot=%u fn=0x%08x rc=0x%08x draws+%d active=0x%08x\n",
                            s0, fn, rc, h.draws - before, active);
            }
        }

        // Varredura dos eventos OEM: o HandleEvent do tectoy manda 0x7B0C/0x7B0D/
        // 0x7B10 para o ICM em pApplet+0x2C. Com ZWHEEL_LLE_OEM_SWEEP=1 esses
        // eventos são entregues ao applet para ver se ele eletiva o form.
        if (std::getenv("ZWHEEL_LLE_OEM_SWEEP")) {
            // Terceira variante: wParam = objeto ICM. Se o applet guarda o ICM em
            // pApplet+0x2C quando o recebe por evento, isto revela o contrato.
            u32 icm_obj = 0;
            for (const auto& c : h.created) if (c.clsid == 0x01011810u && c.obj) icm_obj = c.obj;
            // Experimento: forcar pApplet+0x2C = ICM antes de entregar os eventos.
            // Se o applet passa a criar/eletar widgets, +0x2C e o que falta.
            if (std::getenv("ZWHEEL_LLE_FORCE_ICM") && icm_obj) {
                uc_mem_write(uc, h.p_applet + 0x2Cu, &icm_obj, 4);
                std::printf("    [force-icm] pApplet+0x2C = 0x%08x\n", icm_obj);
            }
            // Contrato de 0x7B0A: o titulo envia (cls, 0x7B0A, wp=4, dwp=&out) e le
            // out se HandleEvent devolver != 0. Testa se algum estado do applet
            // faz o handler preencher out.
            for (u32 wpv : {0u, 1u, 2u, 3u, 4u, 5u}) {
                const u32 outva = 0x2e0fd800u, z = 0xdeadbeefu;
                uc_mem_write(uc, outva, &z, 4);
                const u32 rc = call_guest(&h, h.app_hevt, h.p_applet, 0x7B0Au, wpv, outva);
                u32 o = 0; uc_mem_read(uc, outva, &o, 4);
                std::printf("    [oem-7b0a] wp=%u rc=%u out=0x%08x%s\n", wpv, rc, o,
                            o != z ? "  <- ESCRITO" : "");
            }
            for (u32 evt = 0x7B00u; evt <= 0x7B16u; ++evt) {
                for (u32 wp : {0u, icm_obj}) {
                    const int before = h.draws;
                    const u32 rc = call_guest(&h, h.app_hevt, h.p_applet, evt, wp, 0);
                    pump();
                    u32 a2c = 0, a3580 = 0;
                    uc_mem_read(uc, h.p_applet + 0x2Cu, &a2c, 4);
                    uc_mem_read(uc, h.p_applet + 0x3580u, &a3580, 4);
                    std::printf("    [oem] evt=0x%04x wp=%u rc=0x%08x draws+%d icm=0x%08x active=0x%08x\n",
                                evt, wp, rc, h.draws - before, a2c, a3580);
                }
            }
        }
        // Varredura exploratória: com ZWHEEL_LLE_EVT_SWEEP=1, varre faixas de
        // AEEEvent e reporta qual delas faz o applet desenhar. Não é portão;
        // é instrumento de descoberta (usado para mapear o contrato do MCP).
        if (std::getenv("ZWHEEL_LLE_EVT_SWEEP")) {
            for (u32 evt = 0; evt <= 0x30u; ++evt) {
                const int before = h.draws;
                call_guest(&h, h.app_hevt, h.p_applet, evt, 0, 0);
                pump();
                if (h.draws != before) {
                    std::printf("    [sweep] evt=0x%03x -> +%d draws (total %d)\n",
                                evt, h.draws - before, h.draws);
                }
            }
            for (u32 evt = 0x100u; evt <= 0x130u; ++evt) {
                for (u32 wp : {0u, 23u}) {
                    const int before = h.draws;
                    call_guest(&h, h.app_hevt, h.p_applet, evt, wp, 0);
                    pump();
                    if (h.draws != before) {
                        std::printf("    [sweep] evt=0x%03x wp=%u -> +%d draws (total %d)\n",
                                    evt, wp, h.draws - before, h.draws);
                    }
                }
            }
        }
        // Experimento: dirigir o ZEEBOMCP. O applet cria o objeto e nunca o chama;
        // se for ele quem elege o form ativo (pApplet+0x3580), algum slot faz isso.
        if (std::getenv("ZWHEEL_LLE_DRIVE_MCP") && !h.mcp_vt_fns.empty()) {
            u32 mcp = 0;
            for (const auto& c : h.created) if (c.clsid == 0x01006c05u && c.obj) mcp = c.obj;
            u32 before_active = 0;
            if (h.p_applet) uc_mem_read(uc, h.p_applet + 0x3580u, &before_active, 4);
            std::printf("    [drive-mcp] mcp=0x%08x applet=0x%08x active_antes=0x%08x\n",
                        mcp, h.p_applet, before_active);
            for (size_t i = 0; i < h.mcp_vt_fns.size(); ++i) {
                const u32 slot = h.mcp_vt_slots[i];
                if (slot > 12) continue;   // 31..34 sao AddRef/Release/QueryInterface
                const int before = h.draws;
                const u32 rc = call_guest(&h, h.mcp_vt_fns[i], mcp, h.p_applet, 0, 0);
                u32 active = 0;
                if (h.p_applet) uc_mem_read(uc, h.p_applet + 0x3580u, &active, 4);
                std::printf("    [drive-mcp] slot=%u fn=0x%08x rc=0x%08x draws+%d active=0x%08x\n",
                            slot, h.mcp_vt_fns[i], rc, h.draws - before, active);
            }
        }

        // Experimento (ZWHEEL_LLE_DRAW_SWEEP=clsid): para o ultimo objeto criado com esse CLSID
        // chama cada slot 4..40 como Draw(this, canvas, 0, 0), com `canvas` = primeiro objeto
        // 0x01028e13 criado, e mostra quais slots alteram os contadores de IFont/IDisplay/IBitmap.
        if (const char* ds = std::getenv("ZWHEEL_LLE_DRAW_SWEEP")) {
            const u32 want = static_cast<u32>(std::strtoul(ds, nullptr, 0));
            u32 w = 0, cv = 0;
            for (const auto& c : h.created) {
                if (c.clsid == want && c.obj) w = c.obj;
                if (c.clsid == 0x01028e13u && c.obj && !cv) cv = c.obj;
            }
            if (want >= 0x20000000u) w = want;   // valor de heap: usa o objeto diretamente
            u32 wvt = 0;
            if (w) uc_mem_read(uc, w, &wvt, 4);
            std::printf("    [draw-sweep] clsid=0x%08x obj=0x%08x vt=0x%08x canvas=0x%08x\n", want, w, wvt, cv);
            auto total = [&]() {
                u32 t = 0;
                for (const auto& kv : h.font_slots) if (kv.first == 3) t += kv.second;
                for (const auto& kv : h.disp_slots) if (kv.first >= 5) t += kv.second;
                for (const auto& kv : h.bmp_slots) if (kv.first >= 3) t += kv.second;
                return t;
            };
            if (w && wvt) {
                u32 raw[32] = {0};
                uc_mem_read(uc, wvt, raw, sizeof(raw));
                std::printf("    [draw-sweep] vtbl:");
                for (u32 x : raw) std::printf(" %x", x);
                std::printf("\n");
            }
            for (u32 slot = 4; w && wvt && slot <= 40; ++slot) {
                u32 fn = 0;
                if (uc_mem_read(uc, wvt + slot * 4u, &fn, 4) != UC_ERR_OK || !fn) continue;
                if (fn < 0x10000000u || fn >= 0x20000000u) continue;
                const u32 t0 = total();
                const int d0 = h.draws;
                const u32 rc = call_guest(&h, fn, w, cv, 0, 0);
                std::printf("    [draw-sweep] slot=%2u fn=0x%08x rc=0x%08x desenho+=%u draws+%d\n", slot, fn, rc, total() - t0, h.draws - d0);
            }
        }
        // Experimento: varre slots da vtable do RootForm com (form, 0x700) para
        // achar o método de pintura do RMUI. Falhas são esperadas (assinatura
        // diferente) e apenas contadas.
        if (std::getenv("ZWHEEL_LLE_VT_SWEEP")) {
            u32 form = 0;
            if (h.p_applet) uc_mem_read(uc, h.p_applet + 0x24, &form, 4);
            u32 vt = 0;
            if (form) uc_mem_read(uc, form, &vt, 4);
            std::printf("    [sweep] form=0x%08x vt=0x%08x\n", form, vt);
            for (u32 slot = 3; slot <= 24 && vt; ++slot) {
                u32 fn = 0;
                if (uc_mem_read(uc, vt + slot * 4u, &fn, 4) != UC_ERR_OK || !fn) continue;
                const int before = h.draws;
                const u32 rc = call_guest(&h, fn, form, 0x700u, 0, 0);
                std::printf("    [sweep] slot=%2u fn=0x%08x rc=0x%08x draws+%d frames=%d\n",
                            slot, fn, rc, h.draws - before, h.frames);
            }
            // Segunda passada: (form, IDisplay) — assinatura de pintura.
            for (u32 slot = 3; slot <= 9 && vt; ++slot) {
                u32 fn = 0;
                if (uc_mem_read(uc, vt + slot * 4u, &fn, 4) != UC_ERR_OK || !fn) continue;
                const int before = h.draws;
                const u32 rc = call_guest(&h, fn, form, IDISP_OBJ, 0, 0);
                if (rc != 0xfffffffe || h.draws != before) {
                    std::printf("    [sweep-disp] slot=%2u fn=0x%08x rc=0x%08x draws+%d frames=%d\n",
                                slot, fn, rc, h.draws - before, h.frames);
                }
            }
        }

        // Experimento: eventos OEM 0x7B0C/0x7B0D/0x7B10 são repassados pelo applet
        // ao objeto em pApplet+0x2c (ICM, slot 3 da vtable). Se a ativação do RMUI
        // depende do MCP/ICM, isso deve aparecer aqui.
        if (std::getenv("ZWHEEL_LLE_ICM_EVENTS")) {
            u32 icm = 0, hv = 0;
            if (h.p_applet) { uc_mem_read(uc, h.p_applet + 0x2c, &icm, 4); }
            if (icm) uc_mem_read(uc, icm, &hv, 4);
            std::printf("    [icm] pApplet+0x2c=0x%08x vtable=0x%08x\n", icm, hv);
            // Chamada direta ao construtor, com ppObj novo, para separar
            // "construtor quebrado" de "estado de heap durante o Init".
            {
                const u32 scratch = 0x2e0fd000u;
                const u32 zero = 0;
                uc_mem_write(uc, scratch, &zero, 4);
                const u32 rc = call_guest(&h, 0x10ca68d1u, ISHELL_OBJ, 0x01011810u, scratch, 0);
                u32 got = 0;
                uc_mem_read(uc, scratch, &got, 4);
                std::printf("    [icm] ctor direto rc=0x%08x *ppObj=0x%08x\n", rc, got);
            }
            for (u32 evt : {0x7b0au, 0x7b0cu, 0x7b0du, 0x7b10u}) {
                const int before = h.draws;
                const u32 rc = call_guest(&h, 0x16000e1cu, h.p_applet, evt, 0, 0);
                u32 active = 0;
                if (h.p_applet) uc_mem_read(uc, h.p_applet + 0x3580, &active, 4);
                std::printf("    [icm] evt=0x%04x rc=0x%08x draws+%d frames=%d active=0x%08x\n",
                            evt, rc, h.draws - before, h.frames, active);
            }
        }

        // Experimento: o HandleEvent de widget de widgets.mod (0x1133eb14) trata
        // eventos 0x700/0x701/0x702 (desenho/no-op) e 0x100/0x104/0x110/0x112.
        // Procura esse método na vtable do form e entrega EVT 0x700 — se for o
        // gatilho de pintura do RMUI, os draws aparecem.
        if (std::getenv("ZWHEEL_LLE_WIDGET_DRAW")) {
            u32 held_form = 0;
            if (h.p_applet) uc_mem_read(uc, h.p_applet + 0x24, &held_form, 4);
            // Quem tem o HandleEvent de widget de widgets.mod (0x1133eb14) na vtable?
            int slot = -1;
            u32 holder = 0;
            for (const auto& c : h.created) {
                if (!c.vt) continue;
                for (int i = 0; i < 64; ++i) {
                    u32 fn = 0;
                    if (uc_mem_read(uc, c.vt + static_cast<u32>(i) * 4u, &fn, 4) != UC_ERR_OK) break;
                    if (fn == 0x1133eb15u && holder == 0) { holder = c.obj; slot = i; }
                }
            }
            std::printf("    [widget-draw] HandleEvent(0x1133eb14) encontrado em obj=0x%08x slot=%d (form=0x%08x)\n",
                        holder, slot, held_form);
            // O applet despacha eventos para o objeto em pApplet+0x3580 via slot 6.
            u32 disp_obj = 0;
            if (h.p_applet) uc_mem_read(uc, h.p_applet + 0x3580, &disp_obj, 4);
            std::printf("    [widget-draw] pApplet+0x3580 = 0x%08x\n", disp_obj);
            if (disp_obj) {
                u32 vt2 = 0;
                uc_mem_read(uc, disp_obj, &vt2, 4);
                u32 hevt = 0;
                uc_mem_read(uc, vt2 + 24, &hevt, 4);
                std::printf("    [widget-draw] vtable=0x%08x slot6=0x%08x\n", vt2, hevt);
                for (u32 evt : {0x700u, 0x701u, 0x702u}) {
                    const int before = h.draws;
                    const u32 rc = call_guest(&h, hevt, disp_obj, evt, 0, 0);
                    std::printf("    [widget-draw] disp evt=0x%03x rc=0x%08x draws+%d frames=%d\n",
                                evt, rc, h.draws - before, h.frames);
                }
            }
            if (holder) {
                for (u32 evt : {0x700u, 0x701u, 0x702u, 0x100u, 0x104u, 0x110u}) {
                    const int before = h.draws;
                    const u32 rc = call_guest(&h, 0x1133eb15u, holder, evt, 0, 0);
                    std::printf("    [widget-draw] evt=0x%03x rc=0x%08x draws+%d frames=%d\n",
                                evt, rc, h.draws - before, h.frames);
                }
            }
        }

        // Portão form-paint: o desenhista de form de forms.mod (+0x3800, Thumb)
        // executa de ponta a ponta sobre o RootForm criado nativamente — prova
        // de que o caminho de pintura do RMUI é código de ROM rodando em LLE.
        // Portão applet-root: é o MESMO objeto que o applet guarda em pApplet+0x24.
        {
            char msg[240];
            u32 root_obj = 0;
            for (const auto& c : h.created) {
                if (c.clsid == 0x01028e51u) { root_obj = c.obj; break; }
            }
            u32 held = 0;
            if (h.p_applet) uc_mem_read(uc, h.p_applet + 0x24, &held, 4);

            std::snprintf(msg, sizeof(msg),
                          "pApplet+0x24 guarda o RootForm (0x01028e51): held=0x%08x criado=0x%08x",
                          held, root_obj);
            check(root_obj != 0 && held == root_obj, "applet-root", msg);

            // Mapa da vtable do RootForm: slots de código apontando para os
            // módulos de ROM (forms.mod 0x1042xxxx, widgets.mod 0x1134/0x1135).
            if (root_obj) {
                u32 vt = 0;
                uc_mem_read(uc, root_obj, &vt, 4);
                int code_slots = 0;
                std::string map;
                for (u32 s2 = 0; s2 < 32 && vt; ++s2) {
                    u32 fn = 0;
                    if (uc_mem_read(uc, vt + s2 * 4u, &fn, 4) != UC_ERR_OK) break;
                    const bool is_code = (fn >= 0x10425ed4u && fn < 0x1042a400u) ||
                                         (fn >= 0x11339580u && fn < 0x11360000u);
                    if (is_code) {
                        ++code_slots;
                        char b[32];
                        std::snprintf(b, sizeof(b), " %u:0x%08x", s2, fn);
                        map += b;
                    }
                }
                std::snprintf(msg, sizeof(msg), "vtable 0x%08x com %d slots de codigo de ROM:%s",
                              vt, code_slots, map.c_str());
                check(code_slots >= 7, "form-vtable", msg);
            }

            if (!root_obj) {
                std::snprintf(msg, sizeof(msg), "RootForm (0x01028e51) nao foi criado");
                check(false, "form-paint", msg);
            } else {
                const int before = h.draws;
                // Função Thumb: o bit0 do endereço seleciona o estado Thumb.
                const u32 prc = call_guest(&h, 0x104296cdu, root_obj, IDISP_OBJ, 0, 0);
                std::snprintf(msg, sizeof(msg),
                              "desenhista de forms.mod executa no RootForm 0x%08x (rc=0x%08x, +%d desenho(s))",
                              root_obj, prc, h.draws - before);
                check(prc == 0, "form-paint", msg);
            }
        }
        // Tempo virtual: dispara os timers na ordem de vencimento ate ZWHEEL_LLE_VTIME_S
        // segundos (padrao 20), reconhecendo que o SetTimer do BREW e de disparo unico
        // e que a mesma (pfn,pUser) so existe uma vez. O watchdog de 120 s nao vence.
        {
            const char* vs = std::getenv("ZWHEEL_LLE_VTIME_S");
            const uint64_t limit_ms = (vs ? std::strtoull(vs, nullptr, 0) : 20ull) * 1000ull;
            struct Due { uint64_t at; u32 pfn, puser; };
            std::vector<Due> q;
            auto absorb = [&](uint64_t now, size_t from) {
                for (size_t i = from; i < h.timers.size(); ++i) {
                    const auto& t = h.timers[i];
                    for (auto it = q.begin(); it != q.end();) {
                        if (it->pfn == t.pfn && it->puser == t.puser) it = q.erase(it); else ++it;
                    }
                    if (t.pfn) q.push_back({now + t.ms, t.pfn, t.puser});
                }
            };
            absorb(0, 0);
            size_t seen = h.timers.size();
            uint64_t now = 0;
            size_t vfired = 0;
            int draws0 = h.draws;
            size_t resumed = 0;
            auto drain = [&]() {
                while (!h.resume_q.empty() && resumed < 400) {
                    const auto cb = h.resume_q.front();
                    h.resume_q.erase(h.resume_q.begin());
                    const size_t nt1 = h.timers.size();
                    if (g_verbose) std::printf("    [resume-cb] #%zu fn=0x%08x user=0x%08x\n", resumed, cb.first, cb.second);
                    call_guest(&h, cb.first, cb.second, 0, 0, 0);
                    ++resumed;
                    absorb(now, nt1);
                    seen = h.timers.size();
                }
            };
            drain();
            static const size_t vfire_max = std::getenv("ZWHEEL_LLE_VFIRE_MAX") ? static_cast<size_t>(std::atol(std::getenv("ZWHEEL_LLE_VFIRE_MAX"))) : 2000u;   // teto de disparos do relogio virtual (padrao 2000)
            while (!q.empty() && vfired < vfire_max) {
                auto it = std::min_element(q.begin(), q.end(),
                                          [](const Due& a, const Due& b) { return a.at < b.at; });
                if (it->at > limit_ms) break;
                const Due d = *it;
                q.erase(it);
                now = d.at;
                const size_t nt0 = h.timers.size();
                u8 st0 = 0, st1 = 0;
                uc_mem_read(uc, d.puser + 0x2c, &st0, 1);
                h.tail_n = 0;
                call_guest(&h, d.pfn, d.puser, 0, 0, 0);
                if (std::getenv("ZWHEEL_LLE_TAIL")) {
                    std::printf("    [tail-timer]");
                    const u32 n0 = h.tail_n < 64u ? 0u : h.tail_n - 64u;
                    for (u32 i = n0 & ~1u; i + 1 < h.tail_n; i += 2)
                        std::printf(" %x>%x", h.tail[i % 64u] - 0x16000000u, h.tail[(i + 1) % 64u] - 0x16000000u);
                    std::printf("\n");
                }
                uc_mem_read(uc, d.puser + 0x2c, &st1, 1);
                if (g_verbose)
                    std::printf("    [vtime] t=%llu pfn=0x%08x user=0x%08x estado %u->%u, +%zu SetTimer\n",
                                static_cast<unsigned long long>(now), d.pfn, d.puser, st0, st1,
                                h.timers.size() - nt0);
                ++vfired;
                absorb(now, seen);
                seen = h.timers.size();
                drain();
            }
            if (resumed) std::printf("INFO:resume — %zu callback(s) de ISHELL_Resume executados\n", resumed);
            if (h.img_user) {
                u8 st = 0; u32 cnt = 0, fr = 0;
                uc_mem_read(uc, h.img_user + 0x2c, &st, 1);
                uc_mem_read(uc, h.img_user + 0x30, &cnt, 4);
                uc_mem_read(uc, h.img_user + 0x24, &fr, 4);
                std::printf("INFO:anim-form — estado=%u (0 carregando, 1 carregado, 2 tocando, 3 terminou ou falhou) tentativas=%u quadro=%d\n",
                            st, cnt, static_cast<int>(fr));
            }
            std::printf("INFO:vtime — %zu disparo(s) em %llu ms virtuais, %zu timer(s) pendente(s), +%d desenho(s)\n",
                        vfired, static_cast<unsigned long long>(now), q.size(), h.draws - draws0);
        }
        {
            std::map<u32, std::pair<u32, u32>> by;   // pfn -> (n, ms do primeiro)
            for (const auto& t : h.timers) {
                auto& e = by[t.pfn];
                if (!e.first++) e.second = t.ms;
            }
            std::string s4;
            for (const auto& [pfn, e] : by) {
                char b[64];
                std::snprintf(b, sizeof(b), " 0x%08x x%u (%ums)", pfn, e.first, e.second);
                s4 += b;
            }
            std::printf("INFO:timers — %zu registrado(s), %zu callback(s) distinto(s):%s\n",
                        h.timers.size(), by.size(), s4.c_str());
        }
        if (g_verbose) {
            std::printf("    [timers] registrados=%zu executados=%zu draws=%d textos=%zu\n",
                        h.timers.size(), fired, h.draws, h.text_drawn.size());
            // Mapa dos objetos criados: clsid -> objeto -> vtable -> módulo que serviu.
            for (const auto& c : h.created) {
                std::printf("    [created] 0x%08x obj=0x%08x vt=0x%08x by=%s\n",
                            c.clsid, c.obj, c.vt, c.by.c_str());
            }
            // Árvore: para cada objeto criado, mostra os campos (0..0x40) que
            // apontam para OUTRO objeto criado — é assim que se vê se o widget
            // está ligado a um form pai.
            for (const auto& c : h.created) {
                std::string links;
                for (u32 fld = 0; fld < 0x400u; fld += 4) {
                    u32 v = 0;
                    if (uc_mem_read(uc, c.obj + fld, &v, 4) != UC_ERR_OK) continue;
                    for (const auto& o : h.created) {
                        if (v == o.obj && o.obj != c.obj) {
                            char b[64];
                            std::snprintf(b, sizeof(b), " +0x%02x->0x%08x(0x%08x)",
                                          fld, o.obj, o.clsid);
                            links += b;
                        }
                    }
                }
                if (!links.empty()) {
                    std::printf("    [tree] 0x%08x (0x%08x) links:%s\n", c.obj, c.clsid, links.c_str());
                }
            }
            // Onde o applet guarda a árvore: varre o próprio pApplet (até 0x4000)
            // por ponteiros para objetos criados.
            if (h.p_applet) {
                for (u32 off = 0; off < 0x4000u; off += 4) {
                    u32 v = 0;
                    if (uc_mem_read(uc, h.p_applet + off, &v, 4) != UC_ERR_OK) break;
                    for (const auto& o : h.created) {
                        if (v == o.obj) {
                            std::printf("    [applet-hold] pApplet+0x%04x -> 0x%08x (0x%08x)\n",
                                        off, o.obj, o.clsid);
                        }
                    }
                }
            }
            // Quem tem o desenhista de form (forms.mod 0x104296CD) na vtable?
            for (const auto& c : h.created) {
                if (!c.vt) continue;
                u32 vt_words[64] = {0};
                uc_mem_read(uc, c.vt, vt_words, sizeof(vt_words));
                for (int i = 0; i < 64; ++i) {
                    if (vt_words[i] == 0x104296cdu) {
                        std::printf("    [form-draw] clsid=0x%08x obj=0x%08x slot=%d\n",
                                    c.clsid, c.obj, i);
                    }
                }
            }
        }

        // VFS do título: os três arquivos de configuração reais de 274755 são
        // abertos entre a criação do applet e o EVT_APP_START.
        {
            bool ok_db = false, ok_cfg = false, ok_ui = false;
            for (const auto& o : h.opened_all) {
                const std::string lo = lower_slash(o);
                if (lo == "tt_prefs.db")  ok_db = true;
                if (lo == "tectoy.cfg")   ok_cfg = true;
                if (lo == "uiconfig.xml") ok_ui = true;
            }
            char msg[220];
            std::snprintf(msg, sizeof(msg),
                          "tt_prefs.db=%d tectoy.cfg=%d uiconfig.xml=%d abertos pelo VFS do titulo",
                          ok_db ? 1 : 0, ok_cfg ? 1 : 0, ok_ui ? 1 : 0);
            // tectoy.cfg só é lido quando o applet cai no caminho legado de
            // configuração (sem prefs SQLite utilizável); por isso ele é
            // reportado, mas o portão exige as duas fontes que sempre ocorrem.
            check(ok_db && ok_ui, "vfs-title", msg);
        }

        // ---- superfície de desenho ----
        // O applet JÁ conversa com o IDisplay do shell (clip rect), mas nenhuma
        // chamada de desenho sai dele: o ciclo de pintura do RMUI pertence ao
        // shell (form ativo -> paint), que este harness ainda não implementa.
        // A varredura de eventos (ZWHEEL_LLE_EVT_SWEEP) mostra que nenhum
        // AEEEvent de 0x00..0x30 nem 0x100..0x130 produz desenho, então isso
        // não é um evento faltando: é o dono do ciclo de pintura.
        {
            char msg[220];
            const u32 idisp_calls = (h.call_hist.count(100u + 19u) ? h.call_hist[100u + 19u] : 0u) +
                                    (h.call_hist.count(100u + 20u) ? h.call_hist[100u + 20u] : 0u);
            std::snprintf(msg, sizeof(msg),
                          "applet usou IDisplay %u vez(es) (clip) e fez %d chamada(s) de desenho",
                          idisp_calls, h.draws);
            check(idisp_calls > 0, "display-calls", msg);
            std::printf("INFO:frame-draws — %d desenho(s), %zu texto(s), %d pixel(s), %d frame(s) "
                        "via IDisplay::Update\n",
                        h.draws, h.text_drawn.size(), h.pixels_written, h.frames);
            for (int fam : {6, 7}) {   // ISCB, ISIG
                std::string s;
                for (u32 sl = 0; sl < 24; ++sl) {
                    auto it = h.call_hist.find(static_cast<u32>(fam) * 100u + sl);
                    if (it != h.call_hist.end()) {
                        char b[32];
                        std::snprintf(b, sizeof(b), " %u=%u", sl, it->second);
                        s += b;
                    }
                }
                std::printf("    [slots] fam=%d:%s\n", fam, s.empty() ? " (nenhum)" : s.c_str());
            }
            u32 top_cls = 0, top_n = 0;
            for (const auto& [c, n] : h.clsid_calls) if (n > top_n) { top_n = n; top_cls = c; }
            {
                // Pixels que o applet escreveu direto no canvas (RGB565).
                std::vector<u16> canvas(CANVAS_SIZE / 2u, 0);
                uc_mem_read(uc, CANVAS, canvas.data(), CANVAS_SIZE);
                u32 nz = 0, first = 0xffffffffu;
                for (u32 i = 0; i < canvas.size(); ++i) {
                    if (canvas[i]) { ++nz; if (first == 0xffffffffu) first = i; }
                }
                std::printf("INFO:canvas — %u pixel(s) nao-zero de %zu (primeiro=%u)\n",
                            nz, canvas.size(), first);
            if (g_cov_hi) {
                std::printf("INFO:cobertura — %zu PC(s) distintos em 0x%08x..0x%08x; trechos:", g_cov.size(), g_cov_lo, g_cov_hi);
                u32 a = 0, b = 0;
                int n = 0;
                for (u32 x : g_cov) {
                    if (!a) { a = b = x; continue; }
                    if (x - b <= 16u) { b = x; continue; }
                    if (n++ < 80) std::printf(" %x-%x", a, b);
                    a = b = x;
                }
                if (a && n < 80) std::printf(" %x-%x", a, b);
                std::printf("\n");
            }
                if (const char* pr = std::getenv("ZWHEEL_LLE_DUMP_RAW")) {   // bytes crus do canvas
                    if (FILE* pf = std::fopen(pr, "wb")) {
                        std::fwrite(canvas.data(), 1, canvas.size() * sizeof(u16), pf);
                        std::fclose(pf);
                    }
                }
                if (const char* pp = std::getenv("ZWHEEL_LLE_DUMP_BMP")) {
                    if (FILE* pf = std::fopen(pp, "wb")) {
                        std::fprintf(pf, "P6\n%u %u\n255\n", 640u, 480u);
                        for (u16 c : canvas) {
                            const u8 rgb[3] = {static_cast<u8>(((c >> 11) & 0x1f) * 255 / 31),
                                               static_cast<u8>(((c >> 5) & 0x3f) * 255 / 63),
                                               static_cast<u8>((c & 0x1f) * 255 / 31)};
                            std::fwrite(rgb, 1, 3, pf);
                        }
                        std::fclose(pf);
                        std::printf("     canvas: %s (P6 640x480)\n", pp);
                    }
                }
            }
            std::printf("INFO:form-dispatch — applet chamou %d metodo(s) da vtable do RootForm "
                        "durante boot + bateria de eventos\n", h.form_vt_hits);
            {
                // Portao form-driven: o applet aciona o RootForm (HandleEvent do form e, ao
                // fim da animacao de abertura, o slot 6 via ISHELL_Resume). Uma versao
                // anterior da bancada reportava 0 por comparar endereco Thumb (bit0) com PC.
                char m4[160];
                std::snprintf(m4, sizeof(m4), "applet aciona o RootForm: %d chamada(s) a vtable", h.form_vt_hits);
                check(h.form_vt_hits > 0, "form-driven", m4);
            }
            if (!h.stub_classes.empty()) {
                u32 tot = 0;
                for (const auto& [c, n2] : h.stub_classes) tot += n2;
                std::string s0;
                for (const auto& [c, n2] : h.stub_classes) {
                    char b[32];
                    std::snprintf(b, sizeof(b), " 0x%08x:%u", c, n2);
                    s0 += b;
                }
                std::printf("INFO:stub-classes — %u pedido(s) cairam no stub:%s\n", tot, s0.c_str());
            }
            {
                std::map<std::string, u32> ev;
                for (const auto& e : h.events) {
                    char b[48];
                    std::snprintf(b, sizeof(b), "cls=0x%08x evt=0x%x", e.cls, e.evt);
                    ++ev[b];
                }
                std::string s3;
                for (const auto& [k, n3] : ev) s3 += " [" + k + " x" + std::to_string(n3) + "]";
                std::printf("INFO:sendevent — %zu evento(s) enviados pelo titulo:%s\n",
                            h.events.size(), s3.c_str());
            }
            if (!h.shell_slots.empty()) {
                std::string s2;
                for (const auto& [sl, n2] : h.shell_slots) {
                    char b[24];
                    std::snprintf(b, sizeof(b), " %d:%u", sl, n2);
                    s2 += b;
                }
                std::printf("INFO:shell-slots — chamadas ao IShell por slot:%s\n", s2.c_str());
            }
            if (!h.disp_slots.empty()) {
                std::string s1;
                for (const auto& [sl, n2] : h.disp_slots) {
                    char b[24];
                    std::snprintf(b, sizeof(b), " %d:%u", sl, n2);
                    s1 += b;
                }
                std::printf("INFO:display-slots — chamadas ao IDisplay por slot:%s\n", s1.c_str());
            }
            for (const auto& [nome, mp] : {std::pair<const char*, const std::map<int, u32>*>{"IBitmap", &h.bmp_slots},
                                           std::pair<const char*, const std::map<int, u32>*>{"IFont", &h.font_slots}}) {
                if (mp->empty()) continue;
                std::string sx;
                for (const auto& [sl, n2] : *mp) sx += " " + std::to_string(sl) + ":" + std::to_string(n2);
                std::printf("INFO:%s-slots — chamadas por slot:%s\n", nome, sx.c_str());
            }
            std::printf("INFO:mcp-dispatch — applet chamou %d metodo(s) da vtable do ZEEBOMCP "
                        "(%zu slot(s) de codigo mapeados)\n", h.mcp_vt_hits, h.mcp_vt_fns.size());
            if (!h.probe_writes.empty()) {
                std::string w;
                for (const auto& [off, n] : h.probe_writes) {
                    char b[24];
                    std::snprintf(b, sizeof(b), " +%u:%d", off, n);
                    w += b;
                }
                std::printf("INFO:probe-writes — escritas no ppObj da sonda:%s\n", w.c_str());
            } else {
                std::printf("INFO:probe-writes — nenhuma escrita observada no ppObj da sonda "
                            "(modo default nao usa sonda)\n");
            }
            std::printf("INFO:shell-classes — classe mais pedida ao shell: 0x%08x (%u pedidos); "
                        "%zu CLSIDs distintos\n", top_cls, top_n, h.clsid_calls.size());
        }

        // ---- sink de desenho: prova que o framebuffer responde a IDisplay ----
        // Desenha um retângulo pelo MESMO caminho que o firmware usaria (trampolim
        // de IDisplay slot 5, DrawRect no indice do firmware) e confere o pixel no framebuffer.
        {
            const u32 rect_va = 0x2e0ff000u;
            const int16_t rc2[4] = {10, 20, 100, 50};
            uc_mem_write(uc, rect_va, rc2, 8);
            const u32 before_px = static_cast<u32>(h.pixels_written);
            // Reset de recorte pelo próprio caminho do firmware: SetClipRect(NULL).
            const u32 tramp_clip = TRAMP_BASE + (fam_base(F_IDISPLAY) + 18u) * 4u;
            call_guest(&h, tramp_clip, IDISP_OBJ, 0, 0, 0);
            const u32 tramp = TRAMP_BASE + (fam_base(F_IDISPLAY) + 5u) * 4u;
            call_guest(&h, tramp, IDISP_OBJ, rect_va, 0, 0xFF000000u);   // RGBVAL vermelho
            const u16 got = h.fb[static_cast<size_t>(20) * Harness::kFbW + 10];
            char msg[220];
            std::snprintf(msg, sizeof(msg),
                          "DrawRect via trampolim pintou %u pixel(s), fb[10,20]=0x%04x",
                          static_cast<u32>(h.pixels_written) - before_px, got);
            check(got == 0xF800u && h.pixels_written > static_cast<int>(before_px),
                  "framebuffer-sink", msg);

            // Portão oem-ctor: os construtores OEM de APPS são utilizáveis. O do
            // MCP já roda dentro do CreateInstance do applet; o do ICM é chamado
            // aqui direto porque o applet não guarda o objeto (ver INFO abaixo).
            {
                auto has = [&](u32 clsid) {
                    for (const auto& c : h.created) if (c.clsid == clsid && c.obj) return true;
                    return false;
                };
                const u32 scratch = 0x2e0fd000u;
                const u32 zero = 0;
                uc_mem_write(uc, scratch, &zero, 4);
                // Compara o ctor do ICM com tres ppObj diferentes: se o resultado
                // depender do endereco, o problema nao e o construtor.
                {
                    const u32 z = 0;
                    const u32 addrs[3] = {h.p_applet + 0x28u, 0x30040000u, 0x2e0fd000u};
                    for (int ai = 0; ai < 3; ++ai) {
                        uc_mem_write(uc, addrs[ai], &z, 4);
                        const u32 r2c = call_guest(&h, 0x10ca68d1u, ISHELL_OBJ, 0x01011810u, addrs[ai], 0);
                        u32 got = 0;
                        uc_mem_read(uc, addrs[ai], &got, 4);
                        std::printf("    [icm-addr] ppObj=0x%08x rc=0x%08x obj=0x%08x\n", addrs[ai], r2c, got);
                    }
                }
                const u32 irc = call_guest(&h, 0x10ca68d1u, ISHELL_OBJ, 0x01011810u, scratch, 0);
                u32 iobj = 0;
                uc_mem_read(uc, scratch, &iobj, 4);
                char msg[240];
                std::snprintf(msg, sizeof(msg),
                              "MCP via applet=%s; ICM ctor 0x10ca68d0 rc=0x%08x obj=0x%08x",
                              has(0x01006c05u) ? "objeto real" : "AUSENTE", irc, iobj);
                check(has(0x01006c05u) && irc == 0 && iobj != 0, "oem-ctor", msg);

                // Portão dlqueue-db: o banco da fila de download (criado na primeira
                // execução no aparelho) precisa abrir, senão DLQUEUE_Init aborta o
                // EVT_APP_START e nada depois roda.
                {
                    const bool db = h.vfs.count(norm_vfs("tt_dlqueue.db")) != 0;
                    char m3[160];
                    std::snprintf(m3, sizeof(m3), "tt_dlqueue.db criado/aberto pelo SQLite do titulo: %s",
                                  db ? "sim" : "NAO (DLQUEUE_Init falha)");
                    check(db, "dlqueue-db", m3);
                }
                // Portão icm-created: o ICM que o applet pede em pApplet+0x28 tem
                // de virar objeto real. O ctor devolve 0 sem objeto na primeira
                // chamada (estado de boot) e funciona na repetição — o harness
                // repete, e este portão trava a regressão.
                {
                    u32 icm_obj = 0;
                    for (const auto& c : h.created) {
                        if (c.clsid == 0x01011810u && c.obj) icm_obj = c.obj;
                    }
                    char m2[200];
                    std::snprintf(m2, sizeof(m2),
                                  "ICM (0x01011810) criado pelo applet: obj=0x%08x "
                                  "(%u pedido(s) ao shell)", icm_obj, h.clsid_calls[0x01011810u]);
                    check(icm_obj != 0, "icm-created", m2);
                }

                u32 icm_slot = 0, active_slot = 0;
                if (h.p_applet) {
                    uc_mem_read(uc, h.p_applet + 0x28u, &icm_slot, 4);
                    uc_mem_read(uc, h.p_applet + 0x3580u, &active_slot, 4);
                }
                if (h.p_applet && g_verbose) {
                    for (u32 off = 0x20; off <= 0x40; off += 4) {
                        u32 w = 0;
                        uc_mem_read(uc, h.p_applet + off, &w, 4);
                        std::printf("    [applet+0x%02x] = 0x%08x\n", off, w);
                    }
                }
                std::printf("INFO:oem-init — applet pediu ICM %u vez(es) e MCP %u vez(es), mas "
                            "pApplet+0x2c=0x%08x e pApplet+0x3580=0x%08x: o caminho de init OEM "
                            "do applet nao executou (nenhuma escrita nesses campos em todo o boot)\n",
                            h.clsid_calls[0x01011810u], h.clsid_calls[0x01006c05u],
                            icm_slot, active_slot);
            }

            // Portão vfs-deps: todo arquivo que o applet pediu existe no VFS,
            // exceto a lista conhecida de ausentes do dump de 128 MB (eNAND).
            {
                // tt_dlqueue.db e afins nao vem no pacote: o applet os cria na
                // primeira execucao no aparelho (fila de download).
                // widgets.mif: arquivo de sistema (EFS2) que nao esta em nenhum dump disponivel;
                // a classe de widget 0x01028E26 o pede (ver docs secao 31).
                const char* known_missing[] = {"theme.bar", "fontsize.map",
                                               "tt_dlqueue.db", "tt_dlqueue.db-journal",
                                               "widgets.mif"};
                std::string unexpected;
                for (const auto& m : h.missed) {
                    const std::string lo = lower_slash(m);
                    bool known = false;
                    for (const char* k : known_missing) if (lo == k) known = true;
                    if (!known) unexpected += " " + m;
                }
                char msg[240];
                std::snprintf(msg, sizeof(msg),
                              "%zu pedido(s) sem arquivo; inesperados:%s",
                              h.missed.size(), unexpected.empty() ? " nenhum" : unexpected.c_str());
                check(unexpected.empty(), "vfs-deps", msg);
            }

            // Portão bar-resdata: LoadResData (IShell slot 18) devolve um recurso
            // real de fs:/sys/aeecontrols.bar, que vem do ROMFS do firmware.
            {
                const std::string path = "fs:/sys/aeecontrols.bar";
                const u32 str_va = 0x2e0fe000u;
                uc_mem_write(uc, str_va, path.c_str(), path.size() + 1);
                const u32 tramp_rd = TRAMP_BASE + (fam_base(F_ISHELL) + 18u) * 4u;
                const u32 ptr = call_guest(&h, tramp_rd, ISHELL_OBJ, str_va, 4, 0);
                char payload[16] = {0};
                bool ok = false;
                if (ptr) {
                    uc_mem_read(uc, ptr, payload, sizeof(payload) - 1);
                    // Payload de bitmap começa com u16 de tamanho e depois o MIME.
                    ok = std::string(payload + 2).rfind("image/", 0) == 0;
                }
                char msg[220];
                std::snprintf(msg, sizeof(msg),
                              "LoadResData('%s', id=4) -> 0x%08x payload='%s'",
                              path.c_str(), ptr, payload + 2);
                check(ok, "bar-resdata", msg);
            }

            // Dump de estado em JSON para comparar trajetórias de boot
            // (ZWHEEL_LLE_DUMP_JSON=/caminho.json).
            if (const char* jp = std::getenv("ZWHEEL_LLE_DUMP_JSON")) {
                if (FILE* jf = std::fopen(jp, "w")) {
                    std::fprintf(jf, "{\n  \"draws\": %d, \"frames\": %d, \"pixels\": %d, "
                                     "\"texts\": %zu,\n", h.draws, h.frames, h.pixels_written,
                                 h.text_drawn.size());
                    std::fprintf(jf, "  \"applet\": \"0x%08x\",\n", h.p_applet);
                    for (u32 off : {0x24u, 0x28u, 0x2cu, 0x3580u}) {
                        u32 w = 0;
                        if (h.p_applet) uc_mem_read(uc, h.p_applet + off, &w, 4);
                        std::fprintf(jf, "  \"applet_0x%x\": \"0x%08x\",\n", off, w);
                    }
                    std::fprintf(jf, "  \"created\": [\n");
                    for (size_t i = 0; i < h.created.size(); ++i) {
                        const auto& c = h.created[i];
                        std::fprintf(jf, "    [\"0x%08x\", \"0x%08x\", \"0x%08x\", \"%s\"]%s\n",
                                     c.clsid, c.obj, c.vt, c.by.c_str(),
                                     i + 1 < h.created.size() ? "," : "");
                    }
                    std::fprintf(jf, "  ],\n  \"clsid_calls\": {");
                    bool first = true;
                    for (const auto& [cl, n] : h.clsid_calls) {
                        std::fprintf(jf, "%s\"0x%08x\": %u", first ? "" : ", ", cl, n);
                        first = false;
                    }
                    std::fprintf(jf, "},\n  \"ci_log\": [");
                    for (size_t i = 0; i < h.ci_log.size(); ++i) {
                        std::fprintf(jf, "%s[\"0x%08x\",\"0x%08x\",\"0x%08x\",\"0x%08x\"]",
                                     i ? ", " : "", h.ci_log[i].clsid, h.ci_log[i].rc,
                                     h.ci_log[i].obj, h.ci_log[i].heap);
                    }
                    std::fprintf(jf, "],\n  \"missed\": [");
                    for (size_t i = 0; i < h.missed.size(); ++i) {
                        std::fprintf(jf, "%s\"%s\"", i ? ", " : "", h.missed[i].c_str());
                    }
                    std::fprintf(jf, "]\n}\n");
                    std::fclose(jf);
                    std::printf("     json: %s\n", jp);
                }
            }

            if (std::getenv("ZWHEEL_LLE_DUMP_PPM")) {
                const char* dv = std::getenv("ZWHEEL_LLE_DUMP_PPM");
                const char* out_path = (dv && dv[0] && std::strcmp(dv, "1") != 0) ? dv : "/tmp/zwheel_frame.ppm";
                if (FILE* f = std::fopen(out_path, "wb")) {
                    std::fprintf(f, "P6\n%d %d\n255\n", Harness::kFbW, Harness::kFbH);
                    for (u16 px : h.fb) {
                        const u8 rgb[3] = {
                            static_cast<u8>(((px >> 11) & 0x1f) * 255 / 31),
                            static_cast<u8>(((px >> 5) & 0x3f) * 255 / 63),
                            static_cast<u8>((px & 0x1f) * 255 / 31)};
                        std::fwrite(rgb, 1, 3, f);
                    }
                    std::fclose(f);
                    std::printf("     ppm: %s\n", out_path);
                }
            }
            if (!h.text_drawn.empty()) {
                std::string sample;
                for (size_t i = 0; i < h.text_drawn.size() && i < 6; ++i) {
                    if (i) sample += " | ";
                    sample += h.text_drawn[i];
                }
                std::printf("     textos: %s\n", sample.c_str());
            }
        }
    }

    if (g_verbose) {
        std::printf("    [hist] ");
        for (const auto& kv : h.call_hist) {
            std::printf("f%u.s%u=%u ", kv.first / 100u, kv.first % 100u, kv.second);
        }
        std::printf("\n    [clsids] ");
        for (size_t i = 0; i < h.clsids_seen.size(); ++i) {
            std::printf("0x%08x ", h.clsids_seen[i]);
        }
        std::printf("\n");
        for (const auto& t : h.timers) {
            std::printf("    [timer] ms=%u pfn=0x%08x puser=0x%08x\n", t.ms, t.pfn, t.puser);
        }
    }

    if (g_gl_ev) { std::fclose(g_gl_ev); g_gl_ev = nullptr; }
    if (std::getenv("ZWHEEL_LLE_GL_SLOTS")) {   // chamadas GL/EGL por posicao da tabela (slot, quantidade, primeiro lr)
        for (const auto& kv : h.gl_slot_hits)  std::printf("    [gl-slot]  %3u x%-6d lr=0x%08x %s\n", kv.first, kv.second.first, kv.second.second, gl_name(kv.first));
        for (const auto& kv : h.egl_slot_hits) std::printf("    [egl-slot] %3u x%-6d lr=0x%08x\n", kv.first, kv.second.first, kv.second.second);
    }
    std::printf("\n%s: totals draws=%d timers=%zu textos=%zu gl=%d eventos=%zu\n",
                g_fails ? "FAIL" : "PASS", h.draws, h.timers.size(), h.text_drawn.size(),
                h.gl_calls, h.events.size());
    return g_fails ? 1 : 0;
}
