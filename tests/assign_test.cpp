// Testes da regra de atribuição monitor -> vídeo (src/assign.h). Compilado e rodado pelo build.sh.
#include "../src/assign.h"
#include <stdio.h>

static int g_failed = 0;
#define CHECK(cond) do { if (!(cond)) { printf("FALHOU %s:%d: %s\n", __FILE__, __LINE__, #cond); g_failed++; } } while (0)

static MonitorDesc Mon(LONG left, LONG top, bool primary = false) {
    return MonitorDesc{ RECT{ left, top, left + 1920, top + 1080 }, primary };
}

int main() {
    using Slots = std::vector<int>;

    // principal no meio de três
    CHECK((AssignSlots({ Mon(-1920, 0), Mon(0, 0, true), Mon(1920, 0) }) == Slots{ 1, 0, 2 }));
    // a ordem dos slots segue a posição, não a ordem de entrada
    CHECK((AssignSlots({ Mon(1920, 0), Mon(0, 0, true), Mon(-1920, 0) }) == Slots{ 2, 0, 1 }));
    // secundário à esquerda do principal
    CHECK((AssignSlots({ Mon(-1920, 0), Mon(0, 0, true) }) == Slots{ 1, 0 }));
    // um monitor só
    CHECK((AssignSlots({ Mon(0, 0, true) }) == Slots{ 0 }));
    // mesmo left: desempata pelo top
    CHECK((AssignSlots({ Mon(0, 0, true), Mon(1920, 1080), Mon(1920, 0) }) == Slots{ 0, 2, 1 }));
    // mais de kMaxSlots monitores: os excedentes usam o vídeo do principal
    {
        std::vector<MonitorDesc> mons;
        for (int i = 0; i < 10; i++) mons.push_back(Mon(i * 1920, 0, i == 0));
        CHECK(kMaxSlots == 8);
        CHECK((AssignSlots(mons) == Slots{ 0, 1, 2, 3, 4, 5, 6, 7, 0, 0 }));
    }

    // caminhos iguais (sem diferenciar caixa) compartilham o player
    {
        std::vector<std::wstring> unique{ L"lixo" };   // a saída é substituída, não acumulada
        CHECK((GroupByPath({ L"a", L"A", L"b" }, unique) == Slots{ 0, 0, 1 }));
        CHECK((unique == std::vector<std::wstring>{ L"a", L"b" }));
    }
    // caixa também é ignorada fora do ASCII (nomes de pasta acentuados)
    {
        std::vector<std::wstring> unique;
        CHECK((GroupByPath({ L"C:\\V\u00EDdeos\\a.mp4", L"c:\\v\u00CDDEOS\\A.MP4" }, unique) == Slots{ 0, 0 }));
        CHECK(unique.size() == 1);
    }

    // vídeo de cada slot: vazio, repetido, ausente/com erro
    {
        static wchar_t video[kMaxSlots][MAX_PATH] = { L"C:\\m\\a.mp4", L"C:\\m\\b.mp4", L"", L"C:\\m\\c.mp4" };
        CHECK(VideoForSlot(video, 0, {}) == video[0]);
        CHECK(VideoForSlot(video, 1, {}) == video[1]);
        CHECK(VideoForSlot(video, 2, {}) == video[0]);               // Video3 não configurado
        CHECK(VideoForSlot(video, 3, {}) == video[3]);
        CHECK(VideoForSlot(video, 1, { L"c:\\M\\B.mp4" }) == video[0]);  // falhou: usa o principal
        CHECK(VideoForSlot(video, 3, { L"C:\\m\\b.mp4" }) == video[3]);  // a falha de um não afeta o outro
        CHECK(VideoForSlot(video, 0, { video[0] }) == video[0]);     // o principal não tem substituto
    }

    // player coberto = todos os monitores dele cobertos
    {
        using Bools = std::vector<bool>;
        CHECK((CoveredPlayers({ 0, 1 }, { true, false }, 2) == Bools{ true, false }));
        CHECK((CoveredPlayers({ 0, 1 }, { true, true }, 2) == Bools{ true, true }));
        CHECK((CoveredPlayers({ 0, 0 }, { true, false }, 1) == Bools{ false }));   // compartilhado: um visível basta
        CHECK((CoveredPlayers({ 0, 0 }, { true, true }, 1) == Bools{ true }));
        CHECK((CoveredPlayers({ 0 }, { false }, 2) == Bools{ false, true }));      // sem monitor: nada a mostrar
        CHECK((CoveredPlayers({ 0, -1 }, { true, false }, 1) == Bools{ true }));   // monitor ainda sem player
        CHECK((CoveredPlayers({}, {}, 2) == Bools{ false, false }));               // nenhum monitor enumerado
    }

    // o que cada monitor mostra enquanto os players carregam ([0] = principal)
    {
        using Bools = std::vector<bool>;
        CHECK(ShownPlayer(1, Bools{ true, true }) == 1);
        CHECK(ShownPlayer(1, Bools{ true, false }) == 0);     // extra carregando: o principal cobre o monitor
        CHECK(ShownPlayer(1, Bools{ false, true }) == 1);
        CHECK(ShownPlayer(0, Bools{ false, true }) == -1);    // o principal não é substituído por um extra
        CHECK(ShownPlayer(1, Bools{ false, false }) == -1);
        CHECK(ShownPlayer(-1, Bools{ true }) == 0);           // monitor recém-ligado, ainda sem player
        CHECK(ShownPlayer(-1, Bools{}) == -1);
        CHECK(!AllReady(Bools{}));                            // sem player não há o que mostrar
        CHECK(!AllReady(Bools{ true, false }));
        CHECK(!AllReady(Bools{ false, true }));
        CHECK(AllReady(Bools{ true, true }));
    }

    if (g_failed) { printf("assign_test: %d falha(s)\n", g_failed); return 1; }
    printf("assign_test: ok\n");
    return 0;
}
