/* JC2Remix.exe: runs the Remix fork's software path tracer for JC2FX. See ../remixlink.h for the link.
   JC2FX starts it; it ends with the game. It has no visible window: Remix draws into a hidden one, and the light goes back to
   the game through shared memory.
   Usage: JC2Remix.exe <shared memory name> <id of the game's process> */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wmissing-field-initializers"
#include "../../public/include/remix/remix_c.h"
#pragma clang diagnostic pop
#include "../../src/dxvk/rtx_render/rtx_software_lighting_api.h"
#include "../remixlink.h"

#define SLOTS 32768u                                                    /* a power of two, well above the meshes of the world */
typedef struct { unsigned id; remixapi_MeshHandle mesh; remixapi_SceneInstanceHandle instance; unsigned tris; } Entry;    /* id 0: empty */
static struct {
    RlShared *s; HANDLE wake, game; FILE *log; HWND wnd; remixapi_Interface api; PFN_remixinternal_ReadSoftwareLighting read;
    Entry e[SLOTS]; unsigned meshes, tris; remixapi_SceneLightHandle sun; float sunNow[6]; unsigned lastFrame; double sentAt;
    float sunOf[8][3]; unsigned *buf;
} h;

static double now_s(void) { static LARGE_INTEGER f; LARGE_INTEGER t; if (!f.QuadPart) QueryPerformanceFrequency(&f); QueryPerformanceCounter(&t); return (double)t.QuadPart / (double)f.QuadPart; }
static void say(const char *f, ...)
{
    va_list a; va_start(a, f); if (h.log) { fprintf(h.log, "[%9.3f] ", now_s()); vfprintf(h.log, f, a); fputc('\n', h.log); fflush(h.log); } va_end(a);
}
static int fail(const char *f, ...)
{
    va_list a; char t[200]; va_start(a, f); vsnprintf(t, sizeof t, f, a); va_end(a); say("FAILED: %s", t);
    if (h.s) { memcpy(h.s->text, t, sizeof t); rl_store(&h.s->state, RL_FAILED); }
    return 1;
}

/* ---- the world */
static Entry *slot(unsigned id) { unsigned i = id * 2654435761u >> 17; while (h.e[i].id && h.e[i].id != id) i = (i + 1) & (SLOTS - 1); return &h.e[i]; }
static void take_out(Entry *e)
{
    h.api.SceneInstanceRemove(e->instance); h.api.DestroyMesh(e->mesh); h.meshes--; h.tris -= e->tris;
    unsigned hole = (unsigned)(e - h.e), i = hole; e->id = 0;
    for (;;) {                                                          /* what was pushed past the hole moves back into it */
        i = (i + 1) & (SLOTS - 1); if (!h.e[i].id) return;
        unsigned home = h.e[i].id * 2654435761u >> 17; if (((i - home) & (SLOTS - 1)) < ((i - hole) & (SLOTS - 1))) continue;
        h.e[hole] = h.e[i]; h.e[i].id = 0; hole = i;
    }
}
static void add(const RlMsg *m)
{
    static remixapi_HardcodedVertex *v; static unsigned room; const RlTri *t = (const RlTri *)(const void *)(m + 1);
    if (!m->id || !m->count) return;
    if (m->count > room) { room = m->count + 4096; free(v); v = (remixapi_HardcodedVertex *)calloc((size_t)room * 3, sizeof *v); if (!v) { room = 0; return; } }
    for (unsigned i = 0; i < m->count * 3; i++) { memcpy(v[i].position, t[i / 3].p + 3 * (i % 3), 12); v[i].color = 0xFF000000u | t[i / 3].colour; }
    remixapi_MeshInfoSurfaceTriangles sf; memset(&sf, 0, sizeof sf); sf.vertices_values = v; sf.vertices_count = (uint64_t)m->count * 3;
    remixapi_MeshInfo mi; memset(&mi, 0, sizeof mi); mi.sType = REMIXAPI_STRUCT_TYPE_MESH_INFO; mi.hash = m->id; mi.surfaces_values = &sf; mi.surfaces_count = 1;
    remixapi_MeshHandle mesh = NULL; remixapi_ErrorCode c = h.api.CreateMesh(&mi, &mesh); static int told; if (c != REMIXAPI_ERROR_CODE_SUCCESS) { if (told++ < 5) say("CreateMesh: error %d", (int)c); return; }
    remixapi_InstanceInfo ii; memset(&ii, 0, sizeof ii); ii.sType = REMIXAPI_STRUCT_TYPE_INSTANCE_INFO; ii.mesh = mesh; ii.doubleSided = 1; for (int k = 0; k < 3; k++) ii.transform.matrix[k][k] = 1;
    Entry *e = slot(m->id);
    if (e->id) { h.api.SceneInstanceUpdate(e->instance, &ii); h.api.DestroyMesh(e->mesh); h.tris -= e->tris; }
    else {
        remixapi_SceneInstanceHandle in = NULL; c = h.meshes < SLOTS / 2 ? h.api.SceneInstanceAdd(&ii, &in) : REMIXAPI_ERROR_CODE_GENERAL_FAILURE;
        if (c != REMIXAPI_ERROR_CODE_SUCCESS) { if (told++ < 5) say("SceneInstanceAdd: error %d", (int)c); h.api.DestroyMesh(mesh); return; }
        e->id = m->id; e->instance = in; h.meshes++;
    }
    e->mesh = mesh; e->tris = m->count; h.tris += m->count;
}
static void take_messages(void)
{
    unsigned budget = 60000; const RlMsg *m;                            /* triangles between two pictures */
    while (budget && (m = rl_next(h.s))) {
        if (m->type == RL_RESET) for (unsigned i = 0; i < SLOTS; i++) while (h.e[i].id) take_out(&h.e[i]);
        if (m->type == RL_DROP) { Entry *e = slot(m->id); if (m->id && e->id) take_out(e); }
        if (m->type == RL_ADD) { add(m); budget = budget > m->count ? budget - m->count : 0; }
        rl_pop(h.s, m);
    }
}

/* ---- camera and sun */
static void set_camera(const RlCam *c)
{
    remixapi_CameraInfo ci; memset(&ci, 0, sizeof ci); ci.sType = REMIXAPI_STRUCT_TYPE_CAMERA_INFO; ci.type = REMIXAPI_CAMERA_TYPE_WORLD;
    for (int a = 0; a < 3; a++) for (int k = 0; k < 3; k++) { ci.view[k][a] = c->axis[a][k]; ci.view[3][a] -= c->axis[a][k] * c->pos[k]; }
    ci.view[3][3] = 1; float n = 0.1f, f = 20000.0f;
    ci.projection[0][0] = 1.0f / (c->tanHalf * c->aspect); ci.projection[1][1] = 1.0f / c->tanHalf; ci.projection[2][2] = f / (f - n); ci.projection[2][3] = 1; ci.projection[3][2] = -n * f / (f - n);
    h.api.SetupCamera(&ci);
}
static void set_sun(const RlCam *c)
{
    float want[6] = { c->sun[0], c->sun[1], c->sun[2], c->sunLight[0], c->sunLight[1], c->sunLight[2] }, off = 0; for (int i = 0; i < 6; i++) off = fmaxf(off, fabsf(want[i] - h.sunNow[i]));
    if (h.sun && off < 1e-4f) return;
    float l = sqrtf(want[0]*want[0] + want[1]*want[1] + want[2]*want[2]); if (!(l > 1e-3f)) return;
    const float angle = 0.533f, sine = sinf(angle * 0.5f * 3.14159265f / 180.0f);
    remixapi_LightInfoDistantEXT d; memset(&d, 0, sizeof d); d.sType = REMIXAPI_STRUCT_TYPE_LIGHT_INFO_DISTANT_EXT; d.direction.x = -want[0] / l; d.direction.y = -want[1] / l; d.direction.z = -want[2] / l; d.angularDiameterDegrees = angle; d.volumetricRadianceScale = 1;
    remixapi_LightInfo li; memset(&li, 0, sizeof li); li.sType = REMIXAPI_STRUCT_TYPE_LIGHT_INFO; li.pNext = &d; li.hash = 1; li.radiance.x = want[3] / (sine * sine); li.radiance.y = want[4] / (sine * sine); li.radiance.z = want[5] / (sine * sine);
    remixapi_ErrorCode e = h.sun ? h.api.SceneLightUpdate(h.sun, &li) : h.api.SceneLightAdd(&li, &h.sun);
    static int told; if (e != REMIXAPI_ERROR_CODE_SUCCESS && told++ < 5) say("the sun: error %d", (int)e); else memcpy(h.sunNow, want, sizeof want);
}

/* A finished picture goes to the game. 1: there was a new one. */
static int hand_over(void)
{
    remixinternal_SoftwareLightingInfo i; memset(&i, 0, sizeof i); i.structSize = sizeof i; unsigned at = rl_pic_slot(h.s);
    static int bad; int r = h.read(&i, h.buf, RL_PIXELS * 8); if (r || i.frame == h.lastFrame) { if (r == 2 && !bad++) say("the picture is too large: %ux%u", i.width, i.height); return 0; }
    h.lastFrame = i.frame; RlPic *p = &h.s->pic[at]; p->w = i.width; p->h = i.height; p->frame = i.frame; p->tris = i.triangleCount; p->meshes = i.instanceCount; p->ms = (float)((now_s() - h.sentAt) * 1000.0);
    memcpy(p->pos, i.cameraPosition, 12); memcpy(p->fwd, i.cameraForward, 12); memcpy(p->right, i.cameraRight, 12); memcpy(p->up, i.cameraUp, 12); memcpy(p->sunLight, h.sunNow + 3, 12);
    memcpy(h.s->pixels[at], h.buf, (size_t)i.width * i.height * 8); rl_pic_end(h.s); return 1;
}

/* Loading Remix can hang in the graphics driver. This program must not outlive the game even then, or Steam goes on showing the
   game as running. The main loop gets two seconds to end by itself. */
static DWORD WINAPI leave_with_the_game(void *unused)
{
    (void)unused; WaitForSingleObject(h.game, INFINITE); Sleep(2000); TerminateProcess(GetCurrentProcess(), 0); return 0;
}
static int start(const char *name, unsigned long pid)
{
    char t[MAX_PATH]; wchar_t dll[MAX_PATH]; HANDLE map = OpenFileMappingA(FILE_MAP_ALL_ACCESS, FALSE, name);
    h.s = map ? (RlShared *)MapViewOfFile(map, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(RlShared)) : NULL; if (!h.s) return fail("no shared memory (error %lu)", GetLastError());
    if (h.s->magic != RL_MAGIC || h.s->version != RL_VERSION || h.s->bytes != sizeof(RlShared)) { h.s = NULL; return fail("JC2FX and JC2Remix are from different updates"); }
    snprintf(t, sizeof t, "%s.wake", name); h.wake = OpenEventA(SYNCHRONIZE, FALSE, t); h.game = OpenProcess(SYNCHRONIZE, FALSE, pid); if (!h.wake || !h.game) return fail("the game cannot be reached (error %lu)", GetLastError());
    { HANDLE t = CreateThread(NULL, 0, leave_with_the_game, NULL, 0, NULL); if (t) CloseHandle(t); }
    h.buf = (unsigned *)malloc(RL_PIXELS * 8); if (!h.buf) return fail("no memory");
    int w = (int)h.s->wantW, hh = (int)h.s->wantH; if (w < 64 || hh < 36 || (unsigned)w * (unsigned)hh > RL_PIXELS) return fail("a picture of %dx%d cannot be made", w, hh);
    WNDCLASSA wc; memset(&wc, 0, sizeof wc); wc.lpfnWndProc = DefWindowProcA; wc.hInstance = GetModuleHandleA(NULL); wc.lpszClassName = "JC2Remix"; RegisterClassA(&wc);
    h.wnd = CreateWindowExA(WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE, "JC2Remix", "JC2Remix", WS_POPUP, 0, 0, w, hh, NULL, NULL, wc.hInstance, NULL); if (!h.wnd) return fail("no window (error %lu)", GetLastError());

    /* Remix reads its settings from here. Own changes belong into user.conf, which it reads too and which is left alone. */
    FILE *conf = fopen("rtx.conf", "w"); if (!conf) return fail("remix\\rtx.conf cannot be written");
    fputs("# Written by JC2Remix.exe at every start; put your own settings into user.conf.\n"
          "rtx.zUp = False\nrtx.sceneScale = 0.01\nrtx.softwareRt = True\nrtx.automation.disableBlockingDialogBoxes = True\n"      /* one unit is one metre */
          "rtx.softwareLighting.maxTriangles = 480000\nrtx.softwareLighting.height = 2160\n", conf); fclose(conf);       /* as high as the window */
    /* Read by Remix when its library is loaded. The game's picture is not drawn here, so the targets of the hardware path only cost memory. */
    SetEnvironmentVariableA("DXVK_SOFTWARE_LIGHTING_HARDWARE_TARGETS", "0");
    DWORD n = GetFullPathNameW(L".trex\\d3d9.dll", MAX_PATH, dll, NULL); if (!n || n >= MAX_PATH || GetFileAttributesW(dll) == INVALID_FILE_ATTRIBUTES) return fail("remix\\.trex\\d3d9.dll is missing");
    say("loading Remix"); remixapi_HMODULE mod = NULL; remixapi_ErrorCode c = remixapi_lib_loadRemixDllAndInitialize(dll, &h.api, &mod);
    if (c != REMIXAPI_ERROR_CODE_SUCCESS) return fail("Remix cannot be loaded (error %d, Windows %lu)", (int)c, GetLastError());
    h.read = (PFN_remixinternal_ReadSoftwareLighting)(void *)GetProcAddress((HMODULE)mod, "remixinternal_ReadSoftwareLighting");
    if (!h.read || !h.api.SceneInstanceAdd || !h.api.SceneLightAdd) return fail("this Remix build is too old for the software path tracer");
    remixapi_StartupInfo si; memset(&si, 0, sizeof si); si.sType = REMIXAPI_STRUCT_TYPE_STARTUP_INFO; si.hwnd = h.wnd;
    c = h.api.Startup(&si); if (c != REMIXAPI_ERROR_CODE_SUCCESS) return fail("Remix does not start on this graphics card (error 0x%08X)", (unsigned)c);
    say("Remix is running at %dx%d", w, hh); rl_store(&h.s->state, RL_RUNNING); return 0;
}

int main(int argc, char **argv)
{
    CreateDirectoryA("logs", NULL); h.log = fopen("logs\\JC2Remix.log", "w"); if (argc < 3) {
        MessageBoxA(NULL, "JC2FX starts this program by itself while Just Cause 2 runs.\n\nStart the game from Steam. There is nothing to start here.", "JC2Remix", MB_OK | MB_ICONINFORMATION);
        return fail("this program is started by JC2FX");
    }
    if (start(argv[1], strtoul(argv[2], NULL, 10))) return 1;
    HANDLE both[2] = { h.game, h.wake }; unsigned last = 0, frames = 0, pics = 0; double told = now_s(), cost = 0; int open = 0;
    while (!rl_load(&h.s->quit)) {
        DWORD r = WaitForMultipleObjects(2, both, FALSE, open > 0 ? 1 : 100); if (r == WAIT_OBJECT_0 || r == WAIT_FAILED) break;
        MSG m; while (PeekMessageA(&m, NULL, 0, 0, PM_REMOVE)) { TranslateMessage(&m); DispatchMessageA(&m); }
        if (hand_over()) { open = 0; pics++; } else if (open > 0) open--;
        RlCam c; if (!rl_cam_read(h.s, &last, &c)) continue;
        double t0 = now_s(); take_messages(); set_sun(&c); set_camera(&c); h.sentAt = now_s();
        remixapi_ErrorCode e = h.api.Present(NULL); if (e != REMIXAPI_ERROR_CODE_SUCCESS) return fail("Remix stopped drawing (error %d)", (int)e);
        cost += now_s() - t0; frames++; open = 60;                      /* look for it every millisecond for a while */
        if (hand_over()) { open = 0; pics++; }
        if (now_s() - told > 10.0) { say("%u frames, %u pictures, %.1f ms per frame here; the world: %u meshes, %u triangles", frames, pics, cost * 1000.0 / frames, h.meshes, h.tris); told = now_s(); frames = pics = 0; cost = 0; }
    }
    say("the game has ended"); rl_store(&h.s->state, RL_STARTING); if (h.log) fclose(h.log);
    h.log = NULL; TerminateProcess(GetCurrentProcess(), 0); return 0;   /* nothing here needs saving, and a slow shutdown would outlive the game */
}
