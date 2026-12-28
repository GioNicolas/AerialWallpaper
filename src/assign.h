// Regra de "um vídeo por monitor": funções puras, sem estado, testadas em tests/assign_test.cpp.
#pragma once
#include <windows.h>
#include <algorithm>
#include <string>
#include <vector>

constexpr int kMaxSlots = 8;                       // Video, Video2..Video8
struct MonitorDesc { RECT rc; bool primary; };

// Slot de cada monitor, na ordem de entrada: 0 = principal; 1.. = demais, da esquerda para a
// direita (empate: de cima para baixo). Monitores além de kMaxSlots ficam com o slot 0.
inline std::vector<int> AssignSlots(const std::vector<MonitorDesc>& mons) {
    std::vector<size_t> others;
    for (size_t i = 0; i < mons.size(); i++)
        if (!mons[i].primary) others.push_back(i);
    std::stable_sort(others.begin(), others.end(), [&](size_t a, size_t b) {
        const RECT& x = mons[a].rc;
        const RECT& y = mons[b].rc;
        return x.left != y.left ? x.left < y.left : x.top < y.top;
    });
    std::vector<int> slots(mons.size(), 0);
    for (size_t n = 0; n < others.size() && n + 1 < (size_t)kMaxSlots; n++)
        slots[others[n]] = (int)n + 1;
    return slots;
}

// Índice do player de cada monitor: caminhos iguais (sem diferenciar caixa, como no NTFS)
// compartilham um player. "unique" recebe os caminhos distintos, na ordem em que aparecem.
inline std::vector<int> GroupByPath(const std::vector<std::wstring>& perMonitor, std::vector<std::wstring>& unique) {
    unique.clear();
    std::vector<int> players;
    for (const std::wstring& path : perMonitor) {
        size_t i = 0;
        while (i < unique.size() && CompareStringOrdinal(unique[i].c_str(), -1, path.c_str(), -1, TRUE) != CSTR_EQUAL) i++;
        if (i == unique.size()) unique.push_back(path);
        players.push_back((int)i);
    }
    return players;
}
