// AerialTaskbar.dll: módulo carregado DENTRO do Explorer pela API oficial de diagnóstico XAML
// (InitializeXamlDiagnosticsEx), a mesma via usada pelo TranslucentTB. A barra do Windows 11 é
// XAML; o fundo acrílico (BackgroundFill) e a linha do topo (BackgroundStroke) são elementos da
// árvore. Aqui eles ficam com Opacity=0 (barra 100% transparente, sem linha) e voltam ao padrão
// (ClearProperty) quando o AerialWallpaper pede, por exemplo com a Visão de Tarefas aberta.
//
// Comunicação: uma janela message-only "AerialTaskbarTAP", criada na thread da interface da
// barra; o AerialWallpaper manda WM_APP_TB_CLEAR / WM_APP_TB_NORMAL. Toda alteração de XAML
// acontece nessa thread, que é a única em que a árvore pode ser mexida.
#define WIN32_LEAN_AND_MEAN
#define _WIN32_WINNT 0x0A00
#define WINVER 0x0A00
#include <windows.h>
#include <initguid.h>
#include <ocidl.h>
#include <xamlom.h>
#include <stdio.h>
#include <stdarg.h>
#include <vector>
#include <unordered_map>

// {8993D2BB-4B25-434C-BC54-EF2B92A92041}
DEFINE_GUID(CLSID_AerialTap, 0x8993d2bb, 0x4b25, 0x434c, 0xbc, 0x54, 0xef, 0x2b, 0x92, 0xa9, 0x20, 0x41);

#define WM_APP_TB_CLEAR  (WM_APP + 1)
#define WM_APP_TB_NORMAL (WM_APP + 2)
#define WM_APP_TB_APPLY  (WM_APP + 3)
#define TIMER_RESCAN     1                // sem alvos ainda: percorre a árvore de novo

static HMODULE gMod;
static wchar_t gLogPath[MAX_PATH];
static SRWLOCK gLogLock = SRWLOCK_INIT;

static void Log(const char* fmt, ...) {
    char buf[1024]; SYSTEMTIME st; GetLocalTime(&st);
    int n = snprintf(buf, sizeof buf, "%02d:%02d:%02d.%03d  [tid %5lu]  ", st.wHour, st.wMinute, st.wSecond, st.wMilliseconds, GetCurrentThreadId());
    va_list ap; va_start(ap, fmt); n += vsnprintf(buf + n, sizeof buf - n - 2, fmt, ap); va_end(ap);
    if (n > (int)sizeof buf - 3) n = sizeof buf - 3;
    buf[n++] = '\r'; buf[n++] = '\n';
    AcquireSRWLockExclusive(&gLogLock);
    HANDLE h = CreateFileW(gLogPath, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_ALWAYS, 0, nullptr);
    if (h != INVALID_HANDLE_VALUE) { DWORD w; WriteFile(h, buf, n, &w, nullptr); CloseHandle(h); }
    ReleaseSRWLockExclusive(&gLogLock);
}

static void Utf8(const wchar_t* w, char* out, int cap) {
    if (!w) { out[0] = 0; return; }
    int n = WideCharToMultiByte(CP_UTF8, 0, w, -1, out, cap, nullptr, nullptr);
    if (n <= 0) out[0] = 0;
}

// ---------------------------------------------------------------- estado (só na thread da UI)
struct Target { InstanceHandle h; DWORD tid; };
static struct {
    IVisualTreeService3* vts = nullptr;
    IXamlDiagnostics* diag = nullptr;
    bool discovery = false;           // registra a árvore inteira (diagnóstico)
    int discoveryLines = 0;
    std::unordered_map<InstanceHandle, InstanceHandle> parent;   // pai de cada elemento (para achar o TaskbarFrame)
    std::vector<InstanceHandle> frames;   // Taskbar.TaskbarFrame
    std::vector<Target> targets;          // BackgroundFill/BackgroundStroke dentro de um TaskbarFrame
    // Nome certo, mas ainda sem ligação conhecida com um TaskbarFrame. No logon o módulo pode entrar
    // quando a moldura existe mas o conteúdo dela ainda está sendo montado, e os elementos podem
    // chegar antes dos pais; são reavaliados a cada elemento novo.
    std::vector<Target> pending;
    unsigned opacityIndex = ~0u;
    bool clear = true;                // estado desejado
    bool skipFirst = false;           // teste: ignora os alvos da 1ª varredura (simula a corrida do logon)
    int pass = 0;                     // varreduras feitas (AdviseVisualTreeChange)
    int rescans = 0;
    volatile LONG advising = 0;
    struct TreeCb* cb = nullptr;
    HWND wnd = nullptr;
} T;

static bool Has(const std::vector<Target>& v, InstanceHandle h) {
    for (auto& t : v) if (t.h == h) return true;
    return false;
}
static void Erase(std::vector<Target>& v, InstanceHandle h) {
    for (size_t i = 0; i < v.size(); i++) if (v[i].h == h) { v.erase(v.begin() + i); return; }
}
static int TargetsHere() {
    DWORD me = GetCurrentThreadId(); int n = 0;
    for (auto& t : T.targets) if (t.tid == me) n++;
    return n;
}

static InstanceHandle ParentOf(InstanceHandle h) {
    auto it = T.parent.find(h);
    return it == T.parent.end() ? 0 : it->second;
}
static bool UnderFrame(InstanceHandle h) {
    for (int guard = 0; h && guard < 64; guard++) {
        for (auto f : T.frames) if (f == h) return true;
        h = ParentOf(h);
    }
    return false;
}

static unsigned OpacityIndex(InstanceHandle h) {
    if (T.opacityIndex != ~0u) return T.opacityIndex;
    unsigned sc = 0, pc = 0; PropertyChainSource* src = nullptr; PropertyChainValue* pv = nullptr;
    if (SUCCEEDED(T.vts->GetPropertyValuesChain(h, &sc, &src, &pc, &pv))) {
        for (unsigned i = 0; i < pc; i++) {
            if (T.opacityIndex == ~0u && pv[i].PropertyName && !wcscmp(pv[i].PropertyName, L"Opacity")) T.opacityIndex = pv[i].Index;
            SysFreeString(pv[i].Type); SysFreeString(pv[i].DeclaringType); SysFreeString(pv[i].ValueType);
            SysFreeString(pv[i].ItemType); SysFreeString(pv[i].Value); SysFreeString(pv[i].PropertyName);
        }
        for (unsigned i = 0; i < sc; i++) {
            SysFreeString(src[i].TargetType); SysFreeString(src[i].Name);
            SysFreeString(src[i].SrcInfo.FileName); SysFreeString(src[i].SrcInfo.Hash);
        }
        CoTaskMemFree(pv); CoTaskMemFree(src);
    }
    Log("índice da propriedade Opacity = %u", T.opacityIndex);
    return T.opacityIndex;
}

static void ApplyOne(InstanceHandle h) {
    unsigned idx = OpacityIndex(h);
    if (idx == ~0u) return;
    HRESULT hr;
    if (T.clear) {
        InstanceHandle zero = 0;
        BSTR type = SysAllocString(L"Windows.Foundation.Double"), val = SysAllocString(L"0");
        hr = T.vts->CreateInstance(type, val, &zero);
        SysFreeString(type); SysFreeString(val);
        if (SUCCEEDED(hr)) hr = T.vts->SetProperty(h, zero, idx);
    } else {
        hr = T.vts->ClearProperty(h, idx);
    }
    if (FAILED(hr)) Log("aplicar em %llx falhou hr=0x%08lx", (unsigned long long)h, hr);
}

static void ApplyAll() {
    // a árvore XAML só pode ser alterada na thread dona; com vários monitores, cada barra pode ter a sua
    DWORD me = GetCurrentThreadId(); int n = 0;
    for (auto& t : T.targets) if (t.tid == me) { ApplyOne(t.h); n++; }
    Log("aparência: %s (%d elementos)", T.clear ? "transparente" : "padrão", n);
}

static void Readvise();
static LRESULT CALLBACK MsgProc(HWND w, UINT m, WPARAM wp, LPARAM lp) {
    switch (m) {
    case WM_APP_TB_CLEAR:  if (!T.clear) { T.clear = true; ApplyAll(); } return 0;
    case WM_APP_TB_NORMAL: if (T.clear) { T.clear = false; ApplyAll(); } return 0;
    case WM_APP_TB_APPLY:  ApplyAll(); return 0;
    case WM_TIMER:
        if (wp == TIMER_RESCAN) {
            if (TargetsHere() >= 2 || T.frames.empty()) { KillTimer(w, TIMER_RESCAN); return 0; }
            if (!T.advising && T.rescans < 120) {   // até 2 min
                T.rescans++;
                Log("moldura sem alvos: percorrendo a árvore de novo (%d)", T.rescans);
                Readvise();
            }
        }
        return 0;
    }
    return DefWindowProcW(w, m, wp, lp);
}

static void EnsureWindow() {
    if (T.wnd) return;
    WNDCLASSW wc{}; wc.lpfnWndProc = MsgProc; wc.hInstance = gMod; wc.lpszClassName = L"AerialTaskbarTAP";
    RegisterClassW(&wc);
    T.wnd = CreateWindowExW(0, wc.lpszClassName, L"", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, gMod, nullptr);
    Log("janela de controle %p na thread da barra", T.wnd);
}

// Rede de segurança: enquanto houver moldura sem os dois alvos, confere a cada 1 s.
static void ArmRescan() {
    if (T.wnd && !T.frames.empty() && TargetsHere() < 2) SetTimer(T.wnd, TIMER_RESCAN, 1000, nullptr);
}

static void Adopt(InstanceHandle h, const wchar_t* name, const char* how) {
    if (Has(T.targets, h)) return;
    T.targets.push_back({ h, GetCurrentThreadId() });
    char n[64]; Utf8(name, n, sizeof n);
    Log("alvo %s %llx%s", n, (unsigned long long)h, how);
    ApplyOne(h);
}
static void ResolvePending() {
    DWORD me = GetCurrentThreadId();
    for (size_t i = 0; i < T.pending.size(); ) {
        Target p = T.pending[i];
        if (p.tid == me && UnderFrame(ParentOf(p.h))) {
            T.pending.erase(T.pending.begin() + i);
            T.targets.push_back(p);
            Log("alvo %llx ligado à moldura depois (pendente)", (unsigned long long)p.h);
            ApplyOne(p.h);
        } else i++;
    }
}

// ---------------------------------------------------------------- callback da árvore
struct TreeCb final : IVisualTreeServiceCallback2 {
    LONG ref = 1;
    STDMETHODIMP QueryInterface(REFIID riid, void** ppv) override {
        if (riid == IID_IUnknown || riid == IID_IVisualTreeServiceCallback || riid == IID_IVisualTreeServiceCallback2) {
            *ppv = static_cast<IVisualTreeServiceCallback2*>(this); AddRef(); return S_OK;
        }
        *ppv = nullptr; return E_NOINTERFACE;
    }
    STDMETHODIMP_(ULONG) AddRef() override { return InterlockedIncrement(&ref); }
    STDMETHODIMP_(ULONG) Release() override { LONG r = InterlockedDecrement(&ref); if (!r) delete this; return r; }

    STDMETHODIMP OnVisualTreeChange(ParentChildRelation rel, VisualElement el, VisualMutationType mt) override {
        const wchar_t* type = el.Type ? el.Type : L"";
        const wchar_t* name = el.Name ? el.Name : L"";
        if (T.discovery && T.discoveryLines < 4000) {
            char t[256], n[256]; Utf8(type, t, sizeof t); Utf8(name, n, sizeof n);
            Log("%s %llx <- %llx  %s  \"%s\"", mt == Add ? "+" : "-", (unsigned long long)el.Handle, (unsigned long long)rel.Parent, t, n);
            T.discoveryLines++;
        }
        if (mt == Add) {
            T.parent[el.Handle] = rel.Parent;
            bool isTarget = !wcscmp(name, L"BackgroundFill") || !wcscmp(name, L"BackgroundStroke");
            if (!wcscmp(type, L"Taskbar.TaskbarFrame")) {
                bool known = false; for (auto f : T.frames) if (f == el.Handle) known = true;
                if (!known) {
                    T.frames.push_back(el.Handle);
                    EnsureWindow();
                    Log("TaskbarFrame %llx", (unsigned long long)el.Handle);
                }
                ArmRescan();
            } else if (isTarget && T.skipFirst && T.pass == 1) {
                // teste: finge que a 1ª varredura não viu os alvos
            } else if (isTarget && !Has(T.targets, el.Handle)) {
                if (UnderFrame(rel.Parent)) { Erase(T.pending, el.Handle); Adopt(el.Handle, name, ""); }
                else if (!Has(T.pending, el.Handle)) T.pending.push_back({ el.Handle, GetCurrentThreadId() });
            }
            if (!T.pending.empty()) ResolvePending();
        } else {
            T.parent.erase(el.Handle);
            for (size_t i = 0; i < T.frames.size(); i++) if (T.frames[i] == el.Handle) { T.frames.erase(T.frames.begin() + i); break; }
            bool wasTarget = Has(T.targets, el.Handle);
            Erase(T.targets, el.Handle); Erase(T.pending, el.Handle);
            if (wasTarget) ArmRescan();   // a barra pode estar sendo refeita; confere se os novos chegam
        }
        SysFreeString(el.Type); SysFreeString(el.Name);
        SysFreeString(el.SrcInfo.FileName); SysFreeString(el.SrcInfo.Hash);
        return S_OK;
    }
    STDMETHODIMP OnElementStateChanged(InstanceHandle, VisualElementState, LPCWSTR) override { return S_OK; }
};

// AdviseVisualTreeChange percorre a árvore inteira (chamando o callback na thread da UI) e depois
// segue avisando as mudanças. Não pode ser chamado na thread da UI (trava), por isso roda à parte.
// Uma nova varredura = Unadvise + Advise com o mesmo callback.
static DWORD WINAPI AdviseThread(void*) {
    if (!T.cb) T.cb = new TreeCb();
    else { HRESULT u = T.vts->UnadviseVisualTreeChange(T.cb); if (FAILED(u)) Log("Unadvise hr=0x%08lx", u); }
    T.pass++;
    HRESULT hr = T.vts->AdviseVisualTreeChange(T.cb);
    Log("AdviseVisualTreeChange hr=0x%08lx (varredura %d)", hr, T.pass);
    InterlockedExchange(&T.advising, 0);
    return 0;
}
static void Readvise() {
    if (InterlockedCompareExchange(&T.advising, 1, 0)) return;
    if (HANDLE t = CreateThread(nullptr, 0, AdviseThread, nullptr, 0, nullptr)) CloseHandle(t);
    else InterlockedExchange(&T.advising, 0);
}

// ---------------------------------------------------------------- objeto TAP (IObjectWithSite)
struct Tap final : IObjectWithSite {
    LONG ref = 1; IUnknown* site = nullptr;
    STDMETHODIMP QueryInterface(REFIID riid, void** ppv) override {
        if (riid == IID_IUnknown || riid == IID_IObjectWithSite) { *ppv = static_cast<IObjectWithSite*>(this); AddRef(); return S_OK; }
        *ppv = nullptr; return E_NOINTERFACE;
    }
    STDMETHODIMP_(ULONG) AddRef() override { return InterlockedIncrement(&ref); }
    STDMETHODIMP_(ULONG) Release() override { LONG r = InterlockedDecrement(&ref); if (!r) delete this; return r; }
    STDMETHODIMP SetSite(IUnknown* s) override {
        if (site) { site->Release(); site = nullptr; }
        if (!s) return S_OK;
        site = s; site->AddRef();
        HRESULT hr = s->QueryInterface(IID_IVisualTreeService3, (void**)&T.vts);
        if (SUCCEEDED(hr)) hr = s->QueryInterface(IID_IXamlDiagnostics, (void**)&T.diag);
        BSTR data = nullptr;
        if (T.diag && SUCCEEDED(T.diag->GetInitializationData(&data)) && data) {
            T.discovery = wcsstr(data, L"discovery") != nullptr;
            if (wcsstr(data, L"normal")) T.clear = false;
            if (wcsstr(data, L"skipfirst")) T.skipFirst = true;
            SysFreeString(data);
        }
        Log("SetSite hr=0x%08lx discovery=%d estado=%s%s", hr, T.discovery, T.clear ? "transparente" : "padrão", T.skipFirst ? " (teste skipfirst)" : "");
        if (FAILED(hr)) return hr;
        Readvise();   // chamar Advise dentro de SetSite trava
        return S_OK;
    }
    STDMETHODIMP GetSite(REFIID riid, void** ppv) override {
        if (!site) { *ppv = nullptr; return E_FAIL; }
        return site->QueryInterface(riid, ppv);
    }
};

struct Factory final : IClassFactory {
    STDMETHODIMP QueryInterface(REFIID riid, void** ppv) override {
        if (riid == IID_IUnknown || riid == IID_IClassFactory) { *ppv = static_cast<IClassFactory*>(this); return S_OK; }
        *ppv = nullptr; return E_NOINTERFACE;
    }
    STDMETHODIMP_(ULONG) AddRef() override { return 2; }
    STDMETHODIMP_(ULONG) Release() override { return 1; }
    STDMETHODIMP CreateInstance(IUnknown* outer, REFIID riid, void** ppv) override {
        if (outer) return CLASS_E_NOAGGREGATION;
        Tap* t = new Tap(); HRESULT hr = t->QueryInterface(riid, ppv); t->Release(); return hr;
    }
    STDMETHODIMP LockServer(BOOL) override { return S_OK; }
};
static Factory gFactory;

extern "C" HRESULT WINAPI DllGetClassObject(REFCLSID clsid, REFIID riid, void** ppv) {
    if (clsid != CLSID_AerialTap) return CLASS_E_CLASSNOTAVAILABLE;
    return gFactory.QueryInterface(riid, ppv);
}
extern "C" HRESULT WINAPI DllCanUnloadNow() { return S_FALSE; }   // fica carregado (o Explorer guarda ponteiros)

BOOL WINAPI DllMain(HINSTANCE h, DWORD reason, void*) {
    if (reason == DLL_PROCESS_ATTACH) {
        gMod = h; DisableThreadLibraryCalls(h);
        HMODULE pin; GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN, (LPCWSTR)&DllMain, &pin);
        // log em <pasta do módulo>\logs\taskbar.log, junto do aerial.log
        wchar_t dir[MAX_PATH];
        DWORD n = GetModuleFileNameW(h, dir, MAX_PATH);
        if (n && n < MAX_PATH - 20) { wchar_t* s = wcsrchr(dir, L'\\'); if (s) *s = 0; wsprintfW(gLogPath, L"%s\\logs\\taskbar.log", dir); }
        Log("carregado no Explorer (pid %lu)", GetCurrentProcessId());
    }
    return TRUE;
}
