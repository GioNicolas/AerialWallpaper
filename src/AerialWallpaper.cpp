// AerialWallpaper — wallpaper de vídeo nativo para Windows 11 (24H2/25H2).
//
// Arquitetura:
//   * Media Foundation Media Engine em "windowless swapchain mode": a decodificação é feita
//     pela GPU (DXVA) e o quadro é apresentado direto numa superfície DirectComposition,
//     sem cópias intermediárias e elegível para Multi-Plane Overlay (menor consumo).
//   * Pré-aquecimento: o processo sobe no logon (antes do Explorer), cria o device D3D11,
//     abre o vídeo e deixa o 1º quadro decodificado e pausado. Quando o Progman aparece,
//     basta criar uma janela filha e fazer um Commit do DirectComposition (~1 ms).
//   * Sem 0x052C: em 24H2+ o SHELLDLL_DefView (ícones) é filho do Progman e tem fundo
//     transparente; inserimos nossa janela logo abaixo dele, sem obrigar o Explorer a
//     recriar o wallpaper (o que causava o quadro preto).
//   * O 1º quadro do vídeo é idêntico ao papel de parede estático e à tela de bloqueio.
//     O movimento só começa quando a área de trabalho vira o desktop de entrada (fim do
//     LogonUI) e entra com aceleração suave. Ao bloquear, o vídeo volta ao 1º quadro,
//     então desbloquear também é contínuo.
//   * Pausa total (decodificador parado) quando bloqueado, tela desligada, janela
//     maximizada/tela cheia cobrindo o desktop, jogo em tela cheia, Economia de Energia.
//   * Um vídeo por monitor: cada arquivo distinto tem um player (Media Engine) próprio, que pausa
//     quando todos os monitores dele estão cobertos. Monitores com o mesmo arquivo dividem o player.

#define WIN32_LEAN_AND_MEAN
#define _WIN32_WINNT 0x0A00
#define WINVER 0x0A00
#define NTDDI_VERSION 0x0A00000C
#define NOMINMAX
#include <windows.h>
#include <initguid.h>
#include <d3d11.h>
#include <dxgi1_2.h>
#include <dcomp.h>
#include <mfapi.h>
#include <mfmediaengine.h>
#include <mfidl.h>
#include <mferror.h>
#include <mmdeviceapi.h>
#include <audioclient.h>
#include <wtsapi32.h>
#include <dwmapi.h>
#include <shellapi.h>
#include <shlobj.h>
#include <wrl/client.h>
#include <avrt.h>
#include <stdio.h>
#include <stdarg.h>
#include <math.h>
#include <memory>
#include <string>
#include <vector>
#include "assign.h"

using Microsoft::WRL::ComPtr;

// ---------------------------------------------------------------- GUIDs de energia
DEFINE_GUID(kGuidConsoleDisplayState, 0x6fe69556, 0x704a, 0x47a0, 0x8f, 0x24, 0xc2, 0x8d, 0x93, 0x6f, 0xda, 0x47);
DEFINE_GUID(kGuidPowerSavingStatus,   0xe00958c0, 0xc213, 0x4ace, 0xac, 0x77, 0xfe, 0xcc, 0xed, 0x2e, 0xee, 0xa5);
DEFINE_GUID(kGuidAcDcPowerSource,     0x5d3e9a59, 0xe9d5, 0x4b00, 0xa6, 0xbd, 0xff, 0x34, 0xff, 0x51, 0x65, 0x48);

// ---------------------------------------------------------------- mensagens / timers
enum : UINT { WM_APP_ME_EVENT = WM_APP + 1, WM_APP_DEVICE_LOST, WM_APP_TB_READY, WM_APP_START_EXTRAS };
// mensagens aceitas pela janela de controle do módulo da barra (AerialTaskbar.dll, dentro do Explorer)
enum : UINT { WM_TAP_CLEAR = WM_APP + 1, WM_TAP_NORMAL = WM_APP + 2 };
enum : UINT_PTR {
    T_ATTACH = 1,      // procura Progman/DefView
    T_INPUTDESK,       // espera o desktop "Default" virar desktop de entrada
    T_EASE,            // rampa de velocidade (ease-in)
    T_OCCLUSION,       // checagem periódica de oclusão (fallback dos hooks)
    T_OCCL_DEBOUNCE,   // checagem após eventos de janela
    T_LOCK_REWIND,     // volta ao 1º quadro depois da animação de bloqueio
    T_RELAYOUT,        // reposiciona após mudança de resolução
    T_SNAPSHOT,        // modo --snapshot
    T_RETRY_MEDIA,     // recria o media engine após erro
    T_WATCHDOG,        // confere se a janela filha ainda existe
    T_STATS,           // diagnóstico periódico no log
    T_REORDER,         // garante a ordem DefView > nós > WorkerW
    T_FIRSTFRAME,      // nova tentativa de obter o 1º quadro válido
    T_BRIDGE_OFF,      // remove a janela-ponte depois que a superfície no Progman já está na tela
    T_TASKVIEW,        // reavalia se a Visão de Tarefas está aberta
    T_LOAD_LIMIT,      // vídeo extra que não entregou o 1º quadro a tempo
};
constexpr UINT kLoadLimitMs = 10000;   // no boot real, abrir um vídeo sem aquecimento leva ~3,5 s

static const wchar_t* kCtlClass   = L"AerialWallpaper.Controller";
static const wchar_t* kChildClass = L"AerialWallpaper.Surface";
static const wchar_t* kBridgeClass = L"AerialWallpaper.Bridge";

// ---------------------------------------------------------------- configuração
struct Config {
    wchar_t video[kMaxSlots][MAX_PATH] = {};   // [0] = Video (principal); [1..] = Video2.. (vazio = usa o [0])
    int  easeInMs          = 1400;  // aceleração ao começar/retomar
    int  fadeInMs          = 0;     // fade ao anexar (0 = troca instantânea; quadro é idêntico)
    bool rewindOnLock      = true;  // volta ao 1º quadro ao bloquear (= imagem da tela de bloqueio)
    bool swapchain         = true;  // Renderer=swapchain (Media Engine apresenta direto) | frameserver (cópia por quadro)
    bool pauseOnSaver      = true;  // pausa com Economia de Energia
    bool pauseOnBattery    = false; // pausa sempre que estiver na bateria
    bool pauseWhenCovered  = true;  // pausa com janela maximizada / tela cheia
    bool log               = true;
    bool taskbarClear      = true;  // barra de tarefas transparente (módulo AerialTaskbar.dll no Explorer)
};

// ---------------------------------------------------------------- player (um por arquivo de vídeo)
struct Player {
    UINT id = 0;                       // muda quando o engine é encerrado, nunca reutilizado: identifica eventos e timers
    std::wstring path;
    ComPtr<IMFMediaEngine> me;
    ComPtr<IMFMediaEngineEx> mex;
    DWORD vw = 0, vh = 0;
    ComPtr<IUnknown> surface;
    bool frameReady = false;
    bool playing = false;
    bool covered = false;              // todos os monitores deste player estão cobertos
    bool loggedPlaying = false;
    int frameAttempts = 0;
    int mediaErrors = 0;
    ULONGLONG easeStart = 0;
};

// ---------------------------------------------------------------- estado global
static struct App {
    HINSTANCE hinst = nullptr;
    Config cfg;
    wchar_t dir[MAX_PATH] = L"";
    HANDLE logFile = INVALID_HANDLE_VALUE;
    ULONGLONG logonTick = 0;           // GetTickCount64 equivalente ao horário de logon

    // modos de linha de comando
    bool snapshot = false; wchar_t snapshotPath[MAX_PATH] = L"";
    POINT snapshotAt{ 0, 0 };          // --at X,Y em pixels físicos: monitor fotografado (0,0 = principal)
    bool hold = false;                 // nunca inicia o movimento (testes)

    HWND ctl = nullptr;                // janela controladora (top-level oculta)
    HWND child = nullptr;              // nossa superfície dentro do Progman
    HWND progman = nullptr;
    UINT msgTaskbarCreated = 0;

    ComPtr<ID3D11Device> d3d;
    ComPtr<IMFDXGIDeviceManager> dxgiMgr;
    UINT resetToken = 0;
    std::vector<std::unique_ptr<Player>> players;   // [0] = principal; só a thread principal acessa
    UINT lastPlayerId = 0;
    std::vector<std::wstring> failedVideos;         // vídeos extras ausentes ou com erro: usam o principal

    ComPtr<IDCompositionDevice> dcomp;
    struct Host {
        HWND hwnd = nullptr;
        ComPtr<IDCompositionTarget> target;
        ComPtr<IDCompositionVisual> root;
        std::vector<ComPtr<IDCompositionVisual>> visuals;
        void Reset() { visuals.clear(); root.Reset(); target.Reset(); }
    } childHost, bridgeHost;
    HWND bridge = nullptr;     // janela-ponte de fundo usada só no logon, antes do Explorer

    // estado
    bool attached = false;
    bool inputDesk = false;     // desktop "Default" é o desktop de entrada (LogonUI fora)
    bool locked = false;
    bool displayOff = false;
    bool saver = false;
    bool onBattery = false;
    bool everPlayed = false;
    bool suspended = false;
    ULONGLONG revealedAt = 0;
    ULONGLONG bridgeSince = 0;
    float easeFrom = 0.08f;

    std::vector<HWINEVENTHOOK> hooks;

    // barra de tarefas
    HANDLE tbWake = nullptr;       // acorda a thread de injeção (início e TaskbarCreated)
    bool taskView = false;         // Visão de Tarefas aberta -> barra no padrão do Windows
    HWND taskViewWnd = nullptr;
} g;

// ---------------------------------------------------------------- log
static void Log(const char* fmt, ...) {
    if (!g.cfg.log || g.logFile == INVALID_HANDLE_VALUE) return;
    char msg[1024];
    va_list ap; va_start(ap, fmt); vsnprintf(msg, sizeof msg, fmt, ap); va_end(ap);
    SYSTEMTIME st; GetLocalTime(&st);
    ULONGLONG now = GetTickCount64();
    LARGE_INTEGER qpc, f; QueryPerformanceCounter(&qpc); QueryPerformanceFrequency(&f);
    double boot = (double)qpc.QuadPart * 1000.0 / (double)f.QuadPart;
    char line[1300];
    int n = snprintf(line, sizeof line, "%02d:%02d:%02d.%03d  boot+%9.1fms  logon+%7lldms  %s\r\n",
                     st.wHour, st.wMinute, st.wSecond, st.wMilliseconds, boot,
                     g.logonTick ? (long long)(now - g.logonTick) : -1LL, msg);
    DWORD w; WriteFile(g.logFile, line, (DWORD)n, &w, nullptr);
}

static void OpenLog() {
    if (!g.cfg.log) return;
    wchar_t p[MAX_PATH], old[MAX_PATH];
    swprintf(p, MAX_PATH, L"%s\\logs", g.dir); CreateDirectoryW(p, nullptr);
    swprintf(p, MAX_PATH, L"%s\\logs\\aerial.log", g.dir);
    swprintf(old, MAX_PATH, L"%s\\logs\\aerial.prev.log", g.dir);
    if (!g.snapshot) MoveFileExW(p, old, MOVEFILE_REPLACE_EXISTING);
    else swprintf(p, MAX_PATH, L"%s\\logs\\snapshot.log", g.dir);
    // FILE_APPEND_DATA: cada WriteFile é um append atômico (log escrito por mais de uma thread)
    g.logFile = CreateFileW(p, FILE_APPEND_DATA, FILE_SHARE_READ, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
}

static void InitLogonTime() {
    WTSINFOW* info = nullptr; DWORD bytes = 0;
    if (WTSQuerySessionInformationW(WTS_CURRENT_SERVER_HANDLE, WTS_CURRENT_SESSION, WTSSessionInfo,
                                    (LPWSTR*)&info, &bytes) && info) {
        FILETIME nowFt; GetSystemTimeAsFileTime(&nowFt);
        ULONGLONG now = ((ULONGLONG)nowFt.dwHighDateTime << 32) | nowFt.dwLowDateTime;
        ULONGLONG logon = (ULONGLONG)info->LogonTime.QuadPart;
        if (logon && now > logon) {
            ULONGLONG ago = (now - logon) / 10000ULL;
            ULONGLONG tick = GetTickCount64();
            g.logonTick = tick > ago ? tick - ago : 0;
        }
        WTSFreeMemory(info);
    }
}

// ---------------------------------------------------------------- config
static bool IniBool(const wchar_t* ini, const wchar_t* key, bool def) {
    return GetPrivateProfileIntW(L"Wallpaper", key, def ? 1 : 0, ini) != 0;
}
static void VideoPath(const wchar_t* v, wchar_t (&out)[MAX_PATH]) {
    wchar_t p[MAX_PATH];
    if (v[0] && v[1] == L':') wcscpy(p, v);
    else swprintf(p, MAX_PATH, L"%s\\%s", g.dir, v);
    // forma canônica: o mesmo arquivo escrito de dois jeitos continua sendo um player só
    DWORD n = GetFullPathNameW(p, MAX_PATH, out, nullptr);
    if (!n || n >= MAX_PATH) wcscpy(out, p);
}
static void LoadConfig() {
    wchar_t ini[MAX_PATH]; swprintf(ini, MAX_PATH, L"%s\\aerial.ini", g.dir);
    wchar_t v[MAX_PATH];
    GetPrivateProfileStringW(L"Wallpaper", L"Video", L"media\\aerial.mp4", v, MAX_PATH, ini);
    VideoPath(v, g.cfg.video[0]);
    for (int i = 1; i < kMaxSlots; i++) {   // Video2..Video8 (opcionais)
        wchar_t key[16]; swprintf(key, 16, L"Video%d", i + 1);
        GetPrivateProfileStringW(L"Wallpaper", key, L"", v, MAX_PATH, ini);
        if (v[0]) VideoPath(v, g.cfg.video[i]);
    }
    g.cfg.easeInMs         = GetPrivateProfileIntW(L"Wallpaper", L"EaseInMs", g.cfg.easeInMs, ini);
    g.cfg.fadeInMs         = GetPrivateProfileIntW(L"Wallpaper", L"FadeInMs", g.cfg.fadeInMs, ini);
    g.cfg.rewindOnLock     = IniBool(ini, L"RewindOnLock", g.cfg.rewindOnLock);
    { wchar_t r[32]; GetPrivateProfileStringW(L"Wallpaper", L"Renderer", L"swapchain", r, 32, ini);
      g.cfg.swapchain = _wcsicmp(r, L"frameserver") != 0; }
    g.cfg.pauseOnSaver     = IniBool(ini, L"PauseOnEnergySaver", g.cfg.pauseOnSaver);
    g.cfg.pauseOnBattery   = IniBool(ini, L"PauseOnBattery", g.cfg.pauseOnBattery);
    g.cfg.pauseWhenCovered = IniBool(ini, L"PauseWhenCovered", g.cfg.pauseWhenCovered);
    g.cfg.log              = IniBool(ini, L"Log", g.cfg.log);
    g.cfg.taskbarClear     = IniBool(ini, L"TransparentTaskbar", g.cfg.taskbarClear);
}

// ---------------------------------------------------------------- aquecimento (logon)
// No logon o disco e a CPU estão disputados (Explorer, apps de inicialização, Defender). Enquanto a
// thread principal cria o dispositivo D3D (que carrega o driver da GPU), esta thread carrega as DLLs
// do pipeline de vídeo e lê o início do MP4 (índice + 1º GOP) para o cache — tudo em paralelo.
static void CreateWarmSource();
static double MsSince(const LARGE_INTEGER& a) {
    LARGE_INTEGER f, b; QueryPerformanceFrequency(&f); QueryPerformanceCounter(&b);
    return (b.QuadPart - a.QuadPart) * 1000.0 / f.QuadPart;
}
// O Media Engine, ao ser criado e ao montar a topologia, consulta o catálogo de codecs (que inclui
// codecs empacotados da Store, via StateRepository) e abre a saída de áudio (AudioSrv). Logo após o
// logon esses serviços respondem devagar; estas threads fazem as mesmas consultas antes, em paralelo.
static DWORD WINAPI WarmCodecsThread(void*) {
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    LARGE_INTEGER a; QueryPerformanceCounter(&a);
    MFT_REGISTER_TYPE_INFO in = { MFMediaType_Video, MFVideoFormat_H264 };
    IMFActivate** acts = nullptr; UINT32 n = 0;
    HRESULT hr = MFTEnumEx(MFT_CATEGORY_VIDEO_DECODER, MFT_ENUM_FLAG_SYNCMFT | MFT_ENUM_FLAG_ASYNCMFT | MFT_ENUM_FLAG_HARDWARE |
                           MFT_ENUM_FLAG_SORTANDFILTER, &in, nullptr, &acts, &n);
    for (UINT32 i = 0; i < n; i++) acts[i]->Release();
    CoTaskMemFree(acts);
    Log("aquecimento: catálogo de decodificadores H.264 (%u, hr=0x%08lx, %.0f ms)", n, hr, MsSince(a));
    return 0;
}
static DWORD WINAPI WarmAudioThread(void*) {
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    LARGE_INTEGER a; QueryPerformanceCounter(&a);
    ComPtr<IMMDeviceEnumerator> en; ComPtr<IMMDevice> dev; ComPtr<IAudioClient> ac;
    HRESULT hr = CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&en));
    if (SUCCEEDED(hr)) hr = en->GetDefaultAudioEndpoint(eRender, eConsole, &dev);
    if (SUCCEEDED(hr)) hr = dev->Activate(__uuidof(IAudioClient), CLSCTX_INPROC_SERVER, nullptr, (void**)ac.GetAddressOf());
    Log("aquecimento: saída de áudio (hr=0x%08lx, %.0f ms)", hr, MsSince(a));
    return 0;
}

static DWORD WINAPI WarmupThread(void*) {
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    MFStartup(MF_VERSION, MFSTARTUP_LITE);
    CreateWarmSource();   // assíncrono: completa em CompleteWarmSource
    for (auto fn : { WarmCodecsThread, WarmAudioThread })
        if (HANDLE t = CreateThread(nullptr, 0, fn, nullptr, 0, nullptr)) { SetThreadPriority(t, THREAD_PRIORITY_ABOVE_NORMAL); CloseHandle(t); }
    static const wchar_t* dlls[] = { L"mfcore.dll", L"mfmediaengine.dll", L"mfmp4srcsnk.dll", L"msmpeg2vdec.dll",
                                     L"msvproc.dll", L"dxva2.dll", L"mfperfhelper.dll", L"rtworkq.dll", L"mfsensorgroup.dll" };
    LARGE_INTEGER f, a, b; QueryPerformanceFrequency(&f); QueryPerformanceCounter(&a);
    for (const wchar_t* d : dlls) LoadLibraryExW(d, nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    QueryPerformanceCounter(&b);
    Log("aquecimento: DLLs de mídia carregadas (%.0f ms)", (b.QuadPart - a.QuadPart) * 1000.0 / f.QuadPart);
    HANDLE h = CreateFileW(g.cfg.video[0], GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                           FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    QueryPerformanceCounter(&a);
    Log("aquecimento: vídeo aberto (%.0f ms)", (a.QuadPart - b.QuadPart) * 1000.0 / f.QuadPart);
    if (h != INVALID_HANDLE_VALUE) {
        const DWORD chunk = 1 << 20; void* buf = VirtualAlloc(nullptr, chunk, MEM_COMMIT, PAGE_READWRITE);
        DWORD rd = 0; ULONGLONG total = 0;
        while (buf && total < (12ull << 20) && ReadFile(h, buf, chunk, &rd, nullptr) && rd) total += rd;   // ~5 s de vídeo
        if (buf) VirtualFree(buf, 0, MEM_RELEASE);
        CloseHandle(h);
        QueryPerformanceCounter(&b);
        Log("aquecimento: %llu MB do vídeo no cache (%.0f ms)", total >> 20, (b.QuadPart - a.QuadPart) * 1000.0 / f.QuadPart);
    }
    // MFShutdown/CoUninitialize omitidos de propósito: a fonte criada aqui vive no processo inteiro
    return 0;
}

static void StartWarmup() {
    if (HANDLE t = CreateThread(nullptr, 0, WarmupThread, nullptr, 0, nullptr)) {
        SetThreadPriority(t, THREAD_PRIORITY_ABOVE_NORMAL); CloseHandle(t);
    }
}

// ---------------------------------------------------------------- media engine notify
struct Notify final : IMFMediaEngineNotify {
    LONG ref = 1;
    const UINT player;   // Player::id; eventos de um player já liberado são descartados na thread principal
    explicit Notify(UINT id) : player(id) {}
    STDMETHODIMP QueryInterface(REFIID riid, void** ppv) override {
        if (riid == __uuidof(IUnknown) || riid == __uuidof(IMFMediaEngineNotify)) {
            *ppv = static_cast<IMFMediaEngineNotify*>(this); AddRef(); return S_OK;
        }
        *ppv = nullptr; return E_NOINTERFACE;
    }
    STDMETHODIMP_(ULONG) AddRef() override { return InterlockedIncrement(&ref); }
    STDMETHODIMP_(ULONG) Release() override { LONG r = InterlockedDecrement(&ref); if (!r) delete this; return r; }
    STDMETHODIMP EventNotify(DWORD ev, DWORD_PTR p1, DWORD p2) override {
        if (ev == MF_MEDIA_ENGINE_EVENT_NOTIFYSTABLESTATE) { SetEvent((HANDLE)p1); return S_OK; }
        if (g.ctl) PostMessageW(g.ctl, WM_APP_ME_EVENT, ((WPARAM)player << 32) | ev, MAKELPARAM((WORD)p1, 0) | ((LPARAM)p2 << 32));
        return S_OK;
    }
};

// ---------------------------------------------------------------- fonte MP4 direta
// Medido no boot real: entre "loadstart" e "durationchange" o Media Engine gastava ~3,5 s com o
// arquivo já no cache. Esse trecho é o resolvedor de fontes do MF, que enumera/instancia manipuladores
// registrados (inclusive codecs empacotados da Store, cujo catálogo fica lento no logon). Aqui a
// fonte MPEG-4 é criada direto pelo CLSID do manipulador, numa thread própria, desde o 1º ms do
// processo; uma extensão do Media Engine entrega essa fonte pronta quando ele a pede.
// IMFByteStreamHandler (mfidl.h do SDK; ausente nos headers do mingw)
struct DECLSPEC_UUID("BB420AA4-765B-4a1f-91FE-D6A8A143924C") IMFByteStreamHandler : IUnknown {
    virtual HRESULT STDMETHODCALLTYPE BeginCreateObject(IMFByteStream*, LPCWSTR, DWORD, IUnknown* props, IUnknown** cancel, IMFAsyncCallback*, IUnknown*) = 0;
    virtual HRESULT STDMETHODCALLTYPE EndCreateObject(IMFAsyncResult*, MF_OBJECT_TYPE*, IUnknown**) = 0;
    virtual HRESULT STDMETHODCALLTYPE CancelObjectCreation(IUnknown*) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetMaxNumberOfBytesRequiredForResolution(QWORD*) = 0;
};
__CRT_UUID_DECL(IMFByteStreamHandler, 0xbb420aa4, 0x765b, 0x4a1f, 0x91, 0xfe, 0xd6, 0xa8, 0xa1, 0x43, 0x92, 0x4c)
static const CLSID kClsidMpeg4Handler = { 0x271C3902, 0x6095, 0x4c45, { 0xA2, 0x2F, 0x20, 0x09, 0x18, 0x16, 0xEE, 0x9E } };
static struct WarmSource {
    SRWLOCK lock = SRWLOCK_INIT;
    HRESULT hr = E_PENDING;            // E_PENDING enquanto cria; depois S_OK ou o erro
    bool consumed = false;             // uma fonte só pode ser usada uma vez
    ComPtr<IMFMediaSource> src;
    ComPtr<IMFAsyncCallback> cb;       // pedido do Media Engine aguardando a fonte
    ComPtr<IUnknown> state;
} W;

static void DeliverWarmSource(IMFAsyncCallback* cb, IUnknown* state, HRESULT hr, IMFMediaSource* src) {
    ComPtr<IMFAsyncResult> r;
    if (SUCCEEDED(MFCreateAsyncResult(src, cb, state, &r))) { r->SetStatus(hr); MFInvokeCallback(r.Get()); }
}

static void CompleteWarmSource(HRESULT hr, IMFMediaSource* src) {
    ComPtr<IMFAsyncCallback> cb; ComPtr<IUnknown> st;
    AcquireSRWLockExclusive(&W.lock);
    W.hr = hr; W.src = src;
    if (W.cb) { cb = W.cb; st = W.state; W.cb.Reset(); W.state.Reset(); W.consumed = true; }
    ReleaseSRWLockExclusive(&W.lock);
    Log("fonte MP4 direta: %s (hr=0x%08lx)%s", SUCCEEDED(hr) ? "pronta" : "falhou", hr, cb ? " -> entregue ao Media Engine" : "");
    if (cb) DeliverWarmSource(cb.Get(), st.Get(), hr, src);
}

struct HandlerCb final : IMFAsyncCallback {
    LONG ref = 1; ComPtr<IMFByteStreamHandler> h;
    STDMETHODIMP QueryInterface(REFIID riid, void** ppv) override {
        if (riid == __uuidof(IUnknown) || riid == __uuidof(IMFAsyncCallback)) { *ppv = static_cast<IMFAsyncCallback*>(this); AddRef(); return S_OK; }
        *ppv = nullptr; return E_NOINTERFACE;
    }
    STDMETHODIMP_(ULONG) AddRef() override { return InterlockedIncrement(&ref); }
    STDMETHODIMP_(ULONG) Release() override { LONG r = InterlockedDecrement(&ref); if (!r) delete this; return r; }
    STDMETHODIMP GetParameters(DWORD*, DWORD*) override { return E_NOTIMPL; }
    STDMETHODIMP Invoke(IMFAsyncResult* r) override {
        MF_OBJECT_TYPE t = MF_OBJECT_INVALID; ComPtr<IUnknown> o; ComPtr<IMFMediaSource> src;
        HRESULT hr = h->EndCreateObject(r, &t, &o);
        if (SUCCEEDED(hr)) hr = o.As(&src);
        CompleteWarmSource(hr, src.Get());
        return S_OK;
    }
};

static void CreateWarmSource() {
    ComPtr<IMFByteStream> bs; ComPtr<IMFByteStreamHandler> h; ComPtr<IUnknown> cookie;
    HRESULT hr = MFCreateFile(MF_ACCESSMODE_READ, MF_OPENMODE_FAIL_IF_NOT_EXIST, MF_FILEFLAGS_NONE, g.cfg.video[0], &bs);
    if (SUCCEEDED(hr)) hr = CoCreateInstance(kClsidMpeg4Handler, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&h));
    if (SUCCEEDED(hr)) {
        HandlerCb* cb = new HandlerCb(); cb->h = h;
        hr = h->BeginCreateObject(bs.Get(), g.cfg.video[0], MF_RESOLUTION_MEDIASOURCE | MF_RESOLUTION_READ, nullptr, &cookie, cb, nullptr);
        cb->Release();
    }
    if (FAILED(hr)) CompleteWarmSource(hr, nullptr);
}

struct EngineExt final : IMFMediaEngineExtension {
    LONG ref = 1;
    STDMETHODIMP QueryInterface(REFIID riid, void** ppv) override {
        if (riid == __uuidof(IUnknown) || riid == __uuidof(IMFMediaEngineExtension)) { *ppv = static_cast<IMFMediaEngineExtension*>(this); AddRef(); return S_OK; }
        *ppv = nullptr; return E_NOINTERFACE;
    }
    STDMETHODIMP_(ULONG) AddRef() override { return InterlockedIncrement(&ref); }
    STDMETHODIMP_(ULONG) Release() override { LONG r = InterlockedDecrement(&ref); if (!r) delete this; return r; }
    STDMETHODIMP CanPlayType(BOOL audioOnly, BSTR, MF_MEDIA_ENGINE_CANPLAY* ans) override {
        *ans = audioOnly ? MF_MEDIA_ENGINE_CANPLAY_NOT_SUPPORTED : MF_MEDIA_ENGINE_CANPLAY_MAYBE; return S_OK;
    }
    STDMETHODIMP BeginCreateObject(BSTR url, IMFByteStream*, MF_OBJECT_TYPE type, IUnknown** cancel, IMFAsyncCallback* cb, IUnknown* state) override {
        if (cancel) *cancel = nullptr;
        Log("extensão: pedido tipo=%d url=%ls", (int)type, url ? url : L"(nulo)");
        if (type != MF_OBJECT_MEDIASOURCE) return MF_E_UNSUPPORTED_SCHEME;   // só o vídeo principal usa a extensão
        AcquireSRWLockExclusive(&W.lock);
        if (W.consumed || (FAILED(W.hr) && W.hr != E_PENDING)) { ReleaseSRWLockExclusive(&W.lock); return MF_E_UNSUPPORTED_SCHEME; }
        if (W.hr == E_PENDING) {   // ainda criando: entrega quando ficar pronta
            W.cb = cb; W.state = state;
            ReleaseSRWLockExclusive(&W.lock);
            Log("Media Engine pediu a fonte; aguardando a fonte direta");
            return S_OK;
        }
        ComPtr<IMFMediaSource> src = W.src; W.src.Reset(); W.consumed = true;
        ReleaseSRWLockExclusive(&W.lock);
        Log("Media Engine pediu a fonte; fonte direta já pronta");
        DeliverWarmSource(cb, state, S_OK, src.Get());
        return S_OK;
    }
    STDMETHODIMP CancelObjectCreation(IUnknown*) override { return E_NOTIMPL; }
    STDMETHODIMP EndCreateObject(IMFAsyncResult* r, IUnknown** obj) override {
        *obj = nullptr; HRESULT hr = r->GetStatus();
        if (FAILED(hr)) return hr;
        return r->GetObject(obj);
    }
};

// ---------------------------------------------------------------- utilidades de janela
static bool InputDesktopIsOurs() {
    HDESK d = OpenInputDesktop(0, FALSE, DESKTOP_READOBJECTS);
    if (!d) return false;
    wchar_t name[64] = L""; DWORD need = 0;
    GetUserObjectInformationW(d, UOI_NAME, name, sizeof name, &need);
    CloseDesktop(d);
    return _wcsicmp(name, L"Default") == 0;
}


// ---------------------------------------------------------------- thread de render (frame-server)
// Acorda no clock do compositor do Windows 11 só enquanto o vídeo toca; pausado, dorme num evento.
typedef DWORD (WINAPI* WaitCompositorClockFn)(UINT, const HANDLE*, DWORD);
static struct Render {
    HANDLE thread = nullptr, wake = nullptr;
    volatile LONG quit = 0, once = 0;
    volatile ULONGLONG pumpUntil = 0;   // mantém OnVideoStreamTick rodando (seek com vídeo pausado)
    volatile bool playing = false;
    ComPtr<IMFMediaEngine> me;          // o do player principal: o frame-server tem um vídeo só
    DWORD vw = 0, vh = 0;
    ComPtr<IDXGISwapChain1> sc;
    WaitCompositorClockFn waitClock = nullptr;
    ComPtr<IDXGIOutput> output;
    SRWLOCK lock = SRWLOCK_INIT;   // protege sc/me/vw/vh durante recriação
} R;

static void RequestRender() { InterlockedExchange(&R.once, 1); if (R.wake) SetEvent(R.wake); }

// ---------------------------------------------------------------- players e monitores
static bool IsMain(const Player& p) { return SamePath(p.path, g.cfg.video[0]); }
static Player* FindPlayer(UINT id) {
    for (auto& p : g.players) if (id && p->id == id) return p.get();
    return nullptr;
}

// Timers por player: o id do player vai acima dos 8 bits do T_*, então um não cancela o do outro.
static UINT_PTR PlayerTimer(const Player& p, UINT_PTR t) { return ((UINT_PTR)p.id << 8) | t; }

struct Monitor { RECT rc, work; bool primary; std::wstring path; };

// Monitores de agora, cada um com o vídeo que lhe cabe. Nada fica guardado: quem monta a composição
// ou mede a cobertura usa sempre a geometria atual, mesmo antes do T_RELAYOUT.
static std::vector<Monitor> EnumMonitors() {
    std::vector<Monitor> mons;
    EnumDisplayMonitors(nullptr, nullptr, [](HMONITOR hm, HDC, LPRECT r, LPARAM l) -> BOOL {
        MONITORINFO mi{ sizeof mi };
        if (!GetMonitorInfoW(hm, &mi)) { mi.rcMonitor = mi.rcWork = *r; mi.dwFlags = 0; }
        ((std::vector<Monitor>*)l)->push_back({ mi.rcMonitor, mi.rcWork, (mi.dwFlags & MONITORINFOF_PRIMARY) != 0, L"" });
        return TRUE; }, (LPARAM)&mons);
    std::vector<MonitorDesc> desc;
    for (const Monitor& m : mons) desc.push_back({ m.rc, m.primary });
    std::vector<int> slots = AssignSlots(desc);
    if (g.snapshot) {   // --snapshot: todos mostram o vídeo do monitor fotografado
        int shot = 0;
        for (size_t i = 0; i < mons.size(); i++) if (PtInRect(&mons[i].rc, g.snapshotAt)) shot = slots[i];
        slots.assign(slots.size(), shot);
    }
    // frame-server: um vídeo só, o principal
    for (size_t i = 0; i < mons.size(); i++) mons[i].path = VideoForSlot(g.cfg.video, g.cfg.swapchain ? slots[i] : 0, g.failedVideos);
    return mons;
}

static std::vector<bool> ReadyFlags() {
    std::vector<bool> r;
    for (auto& p : g.players) r.push_back(p->frameReady);
    return r;
}
static bool AnyReady() {
    for (auto& p : g.players) if (p->frameReady) return true;
    return false;
}
// Já dá para cobrir o desktop? O 0x052C cria um WorkerW ainda sem pintura (preto), então todo monitor
// precisa ter o que mostrar por cima. Quem falha ou estoura o T_LOAD_LIMIT sai de g.players, e por isso
// a espera sempre termina. Depende só do estado atual: vale no logon e no reinício do Explorer.
static bool ReadyToShow() { return AllReady(ReadyFlags()); }

static int PlayerIndex(const std::wstring& path) {
    for (size_t i = 0; i < g.players.size(); i++) if (SamePath(g.players[i]->path, path)) return (int)i;
    return -1;
}

// ---------------------------------------------------------------- reprodução
static void SetPlaybackRateSafe(Player& p, double r) { if (p.me) p.me->SetPlaybackRate(r); }

static void SetPlaying(Player& p, bool on) {
    p.playing = on;
    if (!g.cfg.swapchain && IsMain(p)) R.playing = on;   // a thread de render só acorda no frame-server
}

static void StartPlayback(Player& p, bool ease) {
    if (!p.me || p.playing) return;
    SetPlaying(p, true);
    if (ease && g.cfg.easeInMs > 0) {
        p.easeStart = GetTickCount64();
        SetPlaybackRateSafe(p, g.easeFrom);
        SetTimer(g.ctl, PlayerTimer(p, T_EASE), 33, nullptr);
    } else {
        SetPlaybackRateSafe(p, 1.0);
    }
    p.me->Play();
    g.everPlayed = true;
    SetEvent(R.wake);
    Log("player %u: play (ease=%d)", p.id, ease ? g.cfg.easeInMs : 0);
}

static void StopPlayback(Player& p, const char* why) {
    if (!p.me || !p.playing) return;
    SetPlaying(p, false);
    KillTimer(g.ctl, PlayerTimer(p, T_EASE));
    p.me->Pause();
    Log("player %u: pause (%s)", p.id, why);
}

static void ApplyState() {
    // condições que valem para todos; prontidão e cobertura são de cada player
    bool wantAll = g.attached && g.inputDesk && !g.locked && !g.displayOff && !g.suspended
             && !(g.cfg.pauseOnSaver && g.saver) && !(g.cfg.pauseOnBattery && g.onBattery) && !g.hold && !g.snapshot;
    for (auto& pp : g.players) {
        Player& p = *pp;
        bool want = wantAll && p.frameReady && !(g.cfg.pauseWhenCovered && p.covered);
        if (want && !p.playing) {
            // Desktop acabou de ser revelado (LogonUI/tela de bloqueio saindo) e o vídeo já estava pronto:
            // começa em velocidade normal, a partir do mesmo quadro da tela de senha — como no macOS.
            // Caso contrário (o papel de parede estático já estava visível), entra com a rampa suave.
            bool atReveal = g.revealedAt && GetTickCount64() - g.revealedAt < 400;
            StartPlayback(p, !atReveal);
        }
        else if (!want && p.playing) {
            const char* why = g.locked ? "locked" : g.displayOff ? "display off" : p.covered ? "covered"
                            : g.saver ? "energy saver" : g.onBattery ? "battery" : g.suspended ? "suspend"
                            : !g.inputDesk ? "secure desktop" : "detached";
            StopPlayback(p, why);
        }
    }
}

static void Detach(const char* why);
static void CreateBridge();

// ---------------------------------------------------------------- oclusão
static bool IsCoveringWindow(HWND h, const RECT& work, const RECT& mon) {
    if (h == g.ctl || h == g.child || h == g.bridge || !IsWindowVisible(h) || IsIconic(h)) return false;
    wchar_t cls[64] = L""; GetClassNameW(h, cls, 64);
    if (!wcscmp(cls, L"Progman") || !wcscmp(cls, L"WorkerW") || !wcscmp(cls, L"Shell_TrayWnd") ||
        !wcscmp(cls, L"Shell_SecondaryTrayWnd")) return false;
    BOOL cloaked = FALSE; DwmGetWindowAttribute(h, DWMWA_CLOAKED, &cloaked, sizeof cloaked);
    if (cloaked) return false;
    LONG ex = GetWindowLongW(h, GWL_EXSTYLE);
    if ((ex & WS_EX_LAYERED) && (ex & WS_EX_TRANSPARENT)) return false;  // overlays click-through
    if (ex & WS_EX_LAYERED) {
        BYTE a = 255; DWORD flags = 0;
        if (GetLayeredWindowAttributes(h, nullptr, &a, &flags) && (flags & LWA_ALPHA) && a < 250) return false;
    }
    RECT r;
    if (FAILED(DwmGetWindowAttribute(h, DWMWA_EXTENDED_FRAME_BOUNDS, &r, sizeof r))) GetWindowRect(h, &r);
    // Janela maximizada cobre a área de trabalho; tela cheia cobre o monitor inteiro.
    bool coversWork = r.left <= work.left && r.top <= work.top && r.right >= work.right && r.bottom >= work.bottom;
    bool coversMon  = r.left <= mon.left && r.top <= mon.top && r.right >= mon.right && r.bottom >= mon.bottom;
    // A folga vale só para a janela maximizada NESTE monitor: com monitores empilhados, a do vizinho
    // tem a mesma faixa horizontal.
    LONG cy = r.top + (r.bottom - r.top) / 2;
    bool zoomedHere = IsZoomed(h) && cy >= mon.top && cy < mon.bottom && r.left <= work.left + 8 && r.right >= work.right - 8;
    return coversWork || coversMon || zoomedHere;
}

static bool MonitorCovered(const Monitor& m) {
    struct P { RECT w, m; bool hit; } p{ m.work, m.rc, false };
    EnumWindows([](HWND h, LPARAM l) -> BOOL {
        auto* pp = (P*)l;
        if (IsCoveringWindow(h, pp->w, pp->m)) { pp->hit = true; return FALSE; }
        return TRUE;
    }, (LPARAM)&p);
    return p.hit;
}

static void CheckOcclusion() {
    // Sem SHQueryUserNotificationState: ela consulta o Explorer e bloqueia enquanto ele inicializa.
    // Jogos (exclusivo ou borderless) cobrem o monitor inteiro e são detectados abaixo.
    ULONGLONG t0 = GetTickCount64();
    std::vector<int> playerOf; std::vector<bool> monCovered;
    for (const Monitor& m : EnumMonitors()) {
        playerOf.push_back(PlayerIndex(m.path)); monCovered.push_back(MonitorCovered(m));
    }
    std::vector<bool> cov = CoveredPlayers(playerOf, monCovered, g.players.size());
    ULONGLONG dt = GetTickCount64() - t0;
    if (dt > 50) Log("aviso: checagem de oclusão levou %llu ms", dt);
    bool changed = false;
    for (size_t i = 0; i < g.players.size(); i++) {
        Player& p = *g.players[i];
        if (cov[i] == p.covered) continue;
        p.covered = cov[i]; changed = true;
        Log("player %u: covered=%d", p.id, p.covered);
    }
    if (changed) ApplyState();
}

static void Detach(const char* why) {
    if (g.child && IsWindow(g.child)) { HWND c = g.child; g.child = nullptr; DestroyWindow(c); }
    g.child = nullptr; g.attached = false; g.childHost.Reset();
    Log("desanexado (%s); procurando novo Progman", why);
    if (g.tbWake) SetEvent(g.tbWake);   // Explorer novo: a barra nova recebe o módulo assim que existir
    CreateBridge();   // cobre o Explorer novo enquanto ele monta o desktop
    ApplyState();
    SetTimer(g.ctl, T_ATTACH, 15, nullptr);
}

static void CheckTaskView();
static void CALLBACK WinEventProc(HWINEVENTHOOK, DWORD ev, HWND h, LONG idObj, LONG, DWORD, DWORD) {
    if (idObj != OBJID_WINDOW) return;
    if (g.cfg.taskbarClear && h) {
        wchar_t cls[32];
        if ((h == g.taskViewWnd) || (GetClassNameW(h, cls, 32) && !wcscmp(cls, L"XamlExplorerHostIslandWindow"))) {
            CheckTaskView();   // imediato: a barra muda junto com a abertura da Visão de Tarefas
            SetTimer(g.ctl, T_TASKVIEW, 250, nullptr);   // e confirma depois da animação
        }
    }
    if (ev == EVENT_OBJECT_DESTROY && h && h == g.progman && g.attached) { Detach("Progman destruído"); return; }
    if (ev == EVENT_OBJECT_SHOW && h && g.attached && h != g.child && GetParent(h) == g.progman) {
        SetTimer(g.ctl, T_REORDER, 1, nullptr); return;
    }
    SetTimer(g.ctl, T_OCCL_DEBOUNCE, 120, nullptr);
}

// ---------------------------------------------------------------- barra de tarefas transparente
// A barra do Windows 11 é XAML dentro do Explorer. AerialTaskbar.dll é carregado lá pela API oficial
// de diagnóstico XAML (InitializeXamlDiagnosticsEx, a mesma via do TranslucentTB) e zera a opacidade
// do fundo (BackgroundFill) e da linha (BackgroundStroke). O módulo cria uma janela message-only
// "AerialTaskbarTAP" na thread da barra; daqui só mandamos "transparente" ou "padrão".
typedef HRESULT (WINAPI* PFN_IXDE)(PCWSTR, DWORD, PCWSTR, PCWSTR, CLSID, PCWSTR);
static const CLSID kClsidAerialTap = { 0x8993d2bb, 0x4b25, 0x434c, { 0xbc, 0x54, 0xef, 0x2b, 0x92, 0xa9, 0x20, 0x41 } };

static HWND TapWindowFor(DWORD pid) {
    for (HWND w = nullptr; (w = FindWindowExW(HWND_MESSAGE, w, L"AerialTaskbarTAP", nullptr)); ) {
        DWORD p = 0; GetWindowThreadProcessId(w, &p);
        if (p == pid) return w;
    }
    return nullptr;
}
static HWND TapWindow() {
    HWND tray = FindWindowW(L"Shell_TrayWnd", nullptr);
    DWORD pid = 0; if (tray) GetWindowThreadProcessId(tray, &pid);
    return pid ? TapWindowFor(pid) : nullptr;
}
static void SendTaskbarState() {
    if (!g.cfg.taskbarClear) return;
    if (HWND w = TapWindow()) PostMessageW(w, g.taskView ? WM_TAP_NORMAL : WM_TAP_CLEAR, 0, 0);
}

static DWORD WINAPI TaskbarThread(void*) {
    wchar_t dll[MAX_PATH]; swprintf(dll, MAX_PATH, L"%s\\AerialTaskbar.dll", g.dir);
    PFN_IXDE ixde = nullptr;
    DWORD injectedPid = 0;
    for (;;) {
        WaitForSingleObject(g.tbWake, INFINITE);
        ULONGLONG start = GetTickCount64(), lastTry = 0;
        bool logged = false;
        while (GetTickCount64() - start < 120000) {
            HWND tray = FindWindowW(L"Shell_TrayWnd", nullptr);
            DWORD pid = 0; if (tray) GetWindowThreadProcessId(tray, &pid);
            if (!pid) { Sleep(25); continue; }
            if (TapWindowFor(pid)) {
                Log("barra: módulo ativo no Explorer (pid %lu, %llu ms)", pid, GetTickCount64() - start);
                PostMessageW(g.ctl, WM_APP_TB_READY, 0, 0);
                break;
            }
            if (pid != injectedPid && GetTickCount64() - lastTry >= 50) {
                lastTry = GetTickCount64();
                if (!ixde) {
                    HMODULE x = LoadLibraryExW(L"Windows.UI.Xaml.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
                    ixde = x ? (PFN_IXDE)GetProcAddress(x, "InitializeXamlDiagnosticsEx") : nullptr;
                    if (!ixde) { Log("barra: InitializeXamlDiagnosticsEx indisponível"); break; }
                }
                HRESULT hr = E_FAIL;
                for (int i = 1; i <= 20; i++) {
                    wchar_t conn[40]; swprintf(conn, 40, L"VisualDiagConnection%d", i);
                    hr = ixde(conn, pid, L"", dll, kClsidAerialTap, L"");
                    if (hr != HRESULT_FROM_WIN32(ERROR_NOT_FOUND)) break;
                }
                if (SUCCEEDED(hr)) { injectedPid = pid; Log("barra: módulo carregado no Explorer (pid %lu)", pid); }
                else if (!logged) { logged = true; Log("barra: Explorer ainda sem XAML (hr=0x%08lx); tentando de novo", hr); }
            }
            Sleep(10);   // a janela do módulo aparece quando a árvore da barra é montada
        }
    }
}

static void StartTaskbar() {
    if (!g.cfg.taskbarClear) return;
    g.tbWake = CreateEventW(nullptr, FALSE, TRUE, nullptr);   // já sinalizado: tenta no início
    if (HANDLE t = CreateThread(nullptr, 0, TaskbarThread, nullptr, 0, nullptr)) {
        SetThreadPriority(t, THREAD_PRIORITY_ABOVE_NORMAL); CloseHandle(t);
    }
}

// Visão de Tarefas: XamlExplorerHostIslandWindow que cobre o monitor inteiro, inclusive a barra.
// (O Alt+Tab usa a mesma classe, mas só cobre a área de trabalho; não depende do idioma.)
static bool IsTaskViewWindow(HWND w) {
    if (!IsWindowVisible(w)) return false;
    BOOL cloaked = FALSE; DwmGetWindowAttribute(w, DWMWA_CLOAKED, &cloaked, sizeof cloaked);
    if (cloaked) return false;
    RECT r; GetWindowRect(w, &r);
    MONITORINFO mi{ sizeof mi }; GetMonitorInfoW(MonitorFromWindow(w, MONITOR_DEFAULTTONEAREST), &mi);
    return r.left <= mi.rcMonitor.left && r.top <= mi.rcMonitor.top && r.right >= mi.rcMonitor.right && r.bottom >= mi.rcMonitor.bottom;
}
static void CheckTaskView() {
    HWND found = nullptr;
    for (HWND w = nullptr; (w = FindWindowExW(nullptr, w, L"XamlExplorerHostIslandWindow", nullptr)); )
        if (IsTaskViewWindow(w)) { found = w; break; }
    bool tv = found != nullptr;
    g.taskViewWnd = found;
    if (tv != g.taskView) {
        g.taskView = tv;
        Log("barra: Visão de Tarefas %s", tv ? "aberta -> padrão" : "fechada -> transparente");
        SendTaskbarState();
    }
}

// ---------------------------------------------------------------- composição
// Cada monitor mostra a superfície do player dele; enquanto esse player carrega (monitor recém-ligado),
// a do principal. Sem nenhum dos dois, a janela fica transparente ali.
static void BuildHost(App::Host& host, bool fade = true) {
    if (!g.dcomp || !host.hwnd || !AnyReady()) { host.Reset(); return; }
    // O alvo é reaproveitado: trocar só a raiz é atômico no Commit, então a entrada de um vídeo
    // não pisca o monitor que já estava tocando.
    if (!host.target && FAILED(g.dcomp->CreateTargetForHwnd(host.hwnd, TRUE, &host.target))) {
        host.Reset(); Log("CreateTargetForHwnd falhou"); return;
    }
    ComPtr<IDCompositionVisual> root; std::vector<ComPtr<IDCompositionVisual>> visuals;
    g.dcomp->CreateVisual(&root);

    POINT origin{ 0, 0 }; ClientToScreen(host.hwnd, &origin);
    std::vector<Monitor> mons = EnumMonitors();
    const std::vector<bool> ready = ReadyFlags();
    size_t shown = 0;
    for (const Monitor& mon : mons) {
        int idx = ShownPlayer(PlayerIndex(mon.path), ready);
        if (idx < 0) continue;
        const Player* p = g.players[idx].get();
        const RECT& m = mon.rc;
        float mw = (float)(m.right - m.left), mh = (float)(m.bottom - m.top);
        ComPtr<IDCompositionVisual> holder, vid;
        g.dcomp->CreateVisual(&holder);
        g.dcomp->CreateVisual(&vid);
        holder->SetOffsetX((float)(m.left - origin.x));
        holder->SetOffsetY((float)(m.top - origin.y));
        vid->SetContent(p->surface.Get());
        float s = std::max(mw / (float)p->vw, mh / (float)p->vh);   // "preencher" (cover)
        float ox = (mw - p->vw * s) * 0.5f, oy = (mh - p->vh * s) * 0.5f;
        if (fabsf(s - 1.0f) > 1e-4f || fabsf(ox) > 0.01f || fabsf(oy) > 0.01f) {
            D2D_MATRIX_3X2_F mx{ { { s, 0, 0, s, ox, oy } } };
            vid->SetTransform(mx);
            vid->SetBitmapInterpolationMode(DCOMPOSITION_BITMAP_INTERPOLATION_MODE_LINEAR);
            D2D_RECT_F clip{ 0, 0, mw, mh };
            holder->SetClip(clip);
        }
        holder->AddVisual(vid.Get(), FALSE, nullptr);
        root->AddVisual(holder.Get(), TRUE, nullptr);
        visuals.push_back(holder); visuals.push_back(vid);
        shown++;
    }

    if (fade && g.cfg.fadeInMs > 0 && &host == &g.childHost && !g.bridge) {
        ComPtr<IDCompositionEffectGroup> fx; ComPtr<IDCompositionAnimation> an;
        g.dcomp->CreateEffectGroup(&fx); g.dcomp->CreateAnimation(&an);
        double d = g.cfg.fadeInMs / 1000.0;
        an->AddCubic(0.0, 0.0f, (float)(1.0 / d), 0.0f, 0.0f);
        an->End(d, 1.0f);
        fx->SetOpacity(an.Get());
        root->SetEffect(fx.Get());
    }
    host.target->SetRoot(root.Get());
    HRESULT hr = g.dcomp->Commit();
    host.root = root; host.visuals.swap(visuals);
    Log("%s: commit hr=0x%08lx (%zu de %zu monitor(es))", &host == &g.childHost ? "superfície" : "ponte", hr, shown, mons.size());
}

static void BuildVisualTree(bool fade = true) {
    if (g.childHost.hwnd != g.child) g.childHost.Reset();   // o alvo pertence à janela antiga
    g.childHost.hwnd = g.child;
    BuildHost(g.childHost, fade);
    if (g.bridge && g.childHost.target) SetTimer(g.ctl, T_BRIDGE_OFF, 400, nullptr);
}

static LRESULT CALLBACK PassiveProc(HWND h, UINT m, WPARAM w, LPARAM l) {
    switch (m) {
    case WM_NCHITTEST: return HTTRANSPARENT;
    case WM_ERASEBKGND: return 1;
    case WM_PAINT: { PAINTSTRUCT ps; BeginPaint(h, &ps); EndPaint(h, &ps); return 0; }
    case WM_MOUSEACTIVATE: return MA_NOACTIVATE;
    }
    return DefWindowProcW(h, m, w, l);
}

// Janela-ponte: top-level exibida enquanto o Explorer ainda não está pronto (logon ou reinício
// do Explorer). Fica ACIMA do Progman e cobre tudo o que acontece dentro dele — inclusive o
// WorkerW recém-criado pelo 0x052C, que nasce com superfície GDI ainda não pintada (preta).
// Só é removida quando a nossa superfície já está composta por cima do WorkerW.
static void CreateBridge() {
    if (g.bridge || g.attached || !ReadyToShow() || g.snapshot) return;
    int x = GetSystemMetrics(SM_XVIRTUALSCREEN), y = GetSystemMetrics(SM_YVIRTUALSCREEN);
    int w = GetSystemMetrics(SM_CXVIRTUALSCREEN), h = GetSystemMetrics(SM_CYVIRTUALSCREEN);
    g.bridge = CreateWindowExW(WS_EX_NOREDIRECTIONBITMAP | WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW, kBridgeClass, L"",
                               WS_POPUP | WS_DISABLED, x, y, w, h, nullptr, nullptr, g.hinst, nullptr);
    if (!g.bridge) return;
    // logo acima do Progman, se ele já existir (abaixo de todas as janelas de apps)
    HWND pm = FindWindowW(L"Progman", nullptr), above = pm ? GetWindow(pm, GW_HWNDPREV) : nullptr;
    SetWindowPos(g.bridge, pm ? (above ? above : HWND_TOP) : HWND_BOTTOM, x, y, w, h, SWP_NOACTIVATE | SWP_SHOWWINDOW);
    g.bridgeHost.hwnd = g.bridge;
    BuildHost(g.bridgeHost);
    g.bridgeSince = GetTickCount64();
    Log("ponte criada (Explorer ainda não pronto)");
}

// Ponte já na tela e o conjunto de vídeos (ou de monitores) mudou.
static void RebuildBridge() {
    if (!g.bridge) return;
    SetWindowPos(g.bridge, nullptr, GetSystemMetrics(SM_XVIRTUALSCREEN), GetSystemMetrics(SM_YVIRTUALSCREEN),
                 GetSystemMetrics(SM_CXVIRTUALSCREEN), GetSystemMetrics(SM_CYVIRTUALSCREEN), SWP_NOZORDER | SWP_NOACTIVATE);
    BuildHost(g.bridgeHost);
    g.bridgeSince = GetTickCount64();   // TryAttach espera o DWM compor de novo
}

static void EnsureBridgeAbove(HWND progman) {
    if (!g.bridge) return;
    for (HWND w = GetWindow(g.bridge, GW_HWNDNEXT); w; w = GetWindow(w, GW_HWNDNEXT)) if (w == progman) return;
    HWND above = GetWindow(progman, GW_HWNDPREV);
    SetWindowPos(g.bridge, above ? above : HWND_TOP, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    Log("ponte reposicionada acima do Progman");
}

static void DestroyBridge() {
    if (!g.bridge) return;
    g.bridgeHost.Reset(); if (g.dcomp) g.dcomp->Commit();
    DestroyWindow(g.bridge); g.bridge = nullptr;
    Log("ponte removida");
}

static LRESULT CALLBACK ChildProc(HWND h, UINT m, WPARAM w, LPARAM l) {
    switch (m) {
    case WM_NCHITTEST: return HTTRANSPARENT;
    case WM_ERASEBKGND: return 1;
    case WM_PAINT: { PAINTSTRUCT ps; BeginPaint(h, &ps); EndPaint(h, &ps); return 0; }
    case WM_MOUSEACTIVATE: return MA_NOACTIVATE;
    case WM_DESTROY:
        if (h == g.child && g.ctl) { g.child = nullptr; Detach("janela filha destruída"); }
        return 0;
    }
    return DefWindowProcW(h, m, w, l);
}

static void LayoutChild() {
    if (!g.child || !g.progman) return;
    RECT pc; GetClientRect(g.progman, &pc);
    SetWindowPos(g.child, nullptr, 0, 0, pc.right, pc.bottom, SWP_NOZORDER | SWP_NOACTIVATE);
    BuildVisualTree(false);   // já anexado: remontar não refaz o fade (não pisca)
}

static void EnsureOrder() {
    if (!g.attached || !g.child || GetParent(g.child) != g.progman) return;
    HWND dv = FindWindowExW(g.progman, nullptr, L"SHELLDLL_DefView", nullptr);
    if (!dv) return;
    if (!FindWindowExW(g.progman, nullptr, L"WorkerW", nullptr)) {
        DWORD_PTR r = 0; SendMessageTimeoutW(g.progman, 0x052C, 0xD, 0x1, SMTO_NORMAL, 1000, &r);
        Log("WorkerW sumiu (troca de tema/wallpaper?) — 0x052C reenviado");
    }
    if (GetWindow(dv, GW_HWNDNEXT) != g.child) {
        SetWindowPos(g.child, dv, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
        Log("ordem corrigida: superfície logo abaixo dos ícones");
    }
}

// Tenta anexar ao Progman. Retorna true se anexou.
static bool TryAttach() {
    HWND progman = FindWindowW(L"Progman", nullptr);
    if (!progman) return false;
    HWND parent = nullptr, after = nullptr;
    HWND defview = FindWindowExW(progman, nullptr, L"SHELLDLL_DefView", nullptr);
    if (defview && !g.snapshot) {
        // Só mexemos no Progman quando já temos o 1º quadro de todos os vídeos E a ponte já foi composta pelo DWM
        // (3 vsyncs). Até lá o Windows mostra o papel de parede estático, idêntico ao 1º quadro.
        if (!ReadyToShow()) return false;
        if (!g.bridge) CreateBridge();
        if (g.bridge && GetTickCount64() - g.bridgeSince < 50) return false;
    }
    if (defview) {
        // 24H2+: ícones (DefView) são filho em camadas do Progman, e o próprio Progman desenha o
        // wallpaper num visual DComp que fica ACIMA das janelas filhas comuns. O 0x052C faz o
        // Explorer mover o wallpaper para um WorkerW filho; ficamos entre o DefView e o WorkerW.
        EnsureBridgeAbove(progman);
        if (!FindWindowExW(progman, nullptr, L"WorkerW", nullptr)) {
            DWORD_PTR r = 0;
            LARGE_INTEGER a, b, f; QueryPerformanceCounter(&a);
            SendMessageTimeoutW(progman, 0x052C, 0xD, 0x1, SMTO_NORMAL, 1000, &r);
            QueryPerformanceCounter(&b); QueryPerformanceFrequency(&f);
            Log("0x052C: WorkerW=%p (%.1f ms)", FindWindowExW(progman, nullptr, L"WorkerW", nullptr),
                (b.QuadPart - a.QuadPart) * 1000.0 / f.QuadPart);
        }
        parent = progman; after = defview;
    } else {
        // Layout antigo (pré-24H2 ou após 0x052C de outro app): DefView dentro de um WorkerW.
        HWND w = nullptr, found = nullptr;
        while ((w = FindWindowExW(nullptr, w, L"WorkerW", nullptr)))
            if (FindWindowExW(w, nullptr, L"SHELLDLL_DefView", nullptr)) { found = w; break; }
        if (!found) return false;   // Explorer ainda não criou os ícones
        if (g.players.size() > 1 && !ReadyToShow()) return false;   // o 0x052C espera os outros vídeos
        DWORD_PTR r; SendMessageTimeoutW(progman, 0x052C, 0xD, 0x1, SMTO_NORMAL, 1000, &r);
        HWND behind = FindWindowExW(nullptr, found, L"WorkerW", nullptr);
        if (!behind) return false;
        parent = behind; after = HWND_TOP;
        Log("layout legado: WorkerW %p", behind);
    }

    RECT pc; GetClientRect(parent, &pc);
    if (pc.right <= 0 || pc.bottom <= 0) return false;

    HWND c = CreateWindowExW(WS_EX_NOREDIRECTIONBITMAP | WS_EX_NOACTIVATE, kChildClass, L"",
                             WS_CHILD | WS_CLIPSIBLINGS | WS_DISABLED, 0, 0, pc.right, pc.bottom,
                             parent, nullptr, g.hinst, nullptr);
    if (!c) { Log("CreateWindowEx(filha) falhou: %lu", GetLastError()); return false; }
    g.child = c; g.progman = progman;
    SetWindowPos(c, after, 0, 0, pc.right, pc.bottom, SWP_NOACTIVATE | SWP_SHOWWINDOW);

    DWORD pid = 0; GetWindowThreadProcessId(progman, &pid);
    Log("anexado: Progman=%p DefView=%p filha=%p %ldx%ld (explorer pid %lu)", progman, defview, c, pc.right, pc.bottom, pid);
    g.attached = true;
    if (AnyReady()) BuildVisualTree();
    return true;
}

// ---------------------------------------------------------------- media engine
static bool InitD3D() {
    D3D_FEATURE_LEVEL lv[] = { D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_1 };
    HRESULT hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
                                   D3D11_CREATE_DEVICE_BGRA_SUPPORT | D3D11_CREATE_DEVICE_VIDEO_SUPPORT,
                                   lv, 3, D3D11_SDK_VERSION, &g.d3d, nullptr, nullptr);
    Log("D3D11CreateDevice hr=0x%08lx", hr);
    if (FAILED(hr)) { Log("D3D11CreateDevice 0x%08lx", hr); return false; }
    ComPtr<ID3D10Multithread> mt;
    if (SUCCEEDED(g.d3d.As(&mt))) mt->SetMultithreadProtected(TRUE);
    if (FAILED(MFCreateDXGIDeviceManager(&g.resetToken, &g.dxgiMgr))) return false;
    g.dxgiMgr->ResetDevice(g.d3d.Get(), g.resetToken);
    ComPtr<IDXGIDevice> dxgi; g.d3d.As(&dxgi);
    hr = DCompositionCreateDevice(dxgi.Get(), __uuidof(IDCompositionDevice), (void**)g.dcomp.ReleaseAndGetAddressOf());
    if (FAILED(hr)) { Log("DCompositionCreateDevice 0x%08lx", hr); return false; }
    Log("DirectComposition ok");
    return true;
}


// Lê um bloco 64x64 do centro do quadro: o Media Engine aceita TransferVideoFrame antes de ter um
// quadro decodificado e entrega PRETO. Nunca apresentamos um 1º quadro que não passe neste teste.
static bool FrameLooksValid(ID3D11Texture2D* tex) {
    D3D11_TEXTURE2D_DESC d; tex->GetDesc(&d);
    if (d.Width < 64 || d.Height < 64) return true;
    D3D11_TEXTURE2D_DESC sd{}; sd.Width = 64; sd.Height = 64; sd.MipLevels = 1; sd.ArraySize = 1; sd.Format = d.Format;
    sd.SampleDesc.Count = 1; sd.Usage = D3D11_USAGE_STAGING; sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    ComPtr<ID3D11Texture2D> st; ComPtr<ID3D11DeviceContext> ctx;
    if (FAILED(g.d3d->CreateTexture2D(&sd, nullptr, &st))) return true;
    g.d3d->GetImmediateContext(&ctx);
    D3D11_BOX box{ d.Width / 2 - 32, d.Height / 2 - 32, 0, d.Width / 2 + 32, d.Height / 2 + 32, 1 };
    ctx->CopySubresourceRegion(st.Get(), 0, 0, 0, 0, tex, 0, &box);
    D3D11_MAPPED_SUBRESOURCE m;
    if (FAILED(ctx->Map(st.Get(), 0, D3D11_MAP_READ, 0, &m))) return true;
    unsigned long long sum = 0;
    for (int y = 0; y < 64; y++) { const BYTE* p = (const BYTE*)m.pData + y * m.RowPitch; for (int x = 0; x < 64 * 4; x += 4) sum += p[x] + p[x + 1] + p[x + 2]; }
    ctx->Unmap(st.Get(), 0);
    return sum > 64ull * 64 * 3 * 6;   // média > 6/255
}

static bool DrawFrame(bool validate = false) {
    ComPtr<ID3D11Texture2D> bb;
    if (!R.sc || !R.me || FAILED(R.sc->GetBuffer(0, IID_PPV_ARGS(&bb)))) return false;
    MFVideoNormalizedRect src{ 0, 0, 1, 1 };
    RECT dst{ 0, 0, (LONG)R.vw, (LONG)R.vh };
    MFARGB border{ 0, 0, 0, 255 };
    if (FAILED(R.me->TransferVideoFrame(bb.Get(), &src, &dst, &border))) return false;
    if (validate && !FrameLooksValid(bb.Get())) return false;
    HRESULT hr = R.sc->Present(1, 0);
    if (hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET) {
        static volatile LONG posted = 0;
        if (!InterlockedExchange(&posted, 1) && g.ctl) PostMessageW(g.ctl, WM_APP_DEVICE_LOST, (WPARAM)hr, 0);
        return false;
    }
    return true;
}

static DWORD WINAPI RenderThread(void*) {
    DWORD task = 0;
    HANDLE mm = AvSetMmThreadCharacteristicsW(L"Playback", &task);   // agenda junto com a pilha de mídia
    while (!R.quit) {
        bool active = R.playing || R.once || GetTickCount64() < R.pumpUntil;
        if (!active) { WaitForSingleObject(R.wake, INFINITE); continue; }
        if (R.waitClock) R.waitClock(0, nullptr, 40);
        else if (R.output) R.output->WaitForVBlank();
        else Sleep(16);
        AcquireSRWLockShared(&R.lock);
        bool force = InterlockedExchange(&R.once, 0) != 0;
        LONGLONG pts = 0;
        if (R.me && R.sc && (R.me->OnVideoStreamTick(&pts) == S_OK || force)) DrawFrame();
        ReleaseSRWLockShared(&R.lock);
    }
    if (mm) AvRevertMmThreadCharacteristics(mm);
    return 0;
}

static void StartRenderThread() {
    if (R.thread) return;
    R.wake = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (HMODULE dc = GetModuleHandleW(L"dcomp.dll"))
        R.waitClock = (WaitCompositorClockFn)GetProcAddress(dc, "DCompositionWaitForCompositorClock");
    ComPtr<IDXGIDevice> dxgi; ComPtr<IDXGIAdapter> ad;
    if (SUCCEEDED(g.d3d.As(&dxgi)) && SUCCEEDED(dxgi->GetAdapter(&ad))) ad->EnumOutputs(0, &R.output);
    R.thread = CreateThread(nullptr, 0, RenderThread, nullptr, 0, nullptr);
    Log("thread de render: relógio=%s", R.waitClock ? "compositor (DCompositionWaitForCompositorClock)" : "VBlank");
}

static void StopRenderThread() {
    if (!R.thread) return;
    InterlockedExchange(&R.quit, 1); SetEvent(R.wake);
    WaitForSingleObject(R.thread, 2000); CloseHandle(R.thread); R.thread = nullptr;
}

static bool CreateSwapChain(Player& p) {
    ComPtr<IDXGIDevice> dxgi; ComPtr<IDXGIAdapter> ad; ComPtr<IDXGIFactory2> fac;
    g.d3d.As(&dxgi); dxgi->GetAdapter(&ad); ad->GetParent(IID_PPV_ARGS(&fac));
    DXGI_SWAP_CHAIN_DESC1 d{};
    d.Width = p.vw; d.Height = p.vh; d.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    d.SampleDesc.Count = 1; d.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT; d.BufferCount = 2;
    d.Scaling = DXGI_SCALING_STRETCH; d.SwapEffect = DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL; d.AlphaMode = DXGI_ALPHA_MODE_IGNORE;
    ComPtr<IDXGISwapChain1> sc;
    HRESULT hr = fac->CreateSwapChainForComposition(g.d3d.Get(), &d, nullptr, &sc);
    if (FAILED(hr)) { Log("CreateSwapChainForComposition 0x%08lx", hr); return false; }
    ComPtr<IDXGIDevice1> d1; if (SUCCEEDED(g.d3d.As(&d1))) d1->SetMaximumFrameLatency(1);
    AcquireSRWLockExclusive(&R.lock); R.sc = sc; R.vw = p.vw; R.vh = p.vh; ReleaseSRWLockExclusive(&R.lock);
    p.surface = sc;
    return true;
}

// Encerra o Media Engine do player. Eventos dele ainda na fila não acham mais o id e são ignorados.
static void ReleaseEngine(Player& p) {
    KillTimer(g.ctl, PlayerTimer(p, T_EASE)); KillTimer(g.ctl, PlayerTimer(p, T_FIRSTFRAME));
    KillTimer(g.ctl, PlayerTimer(p, T_LOAD_LIMIT));
    p.frameReady = false; p.playing = false; p.surface.Reset(); p.frameAttempts = 0;
    AcquireSRWLockExclusive(&R.lock);
    if (R.me && R.me.Get() == p.me.Get()) { R.playing = false; R.me.Reset(); R.sc.Reset(); }
    if (p.me) { p.me->Shutdown(); p.me.Reset(); p.mex.Reset(); }
    ReleaseSRWLockExclusive(&R.lock);
    p.id = ++g.lastPlayerId;
}

// Cria o Media Engine do player (que não tem nenhum) e começa a abrir o arquivo; o 1º quadro chega em OnFrameAvailable.
static bool StartPlayer(Player& p) {
    const bool main = IsMain(p);
    ComPtr<IMFMediaEngineClassFactory> fac;
    HRESULT hr = CoCreateInstance(CLSID_MFMediaEngineClassFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&fac));
    if (FAILED(hr)) { Log("factory 0x%08lx", hr); return false; }
    ComPtr<IMFAttributes> at; MFCreateAttributes(&at, 3);
    Notify* n = new Notify(p.id);
    at->SetUnknown(MF_MEDIA_ENGINE_CALLBACK, n); n->Release();
    at->SetUnknown(MF_MEDIA_ENGINE_DXGI_MANAGER, g.dxgiMgr.Get());
    at->SetUINT32(MF_MEDIA_ENGINE_VIDEO_OUTPUT_FORMAT, DXGI_FORMAT_B8G8R8A8_UNORM);
    // a fonte pré-aquecida é a do vídeo principal
    bool useWarm; AcquireSRWLockShared(&W.lock); useWarm = !W.consumed && (SUCCEEDED(W.hr) || W.hr == E_PENDING); ReleaseSRWLockShared(&W.lock);
    if (main && useWarm && !g.snapshot) { EngineExt* ext = new EngineExt(); at->SetUnknown(MF_MEDIA_ENGINE_EXTENSION, ext); ext->Release(); }
    Log("fábrica do Media Engine ok");
    hr = fac->CreateInstance(0, at.Get(), &p.me);
    Log("CreateInstance hr=0x%08lx", hr);
    if (FAILED(hr)) { Log("CreateInstance 0x%08lx", hr); return false; }
    p.me.As(&p.mex);
    if (g.cfg.swapchain) {
        hr = p.mex ? p.mex->EnableWindowlessSwapchainMode(TRUE) : E_NOINTERFACE;
        if (FAILED(hr)) {
            Log("modo swapchain indisponível (0x%08lx)%s", hr, main ? "; usando frame-server" : "");
            if (!main) return false;   // o frame-server só atende o principal
            g.cfg.swapchain = false;
        }
    }
    if (!g.cfg.swapchain) {
        AcquireSRWLockExclusive(&R.lock); R.me = p.me; ReleaseSRWLockExclusive(&R.lock);
        StartRenderThread();
    }
    p.me->SetMuted(TRUE);
    p.me->SetAutoPlay(FALSE);
    p.me->SetLoop(TRUE);
    p.me->SetPreload(MF_MEDIA_ENGINE_PRELOAD_AUTOMATIC);
    BSTR src = SysAllocString(p.path.c_str());
    hr = p.me->SetSource(src);
    SysFreeString(src);
    if (!main) SetTimer(g.ctl, PlayerTimer(p, T_LOAD_LIMIT), kLoadLimitMs, nullptr);
    Log("player %u: media engine criado, SetSource hr=0x%08lx (%ls)", p.id, hr, p.path.c_str());
    return SUCCEEDED(hr);
}

static void MarkFailed(const std::wstring& path, const char* why) {
    g.failedVideos.push_back(path);
    Log("vídeo extra descartado (%s): %ls — o monitor dele usa o principal", why, path.c_str());
}

static void LogPlayers(const std::vector<Monitor>& mons) {
    for (auto& p : g.players) {
        std::string where;
        for (const Monitor& m : mons) {
            if (!SamePath(m.path, p->path)) continue;
            char t[80]; snprintf(t, sizeof t, "%s%ldx%ld em %ld,%ld%s", where.empty() ? "" : "; ", m.rc.right - m.rc.left,
                                 m.rc.bottom - m.rc.top, m.rc.left, m.rc.top, m.primary ? " principal" : "");
            where += t;
        }
        Log("player %u: %ls (monitores: %s)", p->id, p->path.c_str(), where.empty() ? "nenhum" : where.c_str());
    }
}

// Deixa exatamente um player por vídeo em uso nos monitores atuais e remonta a composição.
// Quem já toca e continua em uso não é interrompido. false = o player principal não pôde ser criado.
static bool SyncPlayers() {
    if (!g.d3d) return false;   // GPU indisponível: T_RETRY_MEDIA passa por aqui de novo
    auto add = [](const std::wstring& path) {
        g.players.push_back(std::make_unique<Player>());
        g.players.back()->path = path; g.players.back()->id = ++g.lastPlayerId;
    };
    // O principal vem primeiro (aquecimento) e existe mesmo sem monitor; ele também decide se o
    // renderizador é o swapchain, do que depende haver mais de um player.
    if (g.players.empty()) add(g.cfg.video[0]);
    if (!g.players[0]->me && !StartPlayer(*g.players[0])) return false;

    std::vector<Monitor> mons; std::vector<std::wstring> used;
    bool changed = false;
    for (bool again = true; again; ) {   // cada volta extra descarta um vídeo com falha, então termina
        again = false;
        mons = EnumMonitors();
        std::vector<std::wstring> perMon;
        for (const Monitor& m : mons) perMon.push_back(m.path);
        GroupByPath(perMon, used);
        for (const std::wstring& path : used) {
            int idx = PlayerIndex(path);
            if (idx >= 0 && g.players[idx]->me) continue;
            changed = true;
            DWORD fa = GetFileAttributesW(path.c_str());
            if (fa == INVALID_FILE_ATTRIBUTES || (fa & FILE_ATTRIBUTE_DIRECTORY)) {
                MarkFailed(path, "arquivo não encontrado"); again = true; break;
            }
            if (idx < 0) add(path);   // o engine nasce em StartExtras
        }
    }

    // Sem monitor enumerado (troca em andamento) só quem falhou é liberado.
    std::vector<std::unique_ptr<Player>> old;
    for (size_t i = 1; i < g.players.size(); ) {
        const std::wstring& path = g.players[i]->path;
        if (mons.empty() ? !HasPath(g.failedVideos, path) : HasPath(used, path)) { i++; continue; }
        old.push_back(std::move(g.players[i])); g.players.erase(g.players.begin() + i);
        changed = true;
    }
    LogPlayers(mons);
    // Os engines extras nascem numa mensagem à parte, para não atrasar o vídeo principal nem o anexo.
    for (auto& p : g.players) if (!p->me) { PostMessageW(g.ctl, WM_APP_START_EXTRAS, 0, 0); break; }

    LayoutChild();
    if (changed) RebuildBridge();
    CreateBridge();   // se só faltava um vídeo que foi descartado, não há mais o que esperar
    // Só agora, fora da composição, os players sem monitor são encerrados.
    for (auto& p : old) {
        Log("player %u: liberado (%ls)", p->id, p->path.c_str());
        ReleaseEngine(*p);
    }
    return true;
}

// --snapshot: só fotografa quando o player do monitor pedido (e não o principal, provisório) tem o 1º quadro.
static void SnapshotWhenReady() {
    std::vector<Monitor> mons = EnumMonitors();
    int idx = mons.empty() ? 0 : PlayerIndex(mons[0].path);
    if (idx < 0 || !g.players[idx]->frameReady) return;
    // janela própria em primeiro plano já criada; só monta e captura
    BuildVisualTree(); SetTimer(g.ctl, T_SNAPSHOT, 1200, nullptr);
}

// Vídeos extras em g.failedVideos: os monitores deles passam para o principal.
static void DropFailed() { SyncPlayers(); CheckOcclusion(); ApplyState(); if (g.snapshot) SnapshotWhenReady(); }

static void StartExtras() {
    if (!g.d3d) return;   // FullReinit chama SyncPlayers de novo
    bool failed = false;
    for (auto& p : g.players) {
        if (p->me || IsMain(*p) || StartPlayer(*p)) continue;
        MarkFailed(p->path, "não foi possível abrir"); failed = true;
    }
    if (failed) DropFailed();
}

// O 1º quadro do player está na superfície: mostra (ou, antes de anexar, espera os demais).
static void OnPlayerReady(Player& p) {
    p.frameReady = true;
    KillTimer(g.ctl, PlayerTimer(p, T_LOAD_LIMIT));
    if (g.snapshot) { SnapshotWhenReady(); return; }
    if (!g.attached && !ReadyToShow()) Log("player %u: esperando os outros vídeos para anexar", p.id);
    if (g.attached) BuildVisualTree(IsMain(p));   // um extra que chega depois não refaz o fade do principal
    if (g.bridge) RebuildBridge(); else CreateBridge();
    ApplyState();
}

static void OnFrameAvailable(Player& p, const char* why) {
    if (p.frameReady || !p.me) return;
    p.me->GetNativeVideoSize(&p.vw, &p.vh);
    if (!p.vw || !p.vh) { Log("player %u: %s: tamanho do vídeo ainda desconhecido", p.id, why); return; }
    int attempts = ++p.frameAttempts;
    const UINT_PTR timer = PlayerTimer(p, T_FIRSTFRAME);
    if (g.cfg.swapchain) {
        // O Media Engine apresenta sozinho num swapchain de composição; nós só o colocamos na árvore DComp.
        if (!p.surface) {
            RECT dst{ 0, 0, (LONG)p.vw, (LONG)p.vh };
            p.mex->UpdateVideoStream(nullptr, &dst, nullptr);
            HANDLE hs = nullptr; ComPtr<IUnknown> surf;
            HRESULT hr = p.mex->GetVideoSwapchainHandle(&hs);
            if (SUCCEEDED(hr) && hs) hr = g.dcomp->CreateSurfaceFromHandle(hs, &surf);
            if (FAILED(hr) || !surf) {
                if (attempts == 1) Log("player %u: %s: swapchain do Media Engine ainda indisponível (0x%08lx)", p.id, why, hr);
                SetTimer(g.ctl, timer, 50, nullptr); return;
            }
            p.surface = surf;
            p.frameAttempts = 0; attempts = 0;
        }
        // dá ao engine 3 ciclos (~150 ms) para apresentar o 1º quadro antes de mostrar a superfície
        if (attempts < 3) { SetTimer(g.ctl, timer, 50, nullptr); return; }
        KillTimer(g.ctl, timer);
        Log("player %u: 1º quadro pronto (%s, swapchain do Media Engine) %lux%lu", p.id, why, p.vw, p.vh);
        OnPlayerReady(p);
        return;
    }
    if (!R.sc && !CreateSwapChain(p)) return;
    // Desenha o quadro atual (pausado no 1º) de forma síncrona antes de qualquer janela mostrar a superfície.
    bool lastChance = attempts > 60;   // ~3 s: aceita mesmo um vídeo que comece escuro
    AcquireSRWLockShared(&R.lock); bool ok = DrawFrame(!lastChance); ReleaseSRWLockShared(&R.lock);
    if (!ok) {
        if (attempts == 1) Log("player %u: %s: quadro ainda não decodificado; aguardando", p.id, why);
        SetTimer(g.ctl, timer, 50, nullptr);
        return;
    }
    KillTimer(g.ctl, timer);
    Log("player %u: 1º quadro pronto (%s) %lux%lu", p.id, why, p.vw, p.vh);
    OnPlayerReady(p);
}

static void RetryMedia(const Player& p) { SetTimer(g.ctl, T_RETRY_MEDIA, p.mediaErrors > 3 ? 30000 : 3000, nullptr); }

// Um vídeo extra não vai tocar. Libera o player: quem chama não deve mais usar a referência.
static void FailExtra(Player& p, const char* why) {
    // GPU perdida derruba todos os players: a culpa não é do arquivo, então vale a retentativa geral.
    if (!g.d3d || FAILED(g.d3d->GetDeviceRemovedReason())) {
        Log("player %u: %s, com a GPU perdida — recriando tudo", p.id, why);
        RetryMedia(p); return;
    }
    MarkFailed(p.path, why);
    DropFailed();
}

// Pode liberar o player (FailExtra).
static void OnPlayerError(Player& p, DWORD code, DWORD hr) {
    p.mediaErrors++;
    if (!IsMain(p)) {
        Log("player %u: ERRO media engine: code=%lu hr=0x%08lx", p.id, code, hr);
        FailExtra(p, "erro do media engine");
        return;
    }
    Log("player %u: ERRO media engine: code=%lu hr=0x%08lx — recriando tudo em %d s", p.id, code, hr, p.mediaErrors > 3 ? 30 : 3);
    RetryMedia(p);
}

static void OnMediaEvent(UINT id, DWORD ev, DWORD p1, DWORD p2) {
    Player* p = FindPlayer(id);
    if (!p) return;   // evento atrasado de um player já liberado
    switch (ev) {
    case MF_MEDIA_ENGINE_EVENT_LOADSTART:      Log("player %u: evt loadstart", id); break;
    case MF_MEDIA_ENGINE_EVENT_DURATIONCHANGE: Log("player %u: evt durationchange", id); break;
    case MF_MEDIA_ENGINE_EVENT_CANPLAY:        Log("player %u: evt canplay", id); break;
    case MF_MEDIA_ENGINE_EVENT_PLAYING:        if (!p->loggedPlaying) { p->loggedPlaying = true; Log("player %u: evt playing (1º quadro em movimento)", id); } break;
    case MF_MEDIA_ENGINE_EVENT_LOADEDMETADATA: Log("player %u: evt loadedmetadata", id);
        if (!IsMain(*p) && p->me && !p->me->HasVideo()) FailExtra(*p, "arquivo sem trilha de vídeo");
        break;
    case MF_MEDIA_ENGINE_EVENT_LOADEDDATA:     Log("player %u: evt loadeddata", id); break;
    case MF_MEDIA_ENGINE_EVENT_FIRSTFRAMEREADY: Log("player %u: evt firstframeready", id); OnFrameAvailable(*p, "firstframe"); break;
    case MF_MEDIA_ENGINE_EVENT_FORMATCHANGE:   Log("player %u: evt formatchange", id); break;
    case MF_MEDIA_ENGINE_EVENT_SEEKED:         Log("player %u: evt seeked t=%.3f", id, p->me ? p->me->GetCurrentTime() : -1.0); RequestRender(); break;
    case MF_MEDIA_ENGINE_EVENT_ERROR:          OnPlayerError(*p, p1, p2); break;
    default: break;
    }
}

// Recria D3D, DirectComposition, swapchain e Media Engines (reset/atualização de driver, hibernação).
// Os objetos Player ficam (guardam a contagem de erros); os engines nascem de novo em SyncPlayers.
static void FullReinit(const char* why) {
    Log("reinicialização completa (%s)", why);
    for (auto& p : g.players) ReleaseEngine(*p);
    AcquireSRWLockExclusive(&R.lock); R.output.Reset(); ReleaseSRWLockExclusive(&R.lock);
    g.childHost.Reset(); g.bridgeHost.Reset();
    g.dcomp.Reset(); g.dxgiMgr.Reset(); g.d3d.Reset();
    if (!InitD3D()) { g.d3d.Reset(); SetTimer(g.ctl, T_RETRY_MEDIA, 5000, nullptr); return; }
    ComPtr<IDXGIDevice> dxgi; ComPtr<IDXGIAdapter> ad;
    if (SUCCEEDED(g.d3d.As(&dxgi)) && SUCCEEDED(dxgi->GetAdapter(&ad))) {
        ComPtr<IDXGIOutput> o; ad->EnumOutputs(0, &o);
        AcquireSRWLockExclusive(&R.lock); R.output = o; ReleaseSRWLockExclusive(&R.lock);
    }
    g.failedVideos.clear();   // a falha pode ter sido da GPU: os extras ganham outra chance
    SyncPlayers();   // o 1º quadro válido reconstrói as superfícies (OnFrameAvailable)
}

// ---------------------------------------------------------------- snapshot (gera o PNG/BMP idêntico)
static void SaveSnapshot() {
    HMONITOR hm = MonitorFromWindow(g.child, MONITOR_DEFAULTTOPRIMARY);
    MONITORINFO mi{ sizeof mi }; GetMonitorInfoW(hm, &mi);
    int w = mi.rcMonitor.right - mi.rcMonitor.left, h = mi.rcMonitor.bottom - mi.rcMonitor.top;
    HDC scr = GetDC(nullptr); HDC mem = CreateCompatibleDC(scr);
    BITMAPINFO bi{}; bi.bmiHeader = { sizeof(BITMAPINFOHEADER), w, -h, 1, 24, BI_RGB };
    void* bits = nullptr;
    HBITMAP bmp = CreateDIBSection(scr, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
    HGDIOBJ old = SelectObject(mem, bmp);
    // Captura só o conteúdo composto da NOSSA janela (inclui DirectComposition/MPO), sem a barra de
    // tarefas ou qualquer outra janela topmost por cima. BitBlt da tela é só o último recurso.
    BOOL pw = PrintWindow(g.child, mem, PW_RENDERFULLCONTENT);
    GdiFlush();
    unsigned long long sum = 0; const BYTE* px = (const BYTE*)bits;
    int strideTmp = ((w * 3 + 3) & ~3);
    for (int y = h / 4; y < h * 3 / 4; y += 8) for (int x = w / 4; x < w * 3 / 4; x += 8) { const BYTE* q = px + y * strideTmp + x * 3; sum += q[0] + q[1] + q[2]; }
    bool blank = sum < (unsigned long long)(w / 16) * (h / 16) * 3 * 4;
    if (!pw || blank) {
        Log("PrintWindow %s; usando BitBlt da tela", pw ? "devolveu imagem vazia" : "falhou");
        SetWindowPos(g.child, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
        BitBlt(mem, 0, 0, w, h, scr, mi.rcMonitor.left, mi.rcMonitor.top, SRCCOPY);
        GdiFlush();
    } else Log("snapshot via PrintWindow(PW_RENDERFULLCONTENT)");
    int stride = ((w * 3 + 3) & ~3);
    BITMAPFILEHEADER fh{}; fh.bfType = 0x4D42; fh.bfOffBits = sizeof fh + sizeof(BITMAPINFOHEADER);
    fh.bfSize = fh.bfOffBits + stride * h;
    HANDLE f = CreateFileW(g.snapshotPath, GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr);
    DWORD wr; WriteFile(f, &fh, sizeof fh, &wr, nullptr); WriteFile(f, &bi.bmiHeader, sizeof bi.bmiHeader, &wr, nullptr);
    WriteFile(f, bits, stride * h, &wr, nullptr); CloseHandle(f);
    SelectObject(mem, old); DeleteObject(bmp); DeleteDC(mem); ReleaseDC(nullptr, scr);
    Log("snapshot salvo %dx%d", w, h);
}

// ---------------------------------------------------------------- janela controladora
// Vídeo extra descartado ganha outra chance ao voltar da suspensão ou desbloquear (decodificador instável,
// unidade montada depois, logon saturado). Só há nova tentativa nesses eventos, então não há ciclo.
static void RetryFailed() { if (!g.failedVideos.empty()) SetTimer(g.ctl, T_RELAYOUT, 700, nullptr); }

static LRESULT CALLBACK CtlProc(HWND h, UINT m, WPARAM w, LPARAM l) {
    if (m == g.msgTaskbarCreated && m) {
        Log("TaskbarCreated: Explorer reiniciou");
        if (g.tbWake) SetEvent(g.tbWake);   // a barra nova precisa do módulo de novo
        if (!g.child || !IsWindow(g.child) || !IsWindow(g.progman)) Detach("TaskbarCreated");
        return 0;
    }
    switch (m) {
    case WM_APP_DEVICE_LOST:
        Log("GPU removida/resetada (0x%08lx)", (unsigned long)w);
        FullReinit("dispositivo perdido");
        return 0;
    case WM_APP_START_EXTRAS: StartExtras(); return 0;
    case WM_APP_TB_READY: CheckTaskView(); SendTaskbarState(); return 0;
    case WM_APP_ME_EVENT: OnMediaEvent((UINT)((ULONGLONG)w >> 32), (DWORD)w, (DWORD)(l & 0xFFFF), (DWORD)((ULONGLONG)l >> 32)); return 0;

    case WM_TIMER:
        if (w >> 8) {   // timer de um player (PlayerTimer)
            Player* p = FindPlayer((UINT)(w >> 8));
            if (!p) { KillTimer(h, w); return 0; }
            if ((w & 0xFF) == T_FIRSTFRAME) { KillTimer(h, w); OnFrameAvailable(*p, "nova tentativa"); }
            else if ((w & 0xFF) == T_LOAD_LIMIT) { KillTimer(h, w); if (!p->frameReady) FailExtra(*p, "sem 1º quadro dentro do limite"); }
            else if ((w & 0xFF) == T_EASE) {
                double t = (GetTickCount64() - p->easeStart) / (double)std::max(1, g.cfg.easeInMs);
                if (t >= 1.0) { SetPlaybackRateSafe(*p, 1.0); KillTimer(h, w); return 0; }
                double s = t * t * (3 - 2 * t);                       // smoothstep
                SetPlaybackRateSafe(*p, g.easeFrom + (1.0 - g.easeFrom) * s);
            }
            return 0;
        }
        switch (w) {
        case T_ATTACH:
            if (g.snapshot) { KillTimer(h, T_ATTACH); return 0; }
            if (g.attached && g.child && IsWindow(g.child)) { KillTimer(h, T_ATTACH); return 0; }
            if (TryAttach()) { KillTimer(h, T_ATTACH); ApplyState(); SetTimer(h, T_OCCL_DEBOUNCE, 300, nullptr); }
            return 0;
        case T_INPUTDESK:
            if (InputDesktopIsOurs()) {
                KillTimer(h, T_INPUTDESK);
                if (!g.inputDesk) { g.inputDesk = true; g.revealedAt = GetTickCount64(); Log("desktop de entrada = Default (LogonUI saiu)"); ApplyState(); }
            }
            return 0;
        case T_OCCLUSION: CheckOcclusion(); return 0;
        case T_OCCL_DEBOUNCE: KillTimer(h, T_OCCL_DEBOUNCE); CheckOcclusion(); return 0;
        case T_LOCK_REWIND:
            KillTimer(h, T_LOCK_REWIND);
            if (g.locked && g.cfg.rewindOnLock) {
                R.pumpUntil = GetTickCount64() + 1000; SetEvent(R.wake);
                for (auto& p : g.players) if (p->me) { p->me->SetCurrentTime(0.0); Log("player %u: rebobinado para o 1º quadro", p->id); }
            }
            return 0;
        case T_RELAYOUT:
            KillTimer(h, T_RELAYOUT);
            g.failedVideos.clear();   // extras descartados tentam de novo; o principal segue no monitor enquanto carregam
            if (!SyncPlayers()) LayoutChild();
            CheckOcclusion();   // os monitores de cada player podem ter mudado
            return 0;
        case T_BRIDGE_OFF: KillTimer(h, T_BRIDGE_OFF); EnsureOrder(); DestroyBridge(); return 0;
        case T_REORDER: KillTimer(h, T_REORDER); EnsureOrder(); return 0;
        case T_TASKVIEW: KillTimer(h, T_TASKVIEW); CheckTaskView(); return 0;
        case T_STATS:
            for (auto& p : g.players) if (p->me)
                Log("player %u: stats: t=%.3fs rate=%.2f paused=%d playing=%d", p->id, p->me->GetCurrentTime(), p->me->GetPlaybackRate(), p->me->IsPaused(), p->playing);
            return 0;
        case T_SNAPSHOT: KillTimer(h, T_SNAPSHOT); SaveSnapshot(); PostMessageW(h, WM_CLOSE, 0, 0); return 0;
        case T_RETRY_MEDIA: KillTimer(h, T_RETRY_MEDIA); FullReinit("erro do media engine"); return 0;
        case T_WATCHDOG:
            if (g.attached && (!g.child || !IsWindow(g.child) || !IsWindow(g.progman) || GetParent(g.child) == nullptr))
                Detach("watchdog");
            else EnsureOrder();
            return 0;
        }
        return 0;

    case WM_WTSSESSION_CHANGE:
        switch (w) {
        case WTS_SESSION_LOCK:
            g.locked = true; g.inputDesk = false; Log("sessão bloqueada"); ApplyState();
            SetTimer(h, T_LOCK_REWIND, 1500, nullptr);
            break;
        case WTS_SESSION_UNLOCK:
            g.locked = false; g.revealedAt = GetTickCount64(); Log("sessão desbloqueada");
            g.inputDesk = InputDesktopIsOurs();
            if (!g.inputDesk) SetTimer(h, T_INPUTDESK, 30, nullptr);
            CheckOcclusion(); ApplyState();
            RetryFailed();
            break;
        case WTS_CONSOLE_DISCONNECT: case WTS_REMOTE_DISCONNECT:
            g.inputDesk = false; ApplyState(); break;
        case WTS_CONSOLE_CONNECT: case WTS_REMOTE_CONNECT:
            SetTimer(h, T_INPUTDESK, 30, nullptr); break;
        }
        return 0;

    case WM_POWERBROADCAST:
        if (w == PBT_POWERSETTINGCHANGE) {
            auto* ps = (POWERBROADCAST_SETTING*)l;
            DWORD v = ps->DataLength >= 4 ? *(DWORD*)ps->Data : 0;
            if (ps->PowerSetting == kGuidConsoleDisplayState) { g.displayOff = (v == 0); Log("tela=%lu", v); }
            else if (ps->PowerSetting == kGuidPowerSavingStatus) { g.saver = (v != 0); Log("economia de energia=%lu", v); }
            else if (ps->PowerSetting == kGuidAcDcPowerSource) { g.onBattery = (v != 0); Log("fonte=%s", v ? "bateria" : "tomada"); }
            ApplyState();
        } else if (w == PBT_APMSUSPEND) { g.suspended = true; ApplyState(); }
        else if (w == PBT_APMRESUMEAUTOMATIC || w == PBT_APMRESUMESUSPEND) {
            g.suspended = false;
            // o tempo dormindo não conta no limite de quem ainda carregava
            for (auto& p : g.players) if (p->me && !p->frameReady && !IsMain(*p)) SetTimer(h, PlayerTimer(*p, T_LOAD_LIMIT), kLoadLimitMs, nullptr);
            ApplyState();
            RetryFailed();
        }
        return TRUE;

    case WM_DISPLAYCHANGE: case WM_DPICHANGED:
        SetTimer(h, T_RELAYOUT, 700, nullptr); return 0;
    case WM_SETTINGCHANGE:
        if (w == SPI_SETWORKAREA) SetTimer(h, T_OCCL_DEBOUNCE, 200, nullptr);
        return 0;

    case WM_QUERYENDSESSION: return TRUE;
    case WM_ENDSESSION: if (w) { Log("fim de sessão"); for (auto& p : g.players) if (p->me) p->me->Shutdown(); } return 0;
    case WM_CLOSE: DestroyWindow(h); return 0;
    case WM_DESTROY:
        for (auto hk : g.hooks) UnhookWinEvent(hk);
        if (g.cfg.taskbarClear && !g.snapshot) if (HWND w = TapWindow()) PostMessageW(w, WM_TAP_NORMAL, 0, 0);   // devolve a barra padrão
        WTSUnRegisterSessionNotification(h);
        if (g.child && IsWindow(g.child)) { HWND c = g.child; g.child = nullptr; DestroyWindow(c); }
        StopRenderThread();
        for (auto& p : g.players) if (p->me) p->me->Shutdown();
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(h, m, w, l);
}

// ---------------------------------------------------------------- main
int WINAPI wWinMain(HINSTANCE hi, HINSTANCE, PWSTR, int) {
    g.hinst = hi;
    GetModuleFileNameW(nullptr, g.dir, MAX_PATH);
    if (wchar_t* s = wcsrchr(g.dir, L'\\')) *s = 0;

    const wchar_t* badAt = nullptr;   // vai para o log quando ele abrir
    int argc = 0; wchar_t** argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    for (int i = 1; i < argc; i++) {
        if (!_wcsicmp(argv[i], L"--quit")) {
            HWND o = FindWindowW(kCtlClass, nullptr);
            if (o) { DWORD pid; GetWindowThreadProcessId(o, &pid); PostMessageW(o, WM_CLOSE, 0, 0);
                     HANDLE p = OpenProcess(SYNCHRONIZE, FALSE, pid); if (p) { WaitForSingleObject(p, 5000); CloseHandle(p); } }
            return 0;
        }
        if (!_wcsicmp(argv[i], L"--simulate") && i + 1 < argc) {   // diagnóstico: simula bloqueio/desbloqueio
            HWND o = FindWindowW(kCtlClass, nullptr);
            WPARAM code = !_wcsicmp(argv[i + 1], L"lock") ? WTS_SESSION_LOCK : WTS_SESSION_UNLOCK;
            return o && PostMessageW(o, WM_WTSSESSION_CHANGE, code, 0) ? 0 : 2;
        }
        if (!_wcsicmp(argv[i], L"--snapshot") && i + 1 < argc) { g.snapshot = true; wcsncpy(g.snapshotPath, argv[++i], MAX_PATH - 1); }
        if (!_wcsicmp(argv[i], L"--at") && i + 1 < argc) {
            long x, y;
            if (swscanf(argv[++i], L"%ld,%ld", &x, &y) == 2) g.snapshotAt = { x, y };
            else badAt = argv[i];
        }
        if (!_wcsicmp(argv[i], L"--hold")) g.hold = true;
    }

    HANDLE mutex = nullptr;
    if (!g.snapshot) {
        mutex = CreateMutexW(nullptr, TRUE, L"Local\\AerialWallpaper.Singleton");
        if (GetLastError() == ERROR_ALREADY_EXISTS) return 0;
    }

    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    // Durante o logon a máquina está saturada (Docker, Steam, navegadores...). Prioridade alta só no aquecimento.
    SetPriorityClass(GetCurrentProcess(), ABOVE_NORMAL_PRIORITY_CLASS);

    LoadConfig();
    InitLogonTime();
    OpenLog();
    Log("início pid=%lu (snapshot=%d hold=%d)", GetCurrentProcessId(), g.snapshot, g.hold);
    if (badAt) Log("--at inválido (%ls; esperado X,Y): usando o monitor principal", badAt);

    if (!g.snapshot) StartWarmup();
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    MFStartup(MF_VERSION, MFSTARTUP_LITE);
    Log("MFStartup ok");

    WNDCLASSEXW wc{ sizeof wc }; wc.hInstance = hi;
    wc.lpfnWndProc = CtlProc; wc.lpszClassName = kCtlClass; RegisterClassExW(&wc);
    wc.lpfnWndProc = ChildProc; wc.lpszClassName = kChildClass; wc.hCursor = LoadCursorW(nullptr, IDC_ARROW); RegisterClassExW(&wc);
    wc.lpfnWndProc = PassiveProc; wc.lpszClassName = kBridgeClass; RegisterClassExW(&wc);

    g.ctl = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE, kCtlClass, L"AerialWallpaper", WS_POPUP,
                            0, 0, 0, 0, nullptr, nullptr, hi, nullptr);
    g.msgTaskbarCreated = RegisterWindowMessageW(L"TaskbarCreated");

    if (!InitD3D()) { Log("falha na inicialização do D3D"); return 1; }
    if (!SyncPlayers()) { Log("falha na inicialização do Media Engine"); return 1; }

    if (g.snapshot) {
        // Janela própria, no topo, cobrindo o monitor de --at (sem ele, o principal): captura exatamente o que a GPU compõe.
        MONITORINFO mi{ sizeof mi }; GetMonitorInfoW(MonitorFromPoint(g.snapshotAt, MONITOR_DEFAULTTOPRIMARY), &mi);
        g.child = CreateWindowExW(WS_EX_NOREDIRECTIONBITMAP | WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
                                  kChildClass, L"", WS_POPUP | WS_VISIBLE, mi.rcMonitor.left, mi.rcMonitor.top,
                                  mi.rcMonitor.right - mi.rcMonitor.left, mi.rcMonitor.bottom - mi.rcMonitor.top,
                                  nullptr, nullptr, hi, nullptr);
    } else {
        WTSRegisterSessionNotification(g.ctl, NOTIFY_FOR_THIS_SESSION);
        RegisterPowerSettingNotification(g.ctl, &kGuidConsoleDisplayState, DEVICE_NOTIFY_WINDOW_HANDLE);
        RegisterPowerSettingNotification(g.ctl, &kGuidPowerSavingStatus, DEVICE_NOTIFY_WINDOW_HANDLE);
        RegisterPowerSettingNotification(g.ctl, &kGuidAcDcPowerSource, DEVICE_NOTIFY_WINDOW_HANDLE);
        const DWORD flags = WINEVENT_OUTOFCONTEXT | WINEVENT_SKIPOWNPROCESS;
        g.hooks.push_back(SetWinEventHook(EVENT_SYSTEM_FOREGROUND, EVENT_SYSTEM_FOREGROUND, nullptr, WinEventProc, 0, 0, flags));
        g.hooks.push_back(SetWinEventHook(EVENT_SYSTEM_MOVESIZEEND, EVENT_SYSTEM_MOVESIZEEND, nullptr, WinEventProc, 0, 0, flags));
        g.hooks.push_back(SetWinEventHook(EVENT_SYSTEM_MINIMIZESTART, EVENT_SYSTEM_MINIMIZEEND, nullptr, WinEventProc, 0, 0, flags));
        g.hooks.push_back(SetWinEventHook(EVENT_OBJECT_CLOAKED, EVENT_OBJECT_UNCLOAKED, nullptr, WinEventProc, 0, 0, flags));
        g.hooks.push_back(SetWinEventHook(EVENT_OBJECT_DESTROY, EVENT_OBJECT_HIDE, nullptr, WinEventProc, 0, 0, flags));

        StartTaskbar();

        g.inputDesk = InputDesktopIsOurs();
        Log("desktop de entrada inicial: %s", g.inputDesk ? "Default" : "seguro/LogonUI");
        if (!g.inputDesk) SetTimer(g.ctl, T_INPUTDESK, 10, nullptr);

        WTSINFOEXW* ix = nullptr; DWORD b = 0;
        if (WTSQuerySessionInformationW(WTS_CURRENT_SERVER_HANDLE, WTS_CURRENT_SESSION, WTSSessionInfoEx, (LPWSTR*)&ix, &b) && ix) {
            g.locked = ix->Data.WTSInfoExLevel1.SessionFlags == WTS_SESSIONSTATE_LOCK;
            WTSFreeMemory(ix);
        }
        SYSTEM_POWER_STATUS sps; if (GetSystemPowerStatus(&sps)) { g.onBattery = sps.ACLineStatus == 0; g.saver = sps.SystemStatusFlag == 1; }

        if (!TryAttach()) SetTimer(g.ctl, T_ATTACH, 15, nullptr);   // poll leve até o Explorer existir
        SetTimer(g.ctl, T_OCCLUSION, 1000, nullptr);
        SetTimer(g.ctl, T_WATCHDOG, 3000, nullptr);
        wchar_t ini[MAX_PATH]; swprintf(ini, MAX_PATH, L"%s\\aerial.ini", g.dir);
        if (GetPrivateProfileIntW(L"Wallpaper", L"DebugStats", 0, ini)) SetTimer(g.ctl, T_STATS, 1000, nullptr);
    }

    bool lowered = false;
    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0)) {
        TranslateMessage(&msg); DispatchMessageW(&msg);
        if (!lowered && g.everPlayed) {
            lowered = true;
            SetPriorityClass(GetCurrentProcess(), NORMAL_PRIORITY_CLASS);
            SetProcessWorkingSetSize(GetCurrentProcess(), (SIZE_T)-1, (SIZE_T)-1);   // devolve o pico do aquecimento
            Log("aquecimento concluído; prioridade normal");
        }
    }
    for (auto& p : g.players) ReleaseEngine(*p);
    g.players.clear();
    MFShutdown();
    Log("fim");
    if (mutex) CloseHandle(mutex);
    return 0;
}
