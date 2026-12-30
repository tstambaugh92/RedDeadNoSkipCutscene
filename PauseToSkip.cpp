// PauseToSkip: a RedHook plugin for Red Dead Redemption (PC). Goals are in AGENTS.md.
//
// Scripts skip cutscenes by polling the "@UI.ACCEPT" action. While a cutscene is up we answer "not
// pressed" to every such poll. After accept was held on the pause screen we answer "pressed" to the
// skip code until the skip takes. The game's own skip code then does the fade, cleanup and mission state.
#include <windows.h>         // Windows API: memory patching, DLL lookup, window size, and drawing text with system fonts
#include <bcrypt.h>          // AES decryption, for the index of the game archive with the font
#include <algorithm>         // std::min, max and clamp, plus all_of-style checks on glyphs
#include <atomic>            // the on/off flag for the hooks
#include <cmath>             // square roots and angles for the ring, rounding for image scaling
#include <cstdint>           // fixed-size integers that match the game's data
#include <cstdio>            // snprintf, to build paths of game files
#include <cstring>           // memcpy, memcmp, strcmp and friends, to read and compare game memory
#include <initializer_list>  // loops over lists written in place, such as the fallback fonts
#include <utility>           // std::swap, for colour channels and RedHook's draw lists
#include <unordered_map>     // finds a letter in the game font by its character code
#include <vector>            // pixel buffers and unpacked files

#include "third_party/zstd/zstd.h"  // unpacks the game's compressed font files

// ---- RedHook ---------------------------------------------------------------------------------
// The RedHook functions we use. It exports MSVC-mangled names, which MinGW can't link against, so
// they are looked up at load time.
enum LogType { Log_Info = 1, Log_Warning, Log_Error };
static void (*ScriptWait)(uint64_t ms);  // pauses our script and lets the game run
static void (*ScriptRegister)(HMODULE module, void (*fn)());  // starts a function as a game script
static void (*ScriptUnregister)(HMODULE module);  // stops our scripts
static void (*NativeInit)(uint32_t hash);  // begins a call to one of the game's script functions ("natives")
static void (*NativePush64)(uint64_t value);  // adds an argument to that call
static uint64_t* (*NativeCall)();  // makes the call and returns the result
static void (*DrawRect)(float x, float y, float w, float h, int r, int g, int b, int a);  // draws a filled rectangle
static void (*Print)(LogType type, const char* format, ...);  // writes to RedHook.Log

// Looks up one exported function by name, so that ImportRedHook can fill in the pointers above.
template <class T> static bool Import(HMODULE dll, T& fn, const char* name) {
    fn = reinterpret_cast<T>(reinterpret_cast<void*>(GetProcAddress(dll, name)));
    return fn != nullptr;
}
// Finds every RedHook function we need. If one is missing the mod refuses to load instead of crashing later.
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

// Writes a line to RedHook.Log with our name in front, so that our lines are easy to find.
#define LOG(type, fmt, ...) Print(type, "[PauseToSkip] " fmt, ##__VA_ARGS__)

// ---- settings --------------------------------------------------------------------------------
static constexpr uint64_t kHoldMs = 1000;             // how long accept must be held to skip
static constexpr uint64_t kPendingMs = 10000;         // how long to keep trying: a script may be mid-fade or still setting up
static constexpr const char* kAccept = "@UI.ACCEPT";  // the game's name for the A button / Enter key

// The prompt in every language the game ships, in the wording of its own "Hold to..." and "Skip..."
// strings. The language is recognised by how the game's "Hold to follow rider" line starts.
static constexpr uint32_t kProbeHash = 0x31d5df80;  // hash of that line's name in the string table
// One language: how its probe line starts, our prompt, the system font to use if the game's can't be
// read, and the game folder with its font. Without a folder the system font is always used.
struct Language { const char *probe, *text; const wchar_t* font = L"Georgia"; const char* files = "efigs"; };
static constexpr Language kLanguages[] = {
    {"Hold to", "Hold to Skip"},                                       // English
    {"Maintenez", "Maintenir pour passer"},                            // French
    {"Halten", "Halten zum Überspringen"},                             // German
    {"Segui il", "Salta (tieni premuto)"},                             // Italian
    {"Mantén pulsado", "Mantener pulsado para omitir"},                // Spanish (Spain)
    {"Mantén presionado", "Mantener presionado para omitir"},          // Spanish (Latin America)
    {"Segurar", "Segurar para pular", L"Georgia", "brplru"},           // Portuguese (Brazil)
    {"Przytrzymaj", "Przytrzymaj, by pominąć", L"Georgia", "brplru"},  // Polish
    {"Следовать", "Пропустить (удерживать)", L"Georgia", "brplru"},    // Russian
    {"押したまま", "長押しでスキップ", L"Yu Gothic UI", nullptr},                   // Japanese
    {"기수", "건너뛰기(누르고 있기)", L"Malgun Gothic", nullptr},                 // Korean
    {"按住跟隨", "按住跳過", L"Microsoft JhengHei", nullptr},                  // Chinese (Traditional)
    {"按住以跟随", "按住跳过", L"Microsoft YaHei", nullptr},                    // Chinese (Simplified)
};

// ---- natives ---------------------------------------------------------------------------------
// Calls one of the game's script functions by hash, with up to one argument. Used to close the pause screen and
// check for fades.
static uint64_t Native(uint32_t hash, int argc, uint64_t a) {
    NativeInit(hash);
    if (argc) NativePush64(a);
    uint64_t* result = NativeCall();
    return result ? *result : 0;
}
// Turns a string into the 64-bit form that script functions take as an argument.
static uint64_t P(const char* s) { return reinterpret_cast<uint64_t>(s); }
// Closes a UI screen. Used to leave the pause screen once the hold is complete.
static void UiPop(const char* state) { Native(0xBEE5CF6C, 1, P(state)); }  // UI_POP

// ---- game UI objects -------------------------------------------------------------------------
// Any screen or element in the game's UI tree. All we need is its table of virtual functions.
struct Node { void** vt; };
// Reads or writes a field at a byte offset, because we have no headers for the game's own classes.
template <class T> static T& At(void* p, size_t off) { return *reinterpret_cast<T*>(static_cast<char*>(p) + off); }

// Game functions we call: find an element by name, ask if it is active, look up text, update an element.
using FindFn = Node* (*)(void* root, const char* name);
using IsActiveFn = bool (*)(Node*, bool);
using GetTextFn = const char* (*)(void* strings, uint32_t hash);
using UpdateFn = void (*)(Node*, float);
// Positions of two of those in the table of virtual functions: byte offset / 8 bytes per pointer.
static constexpr size_t kIsActive = 0xd8 / 8, kUpdate = 0x1a0 / 8;

static void** g_uiManager;   // address of the game's UI manager pointer
static FindFn g_find;        // the game's find-by-name function
static void** g_strings;     // address of the game's string table pointer
static GetTextFn g_getText;  // the game's text lookup, used to detect the language

// Finds a UI screen by name, so we can check whether it is open or hook it. Null while the UI is not ready.
static Node* FindUi(const char* name) {
    void* ui = *g_uiManager;
    if (!ui || At<uint8_t>(ui, 0x175)) return nullptr;  // +175h: the game makes no lookups while this is set
    void* root = At<void*>(ui, 0xa0);  // +A0h: root of the UI tree
    return root ? g_find(root, name) : nullptr;
}
// Says whether a UI screen is open right now.
static bool UiActive(const char* name) {
    Node* n = FindUi(name);
    return n && reinterpret_cast<IsActiveFn>(n->vt[kIsActive])(n, true);
}
// Says whether a cutscene is up, which is when accept must not reach the scripts. The game has two such screens.
static bool CutsceneActive() { return UiActive("Cutscenes") || UiActive("CutsceneWithMessages"); }

// ---- finding things in the game's code ---------------------------------------------------------
// Nothing is at a hardcoded address. We search the running game for known instructions instead, and
// turn the mod off if they aren't there.
struct Range { uint8_t* begin; uint8_t* end; };  // a stretch of memory to search
static uint8_t* g_image;  // where RDR.exe is loaded

// Finds a part of the loaded exe by name, such as ".text" for code, so that searches stay inside it.
static Range Section(const char* name) {
    auto* nt = reinterpret_cast<IMAGE_NT_HEADERS*>(g_image + reinterpret_cast<IMAGE_DOS_HEADER*>(g_image)->e_lfanew);
    auto* s = IMAGE_FIRST_SECTION(nt);
    for (int i = 0; i < nt->FileHeader.NumberOfSections; i++, s++)
        if (!strncmp(reinterpret_cast<char*>(s->Name), name, 8))  // section names are 8 bytes
            return {g_image + s->VirtualAddress, g_image + s->VirtualAddress + s->Misc.VirtualSize};
    return {};
}
// Says whether an address is inside a range, as a sanity check on addresses we worked out.
static bool In(Range r, const void* p) { return p >= r.begin && p < r.end; }
// Works out the address an instruction refers to. x64 code stores it as a 4-byte distance from the end
// of the instruction. This is how we get from a piece of code to the function or variable it uses.
static uint8_t* Rel(uint8_t* operand) {
    int32_t d; memcpy(&d, operand, 4);
    return operand + 4 + d;
}
// Finds the first place some bytes occur. All of our searches are built on this.
static uint8_t* FindBytes(Range r, const void* pattern, size_t size) {
    for (uint8_t* p = r.begin; p && p + size <= r.end; p++) {
        p = static_cast<uint8_t*>(memchr(p, *static_cast<const uint8_t*>(pattern), r.end - p - size + 1));
        if (!p) return nullptr;
        if (!memcmp(p, pattern, size)) return p;
    }
    return nullptr;
}
// Finds the game function behind a script function, so we can hook or call it. The game registers each
// one with: lea r8, handler (4C 8D 05 + distance) / mov edx, hash (BA + hash).
static uint8_t* FindHandler(Range text, uint32_t hash) {
    uint8_t pattern[5] = {0xBA};
    memcpy(pattern + 1, &hash, 4);
    for (Range r = text; uint8_t* p = FindBytes(r, pattern, 5); r.begin = p + 1)
        if (p - 7 >= text.begin && !memcmp(p - 7, "\x4C\x8D\x05", 3) && In(text, Rel(p - 4))) return Rel(p - 4);
    return nullptr;
}

// ---- state (all touched on the game's main thread only) --------------------------------------
static uint64_t g_pendingUntil;    // non-zero: tell the skip code accept is pressed, until this time
static uint32_t g_answers;         // times we did so for the current skip
static uint64_t g_holdStart;       // when the current hold began, 0 if accept is not held
static uint64_t g_lastPausedTick;  // last update of the pause screen, to notice when it opens
static bool g_released;            // accept was seen up since the pause screen opened
static bool g_popped;              // the hold completed and we closed the pause screen
static bool g_loggedBlock;         // the "accept is ignored" line is logged only once

// ---- hooks: script natives -------------------------------------------------------------------
// What the game passes to a script function: where to put the result, and the arguments.
struct NativeContext { uint32_t* result; uint32_t argc; uint32_t pad; uint64_t* args; };
using HandlerFn = void (*)(NativeContext*);
static HandlerFn g_pressed, g_down;  // the original handlers
static std::atomic<bool> g_enabled{false};  // while off, every hook behaves like the original game

// Says whether A / Enter is held, by calling the game's own check. It goes around our hook, which would say no.
static bool AcceptDown() {
    uint32_t result = 0;
    uint64_t args[] = {P(kAccept), 0, 0};
    NativeContext ctx{&result, 3, 0, args};  // 3 arguments: the action, and two options left at 0
    g_down(&ctx);
    return result != 0;
}

// Compares script code with a pattern, where -1 matches anything. This tells us which piece of script is
// asking about accept: the action name it passes sits inside its own code, followed by the rest of it.
template <size_t N> static bool Matches(const uint8_t* code, const int (&pattern)[N]) {
    for (size_t i = 0; i < N; i++)
        if (pattern[i] >= 0 && code[i] != pattern[i]) return false;
    return true;
}
// Recognises the standard "skip this cutscene" code, which must be told that accept is pressed when we want
// to skip. It is the same in all 165 copies, and can run just before the cutscene screen is up.
static bool IsStandardSkip(const uint8_t* code) {
    // push 1, push 0, call native + 2 bytes, branch if false + 2 bytes, push a 17-byte string
    static constexpr int kCode[] = {0x8c, 0x8b, 0x2c, -1, -1, 0x63, -1, -1, 0x6f, 0x11};
    // The string after those 10 bytes
    return Matches(code, kCode) && !strcmp(reinterpret_cast<const char*>(code) + 10, "Cutscenes_Paused");
}
// Recognises the few scenes with their own skip code. Other scripts poll accept during cutscenes too
// (player.wsc always runs), and must not be told it is pressed.
static bool IsSpecialSkip(const uint8_t* code) {
    // The 16 bytes of script that follow the action name in each scene.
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

// The heart of the mod: answers a script that asks "is accept pressed?". Outside cutscenes it passes the
// question on. During one it says no, so that A never skips, unless a hold on the pause screen just asked
// for a skip and it is the skip code asking.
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
// Replaces the game's "was this button just pressed" check, which nearly all skip code uses.
static void HookPressed(NativeContext* ctx) { FilterAccept(ctx, g_pressed); }
// Replaces the game's "is this button held" check, which one scene uses as well.
static void HookDown(NativeContext* ctx) { FilterAccept(ctx, g_down); }

static uint8_t** g_cutsceneManager;  // address of the game's cutscene manager pointer
static int32_t g_timeOffset;         // where the manager keeps the current time, in seconds
// Replaces the game's "how long has this cutscene played" function (CUTSCENE_MANAGER_GET_CURRENT_TIME).
// Scripts refuse to skip in the first 1.5 seconds, so while a skip is pending we report at least that.
static void HookTime(NativeContext* ctx) {
    float time = At<float>(*g_cutsceneManager, g_timeOffset);
    if (g_pendingUntil && GetTickCount64() < g_pendingUntil) time = std::max(time, 1.5f);
    memcpy(ctx->result, &time, 4);
}

// ---- button icons ----------------------------------------------------------------------------
// The game's own prompt icons, read from its files at run time: 80x80 sprites on uncompressed sheets.
// The game's own file functions. They read from its archives, so we don't have to.
using OpenFn = void* (*)(void* unused, const char* path, const char* extension, bool, bool readOnly);
using ReadFn = int (*)(void* stream, void* buffer, int size);
using CloseFn = int (*)(void* stream);
static OpenFn g_open;
static ReadFn g_read;
static CloseFn g_close;
static HandlerFn g_usingKeyboard;  // the script native the game keeps up to date for its own prompts

static constexpr int kIconSize = 80;  // width and height of an icon on the sheets
// One icon at full size, 4 bytes per pixel: red, green, blue, opacity.
struct Icon { bool loaded = false; uint8_t rgba[kIconSize * kIconSize * 4]; };
static Icon g_padIcon, g_keyIcon;  // the green A and the Enter key

// Reads an exact number of bytes from a game file, because one read may return fewer than asked for.
static bool ReadAll(void* stream, void* buffer, int size) {
    for (int done = 0; done < size;) {
        const int got = g_read(stream, static_cast<char*>(buffer) + done, size - done);
        if (got <= 0) return false;
        done += got;
    }
    return true;
}
// Cuts one icon out of a sheet of button icons, to display it as our button prompt. `left` and `top` are its
// position on the sheet, from the .xml next to the sheet. If anything looks wrong a plain "A" is shown instead.
static void LoadIcon(Icon& icon, const char* path, uint32_t sheetWidth, uint32_t sheetHeight, int left, int top) {
    void* stream = g_open ? g_open(nullptr, path, "dds", false, true) : nullptr;
    if (!stream) return LOG(Log_Warning, "Icon sheet %s not found.", path);
    // DDS image: [0] "DDS ", [3] height, [4] width, [21] format, [22] bits per pixel, [23] red mask
    uint32_t header[32];
    // Accept only what we expect: "DDS ", the right size, no compression, 32 bits per pixel.
    const bool known = ReadAll(stream, header, sizeof header) && header[0] == 0x20534444 && header[3] == sheetHeight &&
                       header[4] == sheetWidth && header[21] == 0 && header[22] == 32;
    if (known) {
        const bool bgr = header[23] == 0xff0000;  // red is stored third, so red and blue need swapping
        std::vector<uint8_t> row(sheetWidth * 4);
        bool ok = true;
        for (int y = 0; ok && y < top + kIconSize; y++) {
            ok = ReadAll(stream, row.data(), row.size());  // rows above the icon are read only to get past them
            if (y < top) continue;
            uint8_t* out = icon.rgba + (y - top) * kIconSize * 4;
            memcpy(out, row.data() + left * 4, kIconSize * 4);
            for (int x = 0; bgr && x < kIconSize; x++) std::swap(out[x * 4], out[x * 4 + 2]);
        }
        icon.loaded = ok;
    }
    g_close(stream);
    LOG(icon.loaded ? Log_Info : Log_Warning, "Icon sheet %s %s.", path, icon.loaded ? "loaded" : "has an unknown format");
}
// Loads both icons, the Xbox A button and the Enter key, so the prompt can switch between them.
static void LoadIcons() {
    LoadIcon(g_padIcon, "$/fonts/packed/PCControllerUIPrompts", 256, 1024, 2, 2);   // Button_A
    LoadIcon(g_keyIcon, "$/fonts/packed/PCKeyboardUIPrompts", 1024, 2048, 2, 674);  // Enter
}
// Says whether the player last used keyboard and mouse, to pick the matching icon. The game's own prompts use the
// same check.
static bool UsingKeyboard() {
    if (!g_usingKeyboard || !g_keyIcon.loaded) return false;
    uint32_t result = 0;
    uint64_t args[] = {0};
    NativeContext ctx{&result, 1, 0, args};
    g_usingKeyboard(&ctx);
    return result != 0;
}

// ---- the game's prompt font --------------------------------------------------------------------
// "RDR2 Narrow", read from the player's copy of the game at run time. The letter shapes are a distance field on
// a 1024x1024 sheet in a texture dictionary, and their positions are in the popup menu's file.
//
// Both are in game\flash.rpf, which we open ourselves. The game's file functions must not be used for them: they
// assume an older compression, and deliberately crash the game when they meet these files.

// Hashes a name the way the game's archives do (Jenkins one-at-a-time, lower case), to find a file in the index.
static uint32_t HashName(const char* name, size_t length) {
    uint32_t hash = 0;
    for (size_t i = 0; i < length; i++) {
        const char c = name[i];
        hash += static_cast<uint8_t>(c >= 'A' && c <= 'Z' ? c + 32 : c);
        hash += hash << 10;
        hash ^= hash >> 6;
    }
    hash += hash << 3;
    hash ^= hash >> 11;
    return hash + (hash << 15);
}

// A game archive on disk (RPF version 6). It is a list of folders and files, encrypted, and then the files.
class Archive {
public:
    // Opens an archive in the "game" folder next to RDR.exe and decrypts its index. `key` is the game's own key.
    Archive(const wchar_t* name, const uint8_t* key) {
        wchar_t path[1024];
        const DWORD length = GetModuleFileNameW(nullptr, path, 1024);
        wchar_t* slash = length && length < 1024 ? wcsrchr(path, L'\\') : nullptr;
        if (!slash || slash - path + wcslen(name) + 8 > 1024) return;
        wcscpy(slash + 1, L"game\\");
        wcscat(slash, name);
        m_file = _wfopen(path, L"rb");
        uint32_t header[4];  // "RPF6", number of entries, (unused here), whether the index is encrypted
        if (!m_file || fread(header, 1, sizeof header, m_file) != sizeof header || header[0] != 0x36465052) return;
        const uint32_t count = Swap(header[1]);
        if (!count || count > 100000) return;  // the real archives have at most a few thousand
        std::vector<uint8_t> index((count * sizeof(Entry) + 15) & ~size_t(15));  // AES works on 16-byte blocks
        if (fread(index.data(), 1, index.size(), m_file) != index.size()) return;
        if (header[3] && !Decrypt(index, key)) return;
        m_entries.resize(count);
        memcpy(m_entries.data(), index.data(), count * sizeof(Entry));
        for (Entry& e : m_entries)
            for (uint32_t& field : e.fields) field = Swap(field);
    }
    ~Archive() {
        if (m_file) fclose(m_file);
    }
    Archive(const Archive&) = delete;
    // Finds a file by its path and moves to its start, ready to read. False if it isn't there, which is also what
    // happens if the key was wrong.
    FILE* Find(const char* path) {
        if (m_entries.empty()) return nullptr;
        const Entry* at = &m_entries[0];  // the root folder
        while (*path) {
            const char* end = strchr(path, '/');
            const size_t length = end ? end - path : strlen(path);
            const uint32_t hash = HashName(path, length);
            // Folder: [2] first child, with 80h in the top byte, [3] number of children.
            const size_t first = at->fields[2] & 0x7fffffff, children = at->fields[3] & 0xfffffff;
            if (at->fields[2] >> 24 != 0x80 || first > m_entries.size() || children > m_entries.size() - first) return nullptr;
            const Entry* found = nullptr;
            for (size_t i = first; i < first + children && !found; i++)
                if (m_entries[i].fields[0] == hash) found = &m_entries[i];
            if (!found) return nullptr;
            at = found;
            path += length + (end != nullptr);
        }
        if (at->fields[2] >> 24 == 0x80) return nullptr;  // a folder
        // File: [2] position in units of 8 bytes. The lowest byte is not part of it.
        return _fseeki64(m_file, int64_t(at->fields[2] & 0x7fffff00) * 8, SEEK_SET) ? nullptr : m_file;
    }

private:
    struct Entry { uint32_t fields[5]; };  // [0] hash of the name, the others as described in Find
    // Reverses the bytes of a number, because archives store them the other way round.
    static uint32_t Swap(uint32_t v) { return v >> 24 | (v >> 8 & 0xff00) | (v << 8 & 0xff0000) | v << 24; }
    // Decrypts the index: AES-256, which the game applies 16 times over.
    static bool Decrypt(std::vector<uint8_t>& data, const uint8_t* key) {
        BCRYPT_ALG_HANDLE aes = nullptr;
        BCRYPT_KEY_HANDLE handle = nullptr;
        bool ok = key && BCryptOpenAlgorithmProvider(&aes, BCRYPT_AES_ALGORITHM, nullptr, 0) >= 0 &&
                  BCryptSetProperty(aes, BCRYPT_CHAINING_MODE, reinterpret_cast<uint8_t*>(const_cast<wchar_t*>(BCRYPT_CHAIN_MODE_ECB)),
                                    sizeof BCRYPT_CHAIN_MODE_ECB, 0) >= 0 &&
                  BCryptGenerateSymmetricKey(aes, &handle, nullptr, 0, const_cast<uint8_t*>(key), 32, 0) >= 0;
        for (int round = 0; ok && round < 16; round++) {
            ULONG done = 0;
            ok = BCryptDecrypt(handle, data.data(), data.size(), nullptr, nullptr, 0, data.data(), data.size(), &done, 0) >= 0 &&
                 done == data.size();
        }
        if (handle) BCryptDestroyKey(handle);
        if (aes) BCryptCloseAlgorithmProvider(aes, 0);
        return ok;
    }
    FILE* m_file = nullptr;
    std::vector<Entry> m_entries;
};

// The font's files are "resources": a 12-byte header, then zstd data. Pointers in them are 0x5xxxxxxx for the first
// part and 0x6xxxxxxx for the second.
//
// Reads one such file. It unpacks only as far as asked, as the font file is 44 MB and we need a quarter of it.
class Resource {
public:
    // Opens a file in the archive and works out the sizes of its two parts. On failure Unpack returns false.
    Resource(Archive& archive, const char* path) : m_file(archive.Find(path)) {
        uint32_t header[3] = {};
        if (!m_file || fread(header, 1, sizeof header, m_file) != sizeof header || header[0] != 0x05435352) {  // "RSC", 5
            LOG(Log_Warning, "%s %s.", path, m_file ? "has an unknown format" : "not found");
            return;
        }
        // Each part's size is packed as an 11-bit number and a 4-bit shift.
        const uint32_t flags = header[2];
        m_firstPart = size_t(flags & 0x7ff) << ((flags >> 11 & 0xf) + 8);
        m_size = m_firstPart + (size_t(flags >> 15 & 0x7ff) << ((flags >> 26 & 0xf) + 8));
        m_zstd = ZSTD_createDStream();
    }
    // Frees the unpacker. The file belongs to the archive.
    ~Resource() { ZSTD_freeDStream(m_zstd); }
    Resource(const Resource&) = delete;
    // Size of the first part, which holds everything except the pictures.
    size_t FirstPart() const { return m_firstPart; }
    // Unpacks the file up to the given offset, so the data there can be read. False if the file is damaged.
    bool Unpack(size_t end) {
        if (!m_zstd || end > m_size) return false;
        while (data.size() < end) {
            if (m_input.pos == m_input.size) {
                const size_t got = fread(m_buffer.data(), 1, m_buffer.size(), m_file);
                if (!got) return false;
                m_input = {m_buffer.data(), got, 0};
            }
            const size_t old = data.size();
            data.resize(std::min(m_size, old + 0x40000));  // unpack 256 KB at a time
            ZSTD_outBuffer output = {data.data() + old, data.size() - old, 0};
            const size_t result = ZSTD_decompressStream(m_zstd, &output, &m_input);
            data.resize(old + output.pos);
            if (ZSTD_isError(result)) return false;
        }
        return true;
    }
    // Turns a pointer stored in the file into a position in `data`. The top digit says which part it is in.
    size_t Offset(uint32_t pointer) const {
        return pointer >> 28 == 5 ? pointer & 0xfffffff : pointer >> 28 == 6 ? m_firstPart + (pointer & 0xfffffff) : SIZE_MAX;
    }
    // Reads a value at a position, or returns false if that is outside the file, so bad data can't crash the game.
    template <class T> bool Get(size_t offset, T& value) const {
        if (offset > data.size() || data.size() - offset < sizeof(T)) return false;
        memcpy(&value, data.data() + offset, sizeof(T));
        return true;
    }
    // Says whether a string at a position is the given text, to find a picture by name.
    bool TextIs(size_t offset, const char* text) const {
        const size_t size = strlen(text) + 1;
        return offset <= data.size() && data.size() - offset >= size && !memcmp(data.data() + offset, text, size);
    }
    std::vector<uint8_t> data;  // what has been unpacked so far

private:
    FILE* m_file;                        // the archive, at the next packed byte
    ZSTD_DStream* m_zstd = nullptr;         // the unpacker
    size_t m_firstPart = 0, m_size = 0;     // unpacked sizes: first part, whole file
    std::vector<uint8_t> m_buffer = std::vector<uint8_t>(0x10000);  // 64 KB of packed data at a time
    ZSTD_inBuffer m_input = {nullptr, 0, 0};  // the part of m_buffer not unpacked yet
};

static constexpr int kSheet = 1024;  // width and height of the sheet of letters
// One letter: how far it moves the pen, where it is on the sheet (in pixels), and the box to draw it in
// around the pen. The pen distance and the box are in 1/1024 of the font size.
struct Glyph { float advance, left, top, width, height, x0, y0, x1, y1; };
// The loaded font: the sheet of letter shapes, and the letters by character code. Empty if it could not be read.
struct GameFont {
    std::vector<uint8_t> sheet;
    std::unordered_map<uint16_t, Glyph> glyphs;
};
static GameFont g_font;
static const uint8_t* g_archiveKey;  // the key to the archives, inside the running game

// Reads the size and position of every letter, which we need to lay out text in the game's font.
static bool LoadGlyphs(Archive& archive, const char* folder) {
    char path[64];
    snprintf(path, sizeof path, "flash/%s/popup.wsf", folder);
    Resource file(archive, path);
    if (!file.Unpack(file.FirstPart())) return false;
    static constexpr char kName[] = "RDR2 Narrow";
    for (Range r = {file.data.data(), file.data.data() + file.data.size()};
         uint8_t* name = FindBytes(r, kName, sizeof kName); r.begin = name + 1) {
        const size_t at = name - file.data.data(), font = at - 0x104;  // the name follows the font's fields
        // Font: +10h character codes, +14h pen distances, +98h number of sheets, +A0h number of letters, +A4h
        // first sheet. Sheet: +4 boxes. The limit of 4096 letters only rejects nonsense; the real fonts have ~390.
        uint32_t codes, advances, sheet, cells;
        uint16_t sheets, count;
        if (at < 0x104 || !file.Get(font + 0x10, codes) || !file.Get(font + 0x14, advances) || !file.Get(font + 0x98, sheets) ||
            !file.Get(font + 0xA0, count) || !file.Get(font + 0xA4, sheet) || sheets != 1 || !count || count > 4096 ||
            !file.Get(file.Offset(sheet) + 4, cells))
            continue;
        for (int i = 0; i < count; i++) {
            uint16_t code;  // 2 bytes per code, 4 per distance, 32 per box
            Glyph g;
            if (!file.Get(file.Offset(codes) + i * 2, code) || !file.Get(file.Offset(advances) + i * 4, g.advance) ||
                !file.Get(file.Offset(cells) + i * 32, reinterpret_cast<float(&)[8]>(g.left)))
                break;
            g_font.glyphs[code] = g;
        }
        if (g_font.glyphs.size() == count) return true;
        g_font.glyphs.clear();
    }
    return false;
}
// Reads the picture that holds the letter shapes of the game's prompt font.
static bool LoadSheet(Archive& archive, const char* folder) {
    char path[64];
    snprintf(path, sizeof path, "flash/sdf/%s/fonttexdict.wtd", folder);
    Resource file(archive, path);
    uint32_t list;
    uint16_t count;
    // Dictionary: +18h list of pictures, +1Ch how many.
    if (!file.Unpack(file.FirstPart()) || !file.Get(0x18, list) || !file.Get(0x1C, count)) return false;
    for (int i = 0; i < count; i++) {
        uint32_t texture, name, format, pixels;
        uint16_t width, height;
        if (!file.Get(file.Offset(list) + i * 4, texture)) return false;
        const size_t at = file.Offset(texture);
        if (!file.Get(at + 0x18, name) || !file.TextIs(file.Offset(name), "rdr2narrow.charset_0.dds")) continue;
        // Picture: +18h name, +20h width, +22h height, +24h format, +4Ch pixels. One byte per pixel.
        constexpr size_t kBytes = size_t(kSheet) * kSheet;
        if (!file.Get(at + 0x20, width) || !file.Get(at + 0x22, height) || !file.Get(at + 0x24, format) ||
            // 50 is D3DFMT_L8, grayscale
            !file.Get(at + 0x4C, pixels) || width != kSheet || height != kSheet || format != 50)
            return false;
        const size_t offset = file.Offset(pixels);
        if (offset == SIZE_MAX || !file.Unpack(offset + kBytes)) return false;
        g_font.sheet.assign(file.data.begin() + offset, file.data.begin() + offset + kBytes);
        return true;
    }
    return false;
}
// Loads the game's prompt font for a language, so our text matches the rest of the game.
static void LoadGameFont(const Language& language) {
    if (!language.files) return;
    Archive archive(L"flash.rpf", g_archiveKey);
    const bool ok = LoadGlyphs(archive, language.files) && LoadSheet(archive, language.files);
    if (!ok) g_font = {};
    LOG(ok ? Log_Info : Log_Warning, "Game font (%s) %s.", language.files, ok ? "loaded" : "could not be read, using a system font");
}

// An icon at the size it is drawn at.
struct ScaledIcon { int size = 0; std::vector<uint32_t> pixels; };  // 0xAARRGGBB
// Scales an icon to the size we need on this screen. Each pixel averages 4x4 points of the original to keep it
// smooth. Colours are rounded a little, because equal neighbours are drawn as one rectangle.
static ScaledIcon ScaleIcon(const Icon& icon, int size) {
    ScaledIcon scaled{size, std::vector<uint32_t>(size_t(size) * size)};
    constexpr int kSamples = 4;  // points per pixel, in each direction
    for (int y = 0; y < size; y++)
        for (int x = 0; x < size; x++) {
            float sum[4] = {};  // colour weighted by alpha
            for (int i = 0; i < kSamples * kSamples; i++) {
                const float u = (x + (i % kSamples + 0.5f) / kSamples) * kIconSize / size - 0.5f;
                const float v = (y + (i / kSamples + 0.5f) / kSamples) * kIconSize / size - 0.5f;
                // Blend the four original pixels around the point.
                const int u0 = static_cast<int>(std::floor(u)), v0 = static_cast<int>(std::floor(v));
                for (int corner = 0; corner < 4; corner++) {
                    const int px = std::clamp(u0 + (corner & 1), 0, kIconSize - 1);
                    const int py = std::clamp(v0 + (corner >> 1), 0, kIconSize - 1);
                    const float weight = (corner & 1 ? u - u0 : 1 - (u - u0)) * (corner >> 1 ? v - v0 : 1 - (v - v0));
                    const uint8_t* texel = icon.rgba + (py * kIconSize + px) * 4;
                    const float alpha = texel[3] * weight;
                    for (int c = 0; c < 3; c++) sum[c] += texel[c] * alpha;
                    sum[3] += alpha;
                }
            }
            // Round to steps of 12 out of 255: too small to see, but it means far fewer rectangles.
            const auto round = [](float value) { return std::min(255u, static_cast<uint32_t>(value / 12 + 0.5f) * 12); };
            const uint32_t alpha = round(sum[3] / (kSamples * kSamples));
            if (alpha)
                scaled.pixels[size_t(y) * size + x] =
                    alpha << 24 | round(sum[0] / sum[3]) << 16 | round(sum[1] / sum[3]) << 8 | round(sum[2] / sum[3]);
        }
    return scaled;
}

// ---- prompt ----------------------------------------------------------------------------------
// "(A) Hold to Skip", with a ring around the button icon that fills during the hold. It is rasterised here and
// drawn as runs of equal pixels, so the mod needs no image or font files. RedHook takes rects by
// centre, in 0..1 screen coordinates.
//
// RedHook queues draws and hands the queue to its renderer when the game's main script ticks. That
// script is frozen on the pause screen, so we do the hand-over ourselves.
// RedHook's lists of things to draw: being filled, ready for the next frame, and last drawn.
struct DrawList { char *begin, *end, *capacity; };
struct DrawQueue { DrawList queued, ready, last; };  // followed at +50h by the std::mutex guarding it
static DrawQueue* g_drawQueue;
static int (*MtxLock)(void*);    // lock and unlock RedHook's mutex, from the C++ runtime it uses
static int (*MtxUnlock)(void*);
static bool g_promptShown;       // our prompt is on screen

// Finds RedHook's draw lists, which we need in order to draw while the game is paused. They aren't exported, so we
// read their address from the code of its DrawRect function, after checking that the code is what we expect.
static void FindDrawQueue() {
    auto* code = reinterpret_cast<uint8_t*>(DrawRect);  // ... lea rcx, [rax-58h] / call getter / nop / mov rsi, [rax]
    HMODULE crt = GetModuleHandleW(L"MSVCP140.dll");
    if (!crt || !Import(crt, MtxLock, "_Mtx_lock") || !Import(crt, MtxUnlock, "_Mtx_unlock") ||
        memcmp(code + 0x33, "\x48\x8D\x48\xA8\xE8", 5) || memcmp(code + 0x3C, "\x90\x48\x8B\x30", 4))
        return LOG(Log_Warning, "Unknown RedHook version. The pause screen will show no prompt.");
    static void* owner[2];  // a shared_ptr, kept for the life of the process
    reinterpret_cast<void* (*)(void*)>(Rel(code + 0x38))(owner);  // the getter that DrawRect itself calls
    g_drawQueue = static_cast<DrawQueue*>(owner[0]);
}
// Passes what we drew to RedHook's renderer. Normally a game script triggers this, but scripts are frozen on the
// pause screen.
static void HandOver() {
    void* mutex = reinterpret_cast<char*>(g_drawQueue) + 0x50;  // the renderer may be on another thread
    if (MtxLock(mutex)) return;
    std::swap(g_drawQueue->queued, g_drawQueue->ready);
    MtxUnlock(mutex);
}

// Gets the size of the game's window, to scale and place the prompt. Remembers the window in case it loses focus.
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

// A line of text as 0..16 opacity per pixel.
struct TextImage { int w = 0, h = 0; std::vector<uint8_t> pixels; };
// Draws a line of text into memory with a system font. Used for languages the game's font doesn't cover, and
// as a fallback. Empty if no font can show all of it.
static TextImage RasterText(const Language& language, const char* utf8, int height, int weight) {
    TextImage image;
    wchar_t text[128];  // longer than any prompt
    const int length = MultiByteToWideChar(CP_UTF8, 0, utf8, -1, text, 128) - 1;
    if (length <= 0) return image;
    const int margin = height / 8;  // glyphs can reach past the measured width
    HDC dc = CreateCompatibleDC(nullptr);
    HGDIOBJ oldFont = nullptr;
    HFONT font = nullptr;
    SIZE size = {};
    // The later ones are for Proton, which has fewer fonts than Windows.
    for (const wchar_t* name : {language.font, L"Microsoft YaHei", L"Malgun Gothic", L"MS Gothic"}) {
        HFONT next = CreateFontW(-height, 0, 0, 0, weight, 0, 0, 0, DEFAULT_CHARSET, 0, 0, ANTIALIASED_QUALITY, 0, name);
        HGDIOBJ previous = SelectObject(dc, next);
        if (font) DeleteObject(font);
        else oldFont = previous;
        font = next;
        WORD glyphs[128];
        if (GetGlyphIndicesW(dc, text, length, glyphs, GGI_MARK_NONEXISTING_GLYPHS) == DWORD(length) &&
            std::none_of(glyphs, glyphs + length, [](WORD g) { return g == 0xffff; })) {  // FFFFh: not in this font
            GetTextExtentPoint32W(dc, text, length, &size);
            size.cx += margin * 2;
            break;
        }
    }
    // A 32-bit bitmap. The negative height makes the first row the top one.
    BITMAPINFO info = {};
    info.bmiHeader = {sizeof(BITMAPINFOHEADER), size.cx, -size.cy, 1, 32, BI_RGB, 0, 0, 0, 0, 0};
    void* bits = nullptr;
    if (HBITMAP bitmap = size.cx > 0 && size.cy > 0 ? CreateDIBSection(dc, &info, 0, &bits, nullptr, 0) : nullptr) {
        HGDIOBJ oldBitmap = SelectObject(dc, bitmap);
        SetBkMode(dc, TRANSPARENT);
        SetTextColor(dc, RGB(255, 255, 255));
        TextOutW(dc, margin, 0, text, length);
        GdiFlush();
        image.w = size.cx, image.h = size.cy;
        image.pixels.resize(size_t(image.w) * image.h);
        // White on black, so any colour channel is the opacity. Take green, and scale 0..255 to 0..16.
        for (size_t i = 0; i < image.pixels.size(); i++)
            image.pixels[i] = ((static_cast<uint32_t*>(bits)[i] >> 8 & 0xff) * 16 + 127) / 255;
        SelectObject(dc, oldBitmap);
        DeleteObject(bitmap);
    }
    SelectObject(dc, oldFont);
    DeleteObject(font);
    DeleteDC(dc);
    return image;
}

// Draws a w*h block of 0..16 opacities at x, y in one colour. RedHook can only draw rectangles, so neighbouring
// pixels that are equal become one. `shade` gives the opacity of a pixel, sw and sh are the screen size.
template <class Shade> static void DrawRuns(int x, int y, int w, int h, int sw, int sh, int r, int g, int b, Shade shade) {
    for (int row = 0; row < h; row++)
        for (int from = 0, to; from < w; from = to) {
            const int level = shade(from, row);
            for (to = from + 1; to < w && shade(to, row) == level;) to++;
            if (level > 0)
                DrawRect((x + (from + to) * 0.5f) / sw, (y + row + 0.5f) / sh, float(to - from) / sw, 1.0f / sh,
                         r, g, b, level * 255 / 16);
        }
}
// Draws a finished line of text on the screen, in the warm white (240, 230, 210) used for the whole prompt.
static void DrawTextImage(const TextImage& t, int x, int y, int sw, int sh) {
    DrawRuns(x, y, t.w, t.h, sw, sh, 240, 230, 210, [&](int px, int py) { return t.pixels[size_t(py) * t.w + px]; });
}

// Draws a line of text into memory in the game's own font, so the prompt looks like the game's. `em` is the font
// size in pixels. Empty if the font isn't loaded or lacks a letter.
static TextImage RasterGameText(const char* utf8, float em) {
    TextImage image;
    wchar_t text[128];
    const int length = MultiByteToWideChar(CP_UTF8, 0, utf8, -1, text, 128) - 1;
    const float scale = em / 1024;  // from the font's units to pixels
    const int margin = static_cast<int>(em / 8) + 1;  // letters can reach a little past their width
    float width = 0;
    for (int i = 0; i < length; i++) {
        const auto g = g_font.glyphs.find(text[i]);
        if (g_font.sheet.empty() || g == g_font.glyphs.end()) return image;
        width += g->second.advance * scale;
    }
    if (length <= 0) return image;
    // Capitals are about 0.78em tall. Leave room for accents and descenders, with the capitals centred.
    const int capitals = static_cast<int>(em * 0.78f), baseline = capitals + static_cast<int>(em * 0.3f);
    image.w = static_cast<int>(width) + margin * 2, image.h = baseline * 2 - capitals;
    image.pixels.resize(size_t(image.w) * image.h);
    float pen = margin;  // where the next letter goes
    for (int i = 0; i < length; i++) {
        const Glyph& g = g_font.glyphs[text[i]];
        const float x0 = pen + g.x0 * scale, x1 = pen + g.x1 * scale, y0 = baseline + g.y0 * scale, y1 = baseline + g.y1 * scale;
        pen += g.advance * scale;
        if (x1 <= x0 || y1 <= y0) continue;
        for (int y = std::max(0, int(y0)); y < std::min(image.h, int(y1) + 1); y++)
            for (int x = std::max(0, int(x0)); x < std::min(image.w, int(x1) + 1); x++) {
                int inside = 0;  // how many of 4x4 points in this pixel are inside the letter
                for (int sample = 0; sample < 16; sample++) {
                    const float u = (x + (sample % 4 + 0.5f) / 4 - x0) / (x1 - x0), v = (y + (sample / 4 + 0.5f) / 4 - y0) / (y1 - y0);
                    if (u < 0 || u >= 1 || v < 0 || v >= 1) continue;
                    // Blend the four sheet pixels around the point.
                    const float sx = g.left + u * g.width - 0.5f, sy = g.top + v * g.height - 0.5f;
                    const int ix = static_cast<int>(std::floor(sx)), iy = static_cast<int>(std::floor(sy));
                    float value = 0;
                    for (int corner = 0; corner < 4; corner++)
                        value += g_font.sheet[size_t(std::clamp(iy + (corner >> 1), 0, kSheet - 1)) * kSheet +
                                              std::clamp(ix + (corner & 1), 0, kSheet - 1)] *
                                 (corner & 1 ? sx - ix : 1 - (sx - ix)) * (corner >> 1 ? sy - iy : 1 - (sy - iy));
                    inside += value >= 128;  // the sheet stores distances, and 128 is the edge of the letter
                }
                uint8_t& pixel = image.pixels[size_t(y) * image.w + x];
                pixel = std::max(pixel, static_cast<uint8_t>(inside));
            }
    }
    return image;
}

static const Language& GameLanguage();  // defined with the language detection, below

// Draws the A or Enter icon on the screen, with equal neighbouring pixels as one rectangle.
static void DrawIcon(const ScaledIcon& icon, int x, int y, int sw, int sh) {
    for (int row = 0; row < icon.size; row++)
        for (int from = 0, to; from < icon.size; from = to) {
            const uint32_t* line = &icon.pixels[size_t(row) * icon.size];
            for (to = from + 1; to < icon.size && line[to] == line[from];) to++;
            if (const uint32_t c = line[from])
                DrawRect((x + (from + to) * 0.5f) / sw, (y + row + 0.5f) / sh, float(to - from) / sw, 1.0f / sh,
                         c >> 16 & 0xff, c >> 8 & 0xff, c & 0xff, c >> 24);
        }
}

// Draws the whole prompt: dark background, ring, icon and text. `progress` is how much of the hold is done, 0 to 1.
// Sizes are fractions of the screen height, so it looks the same at any resolution.
static void DrawPrompt(float progress, bool keyboard) {
    int sw, sh;
    if (!ScreenSize(sw, sh)) return;
    static int rasterHeight;             // the screen height the images below were made for
    static TextImage label, letter;      // "Hold to Skip", and a plain A in case the icons are missing
    static ScaledIcon pad, key;          // the A button and the Enter key
    // The ring: 29 pixels in radius on a 1080p screen, and about 6 thick (`half` is half of that).
    const float radius = std::max(14.0f, sh * 0.027f), half = radius * 0.1f;
    // Make the images once, and again only if the resolution changes.
    if (rasterHeight != sh) {
        rasterHeight = sh;
        const int iconSize = static_cast<int>((radius - half * 2.5f) * 2);  // fits inside the ring with a small gap
        if (g_padIcon.loaded) pad = ScaleIcon(g_padIcon, iconSize);
        if (g_keyIcon.loaded) key = ScaleIcon(g_keyIcon, iconSize);
        const Language& language = GameLanguage();
        const int size = std::max(14, sh * 30 / 1080);  // system font: 30 pixels at 1080p
        label = RasterGameText(language.text, iconSize);
        if (!label.w) label = RasterText(language, language.text, size, FW_NORMAL);
        if (!label.w) {
            LOG(Log_Warning, "No font for this language. Showing the prompt in English.");
            label = RasterText(kLanguages[0], kLanguages[0].text, size, FW_NORMAL);
        }
        letter = RasterText(kLanguages[0], "A", std::max(12, sh * 28 / 1080), FW_BOLD);
    }
    // Layout: ring, gap, text, with a margin around them. Centred, 86% of the way down the screen.
    const int extent = static_cast<int>(radius + half) + 2, margin = extent * 2 / 5, gap = extent / 2;
    const int height = (extent + margin) * 2, width = height + gap + label.w + margin * 2;
    const int left = (sw - width) / 2, top = static_cast<int>(sh * 0.86f) - height / 2;
    const int cx = left + height / 2, cy = top + height / 2;  // centre of the ring
    const auto edge = [](float d) { return std::clamp(d + 0.5f, 0.0f, 1.0f); };  // smooths an edge over one pixel

    // A dark pill behind it all keeps it readable on bright scenes: black, about half opaque (130 of 255).
    for (int row = 0; row < height; row++) {
        const float dy = row + 0.5f - height * 0.5f;
        // Rounds the ends
        const int inset = static_cast<int>(height * 0.5f - std::sqrt(height * height * 0.25f - dy * dy));
        DrawRect((left + width * 0.5f) / sw, (top + row + 0.5f) / sh, float(width - inset * 2) / sw, 1.0f / sh, 0, 0, 0, 130);
    }
    // The ring. Faint where the hold still has to go, solid where it is done.
    DrawRuns(cx - extent, cy - extent, extent * 2, extent * 2, sw, sh, 240, 230, 210, [&](int px, int py) {
        const float x = px + 0.5f - extent, y = py + 0.5f - extent, dist = std::sqrt(x * x + y * y);
        // Distance from the ring's centre line: a circle, or a rounded square around a key.
        const float corner = keyboard ? radius * 0.3f : radius;
        const float qx = std::fabs(x) - radius + corner, qy = std::fabs(y) - radius + corner;
        const float outside = std::hypot(std::max(qx, 0.0f), std::max(qy, 0.0f)) + std::min(std::max(qx, qy), 0.0f) - corner;
        float turn = std::atan2(x, -y) / 6.2831853f;  // 0..1 around the ring (2 pi), from the top, clockwise
        if (turn < 0) turn += 1;
        const float filled = progress >= 1 ? 1 : progress <= 0 ? 0 : edge((progress - turn) * 6.2831853f * dist);
        // 25% opaque before the hold reaches this point, 100% after, on the 0..16 scale.
        return static_cast<int>(std::lround(edge(half - std::fabs(outside)) * (0.25f + 0.75f * filled) * 16));
    });
    const ScaledIcon& icon = keyboard ? key : pad;
    if (icon.size) DrawIcon(icon, cx - icon.size / 2, cy - icon.size / 2, sw, sh);
    else DrawTextImage(letter, cx - letter.w / 2, cy - letter.h / 2, sw, sh);
    DrawTextImage(label, left + height + gap, cy - label.h / 2, sw, sh);
}

// Puts the prompt on screen and keeps it up to date. Called every update of the pause screen. It draws only when
// something changed or the prompt is about to expire, to save work.
static void ShowPrompt(float progress) {
    static uint64_t drawnAt;     // when, and in what state, it was last drawn
    static float drawn;
    static bool drawnKeyboard;
    if (!g_drawQueue || g_drawQueue->ready.begin != g_drawQueue->ready.end) return;  // last one not on screen yet
    const uint64_t now = GetTickCount64();
    // RedHook repeats the last drawing for 30 frames, so an unchanged prompt is fine being redrawn every 60 ms.
    const bool keyboard = UsingKeyboard();
    if (g_promptShown && drawn == progress && drawnKeyboard == keyboard && now - drawnAt < 60) return;
    DrawPrompt(progress, keyboard);
    HandOver();
    drawnAt = GetTickCount64(), drawn = progress, drawnKeyboard = keyboard;
    g_promptShown = true;
}
// Removes the prompt after the pause screen closes. RedHook would keep repeating it for a moment, so we replace it
// with something invisible. Called from our script, which doesn't run while paused.
static void HidePrompt() {
    if (g_promptShown) DrawRect(0, 0, 0, 0, 0, 0, 0, 0);
    g_promptShown = false;
}

// ---- hook: per-frame update of the cutscene pause screen -------------------------------------
static UpdateFn g_originalUpdate;  // the game's update function
static void** g_updateSlot;        // where we replaced it

// Runs every frame while a cutscene is paused, after the game's own update. It times the hold, shows the prompt,
// and when the hold is complete closes the pause screen and asks for a skip.
static void HookPausedUpdate(Node* node, float dt) {
    g_originalUpdate(node, dt);
    if (!g_enabled) return;
    const uint64_t now = GetTickCount64();
    if (now - g_lastPausedTick > 250) {  // not updated recently: the screen was just opened
        g_released = g_popped = false;
        g_holdStart = 0;
        // Paused again before an earlier skip took: drop it. One less than a second old is just a slow frame.
        if (g_pendingUntil && now + kPendingMs > g_pendingUntil + 1000) g_pendingUntil = 0;
        LOG(Log_Info, "Cutscene paused.");
    }
    g_lastPausedTick = now;
    if (g_popped) return;
    if (!AcceptDown()) {
        g_released = true;
        g_holdStart = 0;
    } else if (g_released && !g_holdStart) {
        g_holdStart = now;
    }
    ShowPrompt(g_holdStart ? std::min(1.0f, float(now - g_holdStart) / kHoldMs) : 0);
    if (g_holdStart && now - g_holdStart >= kHoldMs) {
        g_popped = true;  // ignore the button until the screen has closed
        g_pendingUntil = now + kPendingMs;
        g_answers = 0;
        LOG(Log_Info, "Hold complete, resuming to skip.");
        UiPop("Cutscenes_Paused");
    }
}

// ---- setup -----------------------------------------------------------------------------------
// Overwrites game code or data, which is normally write-protected. All our changes to the game go through this.
static bool Write(void* at, const void* bytes, size_t size) {
    DWORD old;
    if (!VirtualProtect(at, size, PAGE_EXECUTE_READWRITE, &old)) return false;
    memcpy(at, bytes, size);
    VirtualProtect(at, size, old, &old);
    FlushInstructionCache(GetCurrentProcess(), at, size);
    return true;
}
// Gets memory for code within 2 GB of an address, as far as a 5-byte jump can reach. Tries both directions in 64 KB
// steps, the smallest that Windows hands out.
static uint8_t* AllocNear(uint8_t* target) {
    for (uintptr_t d = 0x10000; d < 0x7f000000; d += 0x10000)
        for (uintptr_t a : {reinterpret_cast<uintptr_t>(target) - d, reinterpret_cast<uintptr_t>(target) + d})
            if (void* p = VirtualAlloc(reinterpret_cast<void*>(a & ~uintptr_t(0xffff)), 0x1000,
                                       MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE))
                return static_cast<uint8_t*>(p);
    return nullptr;
}
// Writes a 14-byte jump to anywhere: "jmp [the next 8 bytes]", then the address. Used to get from the memory above
// to our code and back.
static void EmitJump(uint8_t* at, const void* to) {
    memcpy(at, "\xFF\x25\0\0\0\0", 6);
    memcpy(at + 6, &to, 8);
}

// A function we redirected, with its original first bytes and ours, so that Unhook can put it back.
struct Hook { uint8_t* target; uint8_t saved[5], patch[5]; };
static Hook g_hooks[3];  // button pressed, button held, cutscene time
static int g_hookCount;

// Makes a game function run ours instead, by putting a jump at its start. With `original`, also builds a way to
// call the unhooked version. `prologue` is how the function should start, as a check that it is the right one, and
// `size` is the length of the whole instructions the 5-byte jump overwrites.
static bool HookCode(uint8_t* target, void* hook, void** original, const void* prologue, size_t size) {
    if (!target) return false;
    const bool chained = target[0] == 0xE9;  // E9 is a jump: another mod already hooked it
    if (original && !chained && memcmp(target, prologue, size)) return false;
    uint8_t* mem = AllocNear(target);
    if (!mem) return false;
    EmitJump(mem, hook);
    if (original) {
        uint8_t* tramp = mem + 0x20;  // past the 14-byte jump at the start
        if (chained) {
            EmitJump(tramp, Rel(target + 1));  // "the original" is then the other mod's hook
        } else {  // run the overwritten instructions, then carry on after them
            memcpy(tramp, target, size);
            EmitJump(tramp + size, target + size);
        }
        *original = tramp;
    }
    Hook& h = g_hooks[g_hookCount];
    h.target = target;
    memcpy(h.saved, target, 5);
    // E9 + distance: a 5-byte jump to `mem`.
    const int32_t rel = static_cast<int32_t>(mem - (target + 5));
    h.patch[0] = 0xE9;
    memcpy(h.patch + 1, &rel, 4);
    if (!Write(target, h.patch, 5)) return false;
    g_hookCount++;
    return true;
}

// Redirects one of the game's script functions. The ones we hook all start with the same instruction.
static bool HookHandler(uint8_t* target, HandlerFn hook, HandlerFn* original) {
    return HookCode(target, reinterpret_cast<void*>(hook), reinterpret_cast<void**>(original),
                    "\x48\x89\x5C\x24\x10", 5);  // mov [rsp+10h], rbx
}

// Puts everything back, so the game carries on as normal if the mod is unloaded or setup fails. Leaves anything that
// another mod has changed since.
static void Unhook() {
    g_enabled = false;
    void* hook = reinterpret_cast<void*>(&HookPausedUpdate);
    if (g_updateSlot && *g_updateSlot == hook) Write(g_updateSlot, &g_originalUpdate, 8);
    while (g_hookCount) {
        Hook& h = g_hooks[--g_hookCount];
        if (!memcmp(h.target, h.patch, 5)) Write(h.target, h.saved, 5);
    }
}

// Finds everything we need inside the running game and hooks the button checks. False if something essential is
// missing, for example after a game update, and then the mod stays off. The hex strings are x64 instructions.
static bool Resolve() {
    g_image = reinterpret_cast<uint8_t*>(GetModuleHandleW(nullptr));
    const Range text = Section(".text"), rdata = Section(".rdata");
    if (!text.begin || !rdata.begin) return false;

    // IS_DIGITAL_ACTION_DOWN looks up "PauseMenu", which gives us the UI manager and find-by-name.
    // +26h mov rsi, [UI manager] / +35h mov rcx, [rsi+A0h] / +41h lea rdx, "PauseMenu" / +48h call find
    uint8_t* down = FindHandler(text, 0x062C5047);
    if (!down || memcmp(down + 0x26, "\x48\x8B\x35", 3) || memcmp(down + 0x35, "\x48\x8B\x8E\xA0\0\0\0", 7) ||
        memcmp(down + 0x41, "\x48\x8D\x15", 3) || down[0x48] != 0xE8 ||
        strcmp(reinterpret_cast<char*>(Rel(down + 0x44)), "PauseMenu"))
        return LOG(Log_Error, "UI manager not found."), false;
    g_uiManager = reinterpret_cast<void**>(Rel(down + 0x29));
    g_find = reinterpret_cast<FindFn>(Rel(down + 0x49));

    // Text lookup, to detect the language. The game falls back to a text called "Common_Null":
    // lea rcx, "Common_Null" / ...hash it... / mov rcx, [strings] / imul edx, eax, 8001h / call
    for (Range r = text; uint8_t* p = FindBytes(r, "\x69\xD0\x01\x80\0\0\xE8", 7); r.begin = p + 1)
        if (p - 31 >= text.begin && !memcmp(p - 7, "\x48\x8B\x0D", 3) && !memcmp(p - 31, "\x48\x8D\x0D", 3) &&
            In(rdata, Rel(p - 28)) && !strcmp(reinterpret_cast<char*>(Rel(p - 28)), "Common_Null")) {
            g_strings = reinterpret_cast<void**>(Rel(p - 4));
            g_getText = reinterpret_cast<GetTextFn>(Rel(p + 7));
            break;
        }
    if (!g_getText) LOG(Log_Warning, "Text lookup not found. The prompt will be in English.");

    // File access, to read the icons and font. We get "open" and "close" from the code that loads "preload" lists,
    // and "read" from the code that loads "fonttex" files. Both are found by where they use those words:
    // lea rdx, "preload" has the call to open 51h bytes before it, and mov rcx, rbx / call close 79h after.
    // lea r8, "fonttex" has mov rcx, rdi / call read 5Dh after.
    uint8_t *preload = FindBytes(rdata, "\0preload", 9), *fonttex = FindBytes(rdata, "\0fonttex", 9);
    for (Range r = text; uint8_t* p = preload ? FindBytes(r, "\x48\x8D\x15", 3) : nullptr; r.begin = p + 1)
        if (p + 0x81 < text.end && Rel(p + 3) == preload + 1 && p[-0x51] == 0xE8 && !memcmp(p + 0x79, "\x48\x8B\xCB\xE8", 4)) {
            g_open = reinterpret_cast<OpenFn>(Rel(p - 0x50));
            g_close = reinterpret_cast<CloseFn>(Rel(p + 0x7D));
            break;
        }
    for (Range r = text; uint8_t* p = fonttex ? FindBytes(r, "\x4C\x8D\x05", 3) : nullptr; r.begin = p + 1)
        if (p + 0x65 < text.end && Rel(p + 3) == fonttex + 1 && !memcmp(p + 0x5D, "\x48\x8B\xCF\xE8", 4)) {
            g_read = reinterpret_cast<ReadFn>(Rel(p + 0x61));
            break;
        }
    if (!g_read || !g_close) {
        g_open = nullptr;
        LOG(Log_Warning, "File access not found. The prompt will show a plain A.");
    }
    g_usingKeyboard = reinterpret_cast<HandlerFn>(FindHandler(text, 0xFB46B5D6));  // IS_USING_KEYBOARD_AND_MOUSE

    // The key to the game's archives, to read the font. It is passed on with its size, 32 bytes:
    // lea rcx, key / lea edx, [r8+20h] / call
    for (Range r = text; uint8_t* p = FindBytes(r, "\x41\x8D\x50\x20\xE8", 5); r.begin = p + 1)
        if (p - 7 >= text.begin && !memcmp(p - 7, "\x48\x8D\x0D", 3) && In(Section(".data"), Rel(p - 4))) {
            g_archiveKey = Rel(p - 4);
            break;
        }

    // The two button checks. Without both, A could still skip, so give up.
    if (!HookHandler(down, HookDown, &g_down) ||
        !HookHandler(FindHandler(text, 0xDA674AE0), HookPressed, &g_pressed)) {  // IS_DIGITAL_ACTION_PRESSED
        Unhook();
        return LOG(Log_Error, "Could not hook the accept checks."), false;
    }

    // The cutscene clock, to remove the 1.5 second wait. The whole function is only:
    // mov rdx, [rcx] / mov rax, [manager] / mov ecx, [rax+time] / mov [rdx], ecx / ret
    uint8_t* time = FindHandler(text, 0xAC5043C5);  // CUTSCENE_MANAGER_GET_CURRENT_TIME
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

// Hooks the update function of the cutscene pause screen, so our code runs while the game is paused. False if the
// game hasn't created that screen yet.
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

// Detects the game's language from the text it uses, so the prompt matches. Null until the game has loaded its text.
static const Language* FindLanguage() {
    const char* probe = g_getText && *g_strings ? g_getText(*g_strings, kProbeHash) : nullptr;
    if (probe)
        for (auto& l : kLanguages)
            if (!strncmp(probe, l.probe, strlen(l.probe))) return &l;
    return nullptr;
}
// Same, but always returns something to show: English if the language is unknown.
static const Language& GameLanguage() {
    if (const Language* language = FindLanguage()) return *language;
    LOG(Log_Warning, "Game language not recognised. Showing the prompt in English.");
    return kLanguages[0];
}

// Ends a skip request once the skip took: the scene fades out or its screen goes away. Otherwise the next cutscene
// could be skipped too. Called from our script.
static void WatchSkip() {
    static bool fading;                   // the fade-out has started
    static uint64_t lastActive, lastRun;  // when a cutscene was last up, and when we last checked
    const uint64_t now = GetTickCount64();
    if (!g_pendingUntil) fading = false;
    // Scripts, and so this check, don't run while paused. Start counting afresh after a gap.
    if (now - lastRun > 250 || CutsceneActive() || UiActive("Cutscenes_Paused")) lastActive = now;
    lastRun = now;
    if (!g_pendingUntil || UiActive("Cutscenes_Paused")) return;
    if (now >= g_pendingUntil) {
        LOG(fading ? Log_Info : Log_Warning, "%s (answered %u times)", fading ? "Skipped." : "Skip did not take.", g_answers);
    } else if (now - lastActive > 500) {  // gone for half a second, so not just a gap between two screens
        LOG(Log_Info, "Cutscene ended. (answered %u times)", g_answers);
    } else {
        if (!fading && g_answers && (Native(0xE5CC6F08, 0, 0) & 0xff)) {  // HUD_IS_FADING
            fading = true;
            g_pendingUntil = std::min(g_pendingUntil, now + 500);  // it worked, so stop asking shortly
        }
        return;
    }
    g_pendingUntil = 0;
}

// Our script, started by RedHook once the game is running. Sets everything up, then does the housekeeping that can't
// be done from the pause screen.
static void ScriptMain() {
    if (!Resolve()) {
        LOG(Log_Error, "Unsupported game version. The mod is off and cutscenes behave as normal.");
        while (true) ScriptWait(60000);  // nothing left to do
    }
    while (!HookPauseScreen()) ScriptWait(250);  // the UI may not be loaded yet
    FindDrawQueue();
    LoadIcons();
    g_enabled = true;  // only take the button away once the replacement works
    LOG(Log_Info, "Ready. Pause a cutscene and hold accept to skip it.");
    for (bool fontTried = false;;) {
        // The font depends on the language, which is known only once the game has loaded its text.
        if (const Language* language = fontTried ? nullptr : FindLanguage()) {
            fontTried = true;
            LoadGameFont(*language);
        }
        HidePrompt();
        WatchSkip();
        ScriptWait(g_pendingUntil ? 0 : 100);  // every frame during a skip, otherwise 10 times a second
    }
}

// Where Windows enters the mod. Starts our script when RedHook loads us, and undoes our changes when it unloads us.
// `reserved` is set when the whole game is closing, and then there is nothing to undo.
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
