// zeebo_sdcard.h — cartao SD em imagem raw (.img/.raw) + leitor FAT12/16/32.
//
// O Zeebo publica o cartao no VFS do BREW em `fs:/card0..3/` (ver
// notes/EFS_APPMGR_ZWHEEL.md:62) e o `check_61u_key` le `fs:/card0/61u.key`
// para comparar com `fs:/mcp/61u.key`. Nenhum desses bytes era alcancavel: nao
// existia codigo SD/MMC nem codigo FAT no repo inteiro. Este cabecalho fecha o
// lado HOST da cadeia: abre um sector dump, acha a particao no MBR, monta o
// volume e resolve caminhos para bytes.
//
// Contrato (mesmo rigor de zeebo_efs2_fs.h):
//   * somente leitura — nenhuma escrita volta para a imagem;
//   * fail-closed — imagem malformada devolve `false` + `error()`, nunca OOB,
//     nunca laco infinito, nunca alocacao sem teto. Imagem boa nunca bate nos
//     tetos (eles estao acima do que um volume sane produz);
//   * sem dependencia do Unicorn — codigo de host puro, incluivel de teste.
//
// Por que fail-closed importa AQUI: a razao de existir desta classe e' exercitar
// imagens deliberadamente hostis (LFN de 200 chars, cadeias com ciclo, BPB
// inconsistente) — o adversario controla todos os bytes que este codigo le.
//
// Build: g++ -std=c++23 -O2 (header-only, incluir de um .cpp).
#pragma once

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <string>
#include <vector>

namespace sd {

using u8 = uint8_t;
using u16 = uint16_t;
using u32 = uint32_t;
using u64 = uint64_t;

// Cetos defensivos. Todos sao MAIORES do que o que um volume sane produz, de
// modo que uma imagem boa nunca e' truncada por eles — eles existem para que
// uma imagem ruim nao consiga estourar memoria ou girar para sempre.
constexpr size_t kSectorSize   = 512;
constexpr size_t kMaxNameUnits = 255;   // limite FAT do nome longo
constexpr size_t kMaxLfnSlots  = 20;    // 20 * 13 = 260 >= 255 + 1
constexpr size_t kMaxDirEnts   = 65536; // entradas por diretorio
constexpr size_t kMaxDirBytes  = 4ull << 20;
constexpr u64    kMaxFileBytes = 64ull << 20;
constexpr u32    kMaxChainStep = 1u << 22;

static inline u16 le16(const u8* p) { return static_cast<u16>(p[0] | (p[1] << 8)); }
static inline u32 le32(const u8* p) {
    return static_cast<u32>(p[0]) | (static_cast<u32>(p[1]) << 8) |
           (static_cast<u32>(p[2]) << 16) | (static_cast<u32>(p[3]) << 24);
}

static inline bool ascii_eq_ci(char a, char b) {
    if (a >= 'A' && a <= 'Z') a = static_cast<char>(a - 'A' + 'a');
    if (b >= 'A' && b <= 'Z') b = static_cast<char>(b - 'A' + 'a');
    return a == b;
}
static inline bool str_eq_ci(const std::string& a, const std::string& b) {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i)
        if (!ascii_eq_ci(a[i], b[i])) return false;
    return true;
}

// ---------------------------------------------------------------------------
// Reconhecimento do prefixo do cartao no VFS do BREW
// ---------------------------------------------------------------------------

// Normaliza `\` para `/` e remove um prefixo `fs:` opcional.
// Devolve o resto. Case-insensitive no `fs:`.
static inline std::string strip_fs_scheme(const std::string& p) {
    if (p.size() >= 3 && p[2] == ':' && (p[0] == 'f' || p[0] == 'F') &&
        (p[1] == 's' || p[1] == 'S')) {
        return p.substr(3);
    }
    return p;
}

// Pula o `fs:` opcional e as barras iniciais, e devolve o resto.
static inline std::string after_fs_scheme(const std::string& path) {
    std::string s = strip_fs_scheme(path);
    size_t i = 0;
    while (i < s.size() && (s[i] == '/' || s[i] == '\\')) ++i;
    return s.substr(i);
}

// true se `path` tem a raiz `key` apos o `fs:` opcional (`key/...` ou `key`).
// Case-insensitive ASCII em `key` e no resto do prefixo.
static inline bool matches_fs_prefix(const std::string& path, const char* key) {
    const std::string s = after_fs_scheme(path);
    size_t n = 0;
    while (key[n] != '\0') ++n;
    if (s.size() < n) return false;
    for (size_t i = 0; i < n; ++i)
        if (!ascii_eq_ci(s[i], key[i])) return false;
    if (s.size() > n && s[n] != '/' && s[n] != '\\') return false;
    return true;
}

// As DUAS raizes que o seam serve, cada uma com dono proprio de armazenamento.
// `card0` e' o cartao SD (imagem raw via ZEEBO_SDIMG); `mcp` e' a NAND interna
// (via ZEEBO_NANDIMG). Confundir as duas seria servir a NAND a partir da imagem
// do cartao - um vazamento de sandbox - ou servir o cartao a partir da NAND, o
// que apagaria a imagem hostil que o gate existe para exercitar.
enum class Mount : uint8_t { kNone, kSdCard, kNand };

// Classifica a raiz de `path`. `fs:/mmc4/...` (eNAND) NAO e' reconhecido: cada
// ponto de monta tem dono proprio e nenhum deles e' servido aqui.
static inline Mount classify_mount(const std::string& path) {
    if (matches_fs_prefix(path, "card0")) return Mount::kSdCard;
#ifdef ZEEBO_SD_MUTANT_CARD0_MCP
    // MUTANTE (controle negativo): classifica `fs:/mcp/` (NAND) como se fosse o
    // cartao. O seam passa a servir a NAND a partir da imagem do SD — o cruzamento
    // de sandbox que o gate tem que reprovar. So e' detectavel porque a imagem
    // de teste tem um `mcp/61u.key` DECOY que nao pode aparecer pelo /mcp/.
    if (matches_fs_prefix(path, "mcp")) return Mount::kSdCard;
#else
    if (matches_fs_prefix(path, "mcp")) return Mount::kNand;
#endif
    return Mount::kNone;
}

static inline bool is_card0_path(const std::string& path) {
    return classify_mount(path) == Mount::kSdCard;
}

static inline bool is_mcp_path(const std::string& path) {
    return classify_mount(path) == Mount::kNand;
}

// Remove `fs:` + a raiz (`card0` ou `mcp`), normaliza separadores e devolve o
// caminho RELATIVO a essa raiz, com `/` na frente.
// Ex.: `fs:/card0/61u.key` -> `/61u.key`; `fs:/mcp/61u.key` -> `/61u.key`.
static inline std::string strip_mount_prefix(const std::string& path) {
    std::string rest = after_fs_scheme(path);
    for (const char* key : {"card0", "mcp"}) {
        const size_t n = std::strlen(key);
        if (rest.size() < n) continue;
        bool match = true;
        for (size_t i = 0; i < n; ++i)
            if (!ascii_eq_ci(rest[i], key[i])) { match = false; break; }
        // Nao casou com esta raiz: prova a proxima. (Um `if (match && ...) continue`
        // aqui removia a raiz errada — o gate pegou isso em fs:/mcp/61u.key.)
        if (!match) continue;
        if (!(rest.size() == n || rest[n] == '/' || rest[n] == '\\')) continue;
        rest = rest.substr(n);
        break;
    }
    std::string s2 = rest;
    for (char& c : s2)
        if (c == '\\') c = '/';
    if (s2.empty() || s2[0] != '/') s2 = "/" + s2;
    // Colapsa barras duplicadas (sem aceitar caminho absoluto fora da raiz).
    std::string out;
    out.reserve(s2.size());
    for (char c : s2) {
        if (c == '/' && !out.empty() && out.back() == '/') continue;
        out.push_back(c);
    }
    return out;
}

// Nome historico: mesmo que strip_mount_prefix() para o caminho card0.
static inline std::string strip_card0_prefix(const std::string& path) {
    return strip_mount_prefix(path);
}

// Divide em componentes. Recusa `..` (fail-closed: nao existe ".." dentro de
// um volume FAT como arquivo, e aceitar seria abrir caminho para fora da raiz).
static inline bool split_path(const std::string& in, std::vector<std::string>* out) {
    out->clear();
    std::string cur;
    for (char c : in) {
        if (c == '\\' || c == '/') {
            if (!cur.empty()) { out->push_back(cur); cur.clear(); }
            continue;
        }
        cur.push_back(c);
    }
    if (!cur.empty()) out->push_back(cur);
    for (const auto& c : *out) {
        if (c == "..") { out->clear(); return false; }
    }
    return true;
}

// ---------------------------------------------------------------------------
// SdImage — sector dump cru (.img/.raw), com MBR
// ---------------------------------------------------------------------------

struct Partition {
    u8  index = 0;
    u8  type = 0;
    bool bootable = false;
    u32 lba_start = 0;
    u32 lba_count = 0;
    bool valid = false;
};

class SdImage {
public:
    bool open_file(const std::string& path) {
        reset();
        std::ifstream f(path, std::ios::binary | std::ios::ate);
        if (!f) { err_ = "nao consegui abrir: " + path; return false; }
        const std::streamoff end = f.tellg();
        if (end <= 0) { err_ = "arquivo vazio/ilegivel: " + path; return false; }
        const u64 sz = static_cast<u64>(end);
        if (sz % kSectorSize != 0) {
            err_ = "tamanho nao e' multiplulo de 512: " + std::to_string(sz);
            return false;
        }
        buf_.resize(static_cast<size_t>(sz));
        f.seekg(0, std::ios::beg);
        f.read(reinterpret_cast<char*>(buf_.data()), static_cast<std::streamsize>(sz));
        if (static_cast<u64>(f.gcount()) != sz) {
            reset();
            err_ = "leitura incompleta: " + path;
            return false;
        }
        return true;
    }

    bool open_memory(std::vector<u8> bytes) {
        reset();
        if (bytes.empty()) { err_ = "buffer vazio"; return false; }
        if (bytes.size() % kSectorSize != 0) {
            err_ = "tamanho nao e' multiplulo de 512";
            return false;
        }
        buf_ = std::move(bytes);
        return true;
    }

    bool opened() const { return !buf_.empty(); }
    u64  size() const { return buf_.size(); }
    const std::string& error() const { return err_; }
    const u8* data() const { return buf_.data(); }

    // Le `n` bytes em `off` dentro da imagem. false se qualquer byte cair
    // fora — nesse caso `dst` e' intacto (le primeiro em um buffer local).
    bool read(u64 off, void* dst, size_t n) const {
        if (!dst) return false;
        if (n == 0) return true;
        if (off > buf_.size() || n > buf_.size() - off) return false;
        std::memcpy(dst, buf_.data() + static_cast<size_t>(off), n);
        return true;
    }

    std::vector<u8> read_vec(u64 off, size_t n) const {
        std::vector<u8> out(n);
        if (n == 0) return out;
        if (!read(off, out.data(), n)) { out.clear(); return out; }
        return out;
    }

    bool has_mbr() const {
        if (buf_.size() < kSectorSize) return false;
        return buf_[510] == 0x55 && buf_[511] == 0xAA && mbr_has_partition();
    }

    Partition partition(int idx) const {
        Partition p;
        if (idx < 0 || idx > 3) return p;
        if (buf_.size() < kSectorSize) return p;
        const u8* e = buf_.data() + 446 + static_cast<size_t>(idx) * 16;
        p.index = static_cast<u8>(idx);
        p.type = e[4];
        p.bootable = (e[0] == 0x80);
        p.lba_start = le32(e + 8);
        p.lba_count = le32(e + 12);
        if (p.type == 0 || p.lba_start == 0 || p.lba_count == 0) return p;
        const u64 end_lba = static_cast<u64>(p.lba_start) + p.lba_count;
        if (end_lba * kSectorSize > buf_.size()) return p;  // extrapolaria a imagem
        p.valid = true;
        return p;
    }

    std::vector<Partition> partitions() const {
        std::vector<Partition> out;
        for (int i = 0; i < 4; ++i) {
            Partition p = partition(i);
            if (p.valid) out.push_back(p);
        }
        return out;
    }

private:
    void reset() { buf_.clear(); err_.clear(); }
    bool mbr_has_partition() const {
        for (int i = 0; i < 4; ++i) if (partition(i).valid) return true;
        return false;
    }

    std::vector<u8> buf_;
    mutable std::string err_;
};

// ---------------------------------------------------------------------------
// FatVolume
// ---------------------------------------------------------------------------

struct DirEntry {
    std::string name;        // nome efetivo: LFN quando valido, senao o 8.3
    std::string short_name;  // sempre o alias 8.3 ("61U.KEY")
    bool is_dir = false;
    bool from_lfn = false;   // o nome efetivo veio de entradas longas
    bool lfn_checksum_ok = false;
    bool lfn_truncated = false;
    u32  first_cluster = 0;
    u64  size = 0;
};

class FatVolume {
public:
    // Monta o volume cujo VBR esta' em `part_lba`. Recusa geometria impossivel.
    bool mount(const SdImage& img, u64 part_lba = 0) {
        reset();
        img_ = &img;
        part_lba_ = part_lba;
        if (!img.opened()) return fail("imagem nao aberta");
        if (part_lba > img.size() / kSectorSize) return fail("part_lba fora da imagem");

        std::vector<u8> vbr(kSectorSize);
        if (!img.read(part_lba * kSectorSize, vbr.data(), vbr.size()))
            return fail("VBR fora da imagem");
        if (vbr[510] != 0x55 || vbr[511] != 0xAA)
            return fail("assinatura 0x55AA ausente no VBR");

        g_.part_lba = part_lba;
        g_.bytes_per_sec = le16(vbr.data() + 11);
        g_.sec_per_clus  = vbr[13];
        g_.reserved      = le16(vbr.data() + 14);
        g_.num_fats      = vbr[16];
        g_.root_entries  = le16(vbr.data() + 17);
        const u16 tot16  = le16(vbr.data() + 19);
        const u16 fat16  = le16(vbr.data() + 22);
        const u32 tot32  = le32(vbr.data() + 32);
        const u32 fat32  = le32(vbr.data() + 36);
        g_.root_cluster  = le32(vbr.data() + 44);

        if (g_.bytes_per_sec != 512)
            return fail("bytes/setor != 512 (" + std::to_string(g_.bytes_per_sec) + ")");
        if (g_.sec_per_clus == 0 || (g_.sec_per_clus & (g_.sec_per_clus - 1)) != 0)
            return fail("setores/cluster invalido");
        if (g_.reserved == 0) return fail("setores reservados = 0");
        if (g_.num_fats == 0 || g_.num_fats > 4) return fail("numFATS invalido");

        g_.total_sectors = tot16 ? tot16 : tot32;
        if (g_.total_sectors == 0) return fail("totalSetores = 0");
        g_.fat_sectors = fat16 ? fat16 : fat32;
        if (g_.fat_sectors == 0) return fail("tamanho da FAT = 0");

        // A FAT tem que caber na particao.
        const u64 part_sectors = img.size() / kSectorSize - part_lba;
        const u64 fat_span = static_cast<u64>(g_.reserved) +
                             static_cast<u64>(g_.num_fats) * g_.fat_sectors;
        if (fat_span >= part_sectors || g_.total_sectors > part_sectors)
            return fail("FAT/total extrapolam a particao");

        g_.root_sectors =
            static_cast<u16>((static_cast<u64>(g_.root_entries) * 32 + 511) / 512);
        const u64 data_start = fat_span + g_.root_sectors;
        if (data_start >= part_sectors) return fail("inicio dos dados fora da particao");
        g_.data_sectors = static_cast<u32>(part_sectors - data_start);
        if (g_.data_sectors < g_.sec_per_clus) return fail("sem espaco para dados");
        g_.cluster_count = g_.data_sectors / g_.sec_per_clus;
        if (g_.cluster_count < 1) return fail("zero clusters");

        // Classificacao por CONTAGEM DE CLUSTERS (nao pelo rotulo do BPB).
        g_.fat_type = g_.cluster_count < 4085 ? 12
                    : g_.cluster_count < 65525 ? 16 : 32;

        // Contradicoes entre a classificacao e o proprio BPB sao rejeitadas em
        // vez de "interpretadas do jeito que der": ler largura errada de entrada
        // de FAT e' como se produzisse ponteiro inventado.
        if (g_.fat_type == 32 && (fat16 != 0 || g_.root_entries != 0))
            return fail("contradicao: contagem diz FAT32 mas BPB tem fatSz16/rootEntCnt");
        if (g_.fat_type != 32 && fat16 == 0)
            return fail("contradicao: contagem diz FAT12/16 mas BPB nao tem fatSz16");
        if (g_.fat_type == 32 && g_.root_cluster < 2)
            return fail("FAT32 com rootCluster invalido");

        g_.fat0_lba = part_lba + g_.reserved;
        g_.root_dir_lba = g_.fat0_lba + static_cast<u64>(g_.num_fats) * g_.fat_sectors;
        g_.data_lba = g_.root_dir_lba + g_.root_sectors;

        // Teto: a FAT inteira cabe com folga no que ja' sabemos caber na imagem.
        const u64 fat_bytes = static_cast<u64>(g_.fat_sectors) * g_.bytes_per_sec;
        if (fat_bytes > (8ull << 20)) return fail("FAT maior que 8 MiB");

        fat_.assign(static_cast<size_t>(fat_bytes), 0);
        if (!img.read(g_.fat0_lba * kSectorSize, fat_.data(), fat_.size()))
            return fail("FAT0 fora da imagem");

        if (g_.label.empty() && vbr[66] == 0x29) {
            g_.label.assign(reinterpret_cast<const char*>(vbr.data() + 71), 11);
            while (!g_.label.empty() && g_.label.back() == ' ') g_.label.pop_back();
        }
        mounted_ = true;
        return true;
    }

    // Monta pela MBR (1a particao que for FAT); se nao houver MBR valido,
    // tenta LBA0 como "superfloppy" (imagem sem particao).
    bool mount_auto(const SdImage& img) {
#ifdef ZEEBO_SD_MUTANT_NO_MBR
        // MUTANTE (controle negativo): ignora a MBR e tenta montar direto no
        // LBA0. Numa imagem particionada isso nao acha VBR e o gate tem que
        // ficar vermelho — se passar, nao estamos lendo a particao de verdade.
        if (mount(img, 0)) return true;
        return fail("mutante NO_MBR: LBA0 nao e' VBR");
#else
        std::string why;
        for (const Partition& p : img.partitions()) {
            if (mount(img, p.lba_start)) return true;
            why += " [part" + std::to_string(p.index) + ": " + err_ + "]";
        }
        if (mount(img, 0)) return true;
        why += " [LBA0: " + err_ + "]";
        return fail("nenhum volume FAT montavel;" + why);
#endif
    }

    bool mounted() const { return mounted_; }
    int  fat_type() const { return mounted_ ? g_.fat_type : 0; }
    const std::string& error() const { return err_; }
    const std::string& label() const { return g_.label; }
    u64  total_bytes() const {
        return mounted_ ? static_cast<u64>(g_.total_sectors) * g_.bytes_per_sec : 0;
    }
    u32  cluster_count() const { return mounted_ ? g_.cluster_count : 0; }
    u32  cluster_size() const {
        return mounted_ ? static_cast<u32>(g_.sec_per_clus) * g_.bytes_per_sec : 0;
    }
    u64  partition_lba() const { return part_lba_; }

    // ------- consulta ------------------------------------------------------

    std::vector<DirEntry> list(const std::string& dir_path) const {
        std::vector<DirEntry> out;
        if (!mounted_) { fail("nao montado"); return out; }
        u32 cluster = 0;
        if (!resolve_dir(dir_path, &cluster)) return out;
        std::vector<u8> raw;
        if (!read_dir_bytes(cluster, &raw)) return out;
        parse_dir(raw, &out);
        return out;
    }

    bool stat(const std::string& path, DirEntry* out) const {
        if (!out) return fail("out nulo");
        if (!mounted_) return fail("nao montado");
        std::vector<std::string> comps;
        if (!split_path(path, &comps)) return fail("caminho com '..'");
        u32 dir_cluster = 0;
        DirEntry cur;
        if (comps.empty()) {  // a raiz
            cur.name = "/";
            cur.is_dir = true;
            cur.first_cluster = g_.fat_type == 32 ? g_.root_cluster : 0;
            *out = cur;
            return true;
        }
        for (size_t i = 0; i < comps.size(); ++i) {
            std::vector<u8> raw;
            if (!read_dir_bytes(dir_cluster, &raw)) return false;
            std::vector<DirEntry> ents;
            parse_dir(raw, &ents);
            const DirEntry* hit = nullptr;
            for (const DirEntry& e : ents)
                if (str_eq_ci(e.name, comps[i])) { hit = &e; break; }
            if (!hit) return fail("nao encontrado: " + comps[i]);
            cur = *hit;
            if (i + 1 < comps.size()) {
                if (!cur.is_dir) return fail("nao e' diretorio: " + comps[i]);
                dir_cluster = cur.first_cluster;
            }
        }
        *out = cur;
        return true;
    }

    bool read_file(const std::string& path, std::vector<u8>* out) const {
        if (!out) return fail("out nulo");
        out->clear();
        DirEntry e;
        if (!stat(path, &e)) return false;
        if (e.is_dir) return fail("e' diretorio: " + path);
        if (e.size == 0) return true;
        if (e.size > kMaxFileBytes)
            return fail("arquivo maior que o teto de " + std::to_string(kMaxFileBytes) + "B");
        if (e.first_cluster < 2) return fail("arquivo com tamanho mas cluster vazio");

        const size_t want = static_cast<size_t>(e.size);
        if (!read_chain(e.first_cluster, want, out)) return false;
        if (out->size() < want)
            return fail("corrente curta: " + std::to_string(out->size()) + "/" +
                        std::to_string(want) + " bytes");
        out->resize(want);
        return true;
    }

    bool read_file(const std::string& path, std::string* out) const {
        std::vector<u8> tmp;
        if (!read_file(path, &tmp)) return false;
        out->assign(reinterpret_cast<const char*>(tmp.data()), tmp.size());
        return true;
    }

private:
    struct Geometry {
        u64 part_lba = 0;
        u16 bytes_per_sec = 0;
        u8  sec_per_clus = 0;
        u16 reserved = 0;
        u8  num_fats = 0;
        u16 root_entries = 0;
        u16 root_sectors = 0;
        u32 fat_sectors = 0;
        u32 total_sectors = 0;
        u32 data_sectors = 0;
        u32 cluster_count = 0;
        u32 root_cluster = 0;
        u64 fat0_lba = 0;
        u64 root_dir_lba = 0;
        u64 data_lba = 0;
        int fat_type = 0;
        std::string label;
    };

    void reset() {
        img_ = nullptr; mounted_ = false; g_ = Geometry{};
        fat_.clear(); err_.clear(); part_lba_ = 0;
    }

    // Falha de CONSULTA: registra o motivo e devolve false, mas nao desmonta —
    // um caminho inexistente nao e' o mesmo que volume quebrado.
    bool fail(const std::string& why) const {
        err_ = why;
        return false;
    }

    // proximo cluster na corrente; false se a FAT estiver ilegivel.
    bool fat_next(u32 cluster, u32* out) const {
        if (g_.fat_type == 12) {
            const u64 off = cluster + (cluster >> 1);
            if (off + 1 >= fat_.size()) return false;
            const u16 v = le16(fat_.data() + off);
            *out = (cluster & 1u) ? (v >> 4) : (v & 0x0FFFu);
            return true;
        }
        if (g_.fat_type == 16) {
            const u64 off = static_cast<u64>(cluster) * 2;
            if (off + 1 >= fat_.size()) return false;
            *out = le16(fat_.data() + off);
            return true;
        }
        const u64 off = static_cast<u64>(cluster) * 4;
        if (off + 3 >= fat_.size()) return false;
        *out = le32(fat_.data() + off) & 0x0FFFFFFFu;
        return true;
    }

    bool is_eoc(u32 v) const {
        if (g_.fat_type == 12) return v >= 0x0FF8;
        if (g_.fat_type == 16) return v >= 0xFFF8;
        return v >= 0x0FFFFFF8;
    }
    bool is_bad(u32 v) const {
        if (g_.fat_type == 12) return v == 0x0FF7;
        if (g_.fat_type == 16) return v == 0xFFF7;
        return v == 0x0FFFFFF7;
    }

    u64 cluster_lba(u32 cluster) const {
        return g_.data_lba + static_cast<u64>(cluster - 2) * g_.sec_per_clus;
    }

    bool read_cluster(u32 cluster, std::vector<u8>* out) const {
        if (cluster < 2 || cluster >= g_.cluster_count + 2) return false;
        const size_t n = cluster_size();
        out->resize(n);
        return img_->read(cluster_lba(cluster) * kSectorSize, out->data(), n);
    }

    // Le a corrente de `start` ate' EOC ou ate' `max_bytes`, com deteccao de
    // ciclo por contagem. `start==0` => vazio (arquivo sem dados).
    bool read_chain(u32 start, size_t max_bytes, std::vector<u8>* out) const {
        out->clear();
        if (start == 0) return true;
        if (start < 2 || start >= g_.cluster_count + 2) return false;
        const u64 steps_cap = std::min<u64>(kMaxChainStep, g_.cluster_count + 2ull);
        u32 c = start;
        u64 steps = 0;
        while (true) {
            if (++steps > steps_cap) return false;  // ciclo ou corrente absurda
            std::vector<u8> one;
            if (!read_cluster(c, &one)) return false;
            const size_t take = std::min(one.size(), max_bytes - out->size());
            out->insert(out->end(), one.begin(), one.begin() + static_cast<long>(take));
            if (out->size() >= max_bytes) break;
            u32 nxt = 0;
            if (!fat_next(c, &nxt)) return false;
            if (is_eoc(nxt)) break;
            if (is_bad(nxt) || nxt < 2 || nxt >= g_.cluster_count + 2) return false;
            c = nxt;
        }
        return true;
    }

    bool read_dir_bytes(u32 cluster, std::vector<u8>* out) const {
        out->clear();
        if (g_.fat_type != 32 && cluster == 0) {
            // raiz fixa de FAT12/16
            const size_t n = static_cast<size_t>(g_.root_sectors) * g_.bytes_per_sec;
            if (n == 0 || n > kMaxDirBytes) return false;
            out->resize(n);
            return img_->read(g_.root_dir_lba * kSectorSize, out->data(), n);
        }
        if (g_.fat_type == 32 && cluster == 0) cluster = g_.root_cluster;
        if (cluster < 2) return false;
        // Le ate' o teto, mas corta a corrente assim que bater o teto.
        return read_chain(cluster, kMaxDirBytes, out);
    }

    // ------- diretorio -> DirEntry ----------------------------------------

    static std::string short11_to_string(const u8* e) {
        char name[9] = {0};
        char ext[4] = {0};
        std::memcpy(name, e, 8);
        std::memcpy(ext, e + 8, 3);
        for (int i = 7; i >= 0 && name[i] == ' '; --i) name[i] = 0;
        for (int i = 2; i >= 0 && ext[i] == ' '; --i) ext[i] = 0;
        if (static_cast<u8>(name[0]) == 0x05) name[0] = static_cast<char>(0xE5);
        std::string out(name);
        if (ext[0]) { out += '.'; out += ext; }
        return out;
    }

    static u8 lfn_checksum(const u8* e11) {
        u8 s = 0;
        for (int i = 0; i < 11; ++i)
            s = static_cast<u8>(((s & 1u) << 7) + (s >> 1) + e11[i]);
        return s;
    }

    // Converte UTF-16LE (sem surrogates invalidos) em UTF-8, truncando em
    // cap_units. Retorna true se bateu no terminador antes do teto.
    static bool utf16_to_utf8(const std::vector<u16>& units, std::string* out,
                              size_t cap_units) {
        out->clear();
        bool terminated = false;
        for (size_t i = 0; i < units.size(); ++i) {
            // O terminador vale mesmo na ultima posicao permitida.
            if (units[i] == 0x0000) { terminated = true; break; }
            if (i >= cap_units) return false;
            u32 cp = units[i];
            if (cp == 0xFFFF) continue;  // padding
            if (cp >= 0xD800 && cp <= 0xDBFF && i + 1 < units.size() &&
                units[i + 1] >= 0xDC00 && units[i + 1] <= 0xDFFF) {
                cp = 0x10000u + ((cp - 0xD800u) << 10) + (units[i + 1] - 0xDC00u);
                ++i;
            } else if (cp >= 0xD800 && cp <= 0xDFFF) {
                cp = '?';
            }
            if (cp < 0x80) {
                out->push_back(static_cast<char>(cp));
            } else if (cp < 0x800) {
                out->push_back(static_cast<char>(0xC0 | (cp >> 6)));
                out->push_back(static_cast<char>(0x80 | (cp & 0x3F)));
            } else if (cp < 0x10000) {
                out->push_back(static_cast<char>(0xE0 | (cp >> 12)));
                out->push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
                out->push_back(static_cast<char>(0x80 | (cp & 0x3F)));
            } else {
                out->push_back(static_cast<char>(0xF0 | (cp >> 18)));
                out->push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
                out->push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
                out->push_back(static_cast<char>(0x80 | (cp & 0x3F)));
            }
        }
        return terminated;
    }

    void parse_dir(const std::vector<u8>& raw, std::vector<DirEntry>* out) const {
        out->clear();
        if (raw.size() < 32) return;

        // Slots LFN acumulados, indexados por (seq-1). `terminal` guarda a
        // maior sequencia vista (a que carrega o bit 0x40).
        std::vector<std::vector<u8>> lfn_slots(kMaxLfnSlots);
        std::vector<bool> lfn_present(kMaxLfnSlots, false);
        u8 terminal = 0;
        u8 terminal_chk = 0;
        auto clear_lfn = [&]() {
            for (size_t i = 0; i < kMaxLfnSlots; ++i) { lfn_present[i] = false; lfn_slots[i].clear(); }
            terminal = 0;
            terminal_chk = 0;
        };
        clear_lfn();

        const size_t nent = raw.size() / 32;
        for (size_t i = 0; i < nent && out->size() < kMaxDirEnts; ++i) {
            const u8* e = raw.data() + i * 32;
            if (e[0] == 0x00) break;             // fim do diretorio
            if (e[0] == 0xE5) { clear_lfn(); continue; }  // apagado

            const u8 attr = e[11];
            if (attr == 0x0F) {                  // entrada longa
                const u8 seq = e[0] & 0x1Fu;
                if (seq == 0 || seq > kMaxLfnSlots) { clear_lfn(); continue; }
                if (e[0] & 0x40) {               // terminal: recomeca a cadeia
                    clear_lfn();
                    terminal = seq;
                    terminal_chk = e[13];
                }
                lfn_slots[seq - 1].assign(e, e + 32);
                lfn_present[seq - 1] = true;
                continue;
            }

            DirEntry d;
            d.short_name = short11_to_string(e);
            d.is_dir = (attr & 0x10) != 0;
            d.first_cluster = (static_cast<u32>(le16(e + 20)) << 16) | le16(e + 26);
            d.size = le32(e + 28);
            if (d.is_dir) d.size = 0;

            // Monta o LFN apenas se a cadeia estiver COMPLETA e o checksum
            // fechar com o alias 8.3. Qualquer coisa alem disso cai para o 8.3
            // em vez de aceitar nome fabricado.
            bool lfn_ok = false;
            if (terminal >= 1 && lfn_present[terminal - 1]) {
                lfn_ok = true;
                for (u8 s = 1; s <= terminal && lfn_ok; ++s)
                    if (!lfn_present[s - 1]) lfn_ok = false;
                if (lfn_ok && terminal_chk != lfn_checksum(e)) lfn_ok = false;
#ifdef ZEEBO_SD_MUTANT_LFN_CHECKSUM
                // MUTANTE (controle negativo): desfaz a recusa acima e aceita a
                // cadeia LFN so porque a sequencia esta' completa — e' o aceite
                // de nome fabricado que o gate tem que reprovar.
                lfn_ok = true;
                for (u8 s = 1; s <= terminal; ++s)
                    if (!lfn_present[s - 1]) lfn_ok = false;
                (void)terminal_chk;
#endif
            }
            if (lfn_ok) {
                // Offsets dos 13 unidades UTF-16 dentro da entrada de 32 B:
                // [1..10] chars 0-4, [14..25] chars 5-10, [28..31] chars 11-12.
                // (1 + k*2 so' vale para k<=4; a partir dai' cairia em attr/reserv.)
#ifdef ZEEBO_SD_MUTANT_LFN_OFFSETS
                // MUTANTE (controle negativo): o offset ingenuo `1 + k*2`, que
                // decodifica attr/reservado como se fossem caracteres.
                static const u8 kLfnCharOff[13] = {1, 3, 5, 7, 9, 11, 13, 15, 17, 19, 21, 23, 25};
#else
                static const u8 kLfnCharOff[13] = {
                    1, 3, 5, 7, 9, 14, 16, 18, 20, 22, 24, 28, 30};
#endif
                std::vector<u16> units;
                units.reserve(static_cast<size_t>(terminal) * 13);
                for (u8 s = 1; s <= terminal; ++s) {
                    const u8* p = lfn_slots[s - 1].data();
                    for (int k = 0; k < 13; ++k) units.push_back(le16(p + kLfnCharOff[k]));
                }
                std::string long_name;
                const bool term = utf16_to_utf8(units, &long_name, kMaxNameUnits);
                if (term && !long_name.empty()) {
                    d.name = long_name;
                    d.from_lfn = true;
                    d.lfn_checksum_ok = true;
                } else {
                    d.lfn_truncated = !term;
                    d.name = d.short_name;
                }
            } else {
                d.name = d.short_name;
            }

            // Rotulo de volume (0x08) nao e' arquivo: entra so se tiver nome
            // longo proprio (raro), senao sai da listagem.
            if ((attr & 0x08) && !d.from_lfn) { clear_lfn(); continue; }

            out->push_back(std::move(d));
            clear_lfn();
        }
    }

    bool resolve_dir(const std::string& path, u32* out) const {
        // `const` de fachada: stat/list precisam de err_, entao reemite aqui.
        std::vector<std::string> comps;
        if (!split_path(path, &comps)) return fail("caminho com '..'");
        u32 dir_cluster = g_.fat_type == 32 ? g_.root_cluster : 0;
        for (const std::string& comp : comps) {
            std::vector<u8> raw;
            if (!read_dir_bytes(dir_cluster, &raw))
                return fail("diretorio ilegivel: " + comp);
            std::vector<DirEntry> ents;
            parse_dir(raw, &ents);
            const DirEntry* hit = nullptr;
            for (const DirEntry& e : ents)
                if (str_eq_ci(e.name, comp)) { hit = &e; break; }
            if (!hit)
                return fail("nao encontrado: " + comp);
            if (!hit->is_dir)
                return fail("nao e' diretorio: " + comp);
            dir_cluster = hit->first_cluster;
        }
        *out = dir_cluster;
        return true;
    }

    const SdImage* img_ = nullptr;
    bool mounted_ = false;
    u64  part_lba_ = 0;
    Geometry g_{};
    std::vector<u8> fat_;
    mutable std::string err_;
};

}  // namespace sd
