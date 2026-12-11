// Ibo Fix 2.0 - alt-tab crash / black-screen fix for C&C Generals Zero Hour (dinput8.dll proxy).
// Fix by Ibo - who identified the cause of the alt-tab crash and fixed the bugs (built together with Claude).
// What it does (all in memory, Game.dat on disk is never touched):
//  1) finds every patch site in the running game by BYTE SIGNATURE (works on the vanilla Steam build and on older builds)
//  2) gates W3DDisplay::draw while the window is not in the foreground (the game draws with released graphics resources)
//  3) filters the focus-driven Reset_Device calls and re-runs them safely from the game thread when focus is stable
//  4) null-pointer guards in two renderer functions, minimizes the fullscreen window on alt-tab, logs everything
//  5) draws a small "IBO FIX" status overlay (bottom-left) through the Direct3D8 Present call
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdio.h>
#include <stdarg.h>
#include <string.h>
#include <stdlib.h>
#include <math.h>

#define FIX_VERSION "2.0"
int function_fg_impl(void);
static char g_dir[MAX_PATH];
static HANDLE g_log = INVALID_HANDLE_VALUE;
static CRITICAL_SECTION g_cs;
static volatile LONG g_reports = 0;
static HWND g_main = NULL;
static int g_cfg_kick = 1, g_cfg_viahandler = 1, g_cfg_overlay = 1;
static volatile int g_bypass = 0, g_reset_seen = 0; static volatile LONG g_draws = 0;
static volatile LONG g_released, g_suspended; static DWORD g_lost_since = 0; static int g_min_done = 0;
static int g_cfg_hookreset = 1, g_cfg_veh = 1, g_cfg_thread = 1;
static int g_cfg_gate = 1, g_cfg_skipreset = 2, g_cfg_guards = 1;
static volatile DWORD g_main_tid = 0, g_last_gate = 0, g_in_reset = 0;
static volatile DWORD g_rebuilt_tick = 0;
static volatile LONG g_altabs = 0;

/* addresses found by signature at startup (0 = not found) */
static DWORD g_fn_reset = 0, g_fn_act = 0, g_fn_draw = 0, g_slot_draw = 0, g_reset_ret = 0;
static DWORD g_dev_pp = 0, g_inited_pp = 0;
static int g_ok_gate = 0, g_ok_reset = 0, g_ok_guards = 0, g_sites_found = 0;

static void stamp(char *o, int n) {
    SYSTEMTIME t; GetLocalTime(&t);
    snprintf(o, n, "%04d-%02d-%02d %02d:%02d:%02d.%03d", t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond, t.wMilliseconds);
}
static void lg(const char *fmt, ...) {
    char s[40], msg[3000], line[3200];
    va_list ap; va_start(ap, fmt); vsnprintf(msg, sizeof msg, fmt, ap); va_end(ap);
    stamp(s, sizeof s);
    int n = snprintf(line, sizeof line, "[%s] %s\r\n", s, msg);
    if (n < 0) return;
    EnterCriticalSection(&g_cs);
    if (g_log != INVALID_HANDLE_VALUE) { DWORD w; WriteFile(g_log, line, n, &w, NULL); FlushFileBuffers(g_log); }
    LeaveCriticalSection(&g_cs);
}
static int readable(const void *p, SIZE_T len) {
    MEMORY_BASIC_INFORMATION m;
    if (!VirtualQuery(p, &m, sizeof m)) return 0;
    if (m.State != MEM_COMMIT || (m.Protect & (PAGE_NOACCESS | PAGE_GUARD))) return 0;
    return ((const BYTE *)p + len) <= ((const BYTE *)m.BaseAddress + m.RegionSize);
}
static int executable(DWORD a) {
    MEMORY_BASIC_INFORMATION m;
    if (!VirtualQuery((void *)a, &m, sizeof m)) return 0;
    if (m.State != MEM_COMMIT) return 0;
    return (m.Protect & (PAGE_EXECUTE | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY)) != 0;
}
static void where(DWORD addr, char *out, int n) {
    HMODULE h = NULL; char path[MAX_PATH] = "?";
    if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCSTR)addr, &h) && h) {
        GetModuleFileNameA(h, path, MAX_PATH);
        char *b = strrchr(path, '\\'); b = b ? b + 1 : path;
        snprintf(out, n, "%s+0x%X", b, (unsigned)(addr - (DWORD)h));
    } else snprintf(out, n, "unknown");
}
static int looks_like_ret(DWORD a) {
    if (!executable(a) || !readable((void *)(a - 8), 8)) return 0;
    const BYTE *p = (const BYTE *)a;
    if (p[-5] == 0xE8) return 1;
    if (p[-2] == 0xFF && (p[-1] & 0x38) == 0x10) return 1;
    if (p[-3] == 0xFF && (p[-2] & 0x38) == 0x10) return 1;
    if (p[-4] == 0xFF && (p[-3] & 0x38) == 0x10) return 1;
    if (p[-6] == 0xFF && (p[-5] & 0x38) == 0x10) return 1;
    if (p[-7] == 0xFF && (p[-6] & 0x38) == 0x10) return 1;
    return 0;
}
static void write_dump(PEXCEPTION_POINTERS ep, LONG idx) {
    typedef BOOL (WINAPI *MDW)(HANDLE, DWORD, HANDLE, int, void *, void *, void *);
    HMODULE d = LoadLibraryA("dbghelp.dll"); if (!d) return;
    MDW f = (MDW)GetProcAddress(d, "MiniDumpWriteDump"); if (!f) return;
    char fn[MAX_PATH]; snprintf(fn, sizeof fn, "%sZH_crash_%02ld.dmp", g_dir, idx);
    HANDLE h = CreateFileA(fn, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) return;
    struct { DWORD tid; PEXCEPTION_POINTERS ep; BOOL cp; } mei = { GetCurrentThreadId(), ep, FALSE };
    BOOL ok = f(GetCurrentProcess(), GetCurrentProcessId(), h, 0x1041, &mei, NULL, NULL);
    CloseHandle(h);
    lg("  minidump %s: %s", fn, ok ? "written" : "FAILED");
}
static void dump_chain(PCONTEXT c) {
    char w[300];
    lg("  call chain (likely return addresses found on the stack, newest first):");
    DWORD *sp = (DWORD *)c->Esp; int shown = 0;
    for (int i = 0; i < 1024 && shown < 40; i++) {
        if (!readable(sp + i, 4)) break;
        DWORD v = sp[i];
        if (v > 0x10000 && looks_like_ret(v)) { where(v, w, sizeof w); lg("    [esp+0x%X] 0x%08lX  %s", i * 4, v, w); shown++; }
    }
    lg("  EBP frame chain:");
    DWORD *bp = (DWORD *)c->Ebp;
    for (int i = 0; i < 24 && bp && readable(bp, 8); i++) {
        DWORD ret = bp[1]; where(ret, w, sizeof w);
        lg("    frame %d: ret 0x%08lX  %s", i, ret, w);
        if (bp[0] <= (DWORD)bp) break; bp = (DWORD *)bp[0];
    }
}
static LONG CALLBACK veh(PEXCEPTION_POINTERS ep) {
    DWORD code = ep->ExceptionRecord->ExceptionCode;
    if (code != 0xC0000005 && code != 0xC000001D && code != 0xC0000094 && code != 0xC00000FD && code != 0xC0000096 && code != 0xC000008C)
        return EXCEPTION_CONTINUE_SEARCH;
    static DWORD seen[256]; static int nseen = 0; static LONG hits[256];
    DWORD eipk = (DWORD)ep->ExceptionRecord->ExceptionAddress; int k;
    EnterCriticalSection(&g_cs);
    for (k = 0; k < nseen; k++) if (seen[k] == eipk) break;
    if (k == nseen && nseen < 256) { seen[nseen++] = eipk; hits[k] = 0; }
    int fresh = (k < 256 && hits[k]++ == 0);
    LeaveCriticalSection(&g_cs);
    if (!fresh) return EXCEPTION_CONTINUE_SEARCH;
    LONG n = InterlockedIncrement(&g_reports);
    PCONTEXT c = ep->ContextRecord; char w[300];
    where((DWORD)ep->ExceptionRecord->ExceptionAddress, w, sizeof w);
    lg("==== EXCEPTION #%ld code=0x%08lX at %s (EIP=0x%08lX) thread=%lu ====", n, code, w, c->Eip, GetCurrentThreadId());
    if (code == 0xC0000005 && ep->ExceptionRecord->NumberParameters >= 2)
        lg("  access violation: %s address 0x%08lX", ep->ExceptionRecord->ExceptionInformation[0] == 0 ? "READ from" : (ep->ExceptionRecord->ExceptionInformation[0] == 1 ? "WRITE to" : "EXECUTE at"), (DWORD)ep->ExceptionRecord->ExceptionInformation[1]);
    lg("  EAX=%08lX EBX=%08lX ECX=%08lX EDX=%08lX ESI=%08lX EDI=%08lX EBP=%08lX ESP=%08lX", c->Eax, c->Ebx, c->Ecx, c->Edx, c->Esi, c->Edi, c->Ebp, c->Esp);
    if (readable((void *)c->Eip, 16)) {
        char hex[64] = ""; const BYTE *p = (const BYTE *)c->Eip;
        for (int i = 0; i < 16; i++) snprintf(hex + i * 3, 4, "%02X ", p[i]);
        lg("  bytes at EIP: %s", hex);
    }
    lg("  foreground-is-game: %s   main window minimized: %s", (function_fg_impl()) ? "yes" : "NO", (g_main && IsIconic(g_main)) ? "YES" : "no");
    dump_chain(c);
    if (n <= 3) write_dump(ep, n);
    return EXCEPTION_CONTINUE_SEARCH;
}
// helper declared after use above
int function_fg_impl(void) {
    HWND fg = GetForegroundWindow(); DWORD p = 0; if (fg) GetWindowThreadProcessId(fg, &p);
    return p == GetCurrentProcessId();
}

static BOOL CALLBACK enum_cb(HWND h, LPARAM lp) {
    DWORD p = 0; GetWindowThreadProcessId(h, &p);
    if (p == GetCurrentProcessId() && IsWindowVisible(h) && GetWindow(h, GW_OWNER) == NULL) { *(HWND *)lp = h; return FALSE; }
    return TRUE;
}


static void zdump(void) {
    int n = 0; HWND h = GetTopWindow(NULL);
    lg("  [z-order, top windows on screen]");
    for (; h && n < 10; h = GetWindow(h, GW_HWNDNEXT)) {
        if (!IsWindowVisible(h)) continue;
        RECT r; GetWindowRect(h, &r); if (r.right - r.left < 50 || r.bottom - r.top < 50) continue;
        char cls[64] = "", ttl[64] = ""; GetClassNameA(h, cls, 64); GetWindowTextA(h, ttl, 64);
        DWORD pid = 0; GetWindowThreadProcessId(h, &pid); char exe[MAX_PATH] = "?";
        HANDLE ph = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
        if (ph) { DWORD sz = MAX_PATH; QueryFullProcessImageNameA(ph, 0, exe, &sz); CloseHandle(ph); }
        char *b = strrchr(exe, '\\'); 
        lg("    #%d hwnd=%p pid=%lu %s class='%s' title='%s' rect=%ld,%ld-%ld,%ld exstyle=%08lX%s", n, (void *)h, pid, b ? b + 1 : exe, cls, ttl, r.left, r.top, r.right, r.bottom, (DWORD)GetWindowLongA(h, GWL_EXSTYLE), pid == GetCurrentProcessId() ? "  <-- GAME" : "");
        n++;
    }
}
static DWORD WINAPI focus_thread(LPVOID u) {
    DWORD base_t = GetTickCount(); int base_done = 0, s1 = 0, s2 = 0, s3 = 0; DWORD last_rb = 0;
    int had = -1, ico = -1;
    for (;;) {
        Sleep(40);
        { // hang watchdog: the game thread normally calls the draw gate every frame
            static int hangs = 0; DWORD now = GetTickCount();
            static DWORD fg_since = 0; int fgnow = function_fg_impl() && !(g_main && IsIconic(g_main));
            if (fgnow && !fg_since) fg_since = now; if (!fgnow) fg_since = 0;
            DWORD basetick = g_last_gate > fg_since ? g_last_gate : fg_since;
            int stuck_draw = g_main_tid && g_last_gate && fgnow && now - basetick > 4000;
            int stuck_reset = g_in_reset && now - g_in_reset > 3000;
            if ((stuck_draw || stuck_reset) && hangs < 3) {
                hangs++;
                lg("==== HANG DETECTED (%s): game thread %lu, %lu ms (foreground-is-game=%d, minimized=%d) ====", stuck_reset ? "inside Reset_Device" : "no draw", g_main_tid, stuck_reset ? now - g_in_reset : now - basetick, function_fg_impl(), (g_main && IsIconic(g_main)) ? 1 : 0);
                HANDLE th = OpenThread(THREAD_ALL_ACCESS, FALSE, g_main_tid);
                if (th) {
                    if (SuspendThread(th) != (DWORD)-1) {
                        CONTEXT cx; memset(&cx, 0, sizeof cx); cx.ContextFlags = CONTEXT_FULL;
                        if (GetThreadContext(th, &cx)) {
                            char w[300]; where(cx.Eip, w, sizeof w);
                            lg("  frozen at %s (EIP=0x%08lX)", w, cx.Eip);
                            lg("  EAX=%08lX EBX=%08lX ECX=%08lX EDX=%08lX ESI=%08lX EDI=%08lX EBP=%08lX ESP=%08lX", cx.Eax, cx.Ebx, cx.Ecx, cx.Edx, cx.Esi, cx.Edi, cx.Ebp, cx.Esp);
                            dump_chain(&cx);
                        }
                        typedef BOOL (WINAPI *MDW)(HANDLE, DWORD, HANDLE, int, void *, void *, void *);
                        HMODULE dh = LoadLibraryA("dbghelp.dll"); MDW f = dh ? (MDW)GetProcAddress(dh, "MiniDumpWriteDump") : NULL;
                        if (f) { char fn[MAX_PATH]; snprintf(fn, sizeof fn, "%sZH_hang_%02d.dmp", g_dir, hangs);
                            HANDLE h = CreateFileA(fn, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
                            if (h != INVALID_HANDLE_VALUE) { BOOL ok = f(GetCurrentProcess(), GetCurrentProcessId(), h, 0x1041, NULL, NULL, NULL); CloseHandle(h); lg("  hang minidump %s: %s", fn, ok ? "written" : "FAILED"); } }
                        ResumeThread(th);
                    }
                    CloseHandle(th);
                }
            }
        }
        if (!g_main || !IsWindow(g_main)) { HWND f = NULL; EnumWindows(enum_cb, (LPARAM)&f); if (f && f != g_main) { g_main = f; lg("main game window found: hwnd=%p", f); } }
        { DWORD now = GetTickCount();
          
          if (g_rebuilt_tick != last_rb) { last_rb = g_rebuilt_tick; s1 = s2 = s3 = 0; }
          if (last_rb) { DWORD d = now - last_rb;
            if (!s1 && d > 400) { s1 = 1; (void)0; }
            if (!s2 && d > 1500) { s2 = 1; (void)0; }
            if (!s3 && d > 4000) { s3 = 1; (void)0; } } }
        int act = function_fg_impl();
        if (act != had) { had = act; HWND fg = GetForegroundWindow(); lg("FOCUS %s (foreground hwnd=%p)", act ? "GAINED" : "LOST", fg); }
        if (g_main) { int i = IsIconic(g_main) ? 1 : 0; if (i != ico) { ico = i; lg("window %s", i ? "MINIMIZED" : "RESTORED"); } }
    }
    return 0;
}

// ---- dinput8 forwarding ----
typedef HRESULT (WINAPI *DI8C)(HINSTANCE, DWORD, const void *, LPVOID *, void *);
static DI8C real_di8 = NULL;
__declspec(dllexport) HRESULT WINAPI DirectInput8Create(HINSTANCE h, DWORD v, const void * r, LPVOID *o, void * u) __asm__("_DirectInput8Create");
__declspec(dllexport) HRESULT WINAPI DirectInput8Create(HINSTANCE h, DWORD v, const void * r, LPVOID *o, void * u) {
    if (!real_di8) {
        char sys[MAX_PATH]; GetSystemDirectoryA(sys, MAX_PATH); strcat(sys, "\\dinput8.dll");
        HMODULE m = LoadLibraryA(sys);
        if (m) real_di8 = (DI8C)GetProcAddress(m, "DirectInput8Create");
        if (!real_di8) { lg("ERROR: could not load system dinput8.dll"); return E_FAIL; }
    }
    return real_di8(h, v, r, o, u);
}



// byte signatures (? = any byte). Built from the modded 1.04 Game.dat and verified on the vanilla Steam Game.dat.
static const char SIG_RESET[] = "A0 ?? ?? ?? ?? 53 33 DB 3A C3 0F 84 ?? ?? ?? ?? 39 1D ?? ?? ?? ?? 0F 84 ?? ?? ?? ?? 56 E8 ?? ?? ?? ?? 33 F6 56 53 E8 ?? ?? ?? ?? 83 C4 08 46 83 FE 02 72 F0 8B 0D ?? ?? ?? ?? 3B CB 66 89 1D ?? ?? ?? ??";
static const char SIG_ACT[] = "8B 0D ?? ?? ?? ?? ?? ?? ?? ?? 00 00 85 C9 0F 84 ?? ?? ?? ?? A0 ?? ?? ?? ?? 84 C0 0F 84 ?? ?? ?? ?? 8B 01 FF 50 34 84 C0 0F 85 ?? ?? ?? ?? 8A ?? ?? ?? ?? 00 00";
static const char SIG_DRAW[] = "64 A1 00 00 00 00 6A FF 68 ?? ?? ?? ?? 50 A1 ?? ?? ?? ?? 64 89 25 00 00 00 00 83 EC 34 85 C0 53 55 56 57 8B E9 74 0F 50";
static const char SIG_CALLSITE[] = "84 C0 74 0F 8B ?? 24 ?? ?? E8 ?? ?? ?? ?? 83 C4 04 EB 05 E8";
static const char SIG_B2[] = "A1 ?? ?? ?? ?? 89 41 20 8B 41 38 C3 90 90 90 90";
static const char SIG_C[] = "8B C1 8B 4C 24 04 8B 11 89 10 8B 51 04 89 50 04 8B 51 08 89 50 08 8B 51 0C 89 50 0C 8B 51 10 89 50 10 8B 51 14 89 50 14 8B 51 18 89 50 18 8A 51 1C 88 50 1C 8A 51 1D 88 50 1D 8A 51 1E 88 50 1E 8A 49 1F 88 48 1F C2 04 00 90 90 90 90";

// ================= signature resolver =================
static BYTE *g_code = NULL; static DWORD g_code_len = 0;
static struct { BYTE *p; DWORD len; } g_data[8]; static int g_ndata = 0;
static void image_info(void) {
    BYTE *b = (BYTE *)GetModuleHandleA(NULL);
    IMAGE_DOS_HEADER *d = (IMAGE_DOS_HEADER *)b; IMAGE_NT_HEADERS *nt = (IMAGE_NT_HEADERS *)(b + d->e_lfanew);
    IMAGE_SECTION_HEADER *s = IMAGE_FIRST_SECTION(nt);
    for (int i = 0; i < nt->FileHeader.NumberOfSections; i++, s++) {
        DWORD len = s->Misc.VirtualSize ? s->Misc.VirtualSize : s->SizeOfRawData;
        if (s->Characteristics & IMAGE_SCN_CNT_CODE) { if (!g_code) { g_code = b + s->VirtualAddress; g_code_len = len; } }
        else if (g_ndata < 8) { g_data[g_ndata].p = b + s->VirtualAddress; g_data[g_ndata].len = len; g_ndata++; }
    }
}
static int parse_pat(const char *s, BYTE *v, BYTE *m) {
    int n = 0;
    while (*s) {
        while (*s == ' ') s++;
        if (!*s) break;
        if (s[0] == '?') { v[n] = 0; m[n] = 0; s += 2; }
        else { char t[3] = { s[0], s[1], 0 }; v[n] = (BYTE)strtoul(t, NULL, 16); m[n] = 1; s += 2; }
        n++;
    }
    return n;
}
/* returns number of hits in the code section (first hit in *first) */
static int sig_scan(const char *pat, BYTE **first) {
    BYTE v[256], m[256]; int n = parse_pat(pat, v, m), hits = 0; *first = NULL;
    int k0 = 0; while (k0 < n && !m[k0]) k0++;
    if (!g_code || n == 0 || k0 == n) return 0;
    for (DWORD i = 0; i + n <= g_code_len; i++) {
        BYTE *p = g_code + i;
        if (p[k0] != v[k0]) continue;
        int j = 0; for (; j < n; j++) if (m[j] && p[j] != v[j]) break;
        if (j == n) { if (!hits) *first = p; hits++; }
    }
    return hits;
}
static DWORD find_unique(const char *name, const char *pat, int off) {
    BYTE *f; int h = sig_scan(pat, &f);
    if (h == 1) { lg("  site %-12s found at 0x%08lX", name, (DWORD)f + off); return (DWORD)f + off; }
    lg("  site %-12s NOT FOUND (%d matches) - the related patch is skipped", name, h); return 0;
}
static DWORD find_data_ptr(DWORD target) {
    DWORD hit = 0; int n = 0;
    for (int k = 0; k < g_ndata; k++)
        for (DWORD o = 0; o + 4 <= g_data[k].len; o += 4) if (*(DWORD *)(g_data[k].p + o) == target) { hit = (DWORD)(g_data[k].p + o); n++; }
    if (n == 1) return hit;
    lg("  vtable slot for draw function: %d matches - skipped", n); return 0;
}

// ================= alt-tab fix: gate W3DDisplay::draw =================
__attribute__((used)) DWORD g_orig_draw = 0;
static volatile LONG g_skipped = 0, g_post = 0;
static volatile LONG g_need_reset = 0, g_need_reset0 = 0;
static volatile DWORD g_regain_tick = 0;
static void dev_state(const char *tag) {
    void **dev = g_dev_pp ? *(void ***)g_dev_pp : NULL; long hr = -1;
    if (dev && readable(dev, 4) && readable(*dev, 16)) hr = ((long (__stdcall *)(void *))(*(void ***)dev)[3])(dev);
    lg("  [%s] TestCooperativeLevel=0x%08lX device=%p", tag, (DWORD)hr, dev);
}
static void overlay_install(void);
__attribute__((used)) int __cdecl gate_ok(void) {
    g_main_tid = GetCurrentThreadId(); g_last_gate = GetTickCount(); g_draws++;
    if (g_cfg_overlay) overlay_install();
    int ok = function_fg_impl() && !(g_main && IsIconic(g_main));
    if (!ok) {
        InterlockedIncrement(&g_skipped);
        if (!InterlockedExchange(&g_suspended, 1)) { lg("DRAW SUSPENDED (game window not in foreground)"); dev_state("suspend"); }
        { DWORD nw = GetTickCount();
          if (!g_lost_since) { g_lost_since = nw; g_min_done = 0; }
          if (!g_min_done && nw - g_lost_since > 150 && g_main && !IsIconic(g_main)) {
              ShowWindow(g_main, SW_SHOWMINNOACTIVE); g_min_done = 1; lg("  game window minimized (like the original game does) so the other window can be used"); }
          if (!g_min_done && g_main && IsIconic(g_main)) g_min_done = 1;
        }
        Sleep(8);
    } else if (InterlockedExchange(&g_suspended, 0)) {
        g_lost_since = 0;
        lg("DRAW RESUMED (skipped %ld frames)", InterlockedExchange(&g_skipped, 0));
        dev_state("resume"); g_post = 60; if (g_need_reset) g_regain_tick = GetTickCount();
    } else if (g_post > 0) {
        LONG n = InterlockedDecrement(&g_post);
        if (n % 10 == 0 || n > 55) dev_state("after-resume");
    }
    if (g_need_reset0) {
        g_need_reset0 = 0;
        if (!g_released) {
            lg("running deferred Reset_Device(0) from the draw step (outside the focus message)");
            g_in_reset = GetTickCount();
            char r0 = ((char (__cdecl *)(int))g_fn_reset)(0);
            g_in_reset = 0;
            g_released = 1;
            lg("deferred Reset_Device(0) returned %d - graphics resources are released, drawing stays off until they are rebuilt", (int)r0);
        }
    }
    static DWORD ok_since = 0;
    if (ok) { if (!ok_since) ok_since = GetTickCount(); } else ok_since = 0;
    if (g_released) {
        DWORD now = GetTickCount();
        if (ok && ok_since && now - ok_since > 350 && (g_need_reset || now - ok_since > 1000)) {
            lg("running deferred Reset_Device(1) from the draw step (focus stable for %lu ms)", now - ok_since);
            g_in_reset = GetTickCount();
            char r = 1;
            if (g_cfg_viahandler && g_fn_act) {
                int seen0 = g_reset_seen; g_bypass = 1;
                lg("  re-running the game's own activate handler from here, its Reset_Device is allowed through");
                ((void (__cdecl *)(char))g_fn_act)(1);
                g_bypass = 0;
                if (g_reset_seen == seen0) { lg("  handler did not reach Reset_Device - calling Reset_Device(1) directly"); r = ((char (__cdecl *)(int))g_fn_reset)(1); }
            } else r = ((char (__cdecl *)(int))g_fn_reset)(1);
            g_in_reset = 0;
            g_released = 0; g_need_reset = 0; g_rebuilt_tick = GetTickCount() | 1; InterlockedIncrement(&g_altabs);
            lg("deferred Reset_Device(1) returned %d - resources rebuilt", (int)r);
            if (g_main) {
                RECT rc; GetWindowRect(g_main, &rc);
                LONG st = GetWindowLongA(g_main, GWL_STYLE), ex = GetWindowLongA(g_main, GWL_EXSTYLE);
                lg("  [window after reset] rect=%ld,%ld-%ld,%ld style=%08lX exstyle=%08lX iconic=%d fg=%p visible=%d",
                   rc.left, rc.top, rc.right, rc.bottom, (DWORD)st, (DWORD)ex, IsIconic(g_main) ? 1 : 0, (void *)GetForegroundWindow(), IsWindowVisible(g_main) ? 1 : 0);
                if (g_cfg_kick) {
                    SetWindowPos(g_main, HWND_TOP, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_SHOWWINDOW);
                    InvalidateRect(g_main, NULL, FALSE); UpdateWindow(g_main);
                    lg("  window kick done (SetWindowPos TOP + repaint)");
                }
            }
            dev_state("after-deferred-reset");
            if (!function_fg_impl()) { g_need_reset0 = 1; lg("  focus was lost during the rebuild - a new release/rebuild pair is queued"); }
        }
        return 0; // resources released or just rebuilt: skip this frame, draw normally from the next one
    }
    return ok;
}
__attribute__((naked)) void gate_draw(void) {
    __asm__ volatile(
        "push %ecx\n\t"
        "call _gate_ok\n\t"
        "pop %ecx\n\t"
        "test %eax, %eax\n\t"
        "jz 1f\n\t"
        "jmp *_g_orig_draw\n"
        "1: ret\n");
}

// ================= Reset_Device filter: skip the focus-driven reset, run it later from the draw step =================
__attribute__((used)) DWORD g_reset_tramp = 0;   /* copy of the 5 replaced bytes + jmp back */
__attribute__((used)) volatile int g_skip_now = 0;
static volatile int g_pending_reactivate = 0;
__attribute__((used)) int __cdecl reset_filter(DWORD arg, DWORD ret) {
    lg("Reset_Device(reload=%lu) called from 0x%08lX", arg, ret);
    g_reset_seen++;
    if (g_bypass) return 0;
    if (!g_cfg_skipreset || !g_reset_ret || ret != g_reset_ret) return 0;
    if (arg == 0) { g_pending_reactivate = 1; if (g_cfg_skipreset == 2) { g_need_reset0 = 1; lg("  -> SKIPPED here; will run it a moment later from the draw step"); } else lg("  -> SKIPPED (focus-loss reset; device was not lost)"); return 1; }
    if (arg == 1 && g_pending_reactivate) { g_pending_reactivate = 0; if (g_cfg_skipreset == 2) {
            if (g_need_reset0) { g_need_reset0 = 0; lg("  -> quick return: the loss reset had not run yet, nothing was released - both resets cancelled"); }
            else { g_regain_tick = GetTickCount(); g_need_reset = 1; lg("  -> SKIPPED here; will run it a moment later from the draw step"); }
        } else lg("  -> SKIPPED (focus-regain reset)");
        return 1; }
    return 0;
}
__attribute__((naked)) void reset_hook(void) {
    __asm__ volatile(
        "pushal\n\t"
        "pushfl\n\t"
        "mov 36(%esp), %eax\n\t"
        "push %eax\n\t"
        "mov 44(%esp), %eax\n\t"
        "push %eax\n\t"
        "call _reset_filter\n\t"
        "add $8, %esp\n\t"
        "movl %eax, _g_skip_now\n\t"
        "popfl\n\t"
        "popal\n\t"
        "cmpl $0, _g_skip_now\n\t"
        "jne 1f\n\t"
        "jmp *_g_reset_tramp\n"
        "1: mov $1, %al\n\t"
        "ret\n");
}

// ================= overlay: "IBO FIX" status text, bottom-left, drawn through IDirect3DDevice8::Present =================
#define VT(o, i) ((*(void ***)(o))[i])
typedef long (__stdcall *PRESENT_T)(void *, const RECT *, const RECT *, HWND, const void *);
static PRESENT_T g_orig_present = NULL; static void **g_hooked_vtbl = NULL;
static void *g_ov_tex = NULL; static void *g_ov_dev = NULL; static int g_ov_tw = 0, g_ov_th = 0, g_ov_w = 0, g_ov_h = 0;
static char g_ov_key[600]; static int g_ov_fh = 0; static DWORD g_ov_last = 0;
typedef struct { char t[96]; COLORREF c; } OVLINE;
static DWORD g_ov_t0 = 0;
static int ov_detailed(void) { if (!g_ov_t0) g_ov_t0 = GetTickCount() | 1; return (GetTickCount() - g_ov_t0) < 12000; }
static int ov_lines(OVLINE *L) {
    if (!ov_detailed()) { snprintf(L[0].t, 96, "Ibo fix"); L[0].c = RGB(255, 214, 90); return 1; }
    int n = 0; LONG a = g_altabs; const char *st = g_released ? "REBUILDING" : (g_suspended ? "PAUSED (alt-tab)" : "RUNNING");
    snprintf(L[n].t, 96, "IBO FIX %s  -  alt-tab fix by Ibo", FIX_VERSION); L[n++].c = RGB(255, 214, 90);
    snprintf(L[n].t, 96, "Draw gate (no crash on alt-tab): %s", g_ok_gate ? "ON" : "OFF"); L[n++].c = g_ok_gate ? RGB(130, 235, 130) : RGB(255, 110, 110);
    snprintf(L[n].t, 96, "Focus-reset filter (no black screen): %s", g_ok_reset ? "ON" : "OFF"); L[n++].c = g_ok_reset ? RGB(130, 235, 130) : RGB(255, 110, 110);
    snprintf(L[n].t, 96, "Null-pointer guards: %d/3", g_ok_guards); L[n++].c = g_ok_guards == 3 ? RGB(130, 235, 130) : RGB(255, 170, 90);
    snprintf(L[n].t, 96, "Fullscreen release on alt-tab: ON"); L[n++].c = RGB(130, 235, 130);
    snprintf(L[n].t, 96, "Alt-tabs survived: %ld   state: %s", a, st); L[n++].c = g_released ? RGB(255, 170, 90) : RGB(220, 220, 220);
    return n;
}
static int pow2(int v) { int p = 1; while (p < v) p <<= 1; return p; }
static int ov_render(void *dev, int fh) {
    OVLINE L[8]; int n = ov_lines(L);
    char key[600]; key[0] = 0; for (int i = 0; i < n; i++) { strcat(key, L[i].t); strcat(key, "|"); }
    if (g_ov_tex && g_ov_dev == dev && g_ov_fh == fh && strcmp(key, g_ov_key) == 0) return 1;
    HDC dc = CreateCompatibleDC(NULL);
    HFONT f = CreateFontA(-fh, 0, 0, 0, FW_BOLD, 0, 0, 0, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, ANTIALIASED_QUALITY, FIXED_PITCH | FF_MODERN, "Consolas");
    HGDIOBJ of = SelectObject(dc, f); int pad = fh / 2, lh = fh + fh / 4, W = 0;
    for (int i = 0; i < n; i++) { SIZE sz; GetTextExtentPoint32A(dc, L[i].t, (int)strlen(L[i].t), &sz); if (sz.cx > W) W = sz.cx; }
    W += pad * 2; int H = n * lh + pad * 2; int tw = pow2(W), th = pow2(H);
    if (!g_ov_tex || g_ov_dev != dev || tw > g_ov_tw || th > g_ov_th) {
        void *t = NULL; g_ov_tex = NULL;
        long hr = ((long (__stdcall *)(void *, UINT, UINT, UINT, DWORD, DWORD, DWORD, void **))VT(dev, 20))(dev, tw, th, 1, 0, 21 /*A8R8G8B8*/, 1 /*MANAGED*/, &t);
        if (hr != 0 || !t) { SelectObject(dc, of); DeleteObject(f); DeleteDC(dc); lg("overlay: CreateTexture failed 0x%08lX - overlay disabled", (DWORD)hr); g_cfg_overlay = 0; return 0; }
        g_ov_tex = t; g_ov_dev = dev; g_ov_tw = tw; g_ov_th = th;
    }
    BITMAPINFO bi; memset(&bi, 0, sizeof bi); bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER); bi.bmiHeader.biWidth = W; bi.bmiHeader.biHeight = -H; bi.bmiHeader.biPlanes = 1; bi.bmiHeader.biBitCount = 32;
    void *bits = NULL; HBITMAP bm = CreateDIBSection(dc, &bi, DIB_RGB_COLORS, &bits, NULL, 0);
    if (!bm || !bits) { SelectObject(dc, of); DeleteObject(f); DeleteDC(dc); return 0; }
    HGDIOBJ ob = SelectObject(dc, bm); memset(bits, 0, (size_t)W * H * 4); SetBkMode(dc, TRANSPARENT);
    for (int i = 0; i < n; i++) { SetTextColor(dc, L[i].c); TextOutA(dc, pad, pad + i * lh, L[i].t, (int)strlen(L[i].t)); }
    struct { int pitch; void *bits; } lr;
    if (((long (__stdcall *)(void *, UINT, void *, const RECT *, DWORD))VT(g_ov_tex, 16))(g_ov_tex, 0, &lr, NULL, 0) == 0) {
        for (int y = 0; y < H; y++) { DWORD *src = (DWORD *)bits + (size_t)y * W; DWORD *dst = (DWORD *)((BYTE *)lr.bits + (size_t)y * lr.pitch);
            for (int x = 0; x < W; x++) { DWORD p = src[x]; int r = (p >> 16) & 255, g = (p >> 8) & 255, b = p & 255, m = r > g ? r : g; if (b > m) m = b;
                int a = 150 + (m * 105) / 255; dst[x] = ((DWORD)a << 24) | (p & 0xFFFFFF); } }
        ((long (__stdcall *)(void *, UINT))VT(g_ov_tex, 17))(g_ov_tex, 0);
    }
    g_ov_w = W; g_ov_h = H; g_ov_fh = fh; strcpy(g_ov_key, key);
    SelectObject(dc, ob); DeleteObject(bm); SelectObject(dc, of); DeleteObject(f); DeleteDC(dc);
    return 1;
}
typedef struct { float x, y, z, rhw; DWORD c; float u, v; } OVV;
static void overlay_draw(void *dev) {
    typedef long (__stdcall *F0)(void *);
    if (((F0)VT(dev, 3))(dev) != 0) return;                      /* TestCooperativeLevel */
    struct { DWORD X, Y, Width, Height; float MinZ, MaxZ; } vp;
    if (((long (__stdcall *)(void *, void *))VT(dev, 41))(dev, &vp) != 0 || vp.Width < 320 || vp.Height < 240) return;
    int fh = (int)(vp.Height / 64); if (fh < 12) fh = 12; if (fh > 40) fh = 40;
    if (!ov_render(dev, fh) || !g_ov_tex) return;
    if (((F0)VT(dev, 34))(dev) != 0) return;                     /* BeginScene (fails harmlessly if a scene is open) */
    static const int RS[] = { 7, 8, 9, 14, 15, 19, 20, 22, 27, 28, 29, 52, 136, 137, 168 };
    static const DWORD RSV[] = { 0, 3, 2, 0, 0, 5, 6, 1, 1, 0, 0, 0, 1, 0, 15 };
    static const int TS[] = { 1, 2, 4, 5, 11, 13, 14, 16, 17, 18, 24 };
    static const DWORD TSV[] = { 2, 2, 2, 2, 0, 3, 3, 1, 1, 0, 0 };
    DWORD rs0[15], ts0[11], ts1_op = 0, vs0 = 0, ps0 = 0, base = 0; UINT stride = 0; void *tex0 = NULL, *vb0 = NULL, *ib0 = NULL;
    typedef long (__stdcall *GRS)(void *, DWORD, DWORD *); typedef long (__stdcall *SRS)(void *, DWORD, DWORD);
    typedef long (__stdcall *GTS)(void *, DWORD, DWORD, DWORD *); typedef long (__stdcall *STS)(void *, DWORD, DWORD, DWORD);
    int i;
    for (i = 0; i < 15; i++) { rs0[i] = 0; ((GRS)VT(dev, 51))(dev, RS[i], &rs0[i]); }
    for (i = 0; i < 11; i++) { ts0[i] = 0; ((GTS)VT(dev, 62))(dev, 0, TS[i], &ts0[i]); }
    ((GTS)VT(dev, 62))(dev, 1, 1, &ts1_op);
    ((long (__stdcall *)(void *, DWORD *))VT(dev, 77))(dev, &vs0);
    ((long (__stdcall *)(void *, DWORD *))VT(dev, 89))(dev, &ps0);
    ((long (__stdcall *)(void *, DWORD, void **))VT(dev, 60))(dev, 0, &tex0);
    ((long (__stdcall *)(void *, UINT, void **, UINT *))VT(dev, 84))(dev, 0, &vb0, &stride);
    ((long (__stdcall *)(void *, void **, UINT *))VT(dev, 86))(dev, &ib0, (UINT *)&base);
    for (i = 0; i < 15; i++) ((SRS)VT(dev, 50))(dev, RS[i], RSV[i]);
    for (i = 0; i < 11; i++) ((STS)VT(dev, 63))(dev, 0, TS[i], TSV[i]);
    ((STS)VT(dev, 63))(dev, 1, 1, 1);                            /* stage 1 off */
    ((long (__stdcall *)(void *, DWORD))VT(dev, 88))(dev, 0);    /* no pixel shader */
    ((long (__stdcall *)(void *, DWORD))VT(dev, 76))(dev, 0x144); /* XYZRHW | DIFFUSE | TEX1 */
    ((long (__stdcall *)(void *, DWORD, void *))VT(dev, 61))(dev, 0, g_ov_tex);
    float x1 = (float)(vp.X + vp.Width) - fh / 2 + 0.5f, x0 = x1 - g_ov_w, y1 = (float)(vp.Y + vp.Height) - fh / 2 + 0.5f, y0 = y1 - g_ov_h;
    float u1 = (float)g_ov_w / g_ov_tw, v1 = (float)g_ov_h / g_ov_th;
    OVV q[4] = { { x0, y0, 0, 1, 0xFFFFFFFF, 0, 0 }, { x1, y0, 0, 1, 0xFFFFFFFF, u1, 0 }, { x0, y1, 0, 1, 0xFFFFFFFF, 0, v1 }, { x1, y1, 0, 1, 0xFFFFFFFF, u1, v1 } };
    ((long (__stdcall *)(void *, DWORD, UINT, const void *, UINT))VT(dev, 72))(dev, 5 /*TRISTRIP*/, 2, q, sizeof(OVV));
    /* restore everything the game's own state cache believes is set */
    for (i = 0; i < 15; i++) ((SRS)VT(dev, 50))(dev, RS[i], rs0[i]);
    for (i = 0; i < 11; i++) ((STS)VT(dev, 63))(dev, 0, TS[i], ts0[i]);
    ((STS)VT(dev, 63))(dev, 1, 1, ts1_op);
    ((long (__stdcall *)(void *, DWORD))VT(dev, 88))(dev, ps0);
    ((long (__stdcall *)(void *, DWORD))VT(dev, 76))(dev, vs0);
    ((long (__stdcall *)(void *, DWORD, void *))VT(dev, 61))(dev, 0, tex0);
    ((long (__stdcall *)(void *, UINT, void *, UINT))VT(dev, 83))(dev, 0, vb0, stride);
    ((long (__stdcall *)(void *, void *, UINT))VT(dev, 85))(dev, ib0, base);
    if (tex0) ((ULONG (__stdcall *)(void *))VT(tex0, 2))(tex0);
    if (vb0) ((ULONG (__stdcall *)(void *))VT(vb0, 2))(vb0);
    if (ib0) ((ULONG (__stdcall *)(void *))VT(ib0, 2))(ib0);
    ((F0)VT(dev, 35))(dev);                                      /* EndScene */
}
static long __stdcall my_present(void *dev, const RECT *a, const RECT *b, HWND h, const void *d) {
    if (g_cfg_overlay && GetCurrentThreadId() == g_main_tid && !g_released && !g_suspended && function_fg_impl() && !(g_main && IsIconic(g_main))) overlay_draw(dev);
    return g_orig_present(dev, a, b, h, d);
}
static void overlay_install(void) {
    if (!g_dev_pp) return;
    void **dev = *(void ***)g_dev_pp; if (!dev || !readable(dev, 4)) return;
    void **vt = *(void ***)dev; if (!vt || !readable(vt, 4 * 40)) return;
    if (vt == g_hooked_vtbl) return;
    DWORD old; if (!VirtualProtect(&vt[15], 4, PAGE_READWRITE, &old)) { lg("overlay: cannot patch Present vtable - overlay disabled"); g_cfg_overlay = 0; return; }
    if (!g_orig_present) g_orig_present = (PRESENT_T)vt[15];
    if ((void *)vt[15] != (void *)my_present) vt[15] = (void *)my_present;
    VirtualProtect(&vt[15], 4, old, &old); g_hooked_vtbl = vt;
    lg("overlay: Present hooked (vtable %p)", vt);
}

// ================= patching =================
static int patch_bytes(DWORD addr, const char *name, const BYTE *expect, const BYTE *neu, int n) {
    if (!readable((void *)addr, n)) { lg("patch %s: address not readable - skipped", name); return 0; }
    if (expect && memcmp((void *)addr, expect, n) != 0) { lg("patch %s: game bytes differ from expected - skipped", name); return 0; }
    DWORD old;
    if (!VirtualProtect((void *)addr, n, PAGE_EXECUTE_READWRITE, &old)) { lg("patch %s: VirtualProtect failed", name); return 0; }
    memcpy((void *)addr, neu, n);
    VirtualProtect((void *)addr, n, old, &old);
    FlushInstructionCache(GetCurrentProcess(), (void *)addr, n);
    lg("patch %s: applied at 0x%08lX", name, addr);
    return 1;
}
static void apply_patches(void) {
    image_info();
    lg("locating patch sites by signature in the game code (0x%08lX, %lu bytes):", (DWORD)g_code, g_code_len);
    g_fn_reset = find_unique("Reset_Device", SIG_RESET, 0);
    g_fn_act = find_unique("activate", SIG_ACT, 0);
    g_fn_draw = find_unique("draw", SIG_DRAW, 0);
    DWORD callsite = find_unique("reset-call", SIG_CALLSITE, 14);
    DWORD b2 = find_unique("texture-fn", SIG_B2, 0);
    DWORD cc = find_unique("struct-copy", SIG_C, 0);
    g_reset_ret = callsite;
    g_sites_found = (g_fn_reset != 0) + (g_fn_act != 0) + (g_fn_draw != 0) + (callsite != 0) + (b2 != 0) + (cc != 0);
    if (g_fn_reset) { g_inited_pp = *(DWORD *)(g_fn_reset + 1); g_dev_pp = *(DWORD *)(g_fn_reset + 18); lg("  device pointer global 0x%08lX, inited flag 0x%08lX", g_dev_pp, g_inited_pp); }
    if (g_fn_draw) {
        g_orig_draw = g_fn_draw; g_slot_draw = find_data_ptr(g_fn_draw);
        if (g_cfg_gate && g_slot_draw) { DWORD gate = (DWORD)(void *)gate_draw; g_ok_gate = patch_bytes(g_slot_draw, "A draw-gate (W3DDisplay::draw)", (const BYTE *)&g_fn_draw, (const BYTE *)&gate, 4); }
    }
    if (g_cfg_hookreset && g_fn_reset && callsite && g_ok_gate) {
        BYTE *t = (BYTE *)VirtualAlloc(NULL, 32, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
        if (t) {
            memcpy(t, (void *)g_fn_reset, 5); t[5] = 0xE9; DWORD rel = (g_fn_reset + 5) - ((DWORD)t + 10); memcpy(t + 6, &rel, 4);
            g_reset_tramp = (DWORD)t;
            BYTE jmp[5] = { 0xE9, 0, 0, 0, 0 }; rel = (DWORD)(void *)reset_hook - (g_fn_reset + 5); memcpy(jmp + 1, &rel, 4);
            g_ok_reset = patch_bytes(g_fn_reset, "R Reset_Device filter", NULL, jmp, 5);
        }
    }
    if (g_cfg_guards) {
        if (b2) {
            static const BYTE B1e[3] = { 0x90, 0x90, 0x90 }, B1n[3] = { 0x31, 0xC0, 0xC3 };
            BYTE B2e[16], B2n[16]; memcpy(B2e, (void *)b2, 16); B2n[0] = 0x85; B2n[1] = 0xC9; B2n[2] = 0x74; B2n[3] = 0xF7; memcpy(B2n + 4, B2e, 12);
            int a = patch_bytes(b2 - 5, "B1 texture-touch null guard (stub)", B1e, B1n, 3);
            int b = a ? patch_bytes(b2, "B2 texture-touch null guard", B2e, B2n, 16) : 0;
            g_ok_guards += a && b ? 2 : 0;
        }
        if (cc) {
            static const BYTE Ce[77] = {0x8B,0xC1,0x8B,0x4C,0x24,0x04,0x8B,0x11,0x89,0x10,0x8B,0x51,0x04,0x89,0x50,0x04,0x8B,0x51,0x08,0x89,0x50,0x08,0x8B,0x51,0x0C,0x89,0x50,0x0C,0x8B,0x51,0x10,0x89,0x50,0x10,0x8B,0x51,0x14,0x89,0x50,0x14,0x8B,0x51,0x18,0x89,0x50,0x18,0x8A,0x51,0x1C,0x88,0x50,0x1C,0x8A,0x51,0x1D,0x88,0x50,0x1D,0x8A,0x51,0x1E,0x88,0x50,0x1E,0x8A,0x49,0x1F,0x88,0x48,0x1F,0xC2,0x04,0x00,0x90,0x90,0x90,0x90};
            BYTE Cn[77]; memcpy(Cn, Ce, 77); memmove(Cn + 6, Ce + 2, 71 - 0); Cn[2] = 0x85; Cn[3] = 0xC0; Cn[4] = 0x74; Cn[5] = 0x44;
            g_ok_guards += patch_bytes(cc, "C struct-copy null guard", Ce, Cn, 77);
        }
    }
    lg("patch sites found by signature: %d/6; applied: gate=%d reset-filter=%d guards=%d/3", g_sites_found, g_ok_gate, g_ok_reset, g_ok_guards);
}

BOOL WINAPI DllMain(HINSTANCE inst, DWORD reason, LPVOID res) {
    if (reason == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(inst);
        InitializeCriticalSection(&g_cs);
        char exe[MAX_PATH]; GetModuleFileNameA(NULL, exe, MAX_PATH);
        strcpy(g_dir, exe); char *b = strrchr(g_dir, '\\'); if (b) b[1] = 0;
        char fn[MAX_PATH]; snprintf(fn, sizeof fn, "%sZH_CrashCatcher.log", g_dir);
        g_log = CreateFileA(fn, FILE_APPEND_DATA, FILE_SHARE_READ, NULL, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
        { char ini[MAX_PATH]; snprintf(ini, sizeof ini, "%sZH_Fix.ini", g_dir);
          g_cfg_gate = GetPrivateProfileIntA("Fix", "DrawGate", 1, ini);
          g_cfg_skipreset = GetPrivateProfileIntA("Fix", "SkipFocusReset", 2, ini);
          g_cfg_kick = GetPrivateProfileIntA("Fix", "WindowKick", 1, ini);
          g_cfg_viahandler = GetPrivateProfileIntA("Fix", "RegainViaHandler", 1, ini);
          g_cfg_hookreset = GetPrivateProfileIntA("Fix", "HookReset", 1, ini);
          g_cfg_veh = GetPrivateProfileIntA("Fix", "UseVEH", 1, ini);
          g_cfg_thread = GetPrivateProfileIntA("Fix", "FocusThread", 1, ini);
          g_cfg_guards = GetPrivateProfileIntA("Fix", "NullGuards", 1, ini);
          g_cfg_overlay = GetPrivateProfileIntA("Fix", "Overlay", 1, ini); }
        lg("---- Ibo Fix %s loaded in %s (pid %lu) ----", FIX_VERSION, exe, GetCurrentProcessId());
        lg("alt-tab fix by Ibo (identified the cause, fixed the bugs) - built with Claude");
        lg("settings (ZH_Fix.ini): DrawGate=%d SkipFocusReset=%d NullGuards=%d Overlay=%d", g_cfg_gate, g_cfg_skipreset, g_cfg_guards, g_cfg_overlay);
        apply_patches();
        lg("switches: HookReset=%d UseVEH=%d FocusThread=%d", g_cfg_hookreset, g_cfg_veh, g_cfg_thread);
        if (g_cfg_veh) AddVectoredExceptionHandler(1, veh);
        if (g_cfg_thread) CreateThread(NULL, 0, focus_thread, NULL, 0, NULL);
    }
    return TRUE;
}
