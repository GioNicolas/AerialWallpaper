// Ferramenta de desenvolvimento: carrega AerialTaskbar.dll no Explorer da barra de tarefas.
// Uso: TapInject.exe <caminho\da\dll> [dados de inicialização, ex. "discovery"]
#define WIN32_LEAN_AND_MEAN
#define _WIN32_WINNT 0x0A00
#include <windows.h>
#include <stdio.h>

typedef HRESULT (WINAPI* PFN_IXDE)(PCWSTR, DWORD, PCWSTR, PCWSTR, CLSID, PCWSTR);
static const CLSID CLSID_AerialTap = { 0x8993d2bb, 0x4b25, 0x434c, { 0xbc, 0x54, 0xef, 0x2b, 0x92, 0xa9, 0x20, 0x41 } };

int wmain(int argc, wchar_t** argv) {
    if (argc < 2) { fprintf(stderr, "uso: TapInject <dll> [init]\n"); return 2; }
    wchar_t dll[MAX_PATH]; GetFullPathNameW(argv[1], MAX_PATH, dll, nullptr);
    HWND tray = FindWindowW(L"Shell_TrayWnd", nullptr);
    DWORD pid = 0; GetWindowThreadProcessId(tray, &pid);
    if (!pid) { fprintf(stderr, "barra não encontrada\n"); return 1; }
    HMODULE x = LoadLibraryExW(L"Windows.UI.Xaml.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    auto ixde = x ? (PFN_IXDE)GetProcAddress(x, "InitializeXamlDiagnosticsEx") : nullptr;
    if (!ixde) { fprintf(stderr, "InitializeXamlDiagnosticsEx indisponível\n"); return 1; }
    HRESULT hr = E_FAIL;
    LARGE_INTEGER f, a, b; QueryPerformanceFrequency(&f); QueryPerformanceCounter(&a);
    for (int i = 1; i <= 100; i++) {
        wchar_t conn[64]; wsprintfW(conn, L"VisualDiagConnection%d", i);
        hr = ixde(conn, pid, L"", dll, CLSID_AerialTap, argc > 2 ? argv[2] : L"");
        if (hr != HRESULT_FROM_WIN32(ERROR_NOT_FOUND)) { printf("conexão %d\n", i); break; }
    }
    QueryPerformanceCounter(&b);
    printf("pid %lu hr=0x%08lx (%.0f ms)\n", pid, hr, (b.QuadPart - a.QuadPart) * 1000.0 / f.QuadPart);
    return FAILED(hr);
}
