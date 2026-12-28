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

    if (g_failed) { printf("assign_test: %d falha(s)\n", g_failed); return 1; }
    printf("assign_test: ok\n");
    return 0;
}
