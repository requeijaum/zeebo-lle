#pragma once
// zeebo_apps_romfs.h — Scanner estrutural do ConstFile ROMFS, tabelas de classes
// BREW e AEEHelperFuncs embutidos em 0:APPS (nand/1.1.2_APPS.bin).
//
// Fatos provados por leitura binária direta de 1.1.2_APPS.bin (sem cópia de código
// de terceiros):
//   1. O diretório mestre de ConstFiles (ROMFS estático do BREW) reside em
//      VA 0x11424b9c..0x11424ea0 (179 entradas). Cada slot aponta para um
//      descritor de 24 bytes:
//        +0x00: path_va   (ex.: "fs:/mod/forms/forms.mod", "fs:/mif/widgets.mif")
//        +0x04: reserved  (0)
//        +0x08: payload_size (bytes do MIF/BAR ou do .mod sem o prefixo de 8B)
//        +0x0c: prefix_size  (8 para .mod XIP com [base-8]=0x10000,[base-4]=0x10a7440c; 0 p/ dados)
//        +0x10: total_size   (payload_size + prefix_size)
//        +0x14: data_va      (início dos bytes em 0:APPS; para .mod XIP, entry ARM = data_va + 8)
//   2. Todos os 24 módulos XIP embutidos em 0:APPS (forms.mod, widgets.mod,
//      isql.mod, qcsans_ttf.mod, icontrols.mod, imenu.mod, framewidget.mod, etc.)
//      usam a tabela nativa de 200 ponteiros AEEHelperFuncs em VA 0x10a7440c:
//        [+0x00] = 0x107c5c4d (memmove)
//        [+0x04] = 0x107c5c55 (memset)
//        [+0x14] = 0x10207529 (strlen)
//        [+0x68] = 0x10d6f945 (MALLOC)
//        [+0x6c] = 0x11155879 (FREE)
//        [+0x9c] = 0x11155861 (DBGPRINTF)
//        [+0xb0] = 0x1130a3ed (GETUPTIMEMS)
//   3. As tabelas estáticas de classes OEM em 0:APPS seguem o layout de 16 bytes
//      {clsid, flags, ptr_a, ctor} (ex.: 0x10c3a018, 0x113db660, 0x10a5fdcc).

#include <cstdint>
#include <cstring>
#include <fstream>
#include <map>
#include <string>
#include <vector>

namespace zeebo::apps {

using u8  = uint8_t;
using u16 = uint16_t;
using u32 = uint32_t;
using u64 = uint64_t;

struct ElfSegment {
    u32 vaddr  = 0;
    u32 offset = 0;
    u32 filesz = 0;
    u32 memsz  = 0;
    u32 flags  = 0;
};

struct ConstFileEntry {
    u32         dir_slot_va = 0;
    u32         desc_va     = 0;
    std::string path;
    u32         payload_size = 0;
    u32         prefix_size  = 0;
    u32         total_size   = 0;
    u32         data_va      = 0;
    // Para módulos XIP (prefix_size == 8): [data_va]=0x10000, [data_va+4]=0x10a7440c,
    // e o entry ARM AEEMod_Load começa em data_va + 8.
    u32         xip_code_va() const { return prefix_size == 8 ? (data_va + 8u) : 0u; }
};

struct StaticClassEntry {
    u32 table_va = 0;
    u32 clsid    = 0;
    u32 flags    = 0;
    u32 ptr_a    = 0;
    u32 ctor_va  = 0;
};

class AppsFirmwareImage {
public:
    static constexpr u32 kConstFileDirStartVa = 0x11424b9cu;
    static constexpr u32 kConstFileDirEndVa   = 0x11424e64u; // NULL terminator @ 0x11424e64 (178 slots)
    static constexpr u32 kAeeHelperFuncsVa    = 0x10a7440cu;

    bool load(const std::string& path) {
        std::ifstream f(path, std::ios::binary);
        if (!f) return false;
        f.seekg(0, std::ios::end);
        const auto sz = f.tellg();
        if (sz <= 52) return false;
        f.seekg(0, std::ios::beg);
        bytes_.resize(static_cast<size_t>(sz));
        if (!f.read(reinterpret_cast<char*>(bytes_.data()), sz)) return false;
        return parse_elf();
    }

    const std::vector<u8>& bytes() const { return bytes_; }
    const std::vector<ElfSegment>& segments() const { return segs_; }

    bool va_to_file_offset(u32 va, size_t len, size_t* out_off) const {
        for (const auto& s : segs_) {
            if (va >= s.vaddr && va < s.vaddr + s.filesz) {
                const u64 rel = static_cast<u64>(va - s.vaddr);
                if (rel + len > s.filesz) return false;
                const size_t fo = static_cast<size_t>(s.offset + rel);
                if (fo + len > bytes_.size()) return false;
                *out_off = fo;
                return true;
            }
        }
        return false;
    }

    bool read_u32(u32 va, u32* out) const {
        size_t fo = 0;
        if (!va_to_file_offset(va, 4, &fo)) return false;
        *out = rd32(bytes_.data() + fo);
        return true;
    }

    bool read_bytes(u32 va, size_t len, std::vector<u8>* out) const {
        size_t fo = 0;
        if (!va_to_file_offset(va, len, &fo)) return false;
        out->assign(bytes_.begin() + static_cast<std::ptrdiff_t>(fo),
                    bytes_.begin() + static_cast<std::ptrdiff_t>(fo + len));
        return true;
    }

    bool read_cstr(u32 va, std::string* out, size_t max_len = 128) const {
        size_t fo = 0;
        if (!va_to_file_offset(va, 1, &fo)) return false;
        out->clear();
        for (size_t i = 0; i < max_len && fo + i < bytes_.size(); ++i) {
            const u8 c = bytes_[fo + i];
            if (c == 0) return true;
            if (c < 0x20 || c > 0x7e) return false;
            out->push_back(static_cast<char>(c));
        }
        return false;
    }

    // Extrai o diretório ConstFile (ROMFS embutido em 0:APPS).
    std::vector<ConstFileEntry> scan_const_files() const {
        std::vector<ConstFileEntry> out;
        for (u32 slot = kConstFileDirStartVa; slot < kConstFileDirEndVa; slot += 4) {
            u32 desc_va = 0;
            if (!read_u32(slot, &desc_va) || desc_va == 0) continue;
            u32 path_va = 0, z0 = 0, sz1 = 0, pfx = 0, tot = 0, data_va = 0;
            if (!read_u32(desc_va + 0x00, &path_va)) continue;
            if (!read_u32(desc_va + 0x04, &z0)) continue;
            if (!read_u32(desc_va + 0x08, &sz1)) continue;
            if (!read_u32(desc_va + 0x0c, &pfx)) continue;
            if (!read_u32(desc_va + 0x10, &tot)) continue;
            if (!read_u32(desc_va + 0x14, &data_va)) continue;
#if ZEEBO_APPS_ROMFS_MUTANT_SWAP_OFFSETS
            std::swap(sz1, pfx);
#endif
            std::string p;
            if (!read_cstr(path_va, &p) || p.rfind("fs:/", 0) != 0) continue;
            if (sz1 + pfx != tot) continue;
            size_t dummy = 0;
            if (!va_to_file_offset(data_va, tot, &dummy)) continue;
            ConstFileEntry e;
            e.dir_slot_va  = slot;
            e.desc_va      = desc_va;
            e.path         = std::move(p);
            e.payload_size = sz1;
            e.prefix_size  = pfx;
            e.total_size   = tot;
            e.data_va      = data_va;
            out.push_back(std::move(e));
        }
        return out;
    }

    // Varre os .mif embutidos no ConstFile ROMFS e mapeia cada ClassID exportado
    // (0x010xxxxx) para o caminho do .mif correspondente (ex.: 0x01028e51 -> fs:/mif/forms.mif).
    std::map<u32, std::string> scan_embedded_mif_classes(const std::vector<ConstFileEntry>& files) const {
        std::map<u32, std::string> cls_to_mif;
        for (const auto& f : files) {
            if (f.path.size() < 4 || f.path.substr(f.path.size() - 4) != ".mif") continue;
            std::vector<u8> md;
            if (!read_bytes(f.data_va, f.payload_size, &md) || md.size() < 32) continue;
            for (size_t k = 0; k + 4 <= md.size(); k += 2) {
                const u32 w = rd32(md.data() + k);
                if (w >= 0x01000000u && w <= 0x010fffffu &&
                    w != 0x01000001u && w != 0x01000100u &&
                    w != 0x01020000u && w != 0x01030000u) {
                    cls_to_mif.emplace(w, f.path);
                }
            }
        }
        return cls_to_mif;
    }

    // Varre as tabelas estáticas de classes OEM em 0:APPS: entradas de 16 bytes
    // {clsid, flags, ptr_a, ctor_va}. Exige corrida de >= min_run entradas válidas.
    std::map<u32, StaticClassEntry> scan_static_class_tables(size_t min_run = 4) const {
        std::map<u32, StaticClassEntry> out;
        for (const auto& seg : segs_) {
            if (seg.filesz < 64 || seg.offset + seg.filesz > bytes_.size()) continue;
            size_t i = 0;
            while (i + 16 * min_run <= seg.filesz) {
                const u8* base = bytes_.data() + seg.offset;
                u32 w0 = rd32(base + i);
                if (w0 >= 0x01000000u && w0 <= 0x010fffffu) {
                    size_t j = i;
                    std::vector<StaticClassEntry> run;
                    while (j + 16 <= seg.filesz) {
                        u32 c  = rd32(base + j + 0);
                        u32 fl = rd32(base + j + 4);
                        u32 a  = rd32(base + j + 8);
                        u32 b  = rd32(base + j + 12);
#if ZEEBO_APPS_ROMFS_MUTANT_SHIFTED_CLASS_TABLE
                        // Reproduz o bug histórico {ctor, clsid, flags, zero}
                        b = rd32(base + j + 0);
                        c = rd32(base + j + 4);
#endif
                        const bool c_ok = (c >= 0x01000000u && c <= 0x010fffffu);
                        const bool a_ok = (a == 0u || (a >= 0x10137000u && a <= 0x15000000u));
                        const bool b_ok = (b >= 0x10137000u && b <= 0x11470000u);
                        if (c_ok && a_ok && b_ok) {
                            run.push_back(StaticClassEntry{
                                seg.vaddr + static_cast<u32>(i), c, fl, a, b});
                            j += 16;
                        } else {
                            break;
                        }
                    }
                    if (run.size() >= min_run) {
                        for (const auto& e : run) out.emplace(e.clsid, e);
                        i = j;
                        continue;
                    }
                }
                i += 4;
            }
        }
        return out;
    }

private:
    std::vector<u8>         bytes_;
    std::vector<ElfSegment> segs_;

    static u16 rd16(const u8* p) {
        return static_cast<u16>(p[0]) | static_cast<u16>(static_cast<u16>(p[1]) << 8);
    }
    static u32 rd32(const u8* p) {
        return static_cast<u32>(p[0]) |
               (static_cast<u32>(p[1]) << 8) |
               (static_cast<u32>(p[2]) << 16) |
               (static_cast<u32>(p[3]) << 24);
    }

    bool parse_elf() {
        segs_.clear();
        if (bytes_.size() < 52 || rd32(bytes_.data()) != 0x464C457Fu) return false;
        const u32 phoff = rd32(bytes_.data() + 28);
        const u16 phent = rd16(bytes_.data() + 42);
        const u16 phnum = rd16(bytes_.data() + 44);
        if (phent < 32) return false;
        for (u16 i = 0; i < phnum; ++i) {
            const size_t o = static_cast<size_t>(phoff) + static_cast<size_t>(i) * phent;
            if (o + 32 > bytes_.size()) return false;
            const u32 ptype = rd32(bytes_.data() + o);
            if (ptype != 1) continue;
            ElfSegment s;
            s.offset = rd32(bytes_.data() + o + 4);
            s.vaddr  = rd32(bytes_.data() + o + 8);
            s.filesz = rd32(bytes_.data() + o + 16);
            s.memsz  = rd32(bytes_.data() + o + 20);
            s.flags  = rd32(bytes_.data() + o + 24);
            if (static_cast<uint64_t>(s.offset) + s.filesz > bytes_.size()) return false;
            segs_.push_back(s);
        }
        return !segs_.empty();
    }
};

} // namespace zeebo::apps
