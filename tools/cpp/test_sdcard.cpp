// test_sdcard.cpp — gate do leitor de cartao SD (imagem raw + FAT12/16/32).
//
// Tier A (sempre roda, sem asset externo): constroi em memoria uma imagem
// FAT32 PARTICIONADA no mesmo layout que tools/make_evil_sd.py do projeto
// zeebo-61u.key-crack produz — MBR com 0x55AA, particao tipo 0x0C em LBA 32,
// VBR FAT32 com fatSz16=0/rootEntCnt=0, LFN com checksum correto, nome longo
// de 200 chars — e exercita:
//   * montagem pela MBR, classificacao FAT32, leitura byte-exata;
//   * montagem de LFN de 200 chars (o formato hostil do 61u.key-crack);
//   * falha fechada: caminho com '..', arquivo ausente, VBR apagado, BPB
//     contraditorio, checksum LFN corrompido, corrente com ciclo;
//   * reconhecimento do prefixo fs:/card0/ vs fs:/mcp/ vs fs:/mmc4/.
//
// Controles mutacionais: o Makefile recompila este mesmo arquivo com
// -DZEEBO_SD_MUTANT_* (definicoes no zeebo_sdcard.h). Cada mutante TEM que
// ficar vermelho E pelo motivo certo — da' a tag [RED:<tag>] esperada.
//
// Tier B (--evil=<path>): roda contra a imagem real congelada do projeto
// 61u.key-crack (data/evil_sd_v1.zip -> /tmp/evil.raw). Sem a imagem = 77.

#include <algorithm>
#include <array>
#include <cctype>
#include <cstdint>
#include <cstdio>
#include <fstream>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "zeebo_sdcard.h"

static int g_red = 0;

static void ck(bool ok, const char* tag, const std::string& what) {
    if (ok) {
        std::printf("  ok    [%s] %s\n", tag, what.c_str());
    } else {
        std::printf("  RED   [RED:%s] %s\n", tag, what.c_str());
        ++g_red;
    }
}

namespace {

constexpr uint32_t SECTOR        = 512;
constexpr uint32_t PART_START    = 32;
constexpr uint32_t SPC           = 1;
constexpr uint32_t RESERVED      = 32;
constexpr uint32_t NUM_FATS      = 2;
constexpr uint32_t PART_SECTORS  = 70000;  // -> 68890 clusters (>= 65525: FAT32 estrito)
constexpr uint32_t ROOT_CLUSTERS = 128;
constexpr uint32_t DIR_CLUSTERS  = 32;
constexpr size_t   LONG_LEN      = 200;

uint8_t lfn_checksum(const uint8_t* a11) {
    uint8_t s = 0;
    for (int i = 0; i < 11; ++i)
        s = static_cast<uint8_t>(((s & 1u) << 7) + (s >> 1) + a11[i]);
    return s;
}

std::string alnum_up(const std::string& s) {
    std::string o;
    for (char c : s) {
        o.push_back(std::isalnum(static_cast<unsigned char>(c))
                        ? static_cast<char>(std::toupper(static_cast<unsigned char>(c)))
                        : '_');
    }
    return o;
}

// Alias 8.3 no MESMO formato do make_evil_sd.py (base[:6]~N.EXT).
std::array<uint8_t, 11> alias_for(const std::string& longname, unsigned counter) {
    const size_t dot = longname.rfind('.');
    const std::string base = (dot == std::string::npos) ? longname : longname.substr(0, dot);
    const std::string ext  = (dot == std::string::npos) ? std::string() : longname.substr(dot + 1);
    std::string stem = alnum_up(base).substr(0, 6) + "~" + std::to_string(counter);
    stem = stem.substr(0, 8);
    while (stem.size() < 8) stem += ' ';
    std::string e = alnum_up(ext).substr(0, 3);
    while (e.size() < 3) e += ' ';
    std::array<uint8_t, 11> out{};
    for (size_t i = 0; i < 8; ++i) out[i] = static_cast<uint8_t>(stem[i]);
    for (size_t i = 0; i < 3; ++i) out[8 + i] = static_cast<uint8_t>(e[i]);
    return out;
}

std::vector<std::array<uint8_t, 32>> lfn_entries(const std::string& name,
                                                 const std::array<uint8_t, 11>& alias) {
    std::vector<uint16_t> units;
    for (char c : name) units.push_back(static_cast<uint8_t>(c));
    units.push_back(0x0000);
    const int n = static_cast<int>((units.size() + 12) / 13);
    while (static_cast<int>(units.size()) < n * 13) units.push_back(0xFFFF);
    const uint8_t chk = lfn_checksum(alias.data());
    const int offs[13] = {1, 3, 5, 7, 9, 14, 16, 18, 20, 22, 24, 28, 30};
    std::vector<std::array<uint8_t, 32>> out;
    for (int i = n - 1; i >= 0; --i) {
        std::array<uint8_t, 32> e{};
        e[0] = static_cast<uint8_t>((i + 1) | (i == n - 1 ? 0x40 : 0));
        e[11] = 0x0F;
        e[13] = chk;
        for (int k = 0; k < 13; ++k) {
            const uint16_t u = units[static_cast<size_t>(i) * 13 + k];
            e[offs[k]]     = static_cast<uint8_t>(u & 0xFF);
            e[offs[k] + 1] = static_cast<uint8_t>(u >> 8);
        }
        out.push_back(e);
    }
    return out;
}

std::array<uint8_t, 32> short_entry(const std::array<uint8_t, 11>& a11, uint8_t attr,
                                    uint32_t cluster, uint32_t size) {
    std::array<uint8_t, 32> e{};
    for (int i = 0; i < 11; ++i) e[static_cast<size_t>(i)] = a11[static_cast<size_t>(i)];
    e[11] = attr;
    e[20] = static_cast<uint8_t>(cluster >> 16);
    e[21] = static_cast<uint8_t>(cluster >> 24);
    e[26] = static_cast<uint8_t>(cluster);
    e[27] = static_cast<uint8_t>(cluster >> 8);
    for (int i = 0; i < 4; ++i) e[28 + i] = static_cast<uint8_t>(size >> (8 * i));
    return e;
}

void put16(uint8_t* p, uint16_t v) { p[0] = uint8_t(v); p[1] = uint8_t(v >> 8); }
void put32(uint8_t* p, uint32_t v) {
    p[0] = uint8_t(v); p[1] = uint8_t(v >> 8); p[2] = uint8_t(v >> 16); p[3] = uint8_t(v >> 24);
}

struct DirBuf {
    uint32_t first = 0;
    uint32_t cap = 0;
    std::vector<uint8_t> bytes;
};

// Construtor da imagem Tier A. Mesmo esqueleto do make_evil_sd.py.
class Builder {
public:
    Builder() {
        uint32_t fat = 256;
        for (int i = 0; i < 4; ++i) {
            const uint32_t clusters = PART_SECTORS - RESERVED - NUM_FATS * fat;
            fat = static_cast<uint32_t>(((static_cast<uint64_t>(clusters) + 2) * 4 + SECTOR - 1) /
                                        SECTOR);
        }
        fat_sectors_ = fat;
        clusters_ = PART_SECTORS - RESERVED - NUM_FATS * fat;
        data_lba_ = static_cast<uint64_t>(PART_START) + RESERVED + NUM_FATS * fat;
        img_.assign(static_cast<size_t>(PART_START + PART_SECTORS) * SECTOR, 0);
        fat_.assign(static_cast<size_t>(clusters_) + 2, 0u);
        fat_[0] = 0x0FFFFFF8;
        fat_[1] = 0x0FFFFFFF;
        DirBuf root;
        root.first = 2;
        root.cap = ROOT_CLUSTERS;
        for (uint32_t i = 0; i < ROOT_CLUSTERS; ++i) {
            const uint32_t c = 2 + i;
            fat_[c] = (i + 1 < ROOT_CLUSTERS) ? c + 1 : 0x0FFFFFFF;
        }
        next_free_ = 2 + ROOT_CLUSTERS;
        dirs_.push_back(std::move(root));
    }

    size_t root() const { return 0; }
    bool overflowed() const { return overflow_; }
    uint64_t root_off() const { return data_lba_ * SECTOR; }
    uint32_t cluster_count() const { return clusters_; }
    uint32_t cycle_cluster() const { return cycle_first_; }
    uint64_t cycle_entry_off() const { return cycle_entry_off_; }

    size_t add_dir(size_t parent, const std::string& name) {
        DirBuf d;
        d.first = alloc(DIR_CLUSTERS);
        d.cap = DIR_CLUSTERS;
        const uint32_t dotdot = dirs_[parent].first;
        dirs_.push_back(std::move(d));
        const size_t idx = dirs_.size() - 1;
        std::array<uint8_t, 11> a_dot{};
        a_dot.fill(' ');
        a_dot[0] = '.';
        append_raw(dirs_[idx], short_entry(a_dot, 0x10, dirs_[idx].first, 0));
        std::array<uint8_t, 11> a_dd{};
        a_dd.fill(' ');
        a_dd[0] = '.';
        a_dd[1] = '.';
        append_raw(dirs_[idx], short_entry(a_dd, 0x10, dotdot, 0));
        append_entry(dirs_[parent], name, 0x10, dirs_[idx].first, 0);
        return idx;
    }

    void add_file(size_t parent, const std::string& name, const std::vector<uint8_t>& data,
                  uint32_t declared = 0xFFFFFFFFu) {
        uint32_t cl = 0;
        if (!data.empty()) {
            const uint32_t n =
                static_cast<uint32_t>((data.size() + SPC * SECTOR - 1) / (SPC * SECTOR));
            cl = alloc(n);
            write_chain(cl, data);
            if (name == "cycle.bin") cycle_first_ = cl;
        }
        const uint32_t sz = (declared == 0xFFFFFFFFu) ? static_cast<uint32_t>(data.size()) : declared;
        append_entry(dirs_[parent], name, 0x20, cl, sz);
        if (name == "cycle.bin") cycle_entry_off_ = last_short_off_;
    }

    void add_volume_label(const std::string& label11) {
        std::array<uint8_t, 11> a{};
        for (size_t i = 0; i < 11 && i < label11.size(); ++i) a[i] = uint8_t(label11[i]);
        append_raw(dirs_[root()], short_entry(a, 0x08, 0, 0));
    }

    std::vector<uint8_t> finish() {
        for (DirBuf& d : dirs_) write_chain(d.first, d.bytes);
        const uint64_t fat_off = static_cast<uint64_t>(PART_START + RESERVED) * SECTOR;
        for (size_t i = 0; i < fat_.size(); ++i) put32(img_.data() + fat_off + i * 4, fat_[i]);
        write_vbr(img_.data() + static_cast<size_t>(PART_START) * SECTOR);
        write_vbr(img_.data() + static_cast<size_t>(PART_START + 6) * SECTOR);  // backup
        uint8_t* m = img_.data();
        m[446 + 4] = 0x0C;
        put32(m + 446 + 8, PART_START);
        put32(m + 446 + 12, PART_SECTORS);
        m[510] = 0x55;
        m[511] = 0xAA;
        return img_;
    }

private:
    void write_vbr(uint8_t* bs) {
        std::memset(bs, 0, SECTOR);
        bs[0] = 0xEB; bs[1] = 0x58; bs[2] = 0x90;
        std::memcpy(bs + 3, "ZEEBOEIL", 8);
        put16(bs + 11, static_cast<uint16_t>(SECTOR));
        bs[13] = static_cast<uint8_t>(SPC);
        put16(bs + 14, static_cast<uint16_t>(RESERVED));
        bs[16] = static_cast<uint8_t>(NUM_FATS);
        put16(bs + 17, 0);   // rootEntCnt = 0 (FAT32)
        put16(bs + 19, 0);   // totSec16 = 0
        bs[21] = 0xF8;
        put16(bs + 22, 0);   // fatSz16 = 0 (FAT32)
        put16(bs + 24, 63);
        put16(bs + 26, 255);
        put32(bs + 28, 0);   // volSec32
        put32(bs + 32, PART_SECTORS);
        put32(bs + 36, fat_sectors_);
        put32(bs + 44, 2);   // rootCluster
        put16(bs + 48, 1);   // fsInfo
        put16(bs + 50, 6);   // backup boot
        bs[64] = 0x80;
        bs[66] = 0x29;
        put32(bs + 67, 0x6BEEF00D);
        std::memcpy(bs + 71, "ZEEBOEVIL  ", 11);
        std::memcpy(bs + 82, "FAT32   ", 8);
        bs[510] = 0x55;
        bs[511] = 0xAA;
    }

    uint64_t lba(uint32_t c) const { return data_lba_ + (static_cast<uint64_t>(c) - 2) * SPC; }

    uint32_t alloc(uint32_t n) {
        const uint32_t start = next_free_;
        if (static_cast<uint64_t>(next_free_) + n >= static_cast<uint64_t>(clusters_) + 2) {
            overflow_ = true;
            return start;
        }
        for (uint32_t i = 0; i < n; ++i) {
            const uint32_t c = next_free_ + i;
            fat_[c] = (i + 1 < n) ? c + 1 : 0x0FFFFFFF;
        }
        next_free_ += n;
        return start;
    }

    void write_chain(uint32_t first, const std::vector<uint8_t>& data) {
        if (data.empty()) return;
        uint32_t c = first;
        size_t off = 0;
        while (off < data.size()) {
            const size_t n = std::min(static_cast<size_t>(SPC) * SECTOR, data.size() - off);
            std::memcpy(img_.data() + static_cast<size_t>(lba(c) * SECTOR), data.data() + off, n);
            off += n;
            const uint32_t nxt = fat_[c];
            if (nxt >= 0x0FFFFFF8) break;
            c = nxt;
        }
    }

    void append_raw(DirBuf& d, const std::array<uint8_t, 32>& e) {
        d.bytes.insert(d.bytes.end(), e.begin(), e.end());
        if (d.bytes.size() > static_cast<size_t>(d.cap) * SPC * SECTOR) overflow_ = true;
    }

    void append_entry(DirBuf& dir, const std::string& name, uint8_t attr, uint32_t cluster,
                      uint32_t size) {
        const auto alias = alias_for(name, counter_++);
        for (const auto& e : lfn_entries(name, alias)) append_raw(dir, e);
        last_short_off_ = lba(dir.first) * SECTOR + dir.bytes.size();
        append_raw(dir, short_entry(alias, attr, cluster, size));
    }

    std::vector<uint8_t> img_;
    std::vector<uint32_t> fat_;
    std::vector<DirBuf> dirs_;
    uint64_t data_lba_ = 0;
    uint32_t fat_sectors_ = 0;
    uint32_t clusters_ = 0;
    uint32_t next_free_ = 3;
    uint32_t counter_ = 1;
    uint32_t cycle_first_ = 0;
    uint64_t last_short_off_ = 0;
    uint64_t cycle_entry_off_ = 0;
    bool overflow_ = false;
};

// --- corrupcoes dirigidas (imagem boa -> imagem hostil) ---------------------

void corrupt_vbr_signature(std::vector<uint8_t>& img) {
    const size_t o = static_cast<size_t>(PART_START) * SECTOR + 510;
    img[o] = 0;
    img[o + 1] = 0;
}

void corrupt_bpb_contradiction(std::vector<uint8_t>& img) {
    // fatSz16 != 0 numa classificacao FAT32: o BPB se contradiz.
    put16(img.data() + static_cast<size_t>(PART_START) * SECTOR + 22, 1);
}

void corrupt_first_root_lfn_checksum(std::vector<uint8_t>& img, uint64_t root_off) {
    // Varre so a raiz (o FAT tambem tem bytes que "parecem" 0x0F/0x40).
    for (size_t i = 0; i + 32 <= static_cast<size_t>(ROOT_CLUSTERS) * SECTOR; i += 32) {
        uint8_t* e = img.data() + static_cast<size_t>(root_off) + i;
        if (e[11] == 0x0F && (e[0] & 0x40) != 0) {
            e[13] ^= 0xFF;
            return;
        }
    }
}

void corrupt_make_cycle(std::vector<uint8_t>& img, uint64_t entry_off, uint32_t first) {
    // 1) cadeia de 2 clusters em ciclo: a -> b -> a.
    const uint64_t fat_off = static_cast<uint64_t>(PART_START + RESERVED) * SECTOR;
    put32(img.data() + fat_off + static_cast<uint64_t>(first) * 4, first + 1);
    put32(img.data() + fat_off + static_cast<uint64_t>(first + 1) * 4, first);
    // 2) FileSize declara 60 MiB (< teto de 64 MiB) para obrigar a percorrer
    //    muito mais do que os 68890 clusters existentes.
    put32(img.data() + entry_off + 28, 60u * 1024u * 1024u);
}

bool contains_name(const std::vector<sd::DirEntry>& v, const std::string& n) {
    for (const auto& e : v)
        if (sd::str_eq_ci(e.name, n)) return true;
    return false;
}

std::vector<uint8_t> zeros(size_t n) { return std::vector<uint8_t>(n, 0); }

}  // namespace

// ---------------------------------------------------------------------------
// Tier A
// ---------------------------------------------------------------------------

// Conteudo do `mcp/61u.key` DECOY plantado dentro do cartao. Deliberadamente
// diferente de qualquer chave real, para que servi-lo pelo caminho errado seja
// detectavel por conteudo e nao so por presenca.
static const std::string kDecoyKey = "SDDECOY00\n";

// A mesma imagem de referencia que o gate monta em memoria e que o gate do
// seam (test_sdcard_seam) recebe por ZEEBO_SDIMG — construida uma vez so.
struct TierAImage {
    std::vector<uint8_t> bytes;
    bool overflow = false;
    uint64_t root_off = 0;
    uint64_t cycle_entry_off = 0;
    uint32_t cycle_cluster = 0;
};

static TierAImage build_tier_a_image() {
    const std::string LONG200(LONG_LEN, 'A');
    Builder b;
    b.add_volume_label("ZEEBOEVIL  ");
    b.add_file(b.root(), "61u.key", std::vector<uint8_t>(14, 'A'));
    const size_t mif = b.add_dir(b.root(), "mif");
    b.add_file(mif, "GOOD.mif", zeros(64));
    b.add_file(mif, LONG200 + ".mif", zeros(64));
    const size_t mod = b.add_dir(b.root(), "mod");
    const size_t goodapp = b.add_dir(mod, "GOODAPP");
    b.add_file(goodapp, "GOOD.mod", zeros(64));
    const size_t evilapp = b.add_dir(mod, LONG200);
    b.add_file(evilapp, LONG200 + ".mod", zeros(64));
    const size_t lz = b.add_dir(b.root(), "longcheerzeebo");
    b.add_file(lz, "autocopysdcardinfotoenand.dat", {});
    b.add_dir(b.root(), LONG200);
    b.add_file(b.root(), LONG200 + ".txt", zeros(64));
    b.add_file(b.root(), "cycle.bin", std::vector<uint8_t>(1024, 0x5A));
    // DECOY: `mcp/61u.key` dentro do proprio CARTAO. Existe para tornar o
    // controle negativo do seam REAL: sem um `mcp/` no SD, recusar `fs:/mcp/`
    // seria vacuamente verdadeiro. Se algum dia o seam cruzar as montagens,
    // este arquivo aparece pelo caminho errado e o gate reprova.
    const size_t decoy = b.add_dir(b.root(), "mcp");
    b.add_file(decoy, "61u.key", std::vector<uint8_t>(kDecoyKey.begin(), kDecoyKey.end()));
    TierAImage out;
    out.overflow = b.overflowed();
    out.root_off = b.root_off();
    out.cycle_entry_off = b.cycle_entry_off();
    out.cycle_cluster = b.cycle_cluster();
    out.bytes = b.finish();
    return out;
}

static int write_image(const char* path) {
    const TierAImage built = build_tier_a_image();
    const std::vector<uint8_t>& img = built.bytes;
    if (built.overflow) {
        std::fprintf(stderr, "[test-sdcard] build estourou as cadeias alocadas\n");
        return 1;
    }
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    if (!out) {
        std::fprintf(stderr, "[test-sdcard] nao conseguiu criar %s\n", path);
        return 1;
    }
    out.write(reinterpret_cast<const char*>(img.data()),
              static_cast<std::streamsize>(img.size()));
    if (!out) {
        std::fprintf(stderr, "[test-sdcard] falhou ao gravar %s\n", path);
        return 1;
    }
    std::printf("[test-sdcard] imagem de referencia gravada em %s (%zu bytes)\n",
                path, img.size());
    return 0;
}

static int run_suite() {
    const std::string LONG200(LONG_LEN, 'A');
    const std::vector<uint8_t> key14(14, 'A');
    const TierAImage built = build_tier_a_image();
    const std::vector<uint8_t>& base = built.bytes;
    ck(!built.overflow, "md-build", "diretorios couberam nas cadeias alocadas");

    sd::SdImage img;
    ck(img.open_memory(base), "md-image", "abre o sector dump em memoria");
    ck(img.size() == static_cast<uint64_t>(PART_START + PART_SECTORS) * SECTOR, "md-image",
       "tamanho da imagem bate com MBR + particao");

    const sd::Partition p0 = img.partition(0);
    ck(img.has_mbr() && p0.valid && p0.lba_start == PART_START && p0.type == 0x0C, "md-mbr",
       "MBR valido: particao 0 tipo 0x0C em LBA 32");

    sd::FatVolume vol;
    const bool mounted = vol.mount_auto(img);
    ck(mounted, "md-mount", std::string("monta o volume pela MBR (") +
                               (mounted ? "ok" : "erro: " + vol.error()) + ")");
    if (!mounted) return 1;

    ck(vol.fat_type() == 32, "md-mount",
       "classificado como FAT32 por contagem de clusters (" +
           std::to_string(vol.cluster_count()) + ")");
    ck(vol.label() == "ZEEBOEVIL", "md-mount", "rotulo do volume lido do BPB");

    const std::vector<sd::DirEntry> root_ents = vol.list("/");
    ck(!contains_name(root_ents, "ZEEBOEVIL"), "md-list",
       "rotulo de volume NAO aparece como arquivo");
    ck(contains_name(root_ents, "61u.key") && contains_name(root_ents, "mif") &&
           contains_name(root_ents, "mod") && contains_name(root_ents, "longcheerzeebo") &&
           contains_name(root_ents, LONG200), "md-list",
       "raiz lista 61u.key / mif / mod / longcheerzeebo e o diretorio de 200 chars");

    bool lfn_long_ok = false, lfn_key_ok = false;
    for (const auto& e : root_ents) {
        if (e.name == LONG200 && e.from_lfn && e.lfn_checksum_ok && e.is_dir) lfn_long_ok = true;
        if (sd::str_eq_ci(e.name, "61u.key") && e.from_lfn && e.lfn_checksum_ok && !e.is_dir &&
            e.size == 14)
            lfn_key_ok = true;
    }
    ck(lfn_long_ok, "md-lfn-name", "LFN de 200 chars decodificado com checksum conferido");
    ck(lfn_key_ok, "md-lfn-name", "LFN de 61u.key decodificado (minusculas preservadas)");

    std::vector<uint8_t> got;
    bool key_ok = vol.read_file("/61u.key", &got) && got == key14;
    ck(key_ok, "md-file-bytes", "fs:/card0/61u.key lido byte-exato (14 x 'A')");
    key_ok = vol.read_file("/61U.KEY", &got) && got == key14;
    ck(key_ok, "md-file-bytes", "mesmo arquivo com caixa diferente (FAT e' case-insensitive)");

    ck(vol.read_file("/mif/GOOD.mif", &got) && got == zeros(64), "md-nested",
       "/mif/GOOD.mif = 64 zeros");
    ck(vol.read_file("/mif/" + LONG200 + ".mif", &got) && got == zeros(64), "md-nested",
       "/mif/<200 chars>.mif = 64 zeros");
    ck(vol.read_file("/mod/GOODAPP/GOOD.mod", &got) && got == zeros(64), "md-nested",
       "/mod/GOODAPP/GOOD.mod = 64 zeros");
    ck(vol.read_file("/mod/" + LONG200 + "/" + LONG200 + ".mod", &got) && got == zeros(64),
       "md-nested", "/mod/<200>/<200>.mod = 64 zeros");
    ck(vol.read_file("/" + LONG200 + ".txt", &got) && got == zeros(64), "md-nested",
       "/<200 chars>.txt = 64 zeros");
    sd::DirEntry st;
    ck(vol.stat("/longcheerzeebo/autocopysdcardinfotoenand.dat", &st) && !st.is_dir && st.size == 0,
       "md-nested", "o gatilho autocopysdcardinfotoenand.dat existe e e' vazio");

    // --- prefixo fs:/card0/ ------------------------------------------------
    ck(sd::is_card0_path("fs:/card0/61u.key"), "md-card0", "fs:/card0/... reconhecido");
    ck(sd::is_card0_path("fs:\\card0\\mif\\a.mif"), "md-card0", "fs:\\card0\\... reconhecido");
    ck(sd::is_card0_path("card0"), "md-card0", "'card0' sozinho reconhecido");
    ck(!sd::is_card0_path("fs:/mcp/61u.key"), "md-card0", "fs:/mcp/ NAO e' card0 (e' NAND)");
    ck(!sd::is_card0_path("fs:/mmc4/x"), "md-card0", "fs:/mmc4/ NAO e' card0 (e' eNAND)");
    ck(!sd::is_card0_path("/mif/a.mif"), "md-card0", "/mif/ sem card0 NAO e' card0");
    ck(sd::strip_card0_prefix("fs:/card0/61u.key") == "/61u.key", "md-card0",
       "strip de fs:/card0/61u.key -> /61u.key");
    ck(sd::strip_card0_prefix("fs:\\card0\\mif\\a.mif") == "/mif/a.mif", "md-card0",
       "strip com barras invertidas -> /mif/a.mif");
    ck(sd::strip_card0_prefix("card0") == "/", "md-card0", "strip de 'card0' -> raiz");

    // As DUAS raizes do seam: `card0` (SD) e `mcp` (NAND). Classificar e' o
    // ponto unico de decisao de armazenamento, entao e' aqui que um cruzamento de
    // sandbox seria introduzido — e o gate abaixo cobre a passagem e a separacao.
    ck(sd::classify_mount("fs:/card0/61u.key") == sd::Mount::kSdCard, "md-mount2",
       "fs:/card0/ classificado como SD");
    ck(sd::classify_mount("fs:/mcp/61u.key") == sd::Mount::kNand, "md-mount2",
       "fs:/mcp/ classificado como NAND");
    ck(sd::classify_mount("fs:/mmc4/x") == sd::Mount::kNone, "md-mount2",
       "fs:/mmc4/ NAO e' nenhuma das duas montagens");
    ck(!sd::is_card0_path("fs:/mcp/61u.key"), "md-mount2",
       "fs:/mcp/ NAO passa em is_card0_path");
    ck(!sd::is_mcp_path("fs:/card0/61u.key"), "md-mount2",
       "fs:/card0/ NAO passa em is_mcp_path");
    ck(sd::strip_mount_prefix("fs:/mcp/61u.key") == "/61u.key", "md-mount2",
       "strip de fs:/mcp/ -> /61u.key");
    ck(sd::strip_mount_prefix("fs:/card0/mcp/61u.key") == "/mcp/61u.key", "md-mount2",
       "strip de fs:/card0/mcp/ -> /mcp/61u.key (a 'mcp' interna continua nome)");

    // O DECOY precisa existir DENTRO do cartao. E' o que torna recusar
    // `fs:/mcp/` um controle REAL no gate do seam: sem um `mcp/` no SD, a
    // recusa seria um verdadeiro vacuamente verdadeiro.
    {
        sd::DirEntry de;
        const bool present = vol.stat("/mcp/61u.key", &de) && !de.is_dir;
        ck(present, "md-mount2", "decoy mcp/61u.key existe DENTRO da imagem do SD");
        std::string got;
        const bool content = vol.read_file("/mcp/61u.key", &got) && got == kDecoyKey;
        ck(content, "md-mount2",
           "decoy tem conteudo controlado (" + std::to_string(kDecoyKey.size()) + " bytes)");
    }

    // --- falha fechada -----------------------------------------------------
    std::vector<uint8_t> out;
    ck(!vol.read_file("/../etc/passwd", &out), "md-fc-dots", "caminho com '..' e' recusado");
    ck(!vol.read_file("/nao_existe.txt", &out), "md-fc-missing", "arquivo ausente devolve false");
    ck(vol.list("/nao_existe").empty(), "md-fc-missing", "listar diretorio ausente devolve vazio");
    ck(!vol.read_file("/mif", &out), "md-fc-isdir", "ler um diretorio como arquivo devolve false");
    ck(vol.list("/mif/GOOD.mif").empty(), "md-fc-isdir", "listar um arquivo como diretorio e' vazio");

    {
        std::vector<uint8_t> bad = base;
        corrupt_vbr_signature(bad);
        sd::SdImage i2;
        sd::FatVolume v2;
        const bool m = i2.open_memory(bad) && v2.mount_auto(i2);
        ck(!m, "md-fc-vbr", "VBR sem 0x55AA nao monta");
    }
    {
        std::vector<uint8_t> bad = base;
        corrupt_bpb_contradiction(bad);
        sd::SdImage i2;
        sd::FatVolume v2;
        const bool m = i2.open_memory(bad) && v2.mount_auto(i2);
        ck(!m, "md-fc-bpb", "BPB contraditorio (fatSz16!=0 em FAT32) nao monta");
    }
    {
        std::vector<uint8_t> bad = base;
        corrupt_first_root_lfn_checksum(bad, built.root_off);
        sd::SdImage i2;
        sd::FatVolume v2;
        bool ok = i2.open_memory(bad) && v2.mount_auto(i2);
        std::vector<sd::DirEntry> ents;
        if (ok) ents = v2.list("/");
        ck(ok && !contains_name(ents, "61u.key"), "md-fc-lfn-checksum",
           "checksum LFN corrompido -> volta para o 8.3, nao aceita o nome longo");
    }
    {
        std::vector<uint8_t> bad = base;
        corrupt_make_cycle(bad, built.cycle_entry_off, built.cycle_cluster);
        sd::SdImage i2;
        sd::FatVolume v2;
        bool ok = i2.open_memory(bad) && v2.mount_auto(i2);
        std::vector<uint8_t> data;
        const bool read_ok = ok && v2.read_file("/cycle.bin", &data);
        ck(!read_ok, "md-fc-cycle",
           "cadeia em ciclo com FileSize de 60 MiB: cortada no teto de clusters");
    }
    {
        // Imagem truncada: so' a regiao do MBR. A particao extrapola -> nao monta.
        std::vector<uint8_t> cut(base.begin(),
                                 base.begin() + static_cast<long>(PART_START) * SECTOR);
        sd::SdImage i2;
        sd::FatVolume v2;
        const bool m = i2.open_memory(cut) && v2.mount_auto(i2);
        ck(!m, "md-fc-truncated", "imagem menor que a particao declarada nao monta");
    }
    {
        std::vector<uint8_t> odd = base;
        odd.pop_back();  // nao multiplo de 512
        sd::SdImage i2;
        ck(!i2.open_memory(odd), "md-fc-truncated",
           "tamanho nao multiplo de 512 e' recusado na abertura");
    }

    return g_red == 0 ? 0 : 1;
}

// ---------------------------------------------------------------------------
// Tier B — imagem hostil real do projeto zeebo-61u.key-crack
// ---------------------------------------------------------------------------

static int run_evil(const char* path) {
    sd::SdImage img;
    if (!img.open_file(path)) {
        std::printf("SKIP (exit 77): imagem do cartao ausente/ilegivel: %s\n  %s\n", path,
                    img.error().c_str());
        return 77;
    }
    sd::FatVolume vol;
    if (!vol.mount_auto(img)) {
        ck(false, "ev-mount", "montagem da imagem hostil: " + vol.error());
        return 1;
    }
    ck(vol.fat_type() == 32, "ev-mount", "FAT32 (" + std::to_string(vol.cluster_count()) +
                                             " clusters, label='" + vol.label() + "')");

    const auto root = vol.list("/");
    ck(contains_name(root, "61u.key"), "ev-root", "raiz tem 61u.key");
    ck(contains_name(root, "mif") && contains_name(root, "mod") &&
           contains_name(root, "longcheerzeebo"),
       "ev-root", "raiz tem mif / mod / longcheerzeebo");

    size_t long_root = 0;
    bool names_sane = true;
    for (const auto& e : root) {
        if (e.name.empty() || e.name.size() > 255) names_sane = false;
        if (e.name.size() >= LONG_LEN) ++long_root;
    }
    ck(names_sane, "ev-lfn", "todos os nomes da raiz com 1..255 chars");
    ck(long_root >= 2, "ev-lfn",
       "raiz expoe " + std::to_string(long_root) + " entradas de >= 200 chars");

    std::vector<uint8_t> got;
    ck(vol.read_file("/61u.key", &got) &&
           got == std::vector<uint8_t>(14, 'A'),
       "ev-key", "fs:/card0/61u.key = 14 x 'A' (o negativo de controle do 61u.key-crack)");
    ck(vol.read_file("/mif/GOOD.mif", &got) && got == zeros(64), "ev-good",
       "/mif/GOOD.mif = 64 zeros (controle positivo)");
    ck(vol.read_file("/mod/GOODAPP/GOOD.mod", &got) && got == zeros(64), "ev-good",
       "/mod/GOODAPP/GOOD.mod = 64 zeros (controle positivo)");
    ck(vol.read_file("/longcheerzeebo/autocopysdcardinfotoenand.dat", &got) && got.empty(),
       "ev-trigger", "gatilho autocopysdcardinfotoenand.dat existe e e' vazio");

    auto long_of = [](const std::vector<sd::DirEntry>& v, const std::string& suffix) -> std::string {
        for (const auto& e : v)
            if (e.name.size() >= LONG_LEN && e.name.size() >= suffix.size() &&
                e.name.compare(e.name.size() - suffix.size(), suffix.size(), suffix) == 0)
                return e.name;
        return std::string();
    };
    const std::string mif_long = long_of(vol.list("/mif"), ".mif");
    ck(!mif_long.empty() && vol.read_file("/mif/" + mif_long, &got) && got == zeros(64), "ev-long",
       "/mif/<200 chars>.mif lido byte-exato");
    const std::string mod_parent = long_of(vol.list("/mod"), "");
    ck(!mod_parent.empty() && !vol.list("/mod/" + mod_parent).empty(), "ev-long",
       "/mod/<200 chars>/ e' listavel");
    const std::string mod_long = long_of(vol.list("/mod/" + mod_parent), ".mod");
    ck(!mod_long.empty() &&
           vol.read_file("/mod/" + mod_parent + "/" + mod_long, &got) && got == zeros(64),
       "ev-long", "/mod/<200>/<200>.mod lido byte-exato");
    const std::string txt_long = long_of(root, ".txt");
    ck(!txt_long.empty() && vol.read_file("/" + txt_long, &got) && got == zeros(64), "ev-long",
       "/<200 chars>.txt lido byte-exato");

    if (g_red == 0) {
        std::printf("[test-sdcard-evil] PASS — imagem hostil montada e lida sem UB.\n");
        return 0;
    }
    std::printf("[test-sdcard-evil] FAIL (%d RED)\n", g_red);
    return 1;
}

int main(int argc, char** argv) {
    if (argc >= 2 && std::strncmp(argv[1], "--evil=", 7) == 0) return run_evil(argv[1] + 7);
    if (argc >= 2 && std::strncmp(argv[1], "--write-img=", 12) == 0)
        return write_image(argv[1] + 12);
    if (argc >= 2) {
        std::printf("uso: %s  |  %s --evil=/caminho/para/evil.raw"
                    "  |  %s --write-img=/caminho/saida.img\n",
                    argv[0], argv[0], argv[0]);
        return 2;
    }
    const int rc = run_suite();
    if (rc == 0) {
        std::printf("[test-sdcard] PASS — FAT32/MBR/LFN montados, falha fechada verificada.\n");
    } else {
        std::printf("[test-sdcard] FAIL (%d RED)\n", g_red);
    }
    return rc;
}
