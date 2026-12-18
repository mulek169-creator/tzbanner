// d2tzbanner - duzy napis na ekranie przy Terror Zone (jak w D2R), widoczny przez N sekund po komunikacie na czacie.
// Nic w grze ani w qol.dll nie jest lataane na stale. DLL:
//  1) czeka az zaladuja sie D2Client.dll, D2Win.dll i qol.dll,
//  2) podmienia w tablicy importow D2Client.dll wpis D2Win#10124 (wolany RAZ NA KLATKE w funkcji rysujacej HUD)
//     na maly stub, ktory najpierw rysuje napis, a potem wywoluje oryginalna funkcje z nietknietymi rejestrami i stosem,
//  3) czyta ze stanu qol.dll, czy strefa jest juz oglosona (to samo, co daje komunikat na czacie) i jaka ma nazwe grupy.
// Rysowanie: D2Win#10047 SetFont, #10076 DrawText, #10179 GetTextSize (tak samo, jak uzywa ich qol_ui.dll).
#include <windows.h>
#include <stdio.h>
#include <stdarg.h>
#include <string.h>
#include <wchar.h>

// ---- D2Client 1.13d (RVA) ----
static const DWORD OFF_INGAME  = 0xF79E0;   // 1 = w grze
static const DWORD OFF_SCR_W   = 0xF7034;   // szerokosc ekranu gry (po D2GL tez)
static const DWORD OFF_SCR_H   = 0xF7038;   // wysokosc ekranu gry
static const WORD  ORD_HOOK    = 10124;     // D2Win: wolane raz na klatke z D2Client+0x1D791
// ---- D2Win ordinaly ----
static const WORD ORD_SETFONT  = 10047;     // DWORD __fastcall SetFont(DWORD font) -> poprzednia czcionka
static const WORD ORD_DRAWTEXT = 10076;     // void __fastcall DrawText(wchar_t* t, int x, int y, DWORD color, DWORD unk)
static const WORD ORD_TEXTSIZE = 10179;     // DWORD __fastcall GetTextSize(wchar_t* t, DWORD* width, DWORD* second)
// ---- qol.dll (RVA, ImageBase 0x10000000) ----
static const DWORD Q_CHECK     = 0x6426;    // tu jest: 8B 35 <adres QOL_BONUS>  (rozpoznanie wersji)
static const DWORD Q_BONUS     = 0x58018;
static const DWORD Q_ZONE      = 0x58004;   // int: aktualna strefa (<0 = brak)
static const DWORD Q_AREAS     = 0x580DC;   // int: liczba obszarow (indeksow) - 'zone' to indeks obszaru, nie numer strefy
static const DWORD Q_START     = 0x58600;   // 64 bit: poczatek strefy (czas)
static const DWORD Q_ANNOUNCED = 0x58050;   // 64 bit: poczatek strefy, ktora juz oglosono na czacie
static const DWORD Q_NAMES     = 0x59715;   // nazwy stref: 40 bajtow na strefe

typedef DWORD (__fastcall *SetFontFn)(DWORD);
typedef void  (__fastcall *DrawTextFn)(const wchar_t*, int, int, DWORD, DWORD);
typedef DWORD (__fastcall *TextSizeFn)(const wchar_t*, DWORD*, DWORD*);

static FILE* g_log;
static void Log(const char* fmt, ...) {
    if (!g_log) return;
    va_list a; va_start(a, fmt); vfprintf(g_log, fmt, a); va_end(a);
    fputc('\n', g_log); fflush(g_log);
}

static char g_dir[MAX_PATH];
static BYTE *g_client, *g_qol;
static SetFontFn  g_setFont;
static DrawTextFn g_drawText;
static TextSizeFn g_textSize;
static DWORD g_orig;                 // oryginalny wskaznik z IAT
static volatile LONG g_dead;         // 1 = wylaczone po bledzie

// ustawienia
static int   g_seconds = 10;
static int   g_fontTitle = 1, g_fontName = 4;
static int   g_colTitle = 11, g_colName = 0;   // 11 = fioletowy, 0 = bialy
static int   g_yPercent = 16;
static int   g_titleDx = 16;     // korekta poziomia tytulu (GetTextSize daje dla tej czcionki za duza szerokosc)
static wchar_t g_title[64] = L"TERROR ZONE";

// stan
static bool  g_prevAnn;
static bool  g_fresh = true;         // pierwsza klatka po wejsciu do gry: stan z poprzedniej gry ignorujemy
static bool  g_show;
static DWORD g_t0;
static DWORD g_lastCall;
static wchar_t g_name[100];          // pelna nazwa (z [names] w ini albo krotka z qol.dll)
static wchar_t g_line1[100], g_line2[100];
static bool    g_laid;               // czy nazwa jest juz podzielona na linie
static char    g_ini[MAX_PATH];

// ---- komunikaty faz strefy na czacie (jak w D2R) ----
static const DWORD Q_END     = 0x585F8;   // 64 bit: koniec strefy (sekundy)
static const DWORD Q_PRINT   = 0x5BA24;   // wskaznik funkcji PrintGameString (stdcall: wchar_t* tekst, int kolor)
typedef void (__stdcall *PrintFn)(const wchar_t*, int);   // D2Client PrintGameString: stdcall (callee czysci stos)
static int      g_phase = 1;              // ini: phase_messages
static bool     g_haveTrk;
static DWORD    g_trkStart, g_trkEnd;
static int      g_phaseMask;
static bool     g_fadeSent;
static wchar_t  g_trkName[100];

static DWORD NowSec() {
    FILETIME ft; GetSystemTimeAsFileTime(&ft);
    ULONGLONG t = ((ULONGLONG)ft.dwHighDateTime << 32) | ft.dwLowDateTime;
    return (DWORD)(t / 10000000ULL - 11644473600ULL);
}
static void FullName(int zone, wchar_t* out, int cap) {
    const char* n = (const char*)(g_qol + Q_NAMES + zone * 40);
    char full[200]; full[0] = 0;
    GetPrivateProfileStringA("names", n, "", full, sizeof full, g_ini);
    const char* src = full[0] ? full : n;
    int i = 0;
    for (; i < cap - 1 && src[i]; i++) out[i] = (wchar_t)(unsigned char)src[i];
    out[i] = 0;
}
static void Chat(const wchar_t* a, const wchar_t* b, const wchar_t* c) {
    PrintFn fn = *(PrintFn*)(g_qol + Q_PRINT);
    if (!fn) return;
    wchar_t buf[220]; int k = 0;
    buf[k++] = 0xFF; buf[k++] = L'c'; buf[k++] = L';';           // fioletowy jak w D2R
    for (const wchar_t* p = a; p && *p && k < 200; p++) buf[k++] = *p;
    for (const wchar_t* p = b; p && *p && k < 215; p++) buf[k++] = *p;
    for (const wchar_t* p = c; p && *p && k < 218; p++) buf[k++] = *p;
    buf[k] = 0;
    Log("czat: %ls", buf + 3);
    fn(buf, 0);
}
static void PhaseMessages(bool ann, int zone, DWORD sLo) {
    if (!g_phase || !ann) return;
    if (!g_haveTrk || g_trkStart != sLo) {
        g_haveTrk = true; g_trkStart = sLo; g_phaseMask = 0; g_fadeSent = false;
        g_trkEnd = *(DWORD*)(g_qol + Q_END);
        FullName(zone, g_trkName, 100);
        Log("faza: nowa strefa start=%lu end=%lu \"%ls\"", (unsigned long)sLo, (unsigned long)g_trkEnd, g_trkName);
    }
    if (g_trkEnd - g_trkStart < 240u) return;                      // krotkie okna: bez ostrzezen
    int rem = (int)(g_trkEnd - NowSec());
    static const int T[3] = {180, 120, 60};
    static const wchar_t* M[3] = { L"The tremors show signs of slowing.", L"The corruption begins to fade.", L"The corruption has all but dissipated." };
    for (int i = 0; i < 3; i++)
        if (rem <= T[i] && rem > T[i] - 30 && !(g_phaseMask & (1 << i))) { g_phaseMask |= 1 << i; Chat(M[i], 0, 0); }
    if (rem <= 0 && rem > -60 && !g_fadeSent) { g_fadeSent = true; Chat(L"The corrupted tremors fade from ", g_trkName, L"."); }
}

// ---- napis "Terrorized" po wejsciu do lokacji nalezacej do aktywnej strefy (jak w D2R) ----
static const DWORD OFF_PLAYER = 0x11D050;   // D2Client: wskaznik na jednostke gracza
typedef void* (__stdcall *GetRoomFn)(void*);   // D2Common#10846: jednostka -> pokoj
typedef int   (__stdcall *GetLevelNoFn)(void*);// D2Common#10691: pokoj -> numer lokacji
static GetRoomFn g_getRoom; static GetLevelNoFn g_getLevelNo;
static int   g_terrSeconds = 6;
static int   g_terrY = 30;
static wchar_t g_terrText[40] = L"Terrorized";
static int  g_prevArea = -1; static bool g_prevIn; static bool g_terrShow; static DWORD g_terrT0;

static int CurArea() {
    if (!g_getRoom || !g_getLevelNo) return -1;
    void* pl = *(void**)(g_client + OFF_PLAYER);
    if (!pl) return -1;
    void* room = g_getRoom(pl);
    if (!room) return -1;
    int id = g_getLevelNo(room);
    return (id > 0 && id < 200) ? id : -1;
}
// czy lokacja 'area' (id z Levels.txt) nalezy do aktywnej grupy
static bool InGroup(int area, int zone) {
    int count = *(int*)(g_qol + Q_AREAS);
    int* ids = (int*)(g_qol + 0x580E0); int* inv = (int*)(g_qol + 0x58360);
    for (int a = 0; a < count; a++) if (ids[a] == area) return inv[a] == inv[zone];
    return false;
}
static void TerrorizedStep(DWORD now, bool ann, int zone, bool fresh) {
    if (g_terrSeconds <= 0) return;
    int cur = CurArea();
    bool in = ann && cur > 0 && InGroup(cur, zone);
    if (fresh) { g_prevIn = in; g_prevArea = cur; }                  // stary stan z poprzedniej gry
    else if (in && (!g_prevIn || cur != g_prevArea)) { g_terrShow = true; g_terrT0 = now; Log("terrorized: lokacja %d, strefa %d", cur, zone); }
    if (!in) g_terrShow = false;
    g_prevIn = in; g_prevArea = cur;
    if (!g_terrShow) return;
    if (now - g_terrT0 >= (DWORD)g_terrSeconds * 1000u) { g_terrShow = false; return; }
    int W = *(int*)(g_client + OFF_SCR_W), H = *(int*)(g_client + OFF_SCR_H);
    if (W < 320 || W > 8000 || H < 200 || H > 5000) return;
    DWORD old = g_setFont((DWORD)g_fontName);
    DWORD w = 0, sz = 0; g_textSize(g_terrText, &w, &sz);
    g_drawText(g_terrText, (W - (int)w) / 2, H * g_terrY / 100, 11, 0);
    g_setFont(old);
}

static int TextWidth(const wchar_t* t) {
    DWORD w = 0, s = 0;
    g_textSize(t, &w, &s);
    return (int)w;
}

static void Draw() {
    if (g_dead) return;
    __try {
        DWORD now = GetTickCount();
        // hak jest wolany co klatke tylko w grze; dluzsza przerwa = bylismy w menu / nowa gra
        if (now - g_lastCall > 1500) { g_prevAnn = false; g_show = false; g_fresh = true; }
        g_lastCall = now;
        if (*(DWORD*)(g_client + OFF_INGAME) != 1) { g_prevAnn = false; g_show = false; g_fresh = true; return; }
        int zone  = *(int*)(g_qol + Q_ZONE);
        int count = *(int*)(g_qol + Q_AREAS);
        DWORD sLo = *(DWORD*)(g_qol + Q_START),     sHi = *(DWORD*)(g_qol + Q_START + 4);
        DWORD aLo = *(DWORD*)(g_qol + Q_ANNOUNCED), aHi = *(DWORD*)(g_qol + Q_ANNOUNCED + 4);
        bool ann = zone >= 0 && zone < count && count <= 160 && sLo == aLo && sHi == aHi;
        static int s_lastZone = -2; static bool s_lastAnn = false; static bool s_first = true;
        if (s_first) { s_first = false; Log("hak dziala: pierwsza klatka w grze"); }
        if (zone != s_lastZone || ann != s_lastAnn) {
            Log("stan: zone=%d areas=%d start=%08lx:%08lx ann=%08lx:%08lx oglosona=%d", zone, count, (unsigned long)sHi, (unsigned long)sLo, (unsigned long)aHi, (unsigned long)aLo, (int)ann);
            s_lastZone = zone; s_lastAnn = ann;
        }
        bool g_fresh_frame = g_fresh;
        if (g_fresh) { g_fresh = false; g_prevAnn = ann; Log("wejscie do gry: stan poczatkowy ann=%d - ignoruje (stary z poprzedniej gry)", (int)ann); }
        PhaseMessages(ann && !g_fresh, zone, sLo);
        TerrorizedStep(now, ann && zone >= 0 && zone < count, zone, g_fresh_frame);
        if (ann && !g_prevAnn) {
            const char* n = (const char*)(g_qol + Q_NAMES + zone * 40);
            char full[200]; full[0] = 0;
            GetPrivateProfileStringA("names", n, "", full, sizeof full, g_ini);   // pelna nazwa z d2tzbanner.ini
            const char* src = full[0] ? full : n;
            int i = 0;
            for (; i < 95 && src[i]; i++) g_name[i] = (wchar_t)(unsigned char)src[i];
            g_name[i] = 0;
            g_show = i > 0;
            g_laid = false;
            g_t0 = now;
            Log("banner: zone %d \"%s\" for %d s", zone, n, g_seconds);
        }
        if (!ann) g_show = false;
        g_prevAnn = ann;
        if (!g_show) return;
        if (now - g_t0 >= (DWORD)g_seconds * 1000u) { g_show = false; return; }

        int W = *(int*)(g_client + OFF_SCR_W);
        int H = *(int*)(g_client + OFF_SCR_H);
        if (W < 320 || W > 8000 || H < 200 || H > 5000) return;
        int y = H * g_yPercent / 100;

        DWORD old = g_setFont((DWORD)g_fontTitle);
        int w1 = TextWidth(g_title);
        g_drawText(g_title, (W - w1) / 2 + g_titleDx, y, (DWORD)g_colTitle, 0);

        g_setFont((DWORD)g_fontName);
        int maxw = W * 9 / 10;
        if (!g_laid) {
            g_laid = true;
            int len = (int)wcslen(g_name);
            wcscpy(g_line1, g_name); g_line2[0] = 0;
            if (TextWidth(g_name) > maxw) {
                // najlepszy podzial na spacji: minimalizuj szerszą z dwoch linii
                int best = -1, bestw = 0x7fffffff;
                for (int i = 1; i < len - 1; i++) {
                    if (g_name[i] != L' ') continue;
                    wchar_t a[100], b[100];
                    wcsncpy(a, g_name, i); a[i] = 0;
                    wcscpy(b, g_name + i + 1);
                    int wa = TextWidth(a), wb = TextWidth(b);
                    int m = wa > wb ? wa : wb;
                    if (m < bestw) { bestw = m; best = i; }
                }
                if (best > 0) {
                    wcsncpy(g_line1, g_name, best); g_line1[best] = 0;
                    wcscpy(g_line2, g_name + best + 1);
                }
            }
        }
        int step = (g_fontName >= 4 && g_fontName <= 7) ? 36 : 22;
        int w2 = TextWidth(g_line1);
        g_drawText(g_line1, (W - w2) / 2, y + step, (DWORD)g_colName, 0);
        if (g_line2[0]) {
            int w3 = TextWidth(g_line2);
            g_drawText(g_line2, (W - w3) / 2, y + step * 2, (DWORD)g_colName, 0);
        }

        g_setFont(old);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        g_dead = 1;
    }
}

// D2Win#10124 to funkcja bez argumentow (void, zwykle "ret"), wiec zwykly wrapper wystarcza.
static void __cdecl HookFn() {
    Draw();
    ((void (__cdecl*)())g_orig)();
}

static DWORD* FindImportSlot(BYTE* mod, const char* dll, WORD ordinal) {
    IMAGE_DOS_HEADER* dos = (IMAGE_DOS_HEADER*)mod;
    IMAGE_NT_HEADERS* nt = (IMAGE_NT_HEADERS*)(mod + dos->e_lfanew);
    DWORD rva = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT].VirtualAddress;
    if (!rva) return 0;
    for (IMAGE_IMPORT_DESCRIPTOR* d = (IMAGE_IMPORT_DESCRIPTOR*)(mod + rva); d->Name; d++) {
        if (_stricmp((const char*)(mod + d->Name), dll) != 0) continue;
        DWORD* oft = (DWORD*)(mod + (d->OriginalFirstThunk ? d->OriginalFirstThunk : d->FirstThunk));
        DWORD* ft  = (DWORD*)(mod + d->FirstThunk);
        for (int k = 0; oft[k]; k++)
            if ((oft[k] & 0x80000000u) && (oft[k] & 0xFFFF) == ordinal) return &ft[k];
    }
    return 0;
}

static DWORD WINAPI Worker(LPVOID) {
    char ini[MAX_PATH]; wsprintfA(ini, "%sd2tzbanner.ini", g_dir);
    lstrcpyA(g_ini, ini);
    int enabled = GetPrivateProfileIntA("banner", "enabled", 1, ini);
    int logging = GetPrivateProfileIntA("banner", "logging", 0, ini);
    g_seconds   = GetPrivateProfileIntA("banner", "seconds", 10, ini);
    g_fontTitle = GetPrivateProfileIntA("banner", "font_title", 1, ini);
    g_fontName  = GetPrivateProfileIntA("banner", "font_name", 4, ini);
    g_colTitle  = GetPrivateProfileIntA("banner", "color_title", 11, ini);
    g_colName   = GetPrivateProfileIntA("banner", "color_name", 0, ini);
    g_yPercent  = GetPrivateProfileIntA("banner", "y_percent", 16, ini);
    g_phase     = GetPrivateProfileIntA("banner", "phase_messages", 1, ini);
    g_terrSeconds = GetPrivateProfileIntA("banner", "terrorized_seconds", 6, ini);
    g_terrY     = GetPrivateProfileIntA("banner", "terrorized_y_percent", 30, ini);
    { char tt[40]; GetPrivateProfileStringA("banner", "terrorized_text", "Terrorized", tt, sizeof tt, ini); int q = 0; for (; q < 39 && tt[q]; q++) g_terrText[q] = (wchar_t)(unsigned char)tt[q]; g_terrText[q] = 0; }
    g_titleDx   = GetPrivateProfileIntA("banner", "title_dx", 16, ini);
    char t[64]; GetPrivateProfileStringA("banner", "title", "TERROR ZONE", t, sizeof t, ini);
    for (int i = 0; i < 63; i++) { g_title[i] = (wchar_t)(unsigned char)t[i]; if (!t[i]) break; }
    g_title[63] = 0;
    if (g_seconds < 1) g_seconds = 1; if (g_seconds > 120) g_seconds = 120;
    if (g_fontTitle < 0 || g_fontTitle > 13) g_fontTitle = 1;
    if (g_fontName < 0 || g_fontName > 13) g_fontName = 4;
    if (logging) { char lp[MAX_PATH]; wsprintfA(lp, "%sd2tzbanner.log", g_dir); g_log = fopen(lp, "w"); }
    Log("d2tzbanner start: enabled=%d seconds=%d fonts=%d/%d colors=%d/%d y=%d%%", enabled, g_seconds, g_fontTitle, g_fontName, g_colTitle, g_colName, g_yPercent);
    if (!enabled) return 0;

    HMODULE client = 0, win = 0, qol = 0;
    for (int i = 0; i < 1200 && !(client = GetModuleHandleA("D2Client.dll")); i++) Sleep(100);
    for (int i = 0; i < 1200 && !(win = GetModuleHandleA("D2Win.dll")); i++) Sleep(100);
    for (int i = 0; i < 1200 && !(qol = GetModuleHandleA("qol.dll")); i++) Sleep(100);
    if (!client || !win || !qol) { Log("brak modulu: client=%p win=%p qol=%p", client, win, qol); return 0; }
    g_client = (BYTE*)client; g_qol = (BYTE*)qol;

    // wersja D2Client: 1.13d ma znacznik czasu 0x4E9DE60A
    bool ok = false;
    __try {
        IMAGE_DOS_HEADER* dos = (IMAGE_DOS_HEADER*)g_client;
        IMAGE_NT_HEADERS* nt = (IMAGE_NT_HEADERS*)(g_client + dos->e_lfanew);
        ok = nt->FileHeader.TimeDateStamp == 0x4E9DE60A;
    } __except (EXCEPTION_EXECUTE_HANDLER) { ok = false; }
    if (!ok) { Log("D2Client to nie 1.13d - nic nie robie"); return 0; }

    // wersja qol.dll
    ok = false;
    __try {
        ok = g_qol[Q_CHECK] == 0x8B && g_qol[Q_CHECK + 1] == 0x35 &&
             *(DWORD*)(g_qol + Q_CHECK + 2) == (DWORD)(g_qol + Q_BONUS);
    } __except (EXCEPTION_EXECUTE_HANDLER) { ok = false; }
    if (!ok) { Log("qol.dll to nie ta wersja - nic nie robie"); return 0; }

    Log("wersje D2Client i qol.dll OK");
    { HMODULE cm = 0; for (int i = 0; i < 600 && !(cm = GetModuleHandleA("D2Common.dll")); i++) Sleep(100);
      if (cm) { g_getRoom = (GetRoomFn)GetProcAddress(cm, (LPCSTR)(ULONG_PTR)10846); g_getLevelNo = (GetLevelNoFn)GetProcAddress(cm, (LPCSTR)(ULONG_PTR)10691); }
      Log("D2Common: room=%p level=%p", g_getRoom, g_getLevelNo); }
    g_setFont  = (SetFontFn) GetProcAddress(win, (LPCSTR)(ULONG_PTR)ORD_SETFONT);
    g_drawText = (DrawTextFn)GetProcAddress(win, (LPCSTR)(ULONG_PTR)ORD_DRAWTEXT);
    g_textSize = (TextSizeFn)GetProcAddress(win, (LPCSTR)(ULONG_PTR)ORD_TEXTSIZE);
    if (!g_setFont || !g_drawText || !g_textSize) { Log("brak funkcji D2Win"); return 0; }

    Log("moduly: client=%p win=%p qol=%p; czekam na wejscie do gry, potem zakladam hak", client, win, qol);
    for (;;) {
        DWORD ig = 0;
        __try { ig = *(DWORD*)(g_client + OFF_INGAME); } __except (EXCEPTION_EXECUTE_HANDLER) { ig = 0; }
        if (ig == 1) break;
        Sleep(500);
    }
    Log("w grze - zakladam hak");
    DWORD* slot = FindImportSlot(g_client, "D2Win.dll", ORD_HOOK);
    if (!slot) { Log("nie znaleziono importu D2Win#%d w D2Client", ORD_HOOK); return 0; }
    DWORD oldProt;
    if (!VirtualProtect(slot, 4, PAGE_READWRITE, &oldProt)) { Log("VirtualProtect nie powiodl sie"); return 0; }
    g_orig = *slot;
    *slot = (DWORD)(ULONG_PTR)&HookFn;
    VirtualProtect(slot, 4, oldProt, &oldProt);
    Log("hak zalozony: D2Client IAT %p, oryginal %08lx", slot, (unsigned long)g_orig);
    return 0;
}

BOOL WINAPI DllMain(HINSTANCE h, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(h);
        GetModuleFileNameA(h, g_dir, MAX_PATH);
        char* s = strrchr(g_dir, '\\'); if (s) s[1] = 0;
        CreateThread(0, 0, Worker, 0, 0, 0);
    }
    return TRUE;
}
