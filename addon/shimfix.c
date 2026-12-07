// shimfix: minimal ReShade (6.8+, add-on API v20) add-on in plain C. See README.md and docs/TECHNICAL.md.
// On create_pipeline, every vertex shader blob is identified by its DXBC checksum (bytes 4..19).
//  - If <addon dir>\shimfix\dump.on exists, original VS blobs are written to shimfix\dump\<hash>.cso
//  - If <addon dir>\shimfix\<hash>.cso exists, it replaces the game's VS bytecode.
// Log: shimfix\shimfix_log.txt
#include <windows.h>
#include <psapi.h>
#include <stdint.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>

__declspec(dllexport) const char *NAME = "shimfix";
__declspec(dllexport) const char *DESCRIPTION = "Trails in the Sky 1st/2nd Chapter: camera-relative motion vectors (fixes TAA/FSR shimmer on AMD).";

typedef struct { uint32_t type; uint32_t count; void *data; } pipeline_subobject;
typedef struct { const void *code; size_t code_size; const char *entry_point;
                 uint32_t spec_constants; const uint32_t *ids; const uint32_t *vals; } shader_desc;

enum { EV_CREATE_PIPELINE = 27, SUB_VERTEX_SHADER = 1, RESHADE_API_VERSION = 20 };

static HMODULE g_self;
static wchar_t g_dir[MAX_PATH];      // ...\shimfix
static bool g_dump;
static CRITICAL_SECTION g_cs;
static long g_seen, g_replaced, g_dumped, g_unique, g_failed;

static void logf_(const char *fmt, ...)
{
    wchar_t p[MAX_PATH]; swprintf(p, MAX_PATH, L"%ls\\shimfix_log.txt", g_dir);
    EnterCriticalSection(&g_cs);
    FILE *f = _wfopen(p, L"a");
    if (f) { va_list a; va_start(a, fmt); vfprintf(f, fmt, a); va_end(a); fputc('\n', f); fclose(f); }
    LeaveCriticalSection(&g_cs);
}

static bool file_exists(const wchar_t *p) { DWORD a = GetFileAttributesW(p); return a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY); }

static void *read_file(const wchar_t *p, size_t *size)
{
    FILE *f = _wfopen(p, L"rb"); if (!f) return NULL;
    fseek(f, 0, SEEK_END); long n = ftell(f); fseek(f, 0, SEEK_SET);
    void *b = (n > 0) ? malloc((size_t)n) : NULL;
    if (b && fread(b, 1, (size_t)n, f) != (size_t)n) { free(b); b = NULL; }
    fclose(f); if (b) *size = (size_t)n; return b;
}

// Per-hash cache: replacement blob (or "no replacement") kept in memory, so disk is touched once per shader.
typedef struct { wchar_t hash[33]; void *blob; size_t size; bool used; } cache_entry;
#define CACHE_N 8192
static cache_entry g_cache[CACHE_N];

static cache_entry *cache_lookup(const wchar_t *hash, bool *found)
{
    unsigned h = 2166136261u; for (int k = 0; k < 32; ++k) h = (h ^ hash[k]) * 16777619u;
    for (unsigned i = 0; i < CACHE_N; ++i) {
        cache_entry *e = &g_cache[(h + i) % CACHE_N];
        if (!e->used) { *found = false; return e; }
        if (wcscmp(e->hash, hash) == 0) { *found = true; return e; }
    }
    *found = false; return NULL;
}

static bool on_create_pipeline(void *device, uint64_t layout, uint32_t count, pipeline_subobject *subs)
{
    (void)device; (void)layout;
    bool modified = false;
    for (uint32_t i = 0; i < count; ++i) {
        if (subs[i].type != SUB_VERTEX_SHADER || !subs[i].data) continue;
        shader_desc *sd = (shader_desc *)subs[i].data;
        if (!sd->code || sd->code_size < 20) continue;
        const uint8_t *c = (const uint8_t *)sd->code;
        if (memcmp(c, "DXBC", 4) != 0) continue;
        wchar_t hash[33];
        for (int k = 0; k < 16; ++k) swprintf(hash + 2 * k, 3, L"%02x", c[4 + k]);
        InterlockedIncrement(&g_seen);
        wchar_t p[MAX_PATH];
        EnterCriticalSection(&g_cs);
        bool found; cache_entry *e = cache_lookup(hash, &found);
        if (!found) {
            void *b = NULL; size_t n = 0;
            if (g_dump) {
                swprintf(p, MAX_PATH, L"%ls\\dump\\%ls.cso", g_dir, hash);
                if (!file_exists(p)) { FILE *f = _wfopen(p, L"wb"); if (f) { fwrite(sd->code, 1, sd->code_size, f); fclose(f); g_dumped++; } }
            }
            swprintf(p, MAX_PATH, L"%ls\\%ls.cso", g_dir, hash);
            if (file_exists(p)) { b = read_file(p, &n); if (!b) { g_failed++; logf_("FAILED to read %ls", hash); } else { g_unique++; logf_("fixed VS %ls (%zu bytes)", hash, n); } }
            if (e) { wcscpy_s(e->hash, 33, hash); e->blob = b; e->size = n; e->used = true; }
        }
        if (e && e->blob) { sd->code = e->blob; sd->code_size = e->size; modified = true; g_replaced++; }
        LeaveCriticalSection(&g_cs);
    }
    return modified;
}

typedef bool (*reg_addon_fn)(void *, uint32_t);
typedef void (*unreg_addon_fn)(void *);
typedef void (*reg_event_fn)(uint32_t, void *);

static HMODULE find_reshade(void)
{
    HMODULE mods[1024]; DWORD need = 0;
    if (!K32EnumProcessModules(GetCurrentProcess(), mods, sizeof(mods), &need)) return NULL;
    for (DWORD i = 0; i < need / sizeof(HMODULE) && i < 1024; ++i)
        if (GetProcAddress(mods[i], "ReShadeRegisterAddon") && GetProcAddress(mods[i], "ReShadeUnregisterAddon")) return mods[i];
    return NULL;
}

BOOL WINAPI DllMain(HINSTANCE h, DWORD reason, LPVOID r)
{
    (void)r;
    if (reason == DLL_PROCESS_ATTACH) {
        g_self = h;
        InitializeCriticalSection(&g_cs);
        GetModuleFileNameW(h, g_dir, MAX_PATH);
        wchar_t *s = wcsrchr(g_dir, L'\\'); if (s) *s = 0;
        wcscat_s(g_dir, MAX_PATH, L"\\shimfix");
        CreateDirectoryW(g_dir, NULL);
        wchar_t p[MAX_PATH]; swprintf(p, MAX_PATH, L"%ls\\dump.on", g_dir);
        g_dump = file_exists(p);
        if (g_dump) { swprintf(p, MAX_PATH, L"%ls\\dump", g_dir); CreateDirectoryW(p, NULL); }
        HMODULE rs = find_reshade();
        if (!rs) { logf_("ReShade module not found"); return FALSE; }
        reg_addon_fn ra = (reg_addon_fn)GetProcAddress(rs, "ReShadeRegisterAddon");
        reg_event_fn re = (reg_event_fn)GetProcAddress(rs, "ReShadeRegisterEvent");
        if (!ra(h, RESHADE_API_VERSION)) { logf_("ReShadeRegisterAddon failed (API version mismatch?)"); return FALSE; }
        re(EV_CREATE_PIPELINE, (void *)on_create_pipeline);
        logf_("---- shimfix loaded (dump=%d) ----", (int)g_dump);
    } else if (reason == DLL_PROCESS_DETACH) {
        logf_("unload: VS creations %ld, replaced %ld (distinct fixed shaders %ld, read failures %ld), dumped %ld", g_seen, g_replaced, g_unique, g_failed, g_dumped);
        HMODULE rs = find_reshade();
        if (rs) { unreg_addon_fn ua = (unreg_addon_fn)GetProcAddress(rs, "ReShadeUnregisterAddon"); if (ua) ua(h); }
    }
    return TRUE;
}
