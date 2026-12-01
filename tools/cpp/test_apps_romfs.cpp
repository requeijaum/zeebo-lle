// test_apps_romfs.cpp — Gate Tier B: valida contra bytes reais de 1.1.2_APPS.bin
// (ou SKIP 77 quando ausente) o diretório ConstFile ROMFS (179 entradas),
// os módulos XIP embutidos (forms.mod, widgets.mod, isql.mod, qcsans_ttf.mod),
// a tabela nativa AEEHelperFuncs @ 0x10a7440c e as tabelas estáticas de classes OEM.
//
// Dois controles mutacionais dedicados (Makefile):
//   - ZEEBO_APPS_ROMFS_MUTANT_SWAP_OFFSETS       -> RED:romfs-xip-mods
//   - ZEEBO_APPS_ROMFS_MUTANT_SHIFTED_CLASS_TABLE -> RED:static-class-table

#include "zeebo_apps_romfs.h"
#include "zeebo_brew_mif.h"
#include <cstdio>
#include <cstdlib>
#include <fstream>

using namespace zeebo::apps;

static int g_fails = 0;

static void check(bool ok, const char* tag, const char* msg) {
    if (!ok) {
        std::printf("RED:%s — %s\n", tag, msg);
        ++g_fails;
    } else {
        std::printf("OK:%s — %s\n", tag, msg);
    }
}

int main(int argc, char** argv) {
    const std::string apps_path = (argc > 1) ? argv[1] : "../../nand/1.1.2_APPS.bin";
    {
        std::ifstream f(apps_path, std::ios::binary);
        if (!f) {
            std::printf("SKIP: %s ausente (exit 77)\n", apps_path.c_str());
            return 77;
        }
    }

    AppsFirmwareImage img;
    if (!img.load(apps_path)) {
        std::printf("RED:apps-elf — falha ao abrir/parsear ELF %s\n", apps_path.c_str());
        return 1;
    }

    // 1. AEEHelperFuncs @ 0x10a7440c
    {
        u32 fn_memmove = 0, fn_memset = 0, fn_malloc = 0, fn_free = 0, fn_dbg = 0, fn_uptime = 0;
        const bool ok_rd =
            img.read_u32(AppsFirmwareImage::kAeeHelperFuncsVa + 0x00, &fn_memmove) &&
            img.read_u32(AppsFirmwareImage::kAeeHelperFuncsVa + 0x04, &fn_memset) &&
            img.read_u32(AppsFirmwareImage::kAeeHelperFuncsVa + 0x68, &fn_malloc) &&
            img.read_u32(AppsFirmwareImage::kAeeHelperFuncsVa + 0x6c, &fn_free) &&
            img.read_u32(AppsFirmwareImage::kAeeHelperFuncsVa + 0x9c, &fn_dbg) &&
            img.read_u32(AppsFirmwareImage::kAeeHelperFuncsVa + 0xb0, &fn_uptime);
        check(ok_rd &&
              fn_memmove == 0x107c5c4du &&
              fn_memset  == 0x107c5c55u &&
              fn_malloc  == 0x10d6f945u &&
              fn_free    == 0x11155879u &&
              fn_dbg     == 0x11155861u &&
              fn_uptime  == 0x1130a3edu,
              "helper-table",
              "AEEHelperFuncs @ 0x10a7440c bate nos slots +0x00/+0x04/+0x68/+0x6c/+0x9c/+0xb0");
    }

    // 2. ConstFile ROMFS: 178 entradas NULL-terminated (@ 0x11424b9c..0x11424e64) e presença dos .mod XIP essenciais à Z-Wheel
    const auto files = img.scan_const_files();
    check(files.size() == 178u, "romfs-count", "ConstFile ROMFS contém exatamente 178 entradas até o terminador NULL @ 0x11424e64");

    auto find_file = [&](const std::string& path) -> const ConstFileEntry* {
        for (const auto& e : files) {
            if (e.path == path) return &e;
        }
        return nullptr;
    };

    struct ExpectedXipMod {
        const char* path;
        u32         expected_code_va;
        u32         expected_payload_sz;
    };
    const ExpectedXipMod kExpectedMods[] = {
        { "fs:/mod/forms/forms.mod",         0x10425ed4u, 0x044f4u },
        { "fs:/mod/widgets/widgets.mod",     0x11339580u, 0x25f44u },
        { "fs:/mod/isql/isql.mod",           0x10fad3c8u, 0x2eb7cu },
        { "fs:/mod/btfe/qcsans_ttf.mod",     0x10bee0e8u, 0x3847cu },
        { "fs:/mod/icontrols/icontrols.mod", 0x109d08c0u, 0x04d44u },
        { "fs:/mod/imenu/imenu.mod",         0x109d560cu, 0x07d78u },
        { "fs:/mod/framewidget/framewidget.mod", 0x106143dcu, 0x01388u },
    };

    bool all_xip_ok = true;
    for (const auto& exp : kExpectedMods) {
        const ConstFileEntry* e = find_file(exp.path);
        if (!e || e->prefix_size != 8u ||
            e->xip_code_va() != exp.expected_code_va ||
            e->payload_size != exp.expected_payload_sz) {
            all_xip_ok = false;
            break;
        }
        // Todo módulo XIP embutido tem prefixo [data_va]=0x10000 e [data_va+4]=0x10a7440c.
        u32 w_lo = 0, w_hi = 0;
        if (!img.read_u32(e->data_va + 0, &w_lo) ||
            !img.read_u32(e->data_va + 4, &w_hi) ||
            w_lo != 0x00010000u ||
            w_hi != AppsFirmwareImage::kAeeHelperFuncsVa) {
            all_xip_ok = false;
            break;
        }
    }
    check(all_xip_ok, "romfs-xip-mods",
          "forms/widgets/isql/qcsans_ttf/icontrols/imenu/framewidget XIP presentes com prefixo [0x10000, 0x10a7440c]");

    // Fonte TrueType compartilhada da TecToy também está embutida no ROMFS!
    const ConstFileEntry* ttf = find_file("fs:/shared/fonts/tectoy.ttf");
    check(ttf != nullptr && ttf->payload_size == 0x26cbcu && ttf->data_va == 0x113a6bc0u,
          "romfs-tectoy-ttf", "fs:/shared/fonts/tectoy.ttf (158908 B) localizado em 0x113a6bc0");

    // 3. Mapeamento ClassID -> .mif embutido
    const auto mif_cls = img.scan_embedded_mif_classes(files);
    const bool cls_ok =
        mif_cls.count(0x01028e51u) && mif_cls.at(0x01028e51u) == "fs:/mif/forms.mif" &&
        mif_cls.count(0x01028e35u) && mif_cls.at(0x01028e35u) == "fs:/mif/widgets.mif" &&
        mif_cls.count(0x01028e2au) && mif_cls.at(0x01028e2au) == "fs:/mif/widgets.mif" &&
        mif_cls.count(0x01028e14u) && mif_cls.at(0x01028e14u) == "fs:/mif/widgets.mif" &&
        mif_cls.count(0x0102c4e8u) && mif_cls.at(0x0102c4e8u) == "fs:/mif/isql.mif" &&
        mif_cls.count(0x01035156u) && mif_cls.at(0x01035156u) == "fs:/mif/btfe.mif";
    check(cls_ok, "romfs-mif-clsids",
          "ClassIDs 0x01028e51/8e35/8e2a/8e14/0x0102c4e8/0x01035156 resolvidos nos .mif embutidos");

    // 4. Tabelas estáticas de classes OEM {clsid, flags, ptr_a, ctor_va}
    const auto st_cls = img.scan_static_class_tables();
    const bool st_ok =
        st_cls.count(0x01001001u) && st_cls.at(0x01001001u).ctor_va == 0x101dee99u &&
        st_cls.count(0x01001002u) && st_cls.at(0x01001002u).ctor_va == 0x10f4aaa9u &&
        st_cls.count(0x01006c05u) && st_cls.at(0x01006c05u).ctor_va == 0x11085cb9u &&
        st_cls.count(0x01011810u) && st_cls.at(0x01011810u).ctor_va == 0x10ca68d1u &&
        st_cls.count(0x01006c01u) && st_cls.at(0x01006c01u).ctor_va == 0x11267d05u;
    check(st_ok, "static-class-table",
          "Tabelas estáticas resolvem DISPLAY/FILEMGR/ZEEBOMCP(0x11085cb9)/ICM(0x10ca68d1)/SIMCardCtl sem deslocamento");

    // 5. Se 274755.mif estiver disponível localmente, valida ClassID estrutural = 0x01070798
    const char* mif274755 = "/home/rafaelfrequiao/.Tuxality/Infuse/brew/mif/274755.mif";
    std::ifstream fm(mif274755, std::ios::binary);
    if (fm) {
        std::vector<u8> mb((std::istreambuf_iterator<char>(fm)), std::istreambuf_iterator<char>());
        const auto info = zeebo::brew::MifParser::parse(mb);
        check(info.valid && info.clsid == 0x01070798u,
              "zwheel-mif",
              "274755.mif -> clsid estrutural 0x01070798 (seção 7 de 20 bytes)");
    }

    if (g_fails != 0) {
        std::printf("FAIL: %d checagem(ns) vermelha(s)\n", g_fails);
        return 1;
    }
    std::printf("PASS: test_apps_romfs (%zu ConstFiles, %zu classes estáticas OEM)\n",
                files.size(), st_cls.size());
    return 0;
}
