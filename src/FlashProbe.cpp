// FlashProbe — mede objetivamente piscadas pretas e saltos de imagem na tela.
// Usa Desktop Duplication: para cada quadro composto pelo DWM, amostra uma grade 96x54
// e registra luminância média, fração de pixels pretos e diferença para o quadro anterior.
// Uso: FlashProbe.exe <segundos> <saida.csv>
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#define _WIN32_WINNT 0x0A00
#include <windows.h>
#include <d3d11.h>
#include <dxgi1_2.h>
#include <wtsapi32.h>
#include <wrl/client.h>
#include <stdio.h>
#include <math.h>
#include <vector>
#include <string>
using Microsoft::WRL::ComPtr;

static double NowMs() { LARGE_INTEGER c, f; QueryPerformanceCounter(&c); QueryPerformanceFrequency(&f); return c.QuadPart * 1000.0 / f.QuadPart; }

static ULONGLONG LogonTick() {
    WTSINFOW* info = nullptr; DWORD b = 0; ULONGLONG r = 0;
    if (WTSQuerySessionInformationW(WTS_CURRENT_SERVER_HANDLE, WTS_CURRENT_SESSION, WTSSessionInfo, (LPWSTR*)&info, &b) && info) {
        FILETIME n; GetSystemTimeAsFileTime(&n);
        ULONGLONG now = ((ULONGLONG)n.dwHighDateTime << 32) | n.dwLowDateTime, lo = info->LogonTime.QuadPart;
        if (lo && now > lo) { ULONGLONG ago = (now - lo) / 10000, t = GetTickCount64(); r = t > ago ? t - ago : 0; }
        WTSFreeMemory(info);
    }
    return r;
}

static bool InputIsDefault() {
    HDESK d = OpenInputDesktop(0, FALSE, DESKTOP_READOBJECTS); if (!d) return false;
    wchar_t n[64] = L""; DWORD k; GetUserObjectInformationW(d, UOI_NAME, n, sizeof n, &k); CloseDesktop(d);
    return !_wcsicmp(n, L"Default");
}

int wmain(int argc, wchar_t** argv) {
    double seconds = argc > 1 ? _wtof(argv[1]) : 20;
    // "{t}" no nome vira data-hora (uma gravação por logon/bloqueio)
    std::wstring outS = argc > 2 ? argv[2] : L"probe.csv";
    size_t pos = outS.find(L"{t}");
    if (pos != std::wstring::npos) {
        SYSTEMTIME st; GetLocalTime(&st); wchar_t ts[32];
        swprintf(ts, 32, L"%04d%02d%02d-%02d%02d%02d", st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
        outS.replace(pos, 3, ts);
    }
    const wchar_t* out = outS.c_str();
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    SetPriorityClass(GetCurrentProcess(), HIGH_PRIORITY_CLASS);
    FILE* f = _wfopen(out, L"w");
    if (!f) return 1;
    ULONGLONG logon = LogonTick();
    fprintf(f, "# logon_tick=%llu start_tick=%llu\n", logon, GetTickCount64());
    fprintf(f, "t_ms,logon_ms,event,mean_luma,black_frac,diff_prev,input_default,progman,aerial_child\n");

    ComPtr<ID3D11Device> dev; ComPtr<ID3D11DeviceContext> ctx;
    D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &dev, nullptr, &ctx);
    ComPtr<IDXGIDevice> dxgi; dev.As(&dxgi); ComPtr<IDXGIAdapter> ad; dxgi->GetAdapter(&ad);
    ComPtr<IDXGIOutput> o; ad->EnumOutputs(0, &o); ComPtr<IDXGIOutput1> o1; o.As(&o1);
    DXGI_OUTPUT_DESC od; o->GetDesc(&od);
    int W = od.DesktopCoordinates.right - od.DesktopCoordinates.left, H = od.DesktopCoordinates.bottom - od.DesktopCoordinates.top;

    ComPtr<IDXGIOutputDuplication> dup; ComPtr<ID3D11Texture2D> staging;
    std::vector<float> prev, cur; const int GX = 96, GY = 54;
    double t0 = NowMs(); int frames = 0; bool lastAccess = true;
    auto stamp = [&](const char* ev, double luma, double black, double diff) {
        HWND pm = FindWindowW(L"Progman", nullptr);
        HWND ch = pm ? FindWindowExW(pm, nullptr, L"AerialWallpaper.Surface", nullptr) : nullptr;
        fprintf(f, "%.1f,%lld,%s,%.2f,%.4f,%.2f,%d,%d,%d\n", NowMs() - t0, logon ? (long long)(GetTickCount64() - logon) : -1LL,
                ev, luma, black, diff, InputIsDefault(), pm != nullptr, ch != nullptr);
    };
    while (NowMs() - t0 < seconds * 1000) {
        if (!dup) {
            HRESULT hr = o1->DuplicateOutput(dev.Get(), &dup);
            if (FAILED(hr)) { if (lastAccess) { stamp("no_access", -1, -1, -1); lastAccess = false; } Sleep(15); continue; }
            lastAccess = true; stamp("dup_ok", -1, -1, -1);
        }
        DXGI_OUTDUPL_FRAME_INFO fi; ComPtr<IDXGIResource> res;
        HRESULT hr = dup->AcquireNextFrame(100, &fi, &res);
        if (hr == DXGI_ERROR_WAIT_TIMEOUT) continue;
        if (FAILED(hr)) { dup.Reset(); stamp("access_lost", -1, -1, -1); continue; }
        if (fi.LastPresentTime.QuadPart == 0) { dup->ReleaseFrame(); continue; }
        ComPtr<ID3D11Texture2D> tex; res.As(&tex);
        if (!staging) {
            D3D11_TEXTURE2D_DESC d; tex->GetDesc(&d);
            d.Usage = D3D11_USAGE_STAGING; d.BindFlags = 0; d.CPUAccessFlags = D3D11_CPU_ACCESS_READ; d.MiscFlags = 0;
            dev->CreateTexture2D(&d, nullptr, &staging);
        }
        ctx->CopyResource(staging.Get(), tex.Get());
        dup->ReleaseFrame();
        D3D11_MAPPED_SUBRESOURCE m;
        if (FAILED(ctx->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &m))) continue;
        cur.assign(GX * GY, 0); double sum = 0; int black = 0;
        for (int gy = 0; gy < GY; gy++) for (int gx = 0; gx < GX; gx++) {
            int x = (gx * W) / GX + W / GX / 2, y = (gy * H) / GY + H / GY / 2;
            const BYTE* p = (const BYTE*)m.pData + y * m.RowPitch + x * 4;
            float l = 0.0722f * p[0] + 0.7152f * p[1] + 0.2126f * p[2];
            cur[gy * GX + gx] = l; sum += l; if (l < 12) black++;
        }
        double diff = 0;
        if (!prev.empty()) { for (int i = 0; i < GX * GY; i++) diff += fabs(cur[i] - prev[i]); diff /= GX * GY; }
        static int shots = 0;
        if ((prev.empty() || diff > 6 || black > GX * GY / 20) && shots < 40) {
            // miniatura 384x216 para inspeção visual
            const int TW = 384, TH = 216; std::vector<BYTE> px(TW * TH * 3);
            for (int y = 0; y < TH; y++) for (int x = 0; x < TW; x++) {
                const BYTE* p = (const BYTE*)m.pData + (y * H / TH) * m.RowPitch + (x * W / TW) * 4;
                BYTE* q = &px[((TH - 1 - y) * TW + x) * 3]; q[0] = p[0]; q[1] = p[1]; q[2] = p[2];
            }
            wchar_t name[MAX_PATH]; swprintf(name, MAX_PATH, L"%s.%02d_%06.0f.bmp", out, shots++, NowMs() - t0);
            BITMAPFILEHEADER fh{}; BITMAPINFOHEADER bh{ sizeof bh, TW, TH, 1, 24, BI_RGB };
            fh.bfType = 0x4D42; fh.bfOffBits = sizeof fh + sizeof bh; fh.bfSize = fh.bfOffBits + (DWORD)px.size();
            if (FILE* b = _wfopen(name, L"wb")) { fwrite(&fh, sizeof fh, 1, b); fwrite(&bh, sizeof bh, 1, b); fwrite(px.data(), 1, px.size(), b); fclose(b); }
        }
        ctx->Unmap(staging.Get(), 0);
        prev = cur; frames++;
        stamp("frame", sum / (GX * GY), black / double(GX * GY), prev.empty() ? 0 : diff);
    }
    fprintf(f, "# frames=%d\n", frames);
    fclose(f);
    return 0;
}

int WINAPI wWinMain(HINSTANCE, HINSTANCE, PWSTR, int) { return wmain(__argc, __wargv); }
