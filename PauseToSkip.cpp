// PauseToSkip: a RedHook plugin for Red Dead Redemption (PC). Goals are in AGENTS.md.
//
// Scripts skip cutscenes by polling the "@UI.ACCEPT" action. While a cutscene is up we answer "not
// pressed" to every such poll. After accept was held on the pause screen we answer "pressed" to the
// skip code until the skip takes. The game's own skip code then does the fade, cleanup and mission state.
#include <windows.h>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <initializer_list>

// RedHook exports MSVC-mangled names, which MinGW can't link against, so look them up at load time.
enum LogType { Log_Info = 1, Log_Warning, Log_Error };
static void (*ScriptWait)(uint64_t ms);
static void (*ScriptRegister)(HMODULE module, void (*fn)());
static void (*ScriptUnregister)(HMODULE module);
static void (*NativeInit)(uint32_t hash);
static void (*NativePush64)(uint64_t value);
static uint64_t* (*NativeCall)();
static void (*DrawRect)(float x, float y, float w, float h, int r, int g, int b, int a);
static void (*Print)(LogType type, const char* format, ...);

template <class T> static bool Import(HMODULE dll, T& fn, const char* name) {
    fn = reinterpret_cast<T>(reinterpret_cast<void*>(GetProcAddress(dll, name)));
    return fn != nullptr;
}
static bool ImportRedHook() {
    HMODULE dll = GetModuleHandleW(L"RedHook.dll");
    return dll && Import(dll, ScriptWait, "?ScriptWait@@YAX_K@Z") &&
           Import(dll, ScriptRegister, "?ScriptRegister@@YAXPEAUHINSTANCE__@@P6AXXZ@Z") &&
           Import(dll, ScriptUnregister, "?ScriptUnregister@@YAXPEAUHINSTANCE__@@@Z") &&
           Import(dll, NativeInit, "?NativeInit@@YAXI@Z") &&
           Import(dll, NativePush64, "?NativePush64@@YAX_K@Z") &&
           Import(dll, NativeCall, "?NativeCall@@YAPEA_KXZ") &&
           Import(dll, DrawRect, "?RH_DrawRect@@YAXMMMMHHHH@Z") &&
           Import(dll, Print, "?Print@@YAXW4LogType@@PEBDZZ");
}

#define LOG(type, fmt, ...) Print(type, "[PauseToSkip] " fmt, ##__VA_ARGS__)

static constexpr uint64_t kHoldMs = 1000;
static constexpr uint64_t kPendingMs = 10000;  // a script may be mid-fade or still setting up
static constexpr const char* kAccept = "@UI.ACCEPT";
static constexpr const char* kTextKey = "GENERIC_DBUFFER128_0";  // one of the game's writable strings

// The prompt in every language the game ships, in the wording of its own "Hold to..." and "Skip..."
// strings. The language is recognised by how the game's "Hold to follow rider" line starts.
static constexpr uint32_t kProbeHash = 0x31d5df80;
static constexpr struct { const char *probe, *text; } kLanguages[] = {
    {"Hold to", "Hold to Skip"},                                   // English
    {"Maintenez", "Maintenir pour passer"},                        // French
    {"Halten", "Halten zum Überspringen"},                         // German
    {"Segui il", "Salta (tieni premuto)"},                         // Italian
    {"Mantén pulsado", "Mantener pulsado para omitir"},            // Spanish (Spain)
    {"Mantén presionado", "Mantener presionado para omitir"},      // Spanish (Latin America)
    {"Segurar", "Segurar para pular"},                             // Portuguese (Brazil)
    {"Przytrzymaj", "Przytrzymaj, by pominąć"},                    // Polish
    {"Следовать", "Пропустить (удерживать)"},                      // Russian
    {"押したまま", "長押しでスキップ"},                            // Japanese
    {"기수", "건너뛰기(누르고 있기)"},                             // Korean
    {"按住跟隨", "按住跳過"},                                      // Chinese (Traditional)
    {"按住以跟随", "按住跳过"},                                    // Chinese (Simplified)
};

// ---- natives ---------------------------------------------------------------------------------
static uint64_t Native(uint32_t hash, int argc, uint64_t a, uint64_t b = 0) {
    NativeInit(hash);
    const uint64_t args[] = {a, b};
    for (int i = 0; i < argc; i++) NativePush64(args[i]);
    uint64_t* result = NativeCall();
    return result ? *result : 0;
}
static uint64_t P(const char* s) { return reinterpret_cast<uint64_t>(s); }
static void UiPop(const char* state) { Native(0xBEE5CF6C, 1, P(state)); }
static void UiSetString(const char* key, const char* text) { Native(0xE457546C, 2, P(key), P(text)); }

// ---- game UI objects -------------------------------------------------------------------------
struct Node { void** vt; };
template <class T> static T& At(void* p, size_t off) { return *reinterpret_cast<T*>(static_cast<char*>(p) + off); }
static Node* FirstChild(Node* n) { return At<Node*>(n, 0x30); }
static Node* Next(Node* n) { return At<Node*>(n, 0x18); }

using FindFn = Node* (*)(void* root, const char* name);
using CreateFn = Node* (*)(void* factory, const char* cls);
using InitFn = void (*)(Node*);
using SetPropFn = bool (*)(Node*, const char* key, const char* value);
using AddChildFn = void (*)(Node*, Node*);
using IsActiveFn = bool (*)(Node*, bool);
using GetTextFn = const char* (*)(void* strings, uint32_t hash);
using UpdateFn = void (*)(Node*, float);
static constexpr size_t kInit = 0x8 / 8, kIsActive = 0xd8 / 8, kUpdate = 0x1a0 / 8, kAddChild = 0x1e8 / 8, kSetProp = 0x2c0 / 8;

static void** g_uiManager;  // address of the game's UI manager pointer
static void** g_uiFactory;  // address of the game's UI class factory pointer
static FindFn g_find;
static void** g_strings;  // address of the game's string table pointer
static GetTextFn g_getText;

static Node* FindUi(const char* name) {
    void* ui = *g_uiManager;
    if (!ui || At<uint8_t>(ui, 0x175)) return nullptr;
    void* root = At<void*>(ui, 0xa0);
    return root ? g_find(root, name) : nullptr;
}
static bool UiActive(const char* name) {
    Node* n = FindUi(name);
    return n && reinterpret_cast<IsActiveFn>(n->vt[kIsActive])(n, true);
}
static bool CutsceneActive() { return UiActive("Cutscenes") || UiActive("CutsceneWithMessages"); }

// ---- image scanning --------------------------------------------------------------------------
struct Range { uint8_t* begin; uint8_t* end; };
static uint8_t* g_image;

static Range Section(const char* name) {
    auto* nt = reinterpret_cast<IMAGE_NT_HEADERS*>(g_image + reinterpret_cast<IMAGE_DOS_HEADER*>(g_image)->e_lfanew);
    auto* s = IMAGE_FIRST_SECTION(nt);
    for (int i = 0; i < nt->FileHeader.NumberOfSections; i++, s++)
        if (!strncmp(reinterpret_cast<char*>(s->Name), name, 8))
            return {g_image + s->VirtualAddress, g_image + s->VirtualAddress + s->Misc.VirtualSize};
    return {};
}
static bool In(Range r, const void* p) { return p >= r.begin && p < r.end; }
static uint8_t* Rel(uint8_t* operand) {  // target of a rip-relative operand that ends its instruction
    int32_t d; memcpy(&d, operand, 4);
    return operand + 4 + d;
}
static uint8_t* FindBytes(Range r, const void* pattern, size_t size) {
    for (uint8_t* p = r.begin; p && p + size <= r.end; p++) {
        p = static_cast<uint8_t*>(memchr(p, *static_cast<const uint8_t*>(pattern), r.end - p - size + 1));
        if (!p) return nullptr;
        if (!memcmp(p, pattern, size)) return p;
    }
    return nullptr;
}
// Natives are registered with: lea r8, handler / mov edx, hash
static uint8_t* FindHandler(Range text, uint32_t hash) {
    uint8_t pattern[5] = {0xBA};
    memcpy(pattern + 1, &hash, 4);
    for (Range r = text; uint8_t* p = FindBytes(r, pattern, 5); r.begin = p + 1)
        if (p - 7 >= text.begin && !memcmp(p - 7, "\x4C\x8D\x05", 3) && In(text, Rel(p - 4))) return Rel(p - 4);
    return nullptr;
}

// ---- state (all touched on the game's main thread only) --------------------------------------
static uint64_t g_pendingUntil;   // non-zero: tell the skip code accept is pressed, until this time
static uint32_t g_answers;        // times we did so for the current skip
static uint64_t g_holdStart;
static uint64_t g_lastPausedTick;
static bool g_released;           // accept was seen up since the pause screen opened
static bool g_popped;
static bool g_loggedBlock;

// ---- hooks: script natives -------------------------------------------------------------------
struct NativeContext { uint32_t* result; uint32_t argc; uint32_t pad; uint64_t* args; };
using HandlerFn = void (*)(NativeContext*);
static HandlerFn g_pressed, g_down;  // the original handlers
static std::atomic<bool> g_enabled{false};

static bool AcceptDown() {
    uint32_t result = 0;
    uint64_t args[] = {P(kAccept), 0, 0};
    NativeContext ctx{&result, 3, 0, args};
    g_down(&ctx);
    return result != 0;
}

// The name argument points into script bytecode, so the code after it identifies the call.
template <size_t N> static bool Matches(const uint8_t* code, const int (&pattern)[N]) {
    for (size_t i = 0; i < N; i++)
        if (pattern[i] >= 0 && code[i] != pattern[i]) return false;
    return true;
}
// The standard skip code. It is the same in all 165 copies, and can run just before the cutscene
// screen is up: push 1, push 0, call native, branch, push "Cutscenes_Paused".
static bool IsStandardSkip(const uint8_t* code) {
    static constexpr int kCode[] = {0x8c, 0x8b, 0x2c, -1, -1, 0x63, -1, -1, 0x6f, 0x11};
    return Matches(code, kCode) && !strcmp(reinterpret_cast<const char*>(code) + 10, "Cutscenes_Paused");
}
// Scenes with their own skip code. Other scripts poll accept during cutscenes too (player.wsc always
// runs), and must not be told it is pressed.
static bool IsSpecialSkip(const uint8_t* code) {
    static constexpr int kCodes[][16] = {
        {0x8c, 0x8b, 0x2c, -1, -1, 0x63, 0x00, 0x17, 0x25, 0x6a, 0x4e, 0x09, 0x09, 0x25, 0x6a, 0x4e},  // marshal02
        {0x8c, 0x8b, 0x2c, -1, -1, 0x63, 0x00, 0x19, 0x8c, 0x4e, 0x07, 0x04, 0x2c, -1, -1, 0x06},      // ranch04
        {0x8c, 0x8b, 0x2c, -1, -1, 0x63, 0x00, 0x04, 0x8c, 0x4e, 0x07, 0x04, 0x4c, 0x06, 0x05, 0x52},  // ranch04
        {0x8c, 0x8b, 0x2c, -1, -1, 0x63, 0x00, 0x09, 0x94, 0x94, 0x94, 0x95, 0x95, 0x8c, 0x52, 0xdf},  // native03
        {0x8c, 0x8b, 0x2c, -1, -1, 0x63, 0x00, 0x1b, 0x2c, -1, -1, 0x2c, -1, -1, 0x94, 0x94},          // gun03
        {0x8c, 0x8b, 0x2c, -1, -1, 0x63, 0x00, 0x03, 0x8f, 0x3c, 0x0e, 0x3b, 0x0e, 0x6e, 0x05, 0x00},  // first bounty pay
        {0x8c, 0x8b, 0x2c, -1, -1, 0x63, 0x00, 0x47, 0x38, 0x4a, 0x25, 0x0e, 0x65, 0x00, 0x40, 0x8c},  // reporting a crime
        {0x8c, 0x8b, 0x2c, -1, -1, 0x3a, 0x6b, 0x96, 0x52, 0x74, 0xfd, 0x1f, 0x37, 0x00, 0xaf, 0x2f},  // leaving jail
        {0x8c, 0x8b, 0x2c, -1, -1, 0x20, 0x1f, 0x63, 0x00, 0x1f, 0x2c, -1, -1, 0x41, 0x03, 0xe8},      // rcm_return2
    };
    for (auto& code16 : kCodes)
        if (Matches(code, code16)) return true;
    return false;
}

static void FilterAccept(NativeContext* ctx, HandlerFn original) {
    const char* name = reinterpret_cast<const char*>(ctx->args[0]);
    if (!g_enabled || !name || _stricmp(name, kAccept)) return original(ctx);
    const uint8_t* code = reinterpret_cast<const uint8_t*>(name) + strlen(kAccept) + 1;
    const bool standard = IsStandardSkip(code);
    if (!standard && !CutsceneActive()) return original(ctx);
    if (!g_loggedBlock) {
        g_loggedBlock = true;
        LOG(Log_Info, "Accept is now ignored during cutscenes.");
    }
    *ctx->result = 0;
    if (!g_pendingUntil || GetTickCount64() >= g_pendingUntil || UiActive("Cutscenes_Paused")) return;
    if (!standard && !IsSpecialSkip(code)) return;
    if (!g_answers++) LOG(Log_Info, "Told the %s skip code that accept is pressed.", standard ? "standard" : "special");
    *ctx->result = 1;
}
static void HookPressed(NativeContext* ctx) { FilterAccept(ctx, g_pressed); }
static void HookDown(NativeContext* ctx) { FilterAccept(ctx, g_down); }

// CUTSCENE_MANAGER_GET_CURRENT_TIME. Scripts refuse to skip before 1.5s, so while a skip is pending
// report at least that. This replaces the whole handler: *result = manager->time.
static uint8_t** g_cutsceneManager;
static int32_t g_timeOffset;
static void HookTime(NativeContext* ctx) {
    float time = At<float>(*g_cutsceneManager, g_timeOffset);
    if (g_pendingUntil && GetTickCount64() < g_pendingUntil) time = std::max(time, 1.5f);
    memcpy(ctx->result, &time, 4);
}

// ---- hold ring -------------------------------------------------------------------------------
// Drawn as anti-aliased pixel runs, so the mod needs no image files. RedHook takes rects by centre,
// in 0..1 screen coordinates.
//
// RedHook queues draws until the next presented frame. The paused game can update more often than it
// presents, and a ring is ~800 draws, so only queue one once the last was picked up.
struct DrawQueue { char *begin, *end; };
static DrawQueue* g_drawQueue;  // null: RedHook changed, fall back to limiting by time
static uint32_t g_updates, g_ringsDrawn;

static void FindDrawQueue() {
    auto* code = reinterpret_cast<uint8_t*>(DrawRect);  // ... lea rcx, [rax-58h] / call getter / nop / mov rsi, [rax]
    if (memcmp(code + 0x33, "\x48\x8D\x48\xA8\xE8", 5) || memcmp(code + 0x3C, "\x90\x48\x8B\x30", 4)) return;
    static void* owner[2];  // a shared_ptr, kept for the life of the process
    reinterpret_cast<void* (*)(void*)>(Rel(code + 0x38))(owner);
    g_drawQueue = static_cast<DrawQueue*>(owner[0]);
}
static bool ReadyToDraw() {
    static uint64_t last;
    const uint64_t now = GetTickCount64();
    if (g_drawQueue ? g_drawQueue->begin != g_drawQueue->end : now - last < 16) return false;
    last = now;
    return true;
}

static bool ScreenSize(int& w, int& h) {
    static HWND window;
    DWORD pid = 0;
    HWND front = GetForegroundWindow();
    if (front && GetWindowThreadProcessId(front, &pid) && pid == GetCurrentProcessId()) window = front;
    RECT r;
    if (!window || !GetClientRect(window, &r)) return false;
    w = r.right, h = r.bottom;
    return w > 0 && h > 0;
}

static void DrawRing(float progress) {
    int sw, sh;
    if (!ScreenSize(sw, sh)) return;
    const float radius = std::max(12.0f, sh * 0.026f), half = radius * 0.13f;
    const int cx = sw / 2, cy = static_cast<int>(sh * 0.84f);
    const int extent = static_cast<int>(radius + half * 3) + 2;
    const auto edge = [](float d) { return std::clamp(d + 0.5f, 0.0f, 1.0f); };

    // Shade 0..16 is the light ring's opacity; the dark backing keeps it readable on bright scenes.
    const auto shade = [&](int px, int py) {
        const float x = px + 0.5f, y = py + 0.5f, dist = std::sqrt(x * x + y * y);
        const float ring = edge(half - std::fabs(dist - radius));
        const float backing = edge(radius + half * 3 - dist);
        float turn = std::atan2(x, -y) / 6.2831853f;  // 0 at the top, clockwise
        if (turn < 0) turn += 1;
        const float filled = progress >= 1 ? 1 : edge((progress - turn) * 6.2831853f * dist);
        const int light = static_cast<int>(std::lround(ring * (0.25f + 0.75f * filled) * 16));
        return light << 8 | static_cast<int>(std::lround(backing * 16));
    };
    for (int y = -extent; y < extent; y++)
        for (int x = -extent, end; x < extent; x = end) {
            const int v = shade(x, y);
            for (end = x + 1; end < extent && shade(end, y) == v;) end++;
            const float light = (v >> 8) / 16.0f, dark = (v & 0xff) / 16.0f * 0.45f;
            const float alpha = light + dark * (1 - light);
            if (alpha <= 0) continue;
            const float k = light / alpha;
            DrawRect((cx + (x + end) * 0.5f) / sw, (cy + y + 0.5f) / sh, float(end - x) / sw, 1.0f / sh,
                     static_cast<int>(240 * k), static_cast<int>(230 * k), static_cast<int>(210 * k),
                     static_cast<int>(alpha * 255));
        }
}
// RedHook repeats the last frame's drawing until something new is drawn, so draw something invisible.
static void ClearRing() { DrawRect(0, 0, 0, 0, 0, 0, 0, 0); }

// ---- drawing while paused --------------------------------------------------------------------
// The game stops presenting frames on the cutscene pause screen, so no prompt can appear there. Its
// render loop asks a "should drawing be suspended" function every frame; while paused we say no.
static uint64_t g_pauseOpened;
static void** g_renderer;  // address of the render manager pointer
static void** g_app;       // address of the app pointer the function takes
using SuspendFn = bool (*)(void* app);
static SuspendFn g_shouldSuspend;
static std::atomic<uint32_t> g_presents{0}, g_suspendsRefused{0};

static bool HookShouldSuspend(void* app) {
    const bool suspend = g_shouldSuspend(app);
    if (!suspend || !g_enabled || GetTickCount64() - g_lastPausedTick > 250) return suspend;
    g_suspendsRefused++;
    return false;
}
using PresentFn = uint64_t (*)(void*, void*, void*, void*);
static PresentFn g_present;
static void** g_presentSlot;
static uint64_t CountPresent(void* a, void* b, void* c, void* d) {
    g_presents++;
    return g_present(a, b, c, d);
}
static void LogRendering(uint64_t now) {
    void* renderer = g_renderer ? *g_renderer : nullptr;
    void* app = g_app ? *g_app : nullptr;
    LOG(Log_Info, "Rendering while paused: %u presents in %u ms, suspends refused %u, off=%d window=%d flags=%02x/%02x",
        g_presents.load(), static_cast<unsigned>(now - g_pauseOpened), g_suspendsRefused.load(),
        renderer ? At<uint8_t>(renderer, 0x34) : -1, renderer ? At<uint8_t>(renderer, 0x695) : -1,
        app ? At<uint8_t>(app, 0x12d) : 0, app ? At<uint8_t>(app, 0x12e) : 0);
}

// ---- hook: per-frame update of the cutscene pause screen -------------------------------------
static UpdateFn g_originalUpdate;
static void** g_updateSlot;

static void HookPausedUpdate(Node* node, float dt) {
    g_originalUpdate(node, dt);
    if (!g_enabled) return;
    const uint64_t now = GetTickCount64();
    if (now - g_lastPausedTick > 250) {  // not updated recently: the screen was just opened
        g_released = g_popped = false;
        g_pauseOpened = now;
        g_presents = g_suspendsRefused = 0;
        g_holdStart = 0;
        // Paused again before an earlier skip took: drop it. A recent one is just a slow frame.
        if (g_pendingUntil && now + kPendingMs > g_pendingUntil + 1000) g_pendingUntil = 0;
        LOG(Log_Info, "Cutscene paused.");
    }
    g_lastPausedTick = now;
    if (g_popped) return;
    if (!AcceptDown()) {
        g_released = true;
        if (g_holdStart) ClearRing();
        g_holdStart = 0;
    } else if (g_released) {
        if (!g_holdStart) {
            g_holdStart = now;
            g_updates = g_ringsDrawn = 0;
        }
        g_updates++;
        if (ReadyToDraw()) {
            g_ringsDrawn++;
            DrawRing(std::min(1.0f, float(now - g_holdStart) / kHoldMs));
        }
        if (now - g_holdStart >= kHoldMs) {
            g_popped = true;
            g_pendingUntil = now + kPendingMs;
            g_answers = 0;
            LOG(Log_Info, "Hold complete, resuming to skip. (%u updates, %u circles drawn, queue %s)", g_updates,
                g_ringsDrawn, g_drawQueue ? "tracked" : "not tracked");
            LogRendering(now);
            UiPop("Cutscenes_Paused");
        }
    }
}

// ---- setup -----------------------------------------------------------------------------------
static bool Write(void* at, const void* bytes, size_t size) {
    DWORD old;
    if (!VirtualProtect(at, size, PAGE_EXECUTE_READWRITE, &old)) return false;
    memcpy(at, bytes, size);
    VirtualProtect(at, size, old, &old);
    FlushInstructionCache(GetCurrentProcess(), at, size);
    return true;
}
static uint8_t* AllocNear(uint8_t* target) {
    for (uintptr_t d = 0x10000; d < 0x7f000000; d += 0x10000)
        for (uintptr_t a : {reinterpret_cast<uintptr_t>(target) - d, reinterpret_cast<uintptr_t>(target) + d})
            if (void* p = VirtualAlloc(reinterpret_cast<void*>(a & ~uintptr_t(0xffff)), 0x1000,
                                       MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE))
                return static_cast<uint8_t*>(p);
    return nullptr;
}
static void EmitJump(uint8_t* at, const void* to) {  // jmp [rip+0]; dq to
    memcpy(at, "\xFF\x25\0\0\0\0", 6);
    memcpy(at + 6, &to, 8);
}

struct Hook { uint8_t* target; uint8_t saved[5], patch[5]; };
static Hook g_hooks[4];
static int g_hookCount;

// Redirects a function. With `original`, also builds a way to call the unhooked version.
// `size` is the length of the whole instructions the 5-byte patch overwrites.
static bool HookCode(uint8_t* target, void* hook, void** original, const void* prologue, size_t size) {
    if (!target) return false;
    const bool chained = target[0] == 0xE9;  // another mod already hooked it
    if (original && !chained && memcmp(target, prologue, size)) return false;
    uint8_t* mem = AllocNear(target);
    if (!mem) return false;
    EmitJump(mem, hook);
    if (original) {
        uint8_t* tramp = mem + 0x20;
        if (chained) {
            EmitJump(tramp, Rel(target + 1));
        } else {
            memcpy(tramp, target, size);
            EmitJump(tramp + size, target + size);
        }
        *original = tramp;
    }
    Hook& h = g_hooks[g_hookCount];
    h.target = target;
    memcpy(h.saved, target, 5);
    const int32_t rel = static_cast<int32_t>(mem - (target + 5));
    h.patch[0] = 0xE9;
    memcpy(h.patch + 1, &rel, 4);
    if (!Write(target, h.patch, 5)) return false;
    g_hookCount++;
    return true;
}

static bool HookHandler(uint8_t* target, HandlerFn hook, HandlerFn* original) {
    return HookCode(target, reinterpret_cast<void*>(hook), reinterpret_cast<void**>(original),
                    "\x48\x89\x5C\x24\x10", 5);  // mov [rsp+10h], rbx
}

static void Unhook() {
    g_enabled = false;
    if (g_presentSlot && *g_presentSlot == reinterpret_cast<void*>(&CountPresent)) Write(g_presentSlot, &g_present, 8);
    void* hook = reinterpret_cast<void*>(&HookPausedUpdate);
    if (g_updateSlot && *g_updateSlot == hook) Write(g_updateSlot, &g_originalUpdate, 8);
    while (g_hookCount) {
        Hook& h = g_hooks[--g_hookCount];
        if (!memcmp(h.target, h.patch, 5)) Write(h.target, h.saved, 5);
    }
}

static bool Resolve() {
    g_image = reinterpret_cast<uint8_t*>(GetModuleHandleW(nullptr));
    const Range text = Section(".text"), rdata = Section(".rdata");
    if (!text.begin || !rdata.begin) return false;

    // IS_DIGITAL_ACTION_DOWN looks up "PauseMenu", which gives us the UI manager and find-by-name.
    uint8_t* down = FindHandler(text, 0x062C5047);
    if (!down || memcmp(down + 0x26, "\x48\x8B\x35", 3) || memcmp(down + 0x35, "\x48\x8B\x8E\xA0\0\0\0", 7) ||
        memcmp(down + 0x41, "\x48\x8D\x15", 3) || down[0x48] != 0xE8 ||
        strcmp(reinterpret_cast<char*>(Rel(down + 0x44)), "PauseMenu"))
        return LOG(Log_Error, "UI manager not found."), false;
    g_uiManager = reinterpret_cast<void**>(Rel(down + 0x29));
    g_find = reinterpret_cast<FindFn>(Rel(down + 0x49));

    // mov rcx, [factory] / lea rdx, "UIButton"
    uint8_t* name = FindBytes(rdata, "\0UIButton", 10);
    for (Range r = text; name && !g_uiFactory;) {
        uint8_t* p = FindBytes(r, "\x48\x8B\x0D", 3);
        if (!p || p + 14 > text.end) break;
        if (!memcmp(p + 7, "\x48\x8D\x15", 3) && Rel(p + 10) == name + 1) g_uiFactory = reinterpret_cast<void**>(Rel(p + 3));
        r.begin = p + 1;
    }
    if (!g_uiFactory) return LOG(Log_Error, "UI factory not found."), false;

    // Text lookup: lea rcx, "Common_Null" / ...hash it... / mov rcx, [strings] / imul edx, eax, 8001h / call
    for (Range r = text; uint8_t* p = FindBytes(r, "\x69\xD0\x01\x80\0\0\xE8", 7); r.begin = p + 1)
        if (p - 31 >= text.begin && !memcmp(p - 7, "\x48\x8B\x0D", 3) && !memcmp(p - 31, "\x48\x8D\x0D", 3) &&
            In(rdata, Rel(p - 28)) && !strcmp(reinterpret_cast<char*>(Rel(p - 28)), "Common_Null")) {
            g_strings = reinterpret_cast<void**>(Rel(p - 4));
            g_getText = reinterpret_cast<GetTextFn>(Rel(p + 7));
            break;
        }
    if (!g_getText) LOG(Log_Warning, "Text lookup not found. The prompt will be in English.");

    if (!HookHandler(down, HookDown, &g_down) ||
        !HookHandler(FindHandler(text, 0xDA674AE0), HookPressed, &g_pressed)) {
        Unhook();
        return LOG(Log_Error, "Could not hook the accept checks."), false;
    }

    // mov rdx, [rcx] / mov rax, [manager] / mov ecx, [rax+time] / mov [rdx], ecx / ret
    uint8_t* time = FindHandler(text, 0xAC5043C5);
    if (time && !memcmp(time, "\x48\x8B\x11\x48\x8B\x05", 6) && !memcmp(time + 10, "\x8B\x88", 2) &&
        !memcmp(time + 16, "\x89\x0A\xC3", 3)) {
        g_cutsceneManager = reinterpret_cast<uint8_t**>(Rel(time + 6));
        memcpy(&g_timeOffset, time + 12, 4);
        HookHandler(time, HookTime, nullptr);
    } else {
        LOG(Log_Warning, "Cutscene clock not found. Skips in the first 1.5s will be delayed.");
    }
    return true;
}

// Optional: without this the mod still works, but nothing is drawn while paused.
static void HookRendering() {
    const Range text = Section(".text"), rdata = Section(".rdata");
    // mov rax, [renderer] / jmp / cmp byte [r13+695h], 0 / jne / mov rcx, [app] / call shouldSuspend
    uint8_t* p = FindBytes(text, "\x41\x80\xBD\x95\x06\0\0\0\x75\x14\x48\x8B\x0D", 13);
    if (!p || p[17] != 0xE8 || memcmp(p - 12, "\x48\x8B\x05", 3)) return LOG(Log_Warning, "Render switch not found.");
    g_renderer = reinterpret_cast<void**>(Rel(p - 9));
    g_app = reinterpret_cast<void**>(Rel(p + 13));
    if (!HookCode(Rel(p + 18), reinterpret_cast<void*>(&HookShouldSuspend), reinterpret_cast<void**>(&g_shouldSuspend),
                  "\x48\x83\xEC\x28\x0F\xB6\x81\x2D\x01\0\0", 11))
        LOG(Log_Warning, "Render switch could not be hooked.");

    // The function around: mov edx, [rbx+70h] / xor esi, esi / movaps xmm6, [rsp+2A0h] / test edx, edx
    for (Range r = text; (p = FindBytes(r, "\x8B\x53\x70\x33\xF6\x0F\x28\xB4\x24\xA0\x02\0\0\x85\xD2", 15)); r.begin = p + 1) {
        uint8_t* present = p - 0x15D;
        void* slot = memcmp(present, "\x48\x8B\xC4", 3) ? nullptr : FindBytes(rdata, &present, 8);
        if (!slot) continue;
        g_present = reinterpret_cast<PresentFn>(present);
        void* hook = reinterpret_cast<void*>(&CountPresent);
        if (Write(slot, &hook, 8)) g_presentSlot = static_cast<void**>(slot);
        break;
    }
    LOG(g_presentSlot ? Log_Info : Log_Warning, "Present counter %s.", g_presentSlot ? "installed" : "not installed");
}

static bool HookPauseScreen() {
    Node* paused = FindUi("Cutscenes_Paused");
    if (!paused) return false;
    void** slot = paused->vt + kUpdate;
    if (!In(Section(".text"), *slot)) return false;
    g_originalUpdate = reinterpret_cast<UpdateFn>(*slot);
    void* hook = reinterpret_cast<void*>(&HookPausedUpdate);
    if (!Write(slot, &hook, 8)) return false;
    g_updateSlot = slot;
    return true;
}

static const char* PromptText() {
    static const char* text;
    if (text) return text;
    const char* probe = g_getText && *g_strings ? g_getText(*g_strings, kProbeHash) : nullptr;
    if (!probe) return kLanguages[0].text;
    for (auto& l : kLanguages)
        if (!strncmp(probe, l.probe, strlen(l.probe))) text = l.text;
    LOG(text ? Log_Info : Log_Warning, "Game text \"%s\", prompt \"%s\".", probe, text ? text : "Hold to Skip");
    return text ? text : text = kLanguages[0].text;
}

// Adds our button next to the stock "Continue" one. The game rebuilds its UI at times, so re-check.
static void EnsureButton() {
    static Node* ours;
    Node* strip = FindUi("Cutscene_PausedPrompt");
    if (!strip || !FirstChild(strip)) return;
    for (Node* n = FirstChild(strip); n; n = Next(n))
        if (n == ours) return;
    void* factory = *g_uiFactory;
    if (!factory) return;
    Node* button = (*reinterpret_cast<CreateFn**>(factory))[1](factory, "UIButton");
    if (!button) return;
    ours = button;
    reinterpret_cast<InitFn>(button->vt[kInit])(button);
    reinterpret_cast<SetPropFn>(button->vt[kSetProp])(button, "icon", "{@UI.ACCEPT}");
    reinterpret_cast<SetPropFn>(button->vt[kSetProp])(button, "text", kTextKey);
    reinterpret_cast<AddChildFn>(strip->vt[kAddChild])(strip, button);
    LOG(Log_Info, "Added the skip prompt to the cutscene pause screen.");
}

// Ends a skip request once the skip took: the scene fades out or its screen goes away.
static void WatchSkip() {
    static bool fading;
    static uint64_t lastActive, lastRun;
    const uint64_t now = GetTickCount64();
    if (!g_pendingUntil) fading = false;
    // Scripts, and so this check, don't run while paused. Start counting afresh after a gap.
    if (now - lastRun > 250 || CutsceneActive() || UiActive("Cutscenes_Paused")) lastActive = now;
    lastRun = now;
    if (!g_pendingUntil || UiActive("Cutscenes_Paused")) return;
    if (now >= g_pendingUntil) {
        LOG(fading ? Log_Info : Log_Warning, "%s (answered %u times)", fading ? "Skipped." : "Skip did not take.", g_answers);
    } else if (now - lastActive > 500) {
        LOG(Log_Info, "Cutscene ended. (answered %u times)", g_answers);
    } else {
        if (!fading && g_answers && (Native(0xE5CC6F08, 0, 0) & 0xff)) {  // HUD_IS_FADING
            fading = true;
            g_pendingUntil = std::min(g_pendingUntil, now + 500);
        }
        return;
    }
    g_pendingUntil = 0;
}

static void ScriptMain() {
    if (!Resolve()) {
        LOG(Log_Error, "Unsupported game version. The mod is off and cutscenes behave as normal.");
        while (true) ScriptWait(60000);
    }
    while (!HookPauseScreen()) ScriptWait(250);
    FindDrawQueue();
    HookRendering();
    g_enabled = true;  // only take the button away once the replacement works
    LOG(Log_Info, "Ready. Pause a cutscene and hold accept to skip it.");
    while (true) {
        EnsureButton();
        if (CutsceneActive()) UiSetString(kTextKey, PromptText());
        WatchSkip();
        ScriptWait(g_pendingUntil ? 0 : 100);
    }
}

BOOL APIENTRY DllMain(HMODULE module, DWORD reason, LPVOID reserved) {
    if (reason == DLL_PROCESS_ATTACH) {
        if (!ImportRedHook()) return FALSE;
        DisableThreadLibraryCalls(module);
        ScriptRegister(module, ScriptMain);
    } else if (reason == DLL_PROCESS_DETACH && !reserved) {
        ScriptUnregister(module);
        Unhook();
    }
    return TRUE;
}
