// Gate do seam do cartao SD: como o sentinel IFileMgr do ZeetrisRunner roteia
// fs:/card0/* para a imagem do cartao (env ZEEBO_SDIMG) sem tocar no
// mapeamento data/ do host, e sem nunca servir fs:/mcp/ (NAND) da imagem SD.
//
// Uso:  test_sdcard_seam <imagem-de-referencia>
// A imagem vem de `./test_sdcard --write-img=...` (a mesma que o Tier A monta).
//
// O controle negativo de codigo e' -DZEEBO_SD_MUTANT_CARD0_MCP=1: ele faz
// fs:/mcp/ cair dentro da imagem do cartao, e o gate DEVE ficar vermelho.
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <string>
#include <unistd.h>
#include <sys/stat.h>

#include "zeebo_zeetris_runner.h"

using zeebo::zeetris::ZeetrisContext;
using zeebo::zeetris::ZeetrisRunner;

namespace {

int g_red = 0;

void ck(bool cond, const char* tag, const char* msg) {
    if (cond) {
        std::printf("  ok    [%s] %s\n", tag, msg);
    } else {
        std::printf("  RED   [RED:%s] %s\n", tag, msg);
        ++g_red;
    }
}

const std::string LONG200(200, 'A');
const char* kHostDir = "./sd_seam_data";

std::vector<uint8_t> zeros(size_t n) { return std::vector<uint8_t>(n, 0); }

// Escreve um arquivo de controle no diretorio de dados do host.
bool write_host_file(const std::string& rel, const std::string& body) {
    if (::mkdir(kHostDir, 0755) != 0 && errno != EEXIST) return false;
    std::ofstream f(std::string(kHostDir) + "/" + rel, std::ios::binary | std::ios::trunc);
    if (!f) return false;
    f.write(body.data(), static_cast<std::streamsize>(body.size()));
    return static_cast<bool>(f);
}

ZeetrisContext make_ctx() {
    ZeetrisContext ctx;
    ctx.data_dir = kHostDir;
    return ctx;
}

}  // namespace

int main(int argc, char** argv) {
    if (argc < 2) {
        std::printf("uso: %s <imagem-de-referencia>\n", argv[0]);
        return 2;
    }
    const std::string img = argv[1];
    if (!write_host_file("host_only.txt", "HOST")) {
        std::fprintf(stderr, "[test-sdcard-seam] nao criei o diretorio de dados do host\n");
        return 2;
    }

    // ---- A: cartao presente -------------------------------------------------
    ::setenv("ZEEBO_SDIMG", img.c_str(), 1);
    {
        ZeetrisContext ctx = make_ctx();

        auto g = ZeetrisRunner::guest_file(&ctx, "fs:/card0/61u.key", true);
        ck(g.found && g.from_sd && g.size == 14 &&
               std::memcmp(g.bytes.data(), std::string(14, 'A').data(), 14) == 0,
           "seam-sd", "fs:/card0/61u.key lido da imagem (14 x 'A')");

        g = ZeetrisRunner::guest_file(&ctx, "fs:/card0/mif/GOOD.mif", true);
        ck(g.found && g.from_sd && g.bytes == zeros(64),
           "seam-sd", "fs:/card0/mif/GOOD.mif = 64 zeros");

        g = ZeetrisRunner::guest_file(&ctx, "fs:/card0/" + LONG200 + ".txt", true);
        ck(g.found && g.from_sd && g.bytes == zeros(64),
           "seam-sd", "LFN de 200 chars na raiz do cartao");

        g = ZeetrisRunner::guest_file(&ctx,
                                      "fs:/card0/mod/" + LONG200 + "/" + LONG200 + ".mod", true);
        ck(g.found && g.from_sd && g.bytes == zeros(64),
           "seam-sd", "LFN de 200 chars aninhado em /mod/");

        // Contrato de Test/GetInfo: consulta tamanho sem carregar o arquivo.
        g = ZeetrisRunner::guest_file(&ctx, "fs:/card0/61u.key", false);
        ck(g.found && g.from_sd && g.size == 14 && g.bytes.empty(),
           "seam-sd", "Test/GetInfo no cartao devolve size=14 sem ler os bytes");

        // Arquivo vazio EXISTE: Test() tem que achar (o host antigo so via
        // bytes, mas o cartao pode ter arquivo vazio legitimo).
        g = ZeetrisRunner::guest_file(&ctx,
                                      "fs:/card0/longcheerzeebo/autocopysdcardinfotoenand.dat",
                                      false);
        ck(g.found && g.from_sd && g.size == 0, "seam-sd",
           "arquivo vazio no cartao existe para Test/GetInfo");

        // O mapeamento data/ historico continua de pe, fora do cartao.
        g = ZeetrisRunner::guest_file(&ctx, "host_only.txt", true);
        ck(g.found && !g.from_sd && g.size == 4 &&
               g.bytes == std::vector<uint8_t>{'H', 'O', 'S', 'T'},
           "seam-host", "caminho solto ainda resolve no data/ do host");

        g = ZeetrisRunner::guest_file(&ctx, "data/host_only.txt", true);
        ck(g.found && !g.from_sd && g.bytes == std::vector<uint8_t>{'H', 'O', 'S', 'T'},
           "seam-host", "prefixo data/ continua mapeado para o host");

        // Nada do cartao vaza para fora dele: um arquivo so do host nao existe
        // dentro da imagem.
        g = ZeetrisRunner::guest_file(&ctx, "fs:/card0/host_only.txt", false);
        ck(!g.found, "seam-fc", "arquivo so-do-host nao existe dentro do cartao");

        // ---- negativos: outros pontos de monta NUNCA vem da imagem SD -------
        // CONTROLE REAL, nao vacuamente verdadeiro: a imagem do SD tem um
        // `mcp/61u.key` DECOY dentro dela. Se o seam cruzar as montagens, esse
        // arquivo aparece pelo caminho de NAND e o gate reprova. Para isso
        // acontecer de verdade, o arquivo tem de estar la.
        {
            ZeetrisContext probe = make_ctx();
            const auto sd = ZeetrisRunner::guest_file(&probe, "fs:/card0/mcp/61u.key", true);
            ck(sd.found && sd.from_sd && std::string(sd.bytes.begin(), sd.bytes.end()) ==
                                                       std::string("SDDECOY00\n"),
               "seam-mcp", "o decoy mcp/61u.key EXISTE no SD (o negativo nao e' vacuo)");
        }
        g = ZeetrisRunner::guest_file(&ctx, "fs:/mcp/61u.key", false);
        ck(!g.found, "seam-mcp",
           "fs:/mcp/ (NAND) NAO e' servido da imagem do cartao, mesmo com decoy");

        g = ZeetrisRunner::guest_file(&ctx, "fs:/mmc4/61u.key", false);
        ck(!g.found, "seam-mcp", "fs:/mmc4/ (eNAND) NAO e' servido da imagem do cartao");

        g = ZeetrisRunner::guest_file(&ctx, "fs:/card0/nao_existe.bin", false);
        ck(!g.found, "seam-fc", "arquivo ausente no cartao devolve nao-encontrado");

        ck(ctx.sd_ok && ctx.sd_open_calls >= 4 && ctx.sd_read_bytes > 0, "seam-sd",
           "contadores do cartao registram opens e bytes lidos");
    }

    // ---- B: sem cartao (ZEEBO_SDIMG ausente) => fail-closed ----------------
    ::unsetenv("ZEEBO_SDIMG");
    {
        ZeetrisContext ctx = make_ctx();
        const auto g = ZeetrisRunner::guest_file(&ctx, "fs:/card0/61u.key", true);
        ck(!g.found && !ctx.sd_ok && g.where.find("ZEEBO_SDIMG") != std::string::npos,
           "seam-fc", "sem ZEEBO_SDIMG o cartao nao existe (fail-closed)");
        // ...e nada cai no mapeamento data/ por acidente.
        const auto g2 = ZeetrisRunner::guest_file(&ctx, "data/host_only.txt", true);
        ck(g2.found && !g2.from_sd, "seam-fc",
           "falha do cartao nao contamina o mapeamento data/ do host");
    }

    // ---- C: imagem apontada mas nao montavel => fail-closed ----------------
    {
        const char* junk = "./sd_seam_not_fat.bin";
        std::ofstream f(junk, std::ios::binary | std::ios::trunc);
        f << "isto nao e' uma imagem de cartao";
        f.close();
        ::setenv("ZEEBO_SDIMG", junk, 1);

        ZeetrisContext ctx = make_ctx();
        const auto g = ZeetrisRunner::guest_file(&ctx, "fs:/card0/61u.key", true);
        ck(!g.found && !ctx.sd_ok && !ctx.sd_err.empty(), "seam-fc",
           "imagem nao-FAT nao monta e devolve nao-encontrado");
        ::unlink(junk);
    }

    ::unlink((std::string(kHostDir) + "/host_only.txt").c_str());
    ::rmdir(kHostDir);

    if (g_red == 0) {
        std::printf("[test-sdcard-seam] PASS — fs:/card0/ servido pelo seam, "
                    "NAND e' recusada, fail-closed verificado.\n");
        return 0;
    }
    std::printf("[test-sdcard-seam] FAIL (%d RED)\n", g_red);
    return 1;
}
