// SkySteady: a ReShade (6.8+, add-on API v20) add-on in plain C for Trails in the Sky 1st/2nd Chapter.
// It fixes fp32 precision problems that appear far from the map origin, and gaps in map models. Each fix can be switched on or off in
// ReShade's Add-ons tab (all on by default; saved to skysteady\settings.ini):
//  - Motion vectors: on create_pipeline, every vertex shader blob is identified by its DXBC checksum
//    (bytes 4..19); if <addon dir>\skysteady\<hash>.cso exists, it replaces the game's VS bytecode.
//  - Attachments, Skeleton, Camera, Map holes: small hooks in the running game's CPU code, found by byte patterns.
// Log: skysteady\skysteady_log.txt. See README.md and docs/TECHNICAL.md.
// Debugging: skysteady\dump.on writes the original VS blobs to skysteady\dump\<hash>.cso;
//            skysteady\skelfix.diag logs the skeleton fix's counters once per second.
#include <windows.h>
#include <psapi.h>
#include <stdint.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

#define SKYSTEADY_VERSION "2.1.0"
__declspec(dllexport) const char *NAME = "SkySteady";
__declspec(dllexport) const char *DESCRIPTION = "Steadier Trails in the Sky: corrects the motion vectors given to TAA/FSR (shimmer on characters) and fixes shaking glasses and props, stepping fingers and juddering slow camera turns. In 2nd Chapter it also fixes missing textures in a late game area. Each fix can be switched off below.";

typedef struct { uint32_t type; uint32_t count; void *data; } pipeline_subobject;
typedef struct { const void *code; size_t code_size; const char *entry_point;
                 uint32_t spec_constants; const uint32_t *ids; const uint32_t *vals; } shader_desc;

enum { EV_CREATE_PIPELINE = 27, SUB_VERTEX_SHADER = 1, RESHADE_API_VERSION = 20 };

static HMODULE g_self;
static wchar_t g_dir[MAX_PATH];      // ...\skysteady
static bool g_dump;
static CRITICAL_SECTION g_cs;
static long g_seen, g_replaced, g_dumped, g_unique, g_failed;

// The fixes and their switches. g_on is read by the hooks while the game runs (the camera stub reads its own
// copy in the stash). g_fx_status is NULL when the fix is available, else the reason it isn't.
enum { FX_MV, FX_ATTACH, FX_SKEL, FX_CAM, FX_MAP, FX_N };
static volatile LONG g_on[FX_N] = { 1, 1, 1, 1, 1 };
static const wchar_t *const FX_KEY[FX_N] = { L"MotionVectors", L"Attachments", L"Skeleton", L"Camera", L"MapHoles" };
static const char *g_fx_status[FX_N];

static void logf_(const char *fmt, ...)
{
    wchar_t p[MAX_PATH]; swprintf(p, MAX_PATH, L"%ls\\skysteady_log.txt", g_dir);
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
        if (e && e->blob && g_on[FX_MV]) { sd->code = e->blob; sd->code_size = e->size; modified = true; g_replaced++; }
        LeaveCriticalSection(&g_cs);
    }
    return modified;
}

// ---------- Attachment precision fix ----------
// Attached objects (glasses, held props, ...) are placed each frame by the engine's actor update, which
// loops over an actor's attachments and computes, per attachment, the child's world transform as
//     T = inv(B * inv(C)) * Off * L        (row vectors, translation in row 3)
// with C = child root world matrix and B = child attach-node world matrix (both from the previous frame),
// Off = attach offset and L = parent locator world matrix. inv(B * inv(C)) = C * inv(B) is a small,
// constant local matrix, but the game evaluates it in fp32 from world matrices whose translations are
// hundreds or thousands of units large. The cancellation leaves ~0.1 mm of error, which feeds back through
// the next frame's C and B and makes attached objects shake (a two-frame oscillation).
// The hook replaces that computation with C * inv(B) in double precision, after moving both matrices by
// -C.translation (which leaves the product unchanged); when the attach node coincides with the root, the
// result is then the identity. It also evaluates the rest, T = Z * Off * L, in double, taking L from the
// skeleton fix's exact chain of local matrices when available, so attached objects follow the smooth skeleton
// instead of the rounded fp32 locator. Switch: "Attachments" (when off, the stub runs the original code).

// sora_2nd.exe+59B0A0 (v1.5.0.0): the attachment loop body, from the record load to the child-update call.
static const char AF_PAT[] =
    "4c 8b 26 49 8b 44 24 08 48 8b 58 28 49 8b 04 24 48 8b 48 48 48 8b 51 28 48 8d 4d f0 48 83 c2 40 e8 ?? ?? ?? ?? 48 8b c8 "
    "4c 8d 43 70 48 8d 54 24 48 e8 ?? ?? ?? ?? 4c 8d 43 60 4c 8b d8 48 8d 54 24 38 e8 ?? ?? ?? ?? 4c 8d 43 50 4c 8b d0 48 8d "
    "55 30 e8 ?? ?? ?? ?? 4c 8d 43 40 4c 8b c8 48 8d 55 98 e8 ?? ?? ?? ?? 41 0f 10 09 48 8d 54 24 58 48 8d 4d b0 0f 10 00 0f "
    "11 4c 24 68 41 0f 10 0b 0f 11 44 24 58 41 0f 10 02 0f 11 4d 88 0f 11 44 24 78 e8 ?? ?? ?? ?? 49 8b 4c 24 10 49 8b 54 24 "
    "18 48 8b 41 28 0f 10 40 40 0f 29 45 50 0f 10 48 50 0f 29 4d 60 0f 10 40 60 0f 29 45 70 0f 10 48 70 0f 29 8d 80 00 00 00 "
    "48 85 d2 74 09 48 8d 4d 50 e8 ?? ?? ?? ?? 48 8d 55 b0 48 8d 4d 50 e8 ?? ?? ?? ?? 49 8b 0c 24 4c 8d 45 50 4d 8b ce 4c 89 "
    "7c 24 20 0f 28 ce e8 ?? ?? ?? ?? ";
enum { AF_SITE = 0x18, AF_DONE = 0xE3 };   // hook at "lea rcx,[rbp-0x10]"; continue at "mov rcx,[r12]" (child update)

// Shared with the skeleton fix below.
static uint8_t *find_unique(uint8_t *mod, const char *spec, int *count);
static void m4_from_f(double *d, const float *f);
static void m4_mul(double *o, const double *a, const double *b);
static int sf_world_exact(const uint8_t *t, double *E);
static long g_af_exact_loc, g_af_stored_loc;

static void *g_af_ret;          // game code to continue at (absolute)
static long g_af_calls, g_af_singular;

// C, B: the game's 4x4 float matrices (row-major, translation in row 3). z = C * inv(B) in double.
// 4x4 inverse in double by Gauss-Jordan with partial pivoting. Returns false if the matrix is degenerate.
static bool m4_inv(const double *a, double *inv)
{
    double m[4][8];
    for (int r = 0; r < 4; ++r) for (int k = 0; k < 4; ++k) { m[r][k] = a[r * 4 + k]; m[r][k + 4] = (r == k); }
    for (int col = 0; col < 4; ++col) {
        int p = col; for (int r = col + 1; r < 4; ++r) if (fabs(m[r][col]) > fabs(m[p][col])) p = r;
        if (fabs(m[p][col]) < 1e-12) return false;
        if (p != col) for (int k = 0; k < 8; ++k) { double t = m[p][k]; m[p][k] = m[col][k]; m[col][k] = t; }
        double d = m[col][col]; for (int k = 0; k < 8; ++k) m[col][k] /= d;
        for (int r = 0; r < 4; ++r) if (r != col) { double f = m[r][col]; if (f != 0.0) for (int k = 0; k < 8; ++k) m[r][k] -= f * m[col][k]; }
    }
    for (int r = 0; r < 4; ++r) for (int k = 0; k < 4; ++k) inv[r * 4 + k] = m[r][k + 4];
    return true;
}

static void af_z(const float *Cf, const float *Bf, double *z)
{
    double c[16], b[16], inv[16];
    for (int i = 0; i < 16; ++i) { c[i] = Cf[i]; b[i] = Bf[i]; }
    for (int k = 12; k < 15; ++k) { b[k] -= c[k]; c[k] = 0.0; }   // translate both by -C.t
    if (!m4_inv(b, inv)) {   // degenerate: fall back to the identity
        InterlockedIncrement(&g_af_singular);
        for (int i = 0; i < 16; ++i) z[i] = (i % 5 == 0) ? 1.0 : 0.0;
        return;
    }
    for (int r = 0; r < 4; ++r) for (int k = 0; k < 4; ++k) {
        double s = 0.0; for (int j = 0; j < 4; ++j) s += c[r * 4 + j] * inv[j * 4 + k];
        z[r * 4 + k] = s;
    }
}

// rec = the attachment record (r12), rbp = the game function's frame. Writes Z to [rbp-0x50] (as the game
// would) and the child's transform T = Z * Off * L to [rbp+0x50], which the game passes to the child update.
static void af_compute(const float *Cf, const float *Bf, const uint8_t *rec, uint8_t *rbp)
{
    double z[16], L[16], T[16], tmp[16];
    af_z(Cf, Bf, z);
    float *Zf = (float *)(rbp - 0x50);
    for (int i = 0; i < 16; ++i) Zf[i] = (float)z[i];
    const uint8_t *loc = *(const uint8_t *const *)(*(const uint8_t *const *)(rec + 0x10) + 0x28);   // locator transform
    if (sf_world_exact(loc, L)) g_af_exact_loc++;
    else { m4_from_f(L, (const float *)(loc + 0x40)); g_af_stored_loc++; }
    const float *off = *(const float *const *)(rec + 0x18);
    if (off) { double O[16]; m4_from_f(O, off); m4_mul(tmp, O, L); memcpy(L, tmp, sizeof L); }
    m4_mul(T, z, L);
    float *Tf = (float *)(rbp + 0x50);
    for (int i = 0; i < 16; ++i) Tf[i] = (float)T[i];
    g_af_calls++;   // statistics only; a lost increment between threads doesn't matter
}

// The stub is written as machine code into memory near the hook site, so the add-on builds with any C
// compiler (no inline assembly). It is entered by jmp from the hook site, with rdx = C's transform object,
// rbx = B's transform object (matrices at +0x40), r12 = the attachment record and rbp = the game function's
// frame; rsp is 16-byte aligned there. It continues at the child-update call, whose arguments are loaded from
// non-volatile registers and [rbp+0x50]; no volatile register is live there.
// It starts with the switch check described in af_write_stub, then:
//     sub rsp,0x20 / lea rcx,[rdx+0x40] / lea rdx,[rbx+0x40] / mov r8,r12 / mov r9,rbp
//     mov rax,af_compute / call rax / add rsp,0x20 / jmp [rip+0] -> continue address
static size_t af_write_stub(uint8_t *p, void *fn, void *ret, void *orig)
{
    // Switch check first:  mov rax, &g_on[FX_ATTACH] / cmp dword [rax],0 / jne +0x16
    // off: the two instructions the hook replaced (lea rcx,[rbp-0x10] / add rdx,0x40), then jmp back to the game.
    static const uint8_t chk[] = { 0x83,0x38,0x00, 0x75,0x16, 0x48,0x8D,0x4D,0xF0, 0x48,0x83,0xC2,0x40, 0xFF,0x25,0,0,0,0 };
    const volatile LONG *flag = &g_on[FX_ATTACH];
    static const uint8_t head[] = { 0x48,0x83,0xEC,0x20, 0x48,0x8D,0x4A,0x40, 0x48,0x8D,0x53,0x40, 0x4D,0x89,0xE0, 0x49,0x89,0xE9, 0x48,0xB8 };
    static const uint8_t mid[] = { 0xFF,0xD0, 0x48,0x83,0xC4,0x20, 0xFF,0x25,0,0,0,0 };
    size_t n = 0;
    p[n++] = 0x48; p[n++] = 0xB8; memcpy(p + n, &flag, 8); n += 8;
    memcpy(p + n, chk, sizeof chk); n += sizeof chk;
    memcpy(p + n, &orig, 8); n += 8;
    memcpy(p + n, head, sizeof head); n += sizeof head;
    memcpy(p + n, &fn, 8); n += 8;
    memcpy(p + n, mid, sizeof mid); n += sizeof mid;
    memcpy(p + n, &ret, 8); n += 8;
    return n;
}

static void *af_alloc_near(uint8_t *addr, size_t size)
{
    SYSTEM_INFO si; GetSystemInfo(&si);
    uintptr_t gran = si.dwAllocationGranularity, base = (uintptr_t)addr & ~(gran - 1);
    for (uintptr_t d = gran; d < 0x70000000; d += gran)
        for (int s = -1; s <= 1; s += 2) {
            void *p = VirtualAlloc((void *)(s < 0 ? base - d : base + d), size, MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE);
            if (p) return p;
        }
    return NULL;
}

static void install_attachfix(void)
{
    g_fx_status[FX_ATTACH] = "not available: the game code was not recognised (other game or version?)";
    uint8_t *mod = (uint8_t *)GetModuleHandleW(NULL);
    int count; uint8_t *m = find_unique(mod, AF_PAT, &count);
    if (count != 1) { logf_("attach fix: code pattern found %d times (expected 1); not applied", count); return; }
    uint8_t *site = m + AF_SITE;
    if (((uintptr_t)site & 7) != 0) { logf_("attach fix: hook site not 8-byte aligned; not applied"); return; }
    uint8_t *tramp = af_alloc_near(site, 128);
    if (!tramp) { logf_("attach fix: no memory near the game code; not applied"); return; }
    g_af_ret = m + AF_DONE;
    af_write_stub(tramp, (void *)af_compute, g_af_ret, site + 8);
    DWORD oldp; VirtualProtect(tramp, 128, PAGE_EXECUTE_READ, &oldp); FlushInstructionCache(GetCurrentProcess(), tramp, 128);
    int64_t rel = (int64_t)(tramp - (site + 5));
    if (rel < INT32_MIN || rel > INT32_MAX) { logf_("attach fix: trampoline out of range; not applied"); return; }
    // Keep this DLL loaded for the life of the process: the game code now jumps into it.
    HMODULE pin; GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_PIN | GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS, (LPCWSTR)(void *)af_compute, &pin);
    uint8_t patch[8] = { 0xE9, 0, 0, 0, 0, 0x90, 0x90, 0x90 };   // jmp tramp; 3 nops (never reached)
    memcpy(patch + 1, &rel, 4);
    if (!VirtualProtect(site, 8, PAGE_EXECUTE_READWRITE, &oldp)) { logf_("attach fix: VirtualProtect failed; not applied"); return; }
    uint64_t v; memcpy(&v, patch, 8);
    InterlockedExchange64((volatile LONG64 *)site, (LONG64)v);   // one aligned 8-byte store
    VirtualProtect(site, 8, oldp, &oldp); FlushInstructionCache(GetCurrentProcess(), site, 8);
    g_fx_status[FX_ATTACH] = NULL;
    logf_("attach fix applied (hook at exe+%llX)", (unsigned long long)(site - mod));
}

// ---------- Skeleton precision fix ----------
// The GPU bone palette of a skinned character is built per bone as  P = Bind * (W * inv(R)),  where W is the
// bone's world matrix and R the character's root matrix, both stored in fp32. The engine computes W as
// local * parent world, level by level, in fp32 world space; at positions hundreds or thousands of units from
// the origin every level rounds the translation to a grid of ~0.1 mm. W * inv(R) brings the result back into
// character space with that rounding included, so bones at the end of long chains (fingers) step by
// 0.1-0.4 mm from frame to frame instead of moving smoothly.
// The fix: a hook on the node update records each transform's parent; a hook in the palette builder then
// computes W from the chain of local matrices and multiplies it by the exact inverse of R, all in double
// (validated against the stored W at every level; see sf_walk).
// Motion vectors need the same precision for the previous frame. Once per frame the game copies R and every W of
// a mesh into the mesh's own "previous" storage; a hook there saves the exact W next to each copy, and a hook in
// the previous-frame palette builder uses it. The copies are per mesh because meshes share bones (face, eyebrows
// and irises all use the head bone) and each builds its previous palette just before its current one.
// Anything unknown falls back to the game's own computation. Switch: "Skeleton".

// Byte patterns ("??" = wildcard), sora_2nd.exe v1.5.0.0. Each must occur exactly once in .text.
static const char SF_NODE_PAT[] =   // 5DF910: node world update (rcx = transform, rdx = parent world or NULL)
    "48 89 5c 24 08 57 48 83 ec 60 48 8b fa 48 8b d9 45 84 c0 74 05 e8 ?? ?? ?? ?? 4c 8d 43 30 48 85 ff 0f 84 ?? ?? ?? ?? "
    "48 8d 54 24 20 48 8b cf e8 ?? ?? ?? ?? 4c 8d 43 20 4c 8b d8 48 8d 54 24 30 e8 ?? ?? ?? ?? 4c 8d 43 10 4c 8b d0 "
    "48 8d 54 24 40 e8 ?? ?? ?? ?? 4c 8b c3 48 8d 54 24 50 4c 8b c8 e8 ?? ?? ?? ??";
static const char SF_CUR_PAT[] =    // 624362: current palette, per-bone W * inv(R) (r12 = &W, inv(R) at [rbp-0x20])
    "4d 8b 26 4d 85 e4 0f 84 ?? ?? ?? ?? 4d 8d 44 24 30 48 8d 54 24 60 48 8d 4d e0 e8 ?? ?? ?? ?? 4d 8d 44 24 20 4c 8b d8 "
    "48 8d 54 24 70 48 8d 4d e0 e8 ?? ?? ?? ?? 4d 8d 44 24 10 4c 8b d0 48 8d 55 80 48 8d 4d e0 e8 ?? ?? ?? ?? 4d 8b c4 "
    "48 8d 55 90 48 8d 4d e0 4c 8b c8 e8 ?? ?? ?? ?? 41 0f 10 09 48 8d 55 a0";
static const char SF_PREV_PAT[] =   // 624810: previous-frame palette (r12 = bone index, [rbp] = &W, r13 = skin)
    "48 39 7d 00 0f 84 ?? ?? ?? ?? 4d 8b dc 48 8d 54 24 60 49 c1 e3 06 48 8d 8c 24 e0 00 00 00 4d 03 9d 98 00 00 00 "
    "4d 8d 43 30 e8 ?? ?? ?? ?? 4d 8d 43 20 48 8b d8 48 8d 54 24 70 48 8d 8c 24 e0 00 00 00 e8 ?? ?? ?? ?? 4d 8d 43 10 "
    "4c 8b d0 48 8d 94 24 80 00 00 00 48 8d 8c 24 e0 00 00 00 e8 ?? ?? ?? ?? 4d 8b c3 48 8d 94 24 90 00 00 00 "
    "48 8d 8c 24 e0 00 00 00 4c 8b c8 e8 ?? ?? ?? ?? 41 0f 10 09";
static const char SF_SAVE_PAT[] =   // 624621: end of "save R and all W as previous" (r9 = skin)
    "41 0f 11 81 b0 00 00 00 41 0f 11 89 c0 00 00 00 41 0f 11 91 d0 00 00 00 41 0f 11 99 e0 00 00 00 "
    "45 33 d2 4d 39 91 88 00 00 00 0f 86 bb 00 00 00 4d 8b 99 80 00 00 00 41 8b d2 0f 1f 44 00 00 4d 8b 03 4d 85 c0 "
    "0f 84 85 00 00 00 41 8b 00 49 8b 89 98 00 00 00 89 04 0a 41 8b 40 04 89 44 0a 04";
// Offsets in the patterns: hook sites, where the original path continues, and where the hooked path continues.
enum { SF_NODE_SITE = 0, SF_NODE_RESUME = 5,
       SF_CUR_SITE = 0x0C, SF_CUR_ORIG = 0x11, SF_CUR_DONE = 0x5D,
       SF_PREV_SITE = 0x0A, SF_PREV_ORIG = 0x12, SF_PREV_DONE = 0x7E,
       SF_SAVE_SITE = 0x20, SF_SAVE_RESUME = 0x2A };
// Skinned mesh object: &W per bone, bone count, saved copies of W (64 bytes each), saved R.
enum { SKIN_BONES = 0x80, SKIN_COUNT = 0x88, SKIN_SAVED = 0x98, SKIN_PREV_R = 0xB0 };
// Both palette builders keep inv(R) at [rsp+0xE0] and expect the rows of W * inv(R) at rsp+0x90/0x80/0x70/0x60.
enum { SF_RINV = 0xE0 };
static const int SF_ROW_OFS[4] = { 0x90, 0x80, 0x70, 0x60 };

static uint8_t *find_unique(uint8_t *mod, const char *spec, int *count)
{
    uint8_t pat[256]; bool wild[256]; size_t n = 0;
    for (const char *s = spec; *s && n < sizeof pat; ) {
        if (*s == ' ') { ++s; continue; }
        if (s[0] == '?') { wild[n] = true; pat[n++] = 0; s += 2; continue; }
        unsigned v; sscanf(s, "%2x", &v); wild[n] = false; pat[n++] = (uint8_t)v; s += 2;
    }
    IMAGE_NT_HEADERS *nt = (IMAGE_NT_HEADERS *)(mod + ((IMAGE_DOS_HEADER *)mod)->e_lfanew);
    IMAGE_SECTION_HEADER *sec = IMAGE_FIRST_SECTION(nt);
    uint8_t *hit = NULL; *count = 0;
    for (int k = 0; k < nt->FileHeader.NumberOfSections; ++k) {
        if (memcmp(sec[k].Name, ".text", 6) != 0) continue;
        uint8_t *t = mod + sec[k].VirtualAddress; size_t len = sec[k].Misc.VirtualSize;
        for (size_t i = 0; i + n <= len; ++i) {
            size_t j = 0;
            while (j < n && (wild[j] || t[i + j] == pat[j])) ++j;
            if (j == n) { if (!hit) hit = t + i; ++*count; }
        }
    }
    return hit;
}

// Parent table: transform -> parent transform (or SF_ROOT), with the time it was last seen.
#define SF_ROOT ((uint64_t)1)
#define PT_BITS 17
#define PT_WAYS 8
typedef struct { volatile uint64_t key, parent, stamp, pad; } pt_entry;
static pt_entry *g_pt;
static long g_sf_nodes, g_sf_exact, g_sf_fallback, g_sf_relinked, g_sf_rotonly, g_sf_prev_hit, g_sf_prev_miss, g_sf_prev_tagmiss, g_sf_saved, g_sf_save_walk, g_sf_disagree;
static bool g_sf_diag;   // skysteady\skelfix.diag: log the counters once per second
static volatile LONG64 g_sf_diag_last;
static void sf_diag_tick(void)
{
    static long last[12];
    LONG64 now = (LONG64)GetTickCount64(), prev = g_sf_diag_last;
    if (now - prev < 1000 || InterlockedCompareExchange64(&g_sf_diag_last, now, prev) != prev) return;
    long cur[12] = { g_sf_nodes, g_sf_exact, g_sf_fallback, g_sf_relinked, g_sf_rotonly, g_sf_prev_hit, g_sf_prev_miss, g_sf_prev_tagmiss, g_af_exact_loc, g_af_stored_loc, g_sf_saved, g_sf_save_walk };
    logf_("skel diag: nodes %ld, bones exact %ld fallback %ld, levels re-anchored %ld rotation-only %ld, prev exact %ld fallback %ld (saved copy differs %ld), attach locator exact %ld stored %ld, saved %ld (new walk %ld)",
          cur[0] - last[0], cur[1] - last[1], cur[2] - last[2], cur[3] - last[3], cur[4] - last[4], cur[5] - last[5], cur[6] - last[6], cur[7] - last[7], cur[8] - last[8], cur[9] - last[9], cur[10] - last[10], cur[11] - last[11]);
    memcpy(last, cur, sizeof last);
}

static inline uint32_t sf_hash(uint64_t k) { return (uint32_t)((k >> 4) * 0x9E3779B97F4A7C15ull >> (64 - PT_BITS)); }

static void sf_record(uint8_t *t, uint8_t *parent_world)
{
    uint64_t key = (uint64_t)t, par = parent_world ? (uint64_t)(parent_world - 0x40) : SF_ROOT, now = GetTickCount64();
    uint32_t h = sf_hash(key), mask = (1u << PT_BITS) - 1;
    pt_entry *oldest = NULL;
    if (!g_on[FX_SKEL]) return;   // entries go stale (250 ms) and are ignored when switched on again
    g_sf_nodes++;
    for (int i = 0; i < PT_WAYS; ++i) {
        pt_entry *e = &g_pt[(h + i) & mask];
        uint64_t k = e->key;
        if (k == key) { if (e->parent != par) e->parent = par; if (e->stamp != now) e->stamp = now; return; }
        if (k == 0 && InterlockedCompareExchange64((volatile LONG64 *)&e->key, (LONG64)key, 0) == 0) { e->parent = par; e->stamp = now; return; }
        if (!oldest || e->stamp < oldest->stamp) oldest = e;
    }
    oldest->key = 0; oldest->parent = par; oldest->stamp = now; oldest->key = key;   // evict the stalest way
}

// Parent of t if t was updated recently (so its memory is live), 0 if unknown, SF_ROOT for a top node.
static uint64_t sf_parent(const uint8_t *t, uint64_t now)
{
    uint64_t key = (uint64_t)t; uint32_t h = sf_hash(key), mask = (1u << PT_BITS) - 1;
    for (int i = 0; i < PT_WAYS; ++i) {
        pt_entry *e = &g_pt[(h + i) & mask];
        if (e->key != key) continue;
        uint64_t p = e->parent, s = e->stamp;
        if (e->key != key || !p || now - s > 250) return 0;
        return p;
    }
    return 0;
}

static void m4_from_f(double *d, const float *f) { for (int i = 0; i < 16; ++i) d[i] = f[i]; }
static void m4_mul(double *o, const double *a, const double *b)   // o = a * b (row-major), o may not alias
{
    for (int r = 0; r < 4; ++r) for (int c = 0; c < 4; ++c)
        o[r * 4 + c] = a[r * 4] * b[c] + a[r * 4 + 1] * b[4 + c] + a[r * 4 + 2] * b[8 + c] + a[r * 4 + 3] * b[12 + c];
}
static double ulp32(double v) { v = fabs(v); return v < 1e-30 ? 1e-45 : ldexp(1.0, ilogb(v) - 23); }
// Is the stored world matrix W of a node what the engine computes from its local L and the stored parent world
// Wp (W = L * Wp in fp32), up to fp32 rounding? Returns bit 1 if the rotation rows (0-2) match and bit 2 if the
// translation row (3) matches. Look-at and spring-bone code overwrites the world rotation of some bones after
// the update and leaves the translation alone; anything else that doesn't match was set some other way.
enum { LV_ROT = 1, LV_TRANS = 2 };
static int sf_level(const float *L, const float *Wp, const float *W)
{
    double l[16], wp[16], t[16]; int r = LV_ROT | LV_TRANS;
    m4_from_f(l, L); m4_from_f(wp, Wp); m4_mul(t, l, wp);
    for (int i = 0; i < 16; ++i) {
        bool tr = i >= 12;
        double tol = (tr && i < 15) ? 4 * ulp32(fmax(fabs(W[i]), fabs(t[i]))) + 1e-7 : 4e-6 * (1 + fabs(W[i]));
        if (!(fabs(t[i] - W[i]) <= tol)) r &= tr ? ~LV_TRANS : ~LV_ROT;
    }
    return r;
}

// Precise world matrix of transform t, as the product of local matrices from the top node down, in double.
// Each level is checked against the engine's stored world matrix (sf_level); a rotation overwritten by the game
// (look-at, spring bones) is taken from the stored matrix with the exact translation kept; any other mismatch is
// re-anchored to the stored matrix there, so the result is always what the game would draw, minus the rounding.
//
// Another thread may be updating these transforms at the same moment. So every matrix is copied once, and the copy
// that was checked is the one that is used; a half-written or outdated matrix then fails the check of its level.
// As a last line of defence the result must agree with `ref`, the bone's stored matrix as the caller read it, to
// within a few fp32 grid steps (normally it is within about 4).
// Returns 0 if t's own parent is unknown or the result doesn't agree (the caller then keeps the game's value).
static bool sf_agrees(const double *E, const float *ref)
{
    double big = fmax(fabs(ref[12]), fmax(fabs(ref[13]), fabs(ref[14]))), tol = 16 * ulp32(big) + 1e-5;
    for (int i = 0; i < 16; ++i) if (!(fabs(E[i] - ref[i]) <= (i >= 12 ? tol : 1e-4 * (1 + fabs(ref[i]))))) return false;
    return true;
}
static int sf_walk(const uint8_t *t, const float *ref, double *E)
{
    const uint8_t *chain[64]; int n = 0; bool top_is_root = false;
    uint64_t now = GetTickCount64();
    chain[n++] = t;
    while (n < 64) {
        uint64_t p = sf_parent(chain[n - 1], now);
        if (!p) break;
        if (p == SF_ROOT) { top_is_root = true; break; }
        chain[n++] = (const uint8_t *)p;
    }
    if (n == 1 && !top_is_root) return 0;                               // own parent unknown
    float Lf[16], Wf[16], Wp[16]; double L[16], tmp[16];
    memcpy(Wp, chain[n - 1] + 0x40, sizeof Wp); m4_from_f(E, Wp);       // top node: its world matrix is exact
    for (int j = n - 2; j >= 0; --j) {
        memcpy(Lf, chain[j], sizeof Lf); memcpy(Wf, chain[j] + 0x40, sizeof Wf);
        int lv = sf_level(Lf, Wp, Wf);
        if (lv & LV_TRANS) {
            m4_from_f(L, Lf);
            m4_mul(tmp, L, E); memcpy(E, tmp, sizeof tmp);
            if (!(lv & LV_ROT)) { for (int i = 0; i < 12; ++i) E[i] = Wf[i]; g_sf_rotonly++; }   // game's rotation, rows 0-2
        } else {
            m4_from_f(E, Wf);
            g_sf_relinked++;
        }
        memcpy(Wp, Wf, sizeof Wp);
    }
    if (!sf_agrees(E, ref)) { g_sf_disagree++; return 0; }
    return 1;
}
static int sf_world_exact(const uint8_t *t, double *E)
{
    float ref[16]; memcpy(ref, t + 0x40, sizeof ref);
    return g_pt ? sf_walk(t, ref, E) : 0;
}

// Tables of exact world matrices, tagged with the fp32 matrix W they belong to. g_sc: the last value drawn per bone,
// keyed by &W. g_sv: the values saved for the previous-frame palettes, keyed by the address of the game's own copy.
#define SC_BITS 15
#define SC_WAYS 4
typedef struct { volatile LONG seq; uint64_t key; volatile uint64_t stamp; float tag[16]; double E[16]; } sc_entry;
static sc_entry *g_sc, *g_sv;

static void sc_put(sc_entry *tab, uint64_t key, const float *tag, const double *E)
{
    uint32_t h = sf_hash(key), mask = (1u << SC_BITS) - 1; sc_entry *c = NULL;
    for (int i = 0; i < SC_WAYS; ++i) {
        sc_entry *e = &tab[(h + i) & mask];
        if (e->key == key) { c = e; break; }
        if (!c || e->stamp < c->stamp) c = e;   // free entries have stamp 0
    }
    LONG s = c->seq;
    if (s & 1 || InterlockedCompareExchange(&c->seq, s + 1, s) != s) return;   // another thread is writing it
    c->key = key; c->stamp = GetTickCount64(); memcpy(c->tag, tag, sizeof c->tag); memcpy(c->E, E, sizeof c->E);
    InterlockedIncrement(&c->seq);
}
// Returns 1 if found with an identical tag, 0 if not found, -1 if found with another tag.
static int sc_get(const sc_entry *tab, uint64_t key, const float *tag, double *E)
{
    uint32_t h = sf_hash(key), mask = (1u << SC_BITS) - 1;
    for (int i = 0; i < SC_WAYS; ++i) {
        const sc_entry *c = &tab[(h + i) & mask];
        LONG s = c->seq;
        if (s & 1 || c->key != key) continue;
        MemoryBarrier();
        int same = memcmp(c->tag, tag, sizeof c->tag) == 0;
        memcpy(E, c->E, sizeof c->E);
        MemoryBarrier();
        return c->seq != s || c->key != key ? 0 : same ? 1 : -1;
    }
    return 0;
}

static void sf_write_rows(uint8_t *fsp, const double *X)
{
    for (int r = 0; r < 4; ++r) { float *o = (float *)(fsp + SF_ROW_OFS[r]); for (int c = 0; c < 4; ++c) o[c] = (float)X[r * 4 + c]; }
}

// The character's root matrix R: the builder copies it to [rsp+0x20] before inverting it (into [rsp+0xE0]) and
// overwrites that copy while processing bone 0. At bone 0 it is captured per thread and inverted in double; the
// game's fp32 inverse is kept as the key that identifies the same builder call for the later bones.
typedef struct { float rinv_game[16]; double rinv[16]; bool valid; float prev[16]; double prev_inv[16]; bool prev_valid; } sf_root_t;
static DWORD g_sf_tls = TLS_OUT_OF_INDEXES;
static long g_sf_noroot;
static sf_root_t *sf_thread_root(void)
{
    sf_root_t *r = (sf_root_t *)TlsGetValue(g_sf_tls);
    if (!r) { r = (sf_root_t *)calloc(1, sizeof *r); if (r) TlsSetValue(g_sf_tls, r); }
    return r;
}
// Exact inverse of a mesh's saved previous R, computed once per mesh (the bones of a mesh come in a row).
static const double *sf_prev_root_inverse(const float *Rp)
{
    sf_root_t *r = sf_thread_root();
    if (!r) return NULL;
    if (!r->prev_valid || memcmp(r->prev, Rp, sizeof r->prev) != 0) {
        double R[16]; m4_from_f(R, Rp); memcpy(r->prev, Rp, sizeof r->prev);
        r->prev_valid = m4_inv(R, r->prev_inv);
    }
    return r->prev_valid ? r->prev_inv : NULL;
}
static const double *sf_root_inverse(uint8_t *fsp, uint64_t bone)
{
    sf_root_t *r = sf_thread_root();
    if (!r) return NULL;
    if (bone == 0) {
        double R[16];
        m4_from_f(R, (const float *)(fsp + 0x20));
        memcpy(r->rinv_game, fsp + SF_RINV, 64);
        r->valid = m4_inv(R, r->rinv);
    }
    if (!r->valid || memcmp(r->rinv_game, fsp + SF_RINV, 64) != 0) return NULL;
    return r->rinv;
}

// Current palette, bone `bone` with world matrix W. fsp = the builder's rsp. Returns 1 if the rows were written.
// X = W * inv(R) with both in double: W from the exact chain of local matrices, inv(R) the exact inverse of the
// fp32 root matrix the GPU multiplies with, so the rendered bone lands on the exact world position.
static int sf_current(const uint8_t *W, uint8_t *fsp, uint64_t bone)
{
    double X[16], E[16];
    float tag[16]; memcpy(tag, W, sizeof tag);
    if (g_sf_diag) sf_diag_tick();
    if (!g_on[FX_SKEL]) return 0;
    const double *Ri = sf_root_inverse(fsp, bone);
    if (!Ri) { g_sf_noroot++; g_sf_fallback++; return 0; }
    if (!sf_walk(W - 0x40, tag, E)) { g_sf_fallback++; return 0; }
    m4_mul(X, E, Ri);
    sf_write_rows(fsp, X);
    sc_put(g_sc, (uint64_t)W, tag, E);
    g_sf_exact++;
    return 1;
}

// Start of a frame: the game copies R and all W of `skin` into its "previous" storage. Save the exact matrices of
// those W with them: the value drawn last if it belongs to this W, else a new walk.
static void sf_save(const uint8_t *skin)
{
    if (!g_on[FX_SKEL]) return;
    const uint8_t *const *bones = *(const uint8_t *const *const *)(skin + SKIN_BONES);
    const uint8_t *saved = *(const uint8_t *const *)(skin + SKIN_SAVED);
    uint64_t n = *(const uint64_t *)(skin + SKIN_COUNT);
    if (!bones || !saved) return;
    for (uint64_t i = 0; i < n; ++i) {
        const uint8_t *W = bones[i]; if (!W) continue;
        float tag[16]; double E[16]; memcpy(tag, W, sizeof tag);
        int hit = sc_get(g_sc, (uint64_t)W, tag, E);
        if (hit == 0) continue;                                          // not drawn lately
        if (hit < 0) { if (!sf_walk(W - 0x40, tag, E)) continue; g_sf_save_walk++; }
        sc_put(g_sv, (uint64_t)(saved + 64 * i), tag, E);
        g_sf_saved++;
    }
}

// Previous-frame palette: saved = the game's saved copy of the bone's W, Rp = the saved copy of R.
static int sf_previous(const float *saved, uint8_t *fsp, const float *Rp)
{
    if (!g_on[FX_SKEL]) return 0;
    double E[16], X[16];
    int hit = sc_get(g_sv, (uint64_t)saved, saved, E);
    const double *Ri = hit == 1 ? sf_prev_root_inverse(Rp) : NULL;
    if (!Ri) { g_sf_prev_miss++; if (hit < 0) g_sf_prev_tagmiss++; return 0; }
    m4_mul(X, E, Ri);
    sf_write_rows(fsp, X);
    g_sf_prev_hit++;
    return 1;
}

// Machine-code emitter for the stubs (no inline assembly, so any compiler can build this file).
typedef struct { uint8_t *p; size_t n; } emit_t;
static void em(emit_t *e, const char *hex)
{
    for (const char *s = hex; *s; ) { if (*s == ' ') { ++s; continue; } unsigned v; sscanf(s, "%2x", &v); e->p[e->n++] = (uint8_t)v; s += 2; }
}
static void em64(emit_t *e, const void *v) { memcpy(e->p + e->n, &v, 8); e->n += 8; }
static void em_call(emit_t *e, void *fn) { em(e, "48 B8"); em64(e, fn); em(e, "FF D0"); }          // mov rax, fn; call rax
static void em_jmp(emit_t *e, void *to) { em(e, "FF 25 00 00 00 00"); em64(e, to); }              // jmp [rip+0]; dq to
static size_t em_jz(emit_t *e) { em(e, "74 00"); return e->n; }                                     // jz short, target patched later
static void em_here(emit_t *e, size_t jz_end) { e->p[jz_end - 1] = (uint8_t)(e->n - jz_end); }      // point that jz here

static size_t sf_stub_node(uint8_t *p, uint8_t *resume)
{
    emit_t e = { p, 0 };
    em(&e, "50 51 52 41 50 41 51 41 52 41 53");   // push rax, rcx, rdx, r8, r9, r10, r11 (rsp now 16-aligned)
    em(&e, "48 83 EC 20");                         // sub rsp, 0x20
    em_call(&e, (void *)sf_record);                // sf_record(rcx = transform, rdx = parent world)
    em(&e, "48 83 C4 20");                         // add rsp, 0x20
    em(&e, "41 5B 41 5A 41 59 41 58 5A 59 58");   // pop r11, r10, r9, r8, rdx, rcx, rax
    em(&e, "48 89 5C 24 08");                      // original: mov [rsp+8], rbx
    em_jmp(&e, resume);
    return e.n;
}
static size_t sf_stub_cur(uint8_t *p, uint8_t *orig, uint8_t *done)
{
    emit_t e = { p, 0 };
    em(&e, "48 83 EC 20");                         // sub rsp, 0x20
    em(&e, "4C 89 E1");                            // mov rcx, r12          (&W)
    em(&e, "48 8D 54 24 20");                      // lea rdx, [rsp+0x20]   (builder's rsp)
    em(&e, "49 89 D8");                            // mov r8, rbx           (bone index)
    em_call(&e, (void *)sf_current);
    em(&e, "48 83 C4 20 85 C0");                   // add rsp, 0x20; test eax, eax
    size_t jz = em_jz(&e);                         // jz original
    em(&e, "48 8D 84 24 90 00 00 00");             // lea rax, [rsp+0x90]   (row 0)
    em(&e, "4C 8D 8C 24 80 00 00 00");             // lea r9, [rsp+0x80]    (row 1)
    em(&e, "4C 8D 54 24 70");                      // lea r10, [rsp+0x70]   (row 2)
    em(&e, "4C 8D 5C 24 60");                      // lea r11, [rsp+0x60]   (row 3)
    em_jmp(&e, done);
    em_here(&e, jz);
    em(&e, "4D 8D 44 24 30");                      // original: lea r8, [r12+0x30]
    em_jmp(&e, orig);
    return e.n;
}
static size_t sf_stub_prev(uint8_t *p, uint8_t *orig, uint8_t *done)
{
    emit_t e = { p, 0 };
    em(&e, "48 83 EC 20");                         // sub rsp, 0x20
    em(&e, "4C 89 E1 48 C1 E1 06");                // mov rcx, r12; shl rcx, 6
    em(&e, "49 03 8D 98 00 00 00");                // add rcx, [r13+0x98]   (saved copy of W)
    em(&e, "48 8D 54 24 20");                      // lea rdx, [rsp+0x20]   (builder's rsp)
    em(&e, "4D 8D 85 B0 00 00 00");                // lea r8, [r13+0xB0]    (saved copy of R)
    em_call(&e, (void *)sf_previous);
    em(&e, "48 83 C4 20 85 C0");                   // add rsp, 0x20; test eax, eax
    size_t jz = em_jz(&e);                         // jz original
    em(&e, "48 8D 84 24 90 00 00 00");             // lea rax, [rsp+0x90]
    em(&e, "4C 8D 8C 24 80 00 00 00");             // lea r9, [rsp+0x80]
    em(&e, "4C 8D 54 24 70");                      // lea r10, [rsp+0x70]
    em(&e, "48 8D 5C 24 60");                      // lea rbx, [rsp+0x60]
    em_jmp(&e, done);
    em_here(&e, jz);
    em(&e, "4D 8B DC 48 8D 54 24 60");             // original: mov r11, r12; lea rdx, [rsp+0x60]
    em_jmp(&e, orig);
    return e.n;
}

static size_t sf_stub_save(uint8_t *p, uint8_t *resume)   // in a leaf function: only r9 is live, rsp = 8 (mod 16)
{
    emit_t e = { p, 0 };
    em(&e, "41 51 48 83 EC 20");                   // push r9; sub rsp, 0x20
    em(&e, "4C 89 C9");                            // mov rcx, r9           (skin)
    em_call(&e, (void *)sf_save);
    em(&e, "48 83 C4 20 41 59");                   // add rsp, 0x20; pop r9
    em(&e, "45 33 D2 4D 39 91 88 00 00 00");       // original: xor r10d, r10d; cmp [r9+0x88], r10
    em_jmp(&e, resume);                            // (jmp keeps the flags)
    return e.n;
}

static bool write_jmp(uint8_t *site, size_t len, uint8_t *to)
{
    int64_t rel = (int64_t)(to - (site + 5));
    if (rel < INT32_MIN || rel > INT32_MAX) return false;
    uint8_t b[16] = { 0xE9 }; memcpy(b + 1, &rel, 4); for (size_t i = 5; i < len; ++i) b[i] = 0x90;
    DWORD oldp;
    if (!VirtualProtect(site, len, PAGE_EXECUTE_READWRITE, &oldp)) return false;
    memcpy(site, b, len);   // at add-on load time, before the game runs this code
    VirtualProtect(site, len, oldp, &oldp); FlushInstructionCache(GetCurrentProcess(), site, len);
    return true;
}

static void install_skelfix(void)
{
    g_fx_status[FX_SKEL] = "not available: the game code was not recognised (other game or version?)";
    wchar_t p[MAX_PATH]; swprintf(p, MAX_PATH, L"%ls\\skelfix.diag", g_dir); g_sf_diag = file_exists(p);
    uint8_t *mod = (uint8_t *)GetModuleHandleW(NULL);
    int c1, c2, c3, c4;
    uint8_t *mn = find_unique(mod, SF_NODE_PAT, &c1), *mc = find_unique(mod, SF_CUR_PAT, &c2), *mp = find_unique(mod, SF_PREV_PAT, &c3), *ms = find_unique(mod, SF_SAVE_PAT, &c4);
    if (c1 != 1 || c2 != 1 || c3 != 1 || c4 != 1) { logf_("skeleton fix: code patterns found %d/%d/%d/%d times (expected 1 each); not applied", c1, c2, c3, c4); return; }
    g_sf_tls = TlsAlloc();
    if (g_sf_tls == TLS_OUT_OF_INDEXES) { logf_("skeleton fix: no TLS slot; not applied"); return; }
    g_pt = (pt_entry *)VirtualAlloc(NULL, sizeof(pt_entry) << PT_BITS, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    g_sc = (sc_entry *)VirtualAlloc(NULL, sizeof(sc_entry) << SC_BITS, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    g_sv = (sc_entry *)VirtualAlloc(NULL, sizeof(sc_entry) << SC_BITS, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    uint8_t *stubs = af_alloc_near(mn, 4096);
    if (!g_pt || !g_sc || !g_sv || !stubs) { logf_("skeleton fix: out of memory; not applied"); return; }
    uint8_t *s_node = stubs, *s_cur = stubs + 0x100, *s_prev = stubs + 0x200, *s_save = stubs + 0x300;
    sf_stub_node(s_node, mn + SF_NODE_RESUME);
    sf_stub_cur(s_cur, mc + SF_CUR_ORIG, mc + SF_CUR_DONE);
    sf_stub_prev(s_prev, mp + SF_PREV_ORIG, mp + SF_PREV_DONE);
    sf_stub_save(s_save, ms + SF_SAVE_RESUME);
    DWORD oldp; VirtualProtect(stubs, 4096, PAGE_EXECUTE_READ, &oldp); FlushInstructionCache(GetCurrentProcess(), stubs, 4096);
    HMODULE pin; GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_PIN | GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS, (LPCWSTR)(void *)sf_record, &pin);
    // Palette hooks first: they work without the node hook (they fall back), the reverse isn't true.
    if (!write_jmp(mc + SF_CUR_SITE, 5, s_cur) || !write_jmp(mp + SF_PREV_SITE, 8, s_prev) || !write_jmp(ms + SF_SAVE_SITE, 10, s_save) || !write_jmp(mn + SF_NODE_SITE, 5, s_node)) {
        logf_("skeleton fix: could not write the hooks; not applied (partially written hooks fall back safely)"); return;
    }
    g_fx_status[FX_SKEL] = NULL;
    logf_("skeleton fix applied (hooks at exe+%llX, +%llX, +%llX, +%llX)", (unsigned long long)(mn - mod), (unsigned long long)(mc + SF_CUR_SITE - mod), (unsigned long long)(mp + SF_PREV_SITE - mod), (unsigned long long)(ms + SF_SAVE_SITE - mod));
}

// ---------- First-person camera precision fix ----------
// The first-person camera aims at a point 0.1 m in front of the eye: target = eye + R*(0,0,0.1), stored in fp32
// world coordinates. Far from the origin that point lies on a ~0.1 mm grid, so the view direction, rebuilt later
// as eye - target, can only turn in steps of ~1e-3 rad (about 2 px). A slowly turning camera judders by
// those steps. The fix: hook A (camera controller) remembers the exact offset R*(0,0,0.1) together with the eye
// and target it produced; hook B (view axes builder) uses -offset instead of eye - target when the camera's eye
// and target are exactly the remembered ones (and the switch is on). Nothing else changes. Switch: "Camera".
static const char CF_CTRL_PAT[] =   // 272676: target = eye + offset (rax = &offset, r9 = camera record)
    "f3 41 0f 10 49 24 f3 41 0f 10 41 28 f3 0f 58 40 08 f3 0f 58 48 04 f3 0f 10 10 f3 41 0f 58 51 20 4d 89 79 6c "
    "f3 41 0f 11 41 44 f3 41 0f 11 41 54 f3 41 0f 11 41 64 f3 41 0f 11 51 3c f3 41 0f 11 51 4c f3 41 0f 11 51 5c";
static const char CF_VIEW_PAT[] =   // 5C3D50: view axes from eye [rcx+8] and target [rcx+0x18]
    "48 8b c4 48 89 58 10 48 89 70 18 57 48 81 ec c0 00 00 00 0f 29 70 e8 0f 57 db 44 0f 29 40 c8 49 8b d9 44 0f 29 48 b8 "
    "49 8b f8 44 0f 29 50 a8 48 8b f2 44 0f 29 58 98 f3 44 0f 10 59 08 f3 44 0f 5c 59 18 44 0f 29 60 88 f3 44 0f 10 61 0c "
    "f3 44 0f 5c 61 1c 44 0f 29 6c 24 40 f3 44 0f 10 69 10 41 0f 28 f3 f3 44 0f 5c 69 20";
enum { CF_CTRL_SITE = 0x20, CF_CTRL_RESUME = 0x2A, CF_VIEW_SITE = 0x37, CF_VIEW_RESUME = 0x6A };
typedef struct { float off[3], tgt[3], eye[3]; volatile LONG hits, on; } cf_stash_t;   // layout used by the stubs (on at +0x28)
static cf_stash_t *g_cf;

static size_t cf_stub_ctrl(uint8_t *p, uint8_t *resume)
{
    emit_t e = { p, 0 };
    em(&e, "51 52 48 B9"); em64(&e, g_cf);                    // push rcx; push rdx; mov rcx, stash
    em(&e, "8B 10 89 11 8B 50 04 89 51 04 8B 50 08 89 51 08"); // off = [rax..rax+8]
    em(&e, "F3 0F 11 51 0C F3 0F 11 49 10 F3 0F 11 41 14");   // tgt = xmm2, xmm1, xmm0
    em(&e, "41 8B 51 20 89 51 18 41 8B 51 24 89 51 1C 41 8B 51 28 89 51 20");   // eye = [r9+0x20..0x28]
    em(&e, "5A 59");                                           // pop rdx; pop rcx
    em(&e, "4D 89 79 6C F3 41 0F 11 41 44");                   // original: mov [r9+0x6c], r15; movss [r9+0x44], xmm0
    em_jmp(&e, resume);
    return e.n;
}
static size_t cf_stub_view(uint8_t *p, uint8_t *resume)
{
    emit_t e = { p, 0 };
    em(&e, "44 0F 29 60 88 44 0F 29 6C 24 40");                // original: save xmm12, xmm13
    em(&e, "F3 44 0F 10 59 08 F3 44 0F 5C 59 18");             // original: xmm11 = eye.x - target.x
    em(&e, "F3 44 0F 10 61 0C F3 44 0F 5C 61 1C");             //           xmm12 = eye.y - target.y
    em(&e, "F3 44 0F 10 69 10 F3 44 0F 5C 69 20");             //           xmm13 = eye.z - target.z
    em(&e, "48 BA"); em64(&e, g_cf);                           // mov rdx, stash (rdx, r8 are free here)
    em(&e, "83 7A 28 00 74 00"); size_t joff = e.n;            // cmp dword [rdx+0x28],0; je skip (switch off)
    static const uint8_t cmp[6][2] = { {0x08,0x18}, {0x0C,0x1C}, {0x10,0x20}, {0x18,0x0C}, {0x1C,0x10}, {0x20,0x14} };
    size_t jn[6];
    for (int i = 0; i < 6; ++i) {                              // mov r8d, [rcx+a]; cmp r8d, [rdx+b]; jne skip
        char h[64]; snprintf(h, sizeof h, "44 8B 41 %02X 44 3B 42 %02X", cmp[i][0], cmp[i][1]); em(&e, h);
        em(&e, "75 00"); jn[i] = e.n;
    }
    em(&e, "45 0F 57 DB F3 44 0F 5C 1A");                      // xmm11 = 0 - off.x
    em(&e, "45 0F 57 E4 F3 44 0F 5C 62 04");                   // xmm12 = 0 - off.y
    em(&e, "45 0F 57 ED F3 44 0F 5C 6A 08");                   // xmm13 = 0 - off.z
    em(&e, "F0 FF 42 24");                                     // lock inc dword [rdx+0x24]  (hits)
    for (int i = 0; i < 6; ++i) em_here(&e, jn[i]);
    em_here(&e, joff);
    em(&e, "41 0F 28 F3");                                     // original: movaps xmm6, xmm11
    em_jmp(&e, resume);
    return e.n;
}

static void install_camfix(void)
{
    g_fx_status[FX_CAM] = "not available: the game code was not recognised (other game or version?)";
    uint8_t *mod = (uint8_t *)GetModuleHandleW(NULL);
    int c1, c2;
    uint8_t *mc = find_unique(mod, CF_CTRL_PAT, &c1), *mv = find_unique(mod, CF_VIEW_PAT, &c2);
    if (c1 != 1 || c2 != 1) { logf_("camera fix: code patterns found %d/%d times (expected 1 each); not applied", c1, c2); return; }
    g_cf = (cf_stash_t *)VirtualAlloc(NULL, 4096, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    uint8_t *stubs = af_alloc_near(mv, 4096);
    if (!g_cf || !stubs) { logf_("camera fix: out of memory; not applied"); return; }
    g_cf->on = g_on[FX_CAM];
    uint8_t *s_ctrl = stubs, *s_view = stubs + 0x100;
    cf_stub_ctrl(s_ctrl, mc + CF_CTRL_RESUME);
    cf_stub_view(s_view, mv + CF_VIEW_RESUME);
    DWORD oldp; VirtualProtect(stubs, 4096, PAGE_EXECUTE_READ, &oldp); FlushInstructionCache(GetCurrentProcess(), stubs, 4096);
    int64_t r1 = (int64_t)(s_ctrl - (mc + CF_CTRL_SITE + 5)), r2 = (int64_t)(s_view - (mv + CF_VIEW_SITE + 5));
    if (r1 < INT32_MIN || r1 > INT32_MAX || r2 < INT32_MIN || r2 > INT32_MAX) { logf_("camera fix: stubs out of range; not applied"); return; }
    HMODULE pin; GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_PIN | GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS, (LPCWSTR)(void *)install_camfix, &pin);
    // View hook first: without the controller hook the stash stays empty and it never matches.
    if (!write_jmp(mv + CF_VIEW_SITE, 6, s_view) || !write_jmp(mc + CF_CTRL_SITE, 10, s_ctrl)) {
        logf_("camera fix: could not write the hooks; not applied"); return;
    }
    g_fx_status[FX_CAM] = NULL;
    logf_("camera fix applied (hooks at exe+%llX, +%llX)", (unsigned long long)(mc + CF_CTRL_SITE - mod), (unsigned long long)(mv + CF_VIEW_SITE - mod));
}

// ---------- Map holes ----------
// A few map models have small gaps you can see through. Models store their vertices as separate lists (positions,
// normals, texture coordinates, ...). The game reads each list into its own memory and hands it to the graphics card;
// the hook sits between the two and moves the few vertices that close a gap. A list is only changed if its header and
// a hash of its whole content match the known original. No model data is added and no file is changed.
// Switch: "MapHoles" (applies when a map is loaded). Only in 2nd Chapter: 1st Chapter doesn't have this area.
static const char MF_PAT[] =   // 595D4C: vertex list read into rdi (rbx = list header), before the GPU buffer is made
    "44 8b 43 04 48 8b f8 48 8b 45 d7 48 8b d7 48 8b c8 4c 8b 08 41 ff 51 38 8b 0b 8b 53 04 8b 43 08 83 f9 07 0f 85 90 00 00 00 "
    "89 45 07 45 33 c9 49 8b 07 4c 8b c7 89 4d ff 49 8b cf 89 55 03 48 8d 55 ff";
enum { MF_SITE = 0x18, MF_RESUME = 0x1D };   // hook at "mov ecx,[rbx]; mov edx,[rbx+4]"
typedef struct { uint32_t type, size, stride, mesh, part; } mf_header_t;   // as in the model file
typedef struct { mf_header_t h; uint64_t hash; } mf_list_t;
typedef struct { int list, comp; float value; const uint16_t *idx; int n; } mf_edit_t;   // set component comp of these vertices
#define MF_COUNT(a) ((int)(sizeof(a) / sizeof((a)[0])))
// Gap 1: an edge that ends too early is extended, and its texture continues at the same rate (docs/TECHNICAL.md).
static const uint16_t MF_GAP1_END[] = { 872, 882, 886, 889, 892, 896, 897, 902, 903, 1391, 1393, 1415, 1418, 1419, 1464, 1465, 1514, 1515, 1586, 1587, 3690, 3700, 3704, 3707, 3710, 3714, 3715, 3720, 3721, 4209, 4211, 4233, 4236, 4237, 4282, 4283, 4332, 4333, 4404, 4405 };
static const uint16_t MF_GAP1_U0[] = { 872, 882, 902, 903, 1415, 1418, 1419, 3690, 3700, 3720, 3721, 4233, 4236, 4237 };
static const uint16_t MF_GAP1_U1[] = { 1464, 1465, 4282, 4283 };
static const uint16_t MF_GAP1_U2[] = { 886, 889, 892, 896, 897, 1391, 1393, 3704, 3707, 3710, 3714, 3715, 4209, 4211 };
static const uint16_t MF_GAP1_U3[] = { 1514, 4332 };
static const uint16_t MF_GAP1_U4[] = { 1515, 4333 };
static const uint16_t MF_GAP1_U5[] = { 1586, 4404 };
static const uint16_t MF_GAP1_U6[] = { 1587, 4405 };
static const mf_list_t MF_LISTS[] = {
    { { 0, 215580, 12, 17, 0 }, 0x0d04d88bc0c2c182ull },
    { { 4, 143720, 8, 17, 0 }, 0xafc4d251c4b0c72cull },
    { { 0, 16260, 12, 14, 1 }, 0x3c4b5d57ff95c574ull },
    { { 1, 5420, 4, 14, 1 }, 0x66a6d515fe0fe2c7ull },
    { { 2, 5420, 4, 14, 1 }, 0x6cd7b523f80796d7ull },
    { { 4, 10840, 8, 14, 1 }, 0xb74b095c78af45d8ull } };
static const mf_edit_t MF_EDITS[] = {
    { 0, 2, -390.0f, MF_GAP1_END, MF_COUNT(MF_GAP1_END) },
    { 1, 0, 1.12506f, MF_GAP1_U0, MF_COUNT(MF_GAP1_U0) },
    { 1, 0, 2.27248f, MF_GAP1_U1, MF_COUNT(MF_GAP1_U1) },
    { 1, 0, 2.62496f, MF_GAP1_U2, MF_COUNT(MF_GAP1_U2) },
    { 1, 0, 3.12964f, MF_GAP1_U3, MF_COUNT(MF_GAP1_U3) },
    { 1, 0, 3.12971f, MF_GAP1_U4, MF_COUNT(MF_GAP1_U4) },
    { 1, 0, 3.12996f, MF_GAP1_U5, MF_COUNT(MF_GAP1_U5) },
    { 1, 0, 3.13003f, MF_GAP1_U6, MF_COUNT(MF_GAP1_U6) } };
// Gap 2: a step without a front. One floor tile is stretched over its neighbour in the same plane, and the neighbour
// becomes the front of the step (docs/TECHNICAL.md).
typedef struct { int list, vert, bytes; union { float f[3]; uint8_t b[4]; } v; } mf_put_t;   // overwrite one vertex in a list
static const mf_put_t MF_PUTS[] = {
    { 2, 839, 12, { .f = { -1557.78186f, 0.0f, -295.350006f } } },
    { 2, 840, 12, { .f = { -1559.56372f, 0.0f, -295.350006f } } },
    { 2, 905, 12, { .f = { -1552.43591f, 0.0f, -295.350006f } } },
    { 2, 906, 12, { .f = { -1559.56409f, 0.0f, -295.350006f } } },
    { 2, 907, 12, { .f = { -1552.43591f, -0.125f, -295.350006f } } },
    { 2, 908, 12, { .f = { -1559.56409f, -0.125f, -295.350006f } } },
    { 3, 905, 4, { .b = { 0, 0, 127, 0 } } },
    { 3, 906, 4, { .b = { 0, 0, 127, 0 } } },
    { 3, 907, 4, { .b = { 0, 0, 127, 0 } } },
    { 3, 908, 4, { .b = { 0, 0, 127, 0 } } },
    { 4, 905, 4, { .b = { 0, 127, 0, 0 } } },
    { 4, 906, 4, { .b = { 0, 127, 0, 0 } } },
    { 4, 907, 4, { .b = { 0, 127, 0, 0 } } },
    { 4, 908, 4, { .b = { 0, 127, 0, 0 } } },
    { 5, 839, 8, { .f = { 0.757020533f, 0.683238149f } } },
    { 5, 840, 8, { .f = { 0.757020712f, 0.79461509f } } },
    { 5, 905, 8, { .f = { 0.757019758f, 0.349107146f } } },
    { 5, 906, 8, { .f = { 0.757020712f, 0.79461509f } } },
    { 5, 907, 8, { .f = { 0.749207258f, 0.349107146f } } },
    { 5, 908, 8, { .f = { 0.749208212f, 0.79461509f } } } };
static bool g_mf_hooked;
static long g_mf_lists;

static uint64_t mf_hash(const uint8_t *p, size_t n)   // FNV-1a
{
    uint64_t h = 0xcbf29ce484222325ull;
    for (size_t i = 0; i < n; ++i) h = (h ^ p[i]) * 0x100000001b3ull;
    return h;
}
static void mf_fix(const mf_header_t *h, uint8_t *data)
{
    if (!g_on[FX_MAP] || !data) return;
    for (int l = 0; l < MF_COUNT(MF_LISTS); ++l) {
        if (memcmp(h, &MF_LISTS[l].h, sizeof *h) || mf_hash(data, h->size) != MF_LISTS[l].hash) continue;
        for (int e = 0; e < MF_COUNT(MF_EDITS); ++e) {
            const mf_edit_t *d = &MF_EDITS[e];
            if (d->list != l) continue;
            for (int i = 0; i < d->n; ++i) memcpy(data + (size_t)d->idx[i] * h->stride + 4 * d->comp, &d->value, 4);
        }
        for (int i = 0; i < MF_COUNT(MF_PUTS); ++i)
            if (MF_PUTS[i].list == l) memcpy(data + (size_t)MF_PUTS[i].vert * h->stride, &MF_PUTS[i].v, (size_t)MF_PUTS[i].bytes);
        InterlockedIncrement(&g_mf_lists);
        logf_("map holes: corrected vertex list %d of %d", l + 1, MF_COUNT(MF_LISTS));
        return;
    }
}
static size_t mf_stub(uint8_t *p, uint8_t *resume)   // right after a call: volatile registers are free, stack is ready for a call
{
    emit_t e = { p, 0 };
    em(&e, "48 89 D9 48 89 FA");                   // mov rcx, rbx (header); mov rdx, rdi (data)
    em_call(&e, (void *)mf_fix);
    em(&e, "8B 0B 8B 53 04");                      // original: mov ecx, [rbx]; mov edx, [rbx+4]
    em_jmp(&e, resume);
    return e.n;
}
static bool g_sky2;   // running in Trails in the Sky 2nd Chapter
static bool is_sky2(const wchar_t *exe)
{
    const wchar_t *s = wcsrchr(exe, L'\\');
    return _wcsicmp(s ? s + 1 : exe, L"sora_2nd.exe") == 0;
}
static void install_mapfix(void)
{
    if (!g_sky2) { logf_("map holes fix: only for Trails in the Sky 2nd Chapter; not used in this game"); return; }
    g_fx_status[FX_MAP] = "not available: the game code was not recognised (other game or version?)";
    uint8_t *mod = (uint8_t *)GetModuleHandleW(NULL);
    int c;
    uint8_t *m = find_unique(mod, MF_PAT, &c);
    if (c != 1) { logf_("map holes fix: code pattern found %d times (expected 1); not applied", c); return; }
    uint8_t *stub = af_alloc_near(m, 4096);
    if (!stub) { logf_("map holes fix: out of memory; not applied"); return; }
    mf_stub(stub, m + MF_RESUME);
    DWORD oldp; VirtualProtect(stub, 4096, PAGE_EXECUTE_READ, &oldp); FlushInstructionCache(GetCurrentProcess(), stub, 4096);
    HMODULE pin; GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_PIN | GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS, (LPCWSTR)(void *)install_mapfix, &pin);
    if (!write_jmp(m + MF_SITE, 5, stub)) { logf_("map holes fix: could not write the hook; not applied"); return; }
    g_mf_hooked = true;
    g_fx_status[FX_MAP] = NULL;
    logf_("map holes fix applied (hook at exe+%llX)", (unsigned long long)(m + MF_SITE - mod));
}

// ---------- Settings ----------
// skysteady\settings.ini, section [fixes]: MotionVectors, Attachments, Skeleton, Camera, MapHoles = 1 (on) or 0 (off).
static void settings_path(wchar_t *p) { swprintf(p, MAX_PATH, L"%ls\\settings.ini", g_dir); }
static void load_settings(void)
{
    wchar_t p[MAX_PATH]; settings_path(p);
    for (int i = 0; i < FX_N; ++i) g_on[i] = GetPrivateProfileIntW(L"fixes", FX_KEY[i], 1, p) ? 1 : 0;
}
static void save_settings(void)
{
    wchar_t p[MAX_PATH]; settings_path(p);
    for (int i = 0; i < FX_N; ++i) WritePrivateProfileStringW(L"fixes", FX_KEY[i], g_on[i] ? L"1" : L"0", p);
}
static void set_fix(int i, bool on)
{
    InterlockedExchange(&g_on[i], on ? 1 : 0);
    if (i == FX_CAM && g_cf) InterlockedExchange(&g_cf->on, on ? 1 : 0);
    save_settings();
    logf_("%ls switched %s", FX_KEY[i], on ? "on" : "off");
}

// ---------- Settings panel in ReShade's Add-ons tab ----------
// ReShade gives add-ons its Dear ImGui functions as a table of function pointers. This file doesn't use the
// ReShade or ImGui headers, so it asks for the table of ImGui 1.86 (version 18600, which ReShade keeps for
// compatibility) and calls the few entries it needs by index. The indices are the positions of these functions
// in ReShade's imgui_function_table_18600 struct (source/imgui_function_table_18600.hpp).
enum { IG_PushTextWrapPos = 64, IG_PopTextWrapPos = 65, IG_Separator = 73, IG_Spacing = 76,
       IG_TextUnformatted = 104, IG_Checkbox = 117 };
static void *const *g_ig;
typedef void (*ig_void_fn)(void);
typedef void (*ig_float_fn)(float);
typedef void (*ig_text_fn)(const char *, const char *);
typedef bool (*ig_checkbox_fn)(const char *, bool *);
static void ig_text(const char *t) { ((ig_text_fn)g_ig[IG_TextUnformatted])(t, NULL); }
static void ig_wrapped(const char *t)
{
    ((ig_float_fn)g_ig[IG_PushTextWrapPos])(0.0f); ig_text(t); ((ig_void_fn)g_ig[IG_PopTextWrapPos])();
}

static const char *const FX_LABEL[FX_N] = {
    "Motion vectors (corrected input for TAA / FSR)",
    "Attached objects (shaking glasses and props)",
    "Skeleton (fingers and body moving in tiny steps)",
    "First-person camera (judder in slow camera turns)",
    "Map hole fix" };
static const char *const FX_HELP[FX_N] = {
    ("Corrects the motion vectors the game gives to TAA and FSR, which removes shimmer on characters. Takes effect for shaders loaded after the "
     "change: restart the game to switch it completely."),
    "Computes where attached objects sit on a character in double precision.",
    "Computes the bone matrices sent to the GPU in double precision.",
    "Uses the exact view direction instead of a rounded look-at point.",
    "Fix for missing textures in a late game area. Takes effect the next time the area is loaded." };

static bool g_old_addon;   // shimfix.addon64 (version 1.x of this add-on) is loaded as well

static void on_settings(void *runtime)
{
    (void)runtime;
    if (g_old_addon) { ig_wrapped("Warning: shimfix.addon64, the old version of this add-on, is also installed. Delete it and its shimfix folder from the game folder."); ((ig_void_fn)g_ig[IG_Spacing])(); }
    ig_wrapped("All fixes are on by default. Changes apply immediately unless noted, and are saved to skysteady\\settings.ini.");
    ((ig_void_fn)g_ig[IG_Spacing])();
    for (int i = 0; i < FX_N; ++i) {
        if (i == FX_MAP && !g_sky2) continue;
        bool v = g_on[i] != 0;
        if (((ig_checkbox_fn)g_ig[IG_Checkbox])(FX_LABEL[i], &v)) set_fix(i, v);
        if (g_fx_status[i]) { char b[160]; snprintf(b, sizeof b, "    %s", g_fx_status[i]); ig_wrapped(b); }
        else { char b[400]; snprintf(b, sizeof b, "    %s", FX_HELP[i]); ig_wrapped(b); }
        ((ig_void_fn)g_ig[IG_Spacing])();
    }
    ((ig_void_fn)g_ig[IG_Separator])();
    ig_text("SkySteady " SKYSTEADY_VERSION);
}

static void check_shaders(void)
{
    wchar_t p[MAX_PATH]; swprintf(p, MAX_PATH, L"%ls\\*.cso", g_dir);
    WIN32_FIND_DATAW fd; HANDLE h = FindFirstFileW(p, &fd); long n = 0;
    if (h != INVALID_HANDLE_VALUE) { do ++n; while (FindNextFileW(h, &fd)); FindClose(h); }
    if (n == 0) g_fx_status[FX_MV] = "not available: no fixed shaders in the skysteady folder. Run tools\\build_shaders.py --install.";
    logf_("%ld fixed shaders in the skysteady folder", n);
}

typedef void (*reg_overlay_fn)(const char *, void *);
typedef void (*reg_overlay_addon_fn)(void *, const char *, void *);
typedef const void *(*get_imgui_fn)(uint32_t);
static void register_settings(HMODULE rs)
{
    get_imgui_fn gi = (get_imgui_fn)GetProcAddress(rs, "ReShadeGetImGuiFunctionTable");
    g_ig = gi ? (void *const *)gi(18600) : NULL;
    if (!g_ig) { logf_("settings panel unavailable (this ReShade version doesn't offer the ImGui 1.86 table); edit skysteady\\settings.ini instead"); return; }
    reg_overlay_addon_fn rfa = (reg_overlay_addon_fn)GetProcAddress(rs, "ReShadeRegisterOverlayForAddon");
    reg_overlay_fn ro = (reg_overlay_fn)GetProcAddress(rs, "ReShadeRegisterOverlay");
    if (rfa) rfa(g_self, NULL, (void *)on_settings);   // title NULL = this add-on's settings in the Add-ons tab
    else if (ro) ro(NULL, (void *)on_settings);
    else logf_("settings panel unavailable (no overlay API); edit skysteady\\settings.ini instead");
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
        wcscat_s(g_dir, MAX_PATH, L"\\skysteady");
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
        load_settings();
        wchar_t exe[MAX_PATH] = L""; GetModuleFileNameW(NULL, exe, MAX_PATH); g_sky2 = is_sky2(exe);
        logf_("---- SkySteady " SKYSTEADY_VERSION " loaded (dump=%d) ---- fixes: motion vectors %s, attachments %s, skeleton %s, camera %s, map holes %s",
              (int)g_dump, g_on[FX_MV] ? "on" : "off", g_on[FX_ATTACH] ? "on" : "off", g_on[FX_SKEL] ? "on" : "off", g_on[FX_CAM] ? "on" : "off", !g_sky2 ? "not used" : g_on[FX_MAP] ? "on" : "off");
        check_shaders();
        g_old_addon = GetModuleHandleW(L"shimfix.addon64") != NULL;
        if (g_old_addon) logf_("WARNING: shimfix.addon64 (version 1.x) is also loaded. Delete it and its shimfix folder; skysteady.addon64 replaces both.");
        install_attachfix();
        install_skelfix();
        install_camfix();
        install_mapfix();
        register_settings(rs);
    } else if (reason == DLL_PROCESS_DETACH) {
        logf_("unload: VS creations %ld, replaced %ld (distinct fixed shaders %ld, read failures %ld), dumped %ld", g_seen, g_replaced, g_unique, g_failed, g_dumped);
        if (g_af_ret) logf_("unload: attach fix computations %ld (degenerate %ld; locator from skeleton %ld, stored %ld)", g_af_calls, g_af_singular, g_af_exact_loc, g_af_stored_loc);
        if (g_pt) logf_("unload: skeleton fix: node updates %ld; bones exact %ld, fallback %ld (no root %ld), levels re-anchored %ld, rotation-only %ld; previous-frame exact %ld, fallback %ld; discarded results %ld", g_sf_nodes, g_sf_exact, g_sf_fallback, g_sf_noroot, g_sf_relinked, g_sf_rotonly, g_sf_prev_hit, g_sf_prev_miss, g_sf_disagree);
        if (g_cf) logf_("unload: camera fix: precise view direction used %ld times", g_cf->hits);
        if (g_mf_hooked) logf_("unload: map holes: vertex lists corrected %ld", g_mf_lists);
        HMODULE rs = find_reshade();
        if (rs) { unreg_addon_fn ua = (unreg_addon_fn)GetProcAddress(rs, "ReShadeUnregisterAddon"); if (ua) ua(h); }
    }
    return TRUE;
}
