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

// Mesmo arquivo? Sem diferenciar caixa, como no NTFS.
inline bool SamePath(const std::wstring& a, const std::wstring& b) {
    return CompareStringOrdinal(a.c_str(), -1, b.c_str(), -1, TRUE) == CSTR_EQUAL;
}

inline bool HasPath(const std::vector<std::wstring>& list, const std::wstring& path) {
    for (const std::wstring& p : list)
        if (SamePath(p, path)) return true;
    return false;
}

// Vídeo de um slot. Sem vídeo próprio, ou com ele em "failed" (ausente ou com erro), usa o principal.
inline std::wstring VideoForSlot(const wchar_t (&video)[kMaxSlots][MAX_PATH], int slot,
                                 const std::vector<std::wstring>& failed) {
    if (!video[slot][0]) return video[0];
    return HasPath(failed, video[slot]) ? video[0] : video[slot];
}

// Quais players estão cobertos: playerOf[i] é o player do monitor i (-1 = nenhum) e covered[i] diz se
// o monitor i está coberto. Um player sem monitor conta como coberto (não há onde mostrá-lo); se
// nenhum monitor foi enumerado, ninguém conta.
inline std::vector<bool> CoveredPlayers(const std::vector<int>& playerOf, const std::vector<bool>& covered, size_t players) {
    std::vector<bool> r(players, !playerOf.empty());
    for (size_t i = 0; i < playerOf.size(); i++)
        if (playerOf[i] >= 0 && !covered[i]) r[playerOf[i]] = false;
    return r;
}

// Todos os players com o 1º quadro pronto? Só então a janela pode entrar no Explorer.
inline bool AllReady(const std::vector<bool>& ready) {
    for (bool r : ready) if (!r) return false;
    return !ready.empty();
}

// Player que o monitor mostra agora: o dele (own; -1 = nenhum) ou, enquanto ele carrega, o principal
// (índice 0), para o monitor nunca ficar descoberto. -1 = nenhum dos dois está pronto.
inline int ShownPlayer(int own, const std::vector<bool>& ready) {
    if (own >= 0 && ready[own]) return own;
    return !ready.empty() && ready[0] ? 0 : -1;
}

// Índice do player de cada monitor: caminhos iguais compartilham um player.
// "unique" recebe os caminhos distintos, na ordem em que aparecem.
inline std::vector<int> GroupByPath(const std::vector<std::wstring>& perMonitor, std::vector<std::wstring>& unique) {
    unique.clear();
    std::vector<int> players;
    for (const std::wstring& path : perMonitor) {
        size_t i = 0;
        while (i < unique.size() && !SamePath(unique[i], path)) i++;
        if (i == unique.size()) unique.push_back(path);
        players.push_back((int)i);
    }
    return players;
}
